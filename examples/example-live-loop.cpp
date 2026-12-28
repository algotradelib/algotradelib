/**
 * @file
 * @brief A live runner loop with no broker, no credentials and no network.
 *
 * Runs the real `runner::PollingLoop` -- the same class a live session drives -- against a source
 * that makes its data up. That is possible because the loop is parameterized on where data comes
 * from, exactly as the runner is parameterized on where orders go, so everything about cadence,
 * stopping and the safety gates is exercisable with nothing on the wire.
 *
 * It is also a **template for a broker this library does not support**. `ScriptedSource` below is a
 * complete source in one short class: anything that can answer "any new bars?" can drive this loop, and
 * the strategy above it does not change. Swap the body for your own HTTP calls and the rest of the
 * stack -- reconciliation, the guards, the indeterminacy rules, the stop intents -- comes along.
 *
 * Deliberately uses `ManualClock`, so the whole run finishes instantly rather than sleeping through a
 * cadence. A real program passes nothing and gets `SteadyClock`.
 */

#include <algotradelib/krx>
#include <algotradelib/runner>

#include <chrono>
#include <iostream>
#include <string>
#include <vector>

using namespace algotradelib;

namespace strategy = algotradelib::strategy;
namespace runner = algotradelib::runner;

namespace {

using Clock = std::chrono::system_clock;

InstrumentId samsung() {
  return InstrumentId{Country::KR, Venue::COMBINED, "005930"};
}

/** @brief Reference data, without which nothing can be priced onto a tick grid. */
Instrument samsung_reference() {
  Instrument reference;
  reference.id_ = samsung();
  reference.type_ = SecurityType::STOCK;
  reference.currency_ = Currency{"KRW"};
  reference.lot_size_ = Decimal64::parse("1");
  reference.price_rule_ = krx::equity_price_rule();
  return reference;
}

/** @brief A strategy that simply counts, so the output is about the loop rather than about signals. */
struct CountBars {
  std::size_t bars_{0};

  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent&) {
    ++bars_;
    ctx.log().note("saw bar " + std::to_string(bars_));
  }
};

using LoopRunner = runner::DryRunner<CountBars>;

/**
 * @brief A source that invents a rising price.
 *
 * This is the whole seam for a dry run. A source owes the loop two things:
 *
 *  - `poll(kind, runner)` -- fetch that kind, feed what is new, and say what happened.
 *  - `read_order_list(runner)` -- read the broker's own order list, which is what lifts the startup
 *    gate. Until it succeeds once, the loop refuses to place anything at all.
 *
 * **Refuses to place**, not to send: a hold that means only that the loop is uninformed still lets a
 * cancellation the caller named through, because an order that cannot be withdrawn keeps resting and
 * can fill. `strategy::halt_blocks` is where that division is written down.
 *
 * Note what is *not* here: no cadence, no stop handling, no staleness rule, no failure budget. Those
 * belong to the loop, which is why a new broker does not have to reimplement them.
 *
 * **Two things are enough only because `LoopRunner` sends nothing.** A source feeding a runner that
 * sends to a broker also owes a working-order listing (published, polled, replacing `working_`
 * wholesale), holdings polls that keep `working_`, and bars fed once each, never while still forming,
 * with a read's older bars through `Runner::feed_warmup`. "Trying it without a broker" in
 * running-a-strategy-live.md lists them; `live::SessionSource` does each.
 */
class ScriptedSource {
public:
  /** `true`: it stands for no broker, and a runner that sends nothing spends nothing. */
  static constexpr bool reports_buying_power = true;

  explicit ScriptedSource(int bars) : remaining_(bars) {}

  runner::PollOutcome poll(runner::PollKind kind, LoopRunner& live_runner) {
    if (kind == runner::PollKind::PRICE_LIMITS) {
      // A real source calls `session.price_limits(instrument)` here, on a cadence: the band changes every trading day.
      PriceLimits band;
      band.currency_ = Currency{"KRW"};
      band.upper_ = Decimal64::parse("91000");
      band.lower_ = Decimal64::parse("49000");
      live_runner.set_price_limits(samsung(), band);
      return runner::PollOutcome::UPDATED;
    }
    if (kind != runner::PollKind::BARS) {
      return runner::PollOutcome::UNCHANGED;
    }
    if (remaining_ <= 0) {
      // Nothing new is the normal case between closes, and is not a failure.
      return runner::PollOutcome::UNCHANGED;
    }
    --remaining_;

    Bar bar;
    bar.timestamp_ = Clock::time_point{} + std::chrono::hours(24 * (200 + fed_));
    bar.close_ = Decimal64::parse(std::to_string(70000 + fed_ * 500));
    bar.high_ = bar.close_;
    bar.low_ = bar.close_;
    bar.volume_ = Decimal64::parse("1000000");
    ++fed_;

    live_runner.context().set_last_price(samsung(), bar.close_);
    live_runner.feed(strategy::make_bar_event(samsung(), BarInterval{1, BarUnit::DAY}, BarStamp::CLOSE, bar));
    return runner::PollOutcome::UPDATED;
  }

  runner::PollOutcome read_order_list(LoopRunner&) {
    ++reads_;
    // A real source reads the order list here; failing once shows the gate doing its job.
    return reads_ < 2 ? runner::PollOutcome::FAILED : runner::PollOutcome::UPDATED;
  }

  int reads() const noexcept {
    return reads_;
  }

private:
  int remaining_;
  int fed_{0};
  int reads_{0};
};

/** @brief Prints a loop report the way an operator would want to read it. */
void describe(const runner::LoopReport& report) {
  std::cout
    << "iterations      : " << report.iterations_ << '\n'
    << "bar polls       : " << report.attempted(runner::PollKind::BARS) << " (" << report.failed(runner::PollKind::BARS)
    << " failed)\n"
    << "blocked         : " << report.blocked_ << " iteration(s)\n"
    << "order list read : " << (report.order_list_read_ ? "yes" : "no") << '\n'
    << "stopped by      : "
    << (report.stopped_by_ ? runner::stop_intent_name(*report.stopped_by_) : std::string_view("nothing")) << '\n'
    << "final gate      : "
    << (report.final_gate_ ? strategy::halt_reason_name(*report.final_gate_) : std::string_view("none"))
    << '\n'
    // `unknown` under the default `permitted_phases_` means every order opening a position was refused.
    << "market phase    : " << strategy::market_phase_name(report.final_phase_) << " (" << report.phase_transitions_
    << " transition(s))\n"
    // Orders sent in a phase the limits do not permit: only one that closes a held position may be.
    << "sent off-phase  : " << report.sends_outside_permitted_phase_
    << '\n'
    // Plans whose band was withheld because of its age, and orders a broker refused after that.
    << "bands withheld  : " << report.price_bands_withheld_ << '\n'
    << "refused unclamped: " << report.unclamped_orders_rejected_ << '\n';
  for (const auto& note : report.notes_) {
    std::cout << "note            : " << note << '\n';
  }
}

/**
 * @brief When this example's clock starts: 200 days after the epoch, at 09:00 in Seoul.
 *
 * Named rather than repeated, because three things have to agree about it: the clock, the
 * calendar's covered date, and the session window the phase is derived against.
 */
Clock::time_point start_time() {
  return Clock::time_point{} + std::chrono::hours(24 * 200);
}

} // namespace

/**
 * @brief Runs the polling loop end to end with no broker, no credentials and no network.
 * @return 0 on success.
 */
int main() {
  std::cout << "a live loop with no broker attached\n\n";

  LoopRunner live_runner;
  live_runner.context().set_instrument(samsung_reference());

  // The loop derives the phase from its session window and the calendar, and overwrites one set here.
  // A real run gets the calendar from `PollKind::CALENDAR`; without one the phase stays `UNKNOWN`.
  algotradelib::TradingCalendar calendar;
  calendar.country_ = algotradelib::Country::KR;
  calendar.received_at_ = start_time();
  calendar.days_.push_back(algotradelib::TradingDay{strategy::SessionWindow::krx().local_date(start_time()), true});
  live_runner.context().set_calendar(calendar);

  ScriptedSource source(4);

  runner::PollSchedule schedule;
  schedule.bars_ = std::chrono::minutes(1);
  schedule.tick_ = std::chrono::minutes(1);
  // No broker answers a calendar request here; a real program keeps the six-hour default.
  schedule.calendar_.reset();
  // The band changes with the previous close, so its cadence must be shorter than the session.
  schedule.price_limits_ = std::chrono::minutes(10);

  runner::PollingLoop<LoopRunner, ScriptedSource, runner::ManualClock> loop(
    live_runner, source, schedule, runner::ManualClock{start_time()}
  );
  // No broker, so no holdings are ever read: without these two statements the loop would hold for the whole run.
  loop.allow_unbounded_portfolio_age();
  loop.allow_absent_portfolio();
  // A run states how old a band may be, or none is applied. Twenty minutes tolerates one failed ten-minute poll.
  loop.set_maximum_price_limits_age(std::chrono::minutes(20));

  runner::StopSource stop;
  const auto report = loop.run(stop, 6);

  describe(report);

  std::cout << "\nthe strategy saw " << live_runner.strategy().bars_ << " bar(s)\n";

  // The gate refused the first iteration: until the order list is read, an earlier run's order may still be owed.
  std::cout << "the order list was read " << source.reads() << " time(s) before the gate opened\n";

  std::cout
    << "\nhow a real operator would stop this:\n"
    << "  runner::SignalStop::install(stop); // SIGINT and SIGTERM quiesce; SIGHUP ignored\n"
    << "  loop.set_control_file(runner::FileStopChannel(\"/var/run/atl/stop\"));\n"
    << "  echo withdraw > /var/run/atl/stop // or quiesce, or flatten\n\n"
    << "and the trap worth knowing: a supervisor's grace period must exceed one loop\n"
    << "iteration plus one request timeout, or its SIGKILL turns the cleanest stop into\n"
    << "the worst one -- a process killed mid-request, with an order whose fate is unknown.\n";

  return 0;
}
