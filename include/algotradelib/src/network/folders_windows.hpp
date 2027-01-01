#pragma once

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <system_error>
#include <utility>

namespace algotradelib {
namespace network {

namespace folders_detail {

/** @brief The variable that names the user's folder, and the path below it. */
inline std::pair<const char*, std::filesystem::path> user_place(const std::filesystem::path&) {
  return {"LOCALAPPDATA", {}};
}

/** @brief A variable's value, or null. */
inline const wchar_t* variable(const char* name) {
  return ::_wgetenv(std::filesystem::path(name).c_str());
}

/** @brief Opens a new file for writing; one that exists is an error. */
inline std::FILE* create_file(const std::filesystem::path& file) noexcept {
  return ::_wfopen(file.c_str(), L"wbx");
}

} // namespace folders_detail

/**
 * @brief On Windows, each new folder gets its parent's access list.
 * @param folder The folder.
 * @return 0, or the error number.
 */
inline int make_private_folders(const std::filesystem::path& folder) {
  std::error_code ec;
  std::filesystem::create_directories(folder, ec);
  if (ec) {
    return ec.default_error_condition().value();
  }
  return std::filesystem::is_directory(folder, ec) ? 0 : ENOTDIR;
}

/**
 * @brief Whether a path, no link followed, is of `type`; on Windows nothing else is checked.
 * @param path The path.
 * @param type `directory` or `regular`.
 * @return Whether it is.
 */
inline bool owned_privately(const std::filesystem::path& path, std::filesystem::file_type type) noexcept {
  std::error_code ec;
  return std::filesystem::symlink_status(path, ec).type() == type;
}

} // namespace network
} // namespace algotradelib
