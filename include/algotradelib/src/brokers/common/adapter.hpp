#pragma once

/**
 * @brief Defined as 1 once a broker adapter header is included.
 *
 * The library's tests use it to check that the strategy headers include no broker.
 */
#define ATL_BROKER_ADAPTER_PRESENT 1

#include <algotradelib/network>

#include <boost/json.hpp>

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace algotradelib::broker_detail {

// Reads a whole-number header, or nothing when it is absent or malformed. Which headers carry meaning
// is a broker's own contract, so each adapter reads the ones its documentation promises; only the
// parsing lives here.
inline std::optional<std::int64_t> integer_header(const network::HttpResponse& response, std::string_view name) {
  const auto value = response.base().find(name);
  if (value == response.base().end()) {
    return std::nullopt;
  }
  const auto text = value->value();
  std::int64_t number{0};
  const auto parsed = std::from_chars(text.data(), text.data() + text.size(), number);
  if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || number < 0) {
    return std::nullopt;
  }
  return number;
}

// The most of a reply body an error message carries. The error envelopes seen so far (a code, a
// message, a request id) fit; whatever else arrives is not copied whole into logs and journals. It is
// an excerpt, not redaction.
inline constexpr std::size_t reply_excerpt_limit = 512;

// Returns `body` whole if it fits in `limit` bytes; otherwise its first `limit` bytes, cut back so no
// UTF-8 character is split (KIS and Kiwoom write Korean), then how many bytes were left out. A UTF-8
// character is at most four bytes, so the cut moves back at most three: a body that is not UTF-8
// keeps its prefix rather than losing it to a run of continuation bytes.
inline std::string reply_excerpt(std::string_view body, std::size_t limit = reply_excerpt_limit) {
  if (body.size() <= limit) {
    return std::string(body);
  }
  std::size_t cut = limit;
  while (cut > 0 && limit - cut < 3 && (static_cast<unsigned char>(body[cut]) & 0xC0U) == 0x80U) {
    --cut;
  }
  return std::string(body.substr(0, cut)) + "... (" + std::to_string(body.size() - cut) + " more bytes)";
}

inline BrokerError http_error(const network::HttpResponse& response) {
  BrokerError error;
  error.http_status_ = response.result_int();
  error.category_ =
    response.result() == http::status::too_many_requests ? ErrorCategory::RATE_LIMIT : ErrorCategory::HTTP;
  error.message_ = reply_excerpt(response.body());
  return error;
}

// Reads a response's body as a JSON object. A body that is not one is `PROTOCOL` `invalid_json`, with the
// response's HTTP status kept and the parser's message, never the body.
inline std::optional<json::object> parse_object(const network::HttpResponse& response, BrokerError& error) {
  boost::system::error_code ec;
  auto value = json::parse(response.body(), ec);
  if (ec || !value.is_object()) {
    error.category_ = ErrorCategory::PROTOCOL;
    error.http_status_ = response.result_int();
    error.broker_code_ = "invalid_json";
    error.message_ = ec ? ec.message() : "JSON response is not an object";
    return std::nullopt;
  }
  return std::move(value.as_object());
}

inline std::string json_string(const json::object& object, std::string_view key) {
  const auto value = object.if_contains(key);
  if (!value || !value->is_string()) {
    throw std::runtime_error("missing string field: " + std::string(key));
  }
  return std::string(value->as_string());
}

inline std::int64_t json_int64(const json::object& object, std::string_view key) {
  const auto value = object.if_contains(key);
  if (!value) {
    throw std::runtime_error("missing integer field: " + std::string(key));
  }
  if (value->is_int64()) {
    return value->as_int64();
  }
  if (
    value->is_uint64() && value->as_uint64() <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())
  ) {
    return static_cast<std::int64_t>(value->as_uint64());
  }
  throw std::runtime_error("invalid integer field: " + std::string(key));
}

inline bool valid_symbol(std::string_view symbol) {
  if (symbol.empty()) {
    return false;
  }
  for (const char ch : symbol) {
    const bool valid =
      (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch == '.' || ch == '-';
    if (!valid) {
      return false;
    }
  }
  return true;
}

inline std::string query_encode(std::string_view value) {
  static constexpr char hex[] = "0123456789ABCDEF";
  std::string result;
  result.reserve(value.size());
  for (const unsigned char ch : value) {
    const bool unreserved = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
      ch == '-' || ch == '.' || ch == '_' || ch == '~';
    if (unreserved) {
      result.push_back(static_cast<char>(ch));
    } else {
      result.push_back('%');
      result.push_back(hex[ch >> 4]);
      result.push_back(hex[ch & 0x0F]);
    }
  }
  return result;
}

inline bool decimal_digits(std::string_view value, std::size_t length) {
  if (value.size() != length) {
    return false;
  }
  for (const char ch : value) {
    if (ch < '0' || ch > '9') {
      return false;
    }
  }
  return true;
}

// Reads `YYYYMMDD` as a calendar date, or nothing when it is not one. Every character is checked as
// a digit before any arithmetic, and the result must be a real date: `std::stoi` per component would
// read `"2026092x"` as 2026-09-02, and unchecked digit arithmetic would read `"2026090:"` as
// 2026-09-10, since `':'` follows `'9'`.
inline std::optional<Date> compact_date(std::string_view text) {
  if (!decimal_digits(text, 8)) {
    return std::nullopt;
  }
  const auto number = [text](std::size_t offset, std::size_t length) {
    int value = 0;
    for (std::size_t index = offset; index < offset + length; ++index) {
      value = value * 10 + (text[index] - '0');
    }
    return value;
  };
  Date date{number(0, 4), static_cast<unsigned>(number(4, 2)), static_cast<unsigned>(number(6, 2))};
  return is_valid_date(date) ? std::optional<Date>(date) : std::nullopt;
}

inline Decimal64 percent_to_ratio(std::string_view value) {
  const auto percent = Decimal64::parse(value);
  if (percent.scale() > std::numeric_limits<std::uint8_t>::max() - 2) {
    throw std::out_of_range("percentage scale exceeds Decimal64 range");
  }

  auto coefficient = percent.coefficient();
  auto scale = static_cast<std::uint8_t>(percent.scale() + 2);
  while (scale > 0 && coefficient % 10 == 0) {
    coefficient /= 10;
    --scale;
  }
  return Decimal64(coefficient, scale);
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
  error.message_ = std::move(message);
  return error;
}

/**
 * @brief A refusal before any request, its message a prefix and a text.
 * @param code The code.
 * @param prefix What precedes the message.
 * @param message The message.
 * @return An `INVALID_ARGUMENT` error, not sent.
 */
inline BrokerError refusal(std::string code, std::string_view prefix, std::string_view message) {
  BrokerError error;
  error.category_ = ErrorCategory::INVALID_ARGUMENT;
  error.reached_broker_ = false;
  error.broker_code_ = std::move(code);
  error.message_.reserve(prefix.size() + message.size());
  error.message_.append(prefix);
  error.message_.append(message);
  return error;
}

/**
 * @brief A listing that would not end.
 * @param message The message.
 * @return A `PROTOCOL` error, `incomplete_listing`, reached.
 */
inline BrokerError incomplete_listing(std::string message) {
  BrokerError error;
  error.category_ = ErrorCategory::PROTOCOL;
  error.reached_broker_ = true;
  error.broker_code_ = "incomplete_listing";
  error.message_ = std::move(message);
  return error;
}

/**
 * @brief The handler `run_until_complete` gives an operation: keeps its result.
 * @tparam T The result's value type.
 */
template <typename T>
struct ResultSink {
  std::optional<Result<T>>* result_;

  void operator()(Result<T> value) const {
    result_->emplace(std::move(value));
  }
};

/**
 * @brief Starts an operation on a private loop, runs the loop until it has no work left, then returns the result.
 * @tparam T The result's value type.
 * @param ioc The loop.
 * @param start Starts the operation with the handler it is given.
 * @param stopped_message Makes the message if the loop stops first; called only then.
 * @return The operation's result, or a `TRANSPORT` error, `event_loop_stopped`.
 */
template <typename T, typename Start, typename StoppedMessage>
Result<T> run_until_complete(net::io_context& ioc, Start start, StoppedMessage stopped_message) {
  std::optional<Result<T>> result;
  ioc.restart();
  start(ResultSink<T>{&result});
  ioc.run();
  if (!result) {
    BrokerError error;
    error.category_ = ErrorCategory::TRANSPORT;
    error.broker_code_ = "event_loop_stopped";
    error.message_ = stopped_message();
    return Result<T>(std::move(error));
  }
  return std::move(*result);
}

/**
 * @brief Runs a reader: a thrown `Failure` passes its error whole, a `std::exception` becomes `PROTOCOL`, reached;
 *   any other throw propagates.
 * @tparam T The result's value type.
 * @tparam Failure The broker's failure, which carries `error_`.
 * @param make The reader.
 * @param prefix What precedes the exception's text in the message.
 * @param code The code of an exception other than a `Failure`.
 * @return The reader's value, or the error.
 */
template <typename T, typename Failure, typename Make>
Result<T> attempt(Make make, std::string_view prefix, const char* code) {
  try {
    return Result<T>(make());
  } catch (const Failure& failure) {
    return Result<T>(failure.error_);
  } catch (const std::exception& exception) {
    BrokerError error;
    error.category_ = ErrorCategory::PROTOCOL;
    error.reached_broker_ = true;
    error.broker_code_ = code;
    error.message_ = std::string(prefix) + exception.what();
    return Result<T>(std::move(error));
  }
}

/**
 * @brief The message of a facade call whose loop stopped before it completed.
 * @param operation What the call was.
 * @return The message.
 */
inline std::string stopped_before(std::string_view operation) {
  return "event loop stopped before " + std::string(operation) + " completion";
}

/**
 * @brief Runs one facade call on a private loop; with a store, prepares the token first and discards one the broker
 *   refused during the call.
 * @tparam T The result's value type.
 * @param ioc The loop.
 * @param store The token store, or null.
 * @param identity The token's identity in the store.
 * @param client The client.
 * @param start Starts the call with the handler it is given.
 * @param operation What the call is, for the message if the loop stops first.
 * @return The call's result, the error that kept it from being sent, or a `TRANSPORT` error, `event_loop_stopped`.
 */
template <typename T, typename Client, typename Start>
Result<T> run_with_store(
  net::io_context& ioc, network::TokenStore* store, const std::string& identity, Client& client, Start start,
  std::string_view operation
) {
  const auto stopped = [operation] {
    return stopped_before(operation);
  };
  if (!store) {
    return run_until_complete<T>(ioc, std::move(start), stopped);
  }
  const auto request = [&ioc, &client] {
    return run_until_complete<decltype(client.token())>(
      ioc,
      [&client](auto&& sink) {
        client.async_ensure_token(std::move(sink));
      },
      [] {
        return stopped_before("token request");
      }
    );
  };
  if (auto error = network::token_store_detail::prepare(*store, identity, client, request)) {
    return Result<T>(std::move(*error));
  }
  const auto carried = client.token();
  auto result = run_until_complete<T>(ioc, std::move(start), stopped);
  network::token_store_detail::discard_refused(*store, identity, carried, client.token());
  return result;
}

/**
 * @brief Holds admission after a rate-limit refusal: shrinks to the allowance the refusal reported, or waits.
 * @param limiter The connection's limiter, or null when it has none.
 * @param error The error; any other category changes nothing.
 */
inline void apply_rate_limit_refusal(network::RateLimitController* limiter, const BrokerError& error) {
  if (!error_category_is_rate_limit(error.category_)) {
    return;
  }
  if (!limiter) {
    return;
  }
  const auto retry = error.retry_after_ ?
    std::chrono::duration_cast<network::RateLimitController::Duration>(*error.retry_after_) :
    std::chrono::duration_cast<network::RateLimitController::Duration>(std::chrono::seconds(1));
  if (error.rate_limit_) {
    limiter->shrink(*error.rate_limit_, *error.rate_limit_, retry);
    return;
  }
  limiter->hold(retry);
}

// Refuses an order sized by a notional amount, for an adapter that sends quantities only.
inline std::optional<BrokerError> unsupported_notional(const OrderRequest& order) {
  if (!order.notional_) {
    return std::nullopt;
  }
  BrokerError error;
  error.category_ = ErrorCategory::INVALID_ARGUMENT;
  error.reached_broker_ = false;
  error.broker_code_ = "unsupported_notional";
  error.message_ = "this adapter sends orders sized by quantity only, not by a notional amount";
  return error;
}

} // namespace algotradelib::broker_detail
