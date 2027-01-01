#pragma once

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace algotradelib {
namespace runner {
namespace journal_detail {

/**
 * Asks the kernel to write a file's bytes to the disk; `flush_to_disk` first pushes a stream's buffered
 * bytes out of the process.
 *
 * Two steps, because they close different windows and only the second one closes the one that
 * matters. `fflush` moves bytes out of the C library's buffer; if the process is killed after that,
 * the data still reaches the disk, because the kernel owns it. `fsync` waits for the kernel to
 * write it; if the *machine* loses power after that, the data is still there.
 *
 * **What this does not promise**, stated because the name suggests otherwise: on macOS, `fsync`
 * returns once the data reaches the drive, not once the drive has committed it to stable media.
 * `fcntl(F_FULLFSYNC)` is the stronger call and costs an order of magnitude more. The threat this
 * journal exists for is a *killed process* — `SIGKILL`, a crash, a supervisor restart — and `fflush`
 * alone already survives that. `fsync` is here to extend the guarantee to a kernel panic or a power
 * loss on every platform where it means that, and the gap on macOS is a real one an operator should
 * know about rather than a bug to be surprised by.
 */
inline bool sync_to_disk(std::FILE* handle) noexcept {
  return ::fsync(::fileno(handle)) == 0;
}

/** Puts a new file's name on the disk, so a crash cannot lose the file. */
inline bool sync_folder(const std::filesystem::path& path) {
  const auto parent = path.parent_path();
  const auto folder = parent.empty() ? std::filesystem::path(".") : parent;
  const int descriptor = ::open(folder.c_str(), O_RDONLY | O_CLOEXEC);
  const bool synced = descriptor >= 0 && ::fsync(descriptor) == 0;
  if (descriptor >= 0) {
    ::close(descriptor);
  }
  return synced;
}

/** Shortens a file to `size` bytes. */
inline bool cut_file(std::FILE* handle, std::size_t size) noexcept {
  return ::ftruncate(::fileno(handle), static_cast<off_t>(size)) == 0;
}

/**
 * @brief Owns a file descriptor and closes it on destruction unless released.
 */
class DescriptorOwner {
public:
  /**
   * @brief Takes `descriptor`, which may be negative for none.
   * @param descriptor The descriptor.
   */
  explicit DescriptorOwner(int descriptor) noexcept : descriptor_(descriptor) {}

  /** @brief Closes the descriptor unless it was released. */
  ~DescriptorOwner() {
    if (descriptor_ >= 0) {
      ::close(descriptor_);
    }
  }

  DescriptorOwner(const DescriptorOwner&) = delete;
  DescriptorOwner& operator=(const DescriptorOwner&) = delete;

  /**
   * @brief Returns the descriptor, still owned.
   * @return The descriptor, or negative for none.
   */
  int get() const noexcept {
    return descriptor_;
  }

  /**
   * @brief Gives up ownership without closing.
   * @return The descriptor.
   */
  int release() noexcept {
    const int descriptor = descriptor_;
    descriptor_ = -1;
    return descriptor;
  }

private:
  int descriptor_;
};

/** @brief What `stat` says of a journal file: which file it is, its size, and when it last changed. */
struct FileStamp {
  /** @brief The device. */
  dev_t device_{};
  /** @brief The inode. */
  ino_t inode_{};
  /** @brief The size in bytes. */
  off_t size_{};
  /** @brief The seconds of the last modification. */
  std::int64_t modified_s_{0};
  /** @brief The nanoseconds of the last modification. */
  std::int64_t modified_ns_{0};
  /** @brief The seconds of the last status change, which no unprivileged process can set back. */
  std::int64_t changed_s_{0};
  /** @brief The nanoseconds of the last status change. */
  std::int64_t changed_ns_{0};

  /**
   * @brief Tests whether two stamps are of the same file in the same state.
   * @param other The other stamp.
   * @return `true` if every field is equal.
   */
  bool operator==(const FileStamp& other) const noexcept {
    return device_ == other.device_ && inode_ == other.inode_ && size_ == other.size_ &&
      modified_s_ == other.modified_s_ && modified_ns_ == other.modified_ns_ && changed_s_ == other.changed_s_ &&
      changed_ns_ == other.changed_ns_;
  }
};

/**
 * @brief Returns the stamp of a `stat` result.
 * @param status The result.
 * @return The stamp.
 */
inline FileStamp stamp_of(const struct stat& status) noexcept {
  FileStamp stamp;
  stamp.device_ = status.st_dev;
  stamp.inode_ = status.st_ino;
  stamp.size_ = status.st_size;
#if defined(__APPLE__)
  stamp.modified_s_ = status.st_mtimespec.tv_sec;
  stamp.modified_ns_ = status.st_mtimespec.tv_nsec;
  stamp.changed_s_ = status.st_ctimespec.tv_sec;
  stamp.changed_ns_ = status.st_ctimespec.tv_nsec;
#else
  stamp.modified_s_ = status.st_mtim.tv_sec;
  stamp.modified_ns_ = status.st_mtim.tv_nsec;
  stamp.changed_s_ = status.st_ctim.tv_sec;
  stamp.changed_ns_ = status.st_ctim.tv_nsec;
#endif
  return stamp;
}

/** The stamp of the file at a path, or none when it cannot be read. */
inline std::optional<FileStamp> file_stamp(const std::filesystem::path& path) noexcept {
  struct stat status{};
  if (::stat(path.c_str(), &status) != 0) {
    return std::nullopt;
  }
  return stamp_of(status);
}

/** The stamp of an open file, or none when it cannot be read. */
inline std::optional<FileStamp> file_stamp(std::FILE* handle) noexcept {
  struct stat status{};
  if (::fstat(::fileno(handle), &status) != 0) {
    return std::nullopt;
  }
  return stamp_of(status);
}

/** Fills `text` with the file's bytes from `offset` on; the file's stamp after it, or none when any is missing. */
inline std::optional<FileStamp> read_from(
  const std::filesystem::path& path, std::size_t offset, std::string& text
) noexcept {
  DescriptorOwner reader(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
  if (reader.get() < 0) {
    return std::nullopt;
  }
  std::size_t got = 0;
  while (got < text.size()) {
    const auto read = ::pread(reader.get(), &text[got], text.size() - got, static_cast<off_t>(offset + got));
    if (read < 0 && errno == EINTR) {
      continue;
    }
    if (read <= 0) {
      return std::nullopt;
    }
    got += static_cast<std::size_t>(read);
  }
  struct stat status{};
  if (::fstat(reader.get(), &status) != 0) {
    return std::nullopt;
  }
  return stamp_of(status);
}

/** Opens a file for reading. */
inline Stream open_reader(const std::filesystem::path& path) noexcept {
  return Stream(std::fopen(path.c_str(), "rb"));
}

/** Opens a file for one writer, creating it if absent; the stream holds an `flock` lock until it is closed. */
inline Writer open_writer(const std::filesystem::path& path, WriterMode mode) noexcept {
  const bool reads = mode == WriterMode::READ_AND_APPEND;
  const int flags = (reads ? O_RDWR : O_WRONLY) | O_APPEND | O_CREAT | O_CLOEXEC;
  Writer writer;
  DescriptorOwner descriptor(::open(path.c_str(), flags, 0666));
  if (descriptor.get() < 0) {
    writer.error_ = errno;
    writer.fault_ = WriterFault::NOT_OPENED;
    return writer;
  }
  if (::flock(descriptor.get(), LOCK_EX | LOCK_NB) != 0) {
    writer.error_ = errno;
    writer.fault_ = writer.error_ == EWOULDBLOCK ? WriterFault::HELD_ELSEWHERE : WriterFault::NOT_LOCKED;
    return writer;
  }
  writer.stream_.reset(::fdopen(descriptor.get(), reads ? "a+b" : "ab"));
  if (writer.stream_ == nullptr) {
    writer.error_ = errno;
    writer.fault_ = WriterFault::NO_STREAM;
    return writer;
  }
  descriptor.release();
  return writer;
}

} // namespace journal_detail
} // namespace runner
} // namespace algotradelib
