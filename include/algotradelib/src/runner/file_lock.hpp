#pragma once

#include <cerrno>
#include <chrono>
#include <filesystem>
#include <optional>
#include <thread>
#include <utility>

namespace algotradelib {
namespace runner {

/** @brief How `FileLock::acquire` ended. */
enum class LockOutcome {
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

} // namespace runner
} // namespace algotradelib

#if defined(_WIN32)
#include "./file_lock_windows.hpp"
#else
#include "./file_lock_posix.hpp"
#endif

namespace algotradelib {
namespace runner {

/**
 * @brief An exclusive lock on a file, held until destroyed; the file stays.
 * @tparam Calls `open` and `fstat`, static (`PosixLockCalls`); not used on Windows.
 */
template <typename Calls = PosixLockCalls>
class FileLock {
public:
  /** @brief How `acquire` ended. */
  using Outcome = LockOutcome;

  /**
   * @brief Names the lock; nothing is opened yet.
   * @param path The lock file.
   */
  explicit FileLock(std::filesystem::path path) : path_(std::move(path)) {}

  FileLock(const FileLock&) = delete;
  FileLock& operator=(const FileLock&) = delete;

  /** @brief Releases the lock. */
  ~FileLock() {
    reset();
  }

  /**
   * @brief Takes the lock, trying every `step`; a file replaced at the path meanwhile is opened again.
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
    reset();
    while (true) {
      const auto tried = file_lock_detail::try_lock<Calls>(path_, fd_, identity_);
      if (tried == Outcome::HELD) {
        return Outcome::HELD;
      }
      if (tried && tried != Outcome::BUSY) {
        return failed(*tried);
      }
      if (!tried) {
        // Another file is at the path: it is opened next, without a sleep.
        reset();
      }
      if (interrupted()) {
        reset();
        return Outcome::INTERRUPTED;
      }
      if (tried && !told) {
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
      if (tried) {
        std::this_thread::sleep_for(step);
      }
    }
  }

  /** @brief Whether this process holds it. @return Whether it does. */
  bool held() const noexcept {
    return !identity_.path_.empty();
  }

  /** @brief The lock file. @return The path. */
  const std::filesystem::path& path() const noexcept {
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
    error_ = outcome == Outcome::NOT_SINGLE ? 0 : errno;
    reset();
    return outcome;
  }

  void reset() noexcept {
    if (fd_ >= 0) {
      file_lock_detail::close_descriptor(fd_);
    }
    fd_ = -1;
    identity_ = LockIdentity{};
  }

  std::filesystem::path path_;
  int fd_{-1};
  LockIdentity identity_;
  int error_{0};
};

} // namespace runner
} // namespace algotradelib
