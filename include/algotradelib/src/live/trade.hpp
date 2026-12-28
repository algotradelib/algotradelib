#pragma once

#include "./bind.hpp"
#include "./session_source.hpp"
#include "./traded_today.hpp"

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
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace algotradelib {
namespace live {

/**
 * @file
 * @brief One live run: its steps (`LiveRun`), and `trade`, which takes them in order.
 */

/**
 * @brief Whether a live run trades bars of an interval.
 *
 * Only the newest bar of a read may send, so most bars shorter than the reads are apart would be passed over.
 * A bar that ends in a later session is history: the day's last one in a 24-hour market, so every second of 12 hours.
 * A bar longer than a day cannot be told finished while it is read.
 * @param interval The interval.
 * @return `true` from 1 minute to 4 hours, and for a day.
 */
constexpr bool trades_interval(BarInterval interval) noexcept {
  const auto length = bar_interval_length(interval);
  return length ?
    std::chrono::minutes(1) <= *length && *length <= std::chrono::hours(4) :
    interval == BarInterval{1, BarUnit::DAY};
}

/** @brief What `trades_interval` takes, for a message. */
inline constexpr std::string_view traded_intervals = "1m to 4h and 1d";

/** @brief The settings of a live run. */
struct RunSettings {
  /** @brief The instruments traded. */
  std::vector<InstrumentId> universe_;
  /** @brief The limits the guard enforces. */
  strategy::RiskLimits limits_;
  /** @brief How often each kind is polled. */
  runner::PollSchedule schedule_;
  /** @brief The bars' interval, one `trades_interval` takes; an intraday one sets `Runner::set_intraday_live`. */
  BarInterval interval_{1, BarUnit::DAY};
  /** @brief How many bars each read asks for; the first read is the history. */
  int bar_count_{1};
  /** @brief How old holdings and the order list may be at a decision. */
  std::chrono::nanoseconds maximum_portfolio_age_{std::chrono::seconds(30)};
  /** @brief How old a price band may be; none: no band is applied. */
  std::optional<std::chrono::nanoseconds> maximum_price_limits_age_;
  /** @brief `PollingLoop::set_closing_wait`. */
  std::chrono::nanoseconds closing_wait_{std::chrono::seconds(60)};
  /** @brief `PollingLoop::set_owed_order_limit`. */
  std::chrono::nanoseconds owed_order_limit_{std::chrono::minutes(10)};
  /** @brief `PollingLoop::set_session_window`. */
  strategy::SessionWindow window_{strategy::SessionWindow::krx()};
  /** @brief The calendar's country. */
  Country country_{Country::KR};
  /** @brief The account's currency, which every instrument must trade in. */
  Currency currency_{Currency::krw()};
  /** @brief How a budgeted run is opened from the journal; none: a new run. */
  std::optional<runner::RunOpening> opening_;
  /** @brief The venue an order is sent to. */
  Venue default_route_{Venue::UNSPECIFIED};
  /** @brief How many times `LiveRun::confirm` reads the broker at most. */
  int final_rounds_{10};
  /** @brief The wait before each of those reads. */
  std::chrono::nanoseconds final_step_{std::chrono::minutes(1)};
};

/**
 * @brief Sets how often a run on a broker's account reads, and how it closes; `RunSettings` alone keeps its defaults.
 *
 * Everything every 10 seconds, but daily bars and data every minute; the calendar every six hours, or every minute
 * where trades prove the day (`ProvesTradingDay`). Closing waits up to 30 seconds for what it needs to know, and is then
 * confirmed up to 20 times, with 3 seconds before each; the closing itself has no time limit.
 * @tparam MarketData The session the run reads its bars and calendar from.
 * @param settings The settings, with `interval_` set.
 */
template <typename MarketData>
void set_account_pace(RunSettings& settings) {
  using std::chrono::seconds;
  auto& schedule = settings.schedule_;
  schedule.tick_ = seconds(10);
  schedule.holdings_ = seconds(10);
  schedule.working_orders_ = seconds(10);
  schedule.buying_power_ = seconds(10);
  schedule.bars_ = bar_interval_length(settings.interval_) ? seconds(10) : seconds(60);
  schedule.data_ = seconds(60);
  schedule.calendar_ = ProvesTradingDay<MarketData>::value ? seconds(60) : seconds(6 * 60 * 60);
  settings.closing_wait_ = seconds(30);
  settings.final_rounds_ = 20;
  settings.final_step_ = seconds(3);
}

/** @brief How a live run ended. */
enum class RunEnd {
  /** @brief The run has not reached an ending: a step is missing, or one threw. */
  NOT_FINISHED,
  /** @brief Nothing is owed and nothing rests. */
  CLEAN,
  /** @brief The strategy defines `on_fill`, which a live runner never calls; nothing was started. */
  ON_FILL_UNSUPPORTED,
  /** @brief `trades_interval` refuses the bars' interval; nothing was started. */
  INTERVAL_UNSUPPORTED,
  /** @brief The budgeted run was not opened (`RunResult::run_refusal_`); nothing was started. */
  RUN_REFUSED,
  /** @brief Recovery halted the runner; nothing was started. */
  RECOVERY_HALTED,
  /** @brief Reference data was unread or in another currency; nothing was started. */
  REFERENCE_UNREADABLE,
  /** @brief A local failure, such as a journal write, halted the runner; what it was sending is unknown. */
  LOCAL_FAILURE,
  /** @brief The loop gave up after repeated poll failures. */
  LOOP_ABANDONED,
  /** @brief A closing stop did not get every instruction out. */
  CLOSING_INCOMPLETE,
  /** @brief The loop stopped because an order stayed owed too long. */
  OWED_ORDER,
  /** @brief The final reads could not show that nothing is owed and nothing rests. */
  OWED_AT_END,
  /** @brief `RunHooks`' `ready` refused the start; nothing was started. */
  NOT_STARTED,
};

/** @brief How a live run ended, and its report. */
struct RunResult {
  /** @brief The ending. */
  RunEnd end_{RunEnd::NOT_FINISHED};
  /** @brief The loop's report, when the loop ran. */
  std::optional<runner::LoopReport> report_;
  /** @brief What went wrong, for the operator; may be empty. */
  std::string detail_;
  /** @brief How many rounds `LiveRun::confirm` took. */
  int final_rounds_{0};
  /** @brief With `RunEnd::RUN_REFUSED`, why. */
  runner::RunRefusal run_refusal_{runner::RunRefusal::NONE};
};

/**
 * @brief `LoopReport::closing_complete()` without the rejected cancellations of another owner's orders.
 * @param report The loop's report.
 * @param others How many there are; ignored when more than `LoopReport::closing_rejected_`.
 * @return Whether the closing pass is complete.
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
 * @brief The steps of one live run, for a program with its own code between them; `trade` shows their order.
 *
 * A step returning `false` ended the run. One out of order throws `std::logic_error`, but `source` and `loop` may be
 * early. All but the strategy and the settings are borrowed. A throw from `run` on leaves the broker's state unknown.
 */
template <typename Strategy, typename Session, typename MarketData, typename Journal, typename Clock>
class LiveRun {
public:
  /** @brief The clock the journal and the loop share. */
  using SharedClock = runner::ClockReference<Clock>;
  /** @brief The runner type. */
  using Runner = JournaledRunner<Strategy, Session, Journal, SharedClock>;

  /**
   * @brief Binds the strategy through the journal; sends nothing.
   * @param session The session orders go through.
   * @param market_data The session market data is read from; may be `session`.
   * @param journal The run's journal, open.
   * @param strategy The strategy.
   * @param settings The settings.
   * @param clock The clock.
   */
  LiveRun(
    Session& session, MarketData& market_data, Journal& journal, Strategy strategy, RunSettings settings, Clock& clock
  )
  : session_(&session),
    market_data_(&market_data),
    journal_(&journal),
    settings_(std::move(settings)),
    clock_(clock),
    runner_(bind_journaled(
      session, journal, std::move(strategy), settings_.limits_, default_series_capacity, settings_.default_route_,
      clock_
    )) {
    // `recover` refuses a strategy with `on_fill`.
    if constexpr (!Runner::on_fill_never_fires) {
      if (settings_.limits_.run_budget_ && settings_.opening_) {
        runner_.set_run_opening(*settings_.opening_);
      }
      if (bar_interval_length(settings_.interval_)) {
        runner_.set_intraday_live(true);
      }
    }
  }

  LiveRun(const LiveRun&) = delete;
  LiveRun& operator=(const LiveRun&) = delete;

  /** @brief The bound runner, for its figures and its strategy. @return The runner. */
  Runner& bound_runner() noexcept {
    return runner_;
  }

  /**
   * @brief Recovers the journal into the runner.
   * @return `false` with `ON_FILL_UNSUPPORTED`, `INTERVAL_UNSUPPORTED`, `RUN_REFUSED` or `RECOVERY_HALTED`.
   */
  bool recover() {
    enter(Stage::BOUND, "recover is the first step, taken once");
    if constexpr (Runner::on_fill_never_fires) {
      return end(RunEnd::ON_FILL_UNSUPPORTED, "the strategy defines on_fill, which a live runner never calls");
    }
    if (!trades_interval(settings_.interval_)) {
      return end(
        RunEnd::INTERVAL_UNSUPPORTED,
        std::string("a run trades bars of ")
          .append(traded_intervals)
          .append(", not of ")
          .append(bar_interval_name(settings_.interval_))
      );
    }
    runner::recover_runner(runner_, *journal_);
    if (settings_.limits_.run_budget_) {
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
   * @brief Gives the runner an instrument's reference data; `run` needs every instrument's.
   * @param instrument The instrument.
   * @param data The broker's answer for it.
   * @return `false` with `REFERENCE_UNREADABLE` if it trades in another currency than the account's.
   */
  bool set_reference(const InstrumentId& instrument, Instrument data) {
    enter(Stage::RECOVERED, "set_reference follows recover and comes before run");
    if (!(data.currency_ == settings_.currency_)) {
      return end(
        RunEnd::REFERENCE_UNREADABLE,
        "reference data for " + instrument.symbol_ + ": in " + data.currency_.str() + ", not the account's " +
          settings_.currency_.str()
      );
    }
    runner_.context().set_instrument(std::move(data));
    referenced_.push_back(instrument);
    stage_ = Stage::RECOVERED;
    return true;
  }

  /** @brief Builds the source. @return The source, which must not outlive this run. */
  SessionSource<Session, Journal, MarketData> source() {
    SessionSource<Session, Journal, MarketData> built(*session_, *market_data_, settings_.universe_);
    configure(built);
    return built;
  }

  /**
   * @brief Builds the source with the broker's order stream.
   * @param stream The stream; borrowed, and stopped by its owner.
   * @return The source, which must not outlive this run.
   */
  template <typename Stream>
  SessionSource<Session, Journal, MarketData, Stream> source(Stream& stream) {
    SessionSource<Session, Journal, MarketData, Stream> built(*session_, *market_data_, stream, settings_.universe_);
    configure(built);
    return built;
  }

  /**
   * @brief Builds the loop.
   * @param source The source; borrowed.
   * @return The loop, which must not outlive this run.
   */
  template <typename Source>
  runner::PollingLoop<Runner, Source, SharedClock> loop(Source& source) {
    runner::PollingLoop<Runner, Source, SharedClock> built(runner_, source, settings_.schedule_, clock_);
    built.set_maximum_portfolio_age(settings_.maximum_portfolio_age_);
    built.set_maximum_price_limits_age(settings_.maximum_price_limits_age_);
    built.set_closing_wait(settings_.closing_wait_);
    built.set_owed_order_limit(settings_.owed_order_limit_);
    built.set_session_window(settings_.window_);
    return built;
  }

  /**
   * @brief Runs the loop until a stop or until it gives up. **This places orders.**
   * @param loop The loop.
   * @param stop The stop source the loop reads.
   * @return The loop's report, valid until `take_result`.
   * @throws std::logic_error Before anything is sent, if a step before it is missing.
   */
  template <typename Loop>
  const runner::LoopReport& run(Loop& loop, runner::StopSource& stop) {
    enter(Stage::RECOVERED, "run follows recover, once");
    for (const auto& instrument : settings_.universe_) {
      if (std::find(referenced_.begin(), referenced_.end(), instrument) == referenced_.end()) {
        throw std::logic_error("a live run's loop needs set_reference for " + instrument.symbol_ + " first");
      }
    }
    result_.report_ = loop.run(stop, 0);
    stage_ = Stage::RAN;
    return *result_.report_;
  }

  /**
   * @brief Reads how the loop ended.
   * @param others Counts the rejected cancellations of another owner's orders; called only after a closing stop.
   * @return `false` with `LOCAL_FAILURE`, `LOOP_ABANDONED`, `CLOSING_INCOMPLETE` or `OWED_ORDER`.
   */
  template <typename Others>
  bool ending(Others&& others) {
    enter(Stage::RAN, "ending follows run");
    const auto& report = result_.report_.value();
    if (const auto failure = runner_.local_failure()) {
      return end(RunEnd::LOCAL_FAILURE, *failure);
    }
    if (report.abandoned_) {
      return end(RunEnd::LOOP_ABANDONED);
    }
    const bool closing = report.stopped_by_ && runner::stop_intent_closes(*report.stopped_by_);
    if (closing && !closing_complete_beside(report, others())) {
      return end(RunEnd::CLOSING_INCOMPLETE);
    }
    if (report.owed_stop_) {
      return end(RunEnd::OWED_ORDER);
    }
    stage_ = Stage::ENDED;
    return true;
  }

  /** @brief `ending` with no order of another owner. @return As there. */
  bool ending() {
    return ending([] {
      return std::size_t{0};
    });
  }

  /** @brief Calls the session's `close()`, if it has one: it refuses later placements and still answers reads. */
  void close() {
    enter(Stage::ENDED, "close follows ending");
    if constexpr (has_close<Session>::value) {
      session_->close();
    }
    stage_ = Stage::CLOSED;
  }

  /**
   * @brief Reads holdings and the order list until nothing is owed or rests: after a `QUIESCE`, until every order ends.
   * @param source The loop's source.
   * @param nothing_rests Whether no order of the run rests, from a fresh read; `false` when that read fails.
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
    while (!settled_ && result_.final_rounds_ < settings_.final_rounds_ && !runner_.local_failure()) {
      ++result_.final_rounds_;
      clock_.wait_for(settings_.final_step_);
      (void)source.poll(runner::PollKind::HOLDINGS, runner_);
      (void)source.poll(runner::PollKind::WORKING_ORDERS, runner_);
      settled_ = settled_now();
    }
    stage_ = Stage::CONFIRMED;
    return result_.final_rounds_;
  }

  /**
   * @brief Reads how the run ended.
   * @param nothing_rests As for `confirm`.
   * @return `true` with `CLEAN`; `false` with `LOCAL_FAILURE` or `OWED_AT_END`.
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
    result_.end_ = RunEnd::CLEAN;
    return true;
  }

  /** @brief Takes the result, and leaves a `NOT_FINISHED` one. @return The result. */
  RunResult take_result() {
    return std::exchange(result_, RunResult{});
  }

private:
  /** @brief The last step completed; `OVER` while a step runs, and after one that ended the run or threw. */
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

  template <typename Source>
  void configure(Source& source) {
    source.set_journal(*journal_);
    source.set_bar_query(settings_.interval_, settings_.bar_count_);
    source.set_calendar_country(settings_.country_);
    source.set_buying_power_currencies({settings_.currency_});
  }

  Session* session_;
  MarketData* market_data_;
  Journal* journal_;
  RunSettings settings_;
  SharedClock clock_;
  Runner runner_;
  RunResult result_;
  std::vector<InstrumentId> referenced_;
  std::optional<bool> rests_clear_;
  bool settled_{false};
  Stage stage_{Stage::BOUND};
};

/**
 * @brief What `trade` calls between its steps, all doing nothing; a caller's hooks derive from it.
 *
 * `bound` and `built` return objects kept until `trade` returns, which can detach what they attached.
 */
struct RunHooks {
  /** @brief Called once the runner is bound, before recovery. @return An object kept until `trade` returns. */
  template <typename Runner>
  int bound(Runner&) {
    return 0;
  }

  /** @brief Called after recovery. @param ok Whether it succeeded. */
  template <typename Runner>
  void recovered(Runner&, bool ok) {
    static_cast<void>(ok);
  }

  /**
   * @brief Reads an instrument's reference data.
   * @param market_data The market-data session.
   * @param instrument The instrument.
   * @param clock The run's clock, for a wait before a read again.
   * @return Its `instrument(...)` answer.
   */
  template <typename MarketData, typename Clock>
  auto reference(MarketData& market_data, const InstrumentId& instrument, Clock& clock) {
    static_cast<void>(clock);
    return market_data.instrument(instrument);
  }

  /** @brief Builds the source. @param run The run. @return `run.source()`. */
  template <typename Run>
  auto source(Run& run) {
    return run.source();
  }

  /** @brief Called once the source and the loop are built. @return An object kept until `trade` returns. */
  template <typename Source, typename Loop, typename Runner>
  int built(Source&, Loop&, Runner&) {
    return 0;
  }

  /** @brief The veto before the loop. @return Whether the loop starts. */
  bool ready() {
    return true;
  }

  /** @brief Called after the loop, with its report. */
  template <typename Runner>
  void ran(Runner&, const runner::LoopReport&) {}

  /** @brief Counts the rejected cancellations of another owner's orders (`LiveRun::ending`). @return The count. */
  template <typename Runner>
  std::size_t others(Runner&) {
    return 0;
  }

  /** @brief Called once the session is closed to placements. */
  void closed() {}

  /** @brief Called after `LiveRun::confirm`. @param rounds Its rounds. */
  template <typename Runner>
  void confirmed(Runner&, int rounds) {
    static_cast<void>(rounds);
  }

  /** @brief Called with the result before `trade` returns it, once the runner is bound. @param result The result. */
  template <typename Runner>
  void ended(Runner&, const RunResult& result) {
    static_cast<void>(result);
  }
};

/**
 * @brief Trades a strategy from its journal until a stop, then confirms every order it sent. **This places orders.**
 *
 * After a `QUIESCE` it returns only once every order ended or the rounds ran out.
 * @tparam Hooks `RunHooks`, or hooks derived from it.
 * @param session The session orders go through.
 * @param market_data The session market data is read from; may be `session`.
 * @param journal The run's journal, open.
 * @param strategy The strategy.
 * @param settings The settings.
 * @param stop The stop source the loop reads.
 * @param clock The clock.
 * @param nothing_rests As for `LiveRun::confirm`.
 * @param hooks Called between the steps; a strategy with `on_fill` calls none.
 * @return How it ended.
 */
template <
  typename Strategy, typename Session, typename MarketData, typename Journal, typename Clock, typename Rests,
  typename Hooks
>
RunResult trade(
  Session& session, MarketData& market_data, Journal& journal, Strategy strategy, const RunSettings& settings,
  runner::StopSource& stop, Clock clock, Rests&& nothing_rests, Hooks& hooks
) {
  using Run = LiveRun<Strategy, Session, MarketData, Journal, Clock>;
  Run run(session, market_data, journal, std::move(strategy), settings, clock);
  if constexpr (Run::Runner::on_fill_never_fires) {
    run.recover();
    return run.take_result();
  }
  auto& runner = run.bound_runner();
  const auto ended = [&hooks, &runner](RunResult result) {
    hooks.ended(runner, result);
    return result;
  };
  [[maybe_unused]] const auto bound = hooks.bound(runner);
  const bool recovered = run.recover();
  hooks.recovered(runner, recovered);
  if (!recovered) {
    return ended(run.take_result());
  }
  for (const auto& instrument : settings.universe_) {
    auto reference = hooks.reference(market_data, instrument, clock);
    if (!reference) {
      RunResult unread;
      unread.end_ = RunEnd::REFERENCE_UNREADABLE;
      unread.detail_ = "reference data for " + instrument.symbol_ + ": " + reference.error().message_;
      return ended(std::move(unread));
    }
    if (!run.set_reference(instrument, std::move(reference.value()))) {
      return ended(run.take_result());
    }
  }
  auto source = hooks.source(run);
  auto loop = run.loop(source);
  [[maybe_unused]] const auto built = hooks.built(source, loop, runner);
  if (!hooks.ready()) {
    RunResult refused;
    refused.end_ = RunEnd::NOT_STARTED;
    refused.detail_ = "the run did not start";
    return ended(std::move(refused));
  }
  hooks.ran(runner, run.run(loop, stop));
  const auto others = [&hooks, &runner] {
    return hooks.others(runner);
  };
  if (!run.ending(others)) {
    return ended(run.take_result());
  }
  run.close();
  hooks.closed();
  hooks.confirmed(runner, run.confirm(source, nothing_rests));
  run.final_ending(nothing_rests);
  return ended(run.take_result());
}

/**
 * @brief `trade` with no hooks; `on_data` is never called.
 * @param session The session orders go through.
 * @param market_data The session market data is read from; may be `session`.
 * @param journal The run's journal, open.
 * @param strategy The strategy.
 * @param settings The settings.
 * @param stop The stop source the loop reads.
 * @param clock The clock.
 * @param nothing_rests As for `LiveRun::confirm`.
 * @return How it ended.
 */
template <typename Strategy, typename Session, typename MarketData, typename Journal, typename Clock, typename Rests>
RunResult trade(
  Session& session, MarketData& market_data, Journal& journal, Strategy strategy, const RunSettings& settings,
  runner::StopSource& stop, Clock clock, Rests&& nothing_rests
) {
  RunHooks hooks;
  return trade(
    session, market_data, journal, std::move(strategy), settings, stop, std::move(clock),
    std::forward<Rests>(nothing_rests), hooks
  );
}

} // namespace live
} // namespace algotradelib
