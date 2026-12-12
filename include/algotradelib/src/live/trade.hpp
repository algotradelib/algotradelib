#pragma once

#include "./bind.hpp"
#include "./session_source.hpp"

#include "../core/instrument.hpp"
#include "../core/market_data.hpp"
#include "../core/types.hpp"
#include "../runner/clock.hpp"
#include "../runner/journal.hpp"
#include "../runner/loop.hpp"
#include "../runner/reconcile_orders.hpp"
#include "../runner/run_ledger.hpp"
#include "../runner/stop.hpp"
#include "../strategy/risk.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace algotradelib {
namespace live {

/**
 * @file
 * @brief One live run from its journal to its last read: the steps (`LiveRun`), and `trade`, which takes them in
 *   order.
 */

/** @brief The settings of a live run (`LiveRun`, `trade`). */
struct RunSettings {
  /** @brief The instruments traded; each needs its reference data before the loop runs. */
  std::vector<InstrumentId> universe_;
  /** @brief The limits the guard enforces. */
  strategy::RiskLimits limits_;
  /** @brief How often each kind is polled. */
  runner::PollSchedule schedule_;
  /** @brief The bars' interval; an intraday one turns the runner's intraday policy on (`Runner::set_intraday_live`). */
  BarInterval interval_{BarInterval::ONE_DAY};
  /** @brief How many bars each bar read asks for: the first read is the history. */
  int bar_count_{1};
  /** @brief How old holdings and the order listing may be when a decision is made. */
  std::chrono::nanoseconds maximum_portfolio_age_{std::chrono::seconds(30)};
  /** @brief How old a price band may be and still be applied; none: no band is applied. */
  std::optional<std::chrono::nanoseconds> maximum_price_limits_age_;
  /** @brief How long a closing stop may wait before its pass (`PollingLoop::set_closing_wait`). */
  std::chrono::nanoseconds closing_wait_{std::chrono::seconds(60)};
  /** @brief How long an order may stay owed unaccounted for (`PollingLoop::set_owed_order_limit`). */
  std::chrono::nanoseconds owed_order_limit_{std::chrono::minutes(10)};
  /** @brief The market's session window (`PollingLoop::set_session_window`). */
  strategy::SessionWindow window_{strategy::SessionWindow::krx()};
  /** @brief The calendar's country. */
  Country country_{Country::KR};
  /** @brief The account's currency: the one buying power is read in and every instrument must trade in. */
  Currency currency_{Currency::krw()};
  /** @brief With `RiskLimits::run_budget_`, how the run is opened from the journal; none: a new run. */
  std::optional<runner::RunOpening> opening_;
  /** @brief The venue an order is sent to (`SessionExecutor::default_route`). */
  Venue default_route_{Venue::UNSPECIFIED};
  /** @brief How many times `LiveRun::confirm` reads the broker before it gives up. */
  int final_rounds_{10};
  /** @brief The wait before each of those reads. */
  std::chrono::nanoseconds final_step_{std::chrono::minutes(1)};
};

/** @brief How a live run ended. */
enum class RunEnd {
  /** @brief The loop ended, every closing instruction was taken, nothing is owed and nothing rests. */
  CLEAN,
  /** @brief The strategy defines `on_fill`, which a live runner never calls; nothing was started. */
  ON_FILL_UNSUPPORTED,
  /**
   * @brief The budget's run was not opened for a reason an operator settles (`RunRefusal::NO_RUN`, `CURRENCY` or
   *   `TRANSFER`); nothing was started.
   */
  RUN_REFUSED,
  /** @brief Recovery halted the runner; nothing was started. */
  RECOVERY_HALTED,
  /** @brief An instrument's reference data could not be read, or is in another currency; nothing was started. */
  REFERENCE_UNREADABLE,
  /**
   * @brief Local machinery failed during the run (usually a journal write) and the runner halted itself: what it was
   *   sending then is unknown.
   */
  LOCAL_FAILURE,
  /** @brief The loop gave up after repeated poll failures. */
  LOOP_ABANDONED,
  /** @brief A stop that closes did not get every closing instruction out (`closing_complete_beside`). */
  CLOSING_INCOMPLETE,
  /** @brief The loop stopped placing by itself: an order stayed owed too long (`LoopReport::owed_stop_`). */
  OWED_ORDER,
  /** @brief The final reads could not show that nothing is owed and nothing rests. */
  OWED_AT_END,
};

/** @brief How a live run ended, and what it left to report. */
struct RunResult {
  /** @brief The ending. */
  RunEnd end_{RunEnd::CLEAN};
  /** @brief The loop's report, when the loop ran. */
  std::optional<runner::LoopReport> report_;
  /** @brief What went wrong, for the operator; empty when `report_` says it all. */
  std::string detail_;
  /** @brief How many times `LiveRun::confirm` waited and read the broker. */
  int final_rounds_{0};
  /** @brief With `RunEnd::RUN_REFUSED`, why. */
  runner::RunRefusal run_refusal_{runner::RunRefusal::NONE};
};

/**
 * @brief Tests whether a closing pass got everything out but the cancellations of another owner's orders.
 * @param report The loop's report.
 * @param others How many of the orders whose cancellation was rejected are another owner's; taken off
 *   `LoopReport::closing_rejected_`, and ignored when there are more of them than rejections.
 * @return `LoopReport::closing_complete()` without those rejections.
 */
inline bool closing_complete_beside(const runner::LoopReport& report, std::size_t others) {
  if (others == 0 || others > report.closing_rejected_) {
    return report.closing_complete();
  }
  auto counted = report;
  counted.closing_rejected_ -= others;
  return counted.closing_complete();
}

/**
 * @brief The steps of one live run, for a program that does something of its own between them; `trade` takes them in
 *   order for one that does not.
 *
 * ```cpp
 * live::LiveRun run(session, market_data, journal, MyStrategy{}, settings, clock);
 * if (!run.recover()) {
 *   return run.take_result();
 * }
 * // run.set_reference(instrument, data) for every instrument of the universe
 * auto source = run.source();
 * auto loop = run.loop(source);
 * run.run(loop, stop);
 * if (!run.ending()) {
 *   return run.take_result();
 * }
 * run.close();
 * run.confirm(source, nothing_rests);
 * run.final_ending(nothing_rests);
 * return run.take_result();
 * ```
 *
 * A step returning `false` has ended the run: take the result. A step taken out of its order, or after the run ended,
 * throws `std::logic_error` when it is entered; `run` does so before anything is sent. The source and the loop are the
 * caller's, declared after this object and in that order, and it configures them further before `run` as it needs.
 *
 * Everything given to the constructor but the strategy is borrowed and must outlive this object. It is neither copied
 * nor moved: the source and the loop point into it.
 *
 * Exceptions from the session, the clock, the source and the strategy propagate, after which no step can be taken. After
 * one from `run` or later, what the run left at the broker is unknown.
 *
 * @tparam Strategy The strategy type.
 * @tparam Session The trading session type.
 * @tparam MarketData The market-data session type.
 * @tparam Journal The journal type.
 * @tparam Clock The clock type: `now()`, `monotonic_now()` and `wait_for(duration)`.
 */
template <typename Strategy, typename Session, typename MarketData, typename Journal, typename Clock>
class LiveRun {
public:
  /** @brief The clock the journal and the loop share. */
  using SharedClock = runner::ClockReference<Clock>;
  /** @brief The runner type. */
  using Runner = JournaledRunner<Strategy, Session, Journal, SharedClock>;

  /**
   * @brief Binds the strategy through the journal, applies the run's opening and turns the intraday policy on for
   *   intraday bars; sends nothing.
   * @param session The session orders go through.
   * @param market_data The session market data is read from; `session` itself, or one that cannot trade.
   * @param journal The run's journal, open.
   * @param strategy The strategy.
   * @param settings The settings.
   * @param clock The clock.
   * @throws std::invalid_argument As the runner's constructor and `Runner::set_run_opening`.
   */
  LiveRun(
    Session& session, MarketData& market_data, Journal& journal, Strategy strategy, const RunSettings& settings,
    Clock& clock
  )
  : session_(&session),
    market_data_(&market_data),
    journal_(&journal),
    settings_(&settings),
    clock_(clock),
    runner_(bind_journaled(
      session, journal, std::move(strategy), settings.limits_, default_series_capacity, settings.default_route_, clock_
    )) {
    // A strategy with `on_fill` is refused by `recover`, so its runner stays as bound.
    if constexpr (!Runner::on_fill_never_fires) {
      if (settings.limits_.run_budget_ && settings.opening_) {
        runner_.set_run_opening(*settings.opening_);
      }
      if (bar_interval_length(settings.interval_)) {
        runner_.set_intraday_live(true);
      }
    }
  }

  LiveRun(const LiveRun&) = delete;
  LiveRun& operator=(const LiveRun&) = delete;

  /**
   * @brief Returns the bound runner, for its figures and its strategy.
   * @return The runner.
   */
  Runner& bound_runner() noexcept {
    return runner_;
  }

  /**
   * @brief Refuses a strategy with `on_fill`, then recovers the journal into the runner (`runner::recover_runner`).
   * @return `false` if the run cannot start: `RunEnd::ON_FILL_UNSUPPORTED`, `RUN_REFUSED` or `RECOVERY_HALTED`.
   */
  bool recover() {
    enter(Stage::BOUND, "recover is the first step, taken once");
    if constexpr (Runner::on_fill_never_fires) {
      return end(RunEnd::ON_FILL_UNSUPPORTED, "the strategy defines on_fill, which a live runner never calls");
    }
    runner::recover_runner(runner_, *journal_);
    // A refusal an operator settles is told apart from a halt, which the same recovery also leaves.
    if (settings_->limits_.run_budget_) {
      using Kind = runner::RunRefusal;
      const auto& run = runner_.run_recovery();
      if (
        run && !run->opened_ &&
        (run->refusal_ == Kind::NO_RUN || run->refusal_ == Kind::CURRENCY || run->refusal_ == Kind::TRANSFER)
      ) {
        result_.run_refusal_ = run->refusal_;
        return end(RunEnd::RUN_REFUSED, run->refused_);
      }
    }
    if (const auto failure = runner_.local_failure()) {
      return end(RunEnd::RECOVERY_HALTED, *failure);
    }
    stage_ = Stage::RECOVERED;
    return true;
  }

  /**
   * @brief Gives the runner an instrument's reference data, without which no order can be priced.
   * @param instrument The instrument, as `RunSettings::universe_` names it.
   * @param data What the broker answered for it.
   * @return `false` with `RunEnd::REFERENCE_UNREADABLE` if it trades in another currency than the account's.
   */
  bool set_reference(const InstrumentId& instrument, Instrument data) {
    enter(Stage::RECOVERED, "set_reference follows recover and comes before run");
    if (!(data.currency_ == settings_->currency_)) {
      return end(
        RunEnd::REFERENCE_UNREADABLE,
        "reference data for " + instrument.symbol_ + ": in " + data.currency_.str() + ", not the account's " +
          settings_->currency_.str()
      );
    }
    runner_.context().set_instrument(std::move(data));
    referenced_.push_back(instrument);
    stage_ = Stage::RECOVERED;
    return true;
  }

  /**
   * @brief Builds the source: both sessions, the universe, the journal, the bar query, the calendar's country and the
   *   buying-power currency.
   * @return The source.
   */
  SessionSource<Session, Journal, MarketData> source() {
    SessionSource<Session, Journal, MarketData> built(*session_, *market_data_, settings_->universe_);
    configure(built);
    return built;
  }

  /**
   * @brief Builds the source with the broker's order stream.
   * @tparam Stream The stream type.
   * @param stream The stream; borrowed, and must outlive the source. Its owner stops it.
   * @return The source.
   */
  template <typename Stream>
  SessionSource<Session, Journal, MarketData, Stream> source(Stream& stream) {
    SessionSource<Session, Journal, MarketData, Stream> built(*session_, *market_data_, stream, settings_->universe_);
    configure(built);
    return built;
  }

  /**
   * @brief Builds the loop over a source, with every age, wait and limit of the settings and the session window.
   * @tparam Source The source type.
   * @param source The source; borrowed, and must outlive the loop.
   * @return The loop.
   */
  template <typename Source>
  runner::PollingLoop<Runner, Source, SharedClock> loop(Source& source) {
    runner::PollingLoop<Runner, Source, SharedClock> built(runner_, source, settings_->schedule_, clock_);
    built.set_maximum_portfolio_age(settings_->maximum_portfolio_age_);
    built.set_maximum_price_limits_age(settings_->maximum_price_limits_age_);
    built.set_closing_wait(settings_->closing_wait_);
    built.set_owed_order_limit(settings_->owed_order_limit_);
    built.set_session_window(settings_->window_);
    return built;
  }

  /**
   * @brief Runs the loop until a stop or until it gives up. **This places orders.**
   * @tparam Loop The loop type.
   * @param loop The loop, from `loop`.
   * @param stop The stop source the loop reads.
   * @return The loop's report, valid until `take_result`.
   * @throws std::logic_error before anything is sent, without `recover` or the reference data of every instrument.
   */
  template <typename Loop>
  const runner::LoopReport& run(Loop& loop, runner::StopSource& stop) {
    enter(Stage::RECOVERED, "run follows recover, once");
    for (const auto& instrument : settings_->universe_) {
      if (std::find(referenced_.begin(), referenced_.end(), instrument) == referenced_.end()) {
        throw std::logic_error("a live run's loop needs set_reference for " + instrument.symbol_ + " first");
      }
    }
    result_.report_ = loop.run(stop, 0);
    stage_ = Stage::RAN;
    return *result_.report_;
  }

  /**
   * @brief Reads how the loop ended: a local failure, then an abandoned loop, an incomplete closing pass and an order
   *   owed too long.
   * @param others How many of the orders whose closing cancellation was rejected are another owner's, not this run's
   *   (`closing_complete_beside`).
   * @return `false` with `RunEnd::LOCAL_FAILURE`, `LOOP_ABANDONED`, `CLOSING_INCOMPLETE` or `OWED_ORDER`.
   */
  bool ending(std::size_t others = 0) {
    enter(Stage::RAN, "ending follows run");
    const auto& report = *result_.report_;
    // A failed journal write is the most urgent: what the runner was sending is unknown.
    if (const auto failure = runner_.local_failure()) {
      return end(RunEnd::LOCAL_FAILURE, *failure);
    }
    if (report.abandoned_) {
      return end(RunEnd::LOOP_ABANDONED);
    }
    const bool closing = report.stopped_by_ && runner::stop_intent_closes(*report.stopped_by_);
    if (closing && !closing_complete_beside(report, others)) {
      return end(RunEnd::CLOSING_INCOMPLETE);
    }
    if (report.owed_stop_) {
      return end(RunEnd::OWED_ORDER);
    }
    stage_ = Stage::ENDED;
    return true;
  }

  /**
   * @brief Calls the session's `close()`, if it has one: it must refuse every later placement and keep answering reads,
   *   which `confirm` makes.
   */
  void close() {
    enter(Stage::ENDED, "close follows ending");
    if constexpr (has_close<Session>::value) {
      session_->close();
    }
    stage_ = Stage::CLOSED;
  }

  /**
   * @brief Reads the broker until the runner owes nothing and nothing rests, since a closing pass sends its
   *   cancellations and confirms nothing.
   *
   * It checks first, then at most `RunSettings::final_rounds_` times waits, reads holdings and the order list, and
   * checks again. It ends early on a local failure.
   *
   * After a `QUIESCE`, which leaves orders resting, the rounds wait for each of them to end.
   *
   * @tparam Source The source type.
   * @tparam Rests A callable returning `bool`.
   * @param source The source the loop ran on.
   * @param nothing_rests Whether no order of the run rests at the broker, by a read of its own made at the call: `false`
   *   when that read fails. Called once a check, only while the runner owes nothing.
   * @return How many rounds it took.
   */
  template <typename Source, typename Rests>
  int confirm(Source& source, Rests&& nothing_rests) {
    enter(Stage::CLOSED, "confirm follows close");
    const auto settled_now = [&]() {
      rests_clear_.reset();
      if (!runner_.obligations().empty() || runner_.local_failure()) {
        return false;
      }
      rests_clear_ = nothing_rests();
      return *rests_clear_;
    };
    settled_ = settled_now();
    while (!settled_ && result_.final_rounds_ < settings_->final_rounds_ && !runner_.local_failure()) {
      ++result_.final_rounds_;
      clock_.wait_for(settings_->final_step_);
      (void)source.poll(runner::PollKind::HOLDINGS, runner_);
      (void)source.poll(runner::PollKind::WORKING_ORDERS, runner_);
      settled_ = settled_now();
    }
    stage_ = Stage::CONFIRMED;
    return result_.final_rounds_;
  }

  /**
   * @brief Reads how the run ended after `confirm`: a local failure, then what is still owed or resting.
   * @tparam Rests A callable returning `bool`.
   * @param nothing_rests As for `confirm`; called once, only when its last check did not.
   * @return `true` with `RunEnd::CLEAN`; `false` with `RunEnd::LOCAL_FAILURE` or `OWED_AT_END`.
   */
  template <typename Rests>
  bool final_ending(Rests&& nothing_rests) {
    enter(Stage::CONFIRMED, "final_ending follows confirm");
    if (const auto failure = runner_.local_failure()) {
      return end(RunEnd::LOCAL_FAILURE, *failure);
    }
    if (!settled_) {
      const bool clear = rests_clear_ ? *rests_clear_ : nothing_rests();
      return end(
        RunEnd::OWED_AT_END,
        std::to_string(runner_.obligations().size()) + " order(s) owed, " +
          (clear ? "none resting" : "one of the run's may still rest, listed or unseen") + " after " +
          std::to_string(result_.final_rounds_) + " finalization round(s)"
      );
    }
    return true;
  }

  /**
   * @brief Moves out how the run ended: after a step returned `false`, or after `final_ending`.
   * @return The result.
   */
  RunResult take_result() {
    return std::move(result_);
  }

private:
  // The last step completed; `OVER` while a step runs, and for good once one ended the run or threw.
  enum class Stage { BOUND, RECOVERED, RAN, ENDED, CLOSED, CONFIRMED, OVER };

  template <typename S, typename = void>
  struct has_close : std::false_type {};
  template <typename S>
  struct has_close<S, std::void_t<decltype(std::declval<S&>().close())>> : std::true_type {};

  void enter(Stage after, const char* order) {
    if (stage_ != after) {
      throw std::logic_error(std::string("a live run's step out of order: ") + order);
    }
    stage_ = Stage::OVER;
  }

  bool end(RunEnd how, std::string detail = {}) {
    result_.end_ = how;
    result_.detail_ = std::move(detail);
    return false;
  }

  // The journal resolves recovered instruments; the currency lets the guard read buying power.
  template <typename Source>
  void configure(Source& source) {
    source.set_journal(*journal_);
    source.set_bar_query(settings_->interval_, settings_->bar_count_);
    source.set_calendar_country(settings_->country_);
    source.set_buying_power_currencies({settings_->currency_});
  }

  Session* session_;
  MarketData* market_data_;
  Journal* journal_;
  const RunSettings* settings_;
  SharedClock clock_;
  Runner runner_;
  RunResult result_;
  std::vector<InstrumentId> referenced_;
  std::optional<bool> rests_clear_;
  bool settled_{false};
  Stage stage_{Stage::BOUND};
};

/**
 * @brief Trades a strategy through a session from its journal until a stop, then reads the broker until every order it
 *   sent is accounted for. **This places orders.**
 *
 * It recovers the journal, reads each instrument's reference data once, runs the loop without an iteration limit, closes
 * the session if it has `close()`, and makes the final reads; see `LiveRun` for each step and for what propagates.
 * After a `QUIESCE`, which leaves orders resting, the final reads wait for every order to end.
 * It installs no data poll, so a strategy's `on_data` is never called (`PollingLoop::set_data_poll`).
 *
 * @tparam Strategy The strategy type.
 * @tparam Session The trading session type.
 * @tparam MarketData The market-data session type.
 * @tparam Journal The journal type.
 * @tparam Clock The clock type.
 * @tparam Rests A callable returning `bool`.
 * @param session The session orders go through.
 * @param market_data The session market data is read from; `session` itself, or one that cannot trade.
 * @param journal The run's journal, open.
 * @param strategy The strategy.
 * @param settings The settings.
 * @param stop The stop source the loop reads.
 * @param clock The clock, shared by the journal and the loop.
 * @param nothing_rests Whether no order of the run rests at the broker (`LiveRun::confirm`).
 * @return How it ended.
 */
template <typename Strategy, typename Session, typename MarketData, typename Journal, typename Clock, typename Rests>
RunResult trade(
  Session& session, MarketData& market_data, Journal& journal, Strategy strategy, const RunSettings& settings,
  runner::StopSource& stop, Clock clock, Rests&& nothing_rests
) {
  LiveRun<Strategy, Session, MarketData, Journal, Clock> run(
    session, market_data, journal, std::move(strategy), settings, clock
  );
  if (!run.recover()) {
    return run.take_result();
  }
  for (const auto& instrument : settings.universe_) {
    auto reference = market_data.instrument(instrument);
    if (!reference) {
      RunResult unread;
      unread.end_ = RunEnd::REFERENCE_UNREADABLE;
      unread.detail_ = "reference data for " + instrument.symbol_ + ": " + reference.error().message_;
      return unread;
    }
    if (!run.set_reference(instrument, std::move(reference.value()))) {
      return run.take_result();
    }
  }
  auto source = run.source();
  auto loop = run.loop(source);
  run.run(loop, stop);
  if (!run.ending()) {
    return run.take_result();
  }
  run.close();
  run.confirm(source, nothing_rests);
  run.final_ending(nothing_rests);
  return run.take_result();
}

} // namespace live
} // namespace algotradelib
