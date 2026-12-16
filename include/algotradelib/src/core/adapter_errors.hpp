#pragma once

#include "./types.hpp"

#include "../network/rate_limit.hpp"

#include <chrono>
#include <exception>
#include <string>
#include <string_view>
#include <utility>

namespace algotradelib::adapter {

/**
 * @brief A request refused before it was sent.
 * @param code The broker code.
 * @param message The message.
 * @return An `INVALID_ARGUMENT` error with `reached_broker_ = false`, which the runner reads as nothing sent.
 */
inline BrokerError local_refusal(std::string code, std::string message) {
  BrokerError error;
  error.category_ = ErrorCategory::INVALID_ARGUMENT;
  error.reached_broker_ = false;
  error.broker_code_ = std::move(code);
  error.message_ = std::move(message);
  return error;
}

/**
 * @brief A request refused before it was sent, its message a prefix and a text.
 * @param code The broker code.
 * @param prefix What precedes the message.
 * @param message The message.
 * @return An `INVALID_ARGUMENT` error with `reached_broker_ = false`.
 */
inline BrokerError local_refusal(std::string code, std::string_view prefix, std::string_view message) {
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
 * @return A `PROTOCOL` error with `reached_broker_ = true` and code `incomplete_listing`.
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
 * @brief Runs a reply reader: a thrown `Failure` returns its `error_` whole; any other `std::exception` returns a
 *   `PROTOCOL` error with `reached_broker_ = true`, `code`, and `prefix` before its text; any other throw propagates.
 * @tparam T The result's value type.
 * @tparam Failure The adapter's exception, which carries a `BrokerError error_`.
 * @tparam Make The reader's type.
 * @param make The reader, called once with no argument.
 * @param prefix What precedes the exception's text in the message.
 * @param code The code of a `std::exception` other than a `Failure`.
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
 * @brief Holds a limiter's admission after a rate-limit refusal; returns nothing.
 *
 * A set `rate_limit_` must be an allowance of 1 to 1,000,000,000 the broker means as both burst and rate (as Toss's):
 * it becomes both, then admission holds. Without it admission only holds. The hold is at least `retry_after_` (a
 * negative one counts as zero), or one second when it is absent; with an allowance, zero or less holds one interval
 * (`network::RateLimitController::shrink`). The limiter's own schedule and reserve can make the wait longer.
 *
 * @param limiter The connection's limiter, or null, which changes nothing.
 * @param error The broker's error; any category but a rate limit changes nothing.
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

} // namespace algotradelib::adapter
