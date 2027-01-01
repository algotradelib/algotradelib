#pragma once

#include <filesystem>
#include <string>
#include <system_error>

namespace algotradelib {

/**
 * @brief Returns a path as text for a message, not for opening the file: UTF-8 on Windows, the path's own bytes
 *   elsewhere.
 * @param path The path.
 * @return The text; on Windows a fixed text when the name has no UTF-8 form.
 */
inline std::string path_text(const std::filesystem::path& path) {
#if defined(_WIN32)
  try {
    const auto text = path.u8string();
    return std::string(text.begin(), text.end());
  } catch (const std::system_error&) {
    return "(a name that cannot be shown)";
  }
#else
  return path.native();
#endif
}

} // namespace algotradelib
