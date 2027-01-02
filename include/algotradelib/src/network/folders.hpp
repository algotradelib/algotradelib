#pragma once

#include "../core/path_text.hpp" // for the callers of user_folder()
#include "../runner/files.hpp"

#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#include "./folders_windows.hpp"
#else
#include "./folders_posix.hpp"
#endif

namespace algotradelib {
namespace network {

/**
 * @brief A user's folder for one kind of file: `$<variable>/<relative>` when that is absolute, else
 *   `$HOME/<below_home>/<relative>` (`$LOCALAPPDATA/<relative>` on Windows).
 * @param variable The variable, such as `XDG_CACHE_HOME`.
 * @param below_home The folder in the user's home, such as `.cache`.
 * @param relative The folder's path in it.
 * @return The folder, or none when neither variable is absolute.
 */
inline std::optional<std::filesystem::path> user_folder(
  const char* variable, const std::filesystem::path& below_home, const std::filesystem::path& relative
) {
  const std::pair<const char*, std::filesystem::path> places[] = {
    {variable, {}},
    folders_detail::user_place(below_home),
  };
  for (const auto& [name, below] : places) {
    const auto* value = folders_detail::variable(name);
    if (value != nullptr && std::filesystem::path(value).is_absolute()) {
      return (std::filesystem::path(value) / below / relative).lexically_normal();
    }
  }
  return std::nullopt;
}

/**
 * @brief A folder in the user's cache: `user_folder` with `XDG_CACHE_HOME` and `.cache`.
 * @param relative The folder's path in the cache, such as `algotradelib/tokens`.
 * @return The folder, or none when neither variable is absolute.
 */
inline std::optional<std::filesystem::path> cache_folder(const std::filesystem::path& relative) {
  return user_folder("XDG_CACHE_HOME", ".cache", relative);
}

/** @brief The folder in the user's cache that every program shares; a tool's own files go in one of another name. */
inline constexpr std::string_view SHARED_CACHE = "algotradelib";

/**
 * @brief The user's folder of broker access tokens, which every program shares: at some brokers a second token for a
 *   key ends the first.
 * @return `tokens` in `SHARED_CACHE`.
 */
inline std::optional<std::filesystem::path> token_folder() {
  return cache_folder(std::filesystem::path(SHARED_CACHE) / "tokens");
}

/**
 * @brief The user's folder of market calendars, which every program shares.
 * @return `calendars` in `SHARED_CACHE`.
 */
inline std::optional<std::filesystem::path> calendar_folder() {
  return cache_folder(std::filesystem::path(SHARED_CACHE) / "calendars");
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
  if (found == file_type::not_found || owned_privately(path, type)) {
    return nullptr;
  }
  if (found == file_type::none || (type == file_type::directory && found != type)) {
    return "could not be opened";
  }
  return type == file_type::directory ?
    "is not private (owner or permissions)" :
    "is not private (owner, permissions or type)";
}

/**
 * @brief Creates a store's folder with `make_private_folders` and checks it.
 * @param folder The folder.
 * @return What is wrong, to follow "the folder", or null.
 */
inline const char* prepare_private_folder(const std::filesystem::path& folder) {
  const bool created = make_private_folders(folder) == 0;
  const char* fault = private_fault(folder, std::filesystem::file_type::directory);
  return fault != nullptr || created ? fault : "could not be created";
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
  std::FILE* out = folders_detail::create_file(file);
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
