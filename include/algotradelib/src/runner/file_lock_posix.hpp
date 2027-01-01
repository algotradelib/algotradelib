#pragma once

#include <cerrno>
#include <filesystem>
#include <optional>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace algotradelib {
namespace runner {

/** @brief The calls a `FileLock` makes: `::open` and `::fstat`. */
struct PosixLockCalls {
  /** @brief `open(2)`. @param path The path. @param flags The flags. @param mode The mode. @return As `open`. */
  static int open(const char* path, int flags, mode_t mode) {
    return ::open(path, flags, mode);
  }
  /** @brief `fstat(2)`. @param fd The descriptor. @param info Where the status goes. @return As `fstat`. */
  static int fstat(int fd, struct stat* info) {
    return ::fstat(fd, info);
  }
};

/** @brief The file a held lock is on, by device and inode, so a check needs no descriptor of its own. */
struct LockIdentity {
  /** @brief The lock's path. */
  std::filesystem::path path_;
  /** @brief Its device. */
  dev_t dev_{0};
  /** @brief Its inode. */
  ino_t ino_{0};

  /**
   * @brief Whether the file at the lock's path is still the one that was locked.
   * @return Whether it is; false when the path cannot be read.
   */
  bool still_at_path() const {
    struct stat info{};
    return !path_.empty() && ::stat(path_.c_str(), &info) == 0 && info.st_dev == dev_ && info.st_ino == ino_;
  }
};

namespace file_lock_detail {

/** @brief Whether the open descriptor is the file now at the path. */
template <typename Calls>
bool same_file(const std::filesystem::path& path, int fd) {
  struct stat by_fd{};
  struct stat by_path{};
  return Calls::fstat(fd, &by_fd) == 0 && ::stat(path.c_str(), &by_path) == 0 && by_fd.st_dev == by_path.st_dev &&
    by_fd.st_ino == by_path.st_ino;
}

/** @brief Tries the lock once; a busy file stays open in `fd`. Returns nothing if another file is now at the path. */
template <typename Calls>
std::optional<LockOutcome> try_lock(const std::filesystem::path& path, int& fd, LockIdentity& identity) {
  if (fd >= 0) {
    if (!same_file<Calls>(path, fd)) {
      return std::nullopt;
    }
  } else {
    fd = Calls::open(path.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
    if (fd < 0) {
      return LockOutcome::OPEN_FAILED;
    }
    struct stat info{};
    if (Calls::fstat(fd, &info) != 0) {
      return LockOutcome::CHECK_FAILED;
    }
    if (!S_ISREG(info.st_mode) || info.st_nlink != 1) {
      return LockOutcome::NOT_SINGLE;
    }
  }
  if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
    return errno == EWOULDBLOCK || errno == EINTR ? LockOutcome::BUSY : LockOutcome::LOCK_FAILED;
  }
  struct stat by_fd{};
  if (Calls::fstat(fd, &by_fd) != 0 || !same_file<Calls>(path, fd)) {
    return std::nullopt;
  }
  identity = LockIdentity{path, by_fd.st_dev, by_fd.st_ino};
  return LockOutcome::HELD;
}

inline void close_descriptor(int fd) noexcept {
  ::close(fd);
}

} // namespace file_lock_detail
} // namespace runner
} // namespace algotradelib
