#pragma once

#include "../runner/disk_flush.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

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

/**
 * @brief Creates a folder and its missing parents, each new one `0700`; on Windows with the parent's access list.
 * @param folder The folder.
 * @return 0, or the error number.
 */
inline int make_private_folders(const std::filesystem::path& folder) {
#if defined(_WIN32)
  std::error_code ec;
  std::filesystem::create_directories(folder, ec);
  if (ec) {
    return ec.default_error_condition().value();
  }
  return std::filesystem::is_directory(folder, ec) ? 0 : ENOTDIR;
#else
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
#endif
}

#if !defined(_WIN32)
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

/**
 * @brief Whether a path, no link followed, is of `type`, the user's own, and closed to group and others.
 * @param path The path.
 * @param type `directory` or `regular`; Windows checks nothing else.
 * @return Whether it is.
 */
inline bool owned_privately(const std::filesystem::path& path, std::filesystem::file_type type) noexcept {
#if defined(_WIN32)
  std::error_code ec;
  return std::filesystem::symlink_status(path, ec).type() == type;
#else
  const mode_t format = type == std::filesystem::file_type::directory ? S_IFDIR : S_IFREG;
  struct stat status{};
  return ::lstat(path.c_str(), &status) == 0 && (status.st_mode & S_IFMT) == format && status.st_uid == ::geteuid() &&
    (status.st_mode & 077) == 0;
#endif
}

/**
 * @brief Whether a name can name a store's file: letters, digits, `-` and `_`, at most 200.
 * @param name The name.
 * @return Whether it can.
 */
inline bool names_private_file(const std::string& name) noexcept {
  return !name.empty() && name.size() <= 200 &&
    name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_") == std::string::npos;
}

/**
 * @brief Checks a store's folder or file, no link followed; none is not a fault.
 * @param path The folder or file.
 * @param type `directory` or `regular`.
 * @return What is wrong, to follow "the folder" or "the file", or null.
 */
inline const char* private_fault(const std::filesystem::path& path, std::filesystem::file_type type) {
  using std::filesystem::file_type;
  std::error_code ec;
  const auto found = std::filesystem::symlink_status(path, ec).type();
  if (found == file_type::symlink) {
    return "is a symbolic link";
  }
  if (found == file_type::none || (type == file_type::directory && found != type)) {
    return "could not be opened";
  }
  if (found == file_type::not_found || owned_privately(path, type)) {
    return nullptr;
  }
  return type == file_type::directory ?
    "is not private (owner or permissions)" :
    "is not private (owner, permissions or type)";
}

/**
 * @brief Creates a store's folder, `0700`, if it does not exist, and checks it; its parent must exist.
 * @param folder The folder.
 * @return What is wrong, to follow "the folder", or null.
 */
inline const char* prepare_private_folder(const std::filesystem::path& folder) {
#if defined(_WIN32)
  std::error_code ec;
  std::filesystem::create_directory(folder, ec);
  const bool failed = static_cast<bool>(ec);
#else
  const bool failed = ::mkdir(folder.c_str(), 0700) != 0 && errno != EEXIST;
#endif
  return failed ? "could not be created" : private_fault(folder, std::filesystem::file_type::directory);
}

/**
 * @brief Reads a store's file, checked.
 * @param file The file.
 * @param limit The most bytes a well formed file has.
 * @param text Set to the contents, empty for a larger file; left unset when there is no file.
 * @return What is wrong, to follow "the file", or null.
 */
inline const char* read_private_file(
  const std::filesystem::path& file, std::streamoff limit, std::optional<std::string>& text
) {
  if (const char* fault = private_fault(file, std::filesystem::file_type::regular)) {
    return fault;
  }
  std::ifstream in(file, std::ios::binary | std::ios::ate);
  if (!in) {
    std::error_code ec;
    const auto type = std::filesystem::symlink_status(file, ec).type();
    return type == std::filesystem::file_type::not_found ? nullptr : "could not be opened";
  }
  const std::streamoff size = in.tellg();
  std::string contents(static_cast<std::size_t>(size > 0 && size <= limit ? size : 0), '\0');
  in.seekg(0).read(contents.data(), static_cast<std::streamsize>(contents.size()));
  // libc++ reports a failed read as the end of the file, so the length is checked.
  if (size < 0 || in.gcount() != static_cast<std::streamsize>(contents.size())) {
    return "could not be read";
  }
  text = std::move(contents);
  return nullptr;
}

/**
 * @brief Writes a new file, private before its first byte, and flushes it to the disk; removed on a failure.
 * @param file The file; one that exists is an error and stays.
 * @param text The contents.
 * @return 0, or the error number.
 */
inline int write_private_file(const std::filesystem::path& file, const std::string& text) {
  std::FILE* out = std::fopen(file.string().c_str(), "wbx");
  if (out == nullptr) {
    return errno;
  }
  std::error_code ec;
  std::filesystem::permissions(file, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write, ec);
  errno = EIO; // for a failed call that sets none
  int error = ec.default_error_condition().value();
  if (
    error == 0 &&
    (std::fwrite(text.data(), 1, text.size(), out) != text.size() || !runner::journal_detail::flush_to_disk(out))
  ) {
    error = errno;
  }
  if (std::fclose(out) != 0 && error == 0) {
    error = errno;
  }
  if (error != 0) {
    std::filesystem::remove(file, ec);
  }
  return error;
}

} // namespace network
} // namespace algotradelib
