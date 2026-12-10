#pragma once

#include "./journal.hpp"

#include <algotradelib/core>

#include <boost/crc.hpp>
#include <boost/json.hpp>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <io.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstring>
#endif

namespace algotradelib {
namespace runner {

namespace json = boost::json;

namespace journal_detail {

/**
 * Asks the kernel to write a file's bytes to the disk; `flush_to_disk` first pushes a stream's buffered
 * bytes out of the process.
 *
 * Two steps, because they close different windows and only the second one closes the one that
 * matters. `fflush` moves bytes out of the C library's buffer; if the process is killed after that,
 * the data still reaches the disk, because the kernel owns it. `fsync` waits for the kernel to
 * write it; if the *machine* loses power after that, the data is still there.
 *
 * **What this does not promise**, stated because the name suggests otherwise: on macOS, `fsync`
 * returns once the data reaches the drive, not once the drive has committed it to stable media.
 * `fcntl(F_FULLFSYNC)` is the stronger call and costs an order of magnitude more. The threat this
 * journal exists for is a *killed process* — `SIGKILL`, a crash, a supervisor restart — and `fflush`
 * alone already survives that. `fsync` is here to extend the guarantee to a kernel panic or a power
 * loss on every platform where it means that, and the gap on macOS is a real one an operator should
 * know about rather than a bug to be surprised by.
 */
inline bool sync_to_disk(std::FILE* handle) noexcept {
#if defined(_WIN32)
  return ::_commit(::_fileno(handle)) == 0;
#else
  return ::fsync(::fileno(handle)) == 0;
#endif
}

/**
 * Pushes a stream's buffered bytes out of the process and asks the kernel to write them: `fflush`,
 * then `sync_to_disk`. See the comment above `sync_to_disk`.
 */
inline bool flush_to_disk(std::FILE* handle) noexcept {
  return std::fflush(handle) == 0 && sync_to_disk(handle);
}

/** Returns the value of a JSON string field, or an empty string when it is absent or not one. */
/**
 * Returns whether the line carries `key` at all.
 *
 * **Presence and readability are different questions**, and `string_field`
 * answers neither on its own: it returns `""` for a key that is absent, for one
 * whose value is not a string, and for one whose value is an empty string. The
 * legacy defaults in this file are justified for the *first* of those -- a line
 * written before a field existed -- and applying them to the other two is the
 * same defect the strict readers were added to stop, wearing JSON's clothes: an
 * IOC line changed to `"time_in_force":""` or `null` reads as a day order.
 */
/**
 * Returns whether `micros` could be an instant this library wrote, on a line with or without a checksum.
 *
 * **A bound, not a check.** It catches the demonstrated case -- an `at` changed
 * to `0`, which puts the matching window at the epoch so every real row falls
 * outside it and the sweep writes `NOT_PLACED` for an order that exists -- and a
 * writer that stamps a default-constructed instant (the epoch) on a line it
 * checksums itself. It does not catch a stamp that is merely an hour wrong,
 * because nothing in a line can; on a checksummed line the checksum catches a
 * changed `at` of any value.
 *
 * The lower bound for a checksummed line is 1970-01-02, for two reasons: the
 * epoch's first day is where the damage above lands, and it is the earliest
 * `at` from which the sweep's day of slack (`history_range_for` and the
 * history reads subtract 24 hours) stays at or above `time_t` 0, which
 * Windows' `gmtime_s` needs. So a paper market's clock may run over history
 * from 1970-01-02 on. A line without a checksum, which only a file begun before
 * checksums can hold, keeps the earlier bound, 2020-01-01: no paper market
 * wrote one, and for it the bound is the only protection. What the lower
 * bound no longer catches on a checksummed line is a writer's mis-stamp after
 * the epoch's first day; such a line still has to pass its checksum.
 *
 * The upper bound, 2200-01-01, covers a paper market's dates to the end of 2100
 * and stays inside what `system_clock` holds at nanoseconds (2262): an extreme
 * value would overflow the conversion rather than merely lying.
 */
inline bool plausible_instant(std::int64_t micros, bool checksummed) noexcept {
  constexpr std::int64_t kSecondDay1970 = 86400LL * 1000000LL;
  constexpr std::int64_t kYear2020 = 1577836800LL * 1000000LL;
  constexpr std::int64_t kYear2200 = 7258118400LL * 1000000LL;
  return micros >= (checksummed ? kSecondDay1970 : kYear2020) && micros <= kYear2200;
}

inline bool has_field(const json::object& row, std::string_view key) {
  return row.if_contains(key) != nullptr;
}

/** Returns the non-empty string `key` holds, or nothing when it holds no such thing. */
inline std::optional<std::string> readable_string(const json::object& row, std::string_view key) {
  const auto value = row.if_contains(key);
  if (value == nullptr || !value->is_string() || value->as_string().empty()) {
    return std::nullopt;
  }
  return std::string(value->as_string());
}

inline std::string string_field(const json::object& row, std::string_view key) {
  const auto value = row.if_contains(key);
  if (value == nullptr || !value->is_string()) {
    return {};
  }
  return std::string(value->as_string());
}

/**
 * Returns a stable name for `country`, as written to the journal.
 *
 * The journal's own wire vocabulary, deliberately spelled out here rather than derived from the
 * enumerator order. An enum's numeric value is an implementation detail that a reordering may
 * change; a file written by yesterday's build has to be readable by today's.
 */
inline constexpr std::string_view country_name(Country country) noexcept {
  switch (country) {
    case Country::KR:
      return "KR";
    case Country::US:
      return "US";
  }
  return "";
}

static_assert(
  lists_every_value(
    all_countries,
    [](Country country) {
      return !country_name(country).empty();
    }
  ),
  "all_countries must list every Country"
);

/** Returns a stable name for `venue`, as written to the journal. */
inline constexpr std::string_view venue_name(Venue venue) noexcept {
  switch (venue) {
    case Venue::UNSPECIFIED:
      return "UNSPECIFIED";
    case Venue::KRX:
      return "KRX";
    case Venue::NXT:
      return "NXT";
    case Venue::COMBINED:
      return "COMBINED";
    case Venue::UPBIT:
      return "UPBIT";
  }
  return "";
}

/**
 * Returns the venue `text` names, or nothing when it names none this reader knows.
 *
 * The distinction matters only for the recorded **route**, and there it is the
 * difference between "the runner asked for no particular venue" and "this line
 * says something I cannot read". A damaged token, or one written by a newer
 * release, must not become the first: `UNSPECIFIED` is a positive assertion that
 * recovery confirms any row against, so reading `"NX?"` as it would let a KRX
 * lookalike clear the hold on an NXT order: silence read as confirmation.
 */
inline std::optional<Venue> known_venue_from(std::string_view text) noexcept {
  return value_named(all_venues, venue_name, text);
}

/** Returns a stable name for `side`, as written to the journal. */
inline constexpr std::string_view side_name(OrderSide side) noexcept {
  switch (side) {
    case OrderSide::BUY:
      return "BUY";
    case OrderSide::SELL:
      return "SELL";
  }
  return "";
}

static_assert(
  lists_every_value(
    all_order_sides,
    [](OrderSide side) {
      return !side_name(side).empty();
    }
  ),
  "all_order_sides must list every OrderSide"
);

/**
 * Returns a stable name for `type`, as written to the journal.
 *
 * Every writer here has a case per enumerator and no `default:`, so the library's own test and example
 * builds (`-Werror=switch`) refuse a new enumerator without a case, and `lists_every_value` refuses one
 * missing from `all_order_types`. What falls past the `switch` is not an enumerator; it is written as
 * `""`, which no reader accepts, rather than as another value's name.
 */
inline constexpr std::string_view order_type_name(OrderType type) noexcept {
  switch (type) {
    case OrderType::LIMIT:
      return "LIMIT";
    case OrderType::MARKET:
      return "MARKET";
    case OrderType::CONDITIONAL_LIMIT:
      return "CONDITIONAL_LIMIT";
    case OrderType::BEST_LIMIT:
      return "BEST_LIMIT";
    case OrderType::PRIMARY_LIMIT:
      return "PRIMARY_LIMIT";
    case OrderType::MID_PRICE:
      return "MID_PRICE";
    case OrderType::STOP_LIMIT:
      return "STOP_LIMIT";
    case OrderType::CLOSING_PRICE:
      return "CLOSING_PRICE";
    case OrderType::UNKNOWN:
      return "UNKNOWN";
  }
  return "";
}

static_assert(
  lists_every_value(
    all_order_types,
    [](OrderType type) {
      return !order_type_name(type).empty();
    }
  ),
  "all_order_types must list every OrderType"
);

/** Returns a stable name for `condition`, as written to the journal. */
inline constexpr std::string_view time_in_force_name(TimeInForce condition) noexcept {
  switch (condition) {
    case TimeInForce::DAY:
      return "DAY";
    case TimeInForce::IMMEDIATE_OR_CANCEL:
      return "IOC";
    case TimeInForce::FILL_OR_KILL:
      return "FOK";
    case TimeInForce::GOOD_TILL_CANCELLED:
      return "GTC";
    case TimeInForce::UNKNOWN:
      return "UNKNOWN";
  }
  return "";
}

static_assert(
  lists_every_value(
    all_times_in_force,
    [](TimeInForce condition) {
      return !time_in_force_name(condition).empty();
    }
  ),
  "all_times_in_force must list every TimeInForce"
);

/** Returns a stable name for `session`, as written to the journal. */
inline constexpr std::string_view order_session_name(OrderSession session) noexcept {
  switch (session) {
    case OrderSession::REGULAR:
      return "REGULAR";
    case OrderSession::OPENING_AUCTION:
      return "OPENING_AUCTION";
    case OrderSession::CLOSING_AUCTION:
      return "CLOSING_AUCTION";
    case OrderSession::PRE_MARKET:
      return "PRE_MARKET";
    case OrderSession::AFTER_HOURS:
      return "AFTER_HOURS";
    case OrderSession::AFTER_HOURS_AUCTION:
      return "AFTER_HOURS_AUCTION";
    case OrderSession::AFTER_MARKET:
      return "AFTER_MARKET";
    case OrderSession::GTP:
      return "GTP";
    case OrderSession::UNKNOWN:
      return "UNKNOWN";
  }
  return "";
}

static_assert(
  lists_every_value(
    all_order_sessions,
    [](OrderSession session) {
      return !order_session_name(session).empty();
    }
  ),
  "all_order_sessions must list every OrderSession"
);

/**
 * Strict readers for a value a journal line actually carries.
 *
 * **A field that is absent and a field that is present but unreadable are not
 * the same thing, and the lenient readers below cannot tell them apart.** An
 * absent key means the line predates the field, and the documented default is
 * then a fact about what such a line could have recorded. A present token this
 * reader cannot parse means the line says something, and guessing what turns
 * damage into evidence: `"SELL"` damaged to `"SEL?"` reads as a buy, `"IOC"` to
 * `"IO?"` reads as a day order, and `"COMBINED"` to `"COMBIN?D"` moves the
 * order to a different instrument entirely. Recovery then matches a lookalike,
 * records its id and clears the hold on an order still at the exchange.
 *
 * So the strict readers answer `std::nullopt`, and `journal_entry_from_line`
 * turns that into an entry with **no instrument at all** -- which recovery
 * already treats as a global halt rather than withholding one instrument,
 * because a guessed instrument is not the key the runner is trading under.
 */
/**
 * Returns the decimal `text` holds, or nothing when it does not hold one.
 *
 * **`Decimal64::parse` throws**, and this reader's whole contract is to survive
 * a damaged file and report it. A quantity damaged to `"1?0"` would otherwise
 * raise `std::invalid_argument` out of `read_journal_file`, out of recovery, and
 * out of the runner's startup -- so a corrupt byte in the most load-bearing
 * field in the line takes the process down instead of producing the operator
 * halt the rest of this file is built to produce.
 *
 * It is also the same failure as the unreadable enumerations beside it, wearing
 * a different coat: a value that cannot be read must make the line
 * unattributable, not decide what happens next by escaping.
 */
inline std::optional<Decimal64> known_decimal_from(std::string_view text) noexcept {
  try {
    return Decimal64::parse(text);
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

/** Returns the currency `text` names, or nothing: `Currency`'s constructor throws, as `Decimal64::parse` does. */
inline std::optional<Currency> known_currency_from(std::string_view text) noexcept {
  try {
    return Currency(text);
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

inline std::optional<Country> known_country_from(std::string_view text) noexcept {
  return value_named(all_countries, country_name, text);
}

inline std::optional<OrderSide> known_side_from(std::string_view text) noexcept {
  return value_named(all_order_sides, side_name, text);
}

inline std::optional<OrderType> known_order_type_from(std::string_view text) noexcept {
  return value_named(all_order_types, order_type_name, text);
}

inline std::optional<TimeInForce> known_time_in_force_from(std::string_view text) noexcept {
  return value_named(all_times_in_force, time_in_force_name, text);
}

inline std::optional<OrderSession> known_order_session_from(std::string_view text) noexcept {
  return value_named(all_order_sessions, order_session_name, text);
}

/** Returns the instant `micros` names, as microseconds since the epoch. */
inline std::chrono::system_clock::time_point instant_from(std::int64_t micros) noexcept {
  return std::chrono::system_clock::time_point{} + std::chrono::microseconds(micros);
}

/** Returns `value` as microseconds since the epoch. */
inline std::int64_t micros_of(std::chrono::system_clock::time_point value) noexcept {
  return std::chrono::duration_cast<std::chrono::microseconds>(value.time_since_epoch()).count();
}

/**
 * Returns the text of a `"key":"value"` pair found by scanning, or nothing when it is not there.
 *
 * Deliberate, contained crudeness. It runs on exactly one input: a final line that a parser has
 * already refused, because the process died partway through writing it. Boost.JSON cannot help
 * there — an incomplete object is not a value, and `stream_parser` will not release one — so the
 * choice is between scraping what is legible and discarding a line that may be the only record
 * that an order exists.
 *
 * It is never used on a line that parsed. Anything it returns is reported as salvaged rather than
 * as read.
 */
inline std::optional<std::string> salvage_string(std::string_view line, std::string_view key) {
  std::string needle;
  needle.reserve(key.size() + 4);
  needle += '"';
  needle.append(key);
  needle += "\":\"";
  const auto at = line.find(needle);
  if (at == std::string_view::npos) {
    return std::nullopt;
  }
  const auto begin = at + needle.size();
  // **The closing quote is the first one not escaped**, not the first one. A value holding `\"`
  // was cut short at the escape, and a symbol cut short is another symbol's key.
  auto end = begin;
  while (end < line.size() && line[end] != '"') {
    end += line[end] == '\\' ? 2 : 1;
  }
  if (end >= line.size()) {
    // The value itself was cut off mid-write. Reporting what is there would invent a symbol.
    return std::nullopt;
  }
  // Decoded as the JSON string it is, so an escape reads as the character it stands for. A value
  // whose escapes do not decode is not salvaged, for the same reason a cut-off one is not.
  boost::system::error_code error;
  const auto quoted = json::parse(line.substr(begin - 1, end - begin + 2), error);
  if (error || !quoted.is_string()) {
    return std::nullopt;
  }
  return std::string(quoted.as_string());
}

/**
 * The CRC-32 of `bytes`, which is what a journal line's `crc` member states.
 *
 * **A checksum, not a MAC, and that is the threat model.** What changes a journal line is a partial
 * write, a bad sector or an editor, and CRC-32 detects every single-byte change and every burst of up
 * to 32 bits. Someone deliberately rewriting the file can recompute any key-free digest; defending
 * against that is not what this is for.
 */
inline std::uint32_t line_checksum(std::string_view bytes) {
  boost::crc_32_type crc;
  crc.process_bytes(bytes.data(), bytes.size());
  return crc.checksum();
}

/** Renders a checksum as the eight lowercase hex digits a line carries. */
inline std::string checksum_text(std::uint32_t value) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string text(8, '0');
  for (int i = 7; i >= 0; --i) {
    text[static_cast<std::size_t>(i)] = digits[value & 0xFu];
    value >>= 4;
  }
  return text;
}

/** The member every checksummed line ends with, less its eight digits and the closing `"}`. */
inline constexpr std::string_view kChecksumMember = ",\"crc\":\"";

/** How many bytes a checksummed line's final member takes, from its comma to the closing brace. */
inline constexpr std::size_t kChecksumSuffixSize = kChecksumMember.size() + 8 + 2;

/** Returns whether `line` ends in the canonical checksum member: `,"crc":"<8 lowercase hex>"}`. */
inline bool ends_in_checksum(std::string_view line) {
  if (line.size() <= kChecksumSuffixSize) {
    return false;
  }
  const auto suffix = line.substr(line.size() - kChecksumSuffixSize);
  if (suffix.substr(0, kChecksumMember.size()) != kChecksumMember || suffix.substr(kChecksumSuffixSize - 2) != "\"}") {
    return false;
  }
  for (const char digit : suffix.substr(kChecksumMember.size(), 8)) {
    if (!((digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f'))) {
      return false;
    }
  }
  return true;
}

/**
 * Returns whether a line's canonical checksum member matches the line without it.
 *
 * The digest covers the line exactly as written with that member removed -- `{...}` -- so a reader
 * never has to reproduce the writer's formatting. Call only on a line `ends_in_checksum` accepts.
 */
inline bool checksum_matches(std::string_view line) {
  std::string body(line.substr(0, line.size() - kChecksumSuffixSize));
  body += '}';
  const auto stated = line.substr(line.size() - kChecksumSuffixSize + kChecksumMember.size(), 8);
  return checksum_text(line_checksum(body)) == stated;
}

/**
 * Every key any writer in this library has put on an entry line.
 *
 * **A key outside this set is damage**, not a field to ignore. Without the rule, one changed byte in
 * the checksum's own name -- `"crc"` to `"crd"` -- would turn a protected line into an unprotected
 * legacy one that reads as ordinary. A newer writer's key read by this release halts recovery rather
 * than being skipped, which is the conservative direction for the file that decides what is still
 * in flight.
 */
inline bool known_entry_key(std::string_view key) {
  static constexpr std::string_view known[] = {
    "id",
    "action",
    "outcome",
    "symbol",
    "country",
    "venue",
    "side",
    "type",
    "time_in_force",
    "session",
    "route",
    "quantity",
    "price",
    "trigger",
    "at",
    "at_text",
    "order_id",
    "detail",
    "requires_operator",
    "scope",
    "crc",
    "baseline",
  };
  for (const auto candidate : known) {
    if (candidate == key) {
      return true;
    }
  }
  return false;
}

/**
 * A run budget's keys (`RunRecord`), written only by a runner with one; looked up only for a key
 * `known_entry_key` does not know, so a line without them costs what it did before run budgets.
 */
inline bool run_entry_key(std::string_view key) {
  static constexpr std::string_view known[] = {
    "run",
    "ledger",
    "amount",
    "currency",
    "filled",
    "fee",
    "fee_estimated",
    "given",
    "of",
  };
  for (const auto candidate : known) {
    if (candidate == key) {
      return true;
    }
  }
  return false;
}

#if !defined(_WIN32)
/**
 * @brief Owns a file descriptor and closes it on destruction unless released.
 */
class DescriptorOwner {
public:
  /**
   * @brief Takes `descriptor`, which may be negative for none.
   * @param descriptor The descriptor.
   */
  explicit DescriptorOwner(int descriptor) noexcept : descriptor_(descriptor) {}

  /** @brief Closes the descriptor unless it was released. */
  ~DescriptorOwner() {
    if (descriptor_ >= 0) {
      ::close(descriptor_);
    }
  }

  DescriptorOwner(const DescriptorOwner&) = delete;
  DescriptorOwner& operator=(const DescriptorOwner&) = delete;

  /**
   * @brief Returns the descriptor, still owned.
   * @return The descriptor, or negative for none.
   */
  int get() const noexcept {
    return descriptor_;
  }

  /**
   * @brief Gives up ownership without closing.
   * @return The descriptor.
   */
  int release() noexcept {
    const int descriptor = descriptor_;
    descriptor_ = -1;
    return descriptor;
  }

private:
  int descriptor_;
};

/** @brief What `stat` says of a journal file: which file it is, its size, and when it last changed. */
struct FileStamp {
  /** @brief The device. */
  dev_t device_{};
  /** @brief The inode. */
  ino_t inode_{};
  /** @brief The size in bytes. */
  off_t size_{};
  /** @brief The seconds of the last modification. */
  std::int64_t modified_s_{0};
  /** @brief The nanoseconds of the last modification. */
  std::int64_t modified_ns_{0};
  /** @brief The seconds of the last status change, which no unprivileged process can set back. */
  std::int64_t changed_s_{0};
  /** @brief The nanoseconds of the last status change. */
  std::int64_t changed_ns_{0};

  /**
   * @brief Tests whether two stamps are of the same file in the same state.
   * @param other The other stamp.
   * @return `true` if every field is equal.
   */
  bool operator==(const FileStamp& other) const noexcept {
    return device_ == other.device_ && inode_ == other.inode_ && size_ == other.size_ &&
      modified_s_ == other.modified_s_ && modified_ns_ == other.modified_ns_ && changed_s_ == other.changed_s_ &&
      changed_ns_ == other.changed_ns_;
  }
};

/**
 * @brief Returns the stamp of a `stat` result.
 * @param status The result.
 * @return The stamp.
 */
inline FileStamp stamp_of(const struct stat& status) noexcept {
  FileStamp stamp;
  stamp.device_ = status.st_dev;
  stamp.inode_ = status.st_ino;
  stamp.size_ = status.st_size;
#if defined(__APPLE__)
  stamp.modified_s_ = status.st_mtimespec.tv_sec;
  stamp.modified_ns_ = status.st_mtimespec.tv_nsec;
  stamp.changed_s_ = status.st_ctimespec.tv_sec;
  stamp.changed_ns_ = status.st_ctimespec.tv_nsec;
#else
  stamp.modified_s_ = status.st_mtim.tv_sec;
  stamp.modified_ns_ = status.st_mtim.tv_nsec;
  stamp.changed_s_ = status.st_ctim.tv_sec;
  stamp.changed_ns_ = status.st_ctim.tv_nsec;
#endif
  return stamp;
}
#endif

} // namespace journal_detail

/**
 * @brief Returns the format name in a journal header's `journal` field.
 * @return `"algotradelib-order-journal"`.
 */
inline constexpr std::string_view journal_format_name() noexcept {
  return "algotradelib-order-journal";
}

/**
 * @brief Renders the header line a journal file starts with, naming its broker and account.
 * @param scope The broker and account.
 * @return The JSON line, without a newline.
 */
inline std::string journal_header_line(std::string_view scope) {
  json::object row;
  row["journal"] = std::string(journal_format_name());
  row["version"] = 1;
  row["scope"] = std::string(scope);
  // Declares that every entry after the header carries a checksum (older readers ignore the key).
  row["integrity"] = "crc32";
  return json::serialize(row);
}

/**
 * @brief Tests whether a header line declares that every entry after it carries a checksum.
 * @param line The line.
 * @return `true` if it declares `"integrity":"crc32"`.
 */
inline bool journal_header_declares_checksums(std::string_view line) {
  boost::system::error_code error;
  const auto value = json::parse(line, error);
  if (error || !value.is_object()) {
    return false;
  }
  const auto* integrity = value.as_object().if_contains("integrity");
  return integrity != nullptr && integrity->is_string() && std::string_view(integrity->as_string()) == "crc32";
}

/**
 * @brief Returns the scope a header line declares.
 * @param line The line.
 * @return The scope, or `std::nullopt` if the line is not a journal header.
 */
inline std::optional<std::string> journal_header_scope(std::string_view line) {
  boost::system::error_code error;
  const auto value = json::parse(line, error);
  if (error || !value.is_object()) {
    return std::nullopt;
  }
  const auto& row = value.as_object();
  const auto marker = row.if_contains("journal");
  if (marker == nullptr || !marker->is_string() || std::string_view(marker->as_string()) != journal_format_name()) {
    return std::nullopt;
  }
  return journal_detail::string_field(row, "scope");
}

/** @brief A journal file's bytes, and whether they could be read. */
struct JournalBytes {
  /** @brief Whether the file was read. */
  JournalReadStatus status_{JournalReadStatus::MISSING};
  /** @brief The contents; empty unless `status_` is `READ`. */
  std::string text_;
  /** @brief What went wrong, for the operator; empty on success. */
  std::string detail_;
};

namespace journal_detail {

/** Writes an order's keys, the instrument first: a torn line keeps its prefix, which salvage reads. */
inline void write_order_keys(json::object& row, const JournalEntry& entry) {
  row["country"] = std::string(journal_detail::country_name(entry.instrument_.country_));
  row["venue"] = std::string(journal_detail::venue_name(entry.instrument_.venue_));
  row["symbol"] = entry.instrument_.symbol_;
  row["side"] = std::string(journal_detail::side_name(entry.side_));
  row["type"] = std::string(journal_detail::order_type_name(entry.type_));
  row["time_in_force"] = std::string(journal_detail::time_in_force_name(entry.time_in_force_));
  row["session"] = std::string(journal_detail::order_session_name(entry.session_));
  // Distinct from `venue`, which is the instrument's identity venue. This is
  // where the order actually goes -- the binding resolves a request that named
  // no venue into the one the broker's default reaches -- and a line that omits
  // the key entirely is
  // one written before the field existed -- which is not the same as one that
  // asked for no particular venue, and recovery treats the two differently.
  if (entry.venue_) {
    row["route"] = std::string(journal_detail::venue_name(*entry.venue_));
  }
  row["quantity"] = entry.quantity_.str();
  if (entry.price_) {
    row["price"] = entry.price_->str();
  }
  // Only when present, so a line that is not a stop carries no `trigger` key and every old journal
  // reads unchanged. (Every new line ends in a `crc` member, added below; the fields before it are
  // what an earlier writer produced.)
  if (entry.trigger_price_) {
    row["trigger"] = entry.trigger_price_->str();
  }
  // Only on a serialized runner's lines, so an overlapping runner's journal reads as before.
  if (entry.baseline_) {
    row["baseline"] = entry.baseline_->str();
  }
}

/** Writes a run budget's keys (`RunRecord`), each only when present. */
inline void write_run_keys(json::object& row, const RunRecord& record) {
  row["run"] = record.run_;
  if (record.kind_) {
    row["ledger"] = std::string(run_record_kind_name(*record.kind_));
  }
  if (!record.given_.empty()) {
    row["given"] = record.given_;
  }
  if (!record.of_.empty()) {
    row["of"] = record.of_;
  }
  if (record.amount_) {
    row["amount"] = record.amount_->amount_.str();
    row["currency"] = record.amount_->currency_.str();
  }
  if (record.filled_) {
    row["filled"] = record.filled_->str();
  }
  if (record.fee_) {
    row["fee"] = record.fee_->str();
  }
  if (record.fee_estimated_) {
    row["fee_estimated"] = true;
  }
}

} // namespace journal_detail

/**
 * @brief Renders one entry as a journal line: a JSON object ending in a CRC-32 checksum member.
 * @param entry The entry.
 * @return The line, without a newline.
 */
inline std::string journal_entry_to_line(const JournalEntry& entry) {
  json::object row;
  // Ordered so that the fields a damaged line most needs to yield come first. A truncated write
  // keeps its prefix, so putting the instrument ahead of the detail text is what makes salvage
  // work in practice rather than only in principle.
  row["id"] = entry.id_;
  row["action"] = std::string(journal_action_name(entry.action_));
  row["outcome"] = std::string(journal_outcome_name(entry.outcome_));
  // A ledger record names no order, so it carries none of an order's keys: torn, it salvages to no instrument.
  const bool order = entry.action_ != JournalAction::LEDGER;
  if (order) {
    journal_detail::write_order_keys(row, entry);
  }
  // The authoritative instant, exact on every platform. `at_text` beside it is for the operator
  // reading the file with `tail`, is only second-resolution, and is never read back: one field is
  // the record and the other is the caption.
  row["at"] = journal_detail::micros_of(entry.recorded_at_);
  row["at_text"] = format_iso8601_utc(entry.recorded_at_);
  if (order && !entry.order_id_.empty()) {
    row["order_id"] = entry.order_id_;
  }
  if (!entry.detail_.empty()) {
    row["detail"] = entry.detail_;
  }
  if (entry.requires_operator_) {
    row["requires_operator"] = true;
  }
  if (!entry.scope_.empty()) {
    row["scope"] = entry.scope_;
  }
  // Only on a budgeted runner's lines, so a journal without a run budget is byte for byte as before.
  if (entry.run_) {
    journal_detail::write_run_keys(row, *entry.run_);
  }
  // **Last, and over the line as it reads without it** -- the whole object, closing brace included,
  // which the member then replaces. See `journal_detail::line_checksum` for what it detects
  // and `journal_entry_from_line` for what a line that fails it becomes.
  auto line = json::serialize(row);
  const auto checksum = journal_detail::checksum_text(journal_detail::line_checksum(line));
  line.pop_back();
  line.append(journal_detail::kChecksumMember);
  line += checksum;
  line += "\"}";
  return line;
}

/**
 * @brief Makes the entry that stands for a torn line naming no instrument.
 *
 * It is `PENDING`, operator-only and names no instrument; recovery halts all trading on it.
 *
 * @param line The torn line (quoted in the detail).
 * @return The entry.
 */
inline JournalEntry unattributable_journal_entry(std::string_view line) {
  JournalEntry entry;
  entry.id_ = "unknown~truncated";
  entry.outcome_ = JournalOutcome::PENDING;
  entry.requires_operator_ = true;
  entry.detail_ = "a truncated journal line named no instrument; something was in flight: " +
    std::string(line.substr(0, line.size() < 120 ? line.size() : 120));
  return entry;
}

namespace journal_detail {

/** A run budget's keys as a line carries them (`RunRecord`). */
struct RunKeys {
  /** Whether the line carries any of them. */
  bool present_{false};
  /** Whether one is there and cannot be read: not a string, an empty string, or a value that does not parse. */
  bool unreadable_{false};
  /** The keys read; `amount_` needs both `amount` and `currency`. */
  RunRecord record_;
  bool has_run_{false};
  bool has_amount_{false};
  bool has_currency_{false};
  bool has_fee_estimated_{false};
};

/** Reads a line's run budget keys, each strictly; see `RunKeys`. */
inline RunKeys run_keys_from(const json::object& row) {
  RunKeys keys;
  const auto text = [&](std::string_view key, std::string& out) {
    if (!has_field(row, key)) {
      return false;
    }
    keys.present_ = true;
    const auto value = readable_string(row, key);
    if (!value) {
      keys.unreadable_ = true;
      return false;
    }
    out = *value;
    return true;
  };
  const auto number = [&](std::string_view key, std::optional<Decimal64>& out) {
    std::string value;
    if (text(key, value)) {
      out = known_decimal_from(value);
      keys.unreadable_ = keys.unreadable_ || !out;
    }
  };
  keys.has_run_ = text("run", keys.record_.run_);
  std::string kind;
  if (text("ledger", kind)) {
    keys.record_.kind_ = run_record_kind_from(kind);
    keys.unreadable_ = keys.unreadable_ || !keys.record_.kind_;
  }
  text("given", keys.record_.given_);
  text("of", keys.record_.of_);
  std::optional<Decimal64> amount;
  number("amount", amount);
  keys.has_amount_ = amount.has_value();
  std::string code;
  std::optional<Currency> currency;
  if (text("currency", code)) {
    currency = known_currency_from(code);
    keys.unreadable_ = keys.unreadable_ || !currency;
  }
  keys.has_currency_ = currency.has_value();
  if (amount && currency) {
    keys.record_.amount_ = Money{*amount, *currency};
  }
  number("filled", keys.record_.filled_);
  number("fee", keys.record_.fee_);
  if (const auto estimated = row.if_contains("fee_estimated")) {
    keys.present_ = true;
    keys.has_fee_estimated_ = true;
    if (!estimated->is_bool()) {
      keys.unreadable_ = true;
    } else {
      keys.record_.fee_estimated_ = estimated->as_bool();
    }
  }
  return keys;
}

/** Whether a booking's figures are possible: none negative, and an amount exactly when something filled. */
inline bool booking_figures_hold(const RunRecord& record) {
  const auto zero = Decimal64::parse("0");
  const auto& filled = *record.filled_;
  const auto& amount = record.amount_->amount_;
  return !decimal_less(filled, zero) && !decimal_less(amount, zero) && !decimal_less(*record.fee_, zero) &&
    decimal_less(zero, filled) == decimal_less(zero, amount);
}

/**
 * Whether the run keys an order's line carries fit it: `ledger`, `given` and `of` belong to ledger lines; a
 * booking only to a run's `CONFIRMED` line, and whole (`filled`, `amount`, `currency`, `fee`); none to a
 * cancellation; no line but a ledger record is `RECORDED`.
 */
inline bool run_keys_fit_order_line(JournalAction action, JournalOutcome outcome, const RunKeys& keys) {
  const auto& record = keys.record_;
  if (
    outcome == JournalOutcome::RECORDED || (action == JournalAction::CANCEL && keys.present_) || record.kind_ ||
    !record.given_.empty() || !record.of_.empty()
  ) {
    return false;
  }
  const bool booking =
    keys.has_amount_ || keys.has_currency_ || record.filled_ || record.fee_ || keys.has_fee_estimated_;
  if (!booking) {
    return true;
  }
  return outcome == JournalOutcome::CONFIRMED && keys.has_run_ && record.filled_ && record.amount_ && record.fee_ &&
    booking_figures_hold(record);
}

/**
 * Reads a `JournalAction::LEDGER` line, or nothing: it must be `RECORDED`, carry an id, `run`, `ledger`,
 * `amount` and `currency`, no order key and no operator flag, and the keys its kind takes and no others.
 */
inline std::optional<JournalEntry> ledger_entry_from(
  const json::object& row, JournalOutcome outcome, bool marked, std::int64_t at, const RunKeys& keys
) {
  static constexpr std::string_view order_keys[] = {
    "country",
    "venue",
    "session",
    "symbol",
    "side",
    "type",
    "time_in_force",
    "route",
    "quantity",
    "price",
    "trigger",
    "baseline",
    "order_id",
  };
  for (const auto key : order_keys) {
    if (has_field(row, key)) {
      return std::nullopt;
    }
  }
  const auto id = readable_string(row, "id");
  const auto& record = keys.record_;
  if (
    outcome != JournalOutcome::RECORDED || marked || has_field(row, "requires_operator") || !id || !keys.has_run_ ||
    !record.kind_ || !record.amount_
  ) {
    return std::nullopt;
  }
  // A booking of a released placement names it and carries the booking; any other record is an amount.
  const bool holds = *record.kind_ == RunRecordKind::FILL ?
    !record.of_.empty() && record.filled_ && record.fee_ && record.given_.empty() && booking_figures_hold(record) :
    decimal_less(Decimal64::parse("0"), record.amount_->amount_) && !record.filled_ && !record.fee_ &&
      !keys.has_fee_estimated_ && record.of_.empty() && (*record.kind_ != RunRecordKind::OPEN || record.run_ == *id) &&
      (*record.kind_ == RunRecordKind::OPEN) == record.given_.empty();
  if (!holds) {
    return std::nullopt;
  }
  JournalEntry entry;
  entry.id_ = *id;
  entry.action_ = JournalAction::LEDGER;
  entry.outcome_ = outcome;
  entry.venue_.reset();
  entry.recorded_at_ = instant_from(at);
  entry.detail_ = string_field(row, "detail");
  entry.scope_ = string_field(row, "scope");
  entry.run_ = std::make_shared<const RunRecord>(record);
  return entry;
}

} // namespace journal_detail

/**
 * @brief Parses one journal line.
 * @param line The line, without its newline.
 * @return The entry, or `std::nullopt` if the line is not a readable journal entry: not JSON, its action, outcome or time missing or unreadable, its time outside 1970-01-02 to 2200-01-01 (after 2019 on a line without a checksum) unless it is an operator-only line at the epoch, an unknown field, or a checksum that does not match.
 *   If a field describing the order (symbol, country, venue, side, type, quantity, or a present condition, session, price or trigger) is missing or unreadable, the entry is operator-only, names no instrument, and its id is suffixed `~damaged`; it keeps its outcome.
 *   An unreadable route leaves the route unknown on an otherwise complete entry.
 */
inline std::optional<JournalEntry> journal_entry_from_line(std::string_view line) {
  boost::system::error_code error;
  const auto value = json::parse(line, error);
  if (error || !value.is_object()) {
    return std::nullopt;
  }
  const auto& row = value.as_object();

  const auto action = journal_action_from(journal_detail::string_field(row, "action"));
  const auto outcome = journal_outcome_from(journal_detail::string_field(row, "outcome"));
  const auto operator_only = row.if_contains("requires_operator");
  const bool marked = operator_only != nullptr && operator_only->is_bool() && operator_only->as_bool();

  const auto at = row.if_contains("at");
  // An operator-only line may carry the epoch, below the bound, and deliberately: a salvaged fragment records the epoch precisely *because* it has no timestamp, and `requires_operator_` is what stops that epoch window resolving it.
  // Repairing such a line writes it back, so rejecting the epoch here would make every repair unreadable on the next open.
  // Any other instant keeps the bound, which also keeps it inside what `system_clock` holds.
  const bool epoch = marked && at != nullptr && at->is_int64() && at->as_int64() == 0;
  if (
    !action || !outcome || at == nullptr || !at->is_int64() ||
    (!epoch && !journal_detail::plausible_instant(at->as_int64(), journal_detail::has_field(row, "crc")))
  ) {
    // A well-formed JSON object that is not a journal line. Treated as damage rather than as an
    // empty entry, because an entry with a default instrument would be a claim about an order.
    return std::nullopt;
  }

  // **A present value this reader cannot parse is damage, not a default.**
  // Each of these has a documented default for an *absent* key -- a line that
  // predates the field -- and applying that default to a token the line does
  // carry turns damage into evidence: a damaged `"SELL"` reads as a buy, a
  // damaged `"IOC"` as a day order, and a damaged `"COMBINED"` moves the entry
  // to an instrument the runner is not trading, so the ledger marks the wrong
  // key and the right one is never withheld at all.
  //
  // An unreadable value therefore produces an entry with **no instrument**,
  // which `unattributable_journal_entry` documents and recovery already turns
  // into a global halt. Marking a guessed instrument would not protect the real
  // one, because they are different keys.
  // Each field is asked two questions, because they have different answers.
  // *Is the key there?* -- if not, the line predates the field and its
  // documented default is a fact about such a line. *Is what it holds
  // readable?* -- if not, the line says something this release cannot use, and
  // guessing turns damage into evidence. `string_field` answers neither: it
  // flattens absent, non-string and empty into the same `""`.
  const auto read = [&row](std::string_view key) {
    return journal_detail::readable_string(row, key);
  };
  // Present but unusable, for any reason: not a string, an empty string, or a
  // token the reader could not parse. The first version of this asked only
  // whether the *string* was readable, which let `"IOC"` damaged to `"IO?"`
  // through -- that is a perfectly good string, and a perfectly bad condition.
  const auto unusable = [&row](std::string_view key, bool parsed) {
    return journal_detail::has_field(row, key) && !parsed;
  };

  // `std::optional::and_then` is C++23 and this library is C++17.
  const auto parsed = [&read](std::string_view key, auto reader) {
    using Result = decltype(reader(std::string_view{}));
    const auto text = read(key);
    return text ? reader(*text) : Result{};
  };

  // A `crc` member anywhere but last, or not eight lowercase hex digits, is not this writer's; one
  // that is must match the line without it -- the object with its own closing brace. See
  // `journal_detail::line_checksum`.
  const bool checksum_holds = !journal_detail::has_field(row, "crc") ||
    (journal_detail::ends_in_checksum(line) && journal_detail::checksum_matches(line));
  bool unknown_key = false;
  bool run_key = false;
  for (const auto& member : row) {
    if (!journal_detail::known_entry_key(member.key())) {
      if (journal_detail::run_entry_key(member.key())) {
        run_key = true;
      } else {
        unknown_key = true;
      }
    }
  }
  // **A line whose bytes changed is not read at all**, rather than read as a damaged entry. A damaged
  // entry carries its own outcome and an id suffixed `~damaged`, which is right for a line whose
  // *value* no longer parses -- but a damaged *terminal* line with an intact pending partner then
  // pairs with nothing, is dropped as an orphan, and the pending line stays open as an ordinary one:
  // the change was detected and then discarded before recovery decided anything. An unreadable line
  // is counted by `parse_journal_bytes` and halts recovery outright, whatever it was.
  if (!checksum_holds || unknown_key) {
    return std::nullopt;
  }

  // **A run budget's keys are read strictly**: one that is unparseable, of the wrong type, or inconsistent
  // with the line makes the whole line unreadable, so recovery halts. Never a `~damaged` entry, which a
  // damaged `CONFIRMED` would become and then be dropped as an orphan, its booking lost. Read only on a line
  // that carries one or is a ledger record, so an ordinary line pays nothing for them.
  std::optional<journal_detail::RunKeys> run;
  if (run_key || *action == JournalAction::LEDGER || *outcome == JournalOutcome::RECORDED) {
    run = journal_detail::run_keys_from(row);
    if (run->unreadable_) {
      return std::nullopt;
    }
    if (*action == JournalAction::LEDGER) {
      return journal_detail::ledger_entry_from(row, *outcome, marked, at->as_int64(), *run);
    }
    if (!journal_detail::run_keys_fit_order_line(*action, *outcome, *run)) {
      return std::nullopt;
    }
  }

  const auto symbol = read("symbol");
  const auto country = parsed("country", journal_detail::known_country_from);
  const auto venue = parsed("venue", journal_detail::known_venue_from);
  const auto side = parsed("side", journal_detail::known_side_from);
  const auto type = parsed("type", journal_detail::known_order_type_from);
  const auto condition = parsed("time_in_force", journal_detail::known_time_in_force_from);
  const auto session = parsed("session", journal_detail::known_order_session_from);
  const auto quantity = parsed("quantity", journal_detail::known_decimal_from);
  const auto price = parsed("price", journal_detail::known_decimal_from);
  const auto trigger = parsed("trigger", journal_detail::known_decimal_from);
  const auto baseline = parsed("baseline", journal_detail::known_decimal_from);

  const bool damaged =
    // Identity and the fields every complete line carries: required outright.
    // A line this reader cannot attribute to an instrument must not be
    // attributed to a guess, and `quantity` at a silent zero is a claim about
    // an order's size.
    !symbol || !country || !venue || !side || !type || !quantity ||
    // Legacy-defaulted fields: absent is fine, present and unreadable is not.
    unusable("time_in_force", condition.has_value()) || unusable("session", session.has_value()) ||
    // A price is absent for a market order and required for a basis that
    // carries one, so its presence is judged against the basis rather than
    // assumed either way.
    unusable("price", price.has_value()) ||
    // The same rule for a stop's trigger: absent on every other order and on every line written
    // before the field existed, and a present value that does not parse is damage.
    unusable("trigger", trigger.has_value()) || unusable("baseline", baseline.has_value()) ||
    // Checked above, where a changed line becomes unreadable rather than damaged; restated so the
    // condition reads whole.
    !checksum_holds || unknown_key;
  // **A price missing from a priced basis, and a cancellation with no target
  // id, are deliberately *not* damage here.** Both are lines this library's own
  // writer emits: `JournalingExecutor` appends the pending line *before* the
  // executor runs, so an order the binding then refuses locally -- a limit with
  // no price, a cancellation of a reservation whose broker id is not known --
  // has already been written by the time anyone could object. Rejecting them
  // turned an ordinary local refusal into a global halt on the next restart,
  // which is worse than the hazard the rejection was meant to close.
  //
  // The hazard is real and it lives one step later: such a line must not be
  // *resolved* on evidence it does not have. `runner::match_against` refuses to
  // conclude anything from one, which leaves it withheld for an operator while
  // its own terminal line still closes it when the refusal was ordinary.
  if (damaged) {
    // A run's line whose order cannot be read: its booking or its run would be lost with it.
    if (run && run->present_) {
      return std::nullopt;
    }
    auto unattributable = unattributable_journal_entry(line);
    const auto id = journal_detail::string_field(row, "id");
    unattributable.id_ = (id.empty() ? std::string("unknown") : id) + "~damaged";
    unattributable.action_ = *action;
    // Its own outcome, not `PENDING`. Both lines of a pair carry the same id, so
    // a damaged *terminal* line still closes its damaged pending partner --
    // forcing `PENDING` left both open and halted a runner over an instruction
    // that had already resolved.
    unattributable.outcome_ = *outcome;
    unattributable.recorded_at_ = journal_detail::instant_from(at->as_int64());
    unattributable.detail_ =
      "a journal line carries a value this release cannot read, so the order it describes cannot "
      "be identified; nothing may be traded until an operator resolves it: " +
      std::string(line.substr(0, line.size() < 160 ? line.size() : 160));
    return unattributable;
  }

  JournalEntry entry;
  entry.id_ = journal_detail::string_field(row, "id");
  entry.action_ = *action;
  entry.outcome_ = *outcome;
  entry.instrument_ = InstrumentId{*country, *venue, *symbol};
  entry.side_ = *side;
  entry.type_ = *type;
  // These two keep their documented defaults for an *absent* key only; a
  // present value that failed to parse was caught above.
  entry.time_in_force_ = condition ? *condition : TimeInForce::DAY;
  entry.session_ = session ? *session : OrderSession::REGULAR;
  // Absent key -> absent value, which is "this line predates the field" rather
  // than "no route was asked for". Recovery will not attribute a row to an
  // instruction whose route nobody recorded. The field defaults to a recorded
  // `UNSPECIFIED`, so this clears it rather than leaving the default standing.
  // An absent key means the line predates the field. An unrecognized value means
  // the line says something this reader cannot use. Both are "unknown", and
  // neither may become the `UNSPECIFIED` that recovery treats as a recorded
  // request for no venue.
  entry.venue_ = journal_detail::known_venue_from(journal_detail::string_field(row, "route"));
  // Damaged numbers land in the same place as damaged enumerations, for the
  // same reason -- and they used to land somewhere far worse, throwing out of
  // recovery entirely. See `known_decimal_from`.
  entry.quantity_ = *quantity;
  if (price) {
    entry.price_ = *price;
  }
  if (trigger) {
    entry.trigger_price_ = *trigger;
  }
  entry.baseline_ = baseline;
  entry.recorded_at_ = journal_detail::instant_from(at->as_int64());
  entry.order_id_ = journal_detail::string_field(row, "order_id");
  entry.detail_ = journal_detail::string_field(row, "detail");
  entry.requires_operator_ = marked;
  entry.scope_ = journal_detail::string_field(row, "scope");
  if (run && run->present_) {
    entry.run_ = std::make_shared<const RunRecord>(run->record_);
  }
  return entry;
}

/**
 * @brief Tests whether a journal line has a field that was written completely but cannot be read.
 *
 * Used when salvaging a torn line: a value followed by a comma was written to completion, so failing
 * to read it is damage, not the truncation that cut the line's tail.
 *
 * @param line The journal line.
 * @param key The field name.
 * @return `true` if the field is damaged.
 */
inline bool salvage_damaged(std::string_view line, std::string_view key) {
  const std::string needle = "\"" + std::string(key) + "\":";
  const auto at = line.find(needle);
  if (at == std::string_view::npos) {
    return false;
  }
  return line.find(',', at + needle.size()) != std::string_view::npos;
}

/**
 * @brief Salvages a torn final line into an entry nothing can resolve automatically.
 *
 * The entry's id is suffixed so it pairs with no `PENDING` line, its outcome is `PENDING` whatever
 * the text said, and it is operator-only. An instrument, side, type, condition or session field that
 * was written in full but cannot be read leaves no instrument; a number that cannot be read is left
 * absent (the quantity at its default) and a route unknown, and the instrument is kept.
 *
 * @param line The torn line.
 * @return The entry, or `std::nullopt` if the line does not even name a symbol.
 */
inline std::optional<JournalEntry> salvage_journal_line(std::string_view line) {
  const auto symbol = journal_detail::salvage_string(line, "symbol");
  if (!symbol || symbol->empty()) {
    return std::nullopt;
  }
  JournalEntry entry;
  // The flag that makes the promise in this comment block true. Without it the entry's missing
  // timestamp reads as the epoch, every window test passes immediately, no real row falls inside
  // the window, and the first sweep resolves it `NOT_PLACED`.
  entry.requires_operator_ = true;
  const auto id = journal_detail::salvage_string(line, "id");
  entry.id_ = (id ? *id : std::string("unknown")) + "~truncated";
  entry.action_ =
    journal_action_from(journal_detail::salvage_string(line, "action").value_or("place"))
      .value_or(JournalAction::PLACE);
  entry.outcome_ = JournalOutcome::PENDING;
  // **Absent is a default; present and unreadable is damage** -- the same rule
  // the strict reader follows, and for the same reason. A truncated line is
  // missing its *tail*, so an absent field is expected and its default is a fact
  // about what the line could have said. A field that is there and cannot be
  // read is corruption in the middle, and guessing it hands this entry a
  // different instrument than the order had: `requires_operator_` would then
  // withhold a key the runner is not trading under, while the real one stays
  // open. Such a line becomes unattributable instead, carrying no instrument at
  // all, which recovery turns into a global halt.
  // A key the truncation removed takes its default; a key that is *there* and
  // unreadable is damage, and `salvage_string` cannot tell those apart on its
  // own -- it recognizes `"key":"value"` and nothing else, so `null` and `7`
  // both read as absent.
  const auto salvaged = [&line](std::string_view key, const char* fallback) {
    const auto text = journal_detail::salvage_string(line, key);
    if (text) {
      return std::optional<std::string>(*text);
    }
    return salvage_damaged(line, key) ? std::optional<std::string>() : std::optional<std::string>(fallback);
  };
  const auto parsed = [&salvaged](std::string_view key, const char* fallback, auto reader) {
    using Result = decltype(reader(std::string_view{}));
    const auto text = salvaged(key, fallback);
    return text ? reader(*text) : Result{};
  };

  const auto country = parsed("country", "KR", journal_detail::known_country_from);
  const auto venue = parsed("venue", "UNSPECIFIED", journal_detail::known_venue_from);
  const auto side = parsed("side", "BUY", journal_detail::known_side_from);
  const auto type = parsed("type", "UNKNOWN", journal_detail::known_order_type_from);
  const auto condition = parsed("time_in_force", "DAY", journal_detail::known_time_in_force_from);
  const auto session = parsed("session", "REGULAR", journal_detail::known_order_session_from);
  if (!country || !venue || !side || !type || !condition || !session) {
    auto unattributable = unattributable_journal_entry(line);
    unattributable.id_ = entry.id_;
    unattributable.detail_ =
      "a truncated journal line carries a value this release cannot read, so the order it "
      "describes cannot be identified; nothing may be traded until an operator resolves it: " +
      std::string(line.substr(0, line.size() < 160 ? line.size() : 160));
    return unattributable;
  }
  entry.instrument_ = InstrumentId{*country, *venue, *symbol};
  entry.side_ = *side;
  entry.type_ = *type;
  entry.time_in_force_ = *condition;
  entry.session_ = *session;
  entry.venue_ = journal_detail::known_venue_from(journal_detail::salvage_string(line, "route").value_or(""));
  if (const auto quantity = journal_detail::salvage_string(line, "quantity")) {
    // A truncated line's last field is routinely half-written, so an unparseable
    // number here is expected rather than exceptional -- and it must not throw
    // out of a salvage path that exists to survive exactly this.
    if (const auto value = journal_detail::known_decimal_from(*quantity)) {
      entry.quantity_ = *value;
    }
  }
  if (const auto price = journal_detail::salvage_string(line, "price")) {
    if (const auto value = journal_detail::known_decimal_from(*price)) {
      entry.price_ = *value;
    }
  }
  if (const auto trigger = journal_detail::salvage_string(line, "trigger")) {
    if (const auto value = journal_detail::known_decimal_from(*trigger)) {
      entry.trigger_price_ = *value;
    }
  }
  entry.detail_ = "recovered from a truncated journal line; only an operator can resolve it";
  return entry;
}

/**
 * @brief Reads a journal file's bytes, without opening it for appending.
 * @param path The file.
 * @return The bytes and `READ`; `MISSING` if there is no file (a first start, nothing owed); or
 *   `UNREADABLE` if it exists and could not be opened or read to the end.
 */
inline JournalBytes read_journal_bytes(const std::string& path) {
  JournalBytes bytes;
  errno = 0;
  std::unique_ptr<std::FILE, int (*)(std::FILE*)> handle(std::fopen(path.c_str(), "rb"), [](std::FILE* file) {
    return file ? std::fclose(file) : 0;
  });
  if (handle == nullptr) {
    if (errno == ENOENT) {
      bytes.status_ = JournalReadStatus::MISSING;
      return bytes;
    }
    // Every other reason -- a permission the process does not have, a directory where a file was
    // expected, a device error -- means the file exists and its contents are unknown. Reporting
    // that as "no journal" is how a process claims a path holding its predecessor's in-flight
    // orders and then trades on an empty ledger.
    bytes.status_ = JournalReadStatus::UNREADABLE;
    bytes.detail_ = "the order journal at " + path + " exists and could not be opened for reading";
    return bytes;
  }

  char buffer[4096];
  while (const auto read = std::fread(buffer, 1, sizeof(buffer), handle.get())) {
    bytes.text_.append(buffer, read);
  }
  if (std::ferror(handle.get()) != 0) {
    // A read that stopped partway looks exactly like an ordinary end of file to the loop above, so
    // the truncated tail it produces would be a fiction about where the journal ends.
    bytes.status_ = JournalReadStatus::UNREADABLE;
    bytes.detail_ = "the order journal at " + path + " could not be read to the end";
    bytes.text_.clear();
    return bytes;
  }
  bytes.status_ = JournalReadStatus::READ;
  return bytes;
}

namespace journal_detail {

/** @brief What a parse carries from one line to the next, beyond what the replay itself records. */
struct ParseCarry {
  /** @brief Whether a checksummed entry line, or a header declaring checksums, has been read. */
  bool seen_checksum_{false};
};

/**
 * @brief Parses every complete line of `text` into `replay`, after the lines already in it.
 *
 * Parsing a text in two parts, the first ending in a newline, gives the same replay as parsing it
 * whole: the header rules read the replay, and `carry` holds the rest.
 *
 * @param text The bytes.
 * @param replay The replay the lines are added to.
 * @param carry The state carried between lines.
 * @return The offset just past the last newline; the bytes after it are a torn tail.
 */
inline std::size_t parse_complete_lines(std::string_view text, JournalReplay& replay, ParseCarry& carry) {
  std::size_t begin = 0;
  while (begin < text.size()) {
    const auto end = text.find('\n', begin);
    if (end == std::string_view::npos) {
      break;
    }
    const std::string_view line(text.data() + begin, end - begin);
    begin = end + 1;
    // **An empty line, or a header anywhere but first, is damage.** This writer produces neither: every
    // append is one non-empty line and its newline, and the header is written once, before anything
    // else. Skipping them was how an entry overwritten by a bare newline, or by a copy of the header,
    // vanished from recovery with nothing counted -- a changed line removed rather than detected.
    const auto unreadable = [&replay](const char* why) {
      ++replay.unreadable_lines_;
      if (replay.detail_.empty()) {
        replay.detail_ = why;
      }
    };
    if (line.empty()) {
      unreadable("the journal contains an empty line, which this library never writes");
      continue;
    }
    if (auto scope = journal_header_scope(line)) {
      if (replay.has_header_ || !replay.entries_.empty() || replay.unreadable_lines_ > 0) {
        unreadable(
          "the journal contains a header after its first line, which this library never "
          "writes"
        );
        continue;
      }
      // Not an instruction and not damage. Recorded so an opener can check ownership before it
      // writes anything at all.
      replay.has_header_ = true;
      replay.scope_ = std::move(*scope);
      // A header that declares checksums protects every entry after it, the first one included.
      carry.seen_checksum_ = carry.seen_checksum_ || journal_header_declares_checksums(line);
      continue;
    }
    const bool checksummed = ends_in_checksum(line);
    if (carry.seen_checksum_ && !checksummed) {
      // **This writer never puts a checksum-less line after a checksummed one, or after a header that
      // declares checksums**, so this is a protected line that lost its checksum -- damage that removed
      // the whole member, which the line's own reader cannot tell from a line written before checksums
      // existed. Only the first checksummed line of a file begun by an earlier release is left without
      // this protection; see `journal_header_line`.
      ++replay.unreadable_lines_;
      if (replay.detail_.empty()) {
        replay.detail_ =
          "a journal line without a checksum follows a checksummed one, so it was changed after it "
          "was written";
      }
      continue;
    }
    carry.seen_checksum_ = carry.seen_checksum_ || checksummed;
    if (auto entry = journal_entry_from_line(line)) {
      replay.entries_.push_back(std::move(*entry));
    } else {
      // A complete line that is not a journal entry. Not expected from this writer, so it means
      // the file was edited or written by something else, or a repair was interrupted; counted
      // rather than ignored, and recovery halts on it.
      ++replay.unreadable_lines_;
      if (replay.detail_.empty()) {
        replay.detail_ = "the journal contains a line this library did not write";
      }
    }
  }
  return begin;
}

/**
 * @brief Adds a torn final line to `replay`: salvaged as an operator-only entry, or the entry
 *   `unattributable_journal_entry` makes when it names no instrument.
 * @param tail The bytes after the last newline; not empty.
 * @param replay The replay.
 */
inline void parse_torn_tail(std::string_view tail, JournalReplay& replay) {
  // Everything after the last newline is a write that never finished. This is the whole reason
  // the format is line-oriented, and dropping it silently would defeat the feature.
  replay.truncated_tail_ = true;
  if (auto salvaged = salvage_journal_line(tail)) {
    replay.detail_ = "the final journal line was truncated; it named " + salvaged->instrument_.symbol_ +
      " and is treated as unresolved";
    replay.entries_.push_back(std::move(*salvaged));
  } else {
    replay.detail_ = "the final journal line was truncated and named no instrument; something was in flight";
    // The same entry a writer's repair appends for this tail, so recovery halts on it whether or
    // not the file was repaired, and whatever else is open beside it.
    replay.entries_.push_back(unattributable_journal_entry(tail));
  }
}

/**
 * @brief Parses a journal's bytes into an empty `replay`, as `parse_journal_bytes` does.
 * @param bytes The bytes and read status; a status other than `READ` is passed through.
 * @param replay The replay, empty.
 * @param carry The state carried between lines, as the last complete line left it.
 * @return Whether the bytes were read and end in a newline (no torn tail).
 */
inline bool parse_bytes_into(const JournalBytes& bytes, JournalReplay& replay, ParseCarry& carry) {
  replay.status_ = bytes.status_;
  if (bytes.status_ != JournalReadStatus::READ) {
    replay.detail_ = bytes.detail_;
    return false;
  }
  const std::string_view text(bytes.text_);
  const auto parsed = parse_complete_lines(text, replay, carry);
  if (parsed < text.size()) {
    parse_torn_tail(text.substr(parsed), replay);
    return false;
  }
  return true;
}

} // namespace journal_detail

/**
 * @brief Parses a journal's bytes, salvaging a torn final line.
 *
 * Unparsed lines are counted and a torn last line is salvaged as an operator-only entry: the
 * instruction it names, or, when it names no instrument, the entry `unattributable_journal_entry`
 * makes, on which recovery halts all trading. An empty line, or a header that is not the first line,
 * counts as damage.
 *
 * @param bytes The bytes and read status; a status other than `READ` is passed through.
 * @return The replay.
 */
inline JournalReplay parse_journal_bytes(const JournalBytes& bytes) {
  JournalReplay replay;
  journal_detail::ParseCarry carry;
  journal_detail::parse_bytes_into(bytes, replay, carry);
  return replay;
}

/**
 * @brief Reads and parses a journal file.
 * @param path The file.
 * @return The replay; see `read_journal_bytes` and `parse_journal_bytes`.
 */
inline JournalReplay read_journal_file(const std::string& path) {
  return parse_journal_bytes(read_journal_bytes(path));
}

/**
 * @brief The order journal on disk: one JSON object per line, appended and flushed to disk
 *   (`fsync`) before `append` returns.
 *
 * A write cut short loses only the last line, which shows as missing its newline. Read it with
 * `tail`. The file starts with a header naming its broker and account; opening a file that belongs
 * to another account is refused.
 *
 * On POSIX, opening takes an exclusive `flock` on the file, so a second journal on the same file (in
 * any process) is refused and a program built on it starts nothing. The lock is on the open file,
 * not the path: deleting or renaming the file while it is open lets another journal create and lock
 * a new file at the same path, so do not rotate an active journal. It ends when the process exits,
 * unless a forked child still holds the descriptor (it is closed on `exec`, not on `fork`).
 * Keep the journal on a local disk (`flock` and `fsync` over NFS are unreliable). Windows takes no
 * lock. A flushed line survives a killed process everywhere; on macOS `fsync` does not guarantee it
 * survives a power loss. Two journals at different paths for one account are not detected.
 *
 * `replay()` keeps what it read, so the parsed journal stays in memory while the journal is open. On
 * POSIX a later call reads only the lines appended since, when the file's device, inode, size and
 * modification and status-change times show that only this journal wrote to it; a change by another
 * program between two calls makes it read the whole file. A change by another program that leaves all
 * of them as they were (within the file system's timestamp resolution), or that happens during one of
 * this journal's own writes (an in-place write, or a truncation), is read at the next whole read, which
 * a newly opened journal always does.
 *
 * Lines are stamped with the clock the journal's writer is given, and a line whose instant lies outside
 * 1970-01-02 to 2200-01-01 reads as damage (see `journal_entry_from_line`). So a paper market's clock may
 * run over history from 1970-01-02 on; earlier history is not supported.
 */
class FileJournal {
public:
  /**
   * @brief Opens a journal file for appending, creating it if absent.
   *
   * Never throws for an open failure: check `open()` and `rejection()`. A torn last line left by a
   * killed predecessor is repaired first (see `repaired()`).
   *
   * @param path The file.
   * @param scope The broker and account, such as `"kis:live:12345678-01"`; must not be empty.
   */
  FileJournal(std::string path, std::string scope)
  : path_(std::move(path)), scope_(std::move(scope)), handle_(nullptr, &closer) {
    if (scope_.empty()) {
      // An unnamed journal could not tell another account's file from its own.
      rejection_ = "an order journal must name the broker and account it belongs to";
      return;
    }
#if defined(_WIN32)
    if (!claim_file()) {
      return;
    }
    repair_torn_tail();
    handle_.reset(std::fopen(path_.c_str(), "ab"));
#else
    // Locked before anything reads or repairs the file, and on the descriptor that becomes the
    // write handle: the lock lives exactly as long as `open()` is true, and moving the journal moves
    // it with the handle. Every refusal or exception below closes the descriptor (a held lock
    // outliving a failed open would refuse this program's own retry), until the handle takes it.
    journal_detail::DescriptorOwner descriptor(::open(path_.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0666));
    if (descriptor.get() < 0) {
      const int error = errno;
      rejection_ = "the journal at " + path_ + " could not be opened (" + std::strerror(error) + ")";
      return;
    }
    if (!lock(descriptor.get())) {
      return;
    }
    if (!claim_file()) {
      return;
    }
    repair_torn_tail();
    handle_.reset(::fdopen(descriptor.get(), "ab"));
    if (open()) {
      descriptor.release();
    } else {
      const int error = errno;
      rejection_ = "the journal at " + path_ + " could not be opened for appending (" + std::strerror(error) + ")";
    }
#endif
    if (!open()) {
      return;
    }
    if (needs_header_ && !write_header()) {
      return;
    }
    if (!pending_repair_.empty()) {
      finish_repair();
    }
  }

  /**
   * @brief Tests whether the journal opened.
   * @return `true` if it is open for appending.
   */
  bool open() const noexcept {
    return handle_ != nullptr;
  }

  /**
   * @brief Returns what opening had to repair: a torn last line is terminated and a salvaged entry
   *   written beside it.
   * @return The description, or empty if nothing was wrong.
   */
  const std::string& repaired() const noexcept {
    return repaired_;
  }

  /**
   * @brief Returns the file's path.
   * @return The path.
   */
  const std::string& path() const noexcept {
    return path_;
  }

  /**
   * @brief Returns the journal's broker and account.
   * @return The scope.
   */
  const std::string& scope() const noexcept {
    return scope_;
  }

  /**
   * @brief Returns why the journal refused to open.
   *
   * The file holds another account's records, has no header, or cannot be read; another writer
   * holds its lock (POSIX); the lock could not be taken; the file could not be opened; a torn last
   * line could not be repaired; or the scope is empty.
   *
   * @return The reason, or empty if it opened.
   */
  const std::string& rejection() const noexcept {
    return rejection_;
  }

  /**
   * @brief Appends one entry and flushes it to disk.
   *
   * The journal's own scope replaces the entry's.
   *
   * @param entry The entry.
   * @return `true` if the line was written whole and flushed.
   */
  bool append(const JournalEntry& entry) {
    if (!open()) {
      return false;
    }
    auto stamped = entry;
    // Overwritten: the journal owns the scope.
    stamped.scope_ = scope_;
    auto line = journal_entry_to_line(stamped);
    line += '\n';
    note_write_begins();
    const auto written = std::fwrite(line.data(), 1, line.size(), handle_.get());
    if (written != line.size() || std::fflush(handle_.get()) != 0) {
      forget_kept();
      return false;
    }
    // Stamped before `fsync`, which changes neither the size nor the times, so the stamp spans only
    // this journal's own write.
    note_write_ended(line.size());
    if (!journal_detail::sync_to_disk(handle_.get())) {
      forget_kept();
      return false;
    }
    return true;
  }

  /**
   * @brief Reads the journal back.
   *
   * The result is kept by the journal: it stays valid until the next call, or until the journal is
   * moved or destroyed, and `append` does not change it. So do not call `replay()` while still using
   * an earlier result, and do not call it from two threads at once. On POSIX only the lines appended
   * since the last call are read and parsed, when the file shows that only this journal wrote to it;
   * otherwise, and always on Windows, the whole file is.
   *
   * @return The replay, reporting anything that could not be read.
   */
  const JournalReplay& replay() const {
#if !defined(_WIN32)
    if (continuable_ && open() && continue_replay()) {
      return kept_;
    }
#endif
    read_whole();
    return kept_;
  }

private:
  // Reads and parses the whole file into the kept replay, and on POSIX keeps a stamp of it when a later
  // call may continue from it: the file was read whole, ends in a newline, and did not change while it
  // was read. The path need not be the file this journal writes to (a rotated journal): the stamp is
  // then of another inode, so this journal's next append finds it changed (`note_write_begins`).
  //
  // The old replay is released before the file is read, so a miss holds no more than one replay and
  // the file's bytes at once.
  void read_whole() const {
#if defined(_WIN32)
    kept_ = JournalReplay{};
    kept_ = read_journal_file(path_);
#else
    continuable_ = false;
    kept_ = JournalReplay{};
    carry_ = journal_detail::ParseCarry{};
    struct stat before{};
    const bool stated = ::stat(path_.c_str(), &before) == 0;
    const auto bytes = read_journal_bytes(path_);
    if (!journal_detail::parse_bytes_into(bytes, kept_, carry_) || !stated) {
      return;
    }
    struct stat after{};
    const auto stamp = journal_detail::stamp_of(before);
    if (
      ::stat(path_.c_str(), &after) != 0 || !(stamp == journal_detail::stamp_of(after)) ||
      static_cast<std::size_t>(stamp.size_) != bytes.text_.size()
    ) {
      return;
    }
    stamp_ = stamp;
    parsed_to_ = bytes.text_.size();
    continuable_ = true;
#endif
  }

#if !defined(_WIN32)
  // Continues the kept replay over what this journal appended since it was read, and returns whether it
  // could. It can only when the path's stamp is the one kept: the file read, then only this journal's
  // own appends (see `note_write_ended`). Anything else -- another writer, a truncated, replaced or
  // deleted file, a read that came back short -- is left to `read_whole`.
  bool continue_replay() const {
    struct stat now{};
    if (::stat(path_.c_str(), &now) != 0 || !(journal_detail::stamp_of(now) == stamp_)) {
      return false;
    }
    const auto size = static_cast<std::size_t>(now.st_size);
    if (size == parsed_to_) {
      return true;
    }
    if (size < parsed_to_) {
      return false;
    }
    journal_detail::DescriptorOwner reader(::open(path_.c_str(), O_RDONLY | O_CLOEXEC));
    if (reader.get() < 0) {
      return false;
    }
    std::string appended(size - parsed_to_, '\0');
    std::size_t got = 0;
    while (got < appended.size()) {
      const auto read =
        ::pread(reader.get(), &appended[got], appended.size() - got, static_cast<off_t>(parsed_to_ + got));
      if (read < 0 && errno == EINTR) {
        continue;
      }
      if (read <= 0) {
        return false;
      }
      got += static_cast<std::size_t>(read);
    }
    struct stat read_status{};
    if (
      appended.back() != '\n' || ::fstat(reader.get(), &read_status) != 0 ||
      !(journal_detail::stamp_of(read_status) == stamp_)
    ) {
      return false;
    }
    // Cleared first: a parse that throws leaves the next call reading the whole file.
    continuable_ = false;
    journal_detail::parse_complete_lines(appended, kept_, carry_);
    parsed_to_ = size;
    continuable_ = true;
    return true;
  }
#endif

  // Before this journal writes: if the file is no longer as the kept replay last saw it, something else
  // wrote to it, and the stamp taken after this write must not stand for it.
  void note_write_begins() {
#if !defined(_WIN32)
    struct stat now{};
    if (continuable_ && (::fstat(::fileno(handle_.get()), &now) != 0 || !(journal_detail::stamp_of(now) == stamp_))) {
      continuable_ = false;
    }
#endif
  }

  // After this journal's write of `written` bytes reached the kernel: the bytes past the parsed offset are
  // its own, so the stamp now is what the next `replay()` must find. A file that did not grow by at least
  // the line (another program truncated it during the write) is left to a whole read.
  void note_write_ended([[maybe_unused]] std::size_t written) {
#if !defined(_WIN32)
    struct stat now{};
    if (continuable_) {
      if (
        ::fstat(::fileno(handle_.get()), &now) == 0 &&
        static_cast<std::size_t>(now.st_size) >= static_cast<std::size_t>(stamp_.size_) + written
      ) {
        stamp_ = journal_detail::stamp_of(now);
      } else {
        continuable_ = false;
      }
    }
#endif
  }

  // A write that failed leaves the file in a state no stamp describes.
  void forget_kept() noexcept {
#if !defined(_WIN32)
    continuable_ = false;
#endif
  }

  // Returns whether this journal may write to the file, deciding ownership from the header alone.
  //
  // **The header, not the records, and that distinction is the fix.** Reading ownership from the
  // records leaves a hole exactly where it matters most: the scope is one field among many on a
  // record, so a process killed partway through writing the *first* instruction leaves a file whose
  // only line is torn and unscoped. Another account could then open the path, repair that line into
  // its own journal, and reconcile the first account's instruction against its own rows.
  //
  // A header is written before any instruction is contemplated, so it is complete or the file is
  // empty. Three cases, and the third is the strict one:
  //
  // - **Empty or absent.** Ours to claim; the header is written before the first append.
  // - **Header present.** The scopes must agree.
  // - **Non-empty with no header.** Refused. Something else wrote this file, or it predates the
  //   format, and either way its ownership cannot be established -- which is not a question to
  //   guess at while holding a file that may name another account's live orders.
  bool claim_file() {
    const auto replay = read_journal_file(path_);
    if (!replay.readable()) {
      // Opening for *append* can succeed on a file that cannot be read -- a write-only file is the
      // plain case -- so without this the journal would claim a path whose contents it has never
      // seen, write a header into it, and report nothing owed.
      rejection_ = replay.detail_.empty() ? "the journal at " + path_ + " exists and cannot be read" : replay.detail_;
      return false;
    }
    const bool empty =
      !replay.has_header_ && replay.entries_.empty() && replay.unreadable_lines_ == 0 && !replay.truncated_tail_;
    if (empty) {
      needs_header_ = true;
      return true;
    }
    if (!replay.has_header_) {
      rejection_ = "the journal at " + path_ + " has no header, so the account it belongs to cannot be established";
      return false;
    }
    if (replay.scope_ != scope_) {
      rejection_ = "the journal at " + path_ + " belongs to " + replay.scope_ + ", not to " + scope_;
      return false;
    }
    return true;
  }

  // Writes and flushes the header, before any instruction can be recorded.
  bool write_header() {
    auto line = journal_header_line(scope_);
    line += '\n';
    const auto written = std::fwrite(line.data(), 1, line.size(), handle_.get());
    if (written != line.size() || !journal_detail::flush_to_disk(handle_.get())) {
      handle_.reset();
      rejection_ = "the journal header at " + path_ + " could not be written";
      return false;
    }
    needs_header_ = false;
    return true;
  }

  // Closes a stream, tolerating the null a failed open leaves behind.
  static void closer(std::FILE* handle) noexcept {
    if (handle != nullptr) {
      std::fclose(handle);
    }
  }

  // Reads the file and works out what a torn final line needs, without writing anything yet.
  //
  // Split from the writing half because the file must be inspected *before* it is opened for
  // appending: once a stream is in append mode, everything written goes to the end, which is
  // precisely what must not happen until the fragment is terminated.
  void repair_torn_tail() {
    const auto replay = read_journal_file(path_);
    if (!replay.truncated_tail_) {
      return;
    }
    const auto tail = read_torn_tail(path_);
    auto salvaged = salvage_journal_line(tail);
    pending_repair_ =
      salvaged ? journal_entry_to_line(*salvaged) : journal_entry_to_line(unattributable_journal_entry(tail));
    repaired_ = salvaged ?
      "a torn final line was terminated and salvaged as " + salvaged->instrument_.symbol_ :
      "a torn final line was terminated; it named no instrument";
  }

  // Terminates the fragment and appends the record that stands for it, durably.
  void finish_repair() {
    // The newline first and on its own: it is what turns the fragment into a complete -- if
    // unreadable -- line, so that the record written next is a line of its own rather than a
    // continuation of a half-written one.
    std::string repair = "\n";
    repair += pending_repair_;
    repair += '\n';
    const auto written = std::fwrite(repair.data(), 1, repair.size(), handle_.get());
    if (written != repair.size() || !journal_detail::flush_to_disk(handle_.get())) {
      // The repair itself failed, so the file is still torn. Refusing to be open is the only safe
      // answer: a caller that cannot journal must not trade, and `open()` is how it finds out.
      handle_.reset();
      repaired_ = "a torn final line could not be repaired";
      rejection_ = "the journal at " + path_ + " ends in a torn line that could not be repaired";
      return;
    }
    pending_repair_.clear();
  }

#if !defined(_WIN32)
  // Takes the writer's lock on `descriptor`, or says in `rejection_` why it could not.
  bool lock(int descriptor) {
    if (::flock(descriptor, LOCK_EX | LOCK_NB) == 0) {
      return true;
    }
    const int error = errno;
    rejection_ = error == EWOULDBLOCK ?
      "the journal at " + path_ +
        " is already open for writing, in another process or another "
        "FileJournal (one journal, one writer)" :
      "the journal at " + path_ + " could not be locked (" + std::strerror(error) +
        "), so a second writer could not be refused";
    return false;
  }
#endif

  // Returns the text after the file's last newline, which is the fragment a kill left behind.
  static std::string read_torn_tail(const std::string& path) {
    std::unique_ptr<std::FILE, void (*)(std::FILE*)> reader(std::fopen(path.c_str(), "rb"), &closer);
    if (reader == nullptr) {
      return {};
    }
    std::string text;
    char buffer[4096];
    while (const auto read = std::fread(buffer, 1, sizeof(buffer), reader.get())) {
      text.append(buffer, read);
    }
    const auto last = text.rfind('\n');
    return last == std::string::npos ? text : text.substr(last + 1);
  }

  std::string path_;
  std::string scope_;
  std::unique_ptr<std::FILE, void (*)(std::FILE*)> handle_;
  std::string pending_repair_;
  std::string repaired_;
  std::string rejection_;
  bool needs_header_{false};
  // What `replay()` last returned.
  mutable JournalReplay kept_;
#if !defined(_WIN32)
  // The parser's state after the kept replay's last line, how many bytes it covers, the file's stamp
  // as this journal last saw it, and whether a later `replay()` may continue from it.
  mutable journal_detail::ParseCarry carry_;
  mutable std::size_t parsed_to_{0};
  mutable journal_detail::FileStamp stamp_;
  mutable bool continuable_{false};
#endif
};

} // namespace runner
} // namespace algotradelib
