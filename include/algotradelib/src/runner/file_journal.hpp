#pragma once

#include "../core/path_text.hpp"
#include "./files.hpp"
#include "./journal.hpp"

#include <algotradelib/core>

#include <boost/crc.hpp>
#include <boost/json.hpp>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace algotradelib {
namespace runner {

namespace json = boost::json;

namespace journal_detail {

/**
 * @brief Whether `micros` could be an instant this library wrote.
 *
 * From 1970-01-02, or 2020-01-01 on a line without a checksum, to 2200-01-01. The epoch's first day is out: a sweep
 * subtracts 24 hours, which must stay at or above `time_t` 0.
 */
inline bool plausible_instant(std::int64_t micros, bool checksummed) noexcept {
  constexpr std::int64_t kSecondDay1970 = 86400LL * 1000000LL;
  constexpr std::int64_t kYear2020 = 1577836800LL * 1000000LL;
  constexpr std::int64_t kYear2200 = 7258118400LL * 1000000LL;
  return micros >= (checksummed ? kSecondDay1970 : kYear2020) && micros <= kYear2200;
}

/** @brief Whether the line carries `key` at all, readable or not. */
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

/** @brief The value of a JSON string field, or an empty string when it is absent or not one. */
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

/** @brief The decimal `text` holds, or nothing; a damaged field must not throw out of recovery. */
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
  // The closing quote is the first one not escaped.
  auto end = begin;
  while (end < line.size() && line[end] != '"') {
    end += line[end] == '\\' ? 2 : 1;
  }
  if (end >= line.size()) {
    // The value was cut off mid-write.
    return std::nullopt;
  }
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
  // Where the order goes, not the instrument's venue. Left out when unknown, which is not `UNSPECIFIED`.
  if (entry.venue_) {
    row["route"] = std::string(journal_detail::venue_name(*entry.venue_));
  }
  row["quantity"] = entry.quantity_.str();
  if (entry.price_) {
    row["price"] = entry.price_->str();
  }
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
  // The order matters: a torn line keeps its prefix, so the instrument comes before the detail text.
  row["id"] = entry.id_;
  row["action"] = std::string(journal_action_name(entry.action_));
  row["outcome"] = std::string(journal_outcome_name(entry.outcome_));
  // A ledger record names no order, so it carries none of an order's keys: torn, it salvages to no instrument.
  const bool order = entry.action_ != JournalAction::LEDGER;
  if (order) {
    journal_detail::write_order_keys(row, entry);
  }
  // In microseconds. `at_text` is for a person and is never read back.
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
  // Last: the checksum covers the line as it reads without this member.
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
  // An operator-only line may carry the epoch: a salvaged fragment has no time, and a repair writes it back.
  const bool epoch = marked && at != nullptr && at->is_int64() && at->as_int64() == 0;
  if (
    !action || !outcome || at == nullptr || !at->is_int64() ||
    (!epoch && !journal_detail::plausible_instant(at->as_int64(), journal_detail::has_field(row, "crc")))
  ) {
    return std::nullopt;
  }

  // An absent key takes its default. A value that is there and unreadable is damage: the entry then names no
  // instrument, and recovery halts.
  const auto read = [&row](std::string_view key) {
    return journal_detail::readable_string(row, key);
  };
  const auto unusable = [&row](std::string_view key, bool parsed) {
    return journal_detail::has_field(row, key) && !parsed;
  };

  // `std::optional::and_then` is C++23 and this library is C++17.
  const auto parsed = [&read](std::string_view key, auto reader) {
    using Result = decltype(reader(std::string_view{}));
    const auto text = read(key);
    return text ? reader(*text) : Result{};
  };

  // A `crc` member must come last, be eight lowercase hex digits, and match the line without it.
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
  // Unreadable, not damaged: a damaged terminal line would pair with nothing and be dropped as an orphan.
  if (!checksum_holds || unknown_key) {
    return std::nullopt;
  }

  // Unreadable for the same reason: a damaged `CONFIRMED` would be dropped, and its booking with it.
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
    // Required on every complete line.
    !symbol || !country || !venue || !side || !type || !quantity ||
    // Absent is fine from here on; present and unreadable is not.
    unusable("time_in_force", condition.has_value()) || unusable("session", session.has_value()) ||
    // A market order has no price.
    unusable("price", price.has_value()) ||
    // Only a stop has a trigger.
    unusable("trigger", trigger.has_value()) || unusable("baseline", baseline.has_value()) ||
    // Already refused above; restated so that the condition reads whole.
    !checksum_holds || unknown_key;
  // A limit without a price, or a cancellation without a target id, is not damage: the pending line is written before
  // the executor can refuse it.
  if (damaged) {
    // A run's line whose order cannot be read: its booking or its run would be lost with it.
    if (run && run->present_) {
      return std::nullopt;
    }
    auto unattributable = unattributable_journal_entry(line);
    const auto id = journal_detail::string_field(row, "id");
    unattributable.id_ = (id.empty() ? std::string("unknown") : id) + "~damaged";
    unattributable.action_ = *action;
    // Its own outcome, so that a damaged terminal line still closes its damaged pending partner.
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
  entry.time_in_force_ = condition ? *condition : TimeInForce::DAY;
  entry.session_ = session ? *session : OrderSession::REGULAR;
  // An absent or unrecognized route is unknown, never `UNSPECIFIED`, which records that no venue was asked for.
  entry.venue_ = journal_detail::known_venue_from(journal_detail::string_field(row, "route"));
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
  // Without this the missing time reads as the epoch, and the first sweep would resolve the entry `NOT_PLACED`.
  entry.requires_operator_ = true;
  const auto id = journal_detail::salvage_string(line, "id");
  entry.id_ = (id ? *id : std::string("unknown")) + "~truncated";
  entry.action_ =
    journal_action_from(journal_detail::salvage_string(line, "action").value_or("place"))
      .value_or(JournalAction::PLACE);
  entry.outcome_ = JournalOutcome::PENDING;
  // An absent key takes its default, since a torn line loses its tail; one that is there and unreadable makes the line
  // unattributable. `salvage_string` returns nothing for both.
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
    // Often half-written in a torn line; it must not throw.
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
inline JournalBytes read_journal_bytes(const std::filesystem::path& path) {
  JournalBytes bytes;
  errno = 0;
  const auto handle = journal_detail::open_reader(path);
  if (handle == nullptr) {
    if (errno == ENOENT) {
      bytes.status_ = JournalReadStatus::MISSING;
      return bytes;
    }
    // Not the same as no journal: the file exists and may hold orders in flight.
    bytes.status_ = JournalReadStatus::UNREADABLE;
    bytes.detail_ = "the order journal at " + path_text(path) + " exists and could not be opened for reading";
    return bytes;
  }

  char buffer[4096];
  while (const auto read = std::fread(buffer, 1, sizeof(buffer), handle.get())) {
    bytes.text_.append(buffer, read);
  }
  if (std::ferror(handle.get()) != 0) {
    // A read error looks like the end of the file to the loop above.
    bytes.status_ = JournalReadStatus::UNREADABLE;
    bytes.detail_ = "the order journal at " + path_text(path) + " could not be read to the end";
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
    // This writer produces no empty line and no second header, so either is damage.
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
      replay.has_header_ = true;
      replay.scope_ = std::move(*scope);
      // A header that declares checksums protects every entry after it, the first one included.
      carry.seen_checksum_ = carry.seen_checksum_ || journal_header_declares_checksums(line);
      continue;
    }
    const bool checksummed = ends_in_checksum(line);
    if (carry.seen_checksum_ && !checksummed) {
      // A line without a checksum after a checksummed one has lost it: damage.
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
  replay.truncated_tail_ = true;
  if (auto salvaged = salvage_journal_line(tail)) {
    replay.detail_ = "the final journal line was truncated; it named " + salvaged->instrument_.symbol_ +
      " and is treated as unresolved";
    replay.entries_.push_back(std::move(*salvaged));
  } else {
    replay.detail_ = "the final journal line was truncated and named no instrument; something was in flight";
    // The same entry a writer's repair appends, so recovery halts whether or not the file was repaired.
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
inline JournalReplay read_journal_file(const std::filesystem::path& path) {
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
 * Opening takes an exclusive lock on the file, so a second journal on the same file (in
 * any process) is refused and a program built on it starts nothing. The lock is on the open file,
 * not the path: deleting or renaming the file while it is open lets another journal create and lock
 * a new file at the same path, so do not rotate an active journal. It ends when the process exits,
 * unless a forked child still holds the descriptor (it is closed on `exec`, not on `fork`).
 * Keep the journal on a local disk (`flock` and `fsync` over NFS are unreliable). A flushed line
 * survives a killed process everywhere; on macOS `fsync` does not guarantee it survives a power loss.
 * Two journals at different paths for one account are not detected.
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
   * @param path The file; on Windows, make the path of a name outside ASCII from a wide string.
   * @param scope The broker and account, such as `"kis:live:12345678-01"`; must not be empty.
   */
  FileJournal(std::filesystem::path path, std::string scope) : path_(std::move(path)), scope_(std::move(scope)) {
    if (scope_.empty()) {
      rejection_ = "an order journal must name the broker and account it belongs to";
      return;
    }
    // Locked before anything reads or repairs the file. Every refusal below must close the stream: a lock still held
    // would refuse this program's own retry.
    auto writer = journal_detail::open_writer(path_, journal_detail::WriterMode::APPEND);
    if (writer.stream_ == nullptr) {
      rejection_ = refusal(writer.fault_, writer.error_);
      return;
    }
    if (!claim_file()) {
      return;
    }
    repair_torn_tail();
    handle_ = std::move(writer.stream_);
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
  const std::filesystem::path& path() const noexcept {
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
   * holds its lock; the lock could not be taken; the file could not be opened; a torn last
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
    // Stamped before the sync, which changes neither the size nor the times.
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
    if (continuable_ && open() && continue_replay()) {
      return kept_;
    }
    read_whole();
    return kept_;
  }

private:
  /**
   * @brief Reads and parses the whole file into the kept replay, and notes whether a later call may continue from it.
   */
  void read_whole() const {
    continuable_ = false;
    kept_ = JournalReplay{};
    carry_ = journal_detail::ParseCarry{};
    const auto before = journal_detail::file_stamp(path_);
    const auto bytes = read_journal_bytes(path_);
    if (!journal_detail::parse_bytes_into(bytes, kept_, carry_) || !before) {
      return;
    }
    const auto after = journal_detail::file_stamp(path_);
    if (!after || !(*before == *after) || static_cast<std::size_t>(before->size_) != bytes.text_.size()) {
      return;
    }
    stamp_ = *before;
    parsed_to_ = bytes.text_.size();
    continuable_ = true;
  }

  /**
   * @brief Continues the kept replay over what this journal appended since. Returns `false` if anything else changed
   *   the file.
   */
  bool continue_replay() const {
    const auto now = journal_detail::file_stamp(path_);
    if (!now || !(*now == stamp_)) {
      return false;
    }
    const auto size = static_cast<std::size_t>(now->size_);
    if (size == parsed_to_) {
      return true;
    }
    if (size < parsed_to_) {
      return false;
    }
    std::string appended(size - parsed_to_, '\0');
    const auto read = journal_detail::read_from(path_, parsed_to_, appended);
    if (!read || appended.back() != '\n' || !(*read == stamp_)) {
      return false;
    }
    // Cleared first: a parse that throws leaves the next call reading the whole file.
    continuable_ = false;
    journal_detail::parse_complete_lines(appended, kept_, carry_);
    parsed_to_ = size;
    continuable_ = true;
    return true;
  }

  /** @brief Drops the kept stamp if something else changed the file; call before a write. */
  void note_write_begins() {
    if (!continuable_) {
      return;
    }
    const auto now = journal_detail::file_stamp(handle_.get());
    continuable_ = now && *now == stamp_;
  }

  /** @brief Moves the kept stamp past this journal's own write of `written` bytes; call after the write. */
  void note_write_ended(std::size_t written) {
    if (!continuable_) {
      return;
    }
    const auto now = journal_detail::file_stamp(handle_.get());
    if (now && static_cast<std::size_t>(now->size_) >= static_cast<std::size_t>(stamp_.size_) + written) {
      stamp_ = *now;
    } else {
      continuable_ = false;
    }
  }

  /** @brief Makes the next `replay()` read the whole file. */
  void forget_kept() noexcept {
    continuable_ = false;
  }

  /**
   * @brief Returns whether this journal may write to the file: it is empty, or its header names this scope. A file with
   *   content and no header is refused: a torn first record names no scope, so the file may be another account's.
   */
  bool claim_file() {
    const auto replay = read_journal_file(path_);
    if (!replay.readable()) {
      // A write-only file opens for append, but its contents are unknown.
      rejection_ =
        replay.detail_.empty() ? "the journal at " + path_text(path_) + " exists and cannot be read" : replay.detail_;
      return false;
    }
    const bool empty =
      !replay.has_header_ && replay.entries_.empty() && replay.unreadable_lines_ == 0 && !replay.truncated_tail_;
    if (empty) {
      needs_header_ = true;
      return true;
    }
    if (!replay.has_header_) {
      rejection_ =
        "the journal at " + path_text(path_) + " has no header, so the account it belongs to cannot be established";
      return false;
    }
    if (replay.scope_ != scope_) {
      rejection_ = "the journal at " + path_text(path_) + " belongs to " + replay.scope_ + ", not to " + scope_;
      return false;
    }
    return true;
  }

  /** @brief Writes and flushes the header, before any instruction is recorded. */
  bool write_header() {
    auto line = journal_header_line(scope_);
    line += '\n';
    const auto written = std::fwrite(line.data(), 1, line.size(), handle_.get());
    if (written != line.size() || !journal_detail::flush_to_disk(handle_.get())) {
      handle_.reset();
      rejection_ = "the journal header at " + path_text(path_) + " could not be written";
      return false;
    }
    needs_header_ = false;
    return true;
  }

  /**
   * @brief Works out what a torn final line needs, before anything is appended to the file; `finish_repair` writes it.
   */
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

  /** @brief Terminates the torn line and appends the record that stands for it, durably. */
  void finish_repair() {
    // The newline first: it ends the fragment, so that the record is a line of its own.
    std::string repair = "\n";
    repair += pending_repair_;
    repair += '\n';
    const auto written = std::fwrite(repair.data(), 1, repair.size(), handle_.get());
    if (written != repair.size() || !journal_detail::flush_to_disk(handle_.get())) {
      handle_.reset();
      repaired_ = "a torn final line could not be repaired";
      rejection_ = "the journal at " + path_text(path_) + " ends in a torn line that could not be repaired";
      return;
    }
    pending_repair_.clear();
  }

  /** @brief Says why the journal's file could not be opened for this writer. */
  std::string refusal(journal_detail::WriterFault fault, int error) const {
    const std::string file = "the journal at " + path_text(path_);
    const std::string reason = std::string(" (") + std::strerror(error) + ")";
    switch (fault) {
      case journal_detail::WriterFault::HELD_ELSEWHERE:
        return file +
          " is already open for writing, in another process or another FileJournal (one journal, one writer)";
      case journal_detail::WriterFault::NOT_LOCKED:
        return file + " could not be locked" + reason + ", so a second writer could not be refused";
      case journal_detail::WriterFault::NO_STREAM:
        return file + " could not be opened for appending" + reason;
      case journal_detail::WriterFault::NOT_OPENED:
        break;
    }
    return file + " could not be opened" + reason;
  }

  /** @brief Returns the text after the file's last newline. */
  static std::string read_torn_tail(const std::filesystem::path& path) {
    const auto reader = journal_detail::open_reader(path);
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

  std::filesystem::path path_;
  std::string scope_;
  journal_detail::Stream handle_;
  std::string pending_repair_;
  std::string repaired_;
  std::string rejection_;
  bool needs_header_{false};
  /** @brief What `replay()` last returned. */
  mutable JournalReplay kept_;
  /** @brief The parser's state after the kept replay's last line. */
  mutable journal_detail::ParseCarry carry_;
  /** @brief How many bytes the kept replay covers. */
  mutable std::size_t parsed_to_{0};
  mutable journal_detail::FileStamp stamp_;
  /** @brief Whether a later `replay()` may continue from the kept one. */
  mutable bool continuable_{false};
};

} // namespace runner
} // namespace algotradelib
