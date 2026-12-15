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
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace algotradelib::binance {

// https://developers.binance.com/docs/binance-spot-api-docs/rest-api (docs/api/binance/testnet/rest-api.md)

/** @brief Binance's tag, naming the broker. */
struct Broker {
  /** @brief The broker's name. */
  static constexpr std::string_view name = "binance";
};

/** @brief The Binance account selector, which is empty: the API key names the account. */
struct Account {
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
      throw std::runtime_error("Binance login " + origin + " is not a JSON object");
    }
  }

  /**
   * @brief Compares two selectors; always equal, since one key drives one account.
   * @return `true`.
   */
  friend bool operator==(const Account&, const Account&) {
    return true;
  }
};

/** @brief Binance's acknowledgement of a placement or cancellation. */
struct Ack {
  /** @brief The order's reference, `SYMBOL:orderId`. */
  std::string order_id_;
  /** @brief The client order id the caller sent, if any. */
  std::optional<std::string> client_order_id_;
  /** @brief When the acknowledgement arrived, on this machine's clock. */
  std::chrono::system_clock::time_point received_at_;
};

/** @brief A cancellation of one whole order. */
struct Amendment {
  /** @brief The order's symbol. */
  std::string symbol_;
  /** @brief Binance's order id, unique within the symbol, from 0; -1 (the default) names no order. */
  std::int64_t order_id_{-1};
};

/** @brief The REST transport, the only one shipped. */
struct Rest {};

namespace detail {

/** @brief The quote asset of every market the adapter trades. */
inline constexpr std::string_view quote_asset = "USDT";

/** @brief The most characters an asset may have: a `Currency` holds 8. */
inline constexpr std::size_t asset_limit = 8;

/** @brief The most characters a `newClientOrderId` may have. */
inline constexpr std::size_t client_id_limit = 36;

/** @brief The most rows of one `allOrders` or `myTrades` page. */
inline constexpr int history_limit = 1000;

/** @brief The most `myTrades` pages one read of trades takes. */
inline constexpr int trade_page_budget = 20;

/** @brief Klines per request. */
inline constexpr int kline_page_size = 1000;

/** @brief The most kline pages one paged read follows. */
inline constexpr int kline_page_budget = 100;

/**
 * @brief The currency of every amount the adapter reports.
 * @return `USDT`.
 */
inline Currency usdt() {
  return Currency(quote_asset);
}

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
  error.message_ = "Binance: " + std::move(message);
  return error;
}

/**
 * @brief Whether a text is an asset the adapter names: 1 to 8 capitals or digits.
 * @param asset The text.
 * @return `true` if it is.
 */
inline bool valid_asset(std::string_view asset) {
  return !asset.empty() && asset.size() <= asset_limit &&
    asset.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") == std::string_view::npos;
}

/**
 * @brief Whether a symbol is a USDT market, a valid asset followed by `USDT`.
 * @param symbol The symbol.
 * @return `true` if it is.
 */
inline bool usdt_market(std::string_view symbol) {
  return symbol.size() > quote_asset.size() && symbol.substr(symbol.size() - quote_asset.size()) == quote_asset &&
    valid_asset(symbol.substr(0, symbol.size() - quote_asset.size()));
}

/**
 * @brief The identity of a USDT market.
 * @param symbol The symbol, such as `BTCUSDT`.
 * @return `Country::KR`, `Venue::UNSPECIFIED`, the symbol.
 */
inline InstrumentId instrument_of(std::string symbol) {
  return InstrumentId{Country::KR, Venue::UNSPECIFIED, std::move(symbol)};
}

/**
 * @brief Refuses an identity that is not a USDT market.
 * @param instrument The identity.
 * @return The refusal, or none.
 */
inline std::optional<BrokerError> unsupported_instrument(const InstrumentId& instrument) {
  if (
    instrument.country_ != Country::KR || instrument.venue_ != Venue::UNSPECIFIED || !usdt_market(instrument.symbol_)
  ) {
    return refusal(
      "instrument_unsupported",
      "the adapter takes USDT markets: Country::KR, Venue::UNSPECIFIED and a symbol such as BTCUSDT"
    );
  }
  return std::nullopt;
}

/**
 * @brief An order's reference, `SYMBOL:orderId`: query and cancel need both.
 * @param symbol The symbol.
 * @param order_id Binance's order id.
 * @return The reference.
 */
inline std::string reference_of(const std::string& symbol, std::int64_t order_id) {
  return symbol + ":" + std::to_string(order_id);
}

/**
 * @brief Reads a non-negative decimal integer.
 * @param text The text.
 * @return The value, or none when it is not 1 to 18 digits.
 */
inline std::optional<std::int64_t> non_negative_integer(std::string_view text) {
  if (text.empty() || text.size() > 18 || !broker_detail::decimal_digits(text, text.size())) {
    return std::nullopt;
  }
  std::int64_t value = 0;
  for (const char ch : text) {
    value = value * 10 + (ch - '0');
  }
  return value;
}

/**
 * @brief Reads an order's reference.
 * @param reference The text, `SYMBOL:orderId`.
 * @return The cancellation it names, or none when it is not a USDT market and an order id from 0.
 */
inline std::optional<Amendment> parse_reference(std::string_view reference) {
  const auto colon = reference.find(':');
  if (colon == std::string_view::npos || !usdt_market(reference.substr(0, colon))) {
    return std::nullopt;
  }
  const auto id = non_negative_integer(reference.substr(colon + 1));
  if (!id) {
    return std::nullopt;
  }
  return Amendment{std::string(reference.substr(0, colon)), *id};
}

/**
 * @brief The refusal of a reference that is not `SYMBOL:orderId`.
 * @return The refusal.
 */
inline BrokerError invalid_reference() {
  return refusal("invalid_reference", "a Binance order reference is SYMBOL:orderId");
}

/**
 * @brief Whether a client order id is 1 to 36 letters, digits, `-` or `_`.
 * @param id The id.
 * @return `true` if it is.
 */
inline bool valid_client_id(std::string_view id) {
  return !id.empty() && id.size() <= client_id_limit &&
    id.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_") == std::string_view::npos;
}

/**
 * @brief Checks an order against the shapes the adapter sends, before any request; the session's `validate_place`
 *   and the client's `place_order` both call it.
 *
 * Sent: a limit that is good till cancelled or immediate or cancel, and a market buy or sell by base quantity. Binance
 * has no day order, so a `DAY` limit is sent good till cancelled. Prices and quantities are left to Binance's filters.
 * Everything else is refused, a notional order first.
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
    return refusal("venue_unsupported", "Binance takes no route; leave the venue unspecified");
  }
  if (order.session_ != OrderSession::REGULAR) {
    return refusal("session_unsupported", "Binance has one continuous session");
  }
  if (order.trigger_price_) {
    return refusal("order_type_unsupported", "the adapter sends no stop orders, so no trigger price");
  }
  if (order.side_ != OrderSide::BUY && order.side_ != OrderSide::SELL) {
    return refusal("invalid_side", "an order is a buy or a sell");
  }
  if (order.client_order_id_ && !valid_client_id(*order.client_order_id_)) {
    return refusal("invalid_client_order_id", "a client order id is 1 to 36 letters, digits, - or _");
  }
  if (decimal_normalized(order.quantity_).coefficient() <= 0) {
    return refusal("invalid_quantity", "a quantity is positive");
  }
  if (order.type_ == OrderType::MARKET) {
    if (order.time_in_force_ != TimeInForce::DAY) {
      return refusal("time_in_force_unsupported", "a market order takes DAY only; it carries no time in force");
    }
    if (order.price_) {
      return refusal("invalid_price", "a market order carries no price");
    }
    return std::nullopt;
  }
  if (order.type_ != OrderType::LIMIT) {
    return refusal("order_type_unsupported", "the adapter sends limit and market orders only");
  }
  if (
    order.time_in_force_ != TimeInForce::DAY && order.time_in_force_ != TimeInForce::GOOD_TILL_CANCELLED &&
    order.time_in_force_ != TimeInForce::IMMEDIATE_OR_CANCEL
  ) {
    return refusal(
      "time_in_force_unsupported",
      "a Binance limit is DAY (sent good till cancelled), GOOD_TILL_CANCELLED or "
      "IMMEDIATE_OR_CANCEL"
    );
  }
  if (!order.price_ || decimal_normalized(*order.price_).coefficient() <= 0) {
    return refusal("invalid_price", "a limit order needs a positive price");
  }
  return std::nullopt;
}

/**
 * @brief The fields of a new order `validate_order` accepts, in the order they are sent and signed.
 * @param order The order.
 * @return The fields, or the refusal.
 */
inline Result<Fields> order_fields(const OrderRequest& order) {
  if (auto refused = validate_order(order)) {
    return Result<Fields>(std::move(*refused));
  }
  const bool limit = order.type_ == OrderType::LIMIT;
  Fields fields{
    {"symbol", order.instrument_.symbol_},
    {"side", order.side_ == OrderSide::BUY ? "BUY" : "SELL"},
    {"type", limit ? "LIMIT" : "MARKET"},
  };
  if (limit) {
    fields.emplace_back("timeInForce", order.time_in_force_ == TimeInForce::IMMEDIATE_OR_CANCEL ? "IOC" : "GTC");
  }
  fields.emplace_back("quantity", decimal_normalized(order.quantity_).str());
  if (limit) {
    fields.emplace_back("price", decimal_normalized(*order.price_).str());
  }
  if (order.client_order_id_) {
    fields.emplace_back("newClientOrderId", *order.client_order_id_);
  }
  return Result<Fields>(std::move(fields));
}

/**
 * @brief Binance's kline interval for an interval.
 * @param interval The interval.
 * @return `1m`, `3m`, `5m`, `15m`, `30m`, `1h`, `4h`, `1d`, `1w` or `1M`; empty for 10 minutes and a year, which
 *   Binance does not publish.
 */
inline constexpr std::string_view kline_interval(BarInterval interval) {
  switch (interval) {
    case BarInterval::ONE_MINUTE:
      return "1m";
    case BarInterval::THREE_MINUTES:
      return "3m";
    case BarInterval::FIVE_MINUTES:
      return "5m";
    case BarInterval::FIFTEEN_MINUTES:
      return "15m";
    case BarInterval::THIRTY_MINUTES:
      return "30m";
    case BarInterval::ONE_HOUR:
      return "1h";
    case BarInterval::FOUR_HOURS:
      return "4h";
    case BarInterval::ONE_DAY:
      return "1d";
    case BarInterval::ONE_WEEK:
      return "1w";
    case BarInterval::ONE_MONTH:
      return "1M";
    case BarInterval::TEN_MINUTES:
    case BarInterval::ONE_YEAR:
      return "";
  }
  return "";
}

/**
 * @brief Whether the adapter serves an interval.
 * @param interval The interval.
 * @return `true` for every interval but 10 minutes and a year.
 */
inline constexpr bool serves_interval(BarInterval interval) {
  return !kline_interval(interval).empty();
}

/**
 * @brief Checks a bar query before any request.
 * @param query The query.
 * @return The refusal, or none.
 */
inline std::optional<BrokerError> validate_bar_query(const BarQuery& query) {
  if (!serves_interval(query.interval_)) {
    return refusal("unsupported_interval", "Binance publishes no 10-minute or yearly klines");
  }
  if (query.count_ <= 0) {
    return refusal("invalid_count", "ask for at least one kline");
  }
  return unsupported_instrument(query.instrument_);
}

/**
 * @brief Checks a history query: a USDT market, one valid UTC date (`from_`, `to_`, or both the same), a limit of 1
 *   to 1000, and a cursor that is an order id.
 * @param query The query.
 * @return The refusal, or none.
 */
inline std::optional<BrokerError> history_refusal(const OrderHistoryQuery& query) {
  if (!query.symbol_ || !usdt_market(*query.symbol_)) {
    return refusal("symbol_required", "Binance's order history is asked per USDT market");
  }
  if (!query.from_ && !query.to_) {
    return refusal("date_required", "Binance's order history is asked one UTC date at a time");
  }
  if ((query.from_ && !is_valid_date(*query.from_)) || (query.to_ && !is_valid_date(*query.to_))) {
    return refusal("invalid_date", "the history date must be valid");
  }
  if (
    query.from_ && query.to_ &&
    (query.from_->year_ != query.to_->year_ || query.from_->month_ != query.to_->month_ ||
      query.from_->day_ != query.to_->day_)
  ) {
    return refusal("invalid_range", "Binance's order history is asked one UTC date at a time");
  }
  if (query.limit_ && (*query.limit_ < 1 || *query.limit_ > history_limit)) {
    return refusal("invalid_limit", "Binance's order history takes 1 to 1000 rows");
  }
  if (query.cursor_ && !non_negative_integer(*query.cursor_)) {
    return refusal("invalid_cursor", "a history cursor is an order id");
  }
  return std::nullopt;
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
 * @brief Reads a decimal written as a JSON string, as Binance writes prices and quantities.
 * @param value The value.
 * @return The decimal.
 * @throws std::runtime_error when it is not a string holding a decimal.
 */
inline Decimal64 decimal_of(const json::value& value) {
  if (value.is_string()) {
    try {
      return decimal_normalized(Decimal64::parse(std::string_view(value.as_string())));
    } catch (const std::exception&) {
    }
  }
  throw std::runtime_error("a value is not a decimal");
}

/**
 * @brief Reads a decimal member that must be there.
 * @param object The object.
 * @param key The member.
 * @return The value.
 * @throws std::runtime_error when missing or not a decimal.
 */
inline Decimal64 required(const json::object& object, const char* key) {
  const auto* value = object.if_contains(key);
  if (value == nullptr) {
    throw std::runtime_error(std::string("a field is missing: ") + key);
  }
  try {
    return decimal_of(*value);
  } catch (const std::exception&) {
    throw std::runtime_error(std::string("a field is not a decimal: ") + key);
  }
}

/**
 * @brief Reads a JSON integer.
 * @param value The value.
 * @return The integer.
 * @throws std::runtime_error when it is not an integer that fits.
 */
inline std::int64_t integer_of(const json::value& value) {
  if (value.is_int64()) {
    return value.as_int64();
  }
  if (value.is_uint64() && value.as_uint64() <= static_cast<std::uint64_t>(INT64_MAX)) {
    return static_cast<std::int64_t>(value.as_uint64());
  }
  throw std::runtime_error("a value is not an integer");
}

/**
 * @brief Reads an integer member that must be there.
 * @param object The object.
 * @param key The member.
 * @return The value.
 * @throws std::runtime_error when missing or not an integer.
 */
inline std::int64_t integer(const json::object& object, const char* key) {
  try {
    return broker_detail::json_int64(object, key);
  } catch (const std::exception&) {
    throw std::runtime_error(std::string("an integer field is missing or unreadable: ") + key);
  }
}

/**
 * @brief An instant from Unix milliseconds.
 * @param millis The milliseconds.
 * @return The instant.
 */
inline std::chrono::system_clock::time_point instant(std::int64_t millis) {
  return std::chrono::system_clock::time_point(std::chrono::milliseconds(millis));
}

/**
 * @brief An instant as Unix milliseconds.
 * @param at The instant.
 * @return The milliseconds.
 */
inline std::int64_t millis(std::chrono::system_clock::time_point at) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(at.time_since_epoch()).count();
}

/**
 * @brief The library's status for a Binance order status.
 * @param status Binance's `status`.
 * @param filled Whether anything filled.
 * @return `PENDING` or `PARTIAL_FILLED` while open, `FILLED`, `CANCELED` for `CANCELED`, `EXPIRED` and
 *   `EXPIRED_IN_MATCH` (no expired value exists; the fills say what happened), `REJECTED`, `PENDING_CANCEL`;
 *   `UNKNOWN` otherwise.
 */
inline OrderStatus order_status(std::string_view status, bool filled) {
  if (status == "NEW" || status == "PENDING_NEW") {
    return filled ? OrderStatus::PARTIAL_FILLED : OrderStatus::PENDING;
  }
  if (status == "PARTIALLY_FILLED") {
    return OrderStatus::PARTIAL_FILLED;
  }
  if (status == "FILLED") {
    return OrderStatus::FILLED;
  }
  if (status == "CANCELED" || status == "EXPIRED" || status == "EXPIRED_IN_MATCH") {
    return OrderStatus::CANCELED;
  }
  if (status == "REJECTED") {
    return OrderStatus::REJECTED;
  }
  if (status == "PENDING_CANCEL") {
    return OrderStatus::PENDING_CANCEL;
  }
  return OrderStatus::UNKNOWN;
}

/**
 * @brief One order from a Binance order row (query, open orders, all orders); no commission, which those rows do
 *   not carry.
 *
 * Only IOC and FOK are read as such: a GTC row was sent either `DAY` or good till cancelled, and reads as
 * `TimeInForce::UNKNOWN`. A market row carries no price (Binance writes `"0"`).
 * @param row The row.
 * @return The order.
 * @throws std::runtime_error when a field the order needs is missing or unreadable.
 */
inline OrderSnapshot order_of(const json::object& row) {
  OrderSnapshot order;
  const auto symbol = text(row, "symbol");
  if (!usdt_market(symbol)) {
    throw std::runtime_error("an order is not in a USDT market");
  }
  const auto id = integer(row, "orderId");
  if (id < 0) {
    throw std::runtime_error("an order has no order id");
  }
  order.order_id_ = reference_of(symbol, id);
  order.instrument_ = instrument_of(symbol);
  const auto side = text(row, "side");
  if (side != "BUY" && side != "SELL") {
    throw std::runtime_error("an order's side cannot be read");
  }
  order.side_ = side == "BUY" ? OrderSide::BUY : OrderSide::SELL;
  const auto type = text(row, "type");
  order.type_ = type == "LIMIT" ? OrderType::LIMIT : type == "MARKET" ? OrderType::MARKET : OrderType::UNKNOWN;
  const auto condition = text(row, "timeInForce");
  if (condition == "IOC") {
    order.time_in_force_ = TimeInForce::IMMEDIATE_OR_CANCEL;
  } else if (condition == "FOK") {
    order.time_in_force_ = TimeInForce::FILL_OR_KILL;
  }
  order.session_ = OrderSession::REGULAR;
  order.currency_ = usdt();
  const auto price = required(row, "price");
  if (type != "MARKET" && price.coefficient() > 0) {
    order.price_ = price;
  }
  order.quantity_ = required(row, "origQty");
  const auto filled = required(row, "executedQty");
  if (filled.coefficient() < 0) {
    throw std::runtime_error("an order's executed quantity is negative");
  }
  order.execution_.filled_quantity_ = filled;
  // A negative `cummulativeQuoteQty` means Binance does not have the figure.
  const auto funds = required(row, "cummulativeQuoteQty");
  if (filled.coefficient() > 0 && funds.coefficient() >= 0) {
    order.execution_.filled_amount_ = Money{funds, usdt()};
    order.execution_.average_filled_price_ = decimal_divide(funds, filled, 8);
  }
  order.status_ = order_status(text(row, "status"), filled.coefficient() != 0);
  if (row.if_contains("time") != nullptr) {
    order.ordered_at_ = instant(integer(row, "time"));
  }
  return order;
}

/**
 * @brief The error a failed reply carries.
 *
 * -1006 and -1007 leave the outcome unknown (`PROTOCOL`) whatever the status, and so do -1000 and -1001 on an order
 * call; 418 and 429 are `RATE_LIMIT`, with `Retry-After` when it states a wait; a 5xx on an order call is `HTTP`
 * whatever its code; 401, -2014 and -2015 are `AUTHENTICATION`; anything else is `HTTP` with its status, so a 5xx
 * stays an unknown outcome and a 4xx a refusal.
 *
 * @param status The status.
 * @param body The body.
 * @param retry_after The `Retry-After` header in seconds, if any.
 * @param order_call Whether the call placed or cancelled an order.
 * @return The error, `reached_broker_` set.
 */
inline BrokerError reply_error(
  int status, std::string_view body, std::optional<std::int64_t> retry_after, bool order_call = false
) {
  BrokerError error;
  error.reached_broker_ = true;
  error.http_status_ = status;
  std::optional<std::int64_t> code;
  boost::system::error_code ec;
  const auto value = json::parse(body, ec);
  if (!ec && value.is_object()) {
    const auto& object = value.as_object();
    try {
      code = broker_detail::json_int64(object, "code");
    } catch (const std::exception&) {
    }
    const auto message = text(object, "msg");
    if (!message.empty()) {
      error.message_ = "Binance: " + message;
    }
  }
  if (error.message_.empty()) {
    error.message_ = "Binance answered HTTP " + std::to_string(status);
  }
  if (code) {
    error.broker_code_ = std::to_string(*code);
  }
  const bool unknown = code && (*code == -1006 || *code == -1007 || (order_call && (*code == -1000 || *code == -1001)));
  if (unknown) {
    error.category_ = ErrorCategory::PROTOCOL;
  } else if (status == 418 || status == 429) {
    error.category_ = ErrorCategory::RATE_LIMIT;
    if (retry_after && *retry_after > 0) {
      error.retry_after_ = std::chrono::seconds(*retry_after);
    }
  } else if (order_call && status >= 500) {
    error.category_ = ErrorCategory::HTTP;
  } else if (status == 401 || (code && (*code == -2014 || *code == -2015))) {
    error.category_ = ErrorCategory::AUTHENTICATION;
  } else {
    error.category_ = ErrorCategory::HTTP;
  }
  return error;
}

/**
 * @brief Checks a new order's success reply against the order sent: an order id from 0, the same symbol, side, type,
 *   time in force (a limit), quantity, price (a limit) and client order id (one sent).
 * @param row The reply.
 * @param fields The fields sent.
 * @return The acknowledgement, or a `PROTOCOL` error (reached: the order may exist).
 */
inline Result<Ack> check_placed(const json::object& row, const Fields& fields) {
  const auto field = [&fields](std::string_view key) -> std::optional<std::string> {
    for (const auto& [name, value] : fields) {
      if (name == key) {
        return value;
      }
    }
    return std::nullopt;
  };
  const auto same_number = [&row](const char* key, const std::optional<std::string>& sent) {
    if (!sent) {
      return true;
    }
    try {
      return required(row, key) == decimal_normalized(Decimal64::parse(*sent));
    } catch (const std::exception&) {
      return false;
    }
  };
  std::optional<std::int64_t> id;
  try {
    id = integer(row, "orderId");
  } catch (const std::exception&) {
  }
  const auto symbol = field("symbol").value_or("");
  const auto condition = field("timeInForce");
  const auto client_id = field("newClientOrderId");
  const bool matches = id && *id >= 0 && text(row, "symbol") == symbol && text(row, "side") == field("side") &&
    text(row, "type") == field("type") && (!condition || text(row, "timeInForce") == *condition) &&
    same_number("origQty", field("quantity")) && same_number("price", field("price")) &&
    (!client_id || text(row, "clientOrderId") == *client_id);
  if (!matches) {
    BrokerError error;
    error.category_ = ErrorCategory::PROTOCOL;
    error.reached_broker_ = true;
    error.broker_code_ = "mismatched_reply";
    error.message_ = "Binance's reply to an order does not describe the order sent; read it back";
    return Result<Ack>(std::move(error));
  }
  Ack ack;
  ack.order_id_ = reference_of(symbol, *id);
  ack.client_order_id_ = client_id;
  return Result<Ack>(std::move(ack));
}

/** @brief An order's trades added up: the quantity, and the commission per asset. */
struct TradeSum {
  /** @brief The quantity traded. */
  Decimal64 quantity_;
  /** @brief The commission charged, per asset. */
  std::map<std::string, Decimal64> charged_;
};

/**
 * @brief Adds one `myTrades` row to a sum.
 * @param sum The sum.
 * @param trade The row.
 * @throws std::runtime_error if a field is missing or a total does not fit.
 */
inline void add_trade(TradeSum& sum, const json::object& trade) {
  const auto quantity = decimal_add(sum.quantity_, required(trade, "qty"));
  auto& total = sum.charged_[text(trade, "commissionAsset")];
  const auto fee = decimal_add(total, required(trade, "commission"));
  if (!quantity || !fee) {
    throw std::runtime_error("the trades do not fit");
  }
  sum.quantity_ = *quantity;
  total = *fee;
}

/**
 * @brief Returns the commission of an order's trades.
 * @param sum The trades.
 * @return Zero in USDT when nothing was charged, the one asset charged, or unset for several or an invalid asset.
 */
inline std::optional<Money> commission_of(const TradeSum& sum) {
  const std::pair<const std::string, Decimal64>* charged = nullptr;
  for (const auto& entry : sum.charged_) {
    if (entry.second.coefficient() != 0) {
      if (charged) {
        return std::nullopt;
      }
      charged = &entry;
    }
  }
  if (!charged) {
    return Money{Decimal64(), usdt()};
  }
  if (!valid_asset(charged->first)) {
    return std::nullopt;
  }
  return Money{decimal_normalized(charged->second), Currency(charged->first)};
}

} // namespace detail

/**
 * @brief A blocking client for Binance Spot's USDT markets on the Spot testnet.
 *
 * One `network::AsyncHttpClient` to `Config::host()`, driven per call on a private event loop; not thread-safe.
 * Account and order requests carry an Ed25519 signature; market data is unsigned. Orders and cancellations are sent
 * once, never again.
 *
 * @tparam Transport `Rest`, the only transport shipped.
 */
template <typename Transport = Rest>
class Client {
  static_assert(std::is_same<Transport, Rest>::value, "REST is the only Binance transport shipped");

public:
  /**
   * @brief Constructs a client and loads the private key; it connects on the first request.
   * @param context The TLS context; borrowed, and must outlive the client.
   * @param config The credentials.
   * @param options HTTP options; an empty `rate_limit_` gets the default pacing.
   * @param store Ignored: Binance has no token to keep. Accepted so `network::make_client` can build the client.
   * @throws std::invalid_argument if `config.is_demo_` is `false`; std::runtime_error if the key file cannot be
   *   loaded as an Ed25519 key.
   */
  Client(
    ssl::context& context, Config config, network::HttpClientOptions options = {},
    std::shared_ptr<network::TokenStore> store = nullptr
  )
  : config_(std::move(config)), signer_(load(config_)) {
    static_cast<void>(store);
    if (!options.rate_limit_) {
      options.rate_limit_ = default_rate_limit();
    }
    http_ =
      std::make_shared<network::AsyncHttpClient>(ioc_.get_executor(), context, config_.host(), config_.port(), options);
  }

  /**
   * @brief The pacing the connection gets when the caller sets none.
   * @return `RateLimitBudget{10, 1, 2}`.
   */
  static network::RateLimitBudget default_rate_limit() noexcept {
    return network::RateLimitBudget{10, 1, 2};
  }

  /**
   * @brief Returns the configuration.
   * @return The configuration.
   */
  const Config& config() const noexcept {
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
   * @brief Returns the assets held as USDT markets (`/api/v3/account`): quantity `free` plus `locked`, sellable
   *   `free`; no cost, which Binance does not report.
   * @param account The account (empty).
   * @return The holdings, or an error.
   */
  Result<HoldingsSnapshot> holdings(Account account = {}) {
    static_cast<void>(account);
    return attempt<HoldingsSnapshot>([&] {
      HoldingsSnapshot snapshot;
      for (const auto& value : balances()) {
        const auto& row = value.as_object();
        const auto asset = detail::text(row, "asset");
        if (asset == detail::quote_asset || !detail::valid_asset(asset)) {
          continue;
        }
        const auto free = detail::required(row, "free");
        const auto held = decimal_add(free, detail::required(row, "locked"));
        if (!held) {
          throw std::runtime_error("a balance does not fit");
        }
        if (decimal_normalized(*held).coefficient() == 0) {
          continue;
        }
        HoldingPosition position;
        position.instrument_ = detail::instrument_of(asset + std::string(detail::quote_asset));
        position.quantity_ = *held;
        position.sellable_quantity_ = free;
        // Binance reports no cost or value: zero, in the market's currency rather than the default won.
        position.purchase_value_ = Money{Decimal64(), detail::usdt()};
        position.market_value_ = Money{Decimal64(), detail::usdt()};
        position.unrealized_profit_loss_ = Money{Decimal64(), detail::usdt()};
        snapshot.positions_.push_back(std::move(position));
      }
      // `free` already excludes what resting sells lock, so deducting them again over-refuses: the safe side.
      snapshot.sellable_basis_ =
        SellableBasis{SellableBasis::Coverage::WHOLE_HOLDING, SellableBasis::RestingTreatment::DEDUCT, false};
      snapshot.received_at_ = clock_();
      return snapshot;
    });
  }

  /**
   * @brief Returns the free USDT (`/api/v3/account`).
   * @param currency The currency; only USDT.
   * @param account The account (empty).
   * @return The figure, or an error.
   */
  Result<BuyingPower> buying_power(Currency currency, Account account = {}) {
    static_cast<void>(account);
    if (!(currency == detail::usdt())) {
      return Result<BuyingPower>(detail::refusal("currency_unsupported", "buying power is in USDT"));
    }
    return attempt<BuyingPower>([&] {
      BuyingPower power;
      power.cash_ = Money{Decimal64(), detail::usdt()};
      for (const auto& value : balances()) {
        const auto& row = value.as_object();
        if (detail::text(row, "asset") == detail::quote_asset) {
          power.cash_.amount_ = detail::required(row, "free");
        }
      }
      power.received_at_ = clock_();
      return power;
    });
  }

  /**
   * @brief Returns a USDT market's last price (`/api/v3/ticker/price`).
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
   * @brief Returns USDT markets' last prices in one request (`/api/v3/ticker/price?symbols=`), in the order asked.
   * @param instruments The markets, at least one, none twice.
   * @return The quotes, or an error; a market missing from the reply is a `PROTOCOL` error.
   */
  Result<std::vector<QuoteSnapshot>> prices(std::vector<InstrumentId> instruments) {
    if (instruments.empty()) {
      return Result<std::vector<QuoteSnapshot>>(detail::refusal("invalid_request", "ask for at least one market"));
    }
    std::string symbols = "[";
    std::set<std::string> asked;
    for (const auto& instrument : instruments) {
      if (auto refused = detail::unsupported_instrument(instrument)) {
        return Result<std::vector<QuoteSnapshot>>(std::move(*refused));
      }
      if (!asked.insert(instrument.symbol_).second) {
        return Result<std::vector<QuoteSnapshot>>(detail::refusal("invalid_request", "a market is asked twice"));
      }
      symbols += (symbols.size() > 1 ? ",\"" : "\"") + instrument.symbol_ + "\"";
    }
    symbols += "]";
    return attempt<std::vector<QuoteSnapshot>>([&] {
      const auto reply =
        get("/api/v3/ticker/price", {{"symbols", symbols}}, network::RateLimitGroup::MARKET_DATA, false);
      if (!reply.is_array()) {
        throw std::runtime_error("the prices are not a list");
      }
      std::vector<QuoteSnapshot> quotes;
      for (const auto& instrument : instruments) {
        const json::object* found = nullptr;
        for (const auto& value : reply.as_array()) {
          if (value.is_object() && detail::text(value.as_object(), "symbol") == instrument.symbol_) {
            found = &value.as_object();
          }
        }
        if (found == nullptr) {
          throw std::runtime_error("the prices omit " + instrument.symbol_);
        }
        QuoteSnapshot quote;
        quote.instrument_ = instrument;
        quote.currency_ = detail::usdt();
        quote.last_price_ = detail::required(*found, "price");
        quote.received_at_ = clock_();
        quotes.push_back(std::move(quote));
      }
      return quotes;
    });
  }

  /**
   * @brief Returns klines, oldest first, stamped at their open in UTC (`/api/v3/klines`).
   *
   * One request of up to 1000 unless `page_through_`; a kline whose period has not ended is left out.
   *
   * @param query The query.
   * @return The klines, or an error.
   */
  Result<BarSeries> bars(BarQuery query) {
    if (auto refused = detail::validate_bar_query(query)) {
      return Result<BarSeries>(std::move(*refused));
    }
    return attempt<BarSeries>([&] {
      const auto now = clock_();
      BarSeries series;
      series.instrument_ = query.instrument_;
      series.interval_ = query.interval_;
      series.stamp_ = BarStamp::OPEN;
      series.currency_ = detail::usdt();
      series.adjusted_ = false;
      std::optional<std::int64_t> end;
      if (query.before_) {
        end = detail::millis(*query.before_);
      }
      // Pages arrive oldest first; each is put before the ones already read.
      std::vector<Bar> newest_first;
      for (int page = 1; static_cast<int>(newest_first.size()) < query.count_; ++page) {
        detail::Fields fields{
          {"symbol", query.instrument_.symbol_},
          {"interval", std::string(detail::kline_interval(query.interval_))},
        };
        if (end) {
          fields.emplace_back("endTime", std::to_string(*end));
        }
        fields.emplace_back("limit", std::to_string(detail::kline_page_size));
        const auto reply = get("/api/v3/klines", fields, network::RateLimitGroup::MARKET_DATA, false);
        if (!reply.is_array()) {
          throw std::runtime_error("the klines are not a list");
        }
        const auto& rows = reply.as_array();
        std::optional<std::int64_t> oldest;
        for (auto it = rows.rbegin(); it != rows.rend(); ++it) {
          if (!it->is_array() || it->as_array().size() < 8) {
            throw std::runtime_error("a kline is not a list of its fields");
          }
          const auto& row = it->as_array();
          const auto opens = detail::integer_of(row[0]);
          const auto closes = detail::integer_of(row[6]);
          if ((oldest && opens >= *oldest) || (end && opens > *end)) {
            throw std::runtime_error("the klines are out of order or past the end asked");
          }
          oldest = opens;
          if (closes >= detail::millis(now) || static_cast<int>(newest_first.size()) == query.count_) {
            continue;
          }
          Bar bar;
          bar.timestamp_ = detail::instant(opens);
          bar.open_ = detail::decimal_of(row[1]);
          bar.high_ = detail::decimal_of(row[2]);
          bar.low_ = detail::decimal_of(row[3]);
          bar.close_ = detail::decimal_of(row[4]);
          bar.volume_ = detail::decimal_of(row[5]);
          bar.traded_value_ = detail::decimal_of(row[7]);
          newest_first.push_back(std::move(bar));
        }
        if (!query.page_through_ || static_cast<int>(rows.size()) < detail::kline_page_size || !oldest) {
          break;
        }
        if (page >= detail::kline_page_budget) {
          throw Failure{incomplete("Binance offered more klines after the page budget")};
        }
        end = *oldest - 1;
      }
      series.bars_.assign(newest_first.rbegin(), newest_first.rend());
      if (!series.ascending()) {
        throw std::runtime_error("the klines are out of order or repeated");
      }
      series.received_at_ = clock_();
      return series;
    });
  }

  /**
   * @brief Returns a USDT market's reference data (`/api/v3/exchangeInfo?symbol=`): `CRYPTO`, USDT, the lot from
   *   `LOT_SIZE`'s `stepSize`, and one price band of `PRICE_FILTER`'s `tickSize`.
   * @param instrument The market.
   * @return The instrument, or an error; a market whose base asset is longer than 8 characters, or whose filters
   *   lack the step or tick, is refused (reached).
   */
  Result<Instrument> instrument(InstrumentId instrument) {
    if (auto refused = detail::unsupported_instrument(instrument)) {
      return Result<Instrument>(std::move(*refused));
    }
    return attempt<Instrument>([&] {
      const auto reply =
        get("/api/v3/exchangeInfo", {{"symbol", instrument.symbol_}}, network::RateLimitGroup::REFERENCE, false);
      const auto* symbols = reply.is_object() ? reply.as_object().if_contains("symbols") : nullptr;
      if (symbols == nullptr || !symbols->is_array()) {
        throw std::runtime_error("the exchange information has no symbols");
      }
      for (const auto& value : symbols->as_array()) {
        if (!value.is_object() || detail::text(value.as_object(), "symbol") != instrument.symbol_) {
          continue;
        }
        const auto& row = value.as_object();
        if (
          detail::text(row, "quoteAsset") != detail::quote_asset || !detail::valid_asset(detail::text(row, "baseAsset"))
        ) {
          auto error = detail::refusal("market_unsupported", "the adapter takes markets whose assets fit 8 characters");
          error.reached_broker_ = true;
          throw Failure{std::move(error)};
        }
        std::optional<Decimal64> step;
        std::optional<Decimal64> tick;
        const auto* filters = row.if_contains("filters");
        if (filters != nullptr && filters->is_array()) {
          for (const auto& filter : filters->as_array()) {
            if (!filter.is_object()) {
              continue;
            }
            const auto type = detail::text(filter.as_object(), "filterType");
            if (type == "LOT_SIZE") {
              step = detail::required(filter.as_object(), "stepSize");
            } else if (type == "PRICE_FILTER") {
              tick = detail::required(filter.as_object(), "tickSize");
            }
          }
        }
        if (!step || !tick || step->coefficient() <= 0 || tick->coefficient() <= 0) {
          throw std::runtime_error("the market states no lot step or price tick");
        }
        Instrument out;
        out.id_ = detail::instrument_of(instrument.symbol_);
        out.name_ = instrument.symbol_;
        out.english_name_ = detail::text(row, "baseAsset");
        out.segment_ = market_segment("BINANCE");
        out.type_ = SecurityType::CRYPTO;
        out.status_ = detail::text(row, "status") == "TRADING" ? InstrumentStatus::ACTIVE : InstrumentStatus::UNKNOWN;
        out.currency_ = detail::usdt();
        out.lot_size_ = *step;
        out.price_rule_.kind_ = PriceRule::Kind::STATED;
        out.price_rule_.source_ = "Binance PRICE_FILTER tickSize of " + instrument.symbol_;
        out.price_rule_.bands_ = {TickBand{Decimal64(), *tick}};
        return out;
      }
      throw std::runtime_error("the exchange information omits " + instrument.symbol_);
    });
  }

  /**
   * @brief Returns three adjacent full UTC days, from `from` or from yesterday, each open all day; no request.
   * @param country The country; only `Country::KR`, the adapter's identity.
   * @param from The first day, or none for yesterday.
   * @return The calendar, or a refusal.
   */
  Result<TradingCalendar> calendar(Country country, std::optional<Date> from = std::nullopt) {
    if (country != Country::KR) {
      return Result<TradingCalendar>(detail::refusal("market_unsupported", "Binance's calendar is Country::KR's"));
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
   * @brief Places an order once (`POST /api/v3/order`), after `detail::validate_order`.
   *
   * A 4xx refusal is the order not placed; -1000, -1001, -1006, -1007, a 5xx, a failed transport, and a success reply
   * that does not describe the order sent leave the outcome unknown, to be read back.
   *
   * @param account The account (empty).
   * @param order The order.
   * @return The acknowledgement, or an error.
   */
  Result<Ack> place_order(Account account, OrderRequest order) {
    static_cast<void>(account);
    auto fields = detail::order_fields(order);
    if (!fields) {
      return Result<Ack>(std::move(fields.error()));
    }
    auto reply = send(http::verb::post, "/api/v3/order", fields.value(), network::RateLimitGroup::TRADING);
    if (!reply) {
      return Result<Ack>(std::move(reply.error()));
    }
    const auto status = static_cast<int>(reply.value().result_int());
    if (status < 200 || status >= 300) {
      return Result<Ack>(failure(reply.value(), true));
    }
    auto ack = read_send<Ack>(reply.value(), [&](const json::object& row) {
      return detail::check_placed(row, fields.value());
    });
    if (ack) {
      ack.value().received_at_ = clock_();
    }
    return ack;
  }

  /**
   * @brief Cancels one whole order once (`DELETE /api/v3/order`); an order already ended is refused (-2011).
   * @param account The account (empty).
   * @param amendment The order.
   * @return The acknowledgement, or an error.
   */
  Result<Ack> cancel_order(Account account, Amendment amendment) {
    static_cast<void>(account);
    if (!detail::usdt_market(amendment.symbol_) || amendment.order_id_ < 0) {
      return Result<Ack>(detail::invalid_reference());
    }
    auto reply = send(
      http::verb::delete_, "/api/v3/order",
      {{"symbol", amendment.symbol_}, {"orderId", std::to_string(amendment.order_id_)}},
      network::RateLimitGroup::TRADING
    );
    if (!reply) {
      return Result<Ack>(std::move(reply.error()));
    }
    const auto status = static_cast<int>(reply.value().result_int());
    if (status < 200 || status >= 300) {
      return Result<Ack>(failure(reply.value(), true));
    }
    return read_send<Ack>(reply.value(), [&](const json::object& row) {
      std::optional<std::int64_t> id;
      try {
        id = detail::integer(row, "orderId");
      } catch (const std::exception&) {
      }
      if (id != std::optional<std::int64_t>(amendment.order_id_) || detail::text(row, "symbol") != amendment.symbol_) {
        BrokerError error;
        error.category_ = ErrorCategory::PROTOCOL;
        error.reached_broker_ = true;
        error.broker_code_ = "mismatched_reply";
        error.message_ = "Binance's reply to a cancellation names another order; read it back";
        return Result<Ack>(std::move(error));
      }
      Ack ack;
      ack.order_id_ = detail::reference_of(amendment.symbol_, amendment.order_id_);
      ack.received_at_ = clock_();
      return Result<Ack>(std::move(ack));
    });
  }

  /**
   * @brief Returns the account's open USDT-market orders (`/api/v3/openOrders`, every symbol).
   * @param account The account (empty).
   * @return The orders, or an error; an order listed twice is a `PROTOCOL` error.
   */
  Result<WorkingOrders<Broker>> working_orders(Account account = {}) {
    static_cast<void>(account);
    return attempt<WorkingOrders<Broker>>([&] {
      const auto reply = get("/api/v3/openOrders", {}, network::RateLimitGroup::ACCOUNT, true);
      if (!reply.is_array()) {
        throw std::runtime_error("the open orders are not a list");
      }
      WorkingOrders<Broker> open;
      std::set<std::string> seen;
      for (const auto& value : reply.as_array()) {
        if (!value.is_object()) {
          throw std::runtime_error("an open order is not an object");
        }
        const auto& row = value.as_object();
        if (!detail::usdt_market(detail::text(row, "symbol"))) {
          continue;
        }
        WorkingOrder<Broker> working;
        working.order_ = detail::order_of(row);
        if (!seen.insert(working.order_.order_id_).second) {
          throw std::runtime_error("the open orders list one twice");
        }
        working.ref_.primary_ = working.order_.order_id_;
        working.amendable_quantity_ =
          decimal_subtract(working.order_.quantity_, working.order_.execution_.filled_quantity_);
        open.orders_.push_back(std::move(working));
      }
      open.received_at_ = clock_();
      return open;
    });
  }

  /**
   * @brief Returns one order by its reference (`/api/v3/order`), without its commission.
   * @param account The account (empty).
   * @param id The reference, `SYMBOL:orderId`.
   * @return The order, or an error.
   */
  Result<OrderSnapshot> order_by_id(Account account, const std::string& id) {
    static_cast<void>(account);
    const auto named = detail::parse_reference(id);
    if (!named) {
      return Result<OrderSnapshot>(detail::invalid_reference());
    }
    return attempt<OrderSnapshot>([&] {
      const auto reply = get(
        "/api/v3/order", {{"symbol", named->symbol_}, {"orderId", std::to_string(named->order_id_)}},
        network::RateLimitGroup::ACCOUNT, true
      );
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
   * @brief Returns one USDT market's orders created on one UTC date (`/api/v3/allOrders`), by order id, each that
   *   ended with a fill carrying its commission from its trades (`/api/v3/myTrades`).
   *
   * Binance dates its order history by each order's last update, so the read does not ask by date: it walks the
   * market's orders by order id (`orderId`, from the cursor or 0), 1000 a page, to the last order. It keeps the orders
   * created on the date (each with its creation time) and skips the rest. A page returns at most the query's limit;
   * the cursor is the next order id, given while the reply was a full 1000 or rows of it were left at the limit. Each
   * order is read once, in the state of the page that carried it. A live loop reads 20 pages per date and symbol,
   * each up to 1000 of Binance's rows and up to its limit of kept rows (100 by default), so a market with more orders
   * than that fails the read. A commission is the trades' sum: zero in USDT when every trade charged nothing,
   * otherwise as Binance states it when one asset carries it, and unset when several do.
   * The trades are read for the whole market, from the earliest creation among the orders needing one to the end of
   * the date, 1000 a page and up to 20 pages; an order whose trades there do not add up to its executed quantity, or
   * every such order when that read fails short of a rate limit, is read by its own id, and its trades that still do not
   * add up fail the read.
   *
   * @param account The account (empty).
   * @param query The query; see `detail::history_refusal`.
   * @return The page, or an error.
   */
  Result<OrderPage> order_history(Account account, OrderHistoryQuery query) {
    static_cast<void>(account);
    if (auto refused = detail::history_refusal(query)) {
      return Result<OrderPage>(std::move(*refused));
    }
    return attempt<OrderPage>([&] {
      const auto& symbol = *query.symbol_;
      const auto day = query.from_ ? *query.from_ : *query.to_;
      const std::int64_t start = detail::days_from_civil(day) * 86400000;
      const std::int64_t end = start + 86400000 - 1;
      const auto limit = static_cast<std::size_t>(query.limit_.value_or(detail::history_limit));
      const auto from = query.cursor_ ? *detail::non_negative_integer(*query.cursor_) : std::int64_t{0};
      const auto reply = get(
        "/api/v3/allOrders",
        {{"symbol", symbol}, {"orderId", std::to_string(from)}, {"limit", std::to_string(detail::history_limit)}},
        network::RateLimitGroup::ACCOUNT, true
      );
      if (!reply.is_array()) {
        throw std::runtime_error("the orders are not a list");
      }
      const auto& rows = reply.as_array();
      OrderPage page;
      std::vector<std::pair<std::size_t, std::int64_t>> owed;
      std::int64_t earliest = end;
      std::int64_t last = from - 1;
      std::size_t consumed = 0;
      for (const auto& value : rows) {
        ++consumed;
        if (!value.is_object()) {
          throw std::runtime_error("an order is not an object");
        }
        const auto& row = value.as_object();
        if (detail::text(row, "symbol") != symbol) {
          throw std::runtime_error("an order is for another market");
        }
        const auto id = detail::integer(row, "orderId");
        if (id <= last) {
          throw std::runtime_error("the orders are out of order");
        }
        last = id;
        // Binance states no order of creation times by order id, so the walk reads every order to the end.
        const auto created = detail::integer(row, "time");
        if (created < start || created > end) {
          continue;
        }
        auto order = detail::order_of(row);
        const bool ended = order.status_ == OrderStatus::FILLED || order.status_ == OrderStatus::CANCELED ||
          order.status_ == OrderStatus::REJECTED;
        if (ended && order.execution_.filled_quantity_.coefficient() > 0) {
          owed.emplace_back(page.orders_.size(), id);
          earliest = std::min(earliest, created);
        }
        page.orders_.push_back(std::move(order));
        if (page.orders_.size() == limit) {
          break;
        }
      }
      if (!owed.empty()) {
        std::set<std::int64_t> wanted;
        for (const auto& entry : owed) {
          wanted.insert(entry.second);
        }
        // A failed bulk read leaves every order to its own read; a rate limit fails the page.
        std::map<std::int64_t, detail::TradeSum> traded;
        try {
          traded = day_trades(symbol, earliest, start, end, wanted);
        } catch (const Failure& failure) {
          if (error_category_is_rate_limit(failure.error_.category_)) {
            throw;
          }
        } catch (const std::exception&) {
        }
        for (const auto& [at, id] : owed) {
          auto& execution = page.orders_[at].execution_;
          const auto found = traded.find(id);
          if (
            found != traded.end() &&
            decimal_normalized(found->second.quantity_) == decimal_normalized(execution.filled_quantity_)
          ) {
            execution.commission_ = detail::commission_of(found->second);
          } else {
            execution.commission_ = commission(symbol, id, execution.filled_quantity_);
          }
        }
      }
      // More follows a full reply, or rows of this one left unread at the caller's limit; a short reply read to its end
      // ends the walk.
      if (consumed < rows.size() || rows.size() >= static_cast<std::size_t>(detail::history_limit)) {
        page.next_cursor_ = std::to_string(last + 1);
      }
      page.received_at_ = clock_();
      return page;
    });
  }

private:
  friend struct ClientTestAccess;

  /** @brief A failure carried out of a reader. */
  struct Failure {
    /** @brief The error. */
    BrokerError error_;
  };

  // Refuses a real account, then loads the key; a member initializer, so the key is loaded before the transport.
  static detail::Signer load(const Config& config) {
    if (!config.is_demo_) {
      throw std::invalid_argument("Binance: the library serves the Spot testnet only; is_demo_ must be true");
    }
    return detail::Signer::from_file(config.private_key_path());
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

  // The trades of the orders `wanted` in `symbol` from `from` to `end`, within the UTC date from `start`, read for the
  // whole market and continued by `fromId`; stops at the page budget, a full page with nothing new or a trade after the
  // date, so a sum may be short.
  std::map<std::int64_t, detail::TradeSum> day_trades(
    const std::string& symbol, std::int64_t from, std::int64_t start, std::int64_t end,
    const std::set<std::int64_t>& wanted
  ) {
    std::map<std::int64_t, detail::TradeSum> sums;
    std::set<std::pair<std::int64_t, std::int64_t>> seen;
    detail::Fields fields{{"symbol", symbol}, {"startTime", std::to_string(from)}, {"endTime", std::to_string(end)}};
    for (int page = 1; page <= detail::trade_page_budget; ++page) {
      fields.emplace_back("limit", std::to_string(detail::history_limit));
      const auto reply = get("/api/v3/myTrades", fields, network::RateLimitGroup::ACCOUNT, true);
      if (!reply.is_array()) {
        throw std::runtime_error("the trades are not a list");
      }
      bool fresh = false;
      std::int64_t last = 0;
      for (const auto& value : reply.as_array()) {
        if (!value.is_object()) {
          throw std::runtime_error("a trade is not an object");
        }
        const auto& trade = value.as_object();
        if (detail::text(trade, "symbol") != symbol) {
          throw std::runtime_error("a trade is for another market");
        }
        const auto time = detail::integer(trade, "time");
        if (time < start || time > end) {
          return sums;
        }
        const auto id = detail::integer(trade, "id");
        const auto order = detail::integer(trade, "orderId");
        last = std::max(last, id);
        if (!seen.emplace(order, id).second) {
          continue;
        }
        fresh = true;
        if (wanted.count(order) != 0) {
          detail::add_trade(sums[order], trade);
        }
      }
      if (!fresh || static_cast<int>(reply.as_array().size()) < detail::history_limit) {
        break;
      }
      fields = {{"symbol", symbol}, {"fromId", std::to_string(last)}};
    }
    return sums;
  }

  // One order's commission from its trades (`/api/v3/myTrades`), from `fromId=0` (the oldest) and continued by `fromId`
  // while a page is full; throws when the trades do not add up to `filled`.
  std::optional<Money> commission(const std::string& symbol, std::int64_t order_id, const Decimal64& filled) {
    detail::TradeSum sum;
    std::int64_t from = 0;
    for (int page = 1;; ++page) {
      if (page > detail::trade_page_budget) {
        throw Failure{incomplete("Binance listed more trades of an order than the page budget")};
      }
      detail::Fields fields{
        {"symbol", symbol}, {"orderId", std::to_string(order_id)}, {"fromId", std::to_string(from)}
      };
      fields.emplace_back("limit", std::to_string(detail::history_limit));
      const auto reply = get("/api/v3/myTrades", fields, network::RateLimitGroup::ACCOUNT, true);
      if (!reply.is_array()) {
        throw std::runtime_error("the trades are not a list");
      }
      std::int64_t last = from - 1;
      for (const auto& value : reply.as_array()) {
        if (!value.is_object()) {
          throw std::runtime_error("a trade is not an object");
        }
        const auto& trade = value.as_object();
        const auto id = detail::integer(trade, "id");
        if (detail::integer(trade, "orderId") != order_id || detail::text(trade, "symbol") != symbol || id <= last) {
          throw std::runtime_error("a trade is for another order or out of order");
        }
        last = id;
        detail::add_trade(sum, trade);
      }
      if (static_cast<int>(reply.as_array().size()) < detail::history_limit) {
        break;
      }
      from = last + 1;
    }
    if (!(decimal_normalized(sum.quantity_) == decimal_normalized(filled))) {
      throw Failure{incomplete("Binance's trades of an order do not add up to its executed quantity")};
    }
    return detail::commission_of(sum);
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
      error.message_ = std::string("Binance: ") + exception.what();
      return Result<T>(std::move(error));
    }
  }

  // The non-zero balances, as a list.
  json::array balances() {
    const auto reply = get("/api/v3/account", {{"omitZeroBalances", "true"}}, network::RateLimitGroup::ACCOUNT, true);
    const auto* rows = reply.is_object() ? reply.as_object().if_contains("balances") : nullptr;
    if (rows == nullptr || !rows->is_array()) {
      throw std::runtime_error("the account has no balances");
    }
    for (const auto& row : rows->as_array()) {
      if (!row.is_object()) {
        throw std::runtime_error("a balance is not an object");
      }
    }
    return rows->as_array();
  }

  // GETs JSON, throwing the failure.
  json::value get(const std::string& path, const detail::Fields& fields, network::RateLimitGroup group, bool signed_) {
    auto reply = send(http::verb::get, path, fields, group, signed_);
    if (!reply) {
      throw Failure{std::move(reply.error())};
    }
    const auto status = static_cast<int>(reply.value().result_int());
    if (status < 200 || status >= 300) {
      throw Failure{failure(reply.value())};
    }
    boost::system::error_code ec;
    auto value = json::parse(reply.value().body(), ec);
    if (ec) {
      throw std::runtime_error("the reply is not JSON");
    }
    return value;
  }

  // A send's success reply, checked by `check`; an unreadable body is an unknown outcome.
  template <typename T, typename Check>
  Result<T> read_send(const network::HttpResponse& response, Check check) {
    boost::system::error_code ec;
    const auto value = json::parse(response.body(), ec);
    if (!ec && value.is_object()) {
      return check(value.as_object());
    }
    BrokerError error;
    error.category_ = ErrorCategory::PROTOCOL;
    error.reached_broker_ = true;
    error.http_status_ = static_cast<int>(response.result_int());
    error.broker_code_ = "invalid_response";
    error.message_ = "Binance's reply to an order call is not an object; read it back";
    return Result<T>(std::move(error));
  }

  // The error a failed reply carries; a 418 or 429 holds every later request until its `Retry-After`, or a second, has
  // passed.
  BrokerError failure(const network::HttpResponse& response, bool order_call = false) {
    auto error = detail::reply_error(
      static_cast<int>(response.result_int()), response.body(), broker_detail::integer_header(response, "Retry-After"),
      order_call
    );
    if (error_category_is_rate_limit(error.category_)) {
      held_until_ = steady_() + error.retry_after_.value_or(std::chrono::seconds(1));
    }
    return error;
  }

  // The request: the fields in the query, signed with `timestamp` and `signature` when `signed_`.
  network::HttpRequest make_request(
    http::verb method, const std::string& path, const detail::Fields& fields, network::RateLimitGroup group,
    bool signed_
  ) const {
    network::HttpRequest request;
    request.method_ = method;
    request.target_ = path;
    request.group_ = group;
    request.headers_.emplace_back("Accept", "application/json");
    if (signed_) {
      request.target_ += "?" + detail::signed_query(fields, detail::millis(clock_()), signer_);
      request.headers_.emplace_back("X-MBX-APIKEY", config_.api_key());
    } else if (!fields.empty()) {
      request.target_ += "?" + detail::query(fields);
    }
    return request;
  }

  // Sends one request and runs the private loop until it completes; during a 418 or 429 hold, or when signing fails,
  // nothing is signed or sent.
  Result<network::HttpResponse> send(
    http::verb method, const std::string& path, const detail::Fields& fields, network::RateLimitGroup group,
    bool signed_ = true
  ) {
    if (held_until_) {
      const auto now = steady_();
      if (now < *held_until_) {
        BrokerError error;
        error.category_ = ErrorCategory::RATE_LIMIT;
        error.reached_broker_ = false;
        error.broker_code_ = "retry_after";
        error.retry_after_ = std::chrono::ceil<std::chrono::seconds>(*held_until_ - now);
        error.message_ = "Binance asked for a pause after a 418 or 429; nothing was sent";
        return Result<network::HttpResponse>(std::move(error));
      }
      held_until_.reset();
    }
    network::HttpRequest request;
    try {
      request = make_request(method, path, fields, group, signed_);
    } catch (const std::exception& exception) {
      BrokerError error;
      error.category_ = ErrorCategory::AUTHENTICATION;
      error.reached_broker_ = false;
      error.broker_code_ = "signing_failed";
      error.message_ = std::string("Binance: the request could not be signed: ") + exception.what();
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

  Config config_;
  detail::Signer signer_;
  net::io_context ioc_;
  std::shared_ptr<network::AsyncHttpClient> http_;
  std::function<std::chrono::system_clock::time_point()> clock_{[] {
    return std::chrono::system_clock::now();
  }};
  // The hold is measured on a monotonic clock, so a wall-clock step neither ends nor stretches it.
  std::function<std::chrono::steady_clock::time_point()> steady_{[] {
    return std::chrono::steady_clock::now();
  }};
  std::optional<std::chrono::steady_clock::time_point> held_until_;
};

} // namespace algotradelib::binance
