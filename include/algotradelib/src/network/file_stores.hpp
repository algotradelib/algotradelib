#pragma once

#include "./calendar_cache.hpp"
#include "./client_stores.hpp"
#include "./file_token_store.hpp"

#include <filesystem>
#include <memory>

namespace algotradelib {
namespace network {

/**
 * @brief The file stores; each makes its folder at its first use, and refuses there when it cannot.
 * @param tokens The token store's folder.
 * @param calendars The calendar cache's folder.
 * @return The stores.
 */
inline ClientStores file_stores(const std::filesystem::path& tokens, const std::filesystem::path& calendars) {
  return {std::make_shared<FileTokenStore>(tokens), std::make_shared<FileCalendarCache>(calendars)};
}

} // namespace network
} // namespace algotradelib
