#include <algotradelib/live>
#include <algotradelib/mock>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace algotradelib;

namespace {

using Client = mock::MockClient;

/** The mock session with a `close()`, which a case hears. */
struct Session : BlockingSession<Client> {
  using BlockingSession::BlockingSession;
  std::function<void()> on_close_;

  void close() {
    if (on_close_) {
      on_close_();
    }
  }
};

InstrumentId samsung() {
  return InstrumentId{Country::KR, Venue::COMBINED, "005930"};
}

/** The close of 2026-03-02, a Monday, 15:30 in Seoul. */
std::chrono::system_clock::time_point first_close() {
  return std::chrono::system_clock::time_point{} + std::chrono::hours(20514 * 24 + 6) + std::chrono::minutes(30);
}

/** Five daily bars, 100 to 110 each. */
BarSeries five_days() {
  BarSeries series;
  series.instrument_ = samsung();
  series.interval_ = BarInterval{1, BarUnit::DAY};
  series.stamp_ = BarStamp::CLOSE;
  series.currency_ = Currency::krw();
  for (int day = 0; day < 5; ++day) {
    Bar bar;
    bar.timestamp_ = first_close() + std::chrono::hours(24 * day);
    bar.open_ = Decimal64::parse("100");
    bar.high_ = Decimal64::parse("110");
    bar.low_ = Decimal64::parse("100");
    bar.close_ = Decimal64::parse("105");
    bar.volume_ = Decimal64::parse("1000");
    series.bars_.push_back(bar);
  }
  return series;
}

/** Buys ten at 90 on every bar, which no bar reaches: the order rests until its session ends or it is withdrawn. */
struct RestsBelow {
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& event) {
    strategy::TargetPosition target;
    target.instrument_ = event.instrument_;
    target.target_quantity_ = Decimal64::parse("10");
    target.limit_ = strategy::Price::checked(Decimal64::parse("90"), PriceRule::unconstrained());
    ctx.submit(target);
  }
};

/** The same, with `on_fill`. */
struct RestsBelowAndWaitsForFills : RestsBelow {
  template <class Ctx>
  void on_fill(Ctx&, const strategy::Fill&) {}
};

/** A journal that can refuse every line, or read back damaged. */
struct FailingJournal : runner::MemoryJournal {
  bool refuses_{false};
  std::size_t unreadable_{0};

  bool append(const runner::JournalEntry& entry) {
    return !refuses_ && runner::MemoryJournal::append(entry);
  }
  runner::JournalReplay replay() const {
    auto read = runner::MemoryJournal::replay();
    read.unreadable_lines_ = unreadable_;
    return read;
  }
};

/** The market's clock, withdrawing a few hours after the second day's close, while that day's order rests. */
struct WithdrawingClock : mock::MarketClock {
  runner::StopSource* stop_;

  WithdrawingClock(mock::Market& market, runner::StopSource& stop) : MarketClock(market), stop_(&stop) {}

  void wait_for(std::chrono::nanoseconds duration) {
    MarketClock::wait_for(duration);
    if (first_close() + std::chrono::hours(27) < now()) {
      stop_->request(runner::StopIntent::WITHDRAW);
    }
  }
};

/** A run on the mock, from its first day's close: what a case changes before it starts. */
struct Run {
  mock::Market market_;
  std::shared_ptr<Client> client_;
  Session session_;
  FailingJournal journal_;
  runner::StopSource stop_;
  WithdrawingClock clock_;
  live::RunSettings settings_;
  bool clear_{true};

  Run()
  : market_({five_days()}, market_settings()),
    client_(std::make_shared<Client>(market_)),
    session_(client_, mock::MockAccount{}),
    clock_(market_, stop_) {
    settings_.universe_ = {samsung()};
    settings_.limits_.permitted_phases_ = std::nullopt;
    settings_.schedule_.tick_ = std::chrono::minutes(15);
    settings_.schedule_.bars_ = std::chrono::minutes(15);
    settings_.schedule_.holdings_ = std::chrono::minutes(15);
    settings_.schedule_.working_orders_ = std::chrono::minutes(15);
    settings_.schedule_.buying_power_ = std::chrono::minutes(15);
    settings_.maximum_portfolio_age_ = std::chrono::minutes(30);
  }

  static mock::MarketSettings market_settings() {
    mock::MarketSettings settings;
    settings.cash_ = Money{Decimal64::parse("1000000"), Currency::krw()};
    settings.start_ = first_close();
    return settings;
  }

  void fail(mock::Call call, int times) {
    BrokerError error;
    error.category_ = ErrorCategory::TRANSPORT;
    error.reached_broker_ = true;
    error.message_ = "the line went quiet";
    client_->fail_next(call, error, times);
  }

  template <typename Strategy>
  live::RunResult trade(Strategy strategy) {
    return live::trade(session_, session_, journal_, std::move(strategy), settings_, stop_, clock_, [this] {
      return clear_ && market_.working_orders().orders_.empty();
    });
  }
};

/** Hooks that record each call. */
struct Recording : live::RunHooks {
  std::vector<std::string>* calls_;
  bool ready_{true};

  template <typename Runner>
  int bound(Runner&) {
    calls_->push_back("bound");
    return 0;
  }
  template <typename Runner>
  void recovered(Runner&, bool ok) {
    calls_->push_back(ok ? "recovered" : "unrecovered");
  }
  template <typename Source, typename Loop, typename Runner>
  int built(Source&, Loop&, Runner&) {
    calls_->push_back("built");
    return 0;
  }
  bool ready() {
    calls_->push_back("ready");
    return ready_;
  }
  template <typename Runner>
  void ran(Runner&, const runner::LoopReport&) {
    calls_->push_back("ran");
  }
  void closed() {
    calls_->push_back("closed");
  }
  template <typename Runner>
  void ended(Runner&, const live::RunResult&) {
    calls_->push_back("ended");
  }
};

} // namespace

TEST_CASE("a live run on the mock maps each ending") {
  using End = live::RunEnd;
  struct Case {
    const char* name;
    End end;
    const char* detail;
    std::function<void(Run&)> arrange;
  };
  const std::vector<Case> cases{
    {"clean", End::CLEAN, "", [](Run&) {}},
    {"bars shorter than the reads are apart", End::INTERVAL_UNSUPPORTED,
      "a run trades bars of 1m to 4h and 1d, not of 59s",
      [](Run& run) {
        run.settings_.interval_ = BarInterval{59, BarUnit::SECOND};
      }},
    {"no run to resume", End::RUN_REFUSED, "",
      [](Run& run) {
        run.settings_.limits_.run_budget_ = Money{Decimal64::parse("100000"), Currency::krw()};
        run.settings_.limits_.run_fees_ = strategy::RunFees{};
        run.settings_.opening_ = runner::RunOpening{};
        run.settings_.opening_->resume_ = true;
      }},
    {"a damaged journal", End::RECOVERY_HALTED, "",
      [](Run& run) {
        run.journal_.unreadable_ = 1;
      }},
    {"no reference data", End::REFERENCE_UNREADABLE, "reference data for 005930: the line went quiet",
      [](Run& run) {
        run.fail(mock::Call::INSTRUMENT, 1);
      }},
    {"another currency", End::REFERENCE_UNREADABLE, "reference data for 005930: in KRW, not the account's USD",
      [](Run& run) {
        run.settings_.currency_ = Currency{"USD"};
      }},
    {"a refused journal line", End::LOCAL_FAILURE, "",
      [](Run& run) {
        run.journal_.refuses_ = true;
      }},
    {"an order list that never answers", End::LOOP_ABANDONED, "",
      [](Run& run) {
        run.fail(mock::Call::WORKING_ORDERS, 1000);
      }},
    {"a lost cancellation", End::CLOSING_INCOMPLETE, "",
      [](Run& run) {
        run.fail(mock::Call::CANCEL, 1);
      }},
    {"a placement never accounted for", End::OWED_ORDER, "",
      [](Run& run) {
        run.fail(mock::Call::PLACE, 1);
        run.settings_.owed_order_limit_ = std::chrono::hours(1);
      }},
    {"a journal line refused after the loop", End::LOCAL_FAILURE, "",
      [](Run& run) {
        run.session_.on_close_ = [&run] {
          run.journal_.refuses_ = true;
        };
      }},
    {"a history unread after the loop", End::OWED_AT_END,
      "1 order(s) owed, none resting after 10 finalization round(s)",
      [](Run& run) {
        run.session_.on_close_ = [&run] {
          run.fail(mock::Call::ORDER_HISTORY, 1000);
        };
      }},
    {"an order still resting", End::OWED_AT_END,
      "0 order(s) owed, one of the run's may still rest, listed or unseen after 10 finalization round(s)",
      [](Run& run) {
        run.clear_ = false;
      }},
  };
  for (const auto& one : cases) {
    CAPTURE(one.name);
    Run run;
    one.arrange(run);
    const auto result = run.trade(RestsBelow{});
    CAPTURE(result.detail_);
    CHECK(result.end_ == one.end);
    if (*one.detail != '\0') {
      CHECK(result.detail_ == one.detail);
    }
    const bool started = one.end != End::INTERVAL_UNSUPPORTED && one.end != End::RUN_REFUSED &&
      one.end != End::RECOVERY_HALTED && one.end != End::REFERENCE_UNREADABLE;
    CHECK(result.report_.has_value() == started);
    CHECK(result.run_refusal_ == (one.end == End::RUN_REFUSED ? runner::RunRefusal::NO_RUN : runner::RunRefusal::NONE));
  }
  Run run;
  CHECK(run.trade(RestsBelowAndWaitsForFills{}).end_ == End::ON_FILL_UNSUPPORTED);
  STATIC_REQUIRE(live::trades_interval(BarInterval{1, BarUnit::MINUTE}));
  STATIC_REQUIRE(live::trades_interval(BarInterval{4, BarUnit::HOUR}));
  STATIC_REQUIRE(live::trades_interval(BarInterval{1, BarUnit::DAY}));
  STATIC_REQUIRE_FALSE(live::trades_interval(BarInterval{5, BarUnit::HOUR}));
  STATIC_REQUIRE_FALSE(live::trades_interval(BarInterval{1, BarUnit::WEEK}));
}

TEST_CASE("a live run's hooks run between its steps, and a refused start sends nothing") {
  for (const bool ready : {true, false}) {
    Run run;
    std::vector<std::string> calls;
    Recording hooks;
    hooks.calls_ = &calls;
    hooks.ready_ = ready;
    const auto result = live::trade(
      run.session_, run.session_, run.journal_, RestsBelow{}, run.settings_, run.stop_, run.clock_,
      [] {
        return true;
      },
      hooks
    );
    if (ready) {
      CHECK(result.end_ == live::RunEnd::CLEAN);
      CHECK(calls == std::vector<std::string>{"bound", "recovered", "built", "ready", "ran", "closed", "ended"});
    } else {
      CHECK(result.end_ == live::RunEnd::NOT_STARTED);
      CHECK(calls == std::vector<std::string>{"bound", "recovered", "built", "ready", "ended"});
      CHECK(run.market_.order_history({}).orders_.empty());
    }
  }
}

TEST_CASE("a read before the start waits as each refusal asks, within its bounds") {
  using live::StartRead;
  const auto refusal = [](ErrorCategory category, const char* code) {
    BrokerError error;
    error.category_ = category;
    error.broker_code_ = code;
    return error;
  };
  const auto rate = refusal(ErrorCategory::RATE_LIMIT, "");
  const auto token = refusal(ErrorCategory::AUTHENTICATION, "EGW00133");
  const auto t0 = std::chrono::system_clock::time_point(std::chrono::hours(1000));
  runner::ManualClock clock(t0);
  std::size_t reads = 0;
  std::vector<live::StartWait> waits;
  live::StartBudget budget;
  budget.token_minute_code_ = "EGW00133";
  const auto read = [&](std::vector<Result<int>> answers) {
    reads = 0;
    waits.clear();
    return live::read_at_start(
      [&answers, &reads] {
        return answers.at(reads++);
      },
      clock,
      [&waits](const live::StartWait& wait) {
        waits.push_back(wait);
      },
      budget, live::StartRetries{},
      [] {
        return false;
      }
    );
  };
  // Rate, token, rate, rate: the fourth refusal is returned, after 2 + 61 + 2 s.
  auto answer = read({Result<int>(rate), Result<int>(token), Result<int>(rate), Result<int>(rate), Result<int>(7)});
  CHECK(answer.refused_ == StartRead::RATE);
  CHECK(reads == 4);
  REQUIRE(waits.size() == 3);
  CHECK(waits[0].attempt_ == 2);
  CHECK(waits[0].attempts_ == 3);
  CHECK(waits[1].kind_ == StartRead::TOKEN);
  CHECK(clock.now() == t0 + std::chrono::seconds(65));
  // The session's token wait is spent.
  CHECK(read({Result<int>(token)}).refused_ == StartRead::TOKEN);
  CHECK(reads == 1);
  // A wait above the limit, or none representable, is not waited.
  for (const auto asked : {std::chrono::seconds(62), std::chrono::seconds::max()}) {
    auto long_wait = rate;
    long_wait.retry_after_ = asked;
    CHECK(read({Result<int>(long_wait), Result<int>(7)}).refused_ == StartRead::LONG_WAIT);
    CHECK(waits.empty());
  }
  // Another error is read once.
  auto other = token;
  other.broker_code_ = "EGW00123";
  CHECK(read({Result<int>(refusal(ErrorCategory::PROTOCOL, "")), Result<int>(7)}).refused_ == StartRead::NONE);
  CHECK(read({Result<int>(other), Result<int>(7)}).refused_ == StartRead::NONE);
  budget.token_minute_code_ = {}; // none named: an authentication error without a code is no token refusal
  CHECK(read({Result<int>(refusal(ErrorCategory::AUTHENTICATION, "")), Result<int>(7)}).refused_ == StartRead::NONE);
  CHECK(reads == 1);
  CHECK(clock.now() == t0 + std::chrono::seconds(65));
  // A stop after a wait ends the reads.
  const std::vector<Result<int>> answers{Result<int>(rate), Result<int>(7)};
  reads = 0;
  const auto stopped = live::read_at_start(
    [&answers, &reads] {
      return answers.at(reads++);
    },
    clock, [](const live::StartWait&) {}, budget, live::StartRetries{},
    [] {
      return true;
    }
  );
  CHECK(stopped.refused_ == StartRead::INTERRUPTED);
  CHECK(reads == 1);
}

TEST_CASE("a live run takes no step out of order and sends nothing without recovery or reference data") {
  Run run;
  live::LiveRun steps(run.session_, run.session_, run.journal_, RestsBelow{}, run.settings_, run.clock_);
  auto source = steps.source();
  auto loop = steps.loop(source);
  CHECK_THROWS_AS(steps.run(loop, run.stop_), std::logic_error);
  REQUIRE(steps.recover());
  CHECK_THROWS_AS(steps.ending(), std::logic_error);
  CHECK_THROWS_AS(steps.close(), std::logic_error);
  CHECK_THROWS_AS(steps.run(loop, run.stop_), std::logic_error);
  CHECK(run.journal_.records().empty());
  CHECK(run.market_.order_history({}).orders_.empty());
  CHECK(run.market_.now() == first_close());
  CHECK(steps.take_result().end_ == live::RunEnd::NOT_FINISHED);
}

TEST_CASE("a day without a calendar is open only from its own trade and is proven once") {
  Run run;
  live::TradedToday<Session> traded(run.session_, Country::KR, strategy::SessionWindow::krx(), {samsung()}, [&run] {
    return run.market_.now();
  });
  const auto days = [&traded] {
    return traded.calendar(Country::KR).value().days_.size();
  };
  CHECK(days() == 1);
  run.fail(mock::Call::BARS, 1);
  CHECK(days() == 1);
  // 08:30 the next morning, then 10:00 with yesterday's bar the newest, then that day's close.
  run.market_.advance_to(first_close() + std::chrono::hours(17));
  CHECK(days() == 0);
  // The scripted failure is still unused: neither the proven day nor the hours before the open read a bar.
  BarQuery query;
  query.instrument_ = samsung();
  query.count_ = 1;
  CHECK_FALSE(run.session_.bars(query));
  run.market_.advance_to(first_close() + std::chrono::minutes(18 * 60 + 30));
  CHECK(days() == 0);
  run.market_.advance_to(first_close() + std::chrono::hours(24));
  CHECK(days() == 1);
}

TEST_CASE("the pace of an account's run follows the bars and how the trading day is proven") {
  live::RunSettings settings;
  live::set_account_pace<Session>(settings);
  CHECK(settings.schedule_.bars_ == std::chrono::seconds(60));
  CHECK(settings.schedule_.calendar_ == std::chrono::hours(6));
  settings.interval_ = BarInterval{1, BarUnit::MINUTE};
  live::set_account_pace<live::TradedToday<Session>>(settings);
  CHECK(settings.schedule_.bars_ == std::chrono::seconds(10));
  CHECK(settings.schedule_.calendar_ == std::chrono::minutes(1));
}
