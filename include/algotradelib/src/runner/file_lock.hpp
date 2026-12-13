#pragma once

#include <cerrno>
#include <chrono>
#include <string>
#include <thread>
#include <utility>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace algotradelib {
namespace runner {

#if !defined(_WIN32)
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
  std::string path_;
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

/**
 * @brief An exclusive `flock` on a file, held until destroyed; the file stays.
 * @tparam Calls `open` and `fstat`, static (`PosixLockCalls`).
 */
template <typename Calls = PosixLockCalls>
class FileLock {
public:
  /** @brief How `acquire` ended. */
  enum class Outcome {
    /** @brief Held. */
    HELD,
    /** @brief Another holds it. */
    BUSY,
    /** @brief `interrupted` said so. */
    INTERRUPTED,
    /** @brief The file could not be opened (`error_number`). */
    OPEN_FAILED,
    /** @brief The file's status could not be read (`error_number`). */
    CHECK_FAILED,
    /** @brief The file is not a regular file with one name. */
    NOT_SINGLE,
    /** @brief `flock` failed other than for another holder (`error_number`). */
    LOCK_FAILED,
  };

  /**
   * @brief Names the lock; nothing is opened yet.
   * @param path The lock file.
   */
  explicit FileLock(std::string path) : path_(std::move(path)) {}

  FileLock(const FileLock&) = delete;
  FileLock& operator=(const FileLock&) = delete;

  /** @brief Releases the lock. */
  ~FileLock() {
    reset();
  }

  /**
   * @brief Takes the lock: the file opened without following a link, `flock` tried every `step`, and the locked file
   *   checked to be the one at the path; a file replaced meanwhile is opened again.
   * @param timeout How long to wait for another holder.
   * @param step How long between tries.
   * @param interrupted Returns whether to give up; called on every pass.
   * @param refused Called once, after the first refused try; returns `false` to answer `BUSY` at once.
   * @return How it ended.
   */
  template <typename Interrupted, typename Refused>
  Outcome acquire(
    std::chrono::milliseconds timeout, std::chrono::milliseconds step, Interrupted&& interrupted, Refused&& refused
  ) {
    const auto until = std::chrono::steady_clock::now() + timeout;
    bool told = false;
    while (true) {
      reset();
      fd_ = Calls::open(path_.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
      if (fd_ < 0) {
        return failed(Outcome::OPEN_FAILED);
      }
      struct stat info{};
      if (Calls::fstat(fd_, &info) != 0) {
        return failed(Outcome::CHECK_FAILED);
      }
      if (!S_ISREG(info.st_mode) || info.st_nlink != 1) {
        error_ = 0;
        reset();
        return Outcome::NOT_SINGLE;
      }
      bool locked = false;
      while (true) {
        if (::flock(fd_, LOCK_EX | LOCK_NB) == 0) {
          locked = true;
          break;
        }
        if (errno != EWOULDBLOCK && errno != EINTR) {
          return failed(Outcome::LOCK_FAILED);
        }
        if (interrupted()) {
          reset();
          return Outcome::INTERRUPTED;
        }
        if (!told) {
          told = true;
          if (!refused()) {
            reset();
            return Outcome::BUSY;
          }
        }
        if (std::chrono::steady_clock::now() >= until) {
          reset();
          return Outcome::BUSY;
        }
        std::this_thread::sleep_for(step);
        if (!same_file()) {
          break;
        }
      }
      struct stat by_fd{};
      if (locked && Calls::fstat(fd_, &by_fd) == 0 && same_file()) {
        identity_ = LockIdentity{path_, by_fd.st_dev, by_fd.st_ino};
        return Outcome::HELD;
      }
      reset();
      if (interrupted()) {
        return Outcome::INTERRUPTED;
      }
      if (std::chrono::steady_clock::now() >= until) {
        return Outcome::BUSY;
      }
    }
  }

  /** @brief Whether this process holds it. @return Whether it does. */
  bool held() const noexcept {
    return !identity_.path_.empty();
  }

  /** @brief The lock file. @return The path. */
  const std::string& path() const noexcept {
    return path_;
  }

  /** @brief The locked file's identity. @return It; empty when not held. */
  const LockIdentity& identity() const noexcept {
    return identity_;
  }

  /** @brief Whether the held file is still the one at the path. @return Whether it is; false when not held. */
  bool still_at_path() const {
    return held() && identity_.still_at_path();
  }

  /** @brief The error number of the last failure. @return It; 0 for none. */
  int error_number() const noexcept {
    return error_;
  }

private:
  Outcome failed(Outcome outcome) {
    error_ = errno;
    reset();
    return outcome;
  }

  // Whether the open descriptor is the file now at the path.
  bool same_file() const {
    struct stat by_fd{};
    struct stat by_path{};
    return Calls::fstat(fd_, &by_fd) == 0 && ::stat(path_.c_str(), &by_path) == 0 && by_fd.st_dev == by_path.st_dev &&
      by_fd.st_ino == by_path.st_ino;
  }

  void reset() noexcept {
    if (fd_ >= 0) {
      ::close(fd_);
    }
    fd_ = -1;
  }

  std::string path_;
  int fd_{-1};
  LockIdentity identity_;
  int error_{0};
};
#endif

} // namespace runner
} // namespace algotradelib
