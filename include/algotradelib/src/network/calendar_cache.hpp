#pragma once

#include "../core/calendar.hpp"
#include "./folders.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace algotradelib {
namespace network {

/**
 * @brief Where blocking broker clients share a market's trading calendar, across threads and processes.
 *
 * Give one to `KisBlockingClient`: KIS asks that its holiday inquiry be made at most once a day, and one inquiry takes up to 20 pages.
 * The client reuses a stored calendar received on the same day in Seoul; see `KisBlockingClient::calendar`.
 *
 * Each function returns storage failures, rather than throwing them, as `calendar_cache_error` (an allocation can still throw).
 * Stored contents that cannot be read as a calendar are no calendar, not an error.
 * `received_at_` is stored and returned as given.
 * An implementation must allow calls from several threads at once.
 */
class CalendarCache {
public:
  virtual ~CalendarCache() = default;

  /**
   * @brief Reads the calendar stored under a name.
   * @param name The name, such as `kis-kr`.
   * @return The calendar, nothing if none is stored or it cannot be read, or the cache's error.
   */
  virtual Result<std::optional<TradingCalendar>> load(const std::string& name) = 0;

  /**
   * @brief Stores a calendar under a name, replacing what was stored.
   * @param name The name.
   * @param calendar The calendar.
   * @return The cache's error, or nothing.
   */
  virtual std::optional<BrokerError> publish(const std::string& name, const TradingCalendar& calendar) = 0;
};

/**
 * @brief Returns a calendar cache's error: `TRANSPORT`, not sent to the broker, code `calendar_cache`.
 * @param reason Fixed text.
 * @return The error.
 */
inline BrokerError calendar_cache_error(std::string_view reason) {
  BrokerError error;
  error.category_ = ErrorCategory::TRANSPORT;
  error.reached_broker_ = false;
  error.broker_code_ = "calendar_cache";
  error.message_ = std::string(reason);
  return error;
}

} // namespace network
} // namespace algotradelib

#if !defined(_WIN32)

#include <boost/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <random>
#include <system_error>
#include <utility>

namespace algotradelib {
namespace network {

/**
 * @brief A `CalendarCache` in a private folder: one file per name. POSIX only; not provided on Windows.
 *
 * The folder is created (mode `0700`) if it does not exist; its parent must.
 * For name `N` the cache keeps `N.calendar`: JSON with the format (`1`), the country, `received_at_ns` (nanoseconds since the epoch), `unreadable_days` and the days as `[YYYYMMDD, open]` pairs in their order.
 * Session hours (`TradingDay::regular_`, `extended_`) are not stored: a calendar read back has none.
 * The folder and the file must be owned by the user running the program and give no permission to group or others;
 * a cache that finds otherwise returns its error and leaves them as they were.
 * A symbolic link at the file's name is refused, and so is one at the folder's own name when the folder is given without a trailing separator.
 * A link earlier in the folder's path, or one reached through a trailing separator, is followed: avoiding both is the caller's part, and the folder and file opened must still be the user's alone.
 * A file over 256 KiB, or one that is not well formed, reads as no calendar.
 * `publish` refuses a calendar received outside what signed 64-bit nanoseconds since the epoch hold, less a day at each end (about the years 1677 to 2262).
 * A count of unreadable days larger than a signed 64-bit integer holds is stored but reads as no calendar.
 *
 * Writers take no lock: each writes a temporary file of its own, `N.calendar.<random number>.tmp`, flushes it and renames it over `N.calendar`, so a reader sees a whole file and the last writer's calendar stays.
 * A writer stopped before its rename can leave its temporary file; it is never read and may be removed.
 */
class FileCalendarCache : public CalendarCache {
public:
  /**
   * @brief Constructs a cache; nothing is created or opened until the first call.
   * @param folder The folder.
   */
  explicit FileCalendarCache(std::string folder) : folder_(std::move(folder)) {}

  /**
   * @brief Reads the name's calendar file.
   * @param name The name.
   * @return The calendar; nothing if there is no file or it is not well formed; or the cache's error.
   */
  Result<std::optional<TradingCalendar>> load(const std::string& name) override {
    if (auto error = check_folder(name)) {
      return *error;
    }
    std::optional<std::string> text;
    if (const char* fault = read_private_file(file(name), MAXIMUM_FILE, text)) {
      return calendar_cache_error(std::string("calendar cache: the file ") + fault);
    }
    return text ? parse(*text) : std::nullopt;
  }

  /**
   * @brief Replaces the name's calendar file.
   * @param name The name.
   * @param calendar The calendar.
   * @return The cache's error, or nothing; the old file is left as it was on failure.
   */
  std::optional<BrokerError> publish(const std::string& name, const TradingCalendar& calendar) override {
    const auto latest = std::chrono::duration_cast<std::chrono::system_clock::duration>(LATEST_RECEIPT);
    const auto received = calendar.received_at_.time_since_epoch();
    if (received < -latest || latest < received) {
      return calendar_cache_error("calendar cache: the receipt time is outside the range the file holds");
    }
    if (auto error = check_folder(name)) {
      return error;
    }
    if (const char* fault = private_fault(file(name), std::filesystem::file_type::regular)) {
      return calendar_cache_error(std::string("calendar cache: the file ") + fault);
    }
    const auto temporary = temporary_file(name);
    if (write_private_file(temporary, serialize(calendar)) == 0) {
      std::error_code ec;
      std::filesystem::rename(temporary, file(name), ec);
      if (!ec) {
        return std::nullopt;
      }
      std::filesystem::remove(temporary, ec);
    }
    return calendar_cache_error("calendar cache: the calendar file could not be written");
  }

private:
  friend struct FileCalendarCacheTestAccess;

  // Larger calendar files are not well formed.
  static constexpr std::streamoff MAXIMUM_FILE = 256 * 1024;
  // The receipt times the file holds, either side of the epoch: a day of margin keeps their date in Seoul within the clock's range.
  static constexpr auto LATEST_RECEIPT = std::chrono::nanoseconds::max() - std::chrono::hours(24);

  std::filesystem::path file(const std::string& name) const {
    return std::filesystem::path(folder_) / (name + ".calendar");
  }

  // Writers take no lock, so each has a name of its own.
  std::filesystem::path temporary_file(const std::string& name) const {
    return std::filesystem::path(folder_) / (name + ".calendar." + std::to_string(std::random_device()()) + ".tmp");
  }

  std::optional<BrokerError> check_folder(const std::string& name) const {
    if (!names_private_file(name)) {
      return calendar_cache_error("calendar cache: the name cannot name a file");
    }
    if (const char* fault = prepare_private_folder(folder_)) {
      return calendar_cache_error(std::string("calendar cache: the folder ") + fault);
    }
    return std::nullopt;
  }

  // Returns a country's ISO 3166 code, as the file stores it.
  static const char* country_code(Country country) noexcept {
    switch (country) {
      case Country::KR:
        return "KR";
      case Country::US:
        return "US";
    }
    return "";
  }

  // Writes the calendar's file text.
  static std::string serialize(const TradingCalendar& calendar) {
    boost::json::array days;
    days.reserve(calendar.days_.size());
    for (const auto& day : calendar.days_) {
      const std::int64_t date =
        std::int64_t{day.date_.year_} * 10000 + std::int64_t{day.date_.month_} * 100 + std::int64_t{day.date_.day_};
      days.push_back(boost::json::array{date, day.open_});
    }
    boost::json::object document;
    document["format"] = 1;
    document["country"] = country_code(calendar.country_);
    document["received_at_ns"] =
      std::chrono::duration_cast<std::chrono::nanoseconds>(calendar.received_at_.time_since_epoch()).count();
    document["unreadable_days"] = calendar.unreadable_days_;
    document["days"] = std::move(days);
    return boost::json::serialize(document);
  }

  // Reads a calendar file's text; nothing unless every field is present, of its type and in its range.
  static std::optional<TradingCalendar> parse(const std::string& text) {
    boost::system::error_code ec;
    const auto document = boost::json::parse(text, ec);
    if (ec || !document.is_object()) {
      return std::nullopt;
    }
    const auto& object = document.as_object();
    const auto* format = object.if_contains("format");
    const auto* country = object.if_contains("country");
    const auto* received = object.if_contains("received_at_ns");
    const auto* unreadable = object.if_contains("unreadable_days");
    const auto* days = object.if_contains("days");
    if (
      !format || !format->is_int64() || format->as_int64() != 1 || !country || !country->is_string() || !received ||
      !received->is_int64() || !unreadable || !unreadable->is_int64() || !days || !days->is_array()
    ) {
      return std::nullopt;
    }
    TradingCalendar calendar;
    const auto named = std::find_if(all_countries.begin(), all_countries.end(), [country](Country candidate) {
      return country->as_string() == country_code(candidate);
    });
    if (named == all_countries.end()) {
      return std::nullopt;
    }
    calendar.country_ = *named;
    const auto since_epoch = std::chrono::nanoseconds(received->as_int64());
    if (since_epoch < -LATEST_RECEIPT || LATEST_RECEIPT < since_epoch) {
      return std::nullopt;
    }
    calendar.received_at_ = std::chrono::system_clock::time_point(
      std::chrono::duration_cast<std::chrono::system_clock::duration>(since_epoch)
    );
    if (unreadable->as_int64() < 0 || static_cast<std::uint64_t>(unreadable->as_int64()) > SIZE_MAX) {
      return std::nullopt;
    }
    calendar.unreadable_days_ = static_cast<std::size_t>(unreadable->as_int64());
    calendar.days_.reserve(days->as_array().size());
    for (const auto& row : days->as_array()) {
      if (
        !row.is_array() || row.as_array().size() != 2 || !row.as_array()[0].is_int64() || !row.as_array()[1].is_bool()
      ) {
        return std::nullopt;
      }
      const auto number = row.as_array()[0].as_int64();
      if (number < 10101 || number > 99991231) {
        return std::nullopt;
      }
      const Date date{
        static_cast<int>(number / 10000),
        static_cast<unsigned>(number / 100 % 100),
        static_cast<unsigned>(number % 100),
      };
      if (!is_valid_date(date)) {
        return std::nullopt;
      }
      calendar.days_.push_back(TradingDay{date, row.as_array()[1].as_bool()});
    }
    return calendar;
  }

  std::string folder_;
};

} // namespace network
} // namespace algotradelib

#endif
