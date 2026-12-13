#pragma once

#include "../core/types.hpp"

#include <chrono>
#include <string_view>
#include <type_traits>
#include <utility>

namespace algotradelib {
namespace live {

/** @brief Which refusal ended a read before a run's start. */
enum class StartRead {
  /** @brief The read answered, or failed in a way that is not tried again. */
  NONE,
  /** @brief The broker refused it for its request rate, each time it was tried. */
  RATE,
  /** @brief The broker refused the session's access token for its one-a-minute rule, after the session's one wait. */
  TOKEN,
  /** @brief The stop check said so after a wait; the read was not tried again. */
  INTERRUPTED,
  /** @brief The broker asked for a wait above `StartRetries::wait_limit_`; nothing waited. */
  LONG_WAIT,
};

/** @brief How a read before the start is tried again. */
struct StartRetries {
  /** @brief How many times a rate refusal is read again per call. */
  int rate_retries_{2};
  /** @brief The wait after a rate refusal that names none. */
  std::chrono::seconds rate_wait_{2};
  /** @brief The wait after a token-minute refusal. */
  std::chrono::seconds token_wait_{61};
  /** @brief The longest `retry_after_` waited. */
  std::chrono::seconds wait_limit_{61};
};

/** @brief A session's one wait for its broker's token minute. */
struct StartBudget {
  /** @brief Whether the session's wait was used. */
  bool token_waited_{false};
  /** @brief The broker's code for a second access token asked within a minute; empty for none (no wait). */
  std::string_view token_minute_code_;
};

/** @brief A wait before a read is tried again, for the caller to tell. */
struct StartWait {
  /** @brief `RATE` or `TOKEN`. */
  StartRead kind_{StartRead::RATE};
  /** @brief How long. */
  std::chrono::seconds wait_{0};
  /** @brief The try that follows, from 2. */
  int attempt_{0};
  /** @brief How many tries a rate refusal gets. */
  int attempts_{0};
};

/**
 * @brief A read's last answer, and the refusal that ended it.
 * @tparam Answer The read's result type.
 */
template <typename Answer>
struct StartAnswer {
  /** @brief The last answer. */
  Answer answer_;
  /** @brief The refusal that ended it; `NONE` when it answered. */
  StartRead refused_{StartRead::NONE};
};

/**
 * @brief Reads, and reads again after a rate or token-minute refusal within `retries`, waiting on the clock between.
 *
 * For reads only, never for a placement or a cancellation. The token wait is used once per `budget`.
 * @tparam Read A callable returning the library's `Result`.
 * @tparam Clock The clock: `wait_for(duration)`.
 * @tparam Note A callable taking a `StartWait`, told before each wait.
 * @tparam Stopped A callable returning whether to stop, checked after each wait.
 * @param read The read.
 * @param clock The clock.
 * @param note Told before each wait.
 * @param budget The session's token wait.
 * @param retries The bounds.
 * @param stopped The stop check.
 * @return The last answer and the refusal that ended it.
 */
template <typename Read, typename Clock, typename Note, typename Stopped>
auto read_at_start(
  Read&& read, Clock& clock, Note&& note, StartBudget& budget, const StartRetries& retries, Stopped&& stopped
) -> StartAnswer<std::decay_t<decltype(read())>> {
  auto answer = read();
  int rate_retries = 0;
  while (!answer) {
    const auto& error = answer.error();
    StartWait wait;
    if (error_category_is_rate_limit(error.category_)) {
      if (rate_retries == retries.rate_retries_) {
        return {std::move(answer), StartRead::RATE};
      }
      wait.wait_ = error.retry_after_ && *error.retry_after_ >= std::chrono::seconds::zero() ?
        *error.retry_after_ :
        retries.rate_wait_;
      // Checked before any conversion to the clock's units: a long or unrepresentable delay is never waited.
      if (wait.wait_ > retries.wait_limit_) {
        return {std::move(answer), StartRead::LONG_WAIT};
      }
      ++rate_retries;
      wait.attempt_ = rate_retries + 1;
      wait.attempts_ = retries.rate_retries_ + 1;
    } else if (
      error.category_ == ErrorCategory::AUTHENTICATION && !budget.token_minute_code_.empty() &&
      error.broker_code_ == budget.token_minute_code_
    ) {
      if (budget.token_waited_) {
        return {std::move(answer), StartRead::TOKEN};
      }
      budget.token_waited_ = true;
      wait.kind_ = StartRead::TOKEN;
      wait.wait_ = retries.token_wait_;
    } else {
      return {std::move(answer), StartRead::NONE};
    }
    note(static_cast<const StartWait&>(wait));
    clock.wait_for(wait.wait_);
    if (stopped()) {
      return {std::move(answer), StartRead::INTERRUPTED};
    }
    answer = read();
  }
  return {std::move(answer), StartRead::NONE};
}

} // namespace live
} // namespace algotradelib
