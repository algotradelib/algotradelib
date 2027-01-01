#pragma once

#include <cstdlib>
#include <filesystem>
#include <optional>

#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#include <winerror.h>

namespace algotradelib {
namespace runner {

/** @brief Not used on Windows. */
struct PosixLockCalls {};

/** @brief The file a held lock is on; Windows keeps a file that is open at its path. */
struct LockIdentity {
  /** @brief The lock's path. */
  std::filesystem::path path_;

  /**
   * @brief Whether the file at the lock's path is still the one that was locked.
   * @return Whether there is one.
   */
  bool still_at_path() const {
    return !path_.empty();
  }
};

namespace file_lock_detail {

/** @brief Tries the lock once; nobody else can open the file while it is held. */
template <typename Calls>
std::optional<LockOutcome> try_lock(const std::filesystem::path& path, int& fd, LockIdentity& identity) {
  const int flags = _O_RDWR | _O_CREAT | _O_NOINHERIT;
  if (::_wsopen_s(&fd, path.c_str(), flags, _SH_DENYRW, _S_IREAD | _S_IWRITE) == 0) {
    identity.path_ = path;
    return LockOutcome::HELD;
  }
  return _doserrno == ERROR_SHARING_VIOLATION ? LockOutcome::BUSY : LockOutcome::OPEN_FAILED;
}

inline void close_descriptor(int fd) noexcept {
  ::_close(fd);
}

} // namespace file_lock_detail
} // namespace runner
} // namespace algotradelib
