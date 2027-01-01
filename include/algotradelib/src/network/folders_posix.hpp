#pragma once

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <utility>

#include <sys/stat.h>
#include <unistd.h>

namespace algotradelib {
namespace network {

namespace folders_detail {

/** @brief The variable that names the user's folder, and the path below it. */
inline std::pair<const char*, std::filesystem::path> user_place(const std::filesystem::path& below_home) {
  return {"HOME", below_home};
}

/** @brief A variable's value, or null. */
inline const char* variable(const char* name) noexcept {
  return std::getenv(name);
}

/** @brief Opens a new file for writing; one that exists is an error. */
inline std::FILE* create_file(const std::filesystem::path& file) noexcept {
  return std::fopen(file.c_str(), "wbx");
}

} // namespace folders_detail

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
 * @brief Whether a path, no link followed, is of `type`, the user's own, and closed to group and others.
 * @param path The path.
 * @param type `directory` or `regular`.
 * @return Whether it is.
 */
inline bool owned_privately(const std::filesystem::path& path, std::filesystem::file_type type) noexcept {
  const mode_t format = type == std::filesystem::file_type::directory ? S_IFDIR : S_IFREG;
  struct stat status{};
  return ::lstat(path.c_str(), &status) == 0 && (status.st_mode & S_IFMT) == format && status.st_uid == ::geteuid() &&
    (status.st_mode & 077) == 0;
}

} // namespace network
} // namespace algotradelib
