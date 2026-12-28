#include <algotradelib/krx>
#include <algotradelib/runner>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers.hpp>

#include "phase_strategies.hpp"

#include <array>
#include <chrono>
#include <functional>
#include <initializer_list>
#include <map>
#include <optional>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

using namespace algotradelib;

// A handler cannot take the runner's context by value: what it submitted would go to the copy.
static_assert(!std::is_copy_constructible_v<runner::Context<strategy::ProbeBroker, strategy::NoCaps>>);
static_assert(!std::is_copy_assignable_v<runner::Context<strategy::ProbeBroker, strategy::NoCaps>>);
static_assert(std::is_move_constructible_v<runner::Context<strategy::ProbeBroker, strategy::NoCaps>>);

namespace strategy = algotradelib::strategy;
namespace runner = algotradelib::runner;

namespace {

using Clock = std::chrono::system_clock;

/** Builds a UTC instant without a zone database. */
Clock::time_point utc(int year, int month, int day, int hour, int minute) {
  const long long a = (month <= 2) ? year - 1 : year;
  const long long m = (month <= 2) ? month + 12 : month;
  const long long era_days = 365 * a + a / 4 - a / 100 + a / 400 + (153 * (m - 3) + 2) / 5 + day - 1;
  return Clock::time_point{} + std::chrono::hours((era_days - 719468) * 24 + hour) + std::chrono::minutes(minute);
}

InstrumentId samsung() {
  return InstrumentId{Country::KR, Venue::COMBINED, "005930"};
}

Instrument samsung_reference() {
  Instrument reference;
  reference.id_ = samsung();
  reference.type_ = SecurityType::STOCK;
  reference.currency_ = Currency{"KRW"};
  reference.lot_size_ = Decimal64::parse("1");
  reference.price_rule_ = krx::equity_price_rule();
  return reference;
}

strategy::BarEvent bar_at(int day, const char* close) {
  Bar bar;
  bar.timestamp_ = utc(2026, 3, day, 6, 30);
  bar.high_ = Decimal64::parse(close);
  bar.low_ = Decimal64::parse(close);
  bar.close_ = Decimal64::parse(close);
  bar.volume_ = Decimal64::parse("1000000");
  return strategy::make_bar_event(samsung(), BarInterval{1, BarUnit::DAY}, BarStamp::CLOSE, bar);
}

/** Holds a fixed number of shares, stated as a target. */
struct HoldTen {
  std::size_t bars_{0};

  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    ++bars_;
    strategy::TargetPosition target;
    target.instrument_ = bar.instrument_;
    target.target_quantity_ = Decimal64::parse("10");
    target.tag_ = "hold-ten";
    ctx.submit(target);
    ctx.log().note("targeted ten");
  }
};

/** Cancels the same resting order twice in one bar, which is one withdrawal. */
struct CancelSameRefTwice {
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent&) {
    for (const auto& working : ctx.portfolio().working_) {
      ctx.cancel(working.ref_, "first");
      ctx.cancel(working.ref_, "second");
    }
  }
};

/** Defines only on_start, to prove the other handlers cost nothing. */
struct StartOnly {
  bool started_{false};
  template <class Ctx>
  void on_start(Ctx&) {
    started_ = true;
  }
};

/** Prices a limit above today's band, to show the runner clamping it. */
struct LimitAt80k {
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    const auto reference = ctx.instrument(bar.instrument_);
    if (!reference) {
      return;
    }
    const auto limit = strategy::Price::checked(Decimal64::parse("80000"), reference->price_rule_);
    if (!limit) {
      return;
    }
    strategy::TargetPosition target;
    target.instrument_ = bar.instrument_;
    target.target_quantity_ = Decimal64::parse("1");
    target.limit_ = limit;
    ctx.submit(target);
  }
};

/** Buys ten once per bar, so two bars accumulate across two passes. */
struct BuyEachBar {
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    ctx.submit(
      strategy::OrderIntent::market(
        bar.instrument_, OrderSide::BUY, strategy::SizeSpec::quantity(Decimal64::parse("10"))
      )
    );
  }
};

/** Sells sixty every bar, which one pass can afford and two cannot. */
struct SellSixty {
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    ctx.submit(
      strategy::OrderIntent::market(
        bar.instrument_, OrderSide::SELL, strategy::SizeSpec::quantity(Decimal64::parse("60"))
      )
    );
  }
};

/** Reaches a broker and answers a sellable inquiry after running whatever the test set to happen meanwhile. */
struct InquiringExecutor {
  static constexpr bool reaches_a_broker = true;
  std::function<void()> meanwhile = [] {};
  std::optional<Decimal64> answer = Decimal64::parse("100");
  int sends = 0;
  static constexpr SellableBasis sellable_inquiry_basis() {
    return {SellableBasis::Coverage::WHOLE_HOLDING, SellableBasis::RestingTreatment::DEDUCT, false};
  }
  std::optional<Decimal64> sellable_quantity(const InstrumentId&) {
    meanwhile();
    return answer;
  }
  std::optional<OrderRef<runner::DryTag>> last_ref() const {
    OrderRef<runner::DryTag> ref;
    ref.primary_ = std::to_string(sends);
    return ref;
  }
  runner::SendOutcome place(const strategy::PlannedOrder&) {
    ++sends;
    return runner::SendOutcome::ACCEPTED;
  }
  runner::SendOutcome cancel(const WorkingOrder<runner::DryTag>&) {
    return runner::SendOutcome::ACCEPTED;
  }
};

/** Capabilities of a broker that lists working orders. */
struct ListsWorkingOrders : strategy::NoCaps {
  static constexpr bool has_working_orders = true;
};

/** Arranges a runner with reference data, an open market, and a last price. */
template <typename R>
void arrange(R& dry) {
  dry.context().set_instrument(samsung_reference());
  dry.context().set_phase(strategy::MarketPhase::OPEN);
  dry.context().set_last_price(samsung(), Decimal64::parse("70000"));
}

/** Sells the same instrument twice in one pass, each order fitting the sellable quantity alone. */
struct SellTwice {
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    for (int i = 0; i < 2; ++i) {
      ctx.submit(
        strategy::OrderIntent::market(
          bar.instrument_, OrderSide::SELL, strategy::SizeSpec::quantity(Decimal64::parse("60"))
        )
      );
    }
  }
};

} // namespace

TEST_CASE("the same reference cancelled twice by the strategy is one request") {
  using Tag = runner::DryRunner<CancelSameRefTwice>::Tag;
  runner::DryRunner<CancelSameRefTwice> dry;
  arrange(dry);

  strategy::Portfolio<Tag> portfolio;
  WorkingOrder<Tag> working;
  working.order_.instrument_ = samsung();
  working.order_.side_ = OrderSide::BUY;
  working.order_.status_ = OrderStatus::PENDING;
  working.order_.quantity_ = Decimal64::parse("4");
  working.order_.execution_.filled_quantity_ = Decimal64::parse("0");
  working.ref_ = OrderRef<Tag>{"0001", ""};
  portfolio.working_.push_back(working);
  dry.context().set_portfolio(portfolio);

  const auto report = dry.feed(bar_at(10, "70000"));
  REQUIRE(report.would_cancel_.size() == 1);
}

TEST_CASE("a second sell in one pass is sized against the first and not the same snapshot") {
  strategy::RiskLimits limits;
  limits.enforce_sellable_quantity_ = true;
  runner::DryRunner<SellTwice> dry(SellTwice{}, limits);
  arrange(dry);

  strategy::Portfolio<runner::DryRunner<SellTwice>::Tag> portfolio;
  HoldingPosition held;
  held.instrument_ = samsung();
  held.quantity_ = Decimal64::parse("100");
  held.sellable_quantity_ = Decimal64::parse("100");
  portfolio.positions_.push_back(held);
  // An unstated basis would refuse the sell.
  portfolio.sellable_basis_ = SellableBasis{
    SellableBasis::Coverage::WHOLE_HOLDING,
    SellableBasis::RestingTreatment::DEDUCT,
    false,
  };
  dry.context().set_portfolio(portfolio);

  const auto report = dry.feed(bar_at(10, "70000"));

  REQUIRE(report.would_place_.size() == 1);
  REQUIRE(report.would_place_[0].quantity_ == Decimal64::parse("60"));
  REQUIRE(report.refused_.size() == 1);
  REQUIRE(report.refused_[0].reason_ == strategy::GuardReason::QUANTITY_NOT_SELLABLE);
  REQUIRE(report.refused_[0].limit_ == Decimal64::parse("100"));
  REQUIRE(report.refused_[0].attempted_ == Decimal64::parse("120"));
}

TEST_CASE("a pass is checked against the portfolio as it stood before a sellable inquiry") {
  // The executor publishes a portfolio that lists no working order, before holdings account for the sixty sent.
  const bool answers = GENERATE(true, false);
  runner::Runner<SellSixty, ListsWorkingOrders, runner::DryTag, InquiringExecutor> live;
  arrange(live);
  strategy::Portfolio<runner::DryTag> portfolio;
  HoldingPosition held;
  held.instrument_ = samsung();
  held.quantity_ = Decimal64::parse("100");
  portfolio.positions_.push_back(held);
  const auto first = bar_at(10, "70000");
  portfolio.as_of_ = first.bar_.timestamp_;
  live.context().set_portfolio(portfolio);
  REQUIRE(live.feed(first).would_place_.size() == 1);

  auto after = live.context().portfolio();
  REQUIRE(after.working_.size() == 1);
  after.positions_[0].sellable_quantity_.reset();
  live.context().set_portfolio(after);
  if (!answers) {
    live.executor().answer = std::nullopt;
  }
  live.executor().meanwhile = [&] {
    auto listed = after;
    listed.working_.clear();
    listed.positions_[0].sellable_quantity_ = Decimal64::parse("100");
    live.context().set_portfolio(std::move(listed));
  };

  const auto report = live.feed(bar_at(11, "70000"));
  CHECK(report.would_place_.empty());
  CHECK(live.executor().sends == 1);
  REQUIRE(report.refused_.size() == 1);
  if (answers) {
    CHECK(report.refused_[0].reason_ == strategy::GuardReason::QUANTITY_NOT_SELLABLE);
    CHECK(report.refused_[0].attempted_ == Decimal64::parse("120"));
  }
}

TEST_CASE("an unresolved position refuses the exposure ceiling rather than being left out") {
  // The candidate's own instrument is always resolvable here; another holding may not be.
  strategy::RiskLimits limits;
  limits.max_gross_exposure_ = Decimal64::parse("10000000");
  runner::DryRunner<BuyEachBar> dry(BuyEachBar{}, limits);
  using Tag = runner::DryRunner<BuyEachBar>::Tag;
  arrange(dry);

  strategy::Portfolio<Tag> portfolio;
  HoldingPosition unknown;
  // Registered nowhere, and carrying no mark of its own.
  unknown.instrument_ = InstrumentId{Country::KR, Venue::COMBINED, "000660"};
  unknown.quantity_ = Decimal64::parse("10");
  portfolio.positions_.push_back(unknown);
  dry.context().set_portfolio(portfolio);

  const auto report = dry.feed(bar_at(10, "70000"));
  REQUIRE(report.would_place_.empty());
  REQUIRE(report.refused_.size() == 1);
  REQUIRE(report.refused_[0].reason_ == strategy::GuardReason::VALUE_NOT_KNOWN);
}

TEST_CASE("a strategy defining one handler is driven without the others existing") {
  runner::DryRunner<StartOnly> dry;
  arrange(dry);

  REQUIRE(dry.start().quiet());
  REQUIRE(dry.strategy().started_);
  REQUIRE(dry.feed(bar_at(10, "70000")).quiet());
  REQUIRE(dry.stop().quiet());
}

namespace {

/** Counts its starts and asks for a position each time. */
struct CountsStarts {
  int starts_{0};

  template <class Ctx>
  void on_start(Ctx& ctx) {
    ++starts_;
    strategy::TargetPosition target;
    target.instrument_ = samsung();
    target.target_quantity_ = Decimal64::parse("10");
    ctx.submit(target);
  }
};

} // namespace

TEST_CASE("a runner starts its strategy once") {
  runner::DryRunner<CountsStarts> dry;
  arrange(dry);
  CHECK_FALSE(dry.started());

  const auto first = dry.start();
  CHECK(dry.started());
  CHECK(first.would_place_.size() == 1);
  CHECK(dry.start().quiet());
  CHECK(dry.strategy().starts_ == 1);
}

TEST_CASE("the probe does not learn the broker's convention from this runner's own reservation") {
  // The accepted sell is kept as a row of the runner's own, which moves the resting quantity.
  strategy::RiskLimits limits;
  limits.enforce_sellable_quantity_ = true;
  runner::DryRunner<SellSixty> dry(SellSixty{}, limits);
  arrange(dry);
  dry.probe_sellable_convention();

  strategy::Portfolio<runner::DryRunner<SellSixty>::Tag> portfolio;
  HoldingPosition held;
  held.instrument_ = samsung();
  held.quantity_ = Decimal64::parse("100");
  held.sellable_quantity_ = Decimal64::parse("100");
  portfolio.positions_.push_back(held);
  // An unstated basis would refuse the sell.
  portfolio.sellable_basis_ = SellableBasis{
    SellableBasis::Coverage::WHOLE_HOLDING,
    SellableBasis::RestingTreatment::DEDUCT,
    false,
  };
  dry.context().set_portfolio(portfolio);

  dry.feed(bar_at(10, "70000")); // sells sixty, and reserves it
  dry.feed(bar_at(11, "70000")); // observes a portfolio carrying that reservation

  REQUIRE(dry.sellable_convention().overall().total() == 0);
  REQUIRE(dry.sellable_convention().verdict() == strategy::SellableConvention::UNDETERMINED);

  // The broker's own report: sixty rests, and its sellable figure drops by sixty.
  strategy::Portfolio<runner::DryRunner<SellSixty>::Tag> polled;
  polled.positions_.push_back(held);
  // The probe compares only readings with the same stated basis.
  polled.sellable_basis_ = SellableBasis{
    SellableBasis::Coverage::WHOLE_HOLDING,
    SellableBasis::RestingTreatment::DEDUCT,
    false,
  };
  dry.context().set_portfolio(polled);
  dry.feed(bar_at(12, "70000"));

  auto reported = polled;
  reported.positions_[0].sellable_quantity_ = Decimal64::parse("40");
  WorkingOrder<runner::DryRunner<SellSixty>::Tag> broker_row;
  broker_row.order_.instrument_ = samsung();
  broker_row.order_.side_ = OrderSide::SELL;
  broker_row.order_.status_ = OrderStatus::PENDING;
  broker_row.order_.quantity_ = Decimal64::parse("60");
  broker_row.order_.execution_.filled_quantity_ = Decimal64::parse("0");
  broker_row.ref_ = OrderRef<runner::DryRunner<SellSixty>::Tag>{"0001", ""};
  reported.working_.push_back(broker_row);
  dry.context().set_portfolio(reported);
  dry.observe_sellable_convention();

  REQUIRE(dry.sellable_convention().overall().net_ == 1);
}

TEST_CASE("two identities sharing a symbol keep their own bands") {
  runner::DryRunner<LimitAt80k> dry;
  arrange(dry);
  dry.allow_unbounded_price_limits_age();
  Instrument on_nxt = samsung_reference();
  on_nxt.id_.venue_ = Venue::NXT;
  dry.context().set_instrument(on_nxt);

  PriceLimits combined;
  combined.upper_ = Decimal64::parse("71000");
  dry.set_price_limits(samsung(), combined);
  PriceLimits nxt;
  nxt.upper_ = Decimal64::parse("72000");
  dry.set_price_limits(on_nxt.id_, nxt);

  const auto report = dry.feed(bar_at(10, "70000"));
  REQUIRE(report.would_place_.size() == 1);
  CHECK(report.would_place_[0].price_ == std::optional<Decimal64>(Decimal64::parse("71000")));
}

TEST_CASE("an order a guard refused while carrying an unclamped price is counted too") {
  // The withheld ceiling leaves 80,000, over the notional limit; the band's 71,000 would pass.
  strategy::RiskLimits limits;
  limits.max_order_notional_ = Decimal64::parse("75000");
  runner::DryRunner<LimitAt80k> dry(LimitAt80k{}, limits);
  arrange(dry);
  PriceLimits band;
  band.upper_ = Decimal64::parse("71000");
  dry.set_price_limits(samsung(), band);

  const auto report = dry.feed(bar_at(10, "70000"));
  CHECK(report.would_place_.empty());
  REQUIRE(report.refused_.size() == 1);
  CHECK(report.refused_[0].reason_ == strategy::GuardReason::ORDER_NOTIONAL_TOO_LARGE);
  CHECK(dry.unclamped_orders_refused() == 1);
  CHECK(dry.unclamped_orders_rejected() == 0);
}

TEST_CASE("a band dated after the instant it is aged at is not applied") {
  // The clock goes backwards, so the age is negative and would pass every maximum.
  runner::DryRunner<LimitAt80k> dry;
  arrange(dry);
  dry.set_maximum_price_limits_age(std::chrono::hours(12));
  dry.set_observed_at(utc(2026, 3, 20, 6, 30));
  PriceLimits band;
  band.upper_ = Decimal64::parse("71000");
  dry.set_price_limits(samsung(), band);
  dry.set_observed_at(utc(2026, 3, 10, 6, 30));

  const auto report = dry.feed(bar_at(10, "70000"));
  REQUIRE(report.would_place_.size() == 1);
  CHECK(report.would_place_[0].price_ == std::optional<Decimal64>(Decimal64::parse("80000")));
  CHECK(dry.price_bands_withheld() == 1);
}

namespace {

/**
 * An executor-shaped type with a `last_error()` that is not a `BrokerError`.
 *
 * It is never instantiated as an executor -- only the trait is asked about it -- so it carries no
 * more than the one method under test. A strict build rejects an unused constant, which is why
 * `reaches_a_broker` is not here.
 */
struct UnrelatedLastError {
  const std::optional<std::string>& last_error() const noexcept {
    return last_error_;
  }
  std::optional<std::string> last_error_;
};

} // namespace

/** An executor that refuses every order and may or may not say why. */
struct SilentRejector {
  static constexpr bool reaches_a_broker = true;

  runner::SendOutcome place(const strategy::PlannedOrder&) {
    return runner::SendOutcome::REJECTED;
  }

  /** Never reached here, and required because `Runner` compiles the withdrawal path unconditionally. */
  runner::SendOutcome cancel(const WorkingOrder<runner::DryTag>&) {
    return runner::SendOutcome::ACCEPTED;
  }

  const std::optional<BrokerError>& last_error() const noexcept {
    return last_error_;
  }

  std::optional<BrokerError> last_error_;
};

TEST_CASE("a refusal that says nothing does not inherit the last one's account") {
  // A binding may answer `REJECTED` and state nothing.
  using Refusing = runner::Runner<HoldTen, strategy::NoCaps, runner::DryTag, SilentRejector>;
  SilentRejector executor;
  BrokerError first;
  first.broker_code_ = "SPOKE";
  first.message_ = "the broker explained itself";
  executor.last_error_ = first;

  Refusing runner_instance(HoldTen{}, {}, 512, executor);
  arrange(runner_instance);
  // This executor reaches a broker, so the runner requires an account it has read.
  strategy::Portfolio<runner::DryTag> known;
  known.as_of_ = utc(2026, 3, 10, 6, 30);
  runner_instance.context().set_portfolio(known);

  runner_instance.feed(bar_at(10, "70000"));
  REQUIRE(runner_instance.last_broker_refusal().has_value());
  CHECK(runner_instance.last_broker_refusal()->code_ == "SPOKE");

  runner_instance.executor().last_error_.reset();
  runner_instance.feed(bar_at(11, "70000"));

  CHECK(runner_instance.orders_broker_refused() == 2);
  CHECK_FALSE(runner_instance.last_broker_refusal().has_value());
}

TEST_CASE("the refusal record is detected by shape, not by a method's name") {
  STATIC_REQUIRE(runner::runner_detail::states_last_error<UnrelatedLastError>::value == false);
}

TEST_CASE("each way an instruction fails is counted apart from the others") {
  SECTION("reconciliation could not build it") {
    // No reference data, so neither the tick grid nor the lot size is known.
    runner::DryRunner<HoldTen> dry;
    dry.context().set_phase(strategy::MarketPhase::OPEN);
    dry.context().set_last_price(samsung(), Decimal64::parse("70000"));

    const auto report = dry.feed(bar_at(10, "70000"));
    REQUIRE(report.rejected_.size() == 1);
    CHECK(dry.orders_unbuildable() == 1);
    REQUIRE(dry.last_unbuildable().has_value());
    CHECK(dry.last_unbuildable()->reason_ == report.rejected_.front().reason_);
    CHECK(dry.orders_guard_refused() == 0);
    CHECK(dry.orders_broker_refused() == 0);
    CHECK(dry.orders_binding_refused() == 0);
    CHECK(dry.orders_indeterminate() == 0);
    CHECK(dry.orders_reconcile_withheld() == 0);
  }

  SECTION("a guard refused it") {
    strategy::RiskLimits limits;
    limits.max_order_notional_ = Decimal64::parse("1");
    runner::DryRunner<HoldTen> dry(HoldTen{}, limits);
    arrange(dry);

    const auto report = dry.feed(bar_at(10, "70000"));
    REQUIRE(report.refused_.size() == 1);
    CHECK(dry.orders_guard_refused() == 1);
    CHECK(dry.orders_unbuildable() == 0);
    CHECK(dry.orders_broker_refused() == 0);
  }

  SECTION("a plan held back for want of an account is counted apart") {
    runner::DryRunner<HoldTen> dry;
    arrange(dry);
    dry.require_known_portfolio(true);

    const auto report = dry.feed(bar_at(10, "70000"));
    REQUIRE(report.withheld_plans_.size() == 1);
    CHECK(dry.plans_withheld() == 1);
    CHECK(dry.orders_unbuildable() == 0);
    CHECK(dry.orders_guard_refused() == 0);
  }

  SECTION("a clean run counts nothing at all") {
    runner::DryRunner<HoldTen> dry;
    arrange(dry);

    const auto report = dry.feed(bar_at(10, "70000"));
    REQUIRE(report.would_place_.size() == 1);
    CHECK(dry.orders_unbuildable() == 0);
    CHECK(dry.orders_guard_refused() == 0);
    CHECK(dry.orders_broker_refused() == 0);
    CHECK(dry.orders_binding_refused() == 0);
    CHECK(dry.orders_indeterminate() == 0);
    CHECK(dry.orders_reconcile_withheld() == 0);
    CHECK(dry.plans_withheld() == 0);
    CHECK(dry.instructions_unavailable() == 0);
    CHECK_FALSE(dry.last_broker_refusal().has_value());
  }
}

TEST_CASE("the log is bounded, so a long session cannot grow it without limit") {
  runner::Context<runner::DryRunner<HoldTen>::Tag, strategy::NoCaps> context;
  for (int at = 0; at < 5000; ++at) {
    context.log().note("line");
  }
  REQUIRE(context.log().lines().size() <= 4096);

  const auto taken = context.log().take();
  REQUIRE_FALSE(taken.empty());
  REQUIRE(context.log().lines().empty());
}

TEST_CASE("the runner caches bars as a contiguous series an indicator can read") {
  runner::DryRunner<HoldTen> dry(HoldTen{}, {}, 8);
  arrange(dry);

  for (int day = 10; day < 16; ++day) {
    dry.feed(bar_at(day, "70000"));
  }

  const auto* series = dry.context().bars(samsung(), BarInterval{1, BarUnit::DAY});
  REQUIRE(series != nullptr);
  REQUIRE(series->size() == 6);
  const auto closes = series->column(analytics::BarField::CLOSE);
  REQUIRE(closes.size() == 6);
  REQUIRE(closes[5] == 70000.0);

  REQUIRE(dry.context().bars(InstrumentId{Country::KR, Venue::COMBINED, "000660"}) == nullptr);
}

namespace {

using runner::IndeterminacyLedger;
using runner::SendOutcome;
using runner::WithheldReason;

/** An executor that reports a chosen outcome, so the failure paths are reachable without a broker. */
template <typename Tag>
class ScriptedExecutor {
public:
  /** A double reaches no broker, so it is exempt from having to have read the account. */
  static constexpr bool reaches_a_broker = false;
  SendOutcome place(const strategy::PlannedOrder& order) {
    placed_.push_back(order);
    return place_outcome_;
  }

  SendOutcome cancel(const WorkingOrder<Tag>& working) {
    canceled_.push_back(working.ref_);
    return cancel_outcome_;
  }

  const std::vector<strategy::PlannedOrder>& placed() const noexcept {
    return placed_;
  }
  const std::vector<OrderRef<Tag>>& canceled() const noexcept {
    return canceled_;
  }

  SendOutcome place_outcome_{SendOutcome::ACCEPTED};
  SendOutcome cancel_outcome_{SendOutcome::ACCEPTED};

private:
  std::vector<strategy::PlannedOrder> placed_;
  std::vector<OrderRef<Tag>> canceled_;
};

/** Cancels a reference the portfolio does not hold, to show it being reported rather than sent. */
struct CancelGhost {
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent&) {
    ctx.cancel(OrderRef<runner::DryTag>{"never-seen", ""}, "ghost");
  }
};

using ScriptedRunner = runner::Runner<HoldTen, strategy::NoCaps, runner::DryTag, ScriptedExecutor<runner::DryTag>>;

/** Targets zero in Samsung on every bar, so the closing path is reachable with a scripted outcome. */
struct FlattenSamsung {
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent&) {
    strategy::TargetPosition target;
    target.instrument_ = samsung();
    target.target_quantity_ = Decimal64::parse("0");
    target.tag_ = "flatten";
    ctx.submit(target);
  }
};

using FlattenRunner =
  runner::Runner<FlattenSamsung, strategy::NoCaps, runner::DryTag, ScriptedExecutor<runner::DryTag>>;

/** A hundred Samsung held, stamped now, which the close below reduces to flat. */
strategy::Portfolio<runner::DryTag> holding_a_hundred() {
  strategy::Portfolio<runner::DryTag> portfolio;
  HoldingPosition position;
  position.instrument_ = samsung();
  position.quantity_ = Decimal64::parse("100");
  portfolio.positions_.push_back(position);
  return portfolio;
}

} // namespace

TEST_CASE("a close that never left the process is not counted") {
  FlattenRunner runner_instance;
  arrange(runner_instance);
  runner_instance.context().set_phase(strategy::MarketPhase::CLOSED);
  runner_instance.context().set_portfolio(holding_a_hundred());
  runner_instance.executor().place_outcome_ = SendOutcome::REFUSED_LOCALLY;

  runner_instance.feed(bar_at(10, "70000"));

  REQUIRE(runner_instance.sends_outside_permitted_phase() == 0);
}

TEST_CASE("a broker refusal needs no reconciliation, because it is an answer") {
  ScriptedRunner dry;
  arrange(dry);
  dry.executor().place_outcome_ = SendOutcome::REJECTED;

  const auto report = dry.feed(bar_at(10, "70000"));
  REQUIRE(report.would_place_.empty());
  REQUIRE_FALSE(report.rejected_.empty());
  REQUIRE(dry.ledger().empty());

  dry.executor().place_outcome_ = SendOutcome::ACCEPTED;
  REQUIRE(dry.feed(bar_at(11, "70000")).would_place_.size() == 1);
}

TEST_CASE("a withheld order is never handed to the executor at all") {
  ScriptedRunner dry;
  arrange(dry);
  dry.ledger().mark(samsung(), "earlier failure");

  const auto report = dry.feed(bar_at(10, "70000"));
  REQUIRE(report.withheld_.size() == 1);
  REQUIRE(dry.executor().placed().empty());
}

TEST_CASE("every send outcome and withheld reason has a stable name") {
  REQUIRE(runner::send_outcome_name(SendOutcome::ACCEPTED) == "accepted");
  REQUIRE(runner::send_outcome_name(SendOutcome::REJECTED) == "rejected");
  REQUIRE(runner::send_outcome_name(SendOutcome::INDETERMINATE) == "indeterminate");
  REQUIRE(runner::withheld_reason_name(WithheldReason::RECONCILE_REQUIRED) == "reconcile_required");
}

TEST_CASE("every error category is classified by whether the order might exist") {
  const auto classify = [](ErrorCategory category, int status = 0) {
    BrokerError error;
    error.category_ = category;
    error.http_status_ = status;
    return runner::outcome_of(error);
  };

  // Whether the bytes arrived is unknown.
  REQUIRE(classify(ErrorCategory::TRANSPORT) == SendOutcome::INDETERMINATE);
  // A local deadline or a closing session: the request may already have gone out.
  REQUIRE(classify(ErrorCategory::CANCELLED) == SendOutcome::INDETERMINATE);
  // The reply could not be parsed, and may have been an acknowledgement.
  REQUIRE(classify(ErrorCategory::PROTOCOL) == SendOutcome::INDETERMINATE);
  REQUIRE(classify(ErrorCategory::HTTP, 500) == SendOutcome::INDETERMINATE);
  REQUIRE(classify(ErrorCategory::HTTP, 503) == SendOutcome::INDETERMINATE);

  REQUIRE(classify(ErrorCategory::HTTP, 400) == SendOutcome::REJECTED);
  REQUIRE(classify(ErrorCategory::HTTP, 404) == SendOutcome::REJECTED);
  REQUIRE(classify(ErrorCategory::AUTHENTICATION) == SendOutcome::REJECTED);
  REQUIRE(classify(ErrorCategory::RATE_LIMIT) == SendOutcome::REJECTED);
  REQUIRE(classify(ErrorCategory::INVALID_ARGUMENT) == SendOutcome::REJECTED);
}

TEST_CASE("a cancellation naming an order the snapshot does not hold is reported, not sent blind") {
  using Tag = runner::DryTag;
  using Tag = runner::DryTag;
  runner::Runner<CancelGhost, strategy::NoCaps, Tag, ScriptedExecutor<Tag>> dry;
  arrange(dry);

  const auto report = dry.feed(bar_at(10, "70000"));
  REQUIRE(report.unresolved_cancel_.size() == 1);
  REQUIRE(report.would_cancel_.empty());
  REQUIRE(dry.executor().canceled().empty());
}

namespace {

/** A portfolio carrying one resting sell, stamped or not as the case under test needs. */
strategy::Portfolio<runner::DryTag> resting_sell(bool stamped) {
  strategy::Portfolio<runner::DryTag> portfolio;
  if (stamped) {
    portfolio.as_of_ = utc(2026, 3, 10, 6, 30);
  }
  WorkingOrder<runner::DryTag> working;
  working.order_.instrument_ = samsung();
  working.order_.side_ = OrderSide::SELL;
  working.order_.status_ = OrderStatus::PENDING;
  working.order_.quantity_ = Decimal64::parse("10");
  working.order_.execution_.filled_quantity_ = Decimal64::parse("0");
  working.ref_ = OrderRef<runner::DryTag>{"0001", ""};
  portfolio.working_.push_back(working);
  return portfolio;
}

/** Wants to be flat, so its plan is a withdrawal and nothing else. */
struct FlatTargetStrategy {
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    strategy::TargetPosition target;
    target.instrument_ = bar.instrument_;
    target.target_quantity_ = Decimal64::parse("0");
    target.tag_ = "exit";
    ctx.submit(target);
  }
};

} // namespace

TEST_CASE("a plan derived from an account never read is withheld whole, and says so") {
  runner::DryRunner<FlatTargetStrategy> dry;
  arrange(dry);
  dry.context().set_portfolio(resting_sell(/*stamped=*/false));

  const auto report = dry.feed(bar_at(10, "70000"));

  REQUIRE(report.withheld_plans_.size() == 1);
  const auto& withheld = report.withheld_plans_.front();
  CHECK(withheld.reason_ == runner::WithheldPlanReason::PORTFOLIO_ABSENT);
  CHECK(withheld.instrument_ == samsung());
  CHECK(withheld.tag_ == "exit");
  REQUIRE(withheld.not_canceled_.size() == 1);
  CHECK(withheld.not_canceled_.front() == OrderRef<runner::DryTag>{"0001", ""});
  // A target of zero against an apparently flat account plans no placement at all.
  CHECK(withheld.not_placed_ == 0);
  CHECK(report.would_cancel_.empty());
  CHECK(report.would_place_.empty());
  CHECK_FALSE(report.quiet());
}

TEST_CASE("a plan is withheld when a hold would refuse the replacement it depends on") {
  runner::DryRunner<FlatTargetStrategy> dry;
  arrange(dry);
  dry.context().set_portfolio(resting_sell(/*stamped=*/true));
  dry.guard().halt(strategy::HaltReason::BUYING_POWER_UNREAD);

  const auto report = dry.feed(bar_at(10, "70000"));

  REQUIRE(report.withheld_plans_.size() == 1);
  CHECK(report.withheld_plans_.front().reason_ == runner::WithheldPlanReason::PLACEMENT_HELD);
  CHECK(report.withheld_plans_.front().detail_ == "buying_power_unread");
  CHECK(report.would_cancel_.empty());
}

TEST_CASE("a plan derived from a snapshot past the stated age is withheld") {
  runner::DryRunner<FlatTargetStrategy> dry;
  arrange(dry);
  auto portfolio = resting_sell(/*stamped=*/true);
  portfolio.as_of_ = utc(2026, 3, 1, 6, 30);
  dry.context().set_portfolio(portfolio);
  dry.set_maximum_portfolio_age(std::chrono::minutes(5));

  const auto report = dry.feed(bar_at(10, "70000"));

  REQUIRE(report.withheld_plans_.size() == 1);
  CHECK(report.withheld_plans_.front().reason_ == runner::WithheldPlanReason::PORTFOLIO_STALE);
  CHECK(report.would_cancel_.empty());
}

namespace {

/** Withdraws the first resting row by name, which is the instruction a plan never derived. */
struct WithdrawsOne {
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent&) {
    const auto& working = ctx.portfolio().working_;
    if (!working.empty()) {
      ctx.cancel(working.front().ref_, "bye");
    }
  }
};

} // namespace

TEST_CASE("a named withdrawal survives a hold that only means the runner is uninformed") {
  runner::DryRunner<WithdrawsOne> dry;
  arrange(dry);
  dry.context().set_portfolio(resting_sell(/*stamped=*/false));

  auto uninformed = GENERATE(
    strategy::HaltReason::ORDER_LIST_UNREAD, strategy::HaltReason::PORTFOLIO_ABSENT,
    strategy::HaltReason::PORTFOLIO_STALE, strategy::HaltReason::BUYING_POWER_UNREAD, strategy::HaltReason::POLL_FAILING
  );
  dry.guard().halt(uninformed);

  const auto report = dry.feed(bar_at(10, "70000"));

  CAPTURE(strategy::halt_reason_name(uninformed));
  REQUIRE(report.would_cancel_.size() == 1);
  CHECK(report.refused_cancel_.empty());
  CHECK(report.unavailable_cancel_.empty());
  CHECK(report.unresolved_cancel_.empty());
}

TEST_CASE("every halt reason has a name, and the count matches the enumerators") {
  const std::array<strategy::HaltReason, strategy::halt_reason_count> all{
    strategy::HaltReason::OPERATOR,
    strategy::HaltReason::LOCAL_FAILURE,
    strategy::HaltReason::STOPPING,
    strategy::HaltReason::ORDER_LIST_UNREAD,
    strategy::HaltReason::PORTFOLIO_ABSENT,
    strategy::HaltReason::PORTFOLIO_STALE,
    strategy::HaltReason::BUYING_POWER_UNREAD,
    strategy::HaltReason::POLL_FAILING,
  };
  for (std::size_t index = 0; index < all.size(); ++index) {
    CAPTURE(index);
    // `blocking_reason` depends on the declaration order.
    CHECK(static_cast<std::size_t>(all[index]) == index);
    CHECK(strategy::halt_reason_name(all[index]) != "unknown");
  }
  CHECK(strategy::halt_reason_name(strategy::HaltReason::PORTFOLIO_ABSENT) == "portfolio_absent");
  CHECK(runner::withheld_plan_reason_name(runner::WithheldPlanReason::PLACEMENT_HELD) == "placement_held");
}

TEST_CASE("a context finds an instrument's reference data and last price by its whole id", "[runner][context]") {
  runner::Context<runner::DryTag, strategy::NoCaps> ctx;
  const InstrumentId combined{Country::KR, Venue::COMBINED, "005930"};
  const InstrumentId krx{Country::KR, Venue::KRX, "005930"};
  const InstrumentId abroad{Country::US, Venue::COMBINED, "005930"};

  CHECK_FALSE(ctx.instrument(combined).has_value());
  CHECK_FALSE(ctx.last_price(combined).has_value());

  // The same symbol at another venue or in another country is another instrument.
  auto reference = samsung_reference();
  ctx.set_instrument(reference);
  ctx.set_last_price(combined, Decimal64::parse("70000"));
  REQUIRE(ctx.instrument(combined).has_value());
  CHECK(ctx.instrument(combined)->currency_ == Currency{"KRW"});
  CHECK_FALSE(ctx.instrument(krx).has_value());
  CHECK_FALSE(ctx.instrument(abroad).has_value());
  CHECK_FALSE(ctx.last_price(krx).has_value());
  CHECK_FALSE(ctx.last_price(abroad).has_value());

  auto other = reference;
  other.id_ = abroad;
  other.currency_ = Currency{"USD"};
  ctx.set_instrument(other);
  ctx.set_last_price(abroad, Decimal64::parse("12.5"));
  CHECK(ctx.instrument(combined)->currency_ == Currency{"KRW"});
  CHECK(ctx.instrument(abroad)->currency_ == Currency{"USD"});
  CHECK(*ctx.last_price(combined) == Decimal64::parse("70000"));
  CHECK(*ctx.last_price(abroad) == Decimal64::parse("12.5"));

  for (int at = 0; at < 2000; ++at) {
    auto more = reference;
    more.id_ = InstrumentId{Country::KR, Venue::COMBINED, "S" + std::to_string(at)};
    ctx.set_instrument(more);
    ctx.set_last_price(more.id_, Decimal64(at, 0));
  }
  CHECK(ctx.instrument(combined)->lot_size_ == Decimal64::parse("1"));
  CHECK(ctx.instrument(abroad)->currency_ == Currency{"USD"});
  reference.lot_size_ = Decimal64::parse("10");
  ctx.set_instrument(reference);
  CHECK(ctx.instrument(combined)->lot_size_ == Decimal64::parse("10"));
  CHECK(*ctx.last_price(InstrumentId{Country::KR, Venue::COMBINED, "S1999"}) == Decimal64(1999, 0));
  ctx.set_last_price(combined, Decimal64::parse("71000"));
  CHECK(*ctx.last_price(combined) == Decimal64::parse("71000"));
}

namespace {

/** @brief How a cancellation changes the portfolio its runner shows. */
enum class OnCancel { SWAP_ROWS, DROP_FIRST_ROW };

/** @brief Records what it places; its cancellation rewrites the context's position rows. */
struct RewritesOnCancel {
  static constexpr bool reaches_a_broker = false;
  runner::Context<runner::DryTag, strategy::NoCaps>* context_{nullptr};
  OnCancel how_{OnCancel::SWAP_ROWS};
  std::vector<strategy::PlannedOrder> placed_;

  runner::SendOutcome place(const strategy::PlannedOrder& order) {
    placed_.push_back(order);
    return runner::SendOutcome::ACCEPTED;
  }
  runner::SendOutcome cancel(const WorkingOrder<runner::DryTag>&) {
    auto portfolio = context_->portfolio();
    if (how_ == OnCancel::SWAP_ROWS) {
      std::swap(portfolio.positions_[0], portfolio.positions_[1]);
    } else {
      portfolio.positions_.erase(portfolio.positions_.begin());
    }
    context_->set_portfolio(std::move(portfolio));
    return runner::SendOutcome::ACCEPTED;
  }
};

InstrumentId named(const char* symbol) {
  return InstrumentId{Country::KR, Venue::COMBINED, symbol};
}

/** @brief Cancels its order in A, then states 110 of A once and 100 of B fifteen times: enough to index the rows. */
struct CancelsThenTargets {
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent&) {
    ctx.cancel(OrderRef<typename Ctx::Broker>{"0001", ""});
    const auto hold = [&ctx](const char* symbol, const char* quantity) {
      strategy::TargetPosition target;
      target.instrument_ = named(symbol);
      target.target_quantity_ = Decimal64::parse(quantity);
      target.tag_ = "test";
      ctx.submit(target);
    };
    hold("A", "110");
    for (int k = 0; k < 15; ++k) {
      hold("B", "100");
    }
  }
};

} // namespace

TEST_CASE("a pass plans from the portfolio as an executor's cancellation left it") {
  // The executor's cancellation replaces the portfolio the pass has already indexed.
  for (const auto how : {OnCancel::SWAP_ROWS, OnCancel::DROP_FIRST_ROW}) {
    INFO((how == OnCancel::SWAP_ROWS ? "rows swapped" : "first row dropped"));
    strategy::RiskLimits limits;
    limits.permitted_phases_ = std::nullopt;
    runner::Runner<CancelsThenTargets, strategy::NoCaps, runner::DryTag, RewritesOnCancel> run(
      CancelsThenTargets{}, limits
    );
    run.executor().context_ = &run.context();
    run.executor().how_ = how;
    for (const char* symbol : {"A", "B"}) {
      auto reference = samsung_reference();
      reference.id_ = named(symbol);
      run.context().set_instrument(reference);
      run.context().set_last_price(named(symbol), Decimal64::parse("70000"));
    }
    run.context().set_phase(strategy::MarketPhase::OPEN);
    strategy::Portfolio<runner::DryTag> portfolio;
    HoldingPosition a;
    a.instrument_ = named("A");
    a.quantity_ = Decimal64::parse("10");
    HoldingPosition b;
    b.instrument_ = named("B");
    b.quantity_ = Decimal64::parse("100");
    portfolio.positions_ = {a, b};
    WorkingOrder<runner::DryTag> working;
    working.order_.instrument_ = named("A");
    working.order_.side_ = OrderSide::BUY;
    working.order_.type_ = OrderType::LIMIT;
    working.order_.status_ = OrderStatus::PENDING;
    working.order_.quantity_ = Decimal64::parse("1");
    working.order_.execution_.filled_quantity_ = Decimal64::parse("0");
    working.ref_ = OrderRef<runner::DryTag>{"0001", ""};
    portfolio.working_.push_back(working);
    run.context().set_portfolio(portfolio);

    run.feed(bar_at(10, "70000"));
    const auto& placed = run.executor().placed_;
    // The cancelled buy of 1 is still listed. Swapped, A holds 10: buy 99. Dropped, A holds nothing: buy 109.
    REQUIRE(placed.size() == 1);
    CHECK(placed[0].instrument_ == named("A"));
    CHECK(placed[0].side_ == OrderSide::BUY);
    CHECK(placed[0].quantity_ == Decimal64::parse(how == OnCancel::SWAP_ROWS ? "99" : "109"));
  }
}

TEST_CASE("a cached series stays where it is as more instruments and intervals are cached") {
  runner::Context<runner::DryTag, strategy::NoCaps> context(8);
  const auto bar_for = [](const InstrumentId& id, BarInterval interval, int minute, const char* close) {
    Bar bar;
    bar.timestamp_ = utc(2026, 3, 10, 1, minute);
    bar.open_ = bar.high_ = bar.low_ = bar.close_ = Decimal64::parse(close);
    bar.volume_ = Decimal64::parse("1");
    return strategy::make_bar_event(id, interval, BarStamp::CLOSE, bar);
  };
  context.record_bar(bar_for(samsung(), BarInterval{1, BarUnit::DAY}, 0, "70000"));
  const auto* daily = context.bars(samsung(), BarInterval{1, BarUnit::DAY});
  REQUIRE(daily != nullptr);
  for (int k = 0; k < 600; ++k) {
    context.record_bar(bar_for(
      InstrumentId{Country::KR, Venue::COMBINED, "N" + std::to_string(k)}, BarInterval{1, BarUnit::DAY}, 0, "100"
    ));
  }
  context.record_bar(bar_for(samsung(), BarInterval{1, BarUnit::MINUTE}, 1, "70100"));
  REQUIRE(context.bars(samsung(), BarInterval{1, BarUnit::DAY}) == daily);
  REQUIRE(daily->size() == 1);
  const auto* minute = context.bars(samsung(), BarInterval{1, BarUnit::MINUTE});
  REQUIRE(minute != nullptr);
  REQUIRE(minute != daily);
  REQUIRE(minute->size() == 1);
  REQUIRE(context.bars(samsung(), BarInterval{1, BarUnit::HOUR}) == nullptr);
  REQUIRE(context.bars(InstrumentId{Country::KR, Venue::COMBINED, "N599"}) != nullptr);
  REQUIRE(context.bars(InstrumentId{Country::KR, Venue::COMBINED, "N600"}) == nullptr);
}

TEST_CASE("a context moves without throwing") {
  using Ctx = runner::DryRunner<BuyEachBar>::Context;
  STATIC_REQUIRE(std::is_nothrow_move_assignable_v<Ctx>);
  // MSVC's maps allocate a node when move-constructed, so there it may throw.
  constexpr bool maps_move_without_throwing = std::is_nothrow_move_constructible_v<std::map<int, int>> &&
    std::is_nothrow_move_constructible_v<std::unordered_map<int, int>>;
  STATIC_REQUIRE((!maps_move_without_throwing || std::is_nothrow_move_constructible_v<Ctx>));
}

namespace {

strategy::BarEvent minute_bar(int minute) {
  Bar bar;
  bar.timestamp_ = utc(2026, 3, 10, 1, minute);
  bar.open_ = bar.high_ = bar.low_ = bar.close_ = Decimal64::parse("70000");
  bar.volume_ = Decimal64::parse("1");
  return strategy::make_bar_event(samsung(), BarInterval{1, BarUnit::MINUTE}, BarStamp::CLOSE, bar);
}

/** Says it reads no bar history; counts its bars. */
struct KeepsNoHistory {
  static constexpr bool reads_bar_history = false;
  int bars_{0};
  template <class Ctx>
  void on_bar(Ctx&, const strategy::BarEvent&) {
    ++bars_;
  }
};

/** The same, taking slices. */
struct SlicesKeepingNoHistory {
  static constexpr bool reads_bar_history = false;
  template <class Ctx>
  void on_bars(Ctx&, const strategy::BarSlice&) {}
};

/** Inherits the declaration, then reads the history from a handler that is not a bar handler. */
struct BreaksTheDeclaration : KeepsNoHistory {
  template <class Ctx>
  void on_phase(Ctx& ctx, const strategy::MarketPhase&) {
    static_cast<void>(ctx.bars(samsung()));
  }
};

/** Inherits the declaration and overrides it. */
struct ReadsAfterAll : KeepsNoHistory {
  static constexpr bool reads_bar_history = true;
};

struct DeclaresANonStatic {
  const bool reads_bar_history = false;
};
struct DeclaresAnInt {
  static constexpr int reads_bar_history = 0;
};
class DeclaresAPrivate {
  static constexpr bool reads_bar_history = false;
};
struct DeclaresAFunction {
  static constexpr bool reads_bar_history() {
    return false;
  }
};

} // namespace

TEST_CASE("reads_bar_history is read only from a public static bool and defaults to keeping history") {
  namespace detail = strategy::strategy_detail;
  STATIC_REQUIRE(runner::DryRunner<BuyEachBar>::records_bar_history);
  STATIC_REQUIRE_FALSE(runner::DryRunner<KeepsNoHistory>::records_bar_history);
  STATIC_REQUIRE_FALSE(runner::DryRunner<BreaksTheDeclaration>::records_bar_history);
  STATIC_REQUIRE(runner::DryRunner<ReadsAfterAll>::records_bar_history);
  // Declared but of another kind: found, then refused by `bar_history_policy`'s static_assert.
  STATIC_REQUIRE(detail::declares_reads_bar_history<DeclaresANonStatic>);
  STATIC_REQUIRE(detail::declares_reads_bar_history<DeclaresAnInt>);
  STATIC_REQUIRE(detail::declares_reads_bar_history<DeclaresAPrivate>);
  STATIC_REQUIRE(detail::declares_reads_bar_history<DeclaresAFunction>);
  STATIC_REQUIRE_FALSE(detail::names_static_bool_reads_bar_history<DeclaresANonStatic>::value);
  STATIC_REQUIRE_FALSE(detail::names_static_bool_reads_bar_history<DeclaresAnInt>::value);
  STATIC_REQUIRE_FALSE(detail::names_static_bool_reads_bar_history<DeclaresAPrivate>::value);
  STATIC_REQUIRE_FALSE(detail::names_static_bool_reads_bar_history<DeclaresAFunction>::value);
  STATIC_REQUIRE(detail::names_static_bool_reads_bar_history<KeepsNoHistory>::value);
}

TEST_CASE("ctx.bars throws when the runner keeps no bar history") {
  runner::DryRunner<KeepsNoHistory> dry;
  // Before any bar too: a missing history is not one not filled yet.
  CHECK_THROWS_AS(dry.context().bars(samsung(), BarInterval{1, BarUnit::MINUTE}), std::logic_error);
  dry.feed(minute_bar(1));
  CHECK(dry.strategy().bars_ == 1);
  CHECK(dry.context().last_price(samsung()) == Decimal64::parse("70000"));
  CHECK(dry.context().now() == utc(2026, 3, 10, 1, 1));
  CHECK_THROWS_AS(dry.context().bars(samsung(), BarInterval{1, BarUnit::MINUTE}), std::logic_error);
  CHECK_THROWS_AS(dry.context().record_bar(minute_bar(2)), std::logic_error);

  runner::DryRunner<BreaksTheDeclaration> breaks;
  CHECK_THROWS_AS(breaks.feed(strategy::MarketPhase::OPEN), std::logic_error);

  runner::DryRunner<ReadsAfterAll> reads;
  CHECK(reads.context().bars(samsung(), BarInterval{1, BarUnit::MINUTE}) == nullptr);
  reads.feed(minute_bar(1));
  REQUIRE(reads.context().bars(samsung(), BarInterval{1, BarUnit::MINUTE}) != nullptr);
}

TEST_CASE("a runner keeping no bar history still refuses a bar not later than its series' last") {
  const std::string later = "a series buffer observation must be later than the last";
  runner::DryRunner<KeepsNoHistory> dry;
  dry.feed(minute_bar(2));
  CHECK_THROWS_WITH(dry.feed(minute_bar(2)), later);
  CHECK_THROWS_WITH(dry.feed_warmup(minute_bar(1)), later);
  CHECK(dry.strategy().bars_ == 1);
  dry.feed_warmup(minute_bar(3));
  CHECK(dry.strategy().bars_ == 2);

  runner::DryRunner<SlicesKeepingNoHistory> slices;
  slices.record(minute_bar(2));
  CHECK_THROWS_WITH(slices.record(minute_bar(2)), later);
  CHECK_THROWS_WITH(slices.record_history_only(minute_bar(1)), later);
  slices.record_history_only(minute_bar(3));
  CHECK_THROWS_WITH(slices.record(minute_bar(3)), later);
  CHECK(slices.context().last_price(samsung()) == Decimal64::parse("70000"));
}

TEST_CASE("a context moved between runners keeping and not keeping history keeps each series' newest bar") {
  const std::string later = "a series buffer observation must be later than the last";
  // A context holding a series, moved into a runner keeping no history: its newest bar still bounds the next.
  runner::DryRunner<KeepsNoHistory> dropping;
  runner::DryRunner<KeepsNoHistory>::Context holding;
  holding.record_bar(minute_bar(10));
  dropping.context() = std::move(holding);
  CHECK_THROWS_WITH(dropping.feed(minute_bar(9)), later);
  CHECK_THROWS_WITH(dropping.feed(minute_bar(10)), later);
  CHECK(dropping.strategy().bars_ == 0);
  dropping.feed(minute_bar(11));
  CHECK(dropping.strategy().bars_ == 1);
  CHECK_THROWS_AS(dropping.context().bars(samsung(), BarInterval{1, BarUnit::MINUTE}), std::logic_error);

  // And back: a context that kept only newest bar times, moved into a runner keeping history.
  runner::DryRunner<ReadsAfterAll> keeping;
  keeping.context() = std::move(dropping.context());
  CHECK_THROWS_WITH(keeping.feed(minute_bar(11)), later);
  keeping.feed(minute_bar(12));
  const auto* series = keeping.context().bars(samsung(), BarInterval{1, BarUnit::MINUTE});
  REQUIRE(series != nullptr);
  CHECK(series->size() == 1);
  CHECK_THROWS_WITH(keeping.feed(minute_bar(12)), later);
}

TEST_CASE("a runner keeping no bar history keeps refusing reads after its context or itself is moved") {
  using Runner = runner::DryRunner<KeepsNoHistory>;
  using Ctx = Runner::Context;
  Runner dry;
  dry.feed(minute_bar(1));
  // A context moved into the runner's place keeps the runner's setting.
  Ctx fresh;
  dry.context() = std::move(fresh);
  CHECK_THROWS_AS(dry.context().bars(samsung(), BarInterval{1, BarUnit::MINUTE}), std::logic_error);
  Runner moved(std::move(dry));
  CHECK_THROWS_AS(moved.context().bars(samsung(), BarInterval{1, BarUnit::MINUTE}), std::logic_error);
  moved.feed(minute_bar(2));
  CHECK(moved.strategy().bars_ == 2);
  Ctx own;
  own = std::move(moved.context());
  CHECK(own.bars(samsung(), BarInterval{1, BarUnit::MINUTE}) == nullptr);
}

namespace {

/**
 * States each instrument's whole holding as sellable, as a broker's holdings rows do: the guard checks a
 * sell against the figure by default, in a dry run too.
 */
void state_sellable(strategy::Portfolio<runner::DryTag>& portfolio) {
  portfolio.sellable_basis_ = SellableBasis{
    SellableBasis::Coverage::WHOLE_HOLDING,
    SellableBasis::RestingTreatment::DEDUCT,
    false,
  };
  // The instrument's whole holding on each of its rows: rows of one instrument are never summed.
  for (auto& position : portfolio.positions_) {
    if (const auto net = portfolio.net_quantity_of(position.instrument_)) {
      position.sellable_quantity_ = *net;
    }
  }
}

InstrumentId hynix() {
  return InstrumentId{Country::KR, Venue::COMBINED, "000660"};
}

/** `arrange`, then reference data and a price for each other instrument, and a portfolio value of 100,000,000. */
template <typename R>
void arrange_universe(R& dry, const std::vector<InstrumentId>& universe = {samsung()}) {
  arrange(dry);
  for (const auto& id : universe) {
    if (id == samsung()) {
      continue;
    }
    Instrument reference = samsung_reference();
    reference.id_ = id;
    dry.context().set_instrument(reference);
    dry.context().set_last_price(id, Decimal64::parse("70000"));
  }
  dry.set_portfolio_value(Decimal64::parse("100000000"));
}

/** Half of the portfolio value in each of Samsung and Hynix. */
fixture::HoldsEqualWeights equal_halves() {
  return fixture::HoldsEqualWeights{{samsung(), hynix()}, Decimal64::parse("0.5")};
}

/** A portfolio holding `held` shares of Samsung, read, so nothing withholds the plan. */
strategy::Portfolio<runner::DryTag> holding(const char* held) {
  strategy::Portfolio<runner::DryTag> portfolio;
  portfolio.as_of_ = std::chrono::system_clock::time_point{} + std::chrono::hours(24 * 100);
  HoldingPosition position;
  position.instrument_ = samsung();
  position.quantity_ = Decimal64::parse(held);
  portfolio.positions_.push_back(position);
  state_sellable(portfolio);
  return portfolio;
}

/** An instant `hours` after the listings below were first read. */
std::chrono::system_clock::time_point at_hour(int hours) {
  return std::chrono::system_clock::time_point{} + std::chrono::hours(500000 + hours);
}

/**
 * A holding of `held`, read at `holdings_at`, with the protective stop's row in the given state or
 * absent.
 */
strategy::Portfolio<runner::DryTag> stop_listing(
  std::optional<OrderStatus> stop_status, int holdings_at = 0, const char* held = "10"
) {
  strategy::Portfolio<runner::DryTag> portfolio;
  // A listing that was read, or the runner would withhold the plan.
  portfolio.as_of_ = at_hour(holdings_at);
  HoldingPosition position;
  position.instrument_ = samsung();
  position.quantity_ = Decimal64::parse(held);
  portfolio.positions_.push_back(position);
  if (stop_status) {
    WorkingOrder<runner::DryTag> stop;
    stop.ref_ = OrderRef<runner::DryTag>{"STOP-1", ""};
    stop.order_.order_id_ = "STOP-1";
    stop.order_.instrument_ = samsung();
    stop.order_.side_ = OrderSide::SELL;
    stop.order_.type_ = OrderType::STOP_LIMIT;
    stop.order_.status_ = *stop_status;
    stop.order_.quantity_ = Decimal64::parse("10");
    stop.order_.price_ = Decimal64::parse("69000");
    stop.order_.trigger_price_ = Decimal64::parse("69500");
    stop.order_.execution_.filled_quantity_ = Decimal64::parse("0");
    portfolio.working_.push_back(stop);
  }
  state_sellable(portfolio);
  return portfolio;
}

/** The broker's history row for the stop, in `status` with `filled` executed. */
OrderSnapshot stop_record(OrderStatus status, const char* filled) {
  OrderSnapshot row;
  row.order_id_ = "STOP-1";
  row.instrument_ = samsung();
  row.side_ = OrderSide::SELL;
  row.type_ = OrderType::STOP_LIMIT;
  row.status_ = status;
  row.quantity_ = Decimal64::parse("10");
  row.execution_.filled_quantity_ = Decimal64::parse(filled);
  return row;
}

/** The phase exit: the stop is withdrawn, nothing is sold, and the flatten is kept. */
template <typename Strategy>
void exits_behind_the_stop(runner::DryRunner<Strategy>& dry) {
  arrange_universe(dry);
  dry.context().set_portfolio(stop_listing(OrderStatus::PENDING));
  const auto exit = dry.feed(strategy::MarketPhase::POST_CLOSE);
  REQUIRE(exit.would_cancel_.size() == 1);
  CHECK(exit.would_cancel_[0].primary_ == "STOP-1");
  CHECK(exit.would_place_.empty());
  REQUIRE(exit.rejected_.size() == 1);
  CHECK(exit.rejected_[0].reason_ == strategy::RejectReason::STOP_ORDER_RESTING);
  REQUIRE(dry.deferred_targets().size() == 1);
  CHECK(dry.targets_deferred() == 1);

  // The listing reports the withdrawal pending, even with a record that would otherwise release the target.
  dry.context().set_portfolio(stop_listing(OrderStatus::PENDING_CANCEL));
  CHECK_FALSE(dry.deferred_awaiting_evidence());
  const auto pending = dry.retry_deferred({stop_record(OrderStatus::CANCELED, "0")});
  CHECK(pending.would_cancel_.empty());
  CHECK(pending.would_place_.empty());
  CHECK(pending.rejected_.empty());
  CHECK(dry.deferred_targets().size() == 1);

  // The listing no longer reports the stop, and the broker's record of it is not terminal yet, or not there.
  dry.context().set_portfolio(stop_listing(std::nullopt));
  CHECK(dry.deferred_awaiting_evidence());
  CHECK(dry.retry_deferred({stop_record(OrderStatus::PENDING, "0")}).would_place_.empty());
  CHECK(dry.retry_deferred({}).would_place_.empty());
  CHECK(dry.deferred_targets().size() == 1);
}

/** The cancelled case: the stop's own record is terminal with nothing filled, so the holding sells. */
template <typename Strategy>
void flattens_after_the_stop_is_gone(runner::DryRunner<Strategy>& dry) {
  exits_behind_the_stop(dry);
  const auto flat = dry.retry_deferred({stop_record(OrderStatus::CANCELED, "0")});
  REQUIRE(flat.would_place_.size() == 1);
  CHECK(flat.would_place_[0].side_ == OrderSide::SELL);
  CHECK(flat.would_place_[0].quantity_ == Decimal64::parse("10"));
  CHECK(dry.deferred_targets().empty());
  CHECK(dry.deferred_dropped_after_fill() == 0);
}

} // namespace

TEST_CASE("timed liquidation flattens a holding the broker reports as two lots") {
  // Rows of 60 and 40: one sell of 100, not one of 60 per row.
  runner::DryRunner<fixture::FlattensOnPhase> dry(fixture::FlattensOnPhase{});
  arrange_universe(dry);

  strategy::Portfolio<runner::DryTag> portfolio;
  for (const char* lot : {"60", "40"}) {
    HoldingPosition position;
    position.instrument_ = samsung();
    position.quantity_ = Decimal64::parse(lot);
    portfolio.positions_.push_back(position);
  }
  state_sellable(portfolio);
  dry.context().set_portfolio(portfolio);

  const auto after = dry.feed(strategy::MarketPhase::POST_CLOSE);

  REQUIRE(after.refused_.empty());
  REQUIRE(after.would_place_.size() == 1);
  REQUIRE(after.would_place_[0].side_ == OrderSide::SELL);
  REQUIRE(after.would_place_[0].quantity_ == Decimal64::parse("100"));
}

TEST_CASE("a weight is held, not bought again at every rebalance", "[weights]") {
  // Half of a hundred million at 70,000 is 714 shares.
  const auto weighted = equal_halves();

  const auto placed_against = [&](const char* held) {
    runner::DryRunner<fixture::HoldsEqualWeights> dry(weighted);
    arrange_universe(dry, {samsung(), hynix()});
    dry.context().set_portfolio(holding(held));
    const auto report = dry.feed(strategy::MarketPhase::OPEN);
    for (const auto& order : report.would_place_) {
      if (order.instrument_ == samsung()) {
        return std::make_pair(order.side_, order.quantity_.str());
      }
    }
    return std::make_pair(OrderSide::BUY, std::string("none"));
  };

  CHECK(placed_against("0") == std::make_pair(OrderSide::BUY, std::string("714")));
  CHECK(placed_against("714").second == "none");
  CHECK(placed_against("300") == std::make_pair(OrderSide::BUY, std::string("414")));
  CHECK(placed_against("1000") == std::make_pair(OrderSide::SELL, std::string("286")));
}

TEST_CASE("a weight with its buy already working places nothing more", "[weights]") {
  const auto weighted = equal_halves();
  runner::DryRunner<fixture::HoldsEqualWeights> dry(weighted);
  arrange_universe(dry, {samsung(), hynix()});
  auto portfolio = holding("0");
  WorkingOrder<runner::DryTag> working;
  working.order_.instrument_ = samsung();
  working.order_.side_ = OrderSide::BUY;
  working.order_.status_ = OrderStatus::PENDING;
  working.order_.type_ = OrderType::MARKET;
  working.order_.quantity_ = Decimal64::parse("714");
  working.order_.execution_.filled_quantity_ = Decimal64::parse("0");
  working.amendable_quantity_ = Decimal64::parse("714");
  portfolio.working_.push_back(working);
  state_sellable(portfolio);
  dry.context().set_portfolio(portfolio);
  const auto report = dry.feed(strategy::MarketPhase::OPEN);
  for (const auto& order : report.would_place_) {
    CHECK_FALSE(order.instrument_ == samsung());
  }
  CHECK(report.would_cancel_.empty());
}

TEST_CASE("a weight on an instrument with a resting stop is refused, and the stop stays", "[weights]") {
  // A weight intent cannot wait for the stop's history as a target does.
  const auto weighted = equal_halves();
  runner::DryRunner<fixture::HoldsEqualWeights> dry(weighted);
  arrange_universe(dry, {samsung(), hynix()});
  auto portfolio = holding("100");
  WorkingOrder<runner::DryTag> stop;
  stop.order_.instrument_ = samsung();
  stop.order_.side_ = OrderSide::SELL;
  stop.order_.status_ = OrderStatus::PENDING;
  stop.order_.type_ = OrderType::STOP_LIMIT;
  stop.order_.trigger_price_ = Decimal64::parse("65000");
  stop.order_.price_ = Decimal64::parse("64900");
  stop.order_.quantity_ = Decimal64::parse("100");
  stop.order_.execution_.filled_quantity_ = Decimal64::parse("0");
  stop.amendable_quantity_ = Decimal64::parse("100");
  portfolio.working_.push_back(stop);
  state_sellable(portfolio);
  dry.context().set_portfolio(portfolio);
  const auto report = dry.feed(strategy::MarketPhase::OPEN);
  CHECK(report.would_cancel_.empty());
  bool refused = false;
  for (const auto& rejection : report.rejected_) {
    refused = refused ||
      (rejection.instrument_ == samsung() && rejection.reason_ == strategy::RejectReason::STOP_ORDER_RESTING);
  }
  CHECK(refused);
  REQUIRE(report.would_place_.size() == 1);
  CHECK(report.would_place_[0].instrument_ == hynix());
}

TEST_CASE("a cleared portfolio value refuses a weight rather than sizing on the old one", "[weights]") {
  const auto weighted = equal_halves();
  runner::DryRunner<fixture::HoldsEqualWeights> dry(weighted);
  arrange_universe(dry, {samsung(), hynix()});
  dry.context().set_portfolio(holding("0"));
  dry.clear_portfolio_value();
  const auto report = dry.feed(strategy::MarketPhase::OPEN);
  CHECK(report.would_place_.empty());
  REQUIRE(report.rejected_.size() == 2);
  CHECK(report.rejected_[0].reason_ == strategy::RejectReason::NO_PORTFOLIO_VALUE);
}

TEST_CASE("a stop on a holding already at its weight is left alone, quietly", "[weights]") {
  const auto weighted = equal_halves();
  runner::DryRunner<fixture::HoldsEqualWeights> dry(weighted);
  arrange_universe(dry, {samsung(), hynix()});
  auto portfolio = holding("714");
  WorkingOrder<runner::DryTag> stop;
  stop.order_.instrument_ = samsung();
  stop.order_.side_ = OrderSide::SELL;
  stop.order_.status_ = OrderStatus::PENDING;
  stop.order_.type_ = OrderType::STOP_LIMIT;
  stop.order_.trigger_price_ = Decimal64::parse("65000");
  stop.order_.price_ = Decimal64::parse("64900");
  stop.order_.quantity_ = Decimal64::parse("714");
  stop.order_.execution_.filled_quantity_ = Decimal64::parse("0");
  stop.amendable_quantity_ = Decimal64::parse("714");
  portfolio.working_.push_back(stop);
  state_sellable(portfolio);
  dry.context().set_portfolio(portfolio);
  const auto report = dry.feed(strategy::MarketPhase::OPEN);
  CHECK(report.would_cancel_.empty());
  for (const auto& rejection : report.rejected_) {
    CHECK_FALSE(rejection.instrument_ == samsung());
  }
  for (const auto& order : report.would_place_) {
    CHECK_FALSE(order.instrument_ == samsung());
  }
}

TEST_CASE("timed liquidation completes after a resting stop is withdrawn, with no bar after", "[trigger]") {
  // The cancellation is confirmed after the session's last bar, so nothing restates the flatten.
  runner::DryRunner<fixture::FlattensOnPhase> dry(fixture::FlattensOnPhase{});
  flattens_after_the_stop_is_gone(dry);
}

TEST_CASE("a sliced clock waits in slices, and returns once when its slice says so") {
  std::chrono::steady_clock::time_point t{};
  int slices = 0;
  bool signalled = false;
  runner::SlicedClock clock(
    runner::WakeOnce<std::function<bool()>>{[&] {
      ++slices;
      return signalled;
    }},
    std::chrono::seconds(1),
    [] {
      return std::chrono::system_clock::time_point{};
    },
    [&t] {
      return t;
    },
    [&t](std::chrono::nanoseconds d) {
      t += std::chrono::duration_cast<std::chrono::steady_clock::duration>(d);
    }
  );
  clock.wait_for(std::chrono::seconds(10));
  CHECK(slices == 10);
  CHECK(t == std::chrono::steady_clock::time_point{} + std::chrono::seconds(10));
  signalled = true;
  clock.wait_for(std::chrono::seconds(10));
  CHECK(slices == 11);
  auto copy = clock;
  copy.wait_for(std::chrono::seconds(10));
  CHECK(slices == 21);
  copy.wait_for(std::chrono::seconds(0));
  CHECK(slices == 22);
  CHECK(t == std::chrono::steady_clock::time_point{} + std::chrono::seconds(21));
}
