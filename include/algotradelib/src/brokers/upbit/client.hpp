#pragma once

#include "./auth.hpp"
#include "./config.hpp"

#include "../../core/broker_session.hpp"
#include "../../core/calendar.hpp"
#include "../../core/instrument.hpp"
#include "../../core/market_data.hpp"
#include "../../core/types.hpp"
#include "../../network/http_client.hpp"
#include "../../network/token_store.hpp"
#include "../common/adapter.hpp"

#include <boost/asio/io_context.hpp>
#include <boost/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace algotradelib::upbit {

// https://docs.upbit.com/kr/reference/api-overview

/** @brief Upbit's tag, naming the broker. */
struct Broker {
  /** @brief The broker's name. */
  static constexpr std::string_view name = "upbit";
};

/** @brief The Upbit account selector, which is empty: the keys name the account. */
struct UpbitAccount {
  /**
   * @brief Reads a stored login; nothing in it selects an account, so it only checks the text is a JSON object.
   * @param text The login document.
   * @param origin What the error message calls the source; not a secret.
   * @throws std::runtime_error if the text is not a JSON object.
   */
  void from_json_text(std::string_view text, const std::string& origin) {
    boost::system::error_code ec;
    const auto value = json::parse(text, ec);
    if (ec || !value.is_object()) {
      throw std::runtime_error("Upbit login " + origin + " is not a JSON object");
    }
  }

  /**
   * @brief Compares two selectors; always equal, since one key pair drives one account.
   * @return `true`.
   */
  friend bool operator==(const UpbitAccount&, const UpbitAccount&) {
    return true;
  }
};

/** @brief Upbit's acknowledgement of a placement or cancellation. */
struct UpbitOrderAck {
  /** @brief The order's UUID. */
  std::string order_id_;
  /** @brief The `identifier` Upbit echoed, if any. */
  std::optional<std::string> client_order_id_;
  /** @brief When the acknowledgement arrived, on this machine's clock. */
  std::chrono::system_clock::time_point received_at_;
};

/** @brief A cancellation of one whole order. */
struct UpbitAmendment {
  /** @brief The order's UUID. */
  std::string order_id_;
};

namespace detail {

/** @brief The smallest order total in a KRW market, in won (`docs/krw-market-info.md`). */
inline constexpr std::int64_t min_order_total = 5000;

/** @brief The largest order total, in won (`new-order.md`'s error sample). */
inline constexpr std::int64_t max_order_total = 1000000000;

/** @brief The most characters an `identifier` may have. */
inline constexpr std::size_t identifier_limit = 64;

/** @brief Rows per page of open orders. */
inline constexpr int open_page_size = 100;

/** @brief The most pages of open orders read before the listing is refused. */
inline constexpr int open_page_budget = 50;

/** @brief Candles per request. */
inline constexpr int candle_page_size = 200;

/** @brief The most candle pages one paged read follows. */
inline constexpr int candle_page_budget = 100;

/** @brief The most rows of one closed-order page. */
inline constexpr int history_limit = 1000;

/** @brief The widest closed-order window, in days. */
inline constexpr int history_window_days = 7;

/** @brief How long a 418 that states no positive wait holds every request. */
inline constexpr std::chrono::seconds ban_hold{60};

/** @brief The longest wait a 418 or 429 is believed to state; a longer one is held for this long. */
inline constexpr std::chrono::seconds longest_hold{86400};

/**
 * @brief A refusal before any request.
 * @param code The code.
 * @param message The message.
 * @return An `INVALID_ARGUMENT` error, not sent.
 */
inline BrokerError refusal(std::string code, std::string message) {
  BrokerError error;
  error.category_ = ErrorCategory::INVALID_ARGUMENT;
  error.reached_broker_ = false;
  error.broker_code_ = std::move(code);
  error.message_ = "Upbit: " + std::move(message);
  return error;
}

/**
 * @brief Whether a symbol is a KRW market, `KRW-` and 1 to 15 capitals or digits.
 * @param symbol The symbol.
 * @return `true` if it is.
 */
inline bool krw_market(std::string_view symbol) {
  return symbol.size() > 4 && symbol.size() <= 19 && symbol.substr(0, 4) == "KRW-" &&
    symbol.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789", 4) == std::string_view::npos;
}

/**
 * @brief The identity of a KRW market.
 * @param symbol The symbol, such as `KRW-ETH`.
 * @return `Country::KR`, `Venue::UNSPECIFIED`, the symbol.
 */
inline InstrumentId instrument_of(std::string symbol) {
  return InstrumentId{Country::KR, Venue::UNSPECIFIED, std::move(symbol)};
}

/**
 * @brief Refuses an identity that is not a KRW market.
 * @param instrument The identity.
 * @return The refusal, or none.
 */
inline std::optional<BrokerError> unsupported_instrument(const InstrumentId& instrument) {
  if (
    instrument.country_ != Country::KR || instrument.venue_ != Venue::UNSPECIFIED || !krw_market(instrument.symbol_)
  ) {
    return refusal(
      "instrument_unsupported",
      "the adapter takes KRW markets: Country::KR, Venue::UNSPECIFIED and a symbol such as "
      "KRW-ETH"
    );
  }
  return std::nullopt;
}

/**
 * @brief Whether a text is a UUID in its 36-character form.
 * @param id The text.
 * @return `true` if it is.
 */
inline bool valid_uuid(std::string_view id) {
  if (id.size() != 36) {
    return false;
  }
  for (std::size_t i = 0; i < id.size(); ++i) {
    const char ch = id[i];
    const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
    const bool hex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
    if (dash ? ch != '-' : !hex) {
      return false;
    }
  }
  return true;
}

/**
 * @brief The refusal of a reference that is not a UUID.
 * @return The refusal.
 */
inline BrokerError invalid_reference() {
  return refusal("invalid_reference", "an Upbit order reference is one UUID");
}

/**
 * @brief Whether an `identifier` is 1 to 64 letters, digits, `-`, `_`, `.`, `~` or `:`.
 * @param id The identifier.
 * @return `true` if it is.
 */
inline bool valid_identifier(std::string_view id) {
  return !id.empty() && id.size() <= identifier_limit &&
    id.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.~:") ==
    std::string_view::npos;
}

/**
 * @brief The KRW price grid in force since 2025-07-31 (`docs/krw-market-info.md`); per-pair exceptions not modelled.
 * @return The rule.
 */
inline PriceRule price_rule() {
  PriceRule rule;
  rule.kind_ = PriceRule::Kind::STATED;
  rule.source_ = "Upbit KRW market order price units, policy of 2025-07-31 (docs.upbit.com krw-market-info)";
  rule.bands_ = {
    TickBand{Decimal64::parse("0"), Decimal64::parse("0.00000001")},
    TickBand{Decimal64::parse("0.00001"), Decimal64::parse("0.0000001")},
    TickBand{Decimal64::parse("0.0001"), Decimal64::parse("0.000001")},
    TickBand{Decimal64::parse("0.001"), Decimal64::parse("0.00001")},
    TickBand{Decimal64::parse("0.01"), Decimal64::parse("0.0001")},
    TickBand{Decimal64::parse("0.1"), Decimal64::parse("0.001")},
    TickBand{Decimal64::parse("1"), Decimal64::parse("0.01")},
    TickBand{Decimal64::parse("10"), Decimal64::parse("0.1")},
    TickBand{Decimal64::parse("100"), Decimal64::parse("1")},
    TickBand{Decimal64::parse("5000"), Decimal64::parse("5")},
    TickBand{Decimal64::parse("10000"), Decimal64::parse("10")},
    TickBand{Decimal64::parse("50000"), Decimal64::parse("50")},
    TickBand{Decimal64::parse("100000"), Decimal64::parse("100")},
    TickBand{Decimal64::parse("500000"), Decimal64::parse("500")},
    TickBand{Decimal64::parse("1000000"), Decimal64::parse("1000")},
  };
  return rule;
}

/**
 * @brief Checks an order against the shapes the adapter sends, before any request; the session's `validate_place`
 *   and the client's `place_order` both call it.
 *
 * Sent: a limit that is good till cancelled, immediate or cancel, or fill or kill, with a price on the grid and a
 * total from 5,000 to 1,000,000,000 won; a `DAY` market sell. Upbit has no day order, so a `DAY` limit is sent as its
 * resting limit, which stays until filled or cancelled. Everything else is refused, a notional order first.
 *
 * @param order The order.
 * @return The refusal, or none.
 */
inline std::optional<BrokerError> validate_order(const OrderRequest& order) {
  if (auto refused = broker_detail::unsupported_notional(order)) {
    return refused;
  }
  if (auto refused = unsupported_instrument(order.instrument_)) {
    return refused;
  }
  if (order.venue_ != Venue::UNSPECIFIED) {
    return refusal("venue_unsupported", "Upbit takes no route; leave the venue unspecified");
  }
  if (order.session_ != OrderSession::REGULAR) {
    return refusal("session_unsupported", "Upbit has one continuous session");
  }
  if (order.trigger_price_) {
    return refusal("order_type_unsupported", "the adapter sends no stop orders, so no trigger price");
  }
  if (order.side_ != OrderSide::BUY && order.side_ != OrderSide::SELL) {
    return refusal("invalid_side", "an order is a buy or a sell");
  }
  if (order.client_order_id_ && !valid_identifier(*order.client_order_id_)) {
    return refusal("invalid_identifier", "an identifier is 1 to 64 letters, digits, -, _, ., ~ or :");
  }
  const auto quantity = decimal_normalized(order.quantity_);
  if (quantity.coefficient() <= 0 || quantity.scale() > 8) {
    return refusal("invalid_quantity", "a quantity is positive with at most 8 decimals");
  }
  if (order.type_ == OrderType::MARKET) {
    if (order.side_ == OrderSide::BUY) {
      return refusal("market_buy_unsupported", "Upbit sizes a market buy in won, which the adapter does not send");
    }
    if (order.time_in_force_ != TimeInForce::DAY) {
      return refusal("time_in_force_unsupported", "a market sell is sent as DAY only");
    }
    if (order.price_) {
      return refusal("invalid_price", "a market sell carries no price");
    }
    return std::nullopt;
  }
  if (order.type_ != OrderType::LIMIT) {
    return refusal("order_type_unsupported", "the adapter sends limit orders and market sells only");
  }
  if (
    order.time_in_force_ != TimeInForce::DAY && order.time_in_force_ != TimeInForce::GOOD_TILL_CANCELLED &&
    order.time_in_force_ != TimeInForce::IMMEDIATE_OR_CANCEL && order.time_in_force_ != TimeInForce::FILL_OR_KILL
  ) {
    return refusal(
      "time_in_force_unsupported",
      "an Upbit limit is DAY (sent resting), GOOD_TILL_CANCELLED, IMMEDIATE_OR_CANCEL or FILL_OR_KILL"
    );
  }
  if (!order.price_ || decimal_normalized(*order.price_).coefficient() <= 0) {
    return refusal("invalid_price", "a limit order needs a positive price");
  }
  const auto on_grid = price_rule().on_tick(*order.price_);
  if (!on_grid || !*on_grid) {
    return refusal("off_tick", "the price is not on Upbit's KRW grid");
  }
  const auto total = decimal_multiply(decimal_normalized(*order.price_), quantity);
  if (!total) {
    return refusal("invalid_total", "the order total cannot be computed");
  }
  if (decimal_less(*total, Decimal64(min_order_total, 0)) || decimal_less(Decimal64(max_order_total, 0), *total)) {
    return refusal("order_total_out_of_range", "an order total is 5,000 to 1,000,000,000 won");
  }
  return std::nullopt;
}

/**
 * @brief The fields of a create request for an order `validate_order` accepts, in the order they are sent and
 *   signed; every one carries `smp_type=cancel_taker`, so a crossing order of the account's own cancels this one.
 * @param order The order.
 * @return The fields, or the refusal.
 */
inline Result<Fields> order_fields(const OrderRequest& order) {
  if (auto refused = validate_order(order)) {
    return Result<Fields>(std::move(*refused));
  }
  const bool limit = order.type_ == OrderType::LIMIT;
  Fields fields{
    {"market", order.instrument_.symbol_},
    {"side", order.side_ == OrderSide::BUY ? "bid" : "ask"},
    {"volume", decimal_normalized(order.quantity_).str()},
  };
  if (limit) {
    fields.emplace_back("price", decimal_normalized(*order.price_).str());
  }
  fields.emplace_back("ord_type", limit ? "limit" : "market");
  if (order.time_in_force_ == TimeInForce::IMMEDIATE_OR_CANCEL) {
    fields.emplace_back("time_in_force", "ioc");
  } else if (order.time_in_force_ == TimeInForce::FILL_OR_KILL) {
    fields.emplace_back("time_in_force", "fok");
  }
  if (order.client_order_id_) {
    fields.emplace_back("identifier", *order.client_order_id_);
  }
  fields.emplace_back("smp_type", "cancel_taker");
  return Result<Fields>(std::move(fields));
}

/**
 * @brief Whether a text is exactly one JSON number: `-?(0|[1-9][0-9]*)(.[0-9]+)?([eE][+-]?[0-9]+)?`.
 * @param text The text.
 * @return `true` if it is.
 */
inline bool json_number(std::string_view text) {
  std::size_t i = 0;
  const auto digits = [&] {
    const auto from = i;
    while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
      ++i;
    }
    return i - from;
  };
  if (i < text.size() && text[i] == '-') {
    ++i;
  }
  const auto from = i;
  const auto whole = digits();
  if (whole == 0 || (whole > 1 && text[from] == '0')) {
    return false;
  }
  if (i < text.size() && text[i] == '.') {
    ++i;
    if (digits() == 0) {
      return false;
    }
  }
  if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
    ++i;
    if (i < text.size() && (text[i] == '+' || text[i] == '-')) {
      ++i;
    }
    if (digits() == 0) {
      return false;
    }
  }
  return i == text.size();
}

/**
 * @brief Reads a JSON number's text, with an exponent, as a decimal.
 * @param text The text, such as `1.5E-4`.
 * @return The value.
 * @throws std::invalid_argument or std::out_of_range when it is not exactly one JSON number or does not fit.
 */
inline Decimal64 decimal_text(std::string_view text) {
  if (!json_number(text)) {
    throw std::invalid_argument("not a number");
  }
  const auto e = text.find_first_of("eE");
  if (e == std::string_view::npos) {
    return Decimal64::parse(text);
  }
  const auto exponent_text = std::string(text.substr(e + 1));
  if (exponent_text.empty() || exponent_text.size() > 4) {
    throw std::invalid_argument("bad exponent");
  }
  const int exponent = std::stoi(exponent_text);
  std::string mantissa(text.substr(0, e));
  const bool negative = !mantissa.empty() && mantissa.front() == '-';
  if (negative) {
    mantissa.erase(0, 1);
  }
  auto dot = mantissa.find('.');
  std::string digits = mantissa;
  if (dot != std::string::npos) {
    digits.erase(dot, 1);
  } else {
    dot = mantissa.size();
  }
  long point = static_cast<long>(dot) + exponent;
  if (point < -40 || point > 40 || digits.empty()) {
    throw std::out_of_range("exponent out of range");
  }
  if (point <= 0) {
    digits.insert(0, static_cast<std::size_t>(-point) + 1, '0');
    point = 1;
  }
  while (static_cast<long>(digits.size()) < point) {
    digits += '0';
  }
  digits.insert(static_cast<std::size_t>(point), ".");
  return Decimal64::parse((negative ? "-" : "") + digits);
}

/**
 * @brief Parses a reply with every number kept as its text (as a string), so no price passes through a double.
 * @param body The reply body.
 * @return The value.
 * @throws std::runtime_error when the body is not JSON.
 */
inline json::value parse_exact(std::string_view body) {
  boost::system::error_code valid;
  static_cast<void>(json::parse(body, valid));
  if (valid) {
    throw std::runtime_error("the reply is not JSON");
  }
  std::string text;
  text.reserve(body.size() + 64);
  bool in_string = false;
  for (std::size_t i = 0; i < body.size(); ++i) {
    const char ch = body[i];
    if (in_string) {
      text += ch;
      if (ch == '\\' && i + 1 < body.size()) {
        text += body[++i];
      } else if (ch == '"') {
        in_string = false;
      }
      continue;
    }
    if (ch == '"') {
      in_string = true;
      text += ch;
    } else if (ch == '-' || (ch >= '0' && ch <= '9')) {
      const auto end = body.find_first_not_of("0123456789+-.eE", i);
      const auto stop = end == std::string_view::npos ? body.size() : end;
      text += '"';
      text.append(body.substr(i, stop - i));
      text += '"';
      i = stop - 1;
    } else {
      text += ch;
    }
  }
  boost::system::error_code ec;
  auto value = json::parse(text, ec);
  if (ec) {
    throw std::runtime_error("the reply is not JSON");
  }
  return value;
}

/**
 * @brief Reads a string member.
 * @param object The object.
 * @param key The member.
 * @return Its value, or empty when missing, null or not a string.
 */
inline std::string text(const json::object& object, const char* key) {
  const auto* value = object.if_contains(key);
  return value != nullptr && value->is_string() ? std::string(value->as_string()) : std::string();
}

/**
 * @brief Reads a decimal member from a reply `parse_exact` read.
 * @param object The object.
 * @param key The member.
 * @return The value, or none when missing or null.
 * @throws std::runtime_error when present and not a number.
 */
inline std::optional<Decimal64> number(const json::object& object, const char* key) {
  const auto* value = object.if_contains(key);
  if (value == nullptr || value->is_null()) {
    return std::nullopt;
  }
  if (value->is_string()) {
    try {
      return decimal_text(std::string_view(value->as_string()));
    } catch (const std::exception&) {
    }
  }
  throw std::runtime_error(std::string("a field is not a number: ") + key);
}

/**
 * @brief Reads a decimal member that must be there.
 * @param object The object.
 * @param key The member.
 * @return The value.
 * @throws std::runtime_error when missing, null or not a number.
 */
inline Decimal64 required(const json::object& object, const char* key) {
  auto value = number(object, key);
  if (!value) {
    throw std::runtime_error(std::string("a field is missing: ") + key);
  }
  return *value;
}

/**
 * @brief Reads a timestamp member (ISO 8601 with a zone; Upbit's candle times, which have none, are UTC).
 * @param object The object.
 * @param key The member.
 * @param utc_without_zone Whether a time without a zone is UTC.
 * @return The instant, or none when missing.
 * @throws std::runtime_error when present and unreadable.
 */
inline std::optional<std::chrono::system_clock::time_point> instant(
  const json::object& object, const char* key, bool utc_without_zone = false
) {
  auto value = text(object, key);
  if (value.empty()) {
    return std::nullopt;
  }
  if (utc_without_zone && value.size() == 19) {
    value += 'Z';
  }
  auto parsed = parse_iso8601_timestamp(value);
  if (!parsed) {
    throw std::runtime_error(std::string("a time cannot be read: ") + key);
  }
  return parsed;
}

/**
 * @brief Days from 1970-01-01 to a date.
 * @param date The date.
 * @return The count.
 */
inline std::int64_t days_from_civil(const Date& date) {
  const std::int64_t y = static_cast<std::int64_t>(date.year_) - (date.month_ <= 2 ? 1 : 0);
  const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
  const std::int64_t yoe = y - era * 400;
  const std::int64_t m = date.month_;
  const std::int64_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + date.day_ - 1;
  const std::int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + doe - 719468;
}

/**
 * @brief The UTC midnight a date begins at.
 * @param date The date.
 * @return The instant.
 */
inline std::chrono::system_clock::time_point utc_midnight(const Date& date) {
  return std::chrono::system_clock::time_point(std::chrono::hours(24 * days_from_civil(date)));
}

/**
 * @brief Upbit's minute unit for an interval.
 * @param interval The interval.
 * @return 1, 3, 5, 10, 15, 30, 60 or 240; 0 for one Upbit serves otherwise or not at all.
 */
inline constexpr int minute_unit(BarInterval interval) {
  switch (interval) {
    case BarInterval::ONE_MINUTE:
      return 1;
    case BarInterval::THREE_MINUTES:
      return 3;
    case BarInterval::FIVE_MINUTES:
      return 5;
    case BarInterval::TEN_MINUTES:
      return 10;
    case BarInterval::FIFTEEN_MINUTES:
      return 15;
    case BarInterval::THIRTY_MINUTES:
      return 30;
    case BarInterval::ONE_HOUR:
      return 60;
    case BarInterval::FOUR_HOURS:
      return 240;
    case BarInterval::ONE_DAY:
    case BarInterval::ONE_WEEK:
    case BarInterval::ONE_MONTH:
    case BarInterval::ONE_YEAR:
      return 0;
  }
  return 0;
}

/**
 * @brief Whether the adapter serves an interval.
 * @param interval The interval.
 * @return `true` for the eight minute units and one day.
 */
inline constexpr bool serves_interval(BarInterval interval) {
  return minute_unit(interval) != 0 || interval == BarInterval::ONE_DAY;
}

/**
 * @brief Checks a bar query before any request.
 * @param query The query.
 * @return The refusal, or none.
 */
inline std::optional<BrokerError> validate_bar_query(const BarQuery& query) {
  if (!serves_interval(query.interval_)) {
    return refusal("unsupported_interval", "the adapter serves 1m, 3m, 5m, 10m, 15m, 30m, 1h, 4h and 1d candles");
  }
  if (query.count_ <= 0) {
    return refusal("invalid_count", "ask for at least one candle");
  }
  return unsupported_instrument(query.instrument_);
}

/**
 * @brief The library's status for an Upbit order row.
 * @param state Upbit's `state`.
 * @param filled Whether anything filled.
 * @return `PENDING` or `PARTIAL_FILLED` while open (`wait`, `watch`), `FILLED` for `done`, `CANCELED` for `cancel`;
 *   `UNKNOWN` otherwise.
 */
inline OrderStatus order_status(std::string_view state, bool filled) {
  if (state == "wait" || state == "watch") {
    return filled ? OrderStatus::PARTIAL_FILLED : OrderStatus::PENDING;
  }
  if (state == "done") {
    return OrderStatus::FILLED;
  }
  if (state == "cancel") {
    return OrderStatus::CANCELED;
  }
  return OrderStatus::UNKNOWN;
}

/**
 * @brief The value of an order's fills from its `trades`, when they account for the whole executed volume.
 * @param row The row.
 * @param filled The executed volume.
 * @return The summed `funds`, or none when a trade lacks a figure or the trades do not add up to `filled`.
 */
inline std::optional<Decimal64> trade_funds(const json::object& row, const Decimal64& filled) {
  const auto* trades = row.if_contains("trades");
  if (trades == nullptr || !trades->is_array() || trades->as_array().empty()) {
    return std::nullopt;
  }
  Decimal64 volume;
  Decimal64 funds;
  for (const auto& trade : trades->as_array()) {
    if (!trade.is_object()) {
      return std::nullopt;
    }
    const auto v = number(trade.as_object(), "volume");
    const auto f = number(trade.as_object(), "funds");
    const auto next_volume = v ? decimal_add(volume, *v) : std::nullopt;
    const auto next_funds = f ? decimal_add(funds, *f) : std::nullopt;
    if (!next_volume || !next_funds) {
      return std::nullopt;
    }
    volume = *next_volume;
    funds = *next_funds;
  }
  if (!(decimal_normalized(volume) == decimal_normalized(filled))) {
    return std::nullopt;
  }
  return funds;
}

/**
 * @brief One order from an Upbit order row; a `cancel` row keeps what filled before it ended.
 *
 * A plain resting limit reads as `TimeInForce::UNKNOWN`: it was sent either `DAY` or good till cancelled, and the
 * row does not say which.
 * @param row The row.
 * @return The order.
 * @throws std::runtime_error when a field the order needs is missing or unreadable.
 */
inline OrderSnapshot order_of(const json::object& row) {
  OrderSnapshot order;
  order.order_id_ = text(row, "uuid");
  if (!valid_uuid(order.order_id_)) {
    throw std::runtime_error("an order has no UUID");
  }
  const auto market = text(row, "market");
  if (!krw_market(market)) {
    throw std::runtime_error("an order is not in a KRW market");
  }
  order.instrument_ = instrument_of(market);
  const auto side = text(row, "side");
  if (side != "bid" && side != "ask") {
    throw std::runtime_error("an order's side cannot be read");
  }
  order.side_ = side == "bid" ? OrderSide::BUY : OrderSide::SELL;
  const auto type = text(row, "ord_type");
  const auto condition = text(row, "time_in_force");
  order.type_ = type == "limit" ?
    OrderType::LIMIT :
    (type == "market" || type == "price") ?
    OrderType::MARKET :
    OrderType::UNKNOWN;
  if (condition == "ioc") {
    order.time_in_force_ = TimeInForce::IMMEDIATE_OR_CANCEL;
  } else if (condition == "fok") {
    order.time_in_force_ = TimeInForce::FILL_OR_KILL;
  }
  order.session_ = OrderSession::REGULAR;
  order.currency_ = Currency::krw();
  order.execution_.filled_quantity_ = required(row, "executed_volume");
  if (order.execution_.filled_quantity_.coefficient() < 0) {
    throw std::runtime_error("an order's executed volume is negative");
  }
  if (type == "price") {
    order.order_amount_ = number(row, "price");
    order.quantity_ = order.execution_.filled_quantity_;
  } else {
    order.price_ = type == "limit" ? number(row, "price") : std::nullopt;
    order.quantity_ =
      type == "limit" ? required(row, "volume") : number(row, "volume").value_or(order.execution_.filled_quantity_);
  }
  order.status_ = order_status(text(row, "state"), order.execution_.filled_quantity_.coefficient() != 0);
  order.ordered_at_ = instant(row, "created_at");
  auto funds = number(row, "executed_funds");
  if (!funds) {
    funds = trade_funds(row, order.execution_.filled_quantity_);
  }
  if (funds && order.execution_.filled_quantity_.coefficient() > 0) {
    order.execution_.filled_amount_ = Money{*funds, Currency::krw()};
    order.execution_.average_filled_price_ = decimal_divide(*funds, order.execution_.filled_quantity_, 8);
  }
  if (const auto fee = number(row, "paid_fee")) {
    order.execution_.commission_ = Money{*fee, Currency::krw()};
  }
  return order;
}

/** @brief What a reply answers, which decides how its failure reads. */
enum class Call {
  /** @brief Any read. */
  READ,
  /** @brief A placement. */
  PLACE,
  /** @brief A cancellation. */
  CANCEL,
};

/**
 * @brief Whether a failed reply's status and `error.name` are a refusal Upbit documents for the call: the order
 *   was not placed, or not cancelled.
 * @param call The call.
 * @param status The status.
 * @param name The `error.name`.
 * @return `true` for a documented pair (`new-order.md`, `cancel-order.md`, `rest-api-guide.md`).
 */
inline bool documented_refusal(Call call, int status, std::string_view name) {
  if (call == Call::PLACE) {
    if (status == 400) {
      for (
        const char* known :
        {"invalid_parameter", "validation_error", "invalid_time_in_force", "create_ask_error", "create_bid_error",
          "insufficient_funds_ask", "insufficient_funds_bid", "under_min_total_ask", "under_min_total_bid",
          "over_krw_funds_bid", "notfoundmarket"}
      ) {
        if (name == known) {
          return true;
        }
      }
    }
    return status == 403 && name == "market_offline";
  }
  if (call == Call::CANCEL) {
    return (status == 404 && name == "order_not_found") ||
      (status == 400 && (name == "bad_request" || name == "QUERY_PARAMETER_NOT_SUPPORTED"));
  }
  return false;
}

/**
 * @brief Whether an `error.name` is a refused key or token, which Upbit answers before processing anything.
 * @param status The status.
 * @param name The `error.name`.
 * @return `true` for 401 with a documented authentication name, or `out_of_scope` with 401 or 403.
 */
inline bool authentication_refusal(int status, std::string_view name) {
  if (name == "out_of_scope") {
    return status == 401 || status == 403;
  }
  return status == 401 &&
    (name == "invalid_query_payload" || name == "jwt_verification" || name == "expired_access_key" ||
      name == "no_authorization_ip" || name == "no_authorization_token");
}

/**
 * @brief The longest wait a text states, as a 418's message may: a number and a unit (seconds, minutes or hours, in
 *   English or Korean), adjacent parts in descending units summed into one duration (`1분 30초` is 90 seconds).
 * @param text The text.
 * @return The wait in seconds, at most `longest_hold`, or none when the text states none.
 */
inline std::optional<std::int64_t> stated_wait(std::string_view text) {
  const auto cap = longest_hold.count();
  std::optional<std::int64_t> longest;
  std::int64_t current = 0;
  std::int64_t last_unit = 0;
  std::size_t last_end = 0;
  for (std::size_t i = 0; i < text.size();) {
    if (text[i] < '0' || text[i] > '9') {
      ++i;
      continue;
    }
    const auto start = i;
    std::int64_t value = 0;
    while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
      value = std::min<std::int64_t>(value * 10 + (text[i] - '0'), cap);
      ++i;
    }
    while (i < text.size() && text[i] == ' ') {
      ++i;
    }
    const auto rest = text.substr(i);
    std::size_t length = 0;
    const auto word = [&rest, &length](std::string_view unit) {
      if (rest.size() < unit.size()) {
        return false;
      }
      for (std::size_t k = 0; k < unit.size(); ++k) {
        if (static_cast<char>(std::tolower(static_cast<unsigned char>(rest[k]))) != unit[k]) {
          return false;
        }
      }
      const bool ascii = static_cast<unsigned char>(unit[0]) < 0x80;
      if (ascii && unit.size() == 1 && rest.size() > 1 && std::isalpha(static_cast<unsigned char>(rest[1]))) {
        return false;
      }
      length = unit.size();
      while (ascii && length < rest.size() && std::isalpha(static_cast<unsigned char>(rest[length]))) {
        ++length;
      }
      return true;
    };
    std::int64_t unit = 0;
    if (word("ms") || word("milli")) {
      unit = 0;
    } else if (word("sec") || word("s") || word("\xEC\xB4\x88")) {
      unit = 1;
    } else if (word("min") || word("m") || word("\xEB\xB6\x84")) {
      unit = 60;
    } else if (word("hour") || word("hr") || word("h") || word("\xEC\x8B\x9C\xEA\xB0\x84")) {
      unit = 3600;
    }
    if (unit == 0) {
      continue;
    }
    std::string gap;
    for (const char ch : text.substr(last_end, start - last_end)) {
      if (ch != ' ' && ch != ',') {
        gap += static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
      }
    }
    if (last_unit != 0 && unit < last_unit && (gap.empty() || gap == "and")) {
      current = std::min(current + value * unit, cap);
    } else {
      if (last_unit != 0) {
        longest = std::max(longest.value_or(0), current);
      }
      current = std::min(value * unit, cap);
    }
    last_unit = unit;
    i += length;
    last_end = i;
  }
  if (last_unit != 0) {
    longest = std::max(longest.value_or(0), current);
  }
  return longest;
}

/**
 * @brief The error a failed reply carries.
 *
 * On a placement or cancellation only a documented refusal is `INVALID_ARGUMENT` and a refused key
 * `AUTHENTICATION`; anything else (418, 429, `duplicated_identifier`, `nonce_used`, another status or name, a body
 * that is not JSON) is `PROTOCOL`, an unknown outcome to be read back. On a read 418 and 429 are `RATE_LIMIT`,
 * `nonce_used` (a GET the transport sent again with the same token) `TRANSPORT`, other failures `HTTP`. A 418 or 429
 * carries `retry_after_` either way: for a 418 the longer of `Retry-After` and a wait its message states, or 60 seconds
 * when neither states a positive one; at most a day.
 *
 * @param call The call.
 * @param status The status.
 * @param body The body.
 * @param retry_after The `Retry-After` header in seconds, if any.
 * @return The error, `reached_broker_` set.
 */
inline BrokerError reply_error(Call call, int status, std::string_view body, std::optional<std::int64_t> retry_after) {
  BrokerError error;
  error.reached_broker_ = true;
  error.http_status_ = status;
  std::string name;
  std::string message(body);
  try {
    const auto value = parse_exact(body);
    if (const auto* object = value.if_object()) {
      if (const auto* inner = object->if_contains("error"); inner != nullptr && inner->is_object()) {
        name = text(inner->as_object(), "name");
        message = text(inner->as_object(), "message");
        error.message_ = "Upbit: " + message;
      }
    }
  } catch (const std::exception&) {
  }
  if (error.message_.empty()) {
    error.message_ = "Upbit answered HTTP " + std::to_string(status);
  }
  error.broker_code_ = name;
  const bool throttled = status == 429 || status == 418;
  if (throttled) {
    const auto header = retry_after && *retry_after > 0 ?
      std::optional<std::int64_t>(std::min(*retry_after, longest_hold.count())) :
      std::nullopt;
    if (status == 418) {
      const auto stated = stated_wait(message);
      const auto wait = std::max(header.value_or(0), stated.value_or(0));
      error.retry_after_ = std::chrono::seconds(wait > 0 ? wait : ban_hold.count());
    } else {
      error.retry_after_ = std::chrono::seconds(header.value_or(1));
    }
  }
  if (throttled && call == Call::READ) {
    error.category_ = ErrorCategory::RATE_LIMIT;
  } else if (authentication_refusal(status, name)) {
    error.category_ = ErrorCategory::AUTHENTICATION;
  } else if (call == Call::READ) {
    error.category_ = name == "nonce_used" ? ErrorCategory::TRANSPORT : ErrorCategory::HTTP;
  } else if (documented_refusal(call, status, name)) {
    error.category_ = ErrorCategory::INVALID_ARGUMENT;
  } else {
    error.category_ = ErrorCategory::PROTOCOL;
  }
  return error;
}

/**
 * @brief Checks a create's success reply against the order sent: a valid UUID, the same market, side, type, time in
 *   force, price, volume, identifier and `smp_type`.
 * @param row The reply.
 * @param fields The fields sent.
 * @return The acknowledgement, or a `PROTOCOL` error (reached: the order may exist).
 */
inline Result<UpbitOrderAck> check_created(const json::object& row, const Fields& fields) {
  const auto field = [&fields](std::string_view key) -> std::optional<std::string> {
    for (const auto& [name, value] : fields) {
      if (name == key) {
        return value;
      }
    }
    return std::nullopt;
  };
  const auto same_number = [&row](const char* key, const std::optional<std::string>& sent) {
    try {
      const auto got = number(row, key);
      return sent ? (got && decimal_normalized(*got) == Decimal64::parse(*sent)) : true;
    } catch (const std::exception&) {
      return false;
    }
  };
  // No condition sent: the reply carries none at all; one sent: the reply carries the same string.
  const auto same_condition = [&row, &field] {
    const auto* echoed = row.if_contains("time_in_force");
    const auto sent = field("time_in_force");
    return sent ? echoed != nullptr && echoed->is_string() && echoed->as_string() == *sent : echoed == nullptr;
  };
  UpbitOrderAck ack;
  ack.order_id_ = text(row, "uuid");
  const auto identifier = field("identifier");
  const bool matches = valid_uuid(ack.order_id_) && text(row, "market") == field("market") &&
    text(row, "side") == field("side") && text(row, "ord_type") == field("ord_type") && same_condition() &&
    same_number("price", field("price")) && same_number("volume", field("volume")) &&
    text(row, "smp_type") == field("smp_type") && (!identifier || text(row, "identifier") == *identifier);
  if (!matches) {
    BrokerError error;
    error.category_ = ErrorCategory::PROTOCOL;
    error.reached_broker_ = true;
    error.broker_code_ = "mismatched_reply";
    error.message_ = "Upbit's reply to an order does not describe the order sent; read it back";
    return Result<UpbitOrderAck>(std::move(error));
  }
  ack.client_order_id_ = identifier;
  return Result<UpbitOrderAck>(std::move(ack));
}

} // namespace detail

/**
 * @brief A blocking client for Upbit's KRW spot markets.
 *
 * One `network::AsyncHttpClient` to `api.upbit.com`, driven per call on a private event loop; not thread-safe. With
 * `HttpClientOptions::rate_limit_` empty it paces at `RateLimitBudget{6, 6, 2}`, under every limit Upbit states; a 429
 * holds every request to the next second (or its `Retry-After`, if longer) and a 418 for the wait it states
 * (`detail::reply_error`), so a held request sends nothing. Orders and cancellations are sent once, never again.
 */
class UpbitBlockingClient {
public:
  /**
   * @brief Constructs a client; it connects on the first request.
   * @param context The TLS context; borrowed, and must outlive the client.
   * @param config The keys.
   * @param options HTTP options; an empty `rate_limit_` gets the default pacing.
   * @param store Ignored: Upbit has no token to keep. Accepted so `network::make_client` can build the client.
   */
  UpbitBlockingClient(
    ssl::context& context, UpbitConfig config, network::HttpClientOptions options = {},
    std::shared_ptr<network::TokenStore> store = nullptr
  )
  : config_(std::move(config)) {
    static_cast<void>(store);
    if (!options.rate_limit_) {
      options.rate_limit_ = default_rate_limit();
    }
    http_ =
      std::make_shared<network::AsyncHttpClient>(ioc_.get_executor(), context, config_.host(), config_.port(), options);
  }

  /**
   * @brief The pacing the connection gets when the caller sets none.
   * @return `RateLimitBudget{6, 6, 2}`.
   */
  static network::RateLimitBudget default_rate_limit() noexcept {
    return network::RateLimitBudget{6, 6, 2};
  }

  /**
   * @brief Returns the configuration.
   * @return The configuration.
   */
  const UpbitConfig& config() const noexcept {
    return config_;
  }

  /**
   * @brief Returns the connection's rate-limit statistics; read them between calls.
   * @return The statistics, or null if the connection has no budget.
   */
  const network::RateLimitStats* rate_limit_stats() const {
    const auto* limiter = http_->rate_limits();
    return limiter ? &limiter->stats() : nullptr;
  }

  /**
   * @brief Returns the KRW markets' coins held (`/v1/accounts`): quantity unlocked plus locked, sellable the unlocked
   *   part; no mark or profit, which Upbit does not report.
   * @param account The account (empty).
   * @return The holdings, or an error.
   */
  Result<HoldingsSnapshot> holdings(UpbitAccount account = {}) {
    static_cast<void>(account);
    return attempt<HoldingsSnapshot>([&] {
      const auto rows = balances();
      HoldingsSnapshot snapshot;
      for (const auto& value : rows) {
        const auto& row = value.as_object();
        const auto currency = detail::text(row, "currency");
        if (currency == "KRW") {
          continue;
        }
        const auto symbol = "KRW-" + currency;
        if (!detail::krw_market(symbol)) {
          continue;
        }
        const auto unlocked = detail::required(row, "balance");
        const auto locked = detail::number(row, "locked").value_or(Decimal64());
        const auto held = decimal_add(unlocked, locked);
        if (!held) {
          throw std::runtime_error("a balance does not fit");
        }
        if (decimal_normalized(*held).coefficient() == 0) {
          continue;
        }
        HoldingPosition position;
        position.instrument_ = detail::instrument_of(symbol);
        position.quantity_ = *held;
        position.sellable_quantity_ = unlocked;
        if (detail::text(row, "unit_currency") == "KRW") {
          const auto average = detail::number(row, "avg_buy_price").value_or(Decimal64());
          position.average_purchase_price_ = average;
          if (const auto cost = decimal_multiply(average, *held)) {
            position.purchase_value_ = Money{*cost, Currency::krw()};
          }
        }
        snapshot.positions_.push_back(std::move(position));
      }
      // `balance` already excludes what resting sells lock, so deducting them again over-refuses: the safe side.
      snapshot.sellable_basis_ =
        SellableBasis{SellableBasis::Coverage::WHOLE_HOLDING, SellableBasis::RestingTreatment::DEDUCT, false};
      snapshot.received_at_ = clock_();
      return snapshot;
    });
  }

  /**
   * @brief Returns the unlocked won (`/v1/accounts` KRW `balance`); a buy's fee is not deducted from it.
   * @param currency The currency; only KRW.
   * @param account The account (empty).
   * @return The figure, or an error.
   */
  Result<BuyingPower> buying_power(Currency currency, UpbitAccount account = {}) {
    static_cast<void>(account);
    if (!(currency == Currency::krw())) {
      return Result<BuyingPower>(detail::refusal("currency_unsupported", "buying power is in KRW"));
    }
    return attempt<BuyingPower>([&] {
      BuyingPower power;
      power.cash_ = Money{Decimal64(), Currency::krw()};
      for (const auto& value : balances()) {
        const auto& row = value.as_object();
        if (detail::text(row, "currency") == "KRW") {
          power.cash_.amount_ = detail::required(row, "balance");
        }
      }
      power.received_at_ = clock_();
      return power;
    });
  }

  /**
   * @brief Returns the last trade of a KRW market (`/v1/ticker`).
   * @param instrument The market.
   * @return The quote, or an error.
   */
  Result<QuoteSnapshot> quote(InstrumentId instrument) {
    auto quotes = prices({std::move(instrument)});
    if (!quotes) {
      return Result<QuoteSnapshot>(std::move(quotes.error()));
    }
    return Result<QuoteSnapshot>(std::move(quotes.value().front()));
  }

  /**
   * @brief Returns the last trades of KRW markets in one request (`/v1/ticker?markets=`), in the order asked.
   * @param instruments The markets, at least one, none twice.
   * @return The quotes, or an error; a market missing from the reply is a `PROTOCOL` error.
   */
  Result<std::vector<QuoteSnapshot>> prices(std::vector<InstrumentId> instruments) {
    if (instruments.empty()) {
      return Result<std::vector<QuoteSnapshot>>(detail::refusal("invalid_request", "ask for at least one market"));
    }
    std::string markets;
    std::set<std::string> asked;
    for (const auto& instrument : instruments) {
      if (auto refused = detail::unsupported_instrument(instrument)) {
        return Result<std::vector<QuoteSnapshot>>(std::move(*refused));
      }
      if (!asked.insert(instrument.symbol_).second) {
        return Result<std::vector<QuoteSnapshot>>(detail::refusal("invalid_request", "a market is asked twice"));
      }
      markets += (markets.empty() ? "" : ",") + instrument.symbol_;
    }
    return attempt<std::vector<QuoteSnapshot>>([&] {
      const auto reply = get("/v1/ticker", {{"markets", markets}}, network::RateLimitGroup::MARKET_DATA, false);
      if (!reply.is_array()) {
        throw std::runtime_error("the tickers are not a list");
      }
      std::vector<QuoteSnapshot> quotes;
      for (const auto& instrument : instruments) {
        const json::object* found = nullptr;
        for (const auto& value : reply.as_array()) {
          if (value.is_object() && detail::text(value.as_object(), "market") == instrument.symbol_) {
            found = &value.as_object();
          }
        }
        if (found == nullptr) {
          throw std::runtime_error("the tickers omit " + instrument.symbol_);
        }
        QuoteSnapshot quote;
        quote.instrument_ = instrument;
        quote.currency_ = Currency::krw();
        quote.last_price_ = detail::required(*found, "trade_price");
        if (const auto stamp = detail::number(*found, "trade_timestamp")) {
          quote.exchange_time_ =
            std::chrono::system_clock::time_point(std::chrono::milliseconds(decimal_normalized(*stamp).coefficient()));
        }
        quote.received_at_ = clock_();
        quotes.push_back(std::move(quote));
      }
      return quotes;
    });
  }

  /**
   * @brief Returns candles, oldest first, open-stamped (`/v1/candles/minutes/{unit}`, `/v1/candles/days`).
   *
   * One request of up to 200 unless `page_through_`; a candle whose period has not ended is left out. Minutes
   * without a trade are absent, as Upbit omits them.
   *
   * @param query The query.
   * @return The candles, or an error.
   */
  Result<BarSeries> bars(BarQuery query) {
    if (auto refused = detail::validate_bar_query(query)) {
      return Result<BarSeries>(std::move(*refused));
    }
    return attempt<BarSeries>([&] {
      const auto now = clock_();
      const int unit = detail::minute_unit(query.interval_);
      const std::string path = unit != 0 ? "/v1/candles/minutes/" + std::to_string(unit) : "/v1/candles/days";
      const auto length = unit != 0 ? std::chrono::seconds(unit * 60) : std::chrono::seconds(86400);
      BarSeries series;
      series.instrument_ = query.instrument_;
      series.interval_ = query.interval_;
      series.stamp_ = BarStamp::OPEN;
      series.currency_ = Currency::krw();
      series.adjusted_ = false;
      std::optional<std::chrono::system_clock::time_point> to;
      if (query.before_) {
        to = std::chrono::floor<std::chrono::seconds>(*query.before_) + std::chrono::seconds(1);
      }
      for (int page = 1; static_cast<int>(series.bars_.size()) < query.count_; ++page) {
        detail::Fields fields{{"market", query.instrument_.symbol_}};
        if (to) {
          fields.emplace_back("to", format_iso8601_utc(*to));
        }
        fields.emplace_back("count", std::to_string(detail::candle_page_size));
        const auto reply = get(path, fields, network::RateLimitGroup::MARKET_DATA, false);
        if (!reply.is_array()) {
          throw std::runtime_error("the candles are not a list");
        }
        const auto& rows = reply.as_array();
        for (const auto& value : rows) {
          const auto& row = value.as_object();
          if (detail::text(row, "market") != query.instrument_.symbol_) {
            throw std::runtime_error("a candle is for another market");
          }
          const auto stamp = detail::instant(row, "candle_date_time_utc", true);
          if (!stamp || (to && *stamp >= *to)) {
            throw std::runtime_error("a candle's time is missing or out of order");
          }
          to = *stamp;
          if (*stamp + length > now || static_cast<int>(series.bars_.size()) == query.count_) {
            continue;
          }
          Bar bar;
          bar.timestamp_ = *stamp;
          bar.open_ = detail::required(row, "opening_price");
          bar.high_ = detail::required(row, "high_price");
          bar.low_ = detail::required(row, "low_price");
          bar.close_ = detail::required(row, "trade_price");
          bar.volume_ = detail::required(row, "candle_acc_trade_volume");
          try {
            bar.traded_value_ = detail::number(row, "candle_acc_trade_price");
          } catch (const std::exception&) {
          }
          series.bars_.push_back(std::move(bar));
        }
        if (!query.page_through_ || static_cast<int>(rows.size()) < detail::candle_page_size) {
          break;
        }
        if (page >= detail::candle_page_budget) {
          throw Failure{incomplete("Upbit offered more candles after the page budget")};
        }
      }
      std::reverse(series.bars_.begin(), series.bars_.end());
      if (!series.ascending()) {
        throw std::runtime_error("the candles are out of order or repeated");
      }
      series.received_at_ = clock_();
      return series;
    });
  }

  /**
   * @brief Returns a KRW market's reference data from the market list (`/v1/market/all?is_details=true`): `CRYPTO`,
   *   KRW, `detail::price_rule()`, lot 0.00000001.
   * @param instrument The market.
   * @return The instrument, or an error; a market not listed is refused (`instrument_not_listed`, reached).
   */
  Result<Instrument> instrument(InstrumentId instrument) {
    if (auto refused = detail::unsupported_instrument(instrument)) {
      return Result<Instrument>(std::move(*refused));
    }
    return attempt<Instrument>([&] {
      const auto reply = get("/v1/market/all", {{"is_details", "true"}}, network::RateLimitGroup::REFERENCE, false);
      if (!reply.is_array()) {
        throw std::runtime_error("the markets are not a list");
      }
      for (const auto& value : reply.as_array()) {
        if (!value.is_object() || detail::text(value.as_object(), "market") != instrument.symbol_) {
          continue;
        }
        const auto& row = value.as_object();
        Instrument out;
        out.id_ = detail::instrument_of(instrument.symbol_);
        out.name_ = detail::text(row, "korean_name");
        out.english_name_ = detail::text(row, "english_name");
        out.segment_ = market_segment("UPBIT");
        out.type_ = SecurityType::CRYPTO;
        out.status_ = InstrumentStatus::ACTIVE;
        out.currency_ = Currency::krw();
        out.lot_size_ = Decimal64::parse("0.00000001");
        out.price_rule_ = detail::price_rule();
        return out;
      }
      auto error = detail::refusal("instrument_not_listed", "the market list has no " + instrument.symbol_);
      error.reached_broker_ = true;
      throw Failure{std::move(error)};
    });
  }

  /**
   * @brief Returns three adjacent full UTC days, from `from` or from yesterday, each open all day; no request.
   * @param country The country; only `Country::KR`.
   * @param from The first day, or none for yesterday.
   * @return The calendar, or a refusal.
   */
  Result<TradingCalendar> calendar(Country country, std::optional<Date> from = std::nullopt) {
    if (country != Country::KR) {
      return Result<TradingCalendar>(detail::refusal("market_unsupported", "Upbit's calendar is Country::KR's"));
    }
    if (from && !is_valid_date(*from)) {
      return Result<TradingCalendar>(detail::refusal("invalid_date", "the calendar needs a valid date"));
    }
    const auto now = clock_();
    const auto first = from ?
      detail::days_from_civil(*from) :
      std::chrono::floor<std::chrono::hours>(now).time_since_epoch().count() / 24 - 1;
    TradingCalendar calendar;
    calendar.country_ = Country::KR;
    for (std::int64_t day = first; day < first + 3; ++day) {
      const auto opens = std::chrono::system_clock::time_point(std::chrono::hours(24 * day));
      TradingDay entry{date_from_epoch_days(day), true};
      entry.regular_ = SessionHours{opens, opens + std::chrono::hours(24)};
      calendar.days_.push_back(entry);
    }
    calendar.received_at_ = now;
    return Result<TradingCalendar>(std::move(calendar));
  }

  /**
   * @brief Places an order once (`POST /v1/orders`), after `detail::validate_order`.
   *
   * A documented refusal is `INVALID_ARGUMENT`; a success reply that does not describe the order sent, and every
   * other failure, leave the outcome unknown, to be read back.
   *
   * @param account The account (empty).
   * @param order The order.
   * @return The acknowledgement, or an error.
   */
  Result<UpbitOrderAck> place_order(UpbitAccount account, OrderRequest order) {
    static_cast<void>(account);
    auto fields = detail::order_fields(order);
    if (!fields) {
      return Result<UpbitOrderAck>(std::move(fields.error()));
    }
    auto reply = send(http::verb::post, "/v1/orders", fields.value(), network::RateLimitGroup::TRADING);
    if (!reply) {
      return Result<UpbitOrderAck>(std::move(reply.error()));
    }
    const auto status = static_cast<int>(reply.value().result_int());
    if (status < 200 || status >= 300) {
      return Result<UpbitOrderAck>(failure(detail::Call::PLACE, reply.value()));
    }
    auto ack = read_send<UpbitOrderAck>(reply.value(), [&](const json::object& row) {
      return detail::check_created(row, fields.value());
    });
    if (ack) {
      ack.value().received_at_ = clock_();
    }
    return ack;
  }

  /**
   * @brief Cancels one whole order once (`DELETE /v1/order?uuid=`).
   *
   * Upbit's `order_not_found` (the order already ended) refuses the cancellation; it says nothing of fills.
   *
   * @param account The account (empty).
   * @param amendment The order's UUID.
   * @return The acknowledgement, or an error.
   */
  Result<UpbitOrderAck> cancel_order(UpbitAccount account, UpbitAmendment amendment) {
    static_cast<void>(account);
    if (!detail::valid_uuid(amendment.order_id_)) {
      return Result<UpbitOrderAck>(detail::invalid_reference());
    }
    auto reply =
      send(http::verb::delete_, "/v1/order", {{"uuid", amendment.order_id_}}, network::RateLimitGroup::TRADING);
    if (!reply) {
      return Result<UpbitOrderAck>(std::move(reply.error()));
    }
    const auto status = static_cast<int>(reply.value().result_int());
    if (status < 200 || status >= 300) {
      return Result<UpbitOrderAck>(failure(detail::Call::CANCEL, reply.value()));
    }
    return read_send<UpbitOrderAck>(reply.value(), [&](const json::object& row) {
      if (detail::text(row, "uuid") != amendment.order_id_) {
        BrokerError error;
        error.category_ = ErrorCategory::PROTOCOL;
        error.reached_broker_ = true;
        error.broker_code_ = "mismatched_reply";
        error.message_ = "Upbit's reply to a cancellation names another order; read it back";
        return Result<UpbitOrderAck>(std::move(error));
      }
      UpbitOrderAck ack;
      ack.order_id_ = amendment.order_id_;
      ack.received_at_ = clock_();
      return Result<UpbitOrderAck>(std::move(ack));
    });
  }

  /**
   * @brief Returns the open KRW-market orders (`/v1/orders/open`, `wait` and `watch`), paged 100 at a time.
   * @param account The account (empty).
   * @return The orders, or an error; a UUID listed twice is a `PROTOCOL` error.
   */
  Result<WorkingOrders<Broker>> working_orders(UpbitAccount account = {}) {
    static_cast<void>(account);
    return attempt<WorkingOrders<Broker>>([&] {
      WorkingOrders<Broker> open;
      std::set<std::string> seen;
      for (int page = 1;; ++page) {
        if (page > detail::open_page_budget) {
          throw Failure{incomplete("Upbit listed more open orders than the page budget")};
        }
        const auto reply = get(
          "/v1/orders/open",
          {{"states[]", "wait"}, {"states[]", "watch"}, {"page", std::to_string(page)},
            {"limit", std::to_string(detail::open_page_size)}},
          network::RateLimitGroup::ACCOUNT, true
        );
        if (!reply.is_array()) {
          throw std::runtime_error("the open orders are not a list");
        }
        for (const auto& value : reply.as_array()) {
          const auto& row = value.as_object();
          if (!seen.insert(detail::text(row, "uuid")).second) {
            throw std::runtime_error("the open orders list one twice");
          }
          if (!detail::krw_market(detail::text(row, "market"))) {
            continue;
          }
          WorkingOrder<Broker> working;
          working.order_ = detail::order_of(row);
          working.ref_.primary_ = working.order_.order_id_;
          working.amendable_quantity_ = detail::number(row, "remaining_volume");
          open.orders_.push_back(std::move(working));
        }
        if (static_cast<int>(reply.as_array().size()) < detail::open_page_size) {
          break;
        }
      }
      open.received_at_ = clock_();
      return open;
    });
  }

  /**
   * @brief Returns one order by its UUID (`/v1/order?uuid=`).
   * @param account The account (empty).
   * @param id The UUID.
   * @return The order, or an error.
   */
  Result<OrderSnapshot> order_by_id(UpbitAccount account, const std::string& id) {
    static_cast<void>(account);
    if (!detail::valid_uuid(id)) {
      return Result<OrderSnapshot>(detail::invalid_reference());
    }
    return attempt<OrderSnapshot>([&] {
      const auto reply = get("/v1/order", {{"uuid", id}}, network::RateLimitGroup::ACCOUNT, true);
      if (!reply.is_object()) {
        throw std::runtime_error("the order is not an object");
      }
      auto order = detail::order_of(reply.as_object());
      if (order.order_id_ != id) {
        throw std::runtime_error("the reply names another order");
      }
      return order;
    });
  }

  /**
   * @brief Returns closed KRW-market orders (`/v1/orders/closed`), newest first.
   *
   * `from_` and `to_` are UTC dates, at most 7 of them (from alone runs to today); without them Upbit answers its last
   * 7 days. A full page carries a cursor, which this adapter cannot follow, so a reader knows the page may be cut.
   *
   * @param account The account (empty).
   * @param query The query.
   * @return The page, or an error.
   */
  Result<OrderPage> order_history(UpbitAccount account, OrderHistoryQuery query) {
    static_cast<void>(account);
    if (auto refused = history_refusal(query)) {
      return Result<OrderPage>(std::move(*refused));
    }
    return attempt<OrderPage>([&] {
      const int limit = query.limit_ ? *query.limit_ : 100;
      detail::Fields fields;
      if (query.symbol_) {
        fields.emplace_back("market", *query.symbol_);
      }
      if (query.from_ || query.to_) {
        const auto last = query.to_ ? *query.to_ : date_from_epoch_days(today());
        const auto first = query.from_ ? *query.from_ : last;
        fields.emplace_back("start_time", millis(detail::utc_midnight(first)));
        fields.emplace_back(
          "end_time", millis(detail::utc_midnight(last) + std::chrono::hours(24) - std::chrono::milliseconds(1))
        );
      }
      fields.emplace_back("limit", std::to_string(limit));
      fields.emplace_back("order_by", "desc");
      const auto reply = get("/v1/orders/closed", fields, network::RateLimitGroup::ACCOUNT, true);
      if (!reply.is_array()) {
        throw std::runtime_error("the closed orders are not a list");
      }
      OrderPage page;
      std::set<std::string> seen;
      for (const auto& value : reply.as_array()) {
        const auto& row = value.as_object();
        if (!seen.insert(detail::text(row, "uuid")).second) {
          throw std::runtime_error("the closed orders list one twice");
        }
        const auto market = detail::text(row, "market");
        if (!detail::krw_market(market)) {
          continue;
        }
        if (query.symbol_ && market != *query.symbol_) {
          throw std::runtime_error("a closed order is for another market");
        }
        const auto state = detail::text(row, "state");
        if (state != "done" && state != "cancel") {
          throw std::runtime_error("a closed order is not closed");
        }
        page.orders_.push_back(detail::order_of(row));
      }
      if (static_cast<int>(reply.as_array().size()) >= limit) {
        // No cursor is published: a full page may be cut, and the reader must not take it as the whole history.
        page.next_cursor_ = "upbit_page_full";
      }
      page.received_at_ = clock_();
      return page;
    });
  }

  /**
   * @brief Checks a history query: no cursor, a limit of 1 to 1000, a KRW market, valid dates at most 7 apart.
   * @param query The query.
   * @return The refusal, or none.
   */
  std::optional<BrokerError> history_refusal(const OrderHistoryQuery& query) const {
    if (query.cursor_) {
      return detail::refusal("cursor_unsupported", "Upbit's closed orders have no cursor");
    }
    if (query.limit_ && (*query.limit_ < 1 || *query.limit_ > detail::history_limit)) {
      return detail::refusal("invalid_limit", "Upbit's closed orders take 1 to 1000 rows");
    }
    if (query.symbol_ && !detail::krw_market(*query.symbol_)) {
      return detail::refusal("instrument_unsupported", "the symbol filter is a KRW market");
    }
    if ((query.from_ && !is_valid_date(*query.from_)) || (query.to_ && !is_valid_date(*query.to_))) {
      return detail::refusal("invalid_date", "the history range needs valid dates");
    }
    if (query.from_ || query.to_) {
      const auto last = query.to_ ? detail::days_from_civil(*query.to_) : today();
      const auto first = query.from_ ? detail::days_from_civil(*query.from_) : last;
      if (last < first || last - first >= detail::history_window_days) {
        return detail::refusal("invalid_range", "Upbit's closed orders cover at most 7 dates");
      }
    }
    return std::nullopt;
  }

private:
  friend struct UpbitClientTestAccess;

  /** @brief A failure carried out of a reader. */
  struct Failure {
    /** @brief The error. */
    BrokerError error_;
  };

  // Today's UTC day count.
  std::int64_t today() const {
    return std::chrono::floor<std::chrono::hours>(clock_()).time_since_epoch().count() / 24;
  }

  // An instant as epoch milliseconds.
  static std::string millis(std::chrono::system_clock::time_point at) {
    return std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(at.time_since_epoch()).count());
  }

  // A listing that would not end.
  static BrokerError incomplete(std::string message) {
    BrokerError error;
    error.category_ = ErrorCategory::PROTOCOL;
    error.reached_broker_ = true;
    error.broker_code_ = "incomplete_listing";
    error.message_ = std::move(message);
    return error;
  }

  // Runs a reader; any failure is the library's error.
  template <typename T, typename Make>
  Result<T> attempt(Make make) {
    try {
      return Result<T>(make());
    } catch (const Failure& failure) {
      return Result<T>(failure.error_);
    } catch (const std::exception& exception) {
      BrokerError error;
      error.category_ = ErrorCategory::PROTOCOL;
      error.reached_broker_ = true;
      error.broker_code_ = "invalid_response";
      error.message_ = std::string("Upbit: ") + exception.what();
      return Result<T>(std::move(error));
    }
  }

  // The balances, as a list.
  json::array balances() {
    const auto reply = get("/v1/accounts", {}, network::RateLimitGroup::ACCOUNT, true);
    if (!reply.is_array()) {
      throw std::runtime_error("the balances are not a list");
    }
    return reply.as_array();
  }

  // GETs JSON, throwing the failure.
  json::value get(const std::string& path, const detail::Fields& fields, network::RateLimitGroup group, bool signed_) {
    auto reply = send(http::verb::get, path, fields, group, signed_);
    if (!reply) {
      throw Failure{std::move(reply.error())};
    }
    const auto status = static_cast<int>(reply.value().result_int());
    if (status < 200 || status >= 300) {
      throw Failure{failure(detail::Call::READ, reply.value())};
    }
    return detail::parse_exact(reply.value().body());
  }

  // A send's success reply, checked by `check`; an unreadable body is an unknown outcome.
  template <typename T, typename Check>
  Result<T> read_send(const network::HttpResponse& response, Check check) {
    try {
      const auto value = detail::parse_exact(response.body());
      if (value.is_object()) {
        return check(value.as_object());
      }
    } catch (const std::exception&) {
    }
    BrokerError error;
    error.category_ = ErrorCategory::PROTOCOL;
    error.reached_broker_ = true;
    error.http_status_ = static_cast<int>(response.result_int());
    error.broker_code_ = "invalid_response";
    error.message_ = "Upbit's reply to an order call is not an object; read it back";
    return Result<T>(std::move(error));
  }

  // The error a failed reply carries; a 418 or 429 also holds every later request.
  BrokerError failure(detail::Call call, const network::HttpResponse& response) {
    const auto status = static_cast<int>(response.result_int());
    const auto retry = broker_detail::integer_header(response, "Retry-After");
    auto error = detail::reply_error(call, status, response.body(), retry);
    if (error.retry_after_) {
      hold(status, *error.retry_after_, retry);
    }
    return error;
  }

  // Holds the connection's admission: a 418 for its stated wait, a 429 to the next second or its `Retry-After`.
  void hold(int status, std::chrono::seconds retry_after, std::optional<std::int64_t> header) {
    auto* limiter = http_->rate_limits();
    if (limiter == nullptr) {
      return;
    }
    using Duration = network::RateLimitController::Duration;
    Duration wait{};
    if (status == 418) {
      wait = std::chrono::duration_cast<Duration>(retry_after);
    } else {
      const auto into =
        std::chrono::duration_cast<std::chrono::milliseconds>(clock_().time_since_epoch()).count() % 1000;
      wait = std::chrono::duration_cast<Duration>(std::chrono::milliseconds(1000 - into));
      if (header && *header > 0) {
        wait = std::max(wait, std::chrono::duration_cast<Duration>(retry_after));
      }
    }
    limiter->hold(wait);
  }

  // The request, signed when `signed_`: a GET's fields in the query, others' in a JSON body.
  network::HttpRequest make_request(
    http::verb method, const std::string& path, const detail::Fields& fields, network::RateLimitGroup group,
    bool signed_
  ) const {
    network::HttpRequest request;
    request.method_ = method;
    request.target_ = path;
    request.group_ = group;
    request.headers_.emplace_back("Accept", "application/json");
    if (method == http::verb::post) {
      request.body_ = detail::json_body(fields);
      request.headers_.emplace_back("Content-Type", "application/json");
    } else if (!fields.empty()) {
      request.target_ += "?" + detail::url_query(fields);
    }
    if (signed_) {
      request.headers_.emplace_back("Authorization", detail::authorization(config_, fields));
    }
    return request;
  }

  // Sends one request and runs the private loop until it completes; a signing failure sends nothing.
  Result<network::HttpResponse> send(
    http::verb method, const std::string& path, const detail::Fields& fields, network::RateLimitGroup group,
    bool signed_ = true
  ) {
    network::HttpRequest request;
    try {
      request = make_request(method, path, fields, group, signed_);
    } catch (const std::exception& exception) {
      BrokerError error;
      error.category_ = ErrorCategory::AUTHENTICATION;
      error.reached_broker_ = false;
      error.broker_code_ = "signing_failed";
      error.message_ = std::string("Upbit: the request could not be signed: ") + exception.what();
      return Result<network::HttpResponse>(std::move(error));
    }
    std::optional<Result<network::HttpResponse>> result;
    ioc_.restart();
    http_->async_request(std::move(request), [&result](Result<network::HttpResponse> value) {
      result.emplace(std::move(value));
    });
    ioc_.run();
    if (!result) {
      BrokerError error;
      error.category_ = ErrorCategory::TRANSPORT;
      error.broker_code_ = "event_loop_stopped";
      error.message_ = "the event loop stopped before the request completed";
      return Result<network::HttpResponse>(std::move(error));
    }
    return std::move(*result);
  }

  UpbitConfig config_;
  net::io_context ioc_;
  std::shared_ptr<network::AsyncHttpClient> http_;
  std::function<std::chrono::system_clock::time_point()> clock_{[] {
    return std::chrono::system_clock::now();
  }};
};

} // namespace algotradelib::upbit
