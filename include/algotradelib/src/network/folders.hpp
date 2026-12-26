#pragma once

#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>

#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace algotradelib {
namespace network {

/**
 * @brief A folder in the user's cache: `$XDG_CACHE_HOME/<relative>` when that is absolute, else `$HOME/.cache/<relative>`
 *   (`$LOCALAPPDATA/<relative>` on Windows).
 * @param relative The folder's path in the cache, such as `cmdatl/tokens`.
 * @return The folder, or none when neither variable is absolute.
 */
inline std::optional<std::string> cache_folder(const std::filesystem::path& relative) {
#if defined(_WIN32)
  for (const char* name : {"XDG_CACHE_HOME", "LOCALAPPDATA"}) {
    const char* value = std::getenv(name);
    if (value != nullptr && std::filesystem::path(value).is_absolute()) {
      return (std::filesystem::path(value) / relative).lexically_normal().string();
    }
  }
#else
  const char* xdg = std::getenv("XDG_CACHE_HOME");
  if (xdg != nullptr && *xdg == '/') {
    return (std::filesystem::path(xdg) / relative).lexically_normal().string();
  }
  const char* home = std::getenv("HOME");
  if (home != nullptr && *home == '/') {
    return (std::filesystem::path(home) / ".cache" / relative).lexically_normal().string();
  }
#endif
  return std::nullopt;
}

#if !defined(_WIN32)
/**
 * @brief Creates a folder and its missing parents, each new one `0700`.
 * @param folder The folder.
 * @return 0, or the error number.
 */
inline int make_private_folders(const std::filesystem::path& folder) {
  std::filesystem::path at;
  for (const auto& part : folder) {
    at /= part;
    if (::mkdir(at.c_str(), 0700) != 0 && errno != EEXIST) {
      return errno;
    }
  }
  struct stat info{};
  if (::stat(folder.c_str(), &info) != 0) {
    return errno;
  }
  return S_ISDIR(info.st_mode) ? 0 : ENOTDIR;
}

/**
 * @brief Whether an open file is of `type`, the user's own, and closed to group and others.
 * @param descriptor The open file.
 * @param type `S_IFDIR` or `S_IFREG`.
 * @return Whether it is.
 */
inline bool owned_privately(int descriptor, mode_t type) noexcept {
  struct stat status{};
  return ::fstat(descriptor, &status) == 0 && (status.st_mode & S_IFMT) == type && status.st_uid == ::geteuid() &&
    (status.st_mode & 077) == 0;
}
#endif

} // namespace network
} // namespace algotradelib
