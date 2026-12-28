#pragma once

#include "./clock.hpp"
#include "./execution.hpp"
#include "./stop.hpp"

#include <algotradelib/core>
#include <algotradelib/strategy>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace algotradelib {
namespace runner {

/**
 * @brief What a `PollingLoop` polls for; each has a cadence in `PollSchedule`.
 *
 * Each iteration polls in the order of `all_poll_kinds`: calendar, price limits, working orders,
 * holdings, buying power, data, depth, bars, quotes.
 */
enum class PollKind {
  /** @brief Completed bars. */
  BARS,
  /** @brief Current quotes, for strategies that act between bars. */
  QUOTES,
  /** @brief Holdings, which orders are sized against. */
  HOLDINGS,
  /** @brief Working orders, which reconciliation and cancellation need. */
  WORKING_ORDERS,
  /** @brief Buying power, polled beside holdings (not before each order). */
  BUYING_POWER,
  /**
   * @brief The trading calendar, from which the loop derives the market phase; polled first, and on
   *   by default.
   *
   * @note A source must install the calendar during this poll only, and must not feed the runner
   *   from it (`live::SessionSource::poll_calendar` does exactly that). A call that both sends an
   *   order and changes the phase is counted (`LoopReport::sends_under_a_revised_phase_`).
   */
  CALENDAR,
  /**
   * @brief Today's price bands, which an aggressive limit price is clamped to; polled second, before anything
   *   that feeds.
   *
   * It installs bands with `Runner::set_price_limits` and feeds nothing. Orders decided from a poll
   * use this iteration's bands; an order decided inside `Source::read_order_list` (which runs before
   * the polls) would use the previous iteration's.
   */
  PRICE_LIMITS,
  /**
   * @brief Records for a strategy's `on_data`, from the data poll `PollingLoop::set_data_poll` installs; never
   *   from the source.
   *
   * Polled before bars, so a record and a bar read in one iteration reach the strategy record first.
   */
  DATA,
  /**
   * @brief The latest book of each instrument from the source's stream, for `on_depth` and `ctx.depth`; off by
   *   default (set `PollSchedule::depth_` to the tick).
   *
   * It reads the books the stream holds in memory and answers `UPDATED` (a book was fed) or `UNCHANGED` (none new,
   * or a source without books); the stream's ordinary preparation still runs first and may start requests, and an
   * exception from `on_depth` escapes the poll. Books go out in universe order, so the callback clock can move
   * backward between instruments. Polled after data and before bars, so a bar read in the same iteration sees the
   * books received before it.
   */
  DEPTH,
};

/**
 * @brief Returns a poll kind's lowercase name, such as `"working_orders"`.
 * @param kind The kind.
 * @return The name; empty for a value that is not a `PollKind`.
 */
inline constexpr std::string_view poll_kind_name(PollKind kind) noexcept {
  switch (kind) {
    case PollKind::CALENDAR:
      return "calendar";
    case PollKind::BARS:
      return "bars";
    case PollKind::QUOTES:
      return "quotes";
    case PollKind::HOLDINGS:
      return "holdings";
    case PollKind::WORKING_ORDERS:
      return "working_orders";
    case PollKind::BUYING_POWER:
      return "buying_power";
    case PollKind::PRICE_LIMITS:
      return "price_limits";
    case PollKind::DATA:
      return "data";
    case PollKind::DEPTH:
      return "depth";
  }
  return "";
}

/** @brief Every poll kind, in the order an iteration polls them. */
inline constexpr PollKind all_poll_kinds[] = {
  // First: the phase derived from it decides whether anything else in this iteration may be sent.
  PollKind::CALENDAR,
  // Second, before every poll that can feed, so this iteration's orders use this iteration's bands.
  PollKind::PRICE_LIMITS,
  // The listing before holdings: a fill between the two reads then over-counts the position instead of buying again.
  PollKind::WORKING_ORDERS,
  PollKind::HOLDINGS,
  // After holdings, so money and positions are equally fresh.
  PollKind::BUYING_POWER,
  // Before bars, so a bar read in the same iteration sees the records received with it.
  PollKind::DATA,
  // After data and before bars, for the same reason.
  PollKind::DEPTH,
  PollKind::BARS,
  PollKind::QUOTES,
};

static_assert(
  lists_every_value(
    all_poll_kinds,
    [](PollKind kind) {
      return !poll_kind_name(kind).empty();
    }
  ),
  "every PollKind must appear in all_poll_kinds once: a kind left out is never polled, and the loop "
  "would silently answer with whatever the previous poll left behind"
);

/** @brief The number of `PollKind` values. */
inline constexpr std::size_t poll_kind_count = std::size(all_poll_kinds);

/**
 * @brief What became of one poll.
 *
 * Only `FAILED` counts toward `FailurePolicy`; nothing new (`UNCHANGED`) and a rate-limiter
 * refusal (`RATE_LIMITED`) do not.
 */
enum class PollOutcome {
  /** @brief New data arrived and was fed to the runner, or installed in it (a calendar, price bands). */
  UPDATED,
  /** @brief The poll succeeded and there was nothing new. */
  UNCHANGED,
  /** @brief The poll failed; counted toward the failure budget. */
  FAILED,
  /** @brief The rate limiter refused the poll; not counted as a failure. */
  RATE_LIMITED,
};

/** @brief Every `PollOutcome`, in declaration order. */
inline constexpr std::array<PollOutcome, 4> all_poll_outcomes{
  PollOutcome::UPDATED,
  PollOutcome::UNCHANGED,
  PollOutcome::FAILED,
  PollOutcome::RATE_LIMITED,
};

/**
 * @brief Returns an outcome's lowercase name, such as `"rate_limited"`.
 * @param outcome The outcome.
 * @return The name; empty for a value that is not a `PollOutcome`.
 */
inline constexpr std::string_view poll_outcome_name(PollOutcome outcome) noexcept {
  switch (outcome) {
    case PollOutcome::UPDATED:
      return "updated";
    case PollOutcome::UNCHANGED:
      return "unchanged";
    case PollOutcome::FAILED:
      return "failed";
    case PollOutcome::RATE_LIMITED:
      return "rate_limited";
  }
  return "";
}

static_assert(
  lists_every_value(
    all_poll_outcomes,
    [](PollOutcome outcome) {
      return !poll_outcome_name(outcome).empty();
    }
  ),
  "all_poll_outcomes must list every PollOutcome"
);

/**
 * @brief How often a `PollingLoop` polls each kind; an unset interval disables that poll.
 *
 * Only `calendar_` is on by default. `tick_` is the loop's own step: it bounds how quickly a stop is
 * noticed, even when no poll is due.
 *
 * @note Members are positional in aggregate initialization (`PollSchedule{std::chrono::seconds(5)}`
 *   sets `bars_`); new members are appended.
 */
struct PollSchedule {
  /** @brief How often to fetch bars. */
  std::optional<std::chrono::nanoseconds> bars_;
  /** @brief How often to fetch quotes. */
  std::optional<std::chrono::nanoseconds> quotes_;
  /** @brief How often to read holdings; without it the portfolio is never refreshed. */
  std::optional<std::chrono::nanoseconds> holdings_;
  /**
   * @brief How often to read the working orders.
   *
   * Do not make it shorter than `holdings_`: a listing newer than the holdings withholds every plan
   * as `PORTFOLIO_SUPERSEDED` (equal cadences read both in one iteration, listing first). Required
   * for a runner that sends to a broker: without it, or when the last listing is older than
   * `PollingLoop::set_maximum_portfolio_age`, the loop holds placements as `PORTFOLIO_STALE` (leave a
   * tick of margin between the cadence and the age).
   */
  std::optional<std::chrono::nanoseconds> working_orders_;
  /**
   * @brief How often to read buying power.
   *
   * With `RiskLimits::enforce_buying_power_` on and this unset, every placement is held
   * (`BUYING_POWER_UNREAD`). Read only from a source whose broker reports buying power
   * (`source_reports_buying_power`).
   */
  std::optional<std::chrono::nanoseconds> buying_power_;
  /** @brief The loop's step, which bounds how quickly a stop is noticed; not a poll. */
  std::chrono::nanoseconds tick_{std::chrono::seconds(1)};
  /**
   * @brief How often to read the trading calendar; six hours by default.
   *
   * Without a calendar the phase is `UNKNOWN` and the default `RiskLimits::permitted_phases_`
   * refuses every order that opens or increases a position (closing a position is still allowed).
   * Keep it under the nine hours between local midnight and a 09:00 open. KIS's client caches the
   * calendar, so four polls a day cost about one request.
   */
  std::optional<std::chrono::nanoseconds> calendar_{std::chrono::hours(6)};
  /**
   * @brief How often to read today's price bands.
   *
   * A band is valid for one trading day. Bands are applied only under an age policy; see
   * `PollingLoop::set_maximum_price_limits_age`.
   */
  std::optional<std::chrono::nanoseconds> price_limits_;
  /**
   * @brief How often to call the data poll (`PollingLoop::set_data_poll`); without it, or without a data poll,
   *   no record is read.
   */
  std::optional<std::chrono::nanoseconds> data_;
  /**
   * @brief How often to deliver the books the source's stream received (`PollKind::DEPTH`); set it to the tick.
   *   Without it no book reaches the strategy.
   */
  std::optional<std::chrono::nanoseconds> depth_;
  /**
   * @brief Returns the interval for a poll kind.
   * @param kind The kind.
   * @return The interval, or `std::nullopt` if that poll is disabled.
   */
  std::optional<std::chrono::nanoseconds> interval_for(PollKind kind) const noexcept {
    switch (kind) {
      case PollKind::CALENDAR:
        return calendar_;
      case PollKind::BARS:
        return bars_;
      case PollKind::QUOTES:
        return quotes_;
      case PollKind::HOLDINGS:
        return holdings_;
      case PollKind::WORKING_ORDERS:
        return working_orders_;
      case PollKind::BUYING_POWER:
        return buying_power_;
      case PollKind::PRICE_LIMITS:
        return price_limits_;
      case PollKind::DATA:
        return data_;
      case PollKind::DEPTH:
        return depth_;
    }
    return std::nullopt;
  }
};

/**
 * @brief Detects whether a source declares `static constexpr bool provides_working_orders = true`,
 *   meaning it leaves the broker's working orders in the portfolio after an order-list read.
 *
 * `false` when undeclared; a `WITHDRAW` then does not report a complete stop from that source.
 *
 * @tparam Source The source type.
 */
template <typename Source, typename = void>
struct source_provides_working_orders : std::false_type {};

template <typename Source>
struct source_provides_working_orders<Source, std::void_t<decltype(Source::provides_working_orders)>>
: std::bool_constant<Source::provides_working_orders> {};

/**
 * @brief Detects whether a source declares `static constexpr bool states_calendar_sessions = true`, meaning the
 *   calendar it installs carries the session hours the adapter fills (`BrokerCaps::has_calendar_sessions`).
 *
 * `false` when undeclared. `PollingLoop` then takes the market phase from `strategy::stated_session_phase` for a
 * declaring source, and from its `SessionWindow` otherwise. A source that wraps a `live::SessionSource` by
 * composition must forward the constant: if an undeclared source installs a calendar whose open days carry
 * `TradingDay::regular_`, the loop refuses to guess and the phase is `UNKNOWN`. It cannot see a declaring broker
 * whose hours all failed to parse, which an undeclared source still runs on the window.
 *
 * @tparam Source The source type.
 */
template <typename Source, typename = void>
struct source_states_calendar_sessions : std::false_type {};

template <typename Source>
struct source_states_calendar_sessions<Source, std::void_t<decltype(Source::states_calendar_sessions)>>
: std::bool_constant<Source::states_calendar_sessions> {};

/**
 * @brief Detects whether a source declares `static constexpr bool reports_buying_power = true`, meaning its
 *   broker reports buying power (`BrokerCaps::has_buying_power`).
 *
 * `false` when undeclared, as for a broker that reports none: `PollingLoop` then holds every placement as
 * `strategy::HaltReason::BUYING_POWER_UNREAD` unless `strategy::RiskLimits::run_budget_` is set, and also
 * with one while `strategy::RiskLimits::enforce_buying_power_` is on (no reading will arrive), with a note
 * naming the missing declaration. `live::SessionSource` declares it; a source that wraps one by composition
 * must forward the constant.
 *
 * @tparam Source The source type.
 */
template <typename Source, typename = void>
struct source_reports_buying_power : std::false_type {};

template <typename Source>
struct source_reports_buying_power<Source, std::void_t<decltype(Source::reports_buying_power)>>
: std::bool_constant<Source::reports_buying_power> {};

/**
 * @brief Detects whether a source declares `static constexpr bool streams_order_notices = true`, meaning it
 *   forwards a broker's order stream (`take_order_notices()`, `order_stream_given_up()`, `order_notice_settle()`).
 *
 * `false` when undeclared: `PollingLoop` then waits exactly as without a stream. A source that wraps a
 * `live::SessionSource` by composition must forward the constant and the three calls.
 *
 * @tparam Source The source type.
 */
template <typename Source, typename = void>
struct source_streams_order_notices : std::false_type {};

template <typename Source>
struct source_streams_order_notices<Source, std::void_t<decltype(Source::streams_order_notices)>>
: std::bool_constant<Source::streams_order_notices> {};

namespace loop_detail {

/**
 * @brief A streaming loop's trigger: whether notices trigger a read, when it is due, and when the iteration began;
 *   empty without a stream.
 */
template <bool Streams>
struct TriggerState {
  bool trigger_on_{false};
  std::optional<std::chrono::steady_clock::time_point> trigger_due_;
  std::chrono::steady_clock::time_point step_began_{};
};

template <>
struct TriggerState<false> {};

/** @brief Whether a source declares `reports_buying_power` at all. */
template <typename Source, typename = void>
struct source_declares_buying_power : std::false_type {};

template <typename Source>
struct source_declares_buying_power<Source, std::void_t<decltype(Source::reports_buying_power)>> : std::true_type {};

} // namespace loop_detail

/**
 * @brief Detects `Runner::keeps_sent_orders_until_listed`.
 *
 * `true` when undeclared: a runner that does not say is assumed to keep each order it sends until a
 * working-order listing accounts for it, so `PollingLoop` holds it while that listing is missing. A
 * type wrapping `runner::Runner` should forward the constant; one that keeps no sent orders declares
 * it `false`.
 *
 * @tparam Runner The runner type.
 */
template <typename Runner, typename = void>
struct runner_keeps_sent_orders : std::true_type {};

template <typename Runner>
struct runner_keeps_sent_orders<Runner, std::void_t<decltype(Runner::keeps_sent_orders_until_listed)>>
: std::bool_constant<Runner::keeps_sent_orders_until_listed> {};

/**
 * @brief Detects whether a runner reports `kept_intents_dropped()`.
 * @tparam Runner The runner type.
 */
template <typename Runner, typename = void>
struct runner_counts_kept_drops : std::false_type {};

template <typename Runner>
struct runner_counts_kept_drops<Runner, std::void_t<decltype(std::declval<const Runner&>().kept_intents_dropped())>>
: std::true_type {};

/**
 * @brief Detects whether a runner reports `warmup_instructions_discarded()`.
 * @tparam Runner The runner type.
 */
template <typename Runner, typename = void>
struct runner_counts_warmup : std::false_type {};

template <typename Runner>
struct runner_counts_warmup<
  Runner, std::void_t<decltype(std::declval<const Runner&>().warmup_instructions_discarded())>
> : std::true_type {};

/**
 * @brief Detects whether a runner has `intraday_live()`.
 * @tparam Runner The runner type.
 */
template <typename Runner, typename = void>
struct runner_reports_intraday_live : std::false_type {};

template <typename Runner>
struct runner_reports_intraday_live<Runner, std::void_t<decltype(std::declval<const Runner&>().intraday_live())>>
: std::true_type {};

/**
 * @brief Detects whether a runner offers the intraday policy's interface (`Runner::set_intraday_live`);
 *   one without it runs as with the policy off.
 * @tparam Runner The runner type.
 */
template <typename Runner, typename = void>
struct runner_has_intraday_policy : std::false_type {};

template <typename Runner>
struct runner_has_intraday_policy<
  Runner,
  std::void_t<
    decltype(std::declval<const Runner&>().intraday_live()), decltype(std::declval<const Runner&>().session_now()),
    decltype(std::declval<Runner&>().set_wall_clock(std::function<std::chrono::system_clock::time_point()>{})),
    decltype(std::declval<Runner&>().set_session_clock(std::function<strategy::MarketSession()>{})),
    decltype(std::declval<Runner&>().note_session(std::declval<const strategy::MarketSession&>()))
  >
> : std::true_type {};

/**
 * @brief Detects whether a runner has `feed(phase, announced)`, which the intraday policy requires.
 * @tparam Runner The runner type.
 */
template <typename Runner, typename = void>
struct runner_feeds_announced_session : std::false_type {};

template <typename Runner>
struct runner_feeds_announced_session<
  Runner,
  std::void_t<decltype(std::declval<Runner&>().feed(
    std::declval<strategy::MarketPhase>(), std::declval<const strategy::MarketSession&>()
  ))>
> : std::true_type {};

/**
 * @brief Commission and tax the broker stated on the orders a loop happened to poll (Toss states
 *   them; KIS does not).
 *
 * A subtotal of unknown coverage, not a total: an order that fills and leaves the working-order
 * listing between two polls, or is placed and filled between them, is never seen with its final
 * cost.
 */
struct ChargedCosts {
  /**
   * @brief One currency's running figure and how many statements contributed to it.
   *
   * The count tells a stated zero apart from silence.
   */
  struct StatedTotal {
    /** @brief The running figure. */
    Money amount_;
    /** @brief How many statements contributed. */
    std::size_t statements_{0};
  };

  /** @brief Commission stated, per currency; a currency with no statement has no entry (not zero). */
  std::vector<StatedTotal> commission_;
  /** @brief Tax stated, per currency, on the same terms. */
  std::vector<StatedTotal> tax_;
  /** @brief How many orders have stated a cost (including zero); counted once per order, never decreased. */
  std::size_t orders_stating_cost_{0};
  /**
   * @brief How many orders were first seen stating no cost (every KIS order); never decreased, so an
   *   order that later states one is counted in both.
   */
  std::size_t orders_stating_none_{0};
  /**
   * @brief How many orders left the working-order listing between two polls (filled, cancelled or
   *   expired); a diagnostic, not a completeness measure.
   */
  std::size_t working_list_disappearances_{0};
  /**
   * @brief How many times an order restated a different cost at the same filled quantity; the first
   *   figure is kept.
   */
  std::size_t conflicting_restatements_{0};
  /**
   * @brief How many additions or subtractions did not fit a `Decimal64`; nonzero means the figures
   *   are short (it counts attempts, and a re-polled row counts again).
   */
  std::size_t unrepresentable_sums_{0};

  /**
   * @brief Returns the commission stated in a currency.
   * @param currency The currency.
   * @return The figure, or `std::nullopt` if none was stated.
   */
  std::optional<Decimal64> commission_in(const Currency& currency) const {
    return figure_in(commission_, currency);
  }

  /**
   * @brief Returns the tax stated in a currency.
   * @param currency The currency.
   * @return The figure, or `std::nullopt` if none was stated.
   */
  std::optional<Decimal64> tax_in(const Currency& currency) const {
    return figure_in(tax_, currency);
  }

  /**
   * @brief Returns how many commission statements a currency has.
   * @param currency The currency.
   * @return The count.
   */
  std::size_t commission_statements_in(const Currency& currency) const {
    return statements_in(commission_, currency);
  }

  /**
   * @brief Returns how many tax statements a currency has.
   * @param currency The currency.
   * @return The count.
   */
  std::size_t tax_statements_in(const Currency& currency) const {
    return statements_in(tax_, currency);
  }

  /**
   * @brief Adds an amount to its currency's figure in a list of totals.
   * @param totals `commission_` or `tax_`.
   * @param amount The amount.
   * @return `false` (counted in `unrepresentable_sums_`, figure unchanged) if the sum does not fit;
   *   the caller must not then treat the amount as counted.
   */
  bool add(std::vector<StatedTotal>& totals, const Money& amount) {
    for (auto& held : totals) {
      if (held.amount_.currency_ == amount.currency_) {
        const auto sum = decimal_add(held.amount_.amount_, amount.amount_);
        if (!sum) {
          ++unrepresentable_sums_;
          return false;
        }
        held.amount_.amount_ = *sum;
        ++held.statements_;
        return true;
      }
    }
    totals.push_back(StatedTotal{amount, 1});
    return true;
  }

  /**
   * @brief Returns a currency's figure from a list of totals.
   * @param totals The totals.
   * @param currency The currency.
   * @return The figure, or `std::nullopt` if none.
   */
  static std::optional<Decimal64> figure_in(const std::vector<StatedTotal>& totals, const Currency& currency) {
    for (const auto& held : totals) {
      if (held.amount_.currency_ == currency) {
        return held.amount_.amount_;
      }
    }
    return std::nullopt;
  }

  /**
   * @brief Returns a currency's statement count from a list of totals.
   * @param totals The totals.
   * @param currency The currency.
   * @return The count; zero if none.
   */
  static std::size_t statements_in(const std::vector<StatedTotal>& totals, const Currency& currency) {
    for (const auto& held : totals) {
      if (held.amount_.currency_ == currency) {
        return held.statements_;
      }
    }
    return 0;
  }

  /**
   * @brief Returns what was observed since an earlier copy, for one run's report.
   *
   * A currency appears if its statement count rose (so a stated zero is kept). A money delta can be
   * negative if the broker revised a figure down.
   *
   * @param before The earlier copy.
   * @return The difference; a subtraction that does not fit is counted in `unrepresentable_sums_`.
   */
  ChargedCosts since(const ChargedCosts& before) const {
    ChargedCosts delta;
    std::size_t refused = 0;
    const auto difference = [&refused](const std::vector<StatedTotal>& now, const std::vector<StatedTotal>& then) {
      std::vector<StatedTotal> out;
      for (const auto& held : now) {
        auto earlier = Decimal64::parse("0");
        std::size_t before_statements = 0;
        for (const auto& was : then) {
          if (was.amount_.currency_ == held.amount_.currency_) {
            earlier = was.amount_.amount_;
            before_statements = was.statements_;
            break;
          }
        }
        // Whether anything was stated is the statement count, not the money.
        if (held.statements_ == before_statements) {
          continue;
        }
        const auto moved = decimal_subtract(held.amount_.amount_, earlier);
        if (!moved) {
          ++refused;
          continue;
        }
        out.push_back(StatedTotal{Money{*moved, held.amount_.currency_}, held.statements_ - before_statements});
      }
      return out;
    };
    delta.commission_ = difference(commission_, before.commission_);
    delta.tax_ = difference(tax_, before.tax_);
    delta.orders_stating_cost_ = orders_stating_cost_ - before.orders_stating_cost_;
    delta.orders_stating_none_ = orders_stating_none_ - before.orders_stating_none_;
    delta.working_list_disappearances_ = working_list_disappearances_ - before.working_list_disappearances_;
    delta.conflicting_restatements_ = conflicting_restatements_ - before.conflicting_restatements_;
    delta.unrepresentable_sums_ = (unrepresentable_sums_ - before.unrepresentable_sums_) + refused;
    return delta;
  }
};

/**
 * @brief Detects whether a source provides `const ChargedCosts& charged_costs() const`, which
 *   `LoopReport` then reports.
 * @tparam Source The source type.
 */
template <typename Source, typename = void>
struct source_states_charged_costs : std::false_type {};

template <typename Source>
struct source_states_charged_costs<Source, std::void_t<decltype(std::declval<const Source&>().charged_costs())>>
: std::true_type {};

/**
 * @brief Detects whether a source provides `const std::vector<Currency>& buying_power_currencies()
 *   const`.
 *
 * With it (and currencies named), the buying-power gate holds until every named currency has a fresh
 * reading; otherwise it needs at least one reading, and every reading present must be fresh.
 *
 * @tparam Source The source type.
 */
template <typename Source, typename = void>
struct source_names_buying_power_currencies : std::false_type {};

template <typename Source>
struct source_names_buying_power_currencies<
  Source, std::void_t<decltype(std::declval<const Source&>().buying_power_currencies())>
> : std::true_type {};

/** @brief How a `PollingLoop` responds to polls that keep failing. */
struct FailurePolicy {
  /** @brief Consecutive failures of one poll kind after which the loop stops (`POLL_FAILING`). */
  std::size_t consecutive_limit_{5};
};

/** @brief What one loop iteration did. */
struct IterationReport {
  /** @brief When the iteration ran. */
  std::chrono::system_clock::time_point at_{};
  /** @brief What each poll returned, in order. */
  std::vector<std::pair<PollKind, PollOutcome>> polls_;
  /**
   * @brief The hold that blocked placements, if any.
   *
   * A named cancellation may still have gone out under a hold that only means data is missing
   * (`strategy::halt_blocks`).
   */
  std::optional<strategy::HaltReason> gate_;
  /** @brief Whether any poll returned `UPDATED`: something was fed to the runner or installed in it. */
  bool fed_{false};
  /**
   * @brief The market phase the loop computed.
   *
   * Under the default limits, `UNKNOWN` means every placement that would open or increase a position
   * was refused (closing ones are still allowed).
   */
  strategy::MarketPhase phase_{strategy::MarketPhase::UNKNOWN};
  /** @brief Whether a phase change was announced to the strategy. */
  bool phase_changed_{false};

  /**
   * @brief Tests whether any poll brought new data.
   * @return `true` if any poll was `UPDATED`.
   */
  bool updated() const noexcept {
    for (const auto& entry : polls_) {
      if (entry.second == PollOutcome::UPDATED) {
        return true;
      }
    }
    return false;
  }
};

/**
 * @brief What a whole `PollingLoop::run` did, and why it ended.
 *
 * Read `notes_` first; they explain anything the run could not do. Scope of the counters: the
 * `orders_*`, `cancels_*`, `plans_withheld_` and `instructions_unavailable_` outcomes (and
 * `last_broker_refusal_`, `last_unbuildable_`) cover the run's polling, before any closing pass,
 * whose results are the `closing_*` fields; `price_bands_withheld_`, `unclamped_orders_*` and
 * `sends_outside_permitted_phase_` cover the whole run, closing pass included.
 */
struct LoopReport {
  /** @brief How many iterations ran. */
  std::size_t iterations_{0};
  /** @brief Commission and tax the broker stated on the orders this run saw; a subtotal (see `ChargedCosts`). */
  ChargedCosts charged_costs_;
  /** @brief How many polls of each kind were attempted, indexed by `PollKind`; see `attempted()`. */
  std::size_t attempted_[poll_kind_count] = {};
  /** @brief How many polls of each kind failed; see `failed()`. */
  std::size_t failed_[poll_kind_count] = {};
  /** @brief How many iterations were blocked from placing (a named cancellation may still have gone). */
  std::size_t blocked_{0};
  /** @brief The stop intent that ended the run, if one did. */
  std::optional<StopIntent> stopped_by_;
  /** @brief The most fundamental hold in force when the run ended, whoever took it. */
  std::optional<strategy::HaltReason> final_gate_;
  /** @brief The phase the last iteration computed. */
  strategy::MarketPhase final_phase_{strategy::MarketPhase::UNKNOWN};
  /**
   * @brief How many calls into a source or strategy both sent something and left the market phase
   *   changed.
   *
   * Always zero with `live::SessionSource` and a strategy that does not write the calendar; nonzero
   * means some code breaks the rule in `PollKind::CALENDAR` (co-occurrence, not proof of a stale send).
   */
  std::size_t sends_under_a_revised_phase_{0};
  /**
   * @brief Plans built while a known price band was not applied (no age policy, too old, or dated
   *   after the clock); see `Runner::price_bands_withheld`.
   */
  std::size_t price_bands_withheld_{0};
  /** @brief Sent orders the broker refused while carrying a price a withheld band would have clamped; see `Runner::unclamped_orders_rejected`. */
  std::size_t unclamped_orders_rejected_{0};
  /** @brief Orders refused before sending while carrying such a price; see `Runner::unclamped_orders_refused`. */
  std::size_t unclamped_orders_refused_{0};
  /** @brief Orders reconciliation could not build during this run's polling; see `Runner::orders_unbuildable`. */
  std::size_t orders_unbuildable_{0};
  /** @brief Orders held back for an instrument of unknown order state; see `Runner::orders_reconcile_withheld`. */
  std::size_t orders_reconcile_withheld_{0};
  /** @brief Orders the risk guard refused; see `Runner::orders_guard_refused`. */
  std::size_t orders_guard_refused_{0};
  /** @brief Orders the binding refused to send; see `Runner::orders_binding_refused`. */
  std::size_t orders_binding_refused_{0};
  /**
   * @brief Orders the broker refused (`SendOutcome::REJECTED`); see `last_broker_refusal_`. At KIS,
   *   Toss and Kiwoom most refusals arrive as unknown outcomes and are counted in
   *   `orders_indeterminate_`.
   */
  std::size_t orders_broker_refused_{0};
  /**
   * @brief Orders with an unknown outcome (`SendOutcome::INDETERMINATE`, including most KIS, Toss and
   *   Kiwoom refusals).
   */
  std::size_t orders_indeterminate_{0};
  /**
   * @brief Sent orders that timed out unconfirmed; see `Runner::set_confirmation_timeout` for what each mode then
   *   withholds. Counted in the run that noticed it, not while it stays owed (`Runner::obligations`); a named
   *   serialized order counted here marks no ledger.
   */
  std::size_t orders_unconfirmed_timed_out_{0};
  /** @brief Whole plans held back (any `WithheldPlanReason`); see `Runner::plans_withheld`. */
  std::size_t plans_withheld_{0};
  /** @brief Instructions not sent because local machinery was unavailable; see `Runner::instructions_unavailable`. */
  std::size_t instructions_unavailable_{0};
  /** @brief Cancellations refused by the broker or binding; see `Runner::cancels_rejected`. */
  std::size_t cancels_rejected_{0};
  /** @brief Cancellations a hold refused. */
  std::size_t cancels_refused_{0};
  /** @brief Cancellations naming an order the portfolio does not list. */
  std::size_t cancels_unresolved_{0};
  /** @brief Cancellations with an unknown outcome. */
  std::size_t cancels_indeterminate_{0};
  /** @brief The broker's code and message for the last order it refused during this run, if any. */
  std::optional<BrokerRefusal> last_broker_refusal_;
  /** @brief Why reconciliation could not build the last such instruction in this run, if any. */
  std::optional<strategy::Rejection> last_unbuildable_;
  /** @brief How many phase changes were announced to the strategy. */
  std::size_t phase_transitions_{0};
  /**
   * @brief Orders sent in a phase `RiskLimits::permitted_phases_` does not permit, because they close
   *   toward flat; see `Runner::sends_outside_permitted_phase`.
   */
  std::size_t sends_outside_permitted_phase_{0};
  /** @brief Whether the loop gave up because a poll kept failing. */
  bool abandoned_{false};
  /** @brief The poll kind that exhausted its failure budget, if one did. */
  std::optional<PollKind> abandoned_kind_;
  /** @brief Whether the broker's order list was read at least once. */
  bool order_list_read_{false};
  /** @brief Cancellations queued for a `WITHDRAW` or `FLATTEN` (asked for, not necessarily sent). */
  std::size_t withdrawn_{0};
  /** @brief Closing orders queued for a `FLATTEN` (asked for, not necessarily sent). */
  std::size_t flattened_{0};
  /** @brief Closing orders (placements, not cancellations) accepted by the executor (for a dry run, recorded). */
  std::size_t closing_placed_{0};
  /** @brief Closing instructions (placements and cancellations) rejected by reconciliation, the broker or the binding. */
  std::size_t closing_rejected_{0};
  /** @brief Closing instructions the risk guard refused. */
  std::size_t closing_refused_{0};
  /**
   * @brief Closing instructions held back because the instrument has an order of unknown outcome, or (a
   *   serialized runner) an order not yet accounted for; whole withheld plans count once each.
   */
  std::size_t closing_withheld_{0};
  /** @brief Closing instructions (cancellations included) with an unknown outcome. */
  std::size_t closing_indeterminate_{0};
  /** @brief Closing instructions not sent because local machinery was unavailable; fix it, `resume_after_local_failure`, and stop again. */
  std::size_t closing_unavailable_{0};
  /** @brief Closing cancellations naming an order the portfolio does not list; read the broker's list rather than retry. */
  std::size_t closing_unresolved_{0};
  /**
   * @brief Orders a serialized runner still owed when the closing pass began that neither holdings nor a
   *   listing explained (`Runner::obligations_unexplained`), so the pass could neither withdraw nor size
   *   around them. Makes `closing_complete()` false.
   */
  std::size_t closing_unconfirmed_{0};
  /**
   * @brief The time from the loop taking up a stop to its closing pass (or to the run's abandonment),
   *   on the clock's monotonic reading: the wait of `PollingLoop::set_closing_wait`, if there was one,
   *   and the stop handler before it. Small, and not zero, when nothing was waited for.
   */
  std::chrono::nanoseconds closing_waited_{0};
  /** @brief Whether that wait ended at its limit, with the closing pass built from what was in hand then. */
  bool closing_wait_expired_{false};
  /**
   * @brief Whether a `WITHDRAW` or `FLATTEN` was pending when the run was abandoned for failing polls, so
   *   its closing pass never ran. Makes `closing_complete()` false; `stopped_by_` names the stop.
   */
  bool closing_interrupted_{false};
  /**
   * @brief The order for which the loop stopped placing by itself (`PollingLoop::set_owed_order_limit`):
   *   owed longer than the limit with no sweep having named it, or held for an operator. The loop
   *   requested `QUIESCE` for it, and `notes_` says what to do.
   */
  std::optional<Obligation> owed_stop_;

  /**
   * @brief Positions whose closing order was sized down, or not sent, because another order could
   *   close them too.
   *
   * A flatten cancels every listed order and then closes the position, but a same-side order can
   * fill while its cancellation is pending. So the close is sized to the holding minus what is
   * working on that side, or not sent at all when the listing cannot be trusted
   * (`closing_source_unverified_`). Makes `closing_complete()` false.
   */
  std::size_t closing_contended_{0};

  /**
   * @brief Positions whose closing order could not be sized: the holding rows do not add up, the
   *   closing quantity is not representable, or the same-side working quantity cannot be subtracted.
   *   Makes `closing_complete()` false.
   */
  std::size_t closing_unsizable_{0};

  /**
   * @brief Whether the closing pass could not trust its picture of the account. Makes
   *   `closing_complete()` false.
   *
   * Set if the order list was never read, the source publishes no working orders, no working-order
   * listing was read or it is older than the portfolio age limit, an order was placed (or sent with
   * an unknown outcome) after that listing, holdings were never read or are too old, or the listing
   * is newer than the holdings. Then a `FLATTEN` places no closing orders at all, while the
   * withdrawals of the orders it knows of are still sent.
   *
   * A verified source still lists only what the broker's listing shows: at Toss, an order of a type
   * the API does not list (such as an after-hours closing-price order placed in the app) is in no
   * listing, so a flatten can neither withdraw it nor size around it.
   */
  bool closing_source_unverified_{false};

  /**
   * @brief Tests whether every closing instruction the loop asked for was accepted, and the loop knew
   *   what to ask for.
   *
   * Meaningful only after a `WITHDRAW` or `FLATTEN` stop (`stopped_by_`): a run that ended otherwise,
   * or with `QUIESCE`, also returns `true`, having checked nothing. `true` does not mean flat or nothing resting: an accepted closing
   * order may not have filled, and an accepted cancellation may not have completed. Read the broker's
   * order list and holdings for the state.
   *
   * @return `false` if any closing instruction was rejected, refused, withheld, of unknown outcome,
   *   unavailable or unresolved, or any position was contended or unsizable, or the source was
   *   unverified, or an order nothing explained was still owed.
   */
  bool closing_complete() const noexcept {
    return closing_rejected_ == 0 && closing_refused_ == 0 && closing_withheld_ == 0 && closing_indeterminate_ == 0 &&
      closing_unavailable_ == 0 && closing_unresolved_ == 0 && closing_contended_ == 0 && closing_unsizable_ == 0 &&
      !closing_source_unverified_ && closing_unconfirmed_ == 0 && !closing_interrupted_;
  }
  /** @brief Instructions the strategy's `on_stop` asked for during a stop, refused as intended (the operator's orders go instead). */
  std::size_t stop_handler_refused_{0};
  /** @brief Instructions the strategy's `on_stop` got out during a stop; always zero. */
  std::size_t stop_handler_sent_{0};

  /** @brief Notes for the operator, such as an unrecognized control-file word or a missing policy. */
  std::vector<std::string> notes_;

  /**
   * @brief Returns how many polls of a kind were attempted.
   * @param kind The kind.
   * @return The count.
   */
  std::size_t attempted(PollKind kind) const noexcept {
    return attempted_[static_cast<int>(kind)];
  }

  /**
   * @brief Returns how many polls of a kind failed.
   * @param kind The kind.
   * @return The count.
   */
  std::size_t failed(PollKind kind) const noexcept {
    return failed_[static_cast<int>(kind)];
  }
};

/**
 * @brief A source for tests: each poll returns a queued or default outcome, without any network.
 *
 * It installs a calendar only during `PollKind::CALENDAR` (see `set_calendar`), the rule every
 * source must follow.
 *
 * @tparam Runner The runner type.
 */
template <typename Runner>
class ManualSource {
public:
  /** @brief `true`: its outcomes stand for a real working-order listing. */
  static constexpr bool provides_working_orders = true;
  /** @brief `true`: its caller installs whatever buying power it has; it stands for no broker. */
  static constexpr bool reports_buying_power = true;

  /**
   * @brief Queues the outcome of the next poll of a kind.
   * @param kind The kind.
   * @param outcome The outcome.
   */
  void queue(PollKind kind, PollOutcome outcome) {
    queued_[static_cast<int>(kind)].push_back(outcome);
  }

  /**
   * @brief Sets the outcome of every unqueued poll of a kind (`UNCHANGED` by default).
   * @param kind The kind.
   * @param outcome The outcome.
   */
  void set_default(PollKind kind, PollOutcome outcome) {
    defaults_[static_cast<int>(kind)] = outcome;
  }

  /**
   * @brief Sets the outcome of the order-list read (`UPDATED` by default).
   * @param outcome The outcome.
   */
  void set_order_list(PollOutcome outcome) {
    order_list_ = outcome;
  }

  /**
   * @brief Sets the buying-power currencies the source claims to ask about.
   * @param currencies The currencies.
   */
  void set_buying_power_currencies(std::vector<Currency> currencies) {
    currencies_ = std::move(currencies);
  }

  /**
   * @brief Sets the calendar a successful calendar poll installs, and makes that poll default to
   *   `UPDATED`.
   * @param calendar The calendar.
   */
  void set_calendar(TradingCalendar calendar) {
    calendar_ = std::move(calendar);
    defaults_[static_cast<int>(PollKind::CALENDAR)] = PollOutcome::UPDATED;
  }

  /**
   * @brief Returns the buying-power currencies.
   * @return The currencies.
   */
  const std::vector<Currency>& buying_power_currencies() const noexcept {
    return currencies_;
  }

  /**
   * @brief Returns how many times the order list was read.
   * @return The count.
   */
  std::size_t order_list_reads() const noexcept {
    return order_list_reads_;
  }

  /**
   * @brief Returns how many times a kind was polled.
   * @param kind The kind.
   * @return The count.
   */
  std::size_t polls(PollKind kind) const noexcept {
    return polls_[static_cast<int>(kind)];
  }

  /**
   * @brief Adds a band a successful price-limits poll installs, and makes that poll default to
   *   `UPDATED`.
   * @param instrument The instrument.
   * @param limits The band.
   */
  void set_price_limits(InstrumentId instrument, PriceLimits limits) {
    price_limits_.emplace_back(std::move(instrument), std::move(limits));
    defaults_[static_cast<int>(PollKind::PRICE_LIMITS)] = PollOutcome::UPDATED;
  }

  /**
   * @brief Polls: returns the next queued outcome or the default, and on `UPDATED` installs the
   *   calendar or bands set for that kind.
   * @param kind The kind.
   * @param runner_instance The runner to install into.
   * @return The outcome.
   */
  PollOutcome poll(PollKind kind, Runner& runner_instance) {
    const int at = static_cast<int>(kind);
    ++polls_[at];
    auto outcome = defaults_[at];
    if (!queued_[at].empty()) {
      outcome = queued_[at].front();
      queued_[at].erase(queued_[at].begin());
    }
    if (kind == PollKind::CALENDAR && calendar_ && outcome == PollOutcome::UPDATED) {
      runner_instance.context().set_calendar(*calendar_);
    }
    if (kind == PollKind::PRICE_LIMITS && outcome == PollOutcome::UPDATED) {
      for (const auto& band : price_limits_) {
        runner_instance.set_price_limits(band.first, band.second);
      }
    }
    return outcome;
  }

  /**
   * @brief Reads the order list: returns the configured outcome. The runner argument is ignored.
   * @return The outcome.
   */
  PollOutcome read_order_list(Runner&) {
    ++order_list_reads_;
    return order_list_;
  }

private:
  /** @brief Returns `UNCHANGED` for every poll kind. */
  static std::array<PollOutcome, poll_kind_count> unchanged_defaults() {
    std::array<PollOutcome, poll_kind_count> filled{};
    filled.fill(PollOutcome::UNCHANGED);
    return filled;
  }

  std::vector<PollOutcome> queued_[poll_kind_count];
  std::array<PollOutcome, poll_kind_count> defaults_{unchanged_defaults()};
  PollOutcome order_list_{PollOutcome::UPDATED};
  std::vector<Currency> currencies_;
  std::optional<TradingCalendar> calendar_;
  std::vector<std::pair<InstrumentId, PriceLimits>> price_limits_;
  std::size_t polls_[poll_kind_count] = {};
  std::size_t order_list_reads_{0};
};

/**
 * @brief Runs a runner for a live session: polls a source on a schedule, gates placements, derives
 *   the market phase, and honours stop requests.
 *
 * Each iteration: check for a stop (a `StopSource` or the control file); derive and install the
 * market phase from the polled calendar and either the session hours it states (for a source that declares
 * `states_calendar_sessions`) or the `SessionWindow`; make sure the broker's order list
 * has been read once (until it has, placements are held); poll whatever is due, in `all_poll_kinds`
 * order, deriving the phase again before each poll; announce a phase change; retry retained targets.
 *
 * Over a source with a broker order stream (`source_streams_order_notices`), once an iteration has read both working
 * orders and holdings, a notice during the wait makes the loop read the listing, then holdings, the source's settle
 * time after it (and after the last account read), under the same phase and gate as an iteration and nothing else;
 * the iteration cadence is unchanged, and an iteration due then that reads both kinds takes its place. The control
 * file is read first, and a stop ends the wait and the triggered read. A failed or refused triggered read turns this
 * off until an iteration reads both again; it is not counted by the `FailurePolicy` or in `LoopReport::attempted_`.
 * A waiting stop and the wait after the last permitted iteration ignore the stream.
 *
 * Placements are held through holds on the runner's `strategy::RiskGuard`: `ORDER_LIST_UNREAD`,
 * `PORTFOLIO_ABSENT`, `PORTFOLIO_STALE`, `BUYING_POWER_UNREAD` and `POLL_FAILING` are data holds,
 * under which named cancellations still go (see `strategy::halt_blocks`), so a stop can withdraw
 * known orders even when the order list could not be read. `STOPPING`, taken while a stop is
 * honoured and left in place after it, blocks cancellations too; the loop lifts it only for its own
 * closing instructions. The loop never takes or releases `OPERATOR` or `LOCAL_FAILURE`, which also
 * block cancellations.
 *
 * **State a holdings age policy** (`set_maximum_portfolio_age` or `allow_unbounded_portfolio_age`):
 * without one, every placement is held as `PORTFOLIO_STALE`.
 *
 * **Over a broker that reports no buying power, every placement is held as `BUYING_POWER_UNREAD`** unless
 * `strategy::RiskLimits::run_budget_` is set and `enforce_buying_power_` is off, as it is for a source that does
 * not declare `reports_buying_power` (see `source_reports_buying_power`). The hold stands before the startup
 * order-list read and through a stop's closing pass, which still withdraws but places no close. Over such a
 * broker a live runner places only with a budget, which it takes when serialized and journaled
 * (`Runner::set_run_opening`); a budgeted dry run places too.
 *
 * A phase the loop cannot establish is reported (`final_phase_` and a note), not held. A stop is
 * honoured with a closing pass (see `StopIntent`); `LoopReport::closing_complete()` says whether
 * everything asked for was accepted, which is not the same as being flat. The closing orders are
 * allowed in any phase but still face every other risk check (sellable quantity, ceilings).
 *
 * @note If you write a source: install the trading calendar during `PollKind::CALENDAR` only, and do
 *   not feed the runner from that poll.
 *
 * @tparam Runner The runner type (usually `runner::Runner`).
 * @tparam Source The source type (`live::SessionSource`, or `ManualSource` in tests).
 * @tparam Clock The clock (`SteadyClock`, or `ManualClock` in tests). One of your own provides `now()`
 *   (wall-clock time), `monotonic_now()` (a `steady_clock` reading that only moves forward) and
 *   `wait_for(std::chrono::nanoseconds)`.
 */
template <typename Runner, typename Source, typename Clock = SteadyClock>
class PollingLoop : private loop_detail::TriggerState<source_streams_order_notices<Source>::value> {
public:
  /**
   * @brief Constructs a loop.
   * @param runner The runner; borrowed, and must outlive the loop.
   * @param source The source; borrowed, and must outlive the loop.
   * @param schedule How often to poll each kind.
   * @param clock The clock.
   */
  PollingLoop(Runner& runner, Source& source, PollSchedule schedule = {}, Clock clock = {})
  : runner_(&runner), source_(&source), schedule_(std::move(schedule)), clock_(std::move(clock)) {
    runner_->context().set_session(session_window_);
  }

  /**
   * @brief Returns the clock.
   * @return The clock.
   */
  const Clock& clock() const noexcept {
    return clock_;
  }
  /**
   * @brief Returns the clock, for a test to advance.
   * @return The clock.
   */
  Clock& clock() noexcept {
    return clock_;
  }

  /**
   * @brief Returns the schedule.
   * @return The schedule.
   */
  const PollSchedule& schedule() const noexcept {
    return schedule_;
  }

private:
  /** @brief The runner's instruction-outcome counts at one instant. */
  struct InstructionOutcomes {
    std::size_t unbuildable_{0};
    std::size_t unconfirmed_timed_out_{0};
    std::size_t reconcile_withheld_{0};
    std::size_t guard_refused_{0};
    std::size_t binding_refused_{0};
    std::size_t broker_refused_{0};
    std::size_t indeterminate_{0};
    std::size_t cancels_rejected_{0};
    std::size_t cancels_refused_{0};
    std::size_t cancels_unresolved_{0};
    std::size_t cancels_indeterminate_{0};
    std::size_t plans_withheld_{0};
    std::size_t instructions_unavailable_{0};
  };

  /** @brief Reads the counts from the runner. */
  InstructionOutcomes instruction_outcomes() const {
    InstructionOutcomes at;
    at.unbuildable_ = runner_->orders_unbuildable();
    at.unconfirmed_timed_out_ = runner_->orders_unconfirmed_timed_out();
    at.reconcile_withheld_ = runner_->orders_reconcile_withheld();
    at.guard_refused_ = runner_->orders_guard_refused();
    at.binding_refused_ = runner_->orders_binding_refused();
    at.broker_refused_ = runner_->orders_broker_refused();
    at.indeterminate_ = runner_->orders_indeterminate();
    at.cancels_rejected_ = runner_->cancels_rejected();
    at.cancels_refused_ = runner_->cancels_refused();
    at.cancels_unresolved_ = runner_->cancels_unresolved();
    at.cancels_indeterminate_ = runner_->cancels_indeterminate();
    at.plans_withheld_ = runner_->plans_withheld();
    at.instructions_unavailable_ = runner_->instructions_unavailable();
    return at;
  }

  /** @brief Writes the difference between two snapshots onto `report`. */
  static void note_instruction_outcomes(
    LoopReport& report, const InstructionOutcomes& before, const InstructionOutcomes& after
  ) {
    report.orders_unbuildable_ = after.unbuildable_ - before.unbuildable_;
    report.orders_unconfirmed_timed_out_ = after.unconfirmed_timed_out_ - before.unconfirmed_timed_out_;
    report.orders_reconcile_withheld_ = after.reconcile_withheld_ - before.reconcile_withheld_;
    report.orders_guard_refused_ = after.guard_refused_ - before.guard_refused_;
    report.orders_binding_refused_ = after.binding_refused_ - before.binding_refused_;
    report.orders_broker_refused_ = after.broker_refused_ - before.broker_refused_;
    report.orders_indeterminate_ = after.indeterminate_ - before.indeterminate_;
    report.cancels_rejected_ = after.cancels_rejected_ - before.cancels_rejected_;
    report.cancels_refused_ = after.cancels_refused_ - before.cancels_refused_;
    report.cancels_unresolved_ = after.cancels_unresolved_ - before.cancels_unresolved_;
    report.cancels_indeterminate_ = after.cancels_indeterminate_ - before.cancels_indeterminate_;
    report.plans_withheld_ = after.plans_withheld_ - before.plans_withheld_;
    report.instructions_unavailable_ = after.instructions_unavailable_ - before.instructions_unavailable_;
  }

public:
  /**
   * @brief Sets how old the holdings (and, for a runner that sends to a broker, the working-order
   *   listing) may be before placements are held (`PORTFOLIO_STALE`).
   *
   * One of this and `allow_unbounded_portfolio_age` is required: without either, every placement is
   * held as `PORTFOLIO_STALE` (and a note says so). The same age bounds a stop's closing pass (see
   * `LoopReport::closing_source_unverified_`).
   *
   * @param age The maximum age.
   */
  void set_maximum_portfolio_age(std::chrono::nanoseconds age) {
    maximum_portfolio_age_ = age;
    runner_->set_maximum_portfolio_age(age);
  }

  /**
   * @brief Sets how long a `WITHDRAW` or `FLATTEN` may wait before its closing pass (30 seconds by default).
   *
   * A closing pass is built from the holdings and the order list in hand. Right after this runner sent an
   * order they do not show it yet, and a pass built then withdraws what it can see and closes nothing
   * (`LoopReport::closing_source_unverified_`, `closing_unconfirmed_`). So a stop that closes first lets
   * the loop read both again -- working orders, then holdings, no sooner than five seconds after each was
   * last asked, by anything -- while it holds `STOPPING`, and runs its pass as soon as:
   * - the picture is verified;
   * - no order of this runner awaits an account a read could give (`Runner::obligations_awaiting_account`);
   * - and no instrument that is held is marked in the indeterminacy ledger.
   *
   * The iteration that takes the stop up reads as any other; with none of those missing its pass runs in
   * that iteration. Only the wait's further reads are paced.
   *
   * or when this limit has passed, measured on the clock's monotonic reading. The pass then runs as it
   * always did and the report says the wait ran out (`closing_wait_expired_`). The limit bounds the wait,
   * not the stop: a call already in flight, and the pass itself, take what they take.
   *
   * It does not wait for a `QUIESCE`; for an order of this runner that is simply resting (the pass
   * withdraws it, and a holding behind it is then closed by asking again); for an order held for an
   * operator, or its mark; under an `OPERATOR` or `LOCAL_FAILURE` hold, when the pass can send nothing;
   * or with a source that lists no working orders. It cannot tell every case no read will change: a
   * mark made within the last minute or two, a mark nothing sweeps (a source with no journal), or an
   * order whose reply was lost wait the whole limit. Zero or a negative limit disables the wait.
   *
   * A supervisor's grace period has to cover this limit on top of the calls in flight and the pass.
   *
   * @param limit The longest wait.
   */
  void set_closing_wait(std::chrono::nanoseconds limit) {
    closing_wait_ = limit;
  }

  /**
   * @brief Sets how long a serialized runner's order may stay owed with nobody able to account for it
   *   before the loop stops placing (ten minutes by default).
   *
   * Such an order is one whose outcome is unknown and that no sweep has named
   * (`ObligationState::UNNAMED`), or one held for an operator (`ObligationState::OPERATOR`). Its
   * instrument is withheld until `Runner::release_obligations`, and a strategy trading other
   * instruments would go on beside it: a pair with one leg, a rotation holding a name it meant to
   * sell. So the loop acts in two steps.
   *
   * **The hold.** Once the limit has passed on the loop's clock, the loop holds
   * `strategy::HaltReason::STOPPING`: nothing a strategy asks for goes out, a withdrawal included. It
   * is taken where the loop checks its holds, before every poll and once more after an iteration's
   * polls, and is not a deadline enforced at each send: everything up to the next check runs on the
   * last one. A poll already begun when the limit passes (a slow read that then feeds a handler) is
   * not interrupted, and neither is the end of an iteration, where the phase handler and then the
   * retry of kept targets both follow the last check. So an order can still go out after the limit,
   * until the loop's next check. Every order-list read that begins after a check that found the limit
   * passed runs under the hold, its handlers included, and the hold stays through a failed read, a
   * start that cannot read the list, and a run abandoned for failing polls.
   *
   * **The stop.** Once an order-list read has succeeded in an iteration that began after the limit and
   * has still left the order so, the loop requests `StopIntent::QUIESCE` on the run's `StopSource`:
   * nothing more is placed, nothing is cancelled or closed, and the order is still owed.
   * `LoopReport::owed_stop_` names it. If that read's sweep names the order instead, the hold is lifted
   * and the run goes on. So the stop comes later than the limit, with the first successful order-list
   * read in an iteration that began after it: a read in an iteration that began before the limit does
   * not decide, and how long the next takes to come depends on the list's cadence, on the time the
   * loop's own calls take, and on reads failing. The request
   * stays on the `StopSource`, as a control-file word does, and stops any other loop sharing it. A
   * restart restores the order and stops again at its first order-list read, having placed nothing,
   * until a sweep names the order or it is released.
   *
   * To trade again in this process, after reading the broker's order list and holdings for the order:
   * `Runner::release_obligations` for its instrument, `ledger().resolve_after_reading_orders` if the
   * ledger still holds the instrument (an unnamed order past the confirmation timeout and one held for
   * an operator each mark it, and a release leaves the ledger alone), `StopSource::clear`, and
   * `guard().resume(strategy::HaltReason::STOPPING)`; the next order there waits for a holdings read
   * received after the release.
   *
   * An order the broker named never causes this, however old; it stays owed until holdings or its own
   * history account for it, which is not guaranteed to happen (`Runner::obligations`). An order whose
   * reply was lost and that the broker did accept causes it too, if no list shows it within the limit:
   * the stop says nobody could account for the order, not that it failed. The limit has to exceed the
   * time a sweep needs to name such an order: its matching window (two minutes by default) and whatever
   * a listing lags. The ages are on the loop's wall clock against the journal's stamps; a clock set
   * forward shortens them and one set back lengthens them.
   *
   * @param limit The longest such an order may be owed; zero or negative never holds or stops for one.
   */
  void set_owed_order_limit(std::chrono::nanoseconds limit) {
    owed_order_limit_ = limit;
  }

  /**
   * @brief Accepts holdings of any age, instead of stating a maximum.
   *
   * It does not lift the hold for holdings never read, nor the one for a runner whose working-order
   * listing never arrives.
   *
   * @warning A listing is then never too old. If account polls keep being refused for the rate limit
   *   (which never exhausts the failure budget), the loop keeps placing against the last listing,
   *   and sent orders can stay counted as working indefinitely.
   */
  void allow_unbounded_portfolio_age() {
    allow_unbounded_portfolio_age_ = true;
    maximum_portfolio_age_.reset();
    runner_->set_maximum_portfolio_age(std::nullopt);
  }

  /**
   * @brief Sets how old a price band may be and still be applied; passed to the runner (see
   *   `Runner::set_maximum_price_limits_age`).
   * @param age The maximum age; `std::nullopt` withdraws the policy, so no band is applied.
   */
  void set_maximum_price_limits_age(std::optional<std::chrono::nanoseconds> age) {
    runner_->set_maximum_price_limits_age(age);
  }

  /** @brief Applies price bands of any age (see `Runner::allow_unbounded_price_limits_age`). */
  void allow_unbounded_price_limits_age() {
    runner_->allow_unbounded_price_limits_age();
  }

  /**
   * @brief Lets the run place orders before holdings have ever been read (for a broker without a
   *   holdings inquiry, or a run deliberately without that poll).
   *
   * It lifts the `PORTFOLIO_ABSENT` hold, but not an age limit on holdings that were read, and a plan
   * that would cancel something is still held back until holdings are read.
   */
  void allow_absent_portfolio() {
    allow_absent_portfolio_ = true;
    runner_->allow_absent_portfolio();
  }

  /**
   * @brief Sets the session window the market phase is derived from (KRX by default, as in a backtest), and the
   *   one the strategy reads (`Context::session`).
   *
   * The window gives the phase only for a source that does not declare `states_calendar_sessions`, and never
   * over a calendar whose open days carry session hours.
   *
   * @param window The window.
   */
  void set_session_window(strategy::SessionWindow window) {
    runner_->context().set_session(window);
    session_window_ = std::move(window);
  }

  /**
   * @brief Returns the session window.
   * @return The window.
   */
  const strategy::SessionWindow& session_window() const noexcept {
    return session_window_;
  }

  /**
   * @brief Sets how many consecutive failures of one poll kind stop the loop.
   * @param policy The policy.
   */
  void set_failure_policy(FailurePolicy policy) {
    failure_policy_ = std::move(policy);
  }

  /**
   * @brief Installs the data poll that reads records for the strategy's `on_data`, called on
   *   `PollSchedule::data_`'s cadence, before the bars of the same iteration.
   *
   * The poll is given the loop's clock reading and returns the records received since its last call: an empty
   * vector when nothing is new (`UNCHANGED`), `std::nullopt` when the read failed (`FAILED`, counted and given
   * up on as any other kind under `FailurePolicy`). Each record is fed as a `strategy::DataEvent` known at that
   * clock reading: live, a record is known when it is received, never earlier, whatever its source says (keep a
   * source's own time in the record). An exception from the poll or from `on_data` ends the run, as a throwing
   * source does.
   *
   * Only for a strategy declaring `on_data`. Without a data poll, or without `PollSchedule::data_`, no record
   * is read and nothing else changes.
   *
   * @param poll The data poll (`mock::DataFeed` is one).
   */
  void set_data_poll(
    std::function<std::optional<std::vector<typename Runner::DataRecord>>(std::chrono::system_clock::time_point)> poll
  ) {
    static_assert(
      Runner::takes_records,
      "a data poll for a strategy that declares no on_data would read records that vanish: declare on_data"
    );
    data_poll_ = std::move(poll);
  }

  /**
   * @brief Sets the control file an operator writes a stop intent into.
   * @param channel The channel.
   */
  void set_control_file(FileStopChannel channel) {
    control_ = std::move(channel);
  }

  /**
   * @brief Runs until a stop is requested, a poll kind exhausts its failure budget, or
   *   `max_iterations` iterations have run.
   *
   * On a stop it honours the intent (cancelling and closing as asked) and calls the strategy's
   * `on_stop` under the `STOPPING` hold.
   *
   * The first iteration of a runner not yet started calls `on_start` (`Runner::start`) before any
   * read or poll, so before every other handler; it runs again in every new process, a restart
   * included. It is the first handler, and it decides before the first holdings, buying-power and
   * price-band polls, under the hold for an order list not yet read. While the account has never
   * been read, an order intent it places is withheld and dropped, and a target is retained and placed
   * after the first holdings read, unless a later handler restates the instrument or a stop, an
   * operator's halt or an overdue order holds. Otherwise (with `allow_absent_portfolio`, or a current
   * portfolio installed before the run), everything it places is refused under that hold and dropped. A replay retains nothing either, so
   * state targets from `on_bar` rather than from `on_start`.
   *
   * @param stop The stop source to poll (and that a signal handler may set).
   * @param max_iterations The most iterations to run; zero means unbounded.
   * @return The run's report.
   */
  LoopReport run(StopSource& stop, std::size_t max_iterations = 0) {
    LoopReport report;
    if constexpr (runner_reports_intraday_live<Runner>::value && !runner_has_intraday_policy<Runner>::value) {
      if (runner_->intraday_live()) {
        throw std::logic_error(
          "the runner turns the intraday policy on but lacks its clocks and sessions (set_wall_clock, "
          "set_session_clock, note_session, session_now): a runner wrapping runner::Runner forwards them"
        );
      }
    }
    if (intraday_live()) {
      if constexpr (!runner_feeds_announced_session<Runner>::value) {
        throw std::logic_error(
          "the runner turns the intraday policy on but takes no phase with its session (feed(phase, announced)): "
          "a runner wrapping runner::Runner forwards the session feeds"
        );
      }
      set_runner_clocks(true);
    }
    struct ForgetClock {
      PollingLoop* loop_;
      ~ForgetClock() {
        loop_->set_runner_clocks(false);
      }
    } forget_clock{this};
    report.order_list_read_ = order_list_read_;
    // Read at both ends of the run: an order can also leave from inside a source's `poll`, which no pass report counts.
    const auto outside_phase_before = runner_->sends_outside_permitted_phase();
    const auto bands_withheld_before = runner_->price_bands_withheld();
    const auto unclamped_rejected_before = runner_->unclamped_orders_rejected();
    const auto unclamped_refused_before = runner_->unclamped_orders_refused();
    // Taken before any stop is honoured: the closing pass moves the same counters.
    const auto outcomes_before = instruction_outcomes();
    auto outcomes_after = outcomes_before;
    std::optional<BrokerRefusal> refusal_at_boundary;
    std::optional<strategy::Rejection> unbuildable_at_boundary;
    const auto charged_before = [&]() {
      if constexpr (source_states_charged_costs<Source>::value) {
        return source_->charged_costs();
      } else {
        return ChargedCosts{};
      }
    }();
    for (auto& due : next_due_) {
      due.reset();
    }
    for (auto& count : consecutive_failures_) {
      count = 0;
    }
    closing_.reset();
    if constexpr (source_streams_order_notices<Source>::value) {
      this->trigger_on_ = false;
      this->trigger_due_.reset();
    }
    warmup_discarded_at_start_ = warmup_discarded();
    if constexpr (runner_counts_kept_drops<Runner>::value) {
      kept_dropped_at_start_ = runner_->kept_intents_dropped();
    }

    while (max_iterations == 0 || report.iterations_ < max_iterations) {
      if constexpr (source_streams_order_notices<Source>::value) {
        this->step_began_ = clock_.monotonic_now();
      }
      const auto iteration = step(stop, report);
      if constexpr (source_streams_order_notices<Source>::value) {
        note_account_reads(iteration);
      }
      ++report.iterations_;
      if (iteration.gate_) {
        ++report.blocked_;
      }
      report.final_gate_ = iteration.gate_;
      report.final_phase_ = iteration.phase_;
      if (iteration.phase_changed_) {
        ++report.phase_transitions_;
      }
      last_ = iteration;

      if (report.abandoned_) {
        if (!closing_) {
          outcomes_after = instruction_outcomes();
          refusal_at_boundary = runner_->last_broker_refusal();
          unbuildable_at_boundary = runner_->last_unbuildable();
        }
        // Retained work lives for one run: a resumed run must not place it.
        runner_->clear_retained_targets();
        if (const auto intent = stop.intent()) {
          interrupt_stop(*intent, report);
        } else if (owed_past_limit(clock_.now())) {
          // The stronger hold for an order owed too long replaces `POLL_FAILING`, which lets a withdrawal through.
          hold(strategy::HaltReason::STOPPING);
          report.final_gate_ = runner_->guard().blocking_reason();
        }
        break;
      }
      if (const auto intent = stop.intent()) {
        if (!closing_) {
          // Once, before the stop runs anything: refusals under the stop are not the polling path's.
          outcomes_after = instruction_outcomes();
          refusal_at_boundary = runner_->last_broker_refusal();
          unbuildable_at_boundary = runner_->last_unbuildable();
          begin_stop(report);
        }
        // A run's last permitted iteration honours the stop rather than leave it pending.
        const bool last_iteration = max_iterations != 0 && report.iterations_ >= max_iterations;
        if (!last_iteration && closing_should_wait(*intent, report)) {
          clock_.wait_for(closing_until_next());
          continue;
        }
        finish_stop(*intent, report);
        report.stopped_by_ = intent;
        break;
      }
      if constexpr (source_streams_order_notices<Source>::value) {
        // Not after the last permitted iteration: its wait only ends the run.
        if (this->trigger_on_ && (max_iterations == 0 || report.iterations_ < max_iterations)) {
          wait_with_trigger(stop, report, until_next(iteration.at_));
          continue;
        }
      }
      clock_.wait_for(until_next(iteration.at_));
    }

    // The hold is not released here: a stopped or abandoned run leaves the runner unable to send.
    report.sends_outside_permitted_phase_ = runner_->sends_outside_permitted_phase() - outside_phase_before;
    report.price_bands_withheld_ = runner_->price_bands_withheld() - bands_withheld_before;
    report.unclamped_orders_rejected_ = runner_->unclamped_orders_rejected() - unclamped_rejected_before;
    report.unclamped_orders_refused_ = runner_->unclamped_orders_refused() - unclamped_refused_before;
    if (!report.stopped_by_ && !report.abandoned_) {
      outcomes_after = instruction_outcomes();
      refusal_at_boundary = runner_->last_broker_refusal();
      unbuildable_at_boundary = runner_->last_unbuildable();
    }
    note_instruction_outcomes(report, outcomes_before, outcomes_after);
    // The record is this run's only if the count moved.
    if (report.orders_broker_refused_ != 0) {
      report.last_broker_refusal_ = refusal_at_boundary;
    }
    if (report.orders_unbuildable_ != 0) {
      report.last_unbuildable_ = unbuildable_at_boundary;
    }
    if (report.price_bands_withheld_ > 0 && !runner_->price_limits_age_policy_stated() && !said_no_band_age_policy_) {
      said_no_band_age_policy_ = true;
      report.notes_.emplace_back(
        "no price band age policy: call set_maximum_price_limits_age or "
        "allow_unbounded_price_limits_age"
      );
    }
    if constexpr (source_states_charged_costs<Source>::value) {
      report.charged_costs_ = source_->charged_costs().since(charged_before);
    }
    note_sellable_convention(report);
    note_unestablished_phase(report);
    note_on_fill_never_fires(report);
    note_listing_outpaces_holdings(report);
    note_warmup_discarded(report);
    note_kept_intents_dropped(report);
    return report;
  }

  /**
   * @brief Returns what the last iteration did.
   * @return The iteration report.
   */
  const IterationReport& last() const noexcept {
    return last_;
  }

private:
  /**
   * @brief Reports whether the broker's sellable quantity excludes resting sells, which no broker is known to
   *   document, when the run observed it.
   */
  void note_sellable_convention(LoopReport& report) const {
    const auto evidence = runner_->sellable_convention().overall();
    if (evidence.total() == 0) {
      return;
    }
    report.notes_.push_back(
      "broker's sellable figure appears " + std::string(strategy::sellable_convention_name(evidence.verdict())) + " (" +
      std::to_string(evidence.net_) + " net, " + std::to_string(evidence.gross_) + " gross)"
    );
  }

  /** @brief Returns how many instructions the runner has discarded as history, where it counts them. */
  std::size_t warmup_discarded() const {
    if constexpr (runner_counts_warmup<Runner>::value) {
      return runner_->warmup_instructions_discarded();
    } else {
      return 0;
    }
  }

  /** @brief Says how many instructions were decided on bars fed as history and not sent. */
  void note_warmup_discarded(LoopReport& report) const {
    const auto discarded = warmup_discarded() - warmup_discarded_at_start_;
    if (discarded == 0) {
      return;
    }
    report.notes_.push_back(
      std::to_string(discarded) +
      " instruction(s) decided on bars fed as history were not sent: "
      "only the newest bar of each instrument's read may send (poll bars no slower than their interval)"
    );
  }

  /** @brief Says how many order intents kept for the phase were dropped at release. */
  void note_kept_intents_dropped(LoopReport& report) const {
    if constexpr (runner_counts_kept_drops<Runner>::value) {
      const auto dropped = runner_->kept_intents_dropped() - kept_dropped_at_start_;
      if (dropped != 0) {
        report.notes_.push_back(
          std::to_string(dropped) +
          " order intent(s) kept for the market phase were not sent at the "
          "open: the instrument's holding had changed since they were decided, or a stop now rested"
        );
      }
    } else {
      static_cast<void>(report);
    }
  }

  /** @brief Says that the strategy's `on_fill` never fires on this runner. */
  void note_on_fill_never_fires(LoopReport& report) const {
    if constexpr (Runner::on_fill_never_fires) {
      report.notes_.push_back(
        "strategy defines on_fill; it never fires on this runner (fills are not observed live: "
        "read positions from holdings, see writing-a-strategy.md)"
      );
    } else {
      static_cast<void>(report);
    }
  }

  /** @brief Says that working orders are polled more often than holdings, which withholds plans in between. */
  void note_listing_outpaces_holdings(LoopReport& report) const {
    const auto& listing = schedule_.working_orders_;
    const auto& holdings = schedule_.holdings_;
    if (listing && holdings && *listing < *holdings) {
      report.notes_.push_back(
        "working orders are polled more often than holdings; plans made between a listing and the "
        "next holdings read are withheld as portfolio_superseded"
      );
    }
  }

  /** @brief Runs one iteration: polls what is due, then lets the runner act if the gate is open. */
  IterationReport step(StopSource& stop, LoopReport& report) {
    IterationReport iteration;
    iteration.at_ = clock_.now();

    // Before polling, so that a stop spends no requests.
    check_control_file(stop, report);
    if (stop.requested()) {
      runner_->clear_retained_targets();
    }

    // Installed before anything can send, and announced only after the polls, so that `on_phase` sees their results.
    install_phase(iteration);

    // Before anything that can feed, so that a snapshot is aged against the clock and not a bar's period end.
    runner_->set_observed_at(iteration.at_);
    runner_->require_known_portfolio(!allow_absent_portfolio_);

    // Before any read or poll, since each can feed. `on_start` runs under the holds standing now, put back afterwards.
    if (!runner_->started()) {
      const auto before = held_;
      hold(gate_for(stop, iteration.at_, report, /*may_read=*/false));
      if (runner_->context().now() < iteration.at_) {
        runner_->context().set_now(iteration.at_);
      }
      const auto watch = watch_phase(iteration);
      runner_->start();
      note_revised_phase("on_start handler", watch, report);
      hold(before);
    }
    hold(gate_for(stop, iteration.at_, report, /*may_read=*/true));

    for (const auto kind : all_poll_kinds) {
      if (!is_due(kind, iteration.at_)) {
        continue;
      }
      // Before every poll: an earlier one, or the order-list read, may have replaced the calendar.
      install_phase(iteration);
      // The gate too: an earlier poll may have read the account.
      hold(gate_for(stop, iteration.at_, report, /*may_read=*/false));
      const auto watch = watch_phase(iteration);
      // Sampled before the poll: an order sent during it is not in the listing it fetched.
      const auto placements_before_poll = runner_->placements_at_broker();
      const auto outcome = kind == PollKind::DATA ? poll_data(iteration.at_) : source_->poll(kind, *runner_);
      if (kind == PollKind::WORKING_ORDERS) {
        working_asked_at_ = clock_.monotonic_now();
      } else if (kind == PollKind::HOLDINGS) {
        holdings_asked_at_ = clock_.monotonic_now();
      }
      note_revised_phase(std::string(poll_kind_name(kind)) + " poll", watch, report);
      // `UNCHANGED` counts too: an identical listing is still a listing.
      if (kind == PollKind::WORKING_ORDERS && (outcome == PollOutcome::UPDATED || outcome == PollOutcome::UNCHANGED)) {
        note_working_orders_read(iteration.at_, placements_before_poll);
      }
      ++report.attempted_[static_cast<int>(kind)];
      iteration.polls_.emplace_back(kind, outcome);
      schedule_next(kind, iteration.at_);
      note_outcome(kind, outcome, report);
      if (outcome == PollOutcome::UPDATED) {
        iteration.fed_ = true;
      }
      if (report.abandoned_) {
        iteration.gate_ = runner_->guard().blocking_reason();
        return iteration;
      }
    }

    // After the polls, which can refresh the listing without a bar.
    runner_->observe_sellable_convention();

    // Again after the polls: `on_phase` below can send, and a poll may have changed the calendar or the account.
    install_phase(iteration);
    hold(gate_for(stop, iteration.at_, report, /*may_read=*/false));

    if (announced_ != iteration.phase_) {
      // A phase does not move `now_`, which may still be a daily bar's close. Never moved backwards.
      if (runner_->context().now() < iteration.at_) {
        runner_->context().set_now(iteration.at_);
      }
      announced_ = iteration.phase_;
      iteration.phase_changed_ = true;
      // Watched like a poll: `on_phase` can revise the calendar and submit in one call.
      const auto watch = watch_phase(iteration);
      if constexpr (runner_feeds_announced_session<Runner>::value) {
        if (announced_session_) {
          runner_->feed(iteration.phase_, *announced_session_);
        } else {
          runner_->feed(iteration.phase_);
        }
      } else {
        runner_->feed(iteration.phase_);
      }
      note_revised_phase("on_phase handler", watch, report);
    }

    // Last, after every handler that could restate the instrument, and under this iteration's account and gate.
    runner_->retry_retained_targets();

    // From the guard, so that it also names an operator's or the runner's own hold.
    iteration.gate_ = runner_->guard().blocking_reason();
    return iteration;
  }

  /** @brief The phase and the send count before a call into the source or the strategy. */
  struct PhaseWatch {
    std::chrono::system_clock::time_point at_{};
    strategy::MarketPhase phase_{strategy::MarketPhase::UNKNOWN};
    std::size_t sends_{0};
  };

  /** @brief Records the phase and the send count, for comparison after a call. */
  PhaseWatch watch_phase(const IterationReport& iteration) const {
    // Under the intraday policy, at the clock's reading now (`install_phase`).
    if (intraday_live()) {
      const auto at = clock_.now();
      return PhaseWatch{at, phase_at(at), runner_->guard().total_sent()};
    }
    return PhaseWatch{iteration.at_, iteration.phase_, runner_->guard().total_sent()};
  }

  /**
   * @brief Counts a call that sent a request and also changed the market phase, and notes the first one. The send count
   *   compared is `total_sent()`, which never falls; the guard's rate window does.
   */
  void note_revised_phase(const std::string& what, const PhaseWatch& before, LoopReport& report) {
    if (runner_->guard().total_sent() == before.sends_) {
      return;
    }
    if (phase_at(before.at_) == before.phase_) {
      return;
    }
    ++report.sends_under_a_revised_phase_;
    if (report.sends_under_a_revised_phase_ == 1) {
      // States only what was observed: the call may have sent first, or only cancelled, which needs no phase.
      report.notes_.push_back(
        "the " + what +
        " changed the market phase and sent a request in the same call; check whether "
        "that request used the earlier phase. Only the calendar poll may write the trading calendar, "
        "and it must not send"
      );
    }
  }

  /**
   * @brief Computes the phase and installs it in the context; called before every call into the source. A source that
   *   replaces the calendar and then feeds in one poll still sends under the old phase.
   */
  void install_phase(IterationReport& iteration) {
    // Under the intraday policy, at the clock's reading, which the runner's callbacks read too.
    const bool live = intraday_live();
    const auto at = live ? clock_.now() : iteration.at_;
    iteration.phase_ = phase_at(at);
    if (iteration.phase_ != strategy::MarketPhase::UNKNOWN) {
      phase_ever_known_ = true;
    }
    runner_->context().set_phase(iteration.phase_);
    // Under the policy the runner drops the last session's kept work here, before any poll acts.
    announced_session_.reset();
    if (live) {
      auto session = session_at(at);
      session.phase_ = iteration.phase_;
      if constexpr (runner_has_intraday_policy<Runner>::value) {
        runner_->note_session(session);
      }
      announced_session_ = session;
    }
  }

  /** @brief Whether the runner's intraday policy is on; false for a runner without its interface. */
  bool intraday_live() const {
    if constexpr (runner_has_intraday_policy<Runner>::value) {
      return runner_->intraday_live();
    } else {
      return false;
    }
  }

  /**
   * @brief Gives the runner this loop's clocks, or takes them back; nothing for a runner without the policy's
   *   interface.
   */
  void set_runner_clocks(bool give) {
    if constexpr (runner_has_intraday_policy<Runner>::value) {
      if (!give) {
        runner_->set_wall_clock({});
        runner_->set_session_clock({});
        return;
      }
      runner_->set_wall_clock([this]() {
        return clock_.now();
      });
      runner_->set_session_clock([this]() {
        const auto at = clock_.now();
        auto session = session_at(at);
        session.phase_ = phase_at(at);
        return session;
      });
    } else {
      static_cast<void>(give);
    }
  }

  /** @brief Returns the session `at` belongs to, from the calendar's stated hours or the configured window. */
  strategy::MarketSession session_at(std::chrono::system_clock::time_point at) const {
    if constexpr (source_states_calendar_sessions<Source>::value) {
      return strategy::stated_market_session(runner_->context().calendar(), at);
    } else {
      return strategy::window_market_session(session_window_, runner_->context().calendar(), at);
    }
  }

  /**
   * @brief Returns the phase at `at`, from the calendar's stated hours or the configured window. `UNKNOWN`, not closed,
   *   for a date the calendar does not cover or for stated hours the source does not declare.
   */
  strategy::MarketPhase phase_at(std::chrono::system_clock::time_point at) const {
    const auto& calendar = runner_->context().calendar();
    if constexpr (source_states_calendar_sessions<Source>::value) {
      return strategy::stated_session_phase(calendar, at);
    } else {
      if (undeclared_hours()) {
        return strategy::MarketPhase::UNKNOWN;
      }
      return session_window_.phase(at, calendar.is_trading_day(session_window_.local_date(at)));
    }
  }

  /** @brief Whether the calendar states hours on an open day though the source does not declare that it does. */
  bool undeclared_hours() const {
    if constexpr (source_states_calendar_sessions<Source>::value) {
      return false;
    } else {
      const auto& days = runner_->context().calendar().days_;
      return std::any_of(days.begin(), days.end(), [](const TradingDay& day) {
        return day.open_ && day.regular_.has_value();
      });
    }
  }

  /** @brief Returns the clause naming unreadable calendar rows, or nothing when there were none. */
  std::string unreadable_calendar_rows() const {
    const auto unreadable = runner_->context().calendar().unreadable_days_;
    if (unreadable == 0) {
      return {};
    }
    return "; the broker sent " + std::to_string(unreadable) + " calendar row" + (unreadable == 1 ? "" : "s") +
      " whose date could not be read";
  }

  /** @brief Says when a run ended without knowing the phase, and why. */
  void note_unestablished_phase(LoopReport& report) const {
    if (report.iterations_ == 0 || report.final_phase_ != strategy::MarketPhase::UNKNOWN) {
      return;
    }
    const bool ever_known = phase_ever_known_;
    std::string reason;
    if (undeclared_hours()) {
      // First: the calendar outlives failed polls and runs, so this can hold whatever else does.
      reason =
        "the calendar states session hours but the source does not declare states_calendar_sessions; declare it, "
        "or forward it from the SessionSource it wraps";
    } else if (!schedule_.calendar_) {
      reason = "no calendar cadence is configured";
    } else if (report.failed(PollKind::CALENDAR) == report.attempted(PollKind::CALENDAR)) {
      reason = "every calendar poll failed";
    } else if (runner_->context().calendar().days_.empty()) {
      // The loop cannot tell a broker without a calendar from a source that installed none.
      reason = "a calendar poll succeeded but no calendar arrived (this broker may publish none)";
      reason += unreadable_calendar_rows();
    } else if (source_states_calendar_sessions<Source>::value) {
      reason = "the calendar's session hours do not decide " + format_iso8601_utc(last_.at_);
      reason += unreadable_calendar_rows();
    } else {
      const auto date = session_window_.local_date(last_.at_);
      reason = "the calendar does not cover " + std::to_string(date.year_) + "-" + std::to_string(date.month_) + "-" +
        std::to_string(date.day_);
      reason += unreadable_calendar_rows();
    }
    report.notes_.push_back(
      std::string(
        ever_known ? "the market phase stopped being established (" : "the market phase was never established ("
      ) +
      reason + "); a guard permitting only known phases refused every placement opening a position" +
      (ever_known ? " after that" : "")
    );
  }

  /** @brief Attempts the startup order-list read once, and returns whether it succeeded. */
  bool read_order_list_once(std::chrono::system_clock::time_point at, LoopReport& report) {
    const auto watch = PhaseWatch{at, phase_at(at), runner_->guard().total_sent()};
    // Sampled before the read, as before a poll in `step`.
    const auto placements_before_read = runner_->placements_at_broker();
    const auto outcome = source_->read_order_list(*runner_);
    // A closing wait counts this as asking the working-order endpoint.
    working_asked_at_ = clock_.monotonic_now();
    note_revised_phase("order-list read", watch, report);
    if (outcome != PollOutcome::UPDATED && outcome != PollOutcome::UNCHANGED) {
      return false;
    }
    order_list_read_ = true;
    report.order_list_read_ = true;
    order_list_at_ = at;
    // Does nothing on a source without a listing, whose startup read is order history.
    note_working_orders_read(at, placements_before_read);
    return true;
  }

  /**
   * @brief Returns which of the loop's own conditions blocks sending, if any; may first read the order list where
   *   `may_read`. Call it even while another hold stands: without the loop's own hold, releasing that one would open
   *   the guard.
   */
  std::optional<strategy::HaltReason> gate_for(
    StopSource& stop, std::chrono::system_clock::time_point at, LoopReport& report, bool may_read
  ) {
    if (stop.requested()) {
      // A stop that closes needs the order list first. `STOPPING` is held even before that read, which may feed:
      // `ORDER_LIST_UNREAD` would let reducing orders through.
      const auto intent = stop.intent();
      // A waiting stop asks again on its own floor, not at every tick.
      const bool on_the_floor = !closing_ || !asked_within_floor(PollKind::WORKING_ORDERS);
      if (
        intent && stop_intent_closes(*intent) && !order_list_read_ && may_read && on_the_floor &&
        !runner_->guard().halted(strategy::HaltReason::LOCAL_FAILURE)
      ) {
        hold(strategy::HaltReason::STOPPING);
        read_order_list_once(at, report);
      }
      return strategy::HaltReason::STOPPING;
    }
    if (!order_list_read_) {
      // Held before the read, which may feed. `STOPPING` is the stronger hold, for an order owed past the limit.
      const bool owed = owed_past_limit(clock_.now());
      const auto unread = owed ? strategy::HaltReason::STOPPING : strategy::HaltReason::ORDER_LIST_UNREAD;
      if (!may_read || runner_->guard().halted(strategy::HaltReason::LOCAL_FAILURE)) {
        return unread;
      }
      if (owed) {
        hold(strategy::HaltReason::STOPPING);
      } else if (const auto configured = buying_power_configuration_hold(report)) {
        // A source that reports no buying power is held before its read, which may feed and place.
        hold(*configured);
      }
      if (!read_order_list_once(at, report)) {
        return unread;
      }
    }
    // Past the limit this gate holds `STOPPING`; the stop is requested once a later read still leaves the order
    // unaccounted for.
    if (auto owed = owed_too_long()) {
      report.notes_.push_back(owed_stop_note(*owed));
      report.owed_stop_ = std::move(owed);
      stop.request(StopIntent::QUIESCE);
      return strategy::HaltReason::STOPPING;
    }
    if (owed_past_limit(clock_.now())) {
      return strategy::HaltReason::STOPPING;
    }
    // Aged from the snapshot's own `as_of_`, not from when the poll returned.
    const auto as_of = runner_->context().portfolio().as_of_;
    if (as_of == std::chrono::system_clock::time_point{}) {
      // The epoch means never read, which is not the same as old: an empty portfolio reads as flat.
      if (!allow_absent_portfolio_) {
        return strategy::HaltReason::PORTFOLIO_ABSENT;
      }
      // Opted out: the age comparison is skipped too, since the epoch is older than any bound.
    }

    if (!maximum_portfolio_age_ && !allow_unbounded_portfolio_age_) {
      if (!said_no_age_policy_) {
        said_no_age_policy_ = true;
        report.notes_.emplace_back(
          "no portfolio age policy: call set_maximum_portfolio_age or allow_unbounded_portfolio_age"
        );
      }
      return strategy::HaltReason::PORTFOLIO_STALE;
    }
    if (
      maximum_portfolio_age_ && as_of != std::chrono::system_clock::time_point{} && at - as_of > *maximum_portfolio_age_
    ) {
      return strategy::HaltReason::PORTFOLIO_STALE;
    }
    // Only a working-order poll replaces `working_`: without one, an expired order would stay working for ever.
    if constexpr (runner_keeps_sent_orders<Runner>::value) {
      if (const auto missing = listing_missing(at)) {
        if ((said_listing_ & missing->first) == 0) {
          said_listing_ |= missing->first;
          report.notes_.emplace_back(missing->second);
        }
        return strategy::HaltReason::PORTFOLIO_STALE;
      }
    }
    if constexpr (!source_reports_buying_power<Source>::value) {
      return buying_power_configuration_hold(report);
    }
    if (runner_->guard().limits().enforce_buying_power_) {
      if (const auto unread = buying_power_unread(at)) {
        return *unread;
      }
    }
    return std::nullopt;
  }

  /**
   * @brief Returns the hold when a currency the source names has no reading, or a reading is too old. A source that
   *   names none needs at least one reading.
   */
  std::optional<strategy::HaltReason> buying_power_unread(std::chrono::system_clock::time_point at) const {
    const auto& readings = runner_->context().portfolio().buying_power_;
    const auto usable = [&](const BuyingPower& reading) {
      return !maximum_buying_power_age_ || at - reading.received_at_ <= *maximum_buying_power_age_;
    };
    if constexpr (source_names_buying_power_currencies<Source>::value) {
      const auto& wanted = source_->buying_power_currencies();
      if (!wanted.empty()) {
        for (const auto& currency : wanted) {
          bool found = false;
          for (const auto& reading : readings) {
            if (reading.cash_.currency_ == currency && usable(reading)) {
              found = true;
              break;
            }
          }
          if (!found) {
            return strategy::HaltReason::BUYING_POWER_UNREAD;
          }
        }
        return std::nullopt;
      }
    }
    if (readings.empty()) {
      return strategy::HaltReason::BUYING_POWER_UNREAD;
    }
    for (const auto& reading : readings) {
      if (!usable(reading)) {
        return strategy::HaltReason::BUYING_POWER_UNREAD;
      }
    }
    return std::nullopt;
  }

  /**
   * @brief Returns `BUYING_POWER_UNREAD` for a source that reports no buying power, or does not say, when no run budget
   *   is set or `enforce_buying_power_` is on.
   */
  std::optional<strategy::HaltReason> buying_power_configuration_hold(LoopReport& report) {
    if constexpr (source_reports_buying_power<Source>::value) {
      (void)report;
      return std::nullopt;
    } else {
      constexpr bool declared = loop_detail::source_declares_buying_power<Source>::value;
      const auto& limits = runner_->guard().limits();
      if (!limits.run_budget_) {
        say_buying_power_once(
          1U, report,
          declared ?
            "the broker reports no buying power: set RiskLimits::run_budget_, the run's starting cash" :
            "the source does not declare reports_buying_power: declare or forward it, or set run_budget_"
        );
        return strategy::HaltReason::BUYING_POWER_UNREAD;
      }
      if (limits.enforce_buying_power_) {
        say_buying_power_once(
          2U, report,
          declared ?
            "the broker reports no buying power: turn enforce_buying_power_ off; run_budget_ limits buys" :
            "the source does not declare reports_buying_power: declare or forward it for enforce_buying_power_"
        );
        return strategy::HaltReason::BUYING_POWER_UNREAD;
      }
      return std::nullopt;
    }
  }

  /** @brief Adds a configuration note once per loop; `bit` names which. */
  void say_buying_power_once(unsigned bit, LoopReport& report, const char* note) {
    if ((said_buying_power_ & bit) == 0) {
      said_buying_power_ |= bit;
      report.notes_.emplace_back(note);
    }
  }

public:
  /**
   * @brief Sets how old buying-power readings may be.
   *
   * Used only with `RiskLimits::enforce_buying_power_` on, over a source whose broker reports buying
   * power (`source_reports_buying_power`). Then a missing or too-old reading holds
   * every placement, sells included (`BUYING_POWER_UNREAD`); named cancellations still go. The
   * readings needed: one per currency the source names
   * (`live::SessionSource::set_buying_power_currencies`), or, if it names none, at least one, with
   * every reading present fresh.
   *
   * @param age The maximum age.
   */
  void set_maximum_buying_power_age(std::chrono::nanoseconds age) {
    maximum_buying_power_age_ = age;
  }

private:
  /** @brief Reads the control file, escalating `stop` when it names an intent. */
  void check_control_file(StopSource& stop, LoopReport& report) {
    if (!control_.enabled()) {
      return;
    }
    if (const auto intent = control_.poll()) {
      stop.request(*intent);
      return;
    }
    if (!control_.unrecognized().empty()) {
      report.notes_.push_back("control file names no intent: '" + control_.unrecognized() + "'");
    }
  }

  /** @brief Counts an outcome, and abandons the run when one kind keeps failing. */
  void note_outcome(PollKind kind, PollOutcome outcome, LoopReport& report) {
    const int at = static_cast<int>(kind);
    if (outcome == PollOutcome::FAILED) {
      ++report.failed_[at];
      ++consecutive_failures_[at];
      if (consecutive_failures_[at] >= failure_policy_.consecutive_limit_) {
        report.abandoned_ = true;
        report.abandoned_kind_ = kind;
        report.notes_.push_back(
          std::string("gave up after repeated failures polling ") + std::string(poll_kind_name(kind))
        );
        hold(strategy::HaltReason::POLL_FAILING);
      }
      return;
    }
    switch (outcome) {
      case PollOutcome::FAILED:
        // Counted above.
        return;
      case PollOutcome::RATE_LIMITED:
        // The count stands: a kind alternating failure and refusal is still broken.
        return;
      case PollOutcome::UPDATED:
      case PollOutcome::UNCHANGED:
        consecutive_failures_[at] = 0;
        return;
    }
  }

  /** @brief Enters a stop, once per run: takes the hold, tells the strategy, and ends what it had pending. */
  void begin_stop(LoopReport& report) {
    closing_ = ClosingWait{};
    closing_->began_ = clock_.monotonic_now();
    closing_->deadline_ = closing_->began_ +
      std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        closing_wait_ > std::chrono::nanoseconds::zero() ? closing_wait_ : std::chrono::nanoseconds::zero()
      );
    hold(strategy::HaltReason::STOPPING);
    // Nothing decided before the stop goes out after it.
    runner_->clear_retained_targets();
    runner_->clear_deferred_targets();

    // `on_stop` runs under the hold: any later, its orders would be settled together with the closing ones.
    const auto parting = runner_->notify_stop();
    // A target `on_stop` states that would cancel something is withheld as a whole plan.
    report.stop_handler_refused_ = parting.refused_.size() + parting.refused_cancel_.size() + parting.rejected_.size() +
      parting.withheld_.size() + parting.withheld_plans_.size() + parting.unavailable_.size();
    report.stop_handler_sent_ = parting.would_place_.size() + parting.would_cancel_.size();
  }

  /** @brief Holds sending when a run is abandoned with a stop pending, and says the stop's closing pass did not run. */
  void interrupt_stop(StopIntent intent, LoopReport& report) {
    hold(strategy::HaltReason::STOPPING);
    // The stop may never have been taken up by `begin_stop`.
    runner_->clear_deferred_targets();
    report.stopped_by_ = intent;
    if (closing_) {
      report.closing_waited_ =
        std::chrono::duration_cast<std::chrono::nanoseconds>(clock_.monotonic_now() - closing_->began_);
    }
    if (stop_intent_closes(intent)) {
      report.closing_interrupted_ = true;
      report.notes_.push_back(
        std::string("the run was abandoned for failing polls with a ") + std::string(stop_intent_name(intent)) +
        " pending: its closing pass did not run, nothing was withdrawn or closed by it, and the runner is"
        " left unable to send; read the broker's order list and holdings"
      );
    }
  }

  /** @brief Carries out `intent`. */
  void finish_stop(StopIntent intent, LoopReport& report) {
    report.closing_waited_ =
      std::chrono::duration_cast<std::chrono::nanoseconds>(clock_.monotonic_now() - closing_->began_);
    closing_->reads_wanted_ = false;
    if (!stop_intent_closes(intent)) {
      return;
    }
    // Settles, under the hold, what a strategy queued, so that it does not go out with the closing orders.
    {
      const auto stale = runner_->settle_closing();
      report.stop_handler_refused_ += stale.refused_.size() + stale.refused_cancel_.size() + stale.rejected_.size() +
        stale.withheld_.size() + stale.withheld_plans_.size() + stale.unavailable_.size();
      report.stop_handler_sent_ += stale.would_place_.size() + stale.would_cancel_.size();
    }
    // Nothing kept may go out with the closing orders below.
    runner_->clear_retained_targets();
    runner_->clear_deferred_targets();

    // Read before anything is queued: it describes the picture the pass is built from.
    report.closing_source_unverified_ = !closing_source_verified(clock_.now());

    // First, since a sell that filled while holdings lag would otherwise be sold again.
    runner_->refresh_unconfirmed();
    // Counted before the pass, so that its own new orders are not.
    report.closing_unconfirmed_ = runner_->obligations_unexplained();
    const auto& portfolio = runner_->context().portfolio();
    if (!stop_intent_closes_positions(intent)) {
      for (const auto& working : portfolio.working_) {
        // Already withdrawn by this runner; the broker refuses a second request.
        if (runner_->withdrawal_accepted_for(working)) {
          continue;
        }
        runner_->context().cancel(working.ref_, "stop-withdraw");
        ++report.withdrawn_;
      }
    } else {
      // Not a zero target, which would keep a resting same-side order. The close leaves out what is working on its
      // side: that order can fill while its cancellation is pending.
      for (const auto& working : portfolio.working_) {
        if (runner_->withdrawal_accepted_for(working)) {
          continue;
        }
        runner_->context().cancel(working.ref_, "stop-flatten");
        ++report.withdrawn_;
      }
      // One close per instrument, from the net of its rows: a broker may report one instrument as several lots.
      std::vector<InstrumentId> closed;
      for (const auto& position : portfolio.positions_) {
        bool seen = false;
        for (const auto& already : closed) {
          if (already == position.instrument_) {
            seen = true;
            break;
          }
        }
        if (seen) {
          continue;
        }
        closed.push_back(position.instrument_);

        const auto net = portfolio.net_quantity_of(position.instrument_);
        if (!net) {
          // Not contended: the holding's own arithmetic failed, not a competing order.
          ++report.closing_unsizable_;
          continue;
        }
        if (net->coefficient() == 0) {
          continue;
        }
        if (report.closing_source_unverified_) {
          // An unverified listing may miss a working close, and a full close beside it would sell twice.
          ++report.closing_contended_;
          continue;
        }
        const bool held_long = decimal_less(Decimal64{}, *net);
        const auto magnitude = held_long ? std::optional<Decimal64>(*net) : decimal_subtract(Decimal64{}, *net);
        if (!magnitude) {
          // The most negative `Decimal64` has no positive counterpart.
          ++report.closing_unsizable_;
          continue;
        }
        const OrderSide closing_side = held_long ? OrderSide::SELL : OrderSide::BUY;
        const auto contending = portfolio.working_quantity(position.instrument_, closing_side);
        const auto sendable = decimal_subtract(*magnitude, contending);
        if (!sendable) {
          // Two representable quantities can still fail to subtract: their scales may not align.
          ++report.closing_unsizable_;
          continue;
        }
        if (contending.coefficient() != 0) {
          // The reduced close may leave part of the position open.
          ++report.closing_contended_;
        }
        if (decimal_less(*sendable, Decimal64{}) || sendable->coefficient() == 0) {
          // Everything held is already working on the closing side.
          continue;
        }
        runner_->context().submit(
          strategy::OrderIntent::market(position.instrument_, closing_side, strategy::SizeSpec::quantity(*sendable))
            .with_tag("stop-flatten")
        );
        ++report.flattened_;
      }
    }

    // The only point at which a stop can send. An operator's hold, the runner's own and the buying-power
    // configuration's stay.
    hold(buying_power_configuration_hold(report));
    // Derived again at the current time: `on_stop` may have revised the calendar.
    const auto closing_at = clock_.now();
    runner_->context().set_phase(phase_at(closing_at));
    const auto watch = PhaseWatch{closing_at, phase_at(closing_at), runner_->guard().total_sent()};
    // Under the intraday policy the closes are aged at `closing_at`, when they were sized.
    if constexpr (runner_has_intraday_policy<Runner>::value) {
      if (intraday_live()) {
        runner_->set_wall_clock([closing_at]() {
          return closing_at;
        });
      }
    }
    const auto closing = runner_->settle_closing();
    if constexpr (runner_has_intraday_policy<Runner>::value) {
      if (intraday_live()) {
        runner_->set_wall_clock([this]() {
          return clock_.now();
        });
      }
    }
    note_revised_phase("closing pass", watch, report);
    hold(strategy::HaltReason::STOPPING);
    // A close the phase or the broker's hours refused is not kept for later: a stop asks once.
    runner_->clear_retained_targets();
    runner_->clear_deferred_targets();

    report.closing_placed_ = closing.would_place_.size();
    report.closing_rejected_ = closing.rejected_.size() + closing.rejected_cancel_.size();
    report.closing_refused_ = closing.refused_.size() + closing.refused_cancel_.size();
    // Whole plans too: a serialized runner withholds a closing order's plan while the instrument owes one.
    report.closing_withheld_ = closing.withheld_.size() + closing.withheld_plans_.size();
    report.closing_indeterminate_ = closing.indeterminate_.size() + closing.indeterminate_cancel_.size();
    report.closing_unavailable_ = closing.unavailable_.size() + closing.unavailable_cancel_.size();
    report.closing_unresolved_ = closing.unresolved_cancel_.size();

    if (!closing.refused_.empty() || !closing.refused_cancel_.empty()) {
      report.notes_.push_back(
        "a guard refused " + std::to_string(report.closing_refused_) +
        " closing instruction(s); the position is still held"
      );
    }
    if (!closing.rejected_.empty()) {
      report.notes_.push_back(
        std::to_string(closing.rejected_.size()) + " closing instruction(s) were not placed; the position is still held"
      );
    }
    if (!closing.rejected_cancel_.empty()) {
      report.notes_.push_back(
        std::to_string(closing.rejected_cancel_.size()) +
        " closing cancellation(s) were refused; read the broker's order list for their state"
      );
    }
    if (report.closing_withheld_ != 0) {
      report.notes_.push_back(
        "withheld " + std::to_string(report.closing_withheld_) +
        " closing instruction(s) pending reconciliation, or until an earlier order is accounted for;"
        " read the broker's order list"
      );
    }
    if (report.closing_unconfirmed_ != 0) {
      report.notes_.push_back(
        std::to_string(report.closing_unconfirmed_) +
        " order(s) this runner sent were not yet accounted for by holdings or a listing, so the closing pass"
        " could not withdraw or size around them; read the broker's order list and holdings"
      );
    }
    if (report.closing_wait_expired_) {
      report.notes_.push_back(
        "the stop waited " +
        std::to_string(std::chrono::duration_cast<std::chrono::seconds>(report.closing_waited_).count()) +
        " s for holdings and the order list to account for this runner's orders, or for a marked"
        " instrument to be resolved, and that did not happen; the closing pass was built from what was in"
        " hand (set_closing_wait)"
      );
    }
    if (report.closing_indeterminate_ != 0) {
      report.notes_.push_back(
        std::to_string(report.closing_indeterminate_) +
        " closing instruction(s) have an unknown outcome; read the broker's order list"
      );
    }
    if (report.closing_unavailable_ != 0) {
      report.notes_.push_back(
        "local machinery could not send " + std::to_string(report.closing_unavailable_) +
        " closing instruction(s); no broker was asked and the position is still held"
      );
    }
    if (report.stop_handler_refused_ != 0) {
      report.notes_.push_back(
        "the strategy's on_stop asked for " + std::to_string(report.stop_handler_refused_) +
        " instruction(s) during the stop; none were sent, because an operator's stop is not a"
        " moment for a strategy to trade"
      );
    }
    if (report.closing_contended_ != 0) {
      report.notes_.push_back(
        report.closing_source_unverified_ ?
          "no closing order was sent for " + std::to_string(report.closing_contended_) +
            " position(s), because an order this loop cannot see could close them too; they are"
            " still held and the withdrawals above are all that went" :
          std::to_string(report.closing_contended_) +
            " position(s) were closed only for the part no working order was already selling or"
            " buying; if those withdrawals succeed, part of the position is still held"
      );
    }
    if (report.closing_unsizable_ != 0) {
      report.notes_.push_back(
        "no closing order could be sized for " + std::to_string(report.closing_unsizable_) +
        " position(s): the holdings quantities would not add up or fit, or could not be combined"
        " with what is already working on the closing side; nothing was sent for them and they are"
        " still held"
      );
    }
    if (report.closing_source_unverified_) {
      report.notes_.push_back(
        std::string("the stop could not verify what was outstanding: ") + unverified_source_reason() +
        "; orders or positions a previous process left may remain"
      );
    }
    if (report.closing_unresolved_ != 0) {
      report.notes_.push_back(
        std::to_string(report.closing_unresolved_) +
        " closing cancellation(s) named an order the portfolio does not hold; read the broker's"
        " order list"
      );
    }
  }

  /**
   * @brief Takes `gate`'s hold on the guard and releases the one this loop took before it; a hold the loop does not own
   *   is left alone.
   */
  void hold(std::optional<strategy::HaltReason> gate) {
    if (gate && !owns(*gate)) {
      gate.reset();
    }
    if (held_ == gate) {
      return;
    }
    if (held_) {
      runner_->guard().resume(*held_);
    }
    if (gate) {
      runner_->guard().halt(*gate);
    }
    held_ = gate;
  }

  /**
   * @brief Returns what is missing from the working-order listing, as a note bit and the note, or nothing when it is in
   *   hand.
   */
  std::optional<std::pair<unsigned, std::string>> listing_missing(std::chrono::system_clock::time_point at) const {
    if constexpr (!source_provides_working_orders<Source>::value) {
      (void)at;
      return std::make_pair(
        1u,
        std::string(
          "this runner keeps the orders it sends until a working-order listing or holdings account for "
          "them, and the source publishes no listing: placing holds (declare provides_working_orders and "
          "poll the listing)"
        )
      );
    } else {
      if (!schedule_.working_orders_) {
        return std::make_pair(
          2u,
          std::string(
            "no working-order cadence: this runner keeps the orders it sends until a working-order "
            "listing or holdings account for them, so placing holds until PollSchedule::working_orders_ "
            "is set"
          )
        );
      }
      if (maximum_portfolio_age_ && working_orders_at_ && at - *working_orders_at_ > *maximum_portfolio_age_) {
        return std::make_pair(
          4u,
          std::string(
            "working-order listing older than the portfolio age policy: poll working orders "
            "(PollSchedule::working_orders_) more often than that age, by at least a tick; placing "
            "holds until it is read"
          )
        );
      }
      return std::nullopt;
    }
  }

  /** @brief Returns the oldest unaccounted order sent longer than the limit before `at`; none with the limit off. */
  std::optional<Obligation> owed_longer_than_limit(std::chrono::system_clock::time_point at) const {
    std::optional<Obligation> oldest;
    if (owed_order_limit_ <= std::chrono::nanoseconds::zero()) {
      return oldest;
    }
    for (auto& owed : runner_->obligations()) {
      if (!obligation_is_unaccounted(owed.state_)) {
        continue;
      }
      if (at - owed.sent_at_ > owed_order_limit_ && (!oldest || owed.sent_at_ < oldest->sent_at_)) {
        oldest = std::move(owed);
      }
    }
    return oldest;
  }

  /** @brief Whether an unaccounted order is past the limit as of `now`. */
  bool owed_past_limit(std::chrono::system_clock::time_point now) const {
    return owed_longer_than_limit(now).has_value();
  }

  /**
   * @brief Returns the order the run stops for: one past the limit as of the last successful order-list read. Measured
   *   to that read and not to now, so that a sweep can name the order first.
   */
  std::optional<Obligation> owed_too_long() const {
    if (!order_list_read_ || !order_list_at_) {
      return std::nullopt;
    }
    return owed_longer_than_limit(*order_list_at_);
  }

  /** @brief Returns the note for a run the loop stopped for `owed`. */
  static std::string owed_stop_note(const Obligation& owed) {
    return "stopped placing: the " + std::string(owed.side_ == OrderSide::BUY ? "buy" : "sell") + " of " +
      owed.quantity_.str() + " " + owed.instrument_.symbol_ + " sent " + format_iso8601_utc(owed.sent_at_) +
      " (journal id " + owed.journal_id_ + ") is still owed, and " +
      (owed.state_ == ObligationState::OPERATOR ? "is held for an operator" : "no sweep has found its order") +
      ". Nothing was cancelled or closed. Read the broker's order list and holdings for it, then account for "
      "it with Runner::release_obligations; until then every start stops here again";
  }

  /** @brief Returns whether a stop that closes should read again before its pass is built. */
  bool closing_should_wait(StopIntent intent, LoopReport& report) {
    if (!stop_intent_closes(intent) || closing_wait_ <= std::chrono::nanoseconds::zero()) {
      return false;
    }
    // Without a listing no read can verify the pass.
    if constexpr (!source_provides_working_orders<Source>::value) {
      return false;
    }
    // Under a person's hold or the runner's own, the pass can send nothing whatever the reads show.
    if (
      runner_->guard().halted(strategy::HaltReason::OPERATOR) ||
      runner_->guard().halted(strategy::HaltReason::LOCAL_FAILURE)
    ) {
      return false;
    }
    const auto monotonic = clock_.monotonic_now();
    report.closing_waited_ = std::chrono::duration_cast<std::chrono::nanoseconds>(monotonic - closing_->began_);
    // As the pass does before it counts: an order holdings now show is no longer owed.
    runner_->refresh_unconfirmed();
    closing_->reads_wanted_ = closing_needs_evidence(clock_.now());
    if (!closing_->reads_wanted_) {
      return false;
    }
    if (monotonic >= closing_->deadline_) {
      report.closing_wait_expired_ = true;
      closing_->reads_wanted_ = false;
      return false;
    }
    return true;
  }

  /** @brief Whether a further read could change what the closing pass would do. */
  bool closing_needs_evidence(std::chrono::system_clock::time_point at) const {
    if (!closing_source_verified(at) || runner_->obligations_awaiting_account() != 0) {
      return true;
    }
    // Held by the instrument's net, as the pass sizes it; rows that cannot be netted count as held.
    const auto& portfolio = runner_->context().portfolio();
    for (const auto& position : portfolio.positions_) {
      const auto net = portfolio.net_quantity_of(position.instrument_);
      if (
        (!net || net->coefficient() != 0) && runner_->ledger().requires_reconcile(position.instrument_) &&
        !obligation_needs_operator(runner_->obligation_state(position.instrument_))
      ) {
        return true;
      }
    }
    return false;
  }

  /** @brief Whether a closing wait may read `kind` (working orders or holdings) now. */
  bool closing_read_due(PollKind kind) const {
    if (!closing_ || !closing_->reads_wanted_) {
      return false;
    }
    return !asked_within_floor(kind);
  }

  /** @brief Whether `kind`'s endpoint (working orders or holdings) was last asked less than `closing_reread_` ago. */
  bool asked_within_floor(PollKind kind) const {
    const auto& asked = kind == PollKind::WORKING_ORDERS ? working_asked_at_ : holdings_asked_at_;
    return asked && clock_.monotonic_now() - *asked < closing_reread_;
  }

  /**
   * @brief Returns how long a waiting stop sleeps: until its next read, its limit, another kind's poll, or the tick.
   *   Leaves out the ordinary due times of the two closing reads: an overdue one would spin the loop.
   */
  std::chrono::nanoseconds closing_until_next() const {
    auto wait = schedule_.tick_;
    const auto wall = clock_.now();
    for (const auto kind : all_poll_kinds) {
      const auto& due = next_due_[static_cast<int>(kind)];
      if (!due || kind == PollKind::WORKING_ORDERS || kind == PollKind::HOLDINGS) {
        continue;
      }
      wait = std::min(wait, std::chrono::duration_cast<std::chrono::nanoseconds>(*due - wall));
    }
    const auto monotonic = clock_.monotonic_now();
    const auto until = [&](std::chrono::steady_clock::time_point when) {
      return std::chrono::duration_cast<std::chrono::nanoseconds>(when - monotonic);
    };
    wait = std::min(wait, until(closing_->deadline_));
    for (const auto* asked : {&working_asked_at_, &holdings_asked_at_}) {
      wait = std::min(wait, *asked ? until(**asked + closing_reread_) : std::chrono::nanoseconds::zero());
    }
    return wait > std::chrono::nanoseconds::zero() ? wait : std::chrono::nanoseconds::zero();
  }

  /**
   * @brief Returns whether the listing and the holdings are current enough to build a closing pass from. The holdings
   *   must be no older than the listing.
   */
  bool closing_source_verified(std::chrono::system_clock::time_point at) const {
    if (!order_list_read_) {
      return false;
    }
    // Not `as_of_`: a holdings read refreshes that stamp and keeps the old working orders.
    if (!working_orders_at_) {
      return false;
    }
    // An order sent after that read is not in it. An indeterminate send counts, since the order may exist.
    if (runner_->placements_at_broker() != placements_at_working_read_) {
      return false;
    }
    if (maximum_portfolio_age_ && at - *working_orders_at_ > *maximum_portfolio_age_) {
      return false;
    }
    const auto as_of = runner_->context().portfolio().as_of_;
    if (as_of == std::chrono::system_clock::time_point{}) {
      return false;
    }
    // Both stamps are local arrival times of the replies, which `working_orders_at_` is not.
    if (runner_->context().portfolio().listing_newer_than_holdings()) {
      return false;
    }
    return !maximum_portfolio_age_ || at - as_of <= *maximum_portfolio_age_;
  }

  /** @brief Records a working-order read at `at`; does nothing when the source does not publish working orders. */
  void note_working_orders_read(std::chrono::system_clock::time_point at, std::size_t placements_before_poll) {
    if constexpr (source_provides_working_orders<Source>::value) {
      working_orders_at_ = at;
      order_list_at_ = at;
      // The caller's count, taken before the poll: an order sent during it is not in the listing.
      placements_at_working_read_ = placements_before_poll;
    } else {
      (void)at;
      (void)placements_before_poll;
    }
  }

  /** @brief Returns which half of the closing source is missing, for the operator's note. */
  std::string unverified_source_reason() const {
    if constexpr (!source_provides_working_orders<Source>::value) {
      return "this source does not publish the broker's outstanding orders";
    }
    if (!order_list_read_ || !working_orders_at_) {
      return "the broker's order list has not been read";
    }
    if (runner_->placements_at_broker() != placements_at_working_read_) {
      return "an order was sent after the working orders were last read";
    }
    if (runner_->context().portfolio().as_of_ == std::chrono::system_clock::time_point{}) {
      return "no holdings snapshot has arrived";
    }
    if (runner_->context().portfolio().listing_newer_than_holdings()) {
      return "the holdings were read before the working orders, so a fill between them is in neither";
    }
    if (maximum_portfolio_age_ && clock_.now() - *working_orders_at_ > *maximum_portfolio_age_) {
      return "the working orders were read longer ago than the configured maximum";
    }
    return "the holdings snapshot is older than the configured maximum";
  }

  /** @brief Calls the data poll and feeds each record it returns, known at `at`. */
  PollOutcome poll_data(std::chrono::system_clock::time_point at) {
    if constexpr (Runner::takes_records) {
      auto records = data_poll_(at);
      if (!records) {
        return PollOutcome::FAILED;
      }
      if (records->empty()) {
        return PollOutcome::UNCHANGED;
      }
      for (auto& record : *records) {
        runner_->feed(strategy::DataEvent<typename Runner::DataRecord>{at, std::move(record)});
      }
      return PollOutcome::UPDATED;
    } else {
      static_cast<void>(at);
      return PollOutcome::FAILED;
    }
  }

  /** @brief Returns whether `kind` is due at `at`. */
  bool is_due(PollKind kind, std::chrono::system_clock::time_point at) const {
    // A waiting stop reads the two closing kinds on its own floor, whatever their cadence.
    if (closing_ && closing_->reads_wanted_ && (kind == PollKind::WORKING_ORDERS || kind == PollKind::HOLDINGS)) {
      return closing_read_due(kind);
    }
    const auto interval = schedule_.interval_for(kind);
    if (!interval || (kind == PollKind::DATA && !data_poll_)) {
      return false;
    }
    const auto& due = next_due_[static_cast<int>(kind)];
    return !due || at >= *due;
  }

  /** @brief Records when `kind` is next due. */
  void schedule_next(PollKind kind, std::chrono::system_clock::time_point at) {
    const auto interval = schedule_.interval_for(kind);
    if (!interval) {
      return;
    }
    next_due_[static_cast<int>(kind)] = at + std::chrono::duration_cast<std::chrono::system_clock::duration>(*interval);
  }

  /**
   * @brief Returns how long to wait before the next iteration: until the soonest due poll, at most a tick, never
   *   negative.
   */
  std::chrono::nanoseconds until_next(std::chrono::system_clock::time_point at) const {
    auto wait = schedule_.tick_;
    for (const auto kind : all_poll_kinds) {
      const auto& due = next_due_[static_cast<int>(kind)];
      if (!due) {
        continue;
      }
      const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(*due - at);
      if (remaining < wait) {
        wait = remaining;
      }
    }
    return wait > std::chrono::nanoseconds::zero() ? wait : std::chrono::nanoseconds::zero();
  }

  /** @brief Turns the trigger off after a failed or refused account read, and on once an iteration read both kinds. */
  template <typename S = Source>
  void note_account_reads(const IterationReport& iteration) {
    int read = 0;
    for (const auto& poll : iteration.polls_) {
      if (poll.first != PollKind::WORKING_ORDERS && poll.first != PollKind::HOLDINGS) {
        continue;
      }
      if (poll.second == PollOutcome::FAILED || poll.second == PollOutcome::RATE_LIMITED) {
        this->trigger_on_ = false;
        this->trigger_due_.reset();
        return;
      }
      ++read;
    }
    if (read == 2) {
      this->trigger_on_ = true;
      if (this->trigger_due_ && *this->trigger_due_ <= this->step_began_) {
        this->trigger_due_.reset();
      }
    }
  }

  /**
   * @brief Waits `wait` in slices, returning at once at a stop. A notice from the source triggers an account read, at
   *   least the source's settle time after the last one.
   */
  template <typename S = Source>
  void wait_with_trigger(StopSource& stop, LoopReport& report, std::chrono::nanoseconds wait) {
    using Steady = std::chrono::steady_clock;
    const auto wake = clock_.monotonic_now() + std::chrono::duration_cast<Steady::duration>(wait);
    const auto settle = std::chrono::duration_cast<Steady::duration>(source_->order_notice_settle());
    for (;;) {
      const auto now = clock_.monotonic_now();
      if (this->trigger_on_ && !this->trigger_due_ && source_->take_order_notices()) {
        this->trigger_due_ = now + settle;
      }
      if (stop.requested()) {
        return;
      }
      auto until = wake;
      if (this->trigger_on_ && this->trigger_due_) {
        auto due = *this->trigger_due_;
        for (const auto* asked : {&working_asked_at_, &holdings_asked_at_}) {
          if (*asked && **asked + settle > due) {
            due = **asked + settle;
          }
        }
        if (now >= due) {
          // A stream that gave up after the read was armed is heard no more.
          if (source_->order_stream_given_up()) {
            this->trigger_on_ = false;
            this->trigger_due_.reset();
            continue;
          }
          const auto at = clock_.now();
          if (now >= wake && is_due(PollKind::WORKING_ORDERS, at) && is_due(PollKind::HOLDINGS, at)) {
            return;
          }
          this->trigger_due_.reset();
          read_after_notice(stop, report);
          continue;
        }
        until = std::min(until, due);
      }
      if (now >= wake) {
        return;
      }
      clock_.wait_for(std::min<std::chrono::nanoseconds>(until - now, trigger_slice_));
    }
  }

  /** @brief Reads the listing, then holdings, after a notice; a failed or refused read turns the trigger off. */
  template <typename S = Source>
  void read_after_notice(StopSource& stop, LoopReport& report) {
    check_control_file(stop, report);
    IterationReport iteration;
    iteration.at_ = clock_.now();
    runner_->set_observed_at(iteration.at_);
    for (const auto kind : {PollKind::WORKING_ORDERS, PollKind::HOLDINGS}) {
      install_phase(iteration);
      hold(gate_for(stop, iteration.at_, report, /*may_read=*/false));
      if (stop.requested()) {
        break;
      }
      const auto watch = watch_phase(iteration);
      const auto placements_before_poll = runner_->placements_at_broker();
      const auto outcome = source_->poll(kind, *runner_);
      (kind == PollKind::WORKING_ORDERS ? working_asked_at_ : holdings_asked_at_) = clock_.monotonic_now();
      note_revised_phase(std::string(poll_kind_name(kind)) + " poll", watch, report);
      if (outcome == PollOutcome::FAILED || outcome == PollOutcome::RATE_LIMITED) {
        this->trigger_on_ = false;
        break;
      }
      if (kind == PollKind::WORKING_ORDERS) {
        note_working_orders_read(iteration.at_, placements_before_poll);
      }
    }
    install_phase(iteration);
    hold(gate_for(stop, iteration.at_, report, /*may_read=*/false));
  }

  Runner* runner_;
  Source* source_;
  /** @brief The data poll, if installed. */
  std::function<std::optional<std::vector<typename Runner::DataRecord>>(std::chrono::system_clock::time_point)>
    data_poll_;
  PollSchedule schedule_;
  Clock clock_;
  FileStopChannel control_;
  FailurePolicy failure_policy_;
  strategy::SessionWindow session_window_{strategy::SessionWindow::krx()};
  /** @brief The phase most recently announced; the phase in force may differ. */
  strategy::MarketPhase announced_{strategy::MarketPhase::UNKNOWN};
  /** @brief The session the last `install_phase` sampled, under the intraday policy. */
  std::optional<strategy::MarketSession> announced_session_;
  /** @brief Whether this loop has ever known the phase, across every `run`. */
  bool phase_ever_known_{false};
  std::optional<std::chrono::nanoseconds> maximum_portfolio_age_;
  /** @brief How long a stop that closes may wait for its reads. */
  std::chrono::nanoseconds closing_wait_{std::chrono::seconds(30)};
  std::chrono::nanoseconds owed_order_limit_{std::chrono::minutes(10)};
  /** @brief How long a closing wait leaves an endpoint before asking it again. */
  static constexpr std::chrono::seconds closing_reread_{5};
  /** @brief A stop in progress: when it began, when its wait ends, and whether it wants the two closing reads. */
  struct ClosingWait {
    std::chrono::steady_clock::time_point began_{};
    std::chrono::steady_clock::time_point deadline_{};
    bool reads_wanted_{false};
  };
  std::optional<ClosingWait> closing_;
  /** @brief When the working-order endpoint was last asked, by any read. */
  std::optional<std::chrono::steady_clock::time_point> working_asked_at_;
  std::optional<std::chrono::steady_clock::time_point> holdings_asked_at_;
  static constexpr std::chrono::milliseconds trigger_slice_{250};
  /** @brief Whether the missing-band-policy note has been said. */
  bool said_no_band_age_policy_{false};
  /** @brief Whether the operator accepted a snapshot of any age. */
  bool allow_unbounded_portfolio_age_{false};
  /** @brief Whether the operator allowed the run to act with no snapshot. */
  bool allow_absent_portfolio_{false};
  /** @brief Whether the missing-age-policy note has been said. */
  bool said_no_age_policy_{false};
  /** @brief Which of `listing_missing`'s notes have been said. */
  unsigned said_listing_{0};
  /** @brief Which of the no-buying-power notes have been said. */
  unsigned said_buying_power_{0};
  /** @brief The runner's discarded-history count when this run began. */
  std::size_t warmup_discarded_at_start_{0};
  /** @brief The runner's dropped-kept-intent count when this run began. */
  std::size_t kept_dropped_at_start_{0};
  std::optional<std::chrono::nanoseconds> maximum_buying_power_age_;
  std::optional<std::chrono::system_clock::time_point> next_due_[poll_kind_count];
  std::size_t consecutive_failures_[poll_kind_count] = {};
  bool order_list_read_{false};
  /** @brief Returns whether `reason` is a condition this loop computes, and may therefore hold. */
  static constexpr bool owns(strategy::HaltReason reason) noexcept {
    switch (reason) {
      // A person's hold and a local failure are released by their owners, never by the loop.
      case strategy::HaltReason::OPERATOR:
      case strategy::HaltReason::LOCAL_FAILURE:
        return false;
      case strategy::HaltReason::STOPPING:
      case strategy::HaltReason::ORDER_LIST_UNREAD:
      case strategy::HaltReason::PORTFOLIO_ABSENT:
      case strategy::HaltReason::PORTFOLIO_STALE:
      case strategy::HaltReason::BUYING_POWER_UNREAD:
      case strategy::HaltReason::POLL_FAILING:
        return true;
    }
    return false;
  }

  /** @brief When the working orders were last read. */
  std::optional<std::chrono::system_clock::time_point> working_orders_at_;
  /**
   * @brief The instant of the iteration that last read the broker's order list: the listing, or the startup read of a
   *   source without one.
   */
  std::optional<std::chrono::system_clock::time_point> order_list_at_;
  /** @brief `Runner::placements_at_broker()` before the last working-order read. */
  std::size_t placements_at_working_read_{0};

  /** @brief The hold this loop owns, the only one it releases. */
  std::optional<strategy::HaltReason> held_;
  IterationReport last_;
};

} // namespace runner
} // namespace algotradelib
