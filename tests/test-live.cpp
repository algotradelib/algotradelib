#include <algotradelib/backtest>
#include <algotradelib/kis>
#include <algotradelib/krx>
#include <algotradelib/live>
#include <algotradelib/tossinvest>

#include "live_program.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <cstddef>
#include <cstdio>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <type_traits>
#include <vector>

using namespace algotradelib;

namespace strategy = algotradelib::strategy;
namespace runner = algotradelib::runner;
namespace live = algotradelib::live;

namespace {

/** Compile-time identity of the fake broker. */
struct FakeBroker {};

/** Capabilities a fake session can be given, to exercise both sides of a gate. */
struct WithKey : strategy::NoCaps {
  static constexpr bool has_client_order_id = true;
  static constexpr bool has_buying_power = true;
};
struct WithoutKey : strategy::NoCaps {
  static constexpr bool has_client_order_id = false;
};

/**
 * Capability variants for the working-order inquiry.
 *
 * `SessionSource::read_order_list` branches on `has_working_orders` at compile time -- working orders
 * where the broker offers them, order history where it does not -- so both branches need a broker to
 * be instantiated against, or only one of them is ever compiled.
 */
struct WithWorkingOrders : strategy::NoCaps {
  static constexpr bool has_working_orders = true;
  static constexpr bool has_buying_power = true;
};
struct WithoutWorkingOrders : strategy::NoCaps {
  static constexpr bool has_working_orders = false;
};
/** A broker whose holdings already carry the sellable figure, as KIS's do. */
struct SellableInHoldings : strategy::NoCaps {
  static constexpr SellableSource sellable_source = SellableSource::HOLDINGS;
};
/** A broker that answers a per-instrument inquiry, as Toss does. */
struct SellableByInquiry : strategy::NoCaps {
  static constexpr SellableSource sellable_source = SellableSource::INQUIRY;
  // Declares what Toss declares, because this stands for Toss. An inquiry answer carries its own
  // basis rather than inheriting the holdings read's -- the poll established nothing about a figure
  // it never reported -- so a capability set that says nothing here has its checked sells refused.
  static constexpr SellableBasis sellable_inquiry_basis{
    SellableBasis::Coverage::WHOLE_HOLDING,
    SellableBasis::RestingTreatment::DEDUCT,
    false,
  };
};
/** A broker that publishes what may be spent, per currency, as both of them do. */
struct WithBuyingPower : strategy::NoCaps {
  static constexpr bool has_buying_power = true;
  static constexpr bool has_working_orders = true;
};

/**
 * Capability variants for the price band, for the reason the calendar pair states below.
 *
 * All three shipped adapters publish a band, so the `false` side is the one nothing would otherwise
 * instantiate -- and a branch inside `if constexpr` that nothing instantiates has never been
 * compiled at all.
 */
struct WithPriceLimits : strategy::NoCaps {
  static constexpr bool has_price_limits = true;
  static constexpr bool has_working_orders = true;
};
struct WithoutPriceLimits : strategy::NoCaps {
  static constexpr bool has_price_limits = false;
  static constexpr bool has_working_orders = true;
};

/**
 * Capability variants for the trading calendar, for the same reason as the pair above.
 *
 * `SessionSource::poll_calendar` branches on `has_calendar` at compile time, and a branch nothing
 * instantiates is a branch the compiler has never checked -- so both need a session to be built
 * against. Both shipped brokers publish a calendar, so the `false` side is the one that would
 * otherwise go uncompiled.
 */
struct WithCalendar : strategy::NoCaps {
  static constexpr bool has_calendar = true;
  static constexpr bool has_working_orders = true;
  static constexpr bool has_buying_power = true;
};
struct WithoutCalendar : strategy::NoCaps {
  static constexpr bool has_calendar = false;
  static constexpr bool has_working_orders = true;
};

/**
 * A session that records what it was asked and answers however a test says.
 *
 * `SessionExecutor` is duck-typed on the session, so this needs no broker adapter and no transport:
 * the live send path is exercised end to end with nothing on the wire. A transport failure mid-POST
 * is not something a real broker can be asked for, which is the whole reason this seam exists.
 */
template <typename CapsType>
class FakeSession {
public:
  using Caps = CapsType;
  using BrokerTag = FakeBroker;
  using Ref = OrderRef<FakeBroker>;
  using Placed = PlacedOrder<FakeBroker>;

  Result<Placed> place(OrderRequest order) {
    if (throw_on_place_) {
      throw std::runtime_error("the fake session was told to throw");
    }
    if (local_refusal_) {
      // Refused before the request is recorded, because a client refusing locally sends nothing.
      auto refusal = *local_refusal_;
      local_refusal_.reset();
      return Result<Placed>(refusal);
    }
    placed_.push_back(order);
    if (observed_ != nullptr) {
      journal_at_send_ = observed_->records();
    }
    // **Placement only**, so a test can have the broker refuse an *order* while every read still
    // answers. The session-wide switch below fails the polls too, which makes a loop that never
    // feeds a bar and therefore never places anything -- a fixture that arranges for the subject
    // not to happen.
    if (place_error_) {
      return Result<Placed>(*place_error_);
    }
    if (error_) {
      return Result<Placed>(*error_);
    }
    Placed ack;
    // The broker's number for this order: the same one every time, unless a test queued its own.
    std::string id = "0001569139";
    if (!order_ids_.empty()) {
      id = order_ids_.front();
      order_ids_.pop_front();
    }
    ack.ack_.order_id_ = id;
    ack.ref_ = Ref{id, ""};
    return Result<Placed>(std::move(ack));
  }

  /** The numbers the next placements are acknowledged with, in order. */
  std::deque<std::string> order_ids_;

  Result<Placed> cancel(const Ref& ref, const AmendInstruction& instruction) {
    if (on_cancel_) {
      on_cancel_();
    }
    canceled_.push_back(instruction);
    canceled_refs_.push_back(ref);
    if (error_) {
      return Result<Placed>(*error_);
    }
    if (cancel_error_) {
      return Result<Placed>(*cancel_error_);
    }
    Placed ack;
    ack.ref_ = ref;
    return Result<Placed>(std::move(ack));
  }

  /** Answers the sellable inquiry, counting how often it was asked. */
  Result<Decimal64> sellable_quantity(const InstrumentId& instrument) {
    if (on_sellable_) {
      on_sellable_();
    }
    sellable_asked_.push_back(instrument);
    if (error_) {
      return Result<Decimal64>(*error_);
    }
    return Result<Decimal64>(sellable_);
  }

  /** Sets what the sellable inquiry answers. */
  void set_sellable(const char* quantity) {
    sellable_ = Decimal64::parse(quantity);
  }

  /** Returns every instrument the sellable inquiry was asked about. */
  const std::vector<InstrumentId>& sellable_asked() const noexcept {
    return sellable_asked_;
  }

  /** Makes every later **placement** fail with exactly `error`, so a test can pin the broker's words. */
  void fail_place_with(BrokerError error) {
    place_error_ = std::move(error);
  }

  /** Lets placements succeed again. */
  void heal_place() {
    place_error_.reset();
  }

  /** Makes every later **withdrawal** fail with `error`, as a broker refuses to cancel a finished order. */
  void fail_cancel_with(BrokerError error) {
    cancel_error_ = std::move(error);
  }

  /** Makes every later call fail with `category` and `status`. */
  void fail_with(ErrorCategory category, int status = 0) {
    BrokerError error;
    error.category_ = category;
    error.http_status_ = status;
    error_ = error;
  }

  /**
   * Makes the next call fail the way a client's own validation does: before any I/O.
   *
   * The real brokers do this for an order id too long for their format, a time in force they do
   * not support, and a dozen other shapes -- all `INVALID_ARGUMENT`, none of them a broker's
   * answer. `once` because the case worth testing is a bad instruction followed by a good one.
   */
  void refuse_next_locally() {
    BrokerError error;
    error.category_ = ErrorCategory::INVALID_ARGUMENT;
    error.reached_broker_ = false;
    error.broker_code_ = "invalid_client_order_id";
    error.message_ = "this client refused the instruction before sending it";
    local_refusal_ = error;
  }

  /**
   * Makes the next call fail the way a token refresh does: the *prerequisite* request failed, and
   * the caller's own never went.
   *
   * `AUTHENTICATION`, which a category test alone reads as a broker's refusal of the order --
   * though the order was never built. Both clients mark such a failure before handing it to the
   * callers waiting behind the refresh.
   */
  void fail_next_token(ErrorCategory category = ErrorCategory::AUTHENTICATION) {
    BrokerError error;
    error.category_ = category;
    error.reached_broker_ = false;
    error.broker_code_ = "token_refresh_failed";
    error.message_ = "the token request failed, so this instruction was never sent";
    local_refusal_ = error;
  }

  void succeed() {
    error_.reset();
  }

  std::vector<InstrumentId> sellable_asked_;
  Decimal64 sellable_{Decimal64::parse("0")};

  const std::vector<OrderRequest>& placed() const noexcept {
    return placed_;
  }
  const std::vector<AmendInstruction>& canceled() const noexcept {
    return canceled_;
  }
  const std::vector<Ref>& canceled_refs() const noexcept {
    return canceled_refs_;
  }

  /** Called as each cancellation is sent: one that takes time, when it moves a clock. */
  std::function<void()> on_cancel_;
  /** Called as each bar request is made, before it is answered. */
  std::function<void(const BarQuery&)> on_bars_;
  /** Called as each sellable inquiry is made, likewise. */
  std::function<void()> on_sellable_;

  // ---- the read side, which `SessionSource` polls ----

  /** Returns the scripted bar series, counting the call. */
  Result<BarSeries> bars(const BarQuery& query) {
    ++bar_calls_;
    if (on_bars_) {
      on_bars_(query);
    }
    if (error_) {
      return Result<BarSeries>(*error_);
    }
    const auto own = bars_for_.find(query.instrument_.symbol_);
    BarSeries series = own != bars_for_.end() ? own->second : bars_;
    series.instrument_ = query.instrument_;
    return Result<BarSeries>(std::move(series));
  }

  /** Scripts one instrument's bars, so two instruments' reads can end at different times. */
  void set_bars_for(const std::string& symbol, BarSeries series) {
    bars_for_[symbol] = std::move(series);
  }
  std::map<std::string, BarSeries> bars_for_;

  /** Returns the scripted quote, counting the call. */
  Result<QuoteSnapshot> quote(const InstrumentId& instrument) {
    ++quote_calls_;
    if (error_) {
      return Result<QuoteSnapshot>(*error_);
    }
    QuoteSnapshot snapshot = quote_;
    snapshot.instrument_ = instrument;
    return Result<QuoteSnapshot>(std::move(snapshot));
  }

  /** Returns the scripted holdings, counting the call. */
  Result<HoldingsSnapshot> holdings() {
    ++holdings_calls_;
    if (error_) {
      return Result<HoldingsSnapshot>(*error_);
    }
    return Result<HoldingsSnapshot>(holdings_);
  }

  /**
   * Returns the scripted trading calendar, recording which market was asked about.
   *
   * The market is recorded because only one of the two shipped brokers serves more than one, and a
   * source asking about the wrong country would answer confidently about the wrong holidays.
   */
  Result<TradingCalendar> calendar(Country country, std::optional<Date> from = std::nullopt) {
    ++calendar_calls_;
    calendar_asked_ = country;
    calendar_from_ = from;
    if (calendar_error_) {
      return Result<TradingCalendar>(*calendar_error_);
    }
    return Result<TradingCalendar>(calendar_);
  }

  /** Scripts the calendar every request answers with. */
  void set_calendar(TradingCalendar calendar) {
    calendar_ = std::move(calendar);
  }

  /** Scripts a calendar request failing with `category`. */
  void fail_calendar(ErrorCategory category) {
    BrokerError error;
    error.category_ = category;
    error.broker_code_ = "calendar_unavailable";
    calendar_error_ = error;
  }

  /** Lets the calendar answer again. */
  void heal_calendar() {
    calendar_error_.reset();
  }

  /** Returns how many calendar requests were made. */
  int calendar_calls() const noexcept {
    return calendar_calls_;
  }

  /** Returns which market the last one named. */
  std::optional<Country> calendar_asked() const noexcept {
    return calendar_asked_;
  }

  /** Returns the date the last one named, which the source deliberately leaves to the broker. */
  const std::optional<Date>& calendar_from() const noexcept {
    return calendar_from_;
  }

  /**
   * Returns what may be spent in `currency`, or the failure a test asked for in that one currency.
   *
   * Per currency rather than session-wide, because the case worth testing is the mixed one: a
   * broker answering for the account's home currency and failing for the other is not an outage a
   * caller would notice, and it is exactly when a stale budget goes on being sized against.
   */
  Result<BuyingPower> buying_power(const Currency& currency) {
    buying_power_asked_.push_back(currency);
    for (const auto& failing : failing_currencies_) {
      if (failing == currency) {
        BrokerError error;
        error.category_ = ErrorCategory::TRANSPORT;
        return Result<BuyingPower>(error);
      }
    }
    for (const auto& throttled : throttled_currencies_) {
      if (throttled == currency) {
        BrokerError error;
        error.category_ = ErrorCategory::RATE_LIMIT;
        return Result<BuyingPower>(error);
      }
    }
    if (error_) {
      return Result<BuyingPower>(*error_);
    }
    BuyingPower reading;
    reading.cash_ = Money{buying_power_amount_, currency};
    reading.received_at_ = std::chrono::system_clock::now();
    return Result<BuyingPower>(std::move(reading));
  }

  /**
   * Returns today's band for `instrument`, or the failure a test asked for on that one instrument.
   *
   * Per instrument for the reason `buying_power` is per currency: the case worth testing is the
   * mixed one, where the broker answers about one name and fails about another, which is not an
   * outage anybody notices and is exactly when a band from another day goes on being applied.
   */
  Result<PriceLimits> price_limits(const InstrumentId& instrument) {
    price_limits_asked_.push_back(instrument);
    for (const auto& failing : failing_instruments_) {
      if (failing == instrument) {
        BrokerError error;
        error.category_ = ErrorCategory::TRANSPORT;
        return Result<PriceLimits>(error);
      }
    }
    for (const auto& throttled : throttled_instruments_) {
      if (throttled == instrument) {
        BrokerError error;
        error.category_ = ErrorCategory::RATE_LIMIT;
        return Result<PriceLimits>(error);
      }
    }
    if (error_) {
      return Result<PriceLimits>(*error_);
    }
    PriceLimits limits;
    limits.currency_ = Currency{"KRW"};
    limits.upper_ = price_limits_upper_;
    return Result<PriceLimits>(std::move(limits));
  }

  /** Sets the ceiling a successful band inquiry answers with. */
  void set_price_limit_upper(const char* price) {
    price_limits_upper_ = Decimal64::parse(price);
  }

  /** Makes the band inquiry fail for `instrument` alone. */
  void fail_price_limits_for(const InstrumentId& instrument) {
    failing_instruments_.push_back(instrument);
  }

  /** Makes the band inquiry answer `instrument` with a rate-limit refusal alone. */
  void throttle_price_limits_for(const InstrumentId& instrument) {
    throttled_instruments_.push_back(instrument);
  }

  /** Returns every instrument the band inquiry was asked about. */
  const std::vector<InstrumentId>& price_limits_asked() const noexcept {
    return price_limits_asked_;
  }

  /** Makes the buying-power inquiry fail for `currency` alone. */
  void fail_buying_power_in(const Currency& currency) {
    failing_currencies_.push_back(currency);
  }

  /** Makes the buying-power inquiry answer `currency` with a rate-limit refusal alone. */
  void throttle_buying_power_in(const Currency& currency) {
    throttled_currencies_.push_back(currency);
  }

  /** Sets what a successful buying-power inquiry answers, in whatever currency was asked. */
  void set_buying_power(const char* amount) {
    buying_power_amount_ = Decimal64::parse(amount);
  }

  /** Returns every currency the buying-power inquiry was asked about. */
  const std::vector<Currency>& buying_power_asked() const noexcept {
    return buying_power_asked_;
  }

  std::vector<InstrumentId> price_limits_asked_;
  std::vector<InstrumentId> failing_instruments_;
  std::vector<InstrumentId> throttled_instruments_;
  Decimal64 price_limits_upper_{Decimal64::parse("71000")};

  /** Returns the scripted working orders, counting the call. */
  Result<WorkingOrders<FakeBroker>> working_orders() {
    ++working_calls_;
    if (error_) {
      return Result<WorkingOrders<FakeBroker>>(*error_);
    }
    return Result<WorkingOrders<FakeBroker>>(working_orders_);
  }

  /**
   * Returns the scripted history page, counting the call.
   *
   * Carries its own failure switch, separate from the session-wide one, so a test can make the
   * *history* fail while working orders still succeed. That combination is the one the sweep has to
   * survive: it has a listing, it just does not have the one that covers closed orders.
   */
  Result<OrderPage> order_history(const OrderHistoryQuery& query) {
    ++history_calls_;
    history_queries_.push_back(query);
    if (history_by_query_) {
      return Result<OrderPage>(history_by_query_(query));
    }
    if (history_error_) {
      return Result<OrderPage>(*history_error_);
    }
    if (error_) {
      return Result<OrderPage>(*error_);
    }
    return Result<OrderPage>(history_);
  }

  void fail_history_with(ErrorCategory category, int http_status = 0) {
    BrokerError error;
    error.category_ = category;
    error.http_status_ = http_status;
    history_error_ = error;
  }

  void set_bars(BarSeries series) {
    bars_ = std::move(series);
  }
  void set_quote(QuoteSnapshot snapshot) {
    quote_ = std::move(snapshot);
  }
  void set_holdings(HoldingsSnapshot snapshot) {
    holdings_ = std::move(snapshot);
  }
  /**
   * Returns the scripted reference data, or a refusal when none was scripted.
   *
   * Independent of the session-wide failure switch, so a test can fail every poll and still get as
   * far as the loop.
   */
  Result<Instrument> instrument(const InstrumentId& id) {
    if (!reference_ || !(reference_->id_ == id)) {
      BrokerError error;
      error.category_ = ErrorCategory::INVALID_ARGUMENT;
      error.reached_broker_ = true;
      error.message_ = "no reference data scripted for " + id.symbol_;
      return Result<Instrument>(error);
    }
    return Result<Instrument>(*reference_);
  }
  void set_reference(Instrument reference) {
    reference_ = std::move(reference);
  }
  /** Makes every placement throw, as a failing executor would, until told otherwise. */
  void throw_on_place(bool enabled = true) {
    throw_on_place_ = enabled;
  }
  void set_working_orders(WorkingOrders<FakeBroker> orders) {
    working_orders_ = std::move(orders);
  }
  void set_history(OrderPage page) {
    history_ = std::move(page);
  }

  /** Watches `journal`, capturing what it held at the moment a placement was attempted. */
  void observe_journal(const runner::MemoryJournal& journal) {
    observed_ = &journal;
  }

  /** Returns the journal's contents as of the last placement this session was asked for. */
  const std::vector<runner::JournalEntry>& journal_at_send() const noexcept {
    return journal_at_send_;
  }

  std::size_t bar_calls() const noexcept {
    return bar_calls_;
  }
  std::size_t quote_calls() const noexcept {
    return quote_calls_;
  }
  std::size_t holdings_calls() const noexcept {
    return holdings_calls_;
  }
  std::size_t working_calls() const noexcept {
    return working_calls_;
  }
  std::size_t history_calls() const noexcept {
    return history_calls_;
  }
  /** Answers each history query itself, where a test needs a page per date. */
  std::function<OrderPage(const OrderHistoryQuery&)> history_by_query_;
  const std::vector<OrderHistoryQuery>& history_queries() const noexcept {
    return history_queries_;
  }

private:
  BarSeries bars_;
  QuoteSnapshot quote_;
  HoldingsSnapshot holdings_;
  std::optional<Instrument> reference_;
  bool throw_on_place_{false};
  std::vector<OrderHistoryQuery> history_queries_;

  WorkingOrders<FakeBroker> working_orders_;
  OrderPage history_;
  std::optional<BrokerError> history_error_;
  std::vector<Currency> failing_currencies_;
  std::vector<Currency> throttled_currencies_;
  std::vector<Currency> buying_power_asked_;
  Decimal64 buying_power_amount_{Decimal64::parse("5000000")};
  const runner::MemoryJournal* observed_{nullptr};
  std::vector<runner::JournalEntry> journal_at_send_;
  std::size_t bar_calls_{0};
  std::size_t quote_calls_{0};
  std::size_t holdings_calls_{0};
  std::size_t working_calls_{0};
  std::size_t history_calls_{0};
  int calendar_calls_{0};
  TradingCalendar calendar_;
  std::optional<Country> calendar_asked_;
  std::optional<Date> calendar_from_;
  std::optional<BrokerError> calendar_error_;

  std::vector<OrderRequest> placed_;
  std::vector<AmendInstruction> canceled_;
  std::vector<Ref> canceled_refs_;
  std::optional<BrokerError> error_;
  std::optional<BrokerError> place_error_;
  std::optional<BrokerError> cancel_error_;
  std::optional<BrokerError> local_refusal_;
};

InstrumentId samsung() {
  return InstrumentId{Country::KR, Venue::COMBINED, "005930"};
}

/** A second instrument, so a per-instrument rule can be shown not to reach the other row. */
InstrumentId hynix() {
  return InstrumentId{Country::KR, Venue::COMBINED, "000660"};
}

/** A planned order as reconciliation would have produced it: on the grid, on the lot. */
strategy::PlannedOrder planned() {
  strategy::PlannedOrder order;
  order.instrument_ = samsung();
  order.side_ = OrderSide::BUY;
  order.type_ = OrderType::LIMIT;
  order.time_in_force_ = TimeInForce::DAY;
  order.quantity_ = Decimal64::parse("10");
  order.price_ = Decimal64::parse("70000");
  order.tag_ = "test";
  return order;
}

WorkingOrder<FakeBroker> working() {
  WorkingOrder<FakeBroker> order;
  order.order_.instrument_ = samsung();
  order.order_.side_ = OrderSide::BUY;
  order.order_.status_ = OrderStatus::PENDING;
  order.order_.type_ = OrderType::LIMIT;
  // As a real adapter reports them; leaving these `UNKNOWN` models a row no
  // broker sends, and models it as the unreadable case recovery will not
  // attribute.
  order.order_.time_in_force_ = TimeInForce::DAY;
  order.order_.session_ = OrderSession::REGULAR;
  order.order_.price_ = Decimal64::parse("70000");
  order.order_.quantity_ = Decimal64::parse("10");
  order.amendable_quantity_ = Decimal64::parse("10");
  order.ref_ = OrderRef<FakeBroker>{"0001569139", ""};
  return order;
}

} // namespace

TEST_CASE("an idempotency key a broker cannot honour is refused, never dropped") {
  // Dropping it would make a retry look safe on a broker offering no such guarantee, which is the
  // specific mistake OrderRequest::client_order_id_ documents. The strategy asked for a guarantee
  // the binding cannot provide.
  FakeSession<WithoutKey> session;
  live::SessionExecutor<FakeSession<WithoutKey>> executor(session);

  auto order = planned();
  order.client_order_id_ = "idem-1";
  // `REFUSED_LOCALLY`, not `REJECTED`: no broker refused this, because no broker was asked. The
  // distinction is what stops the runner charging a rate-limit request to a send nobody made.
  REQUIRE(executor.place(order) == runner::SendOutcome::REFUSED_LOCALLY);
  // Refused before the session was touched, so nothing went out without the guarantee.
  REQUIRE(session.placed().empty());
  REQUIRE(executor.last_error());
  REQUIRE(executor.last_error()->category_ == ErrorCategory::INVALID_ARGUMENT);
}

// ---------------------------------------------------------------------------
// The whole pipeline over a session, with nothing on the wire
// ---------------------------------------------------------------------------

namespace {

/** Holds ten shares, stated as a target. */
struct HoldTen {
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    strategy::TargetPosition target;
    target.instrument_ = bar.instrument_;
    target.target_quantity_ = Decimal64::parse("10");
    ctx.submit(target);
  }
};

using LiveRunner = runner::Runner<HoldTen, WithoutKey, FakeBroker, live::SessionExecutor<FakeSession<WithoutKey>>>;

// Records the session the last bar and the last announced phase were fed with.
template <typename Base>
struct RecordsSessions : Base {
  using Base::Base;
  using Base::feed;
  std::optional<strategy::MarketSession> began_;
  std::optional<strategy::MarketSession> announced_;
  auto feed(const strategy::BarEvent& event, const strategy::MarketSession& began_in) {
    began_ = began_in;
    return Base::feed(event, began_in);
  }
  auto feed(strategy::MarketPhase phase, const strategy::MarketSession& announced) {
    announced_ = announced;
    return Base::feed(phase, announced);
  }
};

// A runner of one's own with the old interface: one-argument feeds and none of the intraday policy's members.
template <typename Base>
struct WithoutPolicy : Base {
  using Base::Base;
  template <typename Event>
  auto feed(const Event& event) -> decltype(std::declval<Base&>().feed(event)) {
    return Base::feed(event);
  }
  void intraday_live() const = delete;
  void session_now() const = delete;
  void set_wall_clock() = delete;
  void set_session_clock() = delete;
  void note_session() = delete;
};

// A runner of one's own with the session feeds and `session_now` but not the loop's clocks.
template <typename Base>
struct WithoutWallClock : Base {
  using Base::Base;
  void set_wall_clock() = delete;
};

// A wrapper written before the session feeds: its own `feed` hides the base's overloads and forwards only one argument.
template <typename Base>
struct ForwardsOneArgumentFeeds : Base {
  using Base::Base;
  template <typename Event>
  auto feed(const Event& event) -> decltype(std::declval<Base&>().feed(event)) {
    return Base::feed(event);
  }
};

Instrument samsung_reference() {
  Instrument reference;
  reference.id_ = samsung();
  reference.type_ = SecurityType::STOCK;
  reference.currency_ = Currency{"KRW"};
  reference.lot_size_ = Decimal64::parse("1");
  reference.price_rule_ = krx::equity_price_rule();
  return reference;
}

strategy::BarEvent bar_at(int hour, const char* close) {
  Bar bar;
  bar.timestamp_ = std::chrono::system_clock::time_point{} + std::chrono::hours(500000 + hour);
  bar.high_ = Decimal64::parse(close);
  bar.low_ = Decimal64::parse(close);
  bar.close_ = Decimal64::parse(close);
  bar.volume_ = Decimal64::parse("1000000");
  return strategy::make_bar_event(samsung(), BarInterval{1, BarUnit::DAY}, BarStamp::CLOSE, bar);
}

/** Sells everything it holds, so a sellable check has something to refuse. */
struct SellsAll {
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    strategy::TargetPosition target;
    target.instrument_ = bar.instrument_;
    target.target_quantity_ = Decimal64::parse("0");
    ctx.submit(target);
  }
};

template <typename CapsType>
using SellRunner = runner::Runner<SellsAll, CapsType, FakeBroker, live::SessionExecutor<FakeSession<CapsType>>>;

/** Targets flat on the first bar and long on the second, so the second opposes the first. */
struct FlipTarget {
  int bars_{0};

  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    strategy::TargetPosition target;
    target.instrument_ = bar.instrument_;
    target.target_quantity_ = bars_++ == 0 ? Decimal64::parse("0") : Decimal64::parse("20");
    ctx.submit(target);
  }
};

template <typename CapsType>
using FlipRunner = runner::Runner<FlipTarget, CapsType, FakeBroker, live::SessionExecutor<FakeSession<CapsType>>>;

/**
 * States each position's whole quantity as sellable, as a broker's holdings rows do: the guard checks a sell
 * against the figure by default, so a fixture standing for an answered holdings read has to carry one.
 */
void state_sellable(HoldingsSnapshot& snapshot) {
  snapshot.sellable_basis_ = SellableBasis{
    SellableBasis::Coverage::WHOLE_HOLDING,
    SellableBasis::RestingTreatment::DEDUCT,
    false,
  };
  for (auto& position : snapshot.positions_) {
    position.sellable_quantity_ = position.quantity_;
  }
}

/** A portfolio holding `held`, with `sellable` stated only when the broker publishes it. */
template <typename CapsType>
strategy::Portfolio<FakeBroker> held_position(const char* held, const char* sellable) {
  strategy::Portfolio<FakeBroker> portfolio;
  // Stamped, because an unstamped snapshot now means "never read" rather than "empty and current",
  // and a plan derived from one is withheld. This helper stands for a listing the broker answered.
  portfolio.as_of_ = std::chrono::system_clock::time_point{} + std::chrono::hours(24 * 100);
  // Declared for the same reason it is stamped: an unestablished basis now means "nobody said what
  // this figure covers" and a checked sell refuses, so a helper standing for a broker's answered
  // listing has to state what that broker states. This is the conservative pair every shipped
  // adapter declares -- whole holding, and this library deducts the resting sells itself.
  portfolio.sellable_basis_ = SellableBasis{
    SellableBasis::Coverage::WHOLE_HOLDING,
    SellableBasis::RestingTreatment::DEDUCT,
    false,
  };
  HoldingPosition position;
  position.instrument_ = samsung();
  position.quantity_ = Decimal64::parse(held);
  if (sellable != nullptr) {
    position.sellable_quantity_ = Decimal64::parse(sellable);
  }
  portfolio.positions_.push_back(position);
  return portfolio;
}

} // namespace

TEST_CASE("a target restated before any listing poll places once, with no limit set", "[own-orders]") {
  // A runner fed several bars before a listing -- by hand, as here, or as `SessionSource::poll_bars`
  // fed a cold start's history before it fed history through `feed_warmup` -- and a target strategy
  // restates its target on every one. The broker's listing is not read again between them. With no limit that reads
  // what is outstanding, the second pass used to start from that listing, see nothing working, and
  // send the same order again: one per history bar, all of them filled at the open.
  using ListedRunner =
    runner::Runner<HoldTen, WithWorkingOrders, FakeBroker, live::SessionExecutor<FakeSession<WithWorkingOrders>>>;
  FakeSession<WithWorkingOrders> session;
  ListedRunner live_runner(HoldTen{}, {}, 512, live::SessionExecutor<FakeSession<WithWorkingOrders>>(session));
  live_runner.context().set_instrument(samsung_reference());
  live_runner.context().set_phase(strategy::MarketPhase::OPEN);
  live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));
  live_runner.context().set_portfolio(held_position<WithWorkingOrders>("0", nullptr));

  for (int hour = 0; hour < 5; ++hour) {
    live_runner.feed(bar_at(hour, "70000"));
  }

  REQUIRE(session.placed().size() == 1);
  // The order is working as far as the next pass is concerned, and it is the reservation this runner
  // wrote, which the broker's next listing replaces.
  REQUIRE(live_runner.context().portfolio().working_.size() == 1);
  CHECK(live_runner.context().portfolio().working_[0].reserved_);
  CHECK(live_runner.context().portfolio().working_quantity(samsung(), OrderSide::BUY) == Decimal64::parse("10"));
  // And its money is not spent from the published figure, because no buying-power check asked for it.
  CHECK(live_runner.context().portfolio().buying_power_.empty());
}

namespace {

/** States one scripted instruction per bar, then nothing. */
struct Scripted {
  std::deque<std::variant<strategy::TargetPosition, strategy::OrderIntent>>* next_{nullptr};

  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent&) {
    if (next_ == nullptr || next_->empty()) {
      return;
    }
    std::visit(
      [&](const auto& instruction) {
        ctx.submit(instruction);
      },
      next_->front()
    );
    next_->pop_front();
  }
};

using ScriptedRunner =
  runner::Runner<Scripted, WithWorkingOrders, FakeBroker, live::SessionExecutor<FakeSession<WithWorkingOrders>>>;

strategy::TargetPosition target_of(const char* quantity) {
  strategy::TargetPosition target;
  target.instrument_ = samsung();
  target.target_quantity_ = Decimal64::parse(quantity);
  return target;
}

/** A row as the broker lists it: its own number, unfilled or partly filled. */
WorkingOrder<FakeBroker> listed_row(
  const char* id, OrderSide side, const char* quantity, const char* filled, OrderType type = OrderType::MARKET
) {
  WorkingOrder<FakeBroker> row;
  row.ref_ = OrderRef<FakeBroker>{id, ""};
  row.order_.order_id_ = id;
  row.order_.instrument_ = samsung();
  row.order_.side_ = side;
  row.order_.type_ = type;
  row.order_.quantity_ = Decimal64::parse(quantity);
  row.order_.execution_.filled_quantity_ = Decimal64::parse(filled);
  row.order_.status_ = Decimal64::parse(filled).coefficient() == 0 ? OrderStatus::PENDING : OrderStatus::PARTIAL_FILLED;
  row.amendable_quantity_ = *decimal_subtract(row.order_.quantity_, row.order_.execution_.filled_quantity_);
  return row;
}

/** A history row: the order ended, with `filled` executed. */
OrderSnapshot ended_row(const char* id, OrderSide side, const char* quantity, const char* filled) {
  OrderSnapshot row;
  row.order_id_ = id;
  row.instrument_ = samsung();
  row.side_ = side;
  row.quantity_ = Decimal64::parse(quantity);
  row.execution_.filled_quantity_ = Decimal64::parse(filled);
  row.status_ = OrderStatus::CANCELED;
  return row;
}

/** What a holdings read and a listing read answered, both at hour `hour`. */
strategy::Portfolio<FakeBroker> polled(int hour, const char* held, std::vector<WorkingOrder<FakeBroker>> rows) {
  // Sellable as held, as a broker's holdings row states it (the guard checks a sell against it by default).
  auto portfolio = held_position<WithWorkingOrders>(held, held);
  portfolio.as_of_ = std::chrono::system_clock::time_point{} + std::chrono::hours(500000 + hour);
  portfolio.working_as_of_ = portfolio.as_of_;
  portfolio.working_ = std::move(rows);
  return portfolio;
}

/** Installs a poll's answer as `SessionSource` does: holdings and listing replaced, wholesale. */
void install(ScriptedRunner& runner_instance, strategy::Portfolio<FakeBroker> portfolio) {
  runner_instance.context().set_portfolio(std::move(portfolio));
}

struct ConfirmRig {
  FakeSession<WithWorkingOrders> session;
  std::deque<std::variant<strategy::TargetPosition, strategy::OrderIntent>> script;
  ScriptedRunner runner_instance{
    Scripted{&script}, {}, 512, live::SessionExecutor<FakeSession<WithWorkingOrders>>(session)
  };

  ConfirmRig() {
    // The bars here are an hour apart; the cases that are about the timeout set their own.
    runner_instance.set_confirmation_timeout(std::chrono::hours(24));
    runner_instance.context().set_instrument(samsung_reference());
    runner_instance.context().set_phase(strategy::MarketPhase::OPEN);
    runner_instance.context().set_last_price(samsung(), Decimal64::parse("70000"));
    install(runner_instance, polled(0, "0", {}));
  }

  Decimal64 working_buys() const {
    return runner_instance.context().portfolio().working_quantity(samsung(), OrderSide::BUY);
  }
};

} // namespace

TEST_CASE("an order that goes out between bars is counted in the rate window when it goes out", "[confirm][rate]") {
  // The decision instant moves with bars; a loop's reading moves every iteration. A target the runner
  // kept and released at a later read, or one whose mark a sweep settled between bars, is sent with the
  // decision instant still at the last bar. Recorded there, the send already looked a window old to the
  // next bar, which then sent a second order inside the limit.
  FakeSession<WithWorkingOrders> session;
  std::deque<std::variant<strategy::TargetPosition, strategy::OrderIntent>> script;
  strategy::RiskLimits limits;
  limits.max_orders_per_window_ = 1;
  limits.rate_window_ = std::chrono::seconds(60);
  ScriptedRunner runner_instance{
    Scripted{&script}, limits, 512, live::SessionExecutor<FakeSession<WithWorkingOrders>>(session)
  };
  runner_instance.set_confirmation_timeout(std::chrono::hours(24));
  runner_instance.context().set_instrument(samsung_reference());
  runner_instance.context().set_phase(strategy::MarketPhase::OPEN);
  runner_instance.context().set_last_price(samsung(), Decimal64::parse("70000"));
  install(runner_instance, polled(0, "0", {}));

  // A bar that decides nothing, then two minutes with no bar: the loop's reading alone has moved.
  runner_instance.feed(bar_at(1, "70000"));
  const auto decided = runner_instance.context().now();
  const auto sent_at = decided + std::chrono::seconds(120);
  runner_instance.set_observed_at(sent_at);
  runner_instance.context().submit(target_of("10"));
  runner_instance.settle_closing();
  REQUIRE(session.placed().size() == 1);
  REQUIRE(runner_instance.context().now() == decided);
  CHECK(runner_instance.guard().recent_orders(sent_at) == 1);

  // A second later the next decision arrives. One order a minute: it is refused.
  runner_instance.context().set_now(sent_at + std::chrono::seconds(1));
  runner_instance.set_observed_at(sent_at + std::chrono::seconds(1));
  runner_instance.context().submit(target_of("20"));
  const auto report = runner_instance.settle_closing();
  CHECK(session.placed().size() == 1);
  REQUIRE(report.refused_.size() == 1);
  CHECK(report.refused_.front().reason_ == strategy::GuardReason::ORDER_RATE_EXCEEDED);
}

TEST_CASE("with no loop reading, the rate window runs on decision time, before the epoch too", "[confirm][rate]") {
  // A replay gives the runner no reading of any clock, and its history may predate 1970. An unset
  // reading is the epoch: taken for a real one, it filed every earlier send at zero and refused the
  // rest of the history.
  FakeSession<WithWorkingOrders> session;
  std::deque<std::variant<strategy::TargetPosition, strategy::OrderIntent>> script;
  strategy::RiskLimits limits;
  limits.max_orders_per_window_ = 1;
  limits.rate_window_ = std::chrono::seconds(60);
  ScriptedRunner runner_instance{
    Scripted{&script}, limits, 512, live::SessionExecutor<FakeSession<WithWorkingOrders>>(session)
  };
  runner_instance.set_confirmation_timeout(std::chrono::hours(24));
  runner_instance.context().set_instrument(samsung_reference());
  runner_instance.context().set_phase(strategy::MarketPhase::OPEN);
  runner_instance.context().set_last_price(samsung(), Decimal64::parse("70000"));
  auto portfolio = polled(0, "0", {});
  const auto epoch = std::chrono::system_clock::time_point{};
  portfolio.as_of_ = epoch - std::chrono::seconds(300);
  portfolio.working_as_of_ = portfolio.as_of_;
  install(runner_instance, portfolio);

  runner_instance.context().set_now(epoch - std::chrono::seconds(120));
  runner_instance.context().submit(target_of("10"));
  runner_instance.settle_closing();
  REQUIRE(session.placed().size() == 1);
  CHECK(runner_instance.guard().recent_orders(epoch - std::chrono::seconds(100)) == 1);

  // Sixty-one seconds later, still before the epoch: the first has left the window.
  runner_instance.context().set_now(epoch - std::chrono::seconds(59));
  runner_instance.context().submit(target_of("20"));
  const auto report = runner_instance.settle_closing();
  CHECK(report.refused_.empty());
  CHECK(session.placed().size() == 2);
}

TEST_CASE("a withdrawal that goes out between bars is counted in the rate window when it goes out", "[confirm][rate]") {
  // Accepted, refused or of unknown outcome, it spent a request then, not at the last bar.
  for (const int outcome : {0, 1, 2}) {
    ConfirmRig rig;
    const auto resting = listed_row("X", OrderSide::BUY, "10", "0", OrderType::LIMIT);
    install(rig.runner_instance, polled(0, "0", {resting}));
    rig.runner_instance.feed(bar_at(1, "70000"));
    const auto decided = rig.runner_instance.context().now();
    const auto sent_at = decided + std::chrono::seconds(120);
    rig.runner_instance.set_observed_at(sent_at);
    if (outcome == 1) {
      BrokerError refused;
      refused.category_ = ErrorCategory::INVALID_ARGUMENT;
      refused.reached_broker_ = true;
      refused.message_ = "the order has already been executed";
      rig.session.fail_cancel_with(refused);
    } else if (outcome == 2) {
      BrokerError lost;
      lost.category_ = ErrorCategory::TRANSPORT;
      rig.session.fail_cancel_with(lost);
    }
    rig.runner_instance.context().cancel(resting.ref_, "between bars");
    rig.runner_instance.settle_closing();
    CAPTURE(outcome);
    REQUIRE(rig.runner_instance.context().now() == decided);
    CHECK(rig.runner_instance.guard().recent_orders(sent_at + std::chrono::seconds(61)) == 0);
    CHECK(rig.runner_instance.guard().recent_orders(sent_at) == 1);
    CHECK(rig.runner_instance.guard().recent_orders(decided + std::chrono::seconds(170)) == 1);
  }
}

TEST_CASE("a filled market order no listing shows stays counted until holdings show it", "[confirm]") {
  // A market order that filled at once is in no listing, and holdings lag the fill. The
  // listing used to retire its reservation, and the next bar's target bought again.
  ConfirmRig rig;
  for (int at = 0; at < 3; ++at) {
    rig.script.push_back(target_of("10"));
  }
  rig.runner_instance.feed(bar_at(1, "70000"));
  REQUIRE(rig.session.placed().size() == 1);

  // The listing is empty and holdings still say nothing: the order is still counted.
  install(rig.runner_instance, polled(2, "0", {}));
  rig.runner_instance.feed(bar_at(2, "70000"));
  CHECK(rig.session.placed().size() == 1);
  CHECK(rig.working_buys() == Decimal64::parse("10"));
  CHECK(rig.runner_instance.unconfirmed_orders() == 1);

  // Holdings show the ten: confirmed, the row is gone, and nothing more is sent.
  install(rig.runner_instance, polled(3, "10", {}));
  rig.runner_instance.feed(bar_at(3, "70000"));
  CHECK(rig.session.placed().size() == 1);
  CHECK(rig.runner_instance.unconfirmed_orders() == 0);
  CHECK(rig.runner_instance.context().portfolio().working_.empty());
}

TEST_CASE("a listed partial fill is counted once, whatever holdings lag", "[confirm]") {
  ConfirmRig rig;
  for (int at = 0; at < 4; ++at) {
    rig.script.push_back(target_of("10"));
  }
  rig.runner_instance.feed(bar_at(1, "70000"));
  REQUIRE(rig.session.placed().size() == 1);

  // Listed with four filled, holdings not showing them yet: six listed plus four unexplained.
  install(rig.runner_instance, polled(2, "0", {listed_row("0001569139", OrderSide::BUY, "10", "4")}));
  rig.runner_instance.feed(bar_at(2, "70000"));
  CHECK(rig.session.placed().size() == 1);
  CHECK(rig.working_buys() == Decimal64::parse("10"));

  // Holdings show the four: only the listing's six remain.
  install(rig.runner_instance, polled(3, "4", {listed_row("0001569139", OrderSide::BUY, "10", "4")}));
  rig.runner_instance.feed(bar_at(3, "70000"));
  CHECK(rig.session.placed().size() == 1);
  CHECK(rig.working_buys() == Decimal64::parse("6"));
  CHECK(rig.runner_instance.unconfirmed_orders() == 1);

  // Filled and gone from the listing, holdings show all ten.
  install(rig.runner_instance, polled(4, "10", {}));
  rig.runner_instance.feed(bar_at(4, "70000"));
  CHECK(rig.session.placed().size() == 1);
  CHECK(rig.runner_instance.unconfirmed_orders() == 0);
}

TEST_CASE("an order that left the listing is settled by its history", "[confirm]") {
  ConfirmRig rig;
  for (int at = 0; at < 4; ++at) {
    rig.script.push_back(target_of("10"));
  }
  rig.runner_instance.feed(bar_at(1, "70000"));
  install(rig.runner_instance, polled(2, "0", {listed_row("0001569139", OrderSide::BUY, "10", "0")}));
  rig.runner_instance.feed(bar_at(2, "70000"));
  REQUIRE(rig.session.placed().size() == 1);
  // A listing carried it, so no history is needed while it does.
  CHECK_FALSE(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());

  // Gone from the listing, holdings unchanged: cancelled or filled, only its history says.
  install(rig.runner_instance, polled(3, "0", {}));
  REQUIRE(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());

  SECTION("ended with nothing filled: forgotten, and the target sends again") {
    rig.runner_instance.confirm_from_history({ended_row("0001569139", OrderSide::BUY, "10", "0")});
    CHECK(rig.runner_instance.unconfirmed_orders() == 0);
    rig.runner_instance.feed(bar_at(3, "70000"));
    CHECK(rig.session.placed().size() == 2);
  }

  SECTION("ended with three filled: those three wait for holdings, and only seven are sent again") {
    rig.runner_instance.confirm_from_history({ended_row("0001569139", OrderSide::BUY, "10", "3")});
    CHECK(rig.runner_instance.unconfirmed_orders() == 1);
    CHECK(rig.working_buys() == Decimal64::parse("3"));
    CHECK_FALSE(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());
    rig.runner_instance.feed(bar_at(3, "70000"));
    REQUIRE(rig.session.placed().size() == 2);
    CHECK(rig.session.placed()[1].quantity_ == Decimal64::parse("7"));
  }

  SECTION("a history row still open does not settle it") {
    auto open = ended_row("0001569139", OrderSide::BUY, "10", "0");
    open.status_ = OrderStatus::PENDING;
    rig.runner_instance.confirm_from_history({open});
    CHECK(rig.runner_instance.unconfirmed_orders() == 1);
    CHECK(rig.working_buys() == Decimal64::parse("10"));
  }

  // Order numbers repeat across days, and the history is read from the day before. Yesterday's order
  // under today's number, cancelled with nothing filled, used to settle today's filled order at zero.
  const auto sent = bar_at(1, "70000").bar_.timestamp_;
  auto yesterday = ended_row("0001569139", OrderSide::BUY, "10", "0");
  yesterday.ordered_at_ = sent - std::chrono::hours(24);
  auto today = ended_row("0001569139", OrderSide::BUY, "10", "10");
  today.status_ = OrderStatus::FILLED;
  today.ordered_at_ = sent;

  SECTION("a same-numbered order from another day does not answer for it") {
    rig.runner_instance.confirm_from_history({yesterday, today});
    CHECK(rig.runner_instance.unconfirmed_orders() == 1);
    CHECK(rig.working_buys() == Decimal64::parse("10"));
    rig.runner_instance.feed(bar_at(3, "70000"));
    CHECK(rig.session.placed().size() == 1);

    rig.runner_instance.confirm_from_history({yesterday});
    CHECK(rig.working_buys() == Decimal64::parse("10"));
  }

  SECTION("undated rows that disagree answer nothing; undated rows that agree are one answer") {
    yesterday.ordered_at_.reset();
    today.ordered_at_.reset();
    rig.runner_instance.confirm_from_history({yesterday, today});
    CHECK(rig.runner_instance.unconfirmed_orders() == 1);
    CHECK(rig.working_buys() == Decimal64::parse("10"));

    rig.runner_instance.confirm_from_history({yesterday, yesterday});
    CHECK(rig.runner_instance.unconfirmed_orders() == 0);
  }
}

TEST_CASE("a good-till-cancelled order is settled only by a history row that ends it", "[confirm]") {
  ConfirmRig rig;
  rig.script.push_back(
    strategy::OrderIntent::limit(
      samsung(), OrderSide::BUY, strategy::SizeSpec::quantity(Decimal64::parse("10")),
      *strategy::Price::checked(Decimal64::parse("70000"), samsung_reference().price_rule_),
      TimeInForce::GOOD_TILL_CANCELLED
    )
  );
  rig.runner_instance.feed(bar_at(1, "70000"));
  REQUIRE(rig.session.placed().size() == 1);
  const auto listed = listed_row("0001569139", OrderSide::BUY, "10", "0", OrderType::LIMIT);
  install(rig.runner_instance, polled(2, "0", {listed}));
  rig.runner_instance.feed(bar_at(2, "70000"));
  rig.runner_instance.feed(strategy::MarketPhase::CLOSED);
  install(rig.runner_instance, polled(3, "0", {}));
  REQUIRE(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());

  auto row = ended_row("0001569139", OrderSide::BUY, "10", "0");
  for (const auto status : {OrderStatus::PENDING, OrderStatus::CANCEL_REJECTED, OrderStatus::REPLACE_REJECTED}) {
    row.status_ = status;
    rig.runner_instance.confirm_from_history({row});
    CHECK(rig.runner_instance.unconfirmed_orders() == 1);
    CHECK(rig.working_buys() == Decimal64::parse("10"));
  }
  auto refused = row;
  refused.status_ = OrderStatus::CANCEL_REJECTED;
  row.status_ = OrderStatus::CANCELED;
  for (const auto& rows : {std::vector<OrderSnapshot>{row, refused}, std::vector<OrderSnapshot>{refused, row}}) {
    rig.runner_instance.confirm_from_history(rows);
    CHECK(rig.runner_instance.unconfirmed_orders() == 1);
    CHECK(rig.working_buys() == Decimal64::parse("10"));
  }
  rig.runner_instance.confirm_from_history({row});
  CHECK(rig.runner_instance.unconfirmed_orders() == 0);
}

namespace {
/** A placement whose request was written and whose reply never came. */
BrokerError reply_lost() {
  BrokerError error;
  error.category_ = ErrorCategory::TRANSPORT;
  error.message_ = "the reply was lost";
  return error;
}
} // namespace

TEST_CASE("an order whose reply was lost is counted until holdings show it, once a sweep finds it", "[confirm]") {
  // The sweep once found the filled order in the listing and cleared the ledger; holdings lagged
  // the fill, no listing carried it, and the next bar's target bought again -- twice the target.
  ConfirmRig rig;
  for (int at = 0; at < 4; ++at) {
    rig.script.push_back(target_of("10"));
  }
  rig.session.fail_place_with(reply_lost());
  rig.runner_instance.feed(bar_at(1, "70000"));
  rig.session.heal_place();
  REQUIRE(rig.session.placed().size() == 1);
  REQUIRE(rig.runner_instance.ledger().requires_reconcile(samsung()));
  // Counted from the send, with no reference. While the ledger holds the question the row is not shown:
  // nothing can be placed on the instrument, and a listing may already carry the order itself.
  CHECK(rig.runner_instance.unconfirmed_orders() == 1);
  rig.runner_instance.refresh_unconfirmed();
  CHECK(rig.working_buys() == Decimal64::parse("0"));

  SECTION("matched: counted on until holdings show it") {
    rig.runner_instance.ledger().resolve_after_reading_orders(samsung());
    rig.runner_instance.resolve_indeterminate_placement(samsung(), OrderSide::BUY, std::string("0001569139"));
    CHECK(rig.runner_instance.unconfirmed_orders() == 1);
    CHECK(rig.working_buys() == Decimal64::parse("10"));

    install(rig.runner_instance, polled(2, "0", {}));
    rig.runner_instance.feed(bar_at(2, "70000"));
    CHECK(rig.session.placed().size() == 1);
    CHECK(rig.working_buys() == Decimal64::parse("10"));

    install(rig.runner_instance, polled(3, "10", {}));
    rig.runner_instance.feed(bar_at(3, "70000"));
    CHECK(rig.session.placed().size() == 1);
    CHECK(rig.runner_instance.unconfirmed_orders() == 0);
    CHECK(rig.runner_instance.context().portfolio().working_.empty());
  }

  SECTION("matched while resting: the listing covers it, by the reference the sweep named") {
    rig.runner_instance.ledger().resolve_after_reading_orders(samsung());
    rig.runner_instance.resolve_indeterminate_placement(samsung(), OrderSide::BUY, std::string("0001569139"));
    install(rig.runner_instance, polled(2, "0", {listed_row("0001569139", OrderSide::BUY, "10", "0")}));
    rig.runner_instance.feed(bar_at(2, "70000"));
    CHECK(rig.session.placed().size() == 1);
    CHECK(rig.working_buys() == Decimal64::parse("10"));
  }

  SECTION("resolved after a listing replaced the book: no row is left behind twice") {
    install(rig.runner_instance, polled(2, "0", {}));
    rig.runner_instance.ledger().resolve_after_reading_orders(samsung());
    rig.runner_instance.resolve_indeterminate_placement(samsung(), OrderSide::BUY, std::string("0001569139"));
    CHECK(rig.working_buys() == Decimal64::parse("10"));
  }

  SECTION("never placed: forgotten, and the target sends again") {
    rig.runner_instance.ledger().resolve_after_reading_orders(samsung());
    rig.runner_instance.resolve_indeterminate_placement(samsung(), OrderSide::BUY, std::nullopt);
    CHECK(rig.runner_instance.unconfirmed_orders() == 0);
    CHECK(rig.runner_instance.context().portfolio().working_.empty());
    install(rig.runner_instance, polled(2, "0", {}));
    rig.runner_instance.feed(bar_at(2, "70000"));
    CHECK(rig.session.placed().size() == 2);
  }

  SECTION("another instrument's answer, or the other side's, leaves it alone") {
    rig.runner_instance.resolve_indeterminate_placement(samsung(), OrderSide::SELL, std::nullopt);
    rig.runner_instance.resolve_indeterminate_placement(
      InstrumentId{Country::KR, Venue::COMBINED, "000660"}, OrderSide::BUY, std::nullopt
    );
    CHECK(rig.runner_instance.unconfirmed_orders() == 1);
  }
}

TEST_CASE("an order whose reply was lost carries no reference, not the previous order's", "[confirm]") {
  // `last_ref()` still names the last accepted order after a failed send. A row carrying it could be
  // withdrawn in that order's place.
  ConfirmRig rig;
  rig.script.push_back(target_of("10"));
  rig.script.push_back(target_of("0"));
  rig.script.push_back(target_of("10"));
  rig.runner_instance.feed(bar_at(1, "70000"));
  REQUIRE(rig.session.placed().size() == 1);
  install(rig.runner_instance, polled(2, "10", {}));
  rig.runner_instance.refresh_unconfirmed();
  REQUIRE(rig.runner_instance.unconfirmed_orders() == 0);

  rig.session.fail_place_with(reply_lost());
  rig.runner_instance.feed(bar_at(2, "70000"));
  rig.session.heal_place();
  REQUIRE(rig.session.placed().size() == 2);
  REQUIRE(rig.session.placed()[1].side_ == OrderSide::SELL);
  const auto& working = rig.runner_instance.context().portfolio().working_;
  REQUIRE(working.size() == 1);
  CHECK(working.front().ref_.primary_.empty());

  // From the next pass the row is not shown while the ledger holds the question, and a target opposing
  // it withdraws nothing at the broker.
  rig.runner_instance.feed(bar_at(3, "70000"));
  CHECK(rig.session.canceled().empty());
  CHECK(rig.session.placed().size() == 2);
}

TEST_CASE("a resting order whose reply was lost is not counted twice beside its own listed row", "[confirm]") {
  // A listing carries the order before any sweep names it (a failed history read,
  // an ambiguous sweep, no journal). Its reserved row beside the broker's own made 20 working for a
  // target of 10, and the target withdrew the real order -- cancels are not held by the ledger.
  ConfirmRig rig;
  auto limit_target = target_of("10");
  limit_target.limit_ = strategy::Price::checked(Decimal64::parse("69000"), samsung_reference().price_rule_);
  rig.script.push_back(limit_target);
  rig.script.push_back(limit_target);
  rig.session.fail_place_with(reply_lost());
  rig.runner_instance.feed(bar_at(1, "70000"));
  rig.session.heal_place();
  REQUIRE(rig.session.placed().size() == 1);
  REQUIRE(rig.runner_instance.ledger().requires_reconcile(samsung()));

  auto resting = listed_row("0001569139", OrderSide::BUY, "10", "0", OrderType::LIMIT);
  resting.order_.price_ = Decimal64::parse("69000");
  install(rig.runner_instance, polled(2, "0", {resting}));
  rig.runner_instance.feed(bar_at(2, "70000"));
  CHECK(rig.session.canceled().empty());
  CHECK(rig.session.placed().size() == 1);
  CHECK(rig.working_buys() == Decimal64::parse("10"));
}

TEST_CASE("an order whose reply was lost does not time out on its own", "[confirm]") {
  // Its instrument is already withheld; a timeout's mark would change nothing, and dropping the entry
  // would lose the count while the question is still open.
  ConfirmRig rig;
  rig.runner_instance.set_confirmation_timeout(std::chrono::minutes(10));
  rig.script.push_back(target_of("10"));
  rig.session.fail_place_with(reply_lost());
  rig.runner_instance.feed(bar_at(1, "70000"));
  rig.session.heal_place();
  // Twenty-nine hours on, by the loop's clock and by a holdings read, with an empty history answer.
  auto late = polled(30, "0", {});
  rig.runner_instance.set_observed_at(late.as_of_);
  install(rig.runner_instance, std::move(late));
  CHECK_FALSE(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());
  rig.runner_instance.confirm_from_history({});
  rig.runner_instance.refresh_unconfirmed();
  CHECK(rig.runner_instance.unconfirmed_orders() == 1);
  CHECK(rig.working_buys() == Decimal64::parse("0"));
  CHECK(rig.runner_instance.orders_unconfirmed_timed_out() == 0);
}

TEST_CASE("an order whose reply was lost times out once the ledger is cleared by hand", "[confirm]") {
  // An operator clearing an `ambiguous` sweep by hand lifts the hold without naming the order. If it
  // never existed, nothing would ever cover it: it times out instead, visibly, and withholds again.
  ConfirmRig rig;
  rig.runner_instance.set_confirmation_timeout(std::chrono::minutes(10));
  rig.script.push_back(target_of("10"));
  rig.session.fail_place_with(reply_lost());
  rig.runner_instance.feed(bar_at(1, "70000"));
  rig.session.heal_place();
  rig.runner_instance.ledger().resolve_after_reading_orders(samsung());

  auto late = polled(30, "0", {});
  rig.runner_instance.set_observed_at(late.as_of_);
  install(rig.runner_instance, std::move(late));
  REQUIRE(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());

  SECTION("its history has nothing for it") {
    rig.runner_instance.confirm_from_history({});
  }
  SECTION("a history row whose number is missing is not taken for it") {
    // An empty `odno`/`ord_no` reads as an empty string; it must not equal a reference not yet named.
    rig.runner_instance.confirm_from_history({ended_row("", OrderSide::BUY, "10", "0")});
  }
  rig.runner_instance.refresh_unconfirmed();
  CHECK(rig.runner_instance.orders_unconfirmed_timed_out() == 1);
  CHECK(rig.runner_instance.unconfirmed_orders() == 0);
  CHECK(rig.runner_instance.ledger().requires_reconcile(samsung()));
  CHECK(rig.session.placed().size() == 1);
}

namespace {
/** What a broker answers when asked to withdraw an order that has already filled. */
BrokerError already_finished() {
  BrokerError error;
  error.category_ = ErrorCategory::INVALID_ARGUMENT;
  error.reached_broker_ = true;
  error.broker_code_ = "cancel_refused";
  error.message_ = "the order has already been executed";
  return error;
}
} // namespace

TEST_CASE("a target does not re-place an order it only reserved while holdings lag", "[confirm]") {
  // A buy filled 7 of 10 (holdings show them), the signal turned (the 3 left withdrawn, 7 sold,
  // not yet shown), and turned back. Seven reserved on the buy side met a need of three, so the side was
  // withdrawn -- refused, the order was done -- and three sent beside it, every bar.
  ConfirmRig rig;
  rig.runner_instance.set_confirmation_timeout(std::chrono::minutes(10));
  rig.session.order_ids_ = {"B", "S", "B2", "B3"};
  rig.script.push_back(target_of("10"));
  rig.runner_instance.feed(bar_at(1, "70000"));
  install(rig.runner_instance, polled(2, "7", {listed_row("B", OrderSide::BUY, "10", "7")}));
  rig.script.push_back(target_of("0"));
  rig.runner_instance.feed(bar_at(2, "70000"));
  REQUIRE(rig.session.placed().size() == 2);
  REQUIRE(rig.session.placed()[1].side_ == OrderSide::SELL);

  // From here a withdrawal is refused: both orders are finished. Holdings still show only the buy's 7.
  rig.session.fail_cancel_with(already_finished());
  for (int bar = 3; bar <= 5; ++bar) {
    install(rig.runner_instance, polled(bar, "7", {}));
    rig.script.push_back(target_of("10"));
    rig.runner_instance.feed(bar_at(bar, "70000"));
  }
  CHECK(rig.session.placed().size() == 2);
  CHECK(rig.session.canceled().size() > 1); // still withdrawing, only not replacing
  // A refused withdrawal of a finished order neither halts the runner nor withholds the instrument
  // (the reservation plan's unwritten test 7).
  CHECK_FALSE(rig.runner_instance.local_failure().has_value());
  CHECK_FALSE(rig.runner_instance.ledger().requires_reconcile(samsung()));

  // Holdings catch up (7 bought, 7 sold: none held). Unchanged holdings settle an opposite pair only once
  // each history has said what it filled -- for the sell, never listed, past the confirmation timeout.
  auto caught_up = polled(6, "0", {});
  rig.runner_instance.set_observed_at(caught_up.as_of_);
  install(rig.runner_instance, std::move(caught_up));
  auto sold = ended_row("S", OrderSide::SELL, "7", "7");
  sold.status_ = OrderStatus::FILLED;
  rig.runner_instance.confirm_from_history({ended_row("B", OrderSide::BUY, "10", "7"), sold});
  CHECK(rig.runner_instance.orders_unconfirmed_timed_out() == 0);
  rig.script.push_back(target_of("10"));
  rig.runner_instance.feed(bar_at(6, "70000"));
  REQUIRE(rig.session.placed().size() == 3);
  CHECK(rig.session.placed()[2].side_ == OrderSide::BUY);
  CHECK(rig.session.placed()[2].quantity_ == Decimal64::parse("10"));
}

TEST_CASE("an unconfirmed order past the timeout withholds its instrument", "[confirm]") {
  // A wrong timeout costs trading on the instrument, never a duplicate: the ledger mark is cleared
  // only by an operator who has read the account.
  ConfirmRig rig;
  rig.script.push_back(target_of("10"));
  rig.runner_instance.set_confirmation_timeout(std::chrono::minutes(1));
  rig.runner_instance.feed(bar_at(1, "70000"));
  install(rig.runner_instance, polled(1, "0", {}));
  CHECK_FALSE(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());

  rig.runner_instance.set_observed_at(
    std::chrono::system_clock::time_point{} + std::chrono::hours(500001) + std::chrono::minutes(2)
  );
  REQUIRE(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());
  // The history has no answer, but the holdings in hand predate the deadline: not yet. It waits on
  // holdings now, without asking for the history again on every listing poll.
  rig.runner_instance.confirm_from_history({});
  CHECK_FALSE(rig.runner_instance.ledger().requires_reconcile(samsung()));
  CHECK(rig.runner_instance.unconfirmed_orders() == 1);
  CHECK_FALSE(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());
  // A holdings read taken past it that still does not show the order: withheld.
  auto late = polled(1, "0", {});
  late.as_of_ = late.working_as_of_ =
    std::chrono::system_clock::time_point{} + std::chrono::hours(500001) + std::chrono::minutes(2);
  install(rig.runner_instance, late);
  rig.runner_instance.refresh_unconfirmed();
  CHECK(rig.runner_instance.unconfirmed_orders() == 0);
  CHECK(rig.runner_instance.orders_unconfirmed_timed_out() == 1);
  CHECK(rig.runner_instance.ledger().requires_reconcile(samsung()));
  CHECK(rig.runner_instance.context().portfolio().working_.empty());
}

TEST_CASE("a fill its history reports is not marked when holdings come after the timeout", "[confirm]") {
  // A loop polling slower than the confirmation timeout reads the listing -- and so the history --
  // before the holdings that show the fill. The history's answer must stand until holdings arrive.
  ConfirmRig rig;
  rig.script.push_back(target_of("10"));
  rig.script.push_back(target_of("10"));
  rig.runner_instance.set_confirmation_timeout(std::chrono::minutes(1));
  rig.runner_instance.feed(bar_at(1, "70000"));
  // A market order filled at once and never listed; an hour later, the listing (empty) comes before
  // the holdings poll of that iteration, and the timeout sends the runner to the history.
  install(rig.runner_instance, polled(1, "0", {}));
  rig.runner_instance.set_observed_at(std::chrono::system_clock::time_point{} + std::chrono::hours(500002));
  REQUIRE(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());
  auto filled = ended_row("0001569139", OrderSide::BUY, "10", "10");
  filled.status_ = OrderStatus::FILLED;
  rig.runner_instance.confirm_from_history({filled});
  CHECK_FALSE(rig.runner_instance.ledger().requires_reconcile(samsung()));
  CHECK(rig.runner_instance.orders_unconfirmed_timed_out() == 0);
  CHECK(rig.runner_instance.unconfirmed_orders() == 1);
  CHECK(rig.working_buys() == Decimal64::parse("10"));
  // Settled, so it asks for no more history while it waits.
  CHECK_FALSE(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());

  SECTION("the holdings read of the same iteration confirms it; the next bar sends nothing") {
    install(rig.runner_instance, polled(2, "10", {}));
    rig.runner_instance.feed(bar_at(2, "70000"));
    CHECK(rig.runner_instance.unconfirmed_orders() == 0);
    CHECK(rig.session.placed().size() == 1);
  }

  const auto settled_at = std::chrono::system_clock::time_point{} + std::chrono::hours(500002);
  const auto holdings_at = [&](std::chrono::seconds after, const char* held) {
    auto portfolio = polled(2, held, {});
    portfolio.as_of_ = portfolio.working_as_of_ = settled_at + after;
    return portfolio;
  };

  SECTION("an hour of clock with no newer holdings read is not a timeout") {
    // The next iteration's listing poll: the clock is past the timeout, holdings are not yet read.
    rig.runner_instance.set_observed_at(settled_at + std::chrono::hours(1));
    rig.runner_instance.refresh_unconfirmed();
    CHECK_FALSE(rig.runner_instance.ledger().requires_reconcile(samsung()));
    CHECK(rig.runner_instance.unconfirmed_orders() == 1);
    // Then that iteration's holdings show the fill.
    install(rig.runner_instance, holdings_at(std::chrono::hours(1), "10"));
    rig.runner_instance.refresh_unconfirmed();
    CHECK_FALSE(rig.runner_instance.ledger().requires_reconcile(samsung()));
    CHECK(rig.runner_instance.unconfirmed_orders() == 0);
  }

  SECTION("a holdings read a timeout after settling that still lacks the fill withholds the instrument") {
    rig.runner_instance.set_observed_at(settled_at + std::chrono::minutes(2));
    install(rig.runner_instance, holdings_at(std::chrono::seconds(30), "0"));
    rig.runner_instance.refresh_unconfirmed();
    CHECK_FALSE(rig.runner_instance.ledger().requires_reconcile(samsung()));
    install(rig.runner_instance, holdings_at(std::chrono::minutes(2), "0"));
    rig.runner_instance.refresh_unconfirmed();
    CHECK(rig.runner_instance.ledger().requires_reconcile(samsung()));
    CHECK(rig.runner_instance.orders_unconfirmed_timed_out() == 1);
    CHECK(rig.runner_instance.unconfirmed_orders() == 0);
  }
}

TEST_CASE("a fill that confirmed one order is not counted again for the next", "[confirm]") {
  // Two buys inside the lag, on one instrument. Holdings showing the first must leave the second
  // counted: measured from its own baseline it would look confirmed too, and the target would buy
  // its quantity a third time.
  ConfirmRig rig;
  rig.session.order_ids_ = {"A", "B"};
  rig.script.push_back(target_of("10"));
  rig.script.push_back(target_of("20"));
  rig.script.push_back(target_of("20"));
  rig.script.push_back(target_of("20"));
  rig.runner_instance.feed(bar_at(1, "70000"));
  rig.runner_instance.feed(bar_at(2, "70000"));
  REQUIRE(rig.session.placed().size() == 2);
  CHECK(rig.runner_instance.unconfirmed_orders() == 2);

  install(rig.runner_instance, polled(3, "10", {}));
  rig.runner_instance.feed(bar_at(3, "70000"));
  CHECK(rig.runner_instance.unconfirmed_orders() == 1);
  CHECK(rig.working_buys() == Decimal64::parse("10"));
  CHECK(rig.session.placed().size() == 2);

  install(rig.runner_instance, polled(4, "10", {}));
  rig.runner_instance.feed(bar_at(4, "70000"));
  CHECK(rig.session.placed().size() == 2);
}

TEST_CASE("a resting sell a listing shows does not hold up the buy beside it", "[confirm]") {
  // Orders on both sides of one instrument are credited only together; a resting order a listing
  // shows in full adds nothing, so a protective sell does not keep a filled buy counted forever.
  ConfirmRig rig;
  rig.session.order_ids_ = {"S", "B"};
  install(rig.runner_instance, polled(0, "10", {}));
  const auto rule = samsung_reference().price_rule_;
  rig.script.push_back(
    strategy::OrderIntent::limit(
      samsung(), OrderSide::SELL, strategy::SizeSpec::quantity(Decimal64::parse("10")),
      *strategy::Price::checked(Decimal64::parse("90000"), rule)
    )
  );
  rig.script.push_back(
    strategy::OrderIntent::market(samsung(), OrderSide::BUY, strategy::SizeSpec::quantity(Decimal64::parse("5")))
  );
  rig.runner_instance.feed(bar_at(1, "70000"));
  install(rig.runner_instance, polled(1, "10", {listed_row("S", OrderSide::SELL, "10", "0", OrderType::LIMIT)}));
  rig.runner_instance.feed(bar_at(2, "70000"));
  REQUIRE(rig.session.placed().size() == 2);
  CHECK(rig.runner_instance.unconfirmed_orders() == 2);

  install(rig.runner_instance, polled(3, "15", {listed_row("S", OrderSide::SELL, "10", "0", OrderType::LIMIT)}));
  rig.runner_instance.feed(bar_at(3, "70000"));
  // The buy is confirmed; the sell stays, explained by its listing, with no row of its own.
  CHECK(rig.runner_instance.unconfirmed_orders() == 1);
  CHECK(rig.working_buys() == Decimal64::parse("0"));
  CHECK(rig.runner_instance.context().portfolio().working_.size() == 1);
}

TEST_CASE("a withdrawal of a counted order asks its history what filled", "[confirm]") {
  // Cancelled before any listing showed it: without this the entry would wait out the timeout.
  ConfirmRig rig;
  const auto rule = samsung_reference().price_rule_;
  rig.script.push_back(
    strategy::OrderIntent::limit(
      samsung(), OrderSide::BUY, strategy::SizeSpec::quantity(Decimal64::parse("10")),
      *strategy::Price::checked(Decimal64::parse("60000"), rule)
    )
  );
  rig.script.push_back(target_of("0"));
  rig.runner_instance.feed(bar_at(1, "70000"));
  REQUIRE(rig.session.placed().size() == 1);
  // The flat target withdraws the reserved buy.
  rig.runner_instance.feed(bar_at(2, "70000"));
  REQUIRE(rig.session.canceled_refs().size() == 1);
  install(rig.runner_instance, polled(2, "0", {}));
  REQUIRE(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());
  rig.runner_instance.confirm_from_history({ended_row("0001569139", OrderSide::BUY, "10", "0")});
  CHECK(rig.runner_instance.unconfirmed_orders() == 0);
  CHECK(rig.runner_instance.context().portfolio().working_.empty());
}

TEST_CASE("a DAY order's history row is final once its session closed", "[confirm]") {
  // A broker may leave an expired DAY order's remainder on its history row, which then never reads
  // as ended.
  ConfirmRig rig;
  rig.script.push_back(target_of("10"));
  rig.runner_instance.feed(bar_at(1, "70000"));
  install(rig.runner_instance, polled(1, "0", {listed_row("0001569139", OrderSide::BUY, "10", "0")}));
  rig.runner_instance.feed(strategy::MarketPhase::CLOSED);
  install(rig.runner_instance, polled(2, "0", {}));
  auto open = ended_row("0001569139", OrderSide::BUY, "10", "0");
  open.status_ = OrderStatus::PENDING;
  REQUIRE(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());
  rig.runner_instance.confirm_from_history({open});
  CHECK(rig.runner_instance.unconfirmed_orders() == 0);
}

TEST_CASE("a runner that sends to no broker keeps no unconfirmed orders", "[confirm]") {
  runner::DryRunner<HoldTen, WithWorkingOrders> dry;
  dry.context().set_instrument(samsung_reference());
  dry.context().set_phase(strategy::MarketPhase::OPEN);
  dry.context().set_last_price(samsung(), Decimal64::parse("70000"));
  dry.feed(bar_at(1, "70000"));
  CHECK(dry.unconfirmed_orders() == 0);
}

TEST_CASE("a withdrawal the binding refused says so on its own entry") {
  // The cancellation half of the same rule. Both refusals land in `rejected_cancel_` because the
  // order's fate is the same -- it was not withdrawn -- and the entry says which, because a later
  // instruction in the same pass clears the executor's last error.
  FakeSession<SellableInHoldings> session;
  strategy::RiskLimits limits;
  limits.enforce_sellable_quantity_ = true;

  FlipRunner<SellableInHoldings> live_runner(
    FlipTarget{}, limits, 512, live::SessionExecutor<FakeSession<SellableInHoldings>>(session)
  );
  live_runner.context().set_instrument(samsung_reference());
  live_runner.context().set_phase(strategy::MarketPhase::OPEN);
  live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));

  strategy::Portfolio<FakeBroker> portfolio = held_position<SellableInHoldings>("10", "10");
  // A row the broker listed with no reference of its own: nothing can address it, so the binding
  // refuses rather than asking a broker to withdraw an order identified by an empty string.
  WorkingOrder<FakeBroker> unaddressable;
  unaddressable.order_.instrument_ = samsung();
  unaddressable.order_.side_ = OrderSide::SELL;
  unaddressable.order_.status_ = OrderStatus::PENDING;
  unaddressable.order_.quantity_ = Decimal64::parse("10");
  unaddressable.order_.execution_.filled_quantity_ = Decimal64::parse("0");
  unaddressable.amendable_quantity_ = Decimal64::parse("10");
  portfolio.working_.push_back(unaddressable);
  live_runner.context().set_portfolio(portfolio);

  // Bar one targets flat, which the resting sell already achieves; bar two targets long, so the
  // sell opposes it and must be withdrawn.
  live_runner.feed(bar_at(1, "70000"));
  const auto second = live_runner.feed(bar_at(2, "70000"));

  REQUIRE(second.rejected_cancel_.size() == 1);
  CHECK_FALSE(second.rejected_cancel_[0].by_broker_);
  CHECK(second.would_cancel_.empty());
  CHECK(session.canceled().empty());
}

/** Buys one share every bar, plainly. */
struct BuysOne {
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    ctx.submit(
      strategy::OrderIntent::market(
        bar.instrument_, OrderSide::BUY, strategy::SizeSpec::quantity(Decimal64::parse("1"))
      )
    );
  }
};

/** Buys on every bar and flattens on a stop, so the closing pass places an order of its own. */
struct SellsOnStop {
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    ctx.submit(
      strategy::OrderIntent::market(
        bar.instrument_, OrderSide::BUY, strategy::SizeSpec::quantity(Decimal64::parse("1"))
      )
    );
  }
};

/** Buys one share at a stated limit, so the order carries a price a band could move. */
struct LimitBuy {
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
    ctx.submit(
      strategy::OrderIntent::limit(
        bar.instrument_, OrderSide::BUY, strategy::SizeSpec::quantity(Decimal64::parse("1")), *limit
      )
    );
  }
};

/** Sells one share at a stated limit, so an exit can be priced below a floor. */
struct LimitSell {
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    const auto reference = ctx.instrument(bar.instrument_);
    if (!reference) {
      return;
    }
    const auto limit = strategy::Price::checked(Decimal64::parse("60000"), reference->price_rule_);
    if (!limit) {
      return;
    }
    ctx.submit(
      strategy::OrderIntent::limit(
        bar.instrument_, OrderSide::SELL, strategy::SizeSpec::quantity(Decimal64::parse("1")), *limit
      )
    );
  }
};

TEST_CASE("only a refusal for want of a broker is about the connection") {
  // The rule `Runner` keeps an unsent instruction by: never written, and not the client's own
  // validation, which would refuse the same instruction again.
  BrokerError error;
  error.reached_broker_ = false;
  for (
    const auto category :
    {ErrorCategory::TRANSPORT, ErrorCategory::CANCELLED, ErrorCategory::AUTHENTICATION, ErrorCategory::PROTOCOL}
  ) {
    error.category_ = category;
    CHECK(runner::broker_unreachable(error));
  }
  error.category_ = ErrorCategory::INVALID_ARGUMENT;
  CHECK_FALSE(runner::broker_unreachable(error));
  // A request that was written is never this, whatever its category: it may exist.
  error.reached_broker_ = true;
  error.category_ = ErrorCategory::TRANSPORT;
  CHECK_FALSE(runner::broker_unreachable(error));
  CHECK_FALSE(runner::broker_rate_limited(error));
  // A rate limit the broker answered is about the moment, not the instruction.
  error.category_ = ErrorCategory::RATE_LIMIT;
  CHECK(runner::broker_rate_limited(error));
  CHECK_FALSE(runner::broker_unreachable(error));
}

TEST_CASE("a target the broker could not be reached for is planned again once it answers") {
  // A daily strategy's target, released at the open into a dropped connection, used to be
  // dropped, so the trade waited a day for the next bar. It is kept -- and offered again only after a
  // holdings read newer than the failure, so a dead connection is not retried every tick.
  FakeSession<WithoutKey> session;
  LiveRunner live_runner(HoldTen{}, {}, 512, live::SessionExecutor<FakeSession<WithoutKey>>(session));
  live_runner.context().set_instrument(samsung_reference());
  live_runner.context().set_phase(strategy::MarketPhase::OPEN);
  live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));
  auto portfolio = held_position<WithoutKey>("0", nullptr);
  live_runner.context().set_portfolio(portfolio);

  session.fail_next_token(ErrorCategory::TRANSPORT);
  const auto first = live_runner.feed(bar_at(1, "70000"));
  REQUIRE(first.rejected_.size() == 1);
  CHECK(first.rejected_[0].reason_ == strategy::RejectReason::BINDING_REFUSED);
  CHECK(session.placed().empty());
  CHECK(live_runner.targets_retained() == 1);

  // No holdings read since: not offered again.
  const auto quiet = live_runner.retry_retained_targets();
  CHECK(quiet.would_place_.empty());
  CHECK(session.placed().empty());
  CHECK(live_runner.targets_retained() == 1);

  // A holdings read arrives, but the broker is gone again by the time the target is sent: kept once
  // more, and gated on the next read, not offered again on the next pass.
  portfolio.as_of_ += std::chrono::minutes(1);
  live_runner.context().set_portfolio(portfolio);
  session.fail_next_token(ErrorCategory::TRANSPORT);
  CHECK(live_runner.retry_retained_targets().would_place_.empty());
  CHECK(live_runner.targets_retained() == 1);
  CHECK(live_runner.retry_retained_targets().would_place_.empty());
  CHECK(session.placed().empty());

  // The broker answered a holdings read: the target is planned against it and sent.
  portfolio.as_of_ += std::chrono::minutes(1);
  live_runner.context().set_portfolio(portfolio);
  const auto again = live_runner.retry_retained_targets();
  CHECK(again.would_place_.size() == 1);
  REQUIRE(session.placed().size() == 1);
  CHECK(session.placed().front().quantity_ == Decimal64::parse("10"));
  CHECK(live_runner.targets_retained() == 0);
}

TEST_CASE("a target the broker turned away for its rate limit is planned again once it answers") {
  // KIS's `EGW00201` at a busy open: the broker answered and processed nothing. Dropped, a daily
  // strategy's order waited a day. Kept, and gated on a newer holdings read as an unreachable send is.
  FakeSession<WithoutKey> session;
  LiveRunner live_runner(HoldTen{}, {}, 512, live::SessionExecutor<FakeSession<WithoutKey>>(session));
  live_runner.context().set_instrument(samsung_reference());
  live_runner.context().set_phase(strategy::MarketPhase::OPEN);
  live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));
  auto portfolio = held_position<WithoutKey>("0", nullptr);
  live_runner.context().set_portfolio(portfolio);

  session.fail_with(ErrorCategory::RATE_LIMIT);
  const auto first = live_runner.feed(bar_at(1, "70000"));
  REQUIRE(first.rejected_.size() == 1);
  CHECK(first.rejected_[0].reason_ == strategy::RejectReason::BROKER_REFUSED);
  CHECK(live_runner.targets_retained() == 1);
  session.succeed();

  CHECK(live_runner.retry_retained_targets().would_place_.empty());
  CHECK(session.placed().size() == 1); // the refused request, counted by the fake as made

  portfolio.as_of_ += std::chrono::minutes(1);
  live_runner.context().set_portfolio(portfolio);
  CHECK(live_runner.retry_retained_targets().would_place_.size() == 1);
  CHECK(session.placed().size() == 2);
  CHECK(live_runner.targets_retained() == 0);

  SECTION("but not a broker's refusal of the instruction itself") {
    LiveRunner refused_runner(HoldTen{}, {}, 512, live::SessionExecutor<FakeSession<WithoutKey>>(session));
    refused_runner.context().set_instrument(samsung_reference());
    refused_runner.context().set_phase(strategy::MarketPhase::OPEN);
    refused_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));
    refused_runner.context().set_portfolio(portfolio);
    session.fail_with(ErrorCategory::HTTP, 400);
    REQUIRE(refused_runner.feed(bar_at(2, "70000")).rejected_.size() == 1);
    CHECK(refused_runner.targets_retained() == 0);
  }
}

TEST_CASE("an order intent the broker turned away for its rate limit is kept") {
  // Kept like a phase refusal the broker answered, with its holding, and sent once the broker answers.
  // (A keyed one is not kept: it would reuse a key the broker has seen; `keep_intent_for_phase`.)
  using Runner = runner::Runner<BuysOne, WithKey, FakeBroker, live::SessionExecutor<FakeSession<WithKey>>>;
  FakeSession<WithKey> session;
  Runner live_runner(BuysOne{}, {}, 512, live::SessionExecutor<FakeSession<WithKey>>(session));
  live_runner.context().set_instrument(samsung_reference());
  live_runner.context().set_phase(strategy::MarketPhase::OPEN);
  live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));
  auto portfolio = held_position<WithKey>("0", nullptr);
  live_runner.context().set_portfolio(portfolio);

  session.fail_with(ErrorCategory::RATE_LIMIT);
  REQUIRE(live_runner.feed(bar_at(1, "70000")).rejected_.size() == 1);
  CHECK(live_runner.intents_kept_for_phase() == 1);
  session.succeed();

  portfolio.as_of_ += std::chrono::minutes(1);
  live_runner.context().set_portfolio(portfolio);
  CHECK(live_runner.retry_retained_targets().would_place_.size() == 1);
  CHECK(live_runner.intents_kept_for_phase() == 0);
}

TEST_CASE("a target the binding refuses for good is not kept") {
  // The client's own validation would refuse it again; keeping it would only repeat the refusal.
  FakeSession<WithoutKey> session;
  LiveRunner live_runner(HoldTen{}, {}, 512, live::SessionExecutor<FakeSession<WithoutKey>>(session));
  live_runner.context().set_instrument(samsung_reference());
  live_runner.context().set_phase(strategy::MarketPhase::OPEN);
  live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));
  auto portfolio = held_position<WithoutKey>("0", nullptr);
  live_runner.context().set_portfolio(portfolio);

  session.refuse_next_locally();
  const auto first = live_runner.feed(bar_at(1, "70000"));
  REQUIRE(first.rejected_.size() == 1);
  CHECK(live_runner.targets_retained() == 0);

  portfolio.as_of_ += std::chrono::minutes(1);
  live_runner.context().set_portfolio(portfolio);
  CHECK(live_runner.retry_retained_targets().would_place_.empty());
  CHECK(session.placed().empty());
}

TEST_CASE("an order intent the broker could not be reached for is kept and sent once it answers") {
  // The protective-stop case: a kept intent released at the open into an outage was dropped, and the
  // position went unprotected for the session. It is kept with its holding, as a phase refusal is.
  using Runner = runner::Runner<BuysOne, WithKey, FakeBroker, live::SessionExecutor<FakeSession<WithKey>>>;
  FakeSession<WithKey> session;
  Runner live_runner(BuysOne{}, {}, 512, live::SessionExecutor<FakeSession<WithKey>>(session));
  live_runner.context().set_instrument(samsung_reference());
  live_runner.context().set_phase(strategy::MarketPhase::OPEN);
  live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));
  auto portfolio = held_position<WithKey>("0", nullptr);
  live_runner.context().set_portfolio(portfolio);

  session.fail_next_token();
  const auto first = live_runner.feed(bar_at(1, "70000"));
  REQUIRE(first.rejected_.size() == 1);
  CHECK(session.placed().empty());
  CHECK(live_runner.intents_kept_for_phase() == 1);

  CHECK(live_runner.retry_retained_targets().would_place_.empty());
  CHECK(live_runner.intents_kept_for_phase() == 1);

  portfolio.as_of_ += std::chrono::minutes(1);
  live_runner.context().set_portfolio(portfolio);
  const auto again = live_runner.retry_retained_targets();
  CHECK(again.would_place_.size() == 1);
  CHECK(session.placed().size() == 1);
  CHECK(live_runner.intents_kept_for_phase() == 0);
}

TEST_CASE("a broker carrying the figure in its holdings is never asked for it") {
  // The whole point of `sellable_source`: at KIS the answer is already on every position the
  // runner polls, so the check costs nothing. A test counts the requests, because "it should not
  // ask" is the kind of claim that quietly stops being true.
  FakeSession<SellableInHoldings> session;
  strategy::RiskLimits limits;
  limits.enforce_sellable_quantity_ = true;

  SellRunner<SellableInHoldings> live_runner(
    SellsAll{}, limits, 512, live::SessionExecutor<FakeSession<SellableInHoldings>>(session)
  );
  live_runner.context().set_instrument(samsung_reference());
  live_runner.context().set_phase(strategy::MarketPhase::OPEN);
  live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));
  live_runner.context().set_portfolio(held_position<SellableInHoldings>("10", "10"));

  const auto report = live_runner.feed(bar_at(1, "70000"));

  REQUIRE(session.sellable_asked().empty());
  REQUIRE(session.placed().size() == 1);
  REQUIRE(report.refused_.empty());

  // And when such a broker's position somehow carries no figure -- a field that stopped arriving,
  // a row that failed to yield one -- the capability is what stops a pointless request, not the
  // presence of the value. Without that gate this asks a broker whose answer the runner has
  // already decided comes from the snapshot.
  FakeSession<SellableInHoldings> silent;
  SellRunner<SellableInHoldings> strict(
    SellsAll{}, limits, 512, live::SessionExecutor<FakeSession<SellableInHoldings>>(silent)
  );
  strict.context().set_instrument(samsung_reference());
  strict.context().set_phase(strategy::MarketPhase::OPEN);
  strict.context().set_last_price(samsung(), Decimal64::parse("70000"));
  strict.context().set_portfolio(held_position<SellableInHoldings>("10", nullptr));

  const auto refused = strict.feed(bar_at(1, "70000"));
  REQUIRE(silent.sellable_asked().empty());
  REQUIRE(silent.placed().empty());
  REQUIRE(refused.refused_.size() == 1);
  REQUIRE(refused.refused_[0].reason_ == strategy::GuardReason::QUANTITY_NOT_SELLABLE);
}

TEST_CASE("an inquiry that fails leaves the quantity unknown, and unknown refuses") {
  FakeSession<SellableByInquiry> session;
  session.fail_with(ErrorCategory::TRANSPORT);
  strategy::RiskLimits limits;
  limits.enforce_sellable_quantity_ = true;

  SellRunner<SellableByInquiry> live_runner(
    SellsAll{}, limits, 512, live::SessionExecutor<FakeSession<SellableByInquiry>>(session)
  );
  live_runner.context().set_instrument(samsung_reference());
  live_runner.context().set_phase(strategy::MarketPhase::OPEN);
  live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));
  live_runner.context().set_portfolio(held_position<SellableByInquiry>("10", nullptr));

  const auto report = live_runner.feed(bar_at(1, "70000"));

  // Nothing was sent on a figure nobody could establish, and the refusal names the reason rather
  // than reporting a sellable quantity of zero the broker never stated.
  REQUIRE(session.placed().empty());
  REQUIRE(report.refused_.size() == 1);
  REQUIRE(report.refused_[0].reason_ == strategy::GuardReason::QUANTITY_NOT_SELLABLE);
}

// ---------------------------------------------------------------------------
// Binding in one call
// ---------------------------------------------------------------------------

TEST_CASE("an order the broker refused after a band was withheld is counted, and only then") {
  // What withholding costs, measured where the outcome is known. The band this runner is holding
  // would have moved the price; the policy declined it, the strategy's own price went out, and the
  // broker refused it. That is the whole of the argument for withholding being answerable rather
  // than merely arguable -- a run whose count tracks its rejections is a run whose band policy is
  // costing it orders.
  using Runner = runner::Runner<LimitBuy, WithKey, FakeBroker, live::SessionExecutor<FakeSession<WithKey>>>;
  FakeSession<WithKey> session;
  Runner live_runner(LimitBuy{}, {}, 512, live::SessionExecutor<FakeSession<WithKey>>(session));
  live_runner.context().set_instrument(samsung_reference());
  live_runner.context().set_phase(strategy::MarketPhase::OPEN);
  live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));
  live_runner.context().set_portfolio(held_position<WithKey>("0", nullptr));
  PriceLimits band;
  band.upper_ = Decimal64::parse("71000");
  live_runner.set_price_limits(samsung(), band);

  SECTION("the broker refuses it") {
    // Reached the broker and was refused by it, which is `SendOutcome::REJECTED`.
    session.fail_with(ErrorCategory::INVALID_ARGUMENT);
    live_runner.feed(bar_at(1, "70000"));
    CHECK(live_runner.price_bands_withheld() == 1);
    CHECK(live_runner.unclamped_orders_rejected() == 1);
  }

  SECTION("the broker accepts it") {
    // The band was still withheld -- that is the policy -- and nothing was lost by it.
    live_runner.feed(bar_at(1, "70000"));
    CHECK(live_runner.price_bands_withheld() == 1);
    CHECK(live_runner.unclamped_orders_rejected() == 0);
  }

  SECTION("the binding refuses it") {
    // No broker was asked, so the counter about brokers stays still -- and the one about everything
    // that never reached a broker moves, because a price the binding will not send is a price the
    // withheld band might have moved into range.
    session.refuse_next_locally();
    live_runner.feed(bar_at(1, "70000"));
    CHECK(live_runner.price_bands_withheld() == 1);
    CHECK(live_runner.unclamped_orders_rejected() == 0);
    CHECK(live_runner.unclamped_orders_refused() == 1);
    CHECK(session.placed().empty());
  }
}

TEST_CASE("an exit priced below a withheld floor is refused rather than lifted onto it") {
  // **The case that costs something, named rather than argued away.** A stale lower bound can only
  // raise a sell's price, so applying one makes an exit less willing -- but where the strategy's own
  // price is below *today's real* floor, the exchange refuses the order outright, and the clamped
  // price would have been accepted and could have traded. Withholding can therefore lose a fill, and
  // this is what it looks like: a reducing sell, refused, counted.
  using Runner = runner::Runner<LimitSell, WithKey, FakeBroker, live::SessionExecutor<FakeSession<WithKey>>>;
  FakeSession<WithKey> session;
  Runner live_runner(LimitSell{}, {}, 512, live::SessionExecutor<FakeSession<WithKey>>(session));
  live_runner.context().set_instrument(samsung_reference());
  live_runner.context().set_phase(strategy::MarketPhase::OPEN);
  live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));
  live_runner.context().set_portfolio(held_position<WithKey>("10", "10"));
  PriceLimits band;
  band.lower_ = Decimal64::parse("65000");
  live_runner.set_price_limits(samsung(), band);
  // Stands for the exchange refusing a price outside today's band.
  session.fail_with(ErrorCategory::INVALID_ARGUMENT);

  live_runner.feed(bar_at(1, "70000"));

  REQUIRE(session.placed().size() == 1);
  // The strategy's own price went out, not the floor the runner was holding.
  CHECK(session.placed()[0].price_ == std::optional<Decimal64>(Decimal64::parse("60000")));
  CHECK(live_runner.price_bands_withheld() == 1);
  CHECK(live_runner.unclamped_orders_rejected() == 1);
  CHECK(live_runner.unclamped_orders_refused() == 0);
}

TEST_CASE("binding reads the capabilities and the tag off the session") {
  // The repetition the factories remove, and the mismatch they make unexpressible: writing the four
  // parameters out lets a caller pair one broker's tag with another's capabilities.
  FakeSession<WithKey> session;
  auto bound = live::bind(session, HoldTen{}, {});

  STATIC_REQUIRE(std::is_same_v<decltype(bound)::Tag, FakeBroker>);
  STATIC_REQUIRE(decltype(bound)::Context::caps::has_client_order_id);

  bound.context().set_instrument(samsung_reference());
  bound.context().set_phase(strategy::MarketPhase::OPEN);
  bound.context().set_last_price(samsung(), Decimal64::parse("70000"));
  // A session-backed runner requires an account it has read; this case is about the factory's
  // wiring, so it supplies one rather than opting out of the requirement.
  bound.context().set_portfolio(held_position<WithKey>("0", nullptr));

  const auto report = bound.feed(bar_at(0, "70000"));
  REQUIRE(report.would_place_.size() == 1);
  // It reached the session, which is what `bind` is for.
  REQUIRE(session.placed().size() == 1);
}

TEST_CASE("an observing binding has the same types and nothing to send through") {
  // Same Caps and BrokerTag as the live binding, so a capability-gated strategy compiles the same
  // branch in both and observing cannot diverge from trading.
  FakeSession<WithKey> session;
  auto observing = live::bind_observer(session, HoldTen{}, {});

  STATIC_REQUIRE(std::is_same_v<decltype(observing)::Tag, FakeBroker>);
  STATIC_REQUIRE(decltype(observing)::Context::caps::has_client_order_id);

  observing.context().set_instrument(samsung_reference());
  observing.context().set_phase(strategy::MarketPhase::OPEN);
  observing.context().set_last_price(samsung(), Decimal64::parse("70000"));

  const auto report = observing.feed(bar_at(0, "70000"));
  // The decision is reported as a placement, where it belongs -- not as a refusal, which is what
  // halting the guard would have produced.
  REQUIRE(report.would_place_.size() == 1);
  REQUIRE(report.refused_.empty());
  // And the session was never touched: there is nothing to send through, rather than a check that
  // declined to send.
  REQUIRE(session.placed().empty());
}

// ---------------------------------------------------------------------------
// SessionSource: the read half of a live loop.
//
// Duck-typed on the session exactly as SessionExecutor is, so these run with no adapter and nothing
// on the wire. What they assert is the part a real broker could not be asked to demonstrate on
// demand: a rate-limit refusal, a failure mid-poll, and the same closed bar arriving twice.
// ---------------------------------------------------------------------------

namespace {

/** A strategy that counts what it was fed, so a test can prove the source actually fed it. */
struct CountEvents {
  std::size_t bars_{0};
  std::size_t quotes_{0};

  template <class Ctx>
  void on_bar(Ctx&, const strategy::BarEvent&) {
    ++bars_;
  }

  template <class Ctx>
  void on_quote(Ctx&, const strategy::QuoteEvent&) {
    ++quotes_;
  }
};

using WorkingSession = FakeSession<WithWorkingOrders>;
using BudgetSession = FakeSession<WithBuyingPower>;
using BandSession = FakeSession<WithPriceLimits>;
using NoBandSession = FakeSession<WithoutPriceLimits>;
using HistorySession = FakeSession<WithoutWorkingOrders>;
using CalendarSession = FakeSession<WithCalendar>;
using NoCalendarSession = FakeSession<WithoutCalendar>;

/** A calendar saying `date` trades, as a broker would answer. */
TradingCalendar one_day_calendar(const Date& date, bool trades = true) {
  TradingCalendar calendar;
  calendar.country_ = Country::KR;
  calendar.received_at_ = std::chrono::system_clock::now();
  calendar.days_.push_back(algotradelib::TradingDay{date, trades});
  return calendar;
}

/** A two-bar series ending at `last_close`. */
BarSeries two_bars(const char* first_close, const char* last_close) {
  BarSeries series;
  series.interval_ = BarInterval{1, BarUnit::DAY};
  series.stamp_ = BarStamp::CLOSE;
  Bar first;
  first.timestamp_ = std::chrono::system_clock::time_point{} + std::chrono::hours(24 * 100);
  first.close_ = Decimal64::parse(first_close);
  first.high_ = first.close_;
  first.low_ = first.close_;
  Bar second = first;
  second.timestamp_ = first.timestamp_ + std::chrono::hours(24);
  second.close_ = Decimal64::parse(last_close);
  second.high_ = second.close_;
  second.low_ = second.close_;
  series.bars_ = {first, second};
  return series;
}

} // namespace

namespace {

/** Fifty closed daily bars, the shape of a cold start's first read. */
BarSeries history_bars(int count) {
  BarSeries series;
  series.interval_ = BarInterval{1, BarUnit::DAY};
  series.stamp_ = BarStamp::CLOSE;
  for (int at = 0; at < count; ++at) {
    Bar bar;
    bar.timestamp_ = std::chrono::system_clock::time_point{} + std::chrono::hours(24 * (100 + at));
    bar.close_ = Decimal64::parse(std::to_string(70000 + 100 * at));
    bar.high_ = bar.close_;
    bar.low_ = bar.close_;
    series.bars_.push_back(bar);
  }
  return series;
}

/** A holdings answer stamped when it is read, so only the listing can age in these cases. */
template <typename Session, typename Clock>
class FreshHoldingsSource {
public:
  static constexpr bool provides_working_orders = true;
  static constexpr bool reports_buying_power = Session::Caps::has_buying_power;
  static constexpr bool states_calendar_sessions = Session::Caps::has_calendar_sessions;

  FreshHoldingsSource(Session& session, std::vector<InstrumentId> universe, const Clock* clock)
  : inner_(session, std::move(universe)), session_(&session), clock_(clock) {}

  template <typename Runner>
  runner::PollOutcome poll(runner::PollKind kind, Runner& runner_instance) {
    if (before_poll_) {
      before_poll_(kind);
    }
    if (kind == runner::PollKind::HOLDINGS) {
      HoldingsSnapshot snapshot;
      snapshot.received_at_ = clock_->now();
      if (held_) {
        HoldingPosition position;
        position.instrument_ = samsung();
        position.quantity_ = *held_;
        snapshot.positions_.push_back(position);
      }
      if (sellable_stated_) {
        state_sellable(snapshot);
      }
      session_->set_holdings(snapshot);
    }
    if (kind == runner::PollKind::WORKING_ORDERS && listing_fails_) {
      return runner::PollOutcome::FAILED;
    }
    const auto outcome = inner_.poll(kind, runner_instance);
    if (kind == runner::PollKind::BARS && next_bars_) {
      session_->set_bars(*next_bars_);
      next_bars_.reset();
    }
    return outcome;
  }

  /** Makes the working-order poll fail, without reaching the session, until told otherwise. */
  bool listing_fails_{false};
  /** The Samsung position every holdings read reports, or none. */
  std::optional<Decimal64> held_;
  /** What the session answers to bar queries after the next bar poll, once. */
  std::optional<BarSeries> next_bars_;
  /** Called before each poll with its kind: a read that takes time, when it moves the clock. */
  std::function<void(runner::PollKind)> before_poll_;
  /** Whether each holdings read states the sellable quantity; without it a sell asks the broker. */
  bool sellable_stated_{true};

  template <typename Runner>
  runner::PollOutcome read_order_list(Runner& runner_instance) {
    return inner_.read_order_list(runner_instance);
  }

private:
  live::SessionSource<Session> inner_;
  Session* session_;
  const Clock* clock_;
};

} // namespace

TEST_CASE("a cold start's history read places one order, not one per bar", "[own-orders]") {
  // The shipped consumer path end to end: `SessionSource` feeds the first bar read, fifty bars, after
  // the startup listing and holdings reads -- forty-nine as history (`Runner::feed_warmup`, which sends
  // nothing) and the newest live. Default limits, a target strategy. The order the newest bar sent
  // stays working until a listing replaces it; that a later bar respects it is the next case.
  using LoopRunner =
    runner::Runner<HoldTen, WithWorkingOrders, FakeBroker, live::SessionExecutor<FakeSession<WithWorkingOrders>>>;
  using Source = FreshHoldingsSource<FakeSession<WithWorkingOrders>, runner::ManualClock>;
  FakeSession<WithWorkingOrders> session;
  session.set_bars(history_bars(50));
  strategy::RiskLimits any_phase;
  any_phase.permitted_phases_ = std::nullopt;
  LoopRunner live_runner(HoldTen{}, any_phase, 512, live::SessionExecutor<FakeSession<WithWorkingOrders>>(session));
  live_runner.context().set_instrument(samsung_reference());

  const auto start = std::chrono::system_clock::time_point{} + std::chrono::hours(24 * 200);
  runner::PollSchedule schedule;
  schedule.bars_ = std::chrono::seconds(1);
  schedule.holdings_ = std::chrono::seconds(1);
  schedule.working_orders_ = std::chrono::seconds(1);
  schedule.tick_ = std::chrono::seconds(1);
  schedule.calendar_.reset();
  runner::ManualClock* clock = nullptr;
  Source source(session, {samsung()}, clock);
  runner::PollingLoop<LoopRunner, Source, runner::ManualClock> loop(
    live_runner, source, schedule, runner::ManualClock{start}
  );
  source = Source(session, {samsung()}, &loop.clock());
  loop.set_maximum_portfolio_age(std::chrono::minutes(1));
  runner::StopSource stop;

  loop.run(stop, 1);
  REQUIRE(session.placed().size() == 1);
  CHECK(session.placed()[0].quantity_ == Decimal64::parse("10"));
  REQUIRE(live_runner.context().portfolio().working_.size() == 1);
  CHECK(live_runner.context().portfolio().working_[0].reserved_);

  // The next working-order poll lists nothing -- a market order that filled at once is in no listing
  // -- and holdings do not show the fill yet. The order stays counted, so nothing is sent again (a
  // listing that retired it once let a target buy twice).
  loop.run(stop, 1);
  REQUIRE(live_runner.context().portfolio().working_.size() == 1);
  CHECK(live_runner.context().portfolio().working_[0].reserved_);
  CHECK(live_runner.unconfirmed_orders() == 1);
  CHECK(session.placed().size() == 1);

  // Holdings show the ten: the order is confirmed, its row is gone, and still nothing more is sent.
  source.held_ = Decimal64::parse("10");
  loop.run(stop, 1);
  CHECK(live_runner.context().portfolio().working_.empty());
  CHECK(live_runner.unconfirmed_orders() == 0);
  CHECK(session.placed().size() == 1);

  // A wrapper forwarding only the one-argument feeds still compiles and trades with the intraday policy off.
  using Wrapped = ForwardsOneArgumentFeeds<LoopRunner>;
  STATIC_REQUIRE_FALSE(live::session_source_detail::feeds_with_session<Wrapped, strategy::BarEvent>::value);
  FakeSession<WithWorkingOrders> wrapped_session;
  wrapped_session.set_bars(history_bars(50));
  Wrapped wrapped(HoldTen{}, any_phase, 512, live::SessionExecutor<FakeSession<WithWorkingOrders>>(wrapped_session));
  wrapped.context().set_instrument(samsung_reference());
  Source wrapped_source(wrapped_session, {samsung()}, clock);
  runner::PollingLoop<Wrapped, Source, runner::ManualClock> wrapped_loop(
    wrapped, wrapped_source, schedule, runner::ManualClock{start}
  );
  wrapped_source = Source(wrapped_session, {samsung()}, &wrapped_loop.clock());
  wrapped_loop.set_maximum_portfolio_age(std::chrono::minutes(1));
  wrapped_loop.run(stop, 1);
  CHECK(wrapped_session.placed().size() == 1);
  // Turning the policy on, it is refused rather than run without the sessions its sends are fenced against.
  wrapped.set_intraday_live(true);
  CHECK_THROWS_AS(wrapped_loop.run(stop, 1), std::logic_error);

  // One with the old interface, none of the policy's members, compiles and trades as before.
  using Old = WithoutPolicy<LoopRunner>;
  STATIC_REQUIRE_FALSE(runner::runner_has_intraday_policy<Old>::value);
  STATIC_REQUIRE(runner::runner_has_intraday_policy<LoopRunner>::value);
  FakeSession<WithWorkingOrders> old_session;
  old_session.set_bars(history_bars(50));
  Old old(HoldTen{}, any_phase, 512, live::SessionExecutor<FakeSession<WithWorkingOrders>>(old_session));
  old.context().set_instrument(samsung_reference());
  Source old_source(old_session, {samsung()}, clock);
  runner::PollingLoop<Old, Source, runner::ManualClock> old_loop(old, old_source, schedule, runner::ManualClock{start});
  old_source = Source(old_session, {samsung()}, &old_loop.clock());
  old_loop.set_maximum_portfolio_age(std::chrono::minutes(1));
  old_loop.run(stop, 1);
  CHECK(old_session.placed().size() == 1);

  // One that turns the policy on without the clocks it runs on is refused.
  using Partial = WithoutWallClock<LoopRunner>;
  STATIC_REQUIRE_FALSE(runner::runner_has_intraday_policy<Partial>::value);
  FakeSession<WithWorkingOrders> partial_session;
  Partial partial(HoldTen{}, any_phase, 512, live::SessionExecutor<FakeSession<WithWorkingOrders>>(partial_session));
  partial.set_intraday_live(true);
  Source partial_source(partial_session, {samsung()}, clock);
  runner::PollingLoop<Partial, Source, runner::ManualClock> partial_loop(
    partial, partial_source, schedule, runner::ManualClock{start}
  );
  CHECK_THROWS_AS(partial_loop.run(stop, 1), std::logic_error);
}

TEST_CASE("a read longer than the portfolio age withholds its decision until a fresh read", "[own-orders]") {
  // The loop ages holdings and the listing at the start of an iteration, and bars are read last: a slow
  // read planned against an account older than the age allowed. The runner ages the plan on the loop's
  // clock, by the older of the holdings and the listing.
  using LoopRunner =
    runner::Runner<HoldTen, WithWorkingOrders, FakeBroker, live::SessionExecutor<FakeSession<WithWorkingOrders>>>;
  using Source = FreshHoldingsSource<FakeSession<WithWorkingOrders>, runner::ManualClock>;
  FakeSession<WithWorkingOrders> session;
  session.set_bars(history_bars(50));
  strategy::RiskLimits any_phase;
  any_phase.permitted_phases_ = std::nullopt;
  LoopRunner live_runner(HoldTen{}, any_phase, 512, live::SessionExecutor<FakeSession<WithWorkingOrders>>(session));
  live_runner.context().set_instrument(samsung_reference());
  live_runner.set_intraday_live(true);
  const auto start = std::chrono::system_clock::time_point{} + std::chrono::hours(24 * 200);
  runner::PollSchedule schedule;
  schedule.bars_ = std::chrono::seconds(1);
  schedule.holdings_ = std::chrono::seconds(1);
  schedule.working_orders_ = std::chrono::seconds(1);
  schedule.tick_ = std::chrono::seconds(1);
  schedule.calendar_.reset();
  Source source(session, {samsung()}, nullptr);
  runner::PollingLoop<LoopRunner, Source, runner::ManualClock> loop(
    live_runner, source, schedule, runner::ManualClock{start}
  );
  source = Source(session, {samsung()}, &loop.clock());
  loop.set_maximum_portfolio_age(std::chrono::minutes(1));
  runner::StopSource stop;
  // Which read takes two minutes; every listing is stamped when it is read, as a live adapter stamps it.
  auto slow = runner::PollKind::BARS;
  SECTION("a bar read of two minutes") {
    slow = runner::PollKind::BARS;
  }
  SECTION("fresh holdings read two minutes after the listing") {
    slow = runner::PollKind::HOLDINGS;
  }
  bool slowly = true;
  source.before_poll_ = [&](runner::PollKind kind) {
    if (kind == runner::PollKind::WORKING_ORDERS) {
      WorkingOrders<FakeBroker> listing;
      listing.received_at_ = loop.clock().now();
      session.set_working_orders(listing);
    }
    if (slowly && kind == slow) {
      loop.clock().advance(std::chrono::minutes(2));
    }
  };

  // The newest bar's target is withheld: nothing is placed or cancelled.
  loop.run(stop, 1);
  CHECK(session.placed().empty());
  CHECK(session.canceled_refs().empty());
  CHECK(live_runner.targets_retained() == 1);

  // Quick reads: the next iteration's account is fresh, and the kept target is placed once.
  slowly = false;
  loop.run(stop, 1);
  REQUIRE(session.placed().size() == 1);
  CHECK(session.placed()[0].quantity_ == Decimal64::parse("10"));
}

TEST_CASE("a run that polls no working-order listing holds, whatever its age policy", "[own-orders]") {
  // The reservation lives until a working-order listing replaces it, so a run that never polls one
  // would keep an expired or refused order "working" and stop chasing its target. Opting out of a
  // holdings age is not opting out of a listing, so an unbounded age does not lift this.
  using LoopRunner =
    runner::Runner<HoldTen, WithWorkingOrders, FakeBroker, live::SessionExecutor<FakeSession<WithWorkingOrders>>>;
  using Source = FreshHoldingsSource<FakeSession<WithWorkingOrders>, runner::ManualClock>;
  static_assert(LoopRunner::keeps_sent_orders_until_listed, "a live binding keeps its orders");
  FakeSession<WithWorkingOrders> session;
  session.set_bars(history_bars(3));
  strategy::RiskLimits any_phase;
  any_phase.permitted_phases_ = std::nullopt;
  LoopRunner live_runner(HoldTen{}, any_phase, 512, live::SessionExecutor<FakeSession<WithWorkingOrders>>(session));
  live_runner.context().set_instrument(samsung_reference());

  const auto start = std::chrono::system_clock::time_point{} + std::chrono::hours(24 * 200);
  runner::PollSchedule schedule;
  schedule.bars_ = std::chrono::seconds(1);
  schedule.holdings_ = std::chrono::seconds(1);
  schedule.tick_ = std::chrono::seconds(1);
  schedule.calendar_.reset();
  Source source(session, {samsung()}, nullptr);
  runner::PollingLoop<LoopRunner, Source, runner::ManualClock> loop(
    live_runner, source, schedule, runner::ManualClock{start}
  );
  source = Source(session, {samsung()}, &loop.clock());
  loop.allow_unbounded_portfolio_age();
  runner::StopSource stop;

  const auto report = loop.run(stop, 3);
  CHECK(session.placed().empty());
  REQUIRE(report.final_gate_.has_value());
  CHECK(*report.final_gate_ == strategy::HaltReason::PORTFOLIO_STALE);
  std::size_t said = 0;
  for (const auto& note : report.notes_) {
    if (note.find("no working-order cadence") != std::string::npos) {
      ++said;
    }
  }
  CHECK(said == 1);
}

TEST_CASE("a listing older than the portfolio age policy holds the loop until one is read", "[own-orders]") {
  // Polled, but failing: the listing ages past the policy and the loop holds, naming it once; the
  // next listing that arrives lifts the hold.
  using LoopRunner =
    runner::Runner<HoldTen, WithWorkingOrders, FakeBroker, live::SessionExecutor<FakeSession<WithWorkingOrders>>>;
  using Source = FreshHoldingsSource<FakeSession<WithWorkingOrders>, runner::ManualClock>;
  FakeSession<WithWorkingOrders> session;
  strategy::RiskLimits any_phase;
  any_phase.permitted_phases_ = std::nullopt;
  LoopRunner live_runner(HoldTen{}, any_phase, 512, live::SessionExecutor<FakeSession<WithWorkingOrders>>(session));
  live_runner.context().set_instrument(samsung_reference());

  const auto start = std::chrono::system_clock::time_point{} + std::chrono::hours(24 * 200);
  runner::PollSchedule schedule;
  schedule.holdings_ = std::chrono::seconds(1);
  schedule.working_orders_ = std::chrono::seconds(1);
  schedule.tick_ = std::chrono::seconds(1);
  schedule.calendar_.reset();
  Source source(session, {samsung()}, nullptr);
  runner::PollingLoop<LoopRunner, Source, runner::ManualClock> loop(
    live_runner, source, schedule, runner::ManualClock{start}
  );
  source = Source(session, {samsung()}, &loop.clock());
  loop.set_maximum_portfolio_age(std::chrono::seconds(3));
  runner::StopSource stop;

  const auto early = loop.run(stop, 2);
  CHECK_FALSE(early.final_gate_.has_value());

  // Four failing listings: fewer than the loop's abandonment limit, so the run is held, not given up.
  source.listing_fails_ = true;
  const auto late = loop.run(stop, 4);
  CHECK_FALSE(late.abandoned_);
  REQUIRE(late.final_gate_.has_value());
  std::size_t said = 0;
  for (const auto& note : late.notes_) {
    if (note.find("working-order listing older than the portfolio age policy") != std::string::npos) {
      ++said;
    }
  }
  CHECK(said == 1);

  source.listing_fails_ = false;
  const auto healed = loop.run(stop, 2);
  CHECK_FALSE(healed.final_gate_.has_value());
}

namespace {

/** Records every close it is shown, so a test can tell a forming bar from a closed one. */
struct RecordsCloses {
  std::vector<std::string> closes_;

  template <class Ctx>
  void on_bar(Ctx&, const strategy::BarEvent& bar) {
    closes_.push_back(bar.bar_.close_.str());
  }
};

/** Two daily bars stamped at their open, the second the session still trading at `second_close`. */
BarSeries daily_with_forming(const char* second_close) {
  BarSeries series;
  series.interval_ = BarInterval{1, BarUnit::DAY};
  series.stamp_ = BarStamp::OPEN;
  Bar first;
  first.timestamp_ = std::chrono::system_clock::time_point{} + std::chrono::hours(24 * 300);
  first.open_ = Decimal64::parse("70000");
  first.close_ = Decimal64::parse("70500");
  first.high_ = first.close_;
  first.low_ = first.open_.value();
  Bar second = first;
  second.timestamp_ = first.timestamp_ + std::chrono::hours(24);
  second.close_ = Decimal64::parse(second_close);
  second.high_ = second.close_;
  series.bars_ = {first, second};
  return series;
}

} // namespace

TEST_CASE("a bar whose period has not ended is not fed, and its close is fed once it has", "[forming]") {
  // Every shipped adapter's daily query runs up to today, and the broker answers today's row while
  // the session trades. Fed, the strategy decided on the price so far as a close, and the real close
  // never arrived because the bar's timestamp had already been seen.
  using LoopRunner =
    runner::Runner<RecordsCloses, WithWorkingOrders, FakeBroker, live::SessionExecutor<FakeSession<WithWorkingOrders>>>;
  FakeSession<WithWorkingOrders> session;
  session.set_bars(daily_with_forming("71000"));
  LoopRunner live_runner(RecordsCloses{}, {}, 512, live::SessionExecutor<FakeSession<WithWorkingOrders>>(session));
  live_runner.context().set_instrument(samsung_reference());

  live::SessionSource<FakeSession<WithWorkingOrders>> source(session, {samsung()});
  runner::PollSchedule schedule;
  schedule.bars_ = std::chrono::minutes(1);
  schedule.tick_ = std::chrono::minutes(1);
  schedule.calendar_.reset();
  // Three hours into the second bar's day: the first bar has ended, the second has not.
  const auto midday = std::chrono::system_clock::time_point{} + std::chrono::hours(24 * 301 + 3);
  runner::PollingLoop<LoopRunner, decltype(source), runner::ManualClock> loop(
    live_runner, source, schedule, runner::ManualClock{midday}
  );
  loop.allow_unbounded_portfolio_age();
  loop.allow_absent_portfolio();
  runner::StopSource stop;

  loop.run(stop, 3);
  REQUIRE(live_runner.strategy().closes_ == std::vector<std::string>{"70500"});
  CHECK(source.bars_not_yet_closed() >= 1);
  // The decision instant is the first bar's period end, never ahead of the clock.
  CHECK_FALSE(midday < live_runner.context().now());

  // The session closes at 72,000 and the day ends; the next poll feeds the bar once, closed.
  session.set_bars(daily_with_forming("72000"));
  loop.clock().advance(std::chrono::hours(22));
  loop.run(stop, 3);
  REQUIRE(live_runner.strategy().closes_ == std::vector<std::string>{"70500", "72000"});

  // The loop has handed off: a poll by hand, on a reply received after the next day's bar ended, feeds it, though
  // the loop's last observation is earlier (it bounds a poll only while a loop runs).
  auto next_day = daily_with_forming("72000");
  Bar third = next_day.bars_[1];
  third.timestamp_ += std::chrono::hours(24);
  third.close_ = Decimal64::parse("73000");
  next_day.bars_.push_back(third);
  next_day.received_at_ = third.timestamp_ + std::chrono::hours(25);
  session.set_bars(next_day);
  REQUIRE(source.poll(runner::PollKind::BARS, live_runner) == runner::PollOutcome::UPDATED);
  CHECK(live_runner.strategy().closes_ == std::vector<std::string>{"70500", "72000", "73000"});
}

TEST_CASE("a minute bar stamped at its open is fed once its minute has ended", "[forming]") {
  // KIS and Kiwoom stamp a minute bar with the start of its minute, and the newest row of a read is
  // the minute in progress. A minute's end comes from its interval's length, not from a daily rule.
  // And from the loop's reading before the read, not from the receipt: a read that began inside the
  // minute and was received after it ended (KIS stamps its receipt after its last page) carries the
  // minute as it stood when asked.
  using LoopRunner =
    runner::Runner<RecordsCloses, WithWorkingOrders, FakeBroker, live::SessionExecutor<FakeSession<WithWorkingOrders>>>;
  const auto minutes = [](const char* second_close) {
    auto series = daily_with_forming(second_close);
    series.interval_ = BarInterval{1, BarUnit::MINUTE};
    series.bars_[1].timestamp_ = series.bars_[0].timestamp_ + std::chrono::minutes(1);
    return series;
  };
  // Thirty seconds into the second minute: the first has ended, the second has not.
  const auto inside = std::chrono::system_clock::time_point{} + std::chrono::hours(24 * 300) + std::chrono::minutes(1) +
    std::chrono::seconds(30);
  auto received_late = minutes("71000");
  received_late.received_at_ = inside + std::chrono::seconds(40);
  FakeSession<WithWorkingOrders> session;
  session.set_bars(received_late);
  LoopRunner live_runner(RecordsCloses{}, {}, 512, live::SessionExecutor<FakeSession<WithWorkingOrders>>(session));
  live_runner.context().set_instrument(samsung_reference());
  live_runner.set_intraday_live(true);
  live::SessionSource<FakeSession<WithWorkingOrders>> source(session, {samsung()});
  runner::PollSchedule schedule;
  schedule.bars_ = std::chrono::seconds(10);
  schedule.tick_ = std::chrono::seconds(10);
  schedule.calendar_.reset();
  runner::PollingLoop<LoopRunner, decltype(source), runner::ManualClock> loop(
    live_runner, source, schedule, runner::ManualClock{inside}
  );
  loop.allow_unbounded_portfolio_age();
  loop.allow_absent_portfolio();
  runner::StopSource stop;

  loop.run(stop, 2);
  REQUIRE(live_runner.strategy().closes_ == std::vector<std::string>{"70500"});
  CHECK(source.bars_not_yet_closed() == 1);

  // The minute ends at 72,000; the next poll feeds it once, and later polls do not repeat it.
  session.set_bars(minutes("72000"));
  loop.clock().advance(std::chrono::seconds(40));
  loop.run(stop, 3);
  REQUIRE(live_runner.strategy().closes_ == std::vector<std::string>{"70500", "72000"});
}

namespace {

/** 00:00 KST on day `day` after the epoch, which is how every shipped adapter stamps a daily bar. */
std::chrono::system_clock::time_point kst_midnight(int day) {
  return std::chrono::system_clock::time_point{} + std::chrono::hours(24 * day) - std::chrono::hours(9);
}

/** Two daily bars, stamped at 00:00 KST on the two days before `day`. */
BarSeries kst_daily_before(int day) {
  BarSeries series;
  series.interval_ = BarInterval{1, BarUnit::DAY};
  series.stamp_ = BarStamp::OPEN;
  for (int back = 2; back >= 1; --back) {
    Bar bar;
    bar.timestamp_ = kst_midnight(day - back);
    bar.open_ = Decimal64::parse("70000");
    bar.close_ = Decimal64::parse("70000");
    bar.high_ = bar.close_;
    bar.low_ = bar.close_;
    series.bars_.push_back(bar);
  }
  return series;
}

/** A calendar on which `day` and the days either side of it trade. */
TradingCalendar trading_around(int day) {
  TradingCalendar calendar;
  calendar.country_ = Country::KR;
  calendar.received_at_ = kst_midnight(day);
  for (int at = day - 3; at <= day + 1; ++at) {
    calendar.days_.push_back(
      TradingDay{strategy::SessionWindow::krx().local_date(kst_midnight(at) + std::chrono::hours(12)), true}
    );
  }
  return calendar;
}

template <typename Strategy>
using PhaseRunner =
  runner::Runner<Strategy, WithCalendar, FakeBroker, live::SessionExecutor<FakeSession<WithCalendar>>>;
using PhaseSource = FreshHoldingsSource<FakeSession<WithCalendar>, runner::ManualClock>;

/** Polls every half hour, the listing too, from 00:30 KST on `day`, with a stated portfolio age. */
runner::PollSchedule half_hourly() {
  runner::PollSchedule schedule;
  schedule.bars_ = std::chrono::minutes(30);
  schedule.holdings_ = std::chrono::minutes(30);
  schedule.working_orders_ = std::chrono::minutes(30);
  schedule.calendar_ = std::chrono::hours(6);
  schedule.tick_ = std::chrono::minutes(30);
  return schedule;
}

constexpr int trading_day = 400;

} // namespace

TEST_CASE("a daily target decided before the open is placed once, at the open", "[phase-retain]") {
  // Every shipped adapter stamps a daily bar at 00:00 KST, so its period ends at the next midnight
  // and `SessionSource` feeds it then, while the market is shut. The default phase limit refused the
  // entry and the target was dropped: a daily strategy under default limits never opened a position.
  FakeSession<WithCalendar> session;
  session.set_bars(kst_daily_before(trading_day));
  session.set_calendar(trading_around(trading_day));
  PhaseRunner<HoldTen> live_runner(HoldTen{}, {}, 512, live::SessionExecutor<FakeSession<WithCalendar>>(session));
  live_runner.context().set_instrument(samsung_reference());
  PhaseSource source(session, {samsung()}, nullptr);
  runner::PollingLoop<PhaseRunner<HoldTen>, PhaseSource, runner::ManualClock> loop(
    live_runner, source, half_hourly(), runner::ManualClock{kst_midnight(trading_day) + std::chrono::minutes(30)}
  );
  source = PhaseSource(session, {samsung()}, &loop.clock());
  loop.set_maximum_portfolio_age(std::chrono::hours(1));
  runner::StopSource stop;

  // 00:30 to 08:30 KST: the bar is fed, the entry refused for the phase, and the target kept.
  loop.run(stop, 17);
  CHECK(session.placed().empty());
  CHECK(live_runner.targets_retained_for_phase() == 1);

  // Through the open: placed once, in the first open iteration, and not again.
  loop.run(stop, 6);
  REQUIRE(session.placed().size() == 1);
  CHECK(session.placed()[0].side_ == OrderSide::BUY);
  CHECK(live_runner.targets_retained() == 0);
}

TEST_CASE("an exit a broker refuses out of session is placed once the session opens", "[phase-retain]") {
  // The phase limit admits an order that reduces a position in any phase, and a broker that is not
  // taking orders at midnight refuses it. Refused, the target used to wait for its next bar -- the
  // next midnight, refused again -- so a daily strategy could enter and never leave.
  FakeSession<WithCalendar> session;
  session.set_bars(kst_daily_before(trading_day));
  session.set_calendar(trading_around(trading_day));
  BrokerError closed;
  closed.category_ = ErrorCategory::INVALID_ARGUMENT;
  closed.broker_code_ = "40580000";
  closed.message_ = "not an order-acceptance time";
  // A refusal for an opposite order on the instrument is not carried: the open says nothing about it.
  const bool opposing = GENERATE(false, true);
  closed.opposing_order_pending_ = opposing;
  session.fail_place_with(closed);
  PhaseRunner<SellsAll> live_runner(SellsAll{}, {}, 512, live::SessionExecutor<FakeSession<WithCalendar>>(session));
  live_runner.context().set_instrument(samsung_reference());
  PhaseSource source(session, {samsung()}, nullptr);
  runner::PollingLoop<PhaseRunner<SellsAll>, PhaseSource, runner::ManualClock> loop(
    live_runner, source, half_hourly(), runner::ManualClock{kst_midnight(trading_day) + std::chrono::minutes(30)}
  );
  source = PhaseSource(session, {samsung()}, &loop.clock());
  source.held_ = Decimal64::parse("10");
  loop.set_maximum_portfolio_age(std::chrono::hours(1));
  runner::StopSource stop;

  // The first poll feeds both history bars; only the newest may send, and its exit is sent and
  // refused (the fake records every attempt). Then nothing more all night: a target kept for the
  // phase is not retried until the phase admits it, so a closed market is not asked again every half
  // hour.
  const auto night = loop.run(stop, 17);
  CHECK(night.orders_broker_refused_ == 1);
  CHECK(session.placed().size() == 1);
  CHECK(live_runner.targets_retained_for_phase() == (opposing ? 0 : 1));

  // The broker takes orders again, and the exit goes out once at the open.
  session.heal_place();
  loop.run(stop, 6);
  if (opposing) {
    CHECK(session.placed().size() == 1);
    return;
  }
  REQUIRE(session.placed().size() == 2);
  CHECK(session.placed()[1].side_ == OrderSide::SELL);
  CHECK(session.placed()[1].quantity_ == Decimal64::parse("10"));
  CHECK(live_runner.targets_retained() == 0);
}

TEST_CASE("a runner that keeps no decision across phases places nothing at the open from before it", "[phase-retain]") {
  // On intraday bars a decision kept past its session went out at the next open on a bar hours old.
  // `set_intraday_live(true)` keeps neither kind the phase refuses (the guard's refusal of
  // an entry, a broker's refusal of an exit let out of session), nor, across a phase change, a target
  // kept for another reason (here stale holdings before the close).
  BrokerError closed;
  closed.category_ = ErrorCategory::INVALID_ARGUMENT;
  closed.broker_code_ = "40580000";
  closed.message_ = "not an order-acceptance time";
  {
    FakeSession<WithCalendar> session;
    session.set_bars(kst_daily_before(trading_day));
    session.set_calendar(trading_around(trading_day));
    PhaseRunner<HoldTen> live_runner(HoldTen{}, {}, 512, live::SessionExecutor<FakeSession<WithCalendar>>(session));
    live_runner.context().set_instrument(samsung_reference());
    live_runner.set_intraday_live(true);
    PhaseSource source(session, {samsung()}, nullptr);
    runner::PollingLoop<PhaseRunner<HoldTen>, PhaseSource, runner::ManualClock> loop(
      live_runner, source, half_hourly(), runner::ManualClock{kst_midnight(trading_day) + std::chrono::minutes(30)}
    );
    source = PhaseSource(session, {samsung()}, &loop.clock());
    loop.set_maximum_portfolio_age(std::chrono::hours(1));
    runner::StopSource stop;
    loop.run(stop, 17);
    CHECK(live_runner.targets_retained_for_phase() == 0);
    loop.run(stop, 6);
    CHECK(session.placed().empty());
  }
  {
    FakeSession<WithCalendar> session;
    session.set_bars(kst_daily_before(trading_day));
    session.set_calendar(trading_around(trading_day));
    session.fail_place_with(closed);
    PhaseRunner<SellsAll> live_runner(SellsAll{}, {}, 512, live::SessionExecutor<FakeSession<WithCalendar>>(session));
    live_runner.context().set_instrument(samsung_reference());
    live_runner.set_intraday_live(true);
    PhaseSource source(session, {samsung()}, nullptr);
    runner::PollingLoop<PhaseRunner<SellsAll>, PhaseSource, runner::ManualClock> loop(
      live_runner, source, half_hourly(), runner::ManualClock{kst_midnight(trading_day) + std::chrono::minutes(30)}
    );
    source = PhaseSource(session, {samsung()}, &loop.clock());
    source.held_ = Decimal64::parse("10");
    loop.set_maximum_portfolio_age(std::chrono::hours(1));
    runner::StopSource stop;
    const auto night = loop.run(stop, 17);
    CHECK(night.orders_broker_refused_ == 1);
    CHECK(live_runner.targets_retained_for_phase() == 0);
    session.heal_place();
    loop.run(stop, 6);
    CHECK(session.placed().size() == 1);
  }
  {
    FakeSession<WithCalendar> session;
    session.set_bars(kst_daily_before(trading_day));
    session.set_calendar(trading_around(trading_day));
    PhaseRunner<HoldTen> live_runner(HoldTen{}, {}, 512, live::SessionExecutor<FakeSession<WithCalendar>>(session));
    live_runner.context().set_instrument(samsung_reference());
    live_runner.set_intraday_live(true);
    PhaseSource source(session, {samsung()}, nullptr);
    runner::PollingLoop<PhaseRunner<HoldTen>, PhaseSource, runner::ManualClock> loop(
      live_runner, source, half_hourly(), runner::ManualClock{kst_midnight(trading_day) + std::chrono::hours(15)}
    );
    source = PhaseSource(session, {samsung()}, &loop.clock());
    source.before_poll_ = [&loop](runner::PollKind kind) {
      if (kind == runner::PollKind::BARS) {
        loop.clock().advance(std::chrono::minutes(40));
      }
    };
    loop.set_maximum_portfolio_age(std::chrono::minutes(30));
    runner::StopSource stop;
    // 15:00: the bar read takes 40 minutes, past the age, and the target is kept for the holdings.
    loop.run(stop, 1);
    CHECK(live_runner.targets_retained() == 1);
    // Every read stays slow until 09:10 the next day, so the kept target is never planned as far as the
    // phase check: dropped at the close's phase change, not released at the open.
    loop.run(stop, 15);
    CHECK(live_runner.targets_retained() == 0);
    source.before_poll_ = nullptr;
    loop.run(stop, 4);
    CHECK(session.placed().empty());
  }
  // A target kept in the first iteration of a session is that session's: it is retried, not dropped by the
  // announcement of the phase it was made in. And one kept until the next day's open, which the loop never
  // saw close (a process suspended overnight), is dropped although the phase reads the same.
  for (const bool overnight : {false, true}) {
    FakeSession<WithCalendar> session;
    session.set_calendar(trading_around(trading_day));
    PhaseRunner<HoldTen> live_runner(HoldTen{}, {}, 512, live::SessionExecutor<FakeSession<WithCalendar>>(session));
    live_runner.context().set_instrument(samsung_reference());
    live_runner.set_intraday_live(true);
    PhaseSource source(session, {samsung()}, nullptr);
    runner::PollingLoop<PhaseRunner<HoldTen>, PhaseSource, runner::ManualClock> loop(
      live_runner, source, half_hourly(),
      runner::ManualClock{kst_midnight(trading_day) + std::chrono::minutes(8 * 60 + 30)}
    );
    source = PhaseSource(session, {samsung()}, &loop.clock());
    loop.set_maximum_portfolio_age(std::chrono::minutes(30));
    runner::StopSource stop;
    // 08:30, before the open, with no bar yet; 09:00, the first open iteration: a read of 40 minutes keeps the target.
    loop.run(stop, 1);
    session.set_bars(kst_daily_before(trading_day));
    source.before_poll_ = [&loop](runner::PollKind kind) {
      if (kind == runner::PollKind::BARS) {
        loop.clock().advance(std::chrono::minutes(40));
      }
    };
    loop.run(stop, 1);
    CHECK(live_runner.targets_retained() == 1);
    source.before_poll_ = nullptr;
    if (overnight) {
      loop.clock().advance(std::chrono::hours(24));
    }
    loop.run(stop, 1);
    CHECK(session.placed().size() == (overnight ? 0U : 1U));
    CHECK(live_runner.targets_retained() == 0);
  }
}

namespace {

/** A one-minute bar of 005930 starting at `start`, stamped at its open as KIS stamps it. */
Bar minute_bar(std::chrono::system_clock::time_point start) {
  Bar bar;
  bar.timestamp_ = start;
  bar.open_ = Decimal64::parse("70000");
  bar.close_ = Decimal64::parse("70000");
  bar.high_ = bar.close_;
  bar.low_ = bar.close_;
  return bar;
}

} // namespace

TEST_CASE("an intraday bar of another session or phase is fed as history", "[phase-retain]") {
  // A run started at the open reads yesterday's last minute, then a pre-open minute, as its newest
  // bar; under the open phase it acted on them. Only a bar that began in the phase the loop is in, on
  // the same date, may send.
  const auto at = [](int minutes) {
    return kst_midnight(trading_day) + std::chrono::minutes(minutes);
  };
  BarSeries series;
  series.interval_ = BarInterval{1, BarUnit::MINUTE};
  series.stamp_ = BarStamp::OPEN;
  series.bars_ = {minute_bar(kst_midnight(trading_day - 1) + std::chrono::minutes(15 * 60 + 28))};
  FakeSession<WithCalendar> session;
  session.set_bars(series);
  session.set_calendar(trading_around(trading_day));
  PhaseRunner<HoldTen> live_runner(HoldTen{}, {}, 512, live::SessionExecutor<FakeSession<WithCalendar>>(session));
  live_runner.context().set_instrument(samsung_reference());
  live_runner.set_intraday_live(true);
  PhaseSource source(session, {samsung()}, nullptr);
  runner::PollSchedule schedule;
  schedule.bars_ = std::chrono::seconds(10);
  schedule.holdings_ = std::chrono::seconds(10);
  schedule.working_orders_ = std::chrono::seconds(10);
  schedule.calendar_ = std::chrono::hours(6);
  schedule.tick_ = std::chrono::seconds(10);
  runner::PollingLoop<PhaseRunner<HoldTen>, PhaseSource, runner::ManualClock> loop(
    live_runner, source, schedule, runner::ManualClock{at(9 * 60) + std::chrono::seconds(30)}
  );
  source = PhaseSource(session, {samsung()}, &loop.clock());
  loop.set_maximum_portfolio_age(std::chrono::minutes(1));
  runner::StopSource stop;

  // 09:00:30: yesterday's 15:28 minute, then today's 08:59 minute (begun before the open).
  loop.run(stop, 1);
  series.bars_.push_back(minute_bar(at(8 * 60 + 59)));
  session.set_bars(series);
  loop.run(stop, 1);
  CHECK(session.placed().empty());
  CHECK(live_runner.warmup_instructions_discarded() == 2);

  // 09:01:10: the 09:00 minute has ended, began in the session, and sends; the 09:01 row still forming is held back,
  // and does not keep the minute before it from sending.
  series.bars_.push_back(minute_bar(at(9 * 60)));
  series.bars_.push_back(minute_bar(at(9 * 60 + 1)));
  session.set_bars(series);
  loop.clock().advance(std::chrono::seconds(30));
  loop.run(stop, 1);
  CHECK(session.placed().size() == 1);
}

namespace {
/** A broker that states its session hours, as Alpaca's adapter does. */
struct WithStatedHours : WithCalendar {
  static constexpr bool has_calendar_sessions = true;
};
} // namespace

namespace {
/** A calendar and an inquiry for the sellable quantity, as Toss has. */
struct WithCalendarByInquiry : WithCalendar {
  static constexpr SellableSource sellable_source = SellableSource::INQUIRY;
  static constexpr SellableBasis sellable_inquiry_basis = SellableByInquiry::sellable_inquiry_basis;
};

/** Withdraws the listed order `X-<symbol>` of each bar's instrument. */
struct WithdrawsOwn {
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    ctx.cancel(OrderRef<FakeBroker>{"X-" + bar.instrument_.symbol_, ""}, "own");
  }
};

/** Buys ten at 70,000 after its handler takes thirty seconds, on a bar or on a phase change, as told. */
struct SlowBuyer {
  runner::ManualClock* clock_{nullptr};
  bool on_bar_{false};
  bool on_phase_{false};

  template <class Ctx>
  void buy(Ctx& ctx) {
    clock_->advance(std::chrono::seconds(30));
    strategy::TargetPosition target;
    target.instrument_ = samsung();
    target.target_quantity_ = Decimal64::parse("10");
    target.limit_ = *strategy::Price::checked(Decimal64::parse("70000"), krx::equity_price_rule());
    ctx.submit(target);
  }
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent&) {
    if (on_bar_) {
      buy(ctx);
    }
  }
  template <class Ctx>
  void on_phase(Ctx& ctx, strategy::MarketPhase) {
    if (on_phase_) {
      buy(ctx);
    }
  }
};

/** Sells what it holds on every bar and every phase change: a reduction the guard lets out in any phase. */
struct SellsOnAny {
  template <class Ctx>
  void sell(Ctx& ctx) {
    strategy::TargetPosition target;
    target.instrument_ = samsung();
    target.target_quantity_ = Decimal64::parse("0");
    ctx.submit(target);
  }
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent&) {
    sell(ctx);
  }
  template <class Ctx>
  void on_phase(Ctx& ctx, strategy::MarketPhase) {
    sell(ctx);
  }
};

/** Calls `inside_` from `on_bar` (a `stop` of its runner), queueing a target before and after it, and one in `on_stop`. */
struct StopsFromBar {
  std::function<void()>* inside_{nullptr};
  const char* before_{nullptr};
  const char* after_{nullptr};
  const char* parting_{nullptr};

  template <class Ctx>
  static void hold(Ctx& ctx, const char* quantity) {
    if (quantity != nullptr) {
      strategy::TargetPosition target;
      target.instrument_ = samsung();
      target.target_quantity_ = Decimal64::parse(quantity);
      ctx.submit(target);
    }
  }
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent&) {
    hold(ctx, before_);
    (*inside_)();
    hold(ctx, after_);
  }
  template <class Ctx>
  void on_stop(Ctx& ctx) {
    hold(ctx, parting_);
  }
};

/**
 * Withdraws X on a bar and then calls `inside_` once (a nested feed); withdraws Z on any other bar and Y on a phase,
 * then throws if `throws_` says so.
 */
struct NestsAFeed {
  std::function<void()>* inside_{nullptr};
  bool throws_{false};

  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent&) {
    if (*inside_) {
      const auto inside = std::move(*inside_);
      *inside_ = nullptr;
      ctx.cancel(OrderRef<FakeBroker>{"X", ""}, "outer");
      inside();
    } else {
      ctx.cancel(OrderRef<FakeBroker>{"Z", ""}, "nested");
    }
  }
  template <class Ctx>
  void on_phase(Ctx& ctx, strategy::MarketPhase) {
    ctx.cancel(OrderRef<FakeBroker>{"Y", ""}, "nested");
    if (throws_) {
      throw std::runtime_error("nested");
    }
  }
};

/** Sells what it holds at its start. */
struct SellsAtStart {
  template <class Ctx>
  void on_start(Ctx& ctx) {
    strategy::TargetPosition target;
    target.instrument_ = samsung();
    target.target_quantity_ = Decimal64::parse("0");
    ctx.submit(target);
  }
};

/** Buys ten on every quote. */
struct BuysOnQuote {
  template <class Ctx>
  void on_quote(Ctx& ctx, const strategy::QuoteEvent& event) {
    strategy::TargetPosition target;
    target.instrument_ = event.quote_.instrument_;
    target.target_quantity_ = Decimal64::parse("10");
    ctx.submit(target);
  }
};

/** Withdraws the listed order X and buys ten on every bar: a replacement whose withdrawal goes first. */
struct ReplacesX {
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    ctx.cancel(OrderRef<FakeBroker>{"X", ""}, "replace");
    strategy::TargetPosition target;
    target.instrument_ = bar.instrument_;
    target.target_quantity_ = Decimal64::parse("10");
    ctx.submit(target);
  }
};
} // namespace

TEST_CASE(
  "under the intraday policy a read or a withdrawal that crosses the close sends nothing after it", "[phase-retain]"
) {
  // At 15:29:50 the 15:28 minute is read. A read that returns after 15:30 delivers it as history; a withdrawal
  // that returns after 15:30 leaves the rest of its pass unsent. Nothing of the session goes out after its close.
  BarSeries series;
  series.interval_ = BarInterval{1, BarUnit::MINUTE};
  series.stamp_ = BarStamp::OPEN;
  series.bars_ = {minute_bar(kst_midnight(trading_day) + std::chrono::minutes(15 * 60 + 28))};
  runner::PollSchedule schedule;
  schedule.bars_ = std::chrono::seconds(10);
  schedule.holdings_ = std::chrono::seconds(10);
  schedule.working_orders_ = std::chrono::seconds(10);
  schedule.calendar_ = std::chrono::hours(6);
  schedule.tick_ = std::chrono::seconds(10);
  const auto before_close = kst_midnight(trading_day) + std::chrono::minutes(15 * 60 + 29) + std::chrono::seconds(50);
  {
    FakeSession<WithCalendar> session;
    session.set_bars(series);
    session.set_calendar(trading_around(trading_day));
    PhaseRunner<HoldTen> live_runner(HoldTen{}, {}, 512, live::SessionExecutor<FakeSession<WithCalendar>>(session));
    live_runner.context().set_instrument(samsung_reference());
    live_runner.set_intraday_live(true);
    PhaseSource source(session, {samsung()}, nullptr);
    runner::PollingLoop<PhaseRunner<HoldTen>, PhaseSource, runner::ManualClock> loop(
      live_runner, source, schedule, runner::ManualClock{before_close}
    );
    source = PhaseSource(session, {samsung()}, &loop.clock());
    source.before_poll_ = [&loop](runner::PollKind kind) {
      if (kind == runner::PollKind::BARS) {
        loop.clock().advance(std::chrono::seconds(30));
      }
    };
    loop.set_maximum_portfolio_age(std::chrono::minutes(5));
    runner::StopSource stop;
    loop.run(stop, 1);
    CHECK(session.placed().empty());
    CHECK(live_runner.warmup_instructions_discarded() == 1);
  }
  {
    FakeSession<WithCalendar> session;
    session.set_bars(series);
    session.set_calendar(trading_around(trading_day));
    WorkingOrders<FakeBroker> listing;
    listing.orders_ = {listed_row("X", OrderSide::BUY, "5", "0", OrderType::LIMIT)};
    session.set_working_orders(listing);
    PhaseRunner<ReplacesX> live_runner(ReplacesX{}, {}, 512, live::SessionExecutor<FakeSession<WithCalendar>>(session));
    live_runner.context().set_instrument(samsung_reference());
    live_runner.set_intraday_live(true);
    PhaseSource source(session, {samsung()}, nullptr);
    runner::PollingLoop<PhaseRunner<ReplacesX>, PhaseSource, runner::ManualClock> loop(
      live_runner, source, schedule, runner::ManualClock{before_close}
    );
    source = PhaseSource(session, {samsung()}, &loop.clock());
    session.on_cancel_ = [&loop]() {
      loop.clock().advance(std::chrono::seconds(30));
    };
    loop.set_maximum_portfolio_age(std::chrono::minutes(5));
    runner::StopSource stop;
    loop.run(stop, 1);
    CHECK(session.canceled_refs().size() == 1);
    CHECK(session.placed().empty());
    // Nor at the next open.
    session.on_cancel_ = nullptr;
    loop.clock().advance(std::chrono::hours(18));
    loop.run(stop, 2);
    CHECK(session.placed().empty());
  }
  // A flat target withdrawing two resting buys: the first withdrawal crosses the close, the second is not sent.
  {
    FakeSession<WithCalendar> session;
    session.set_bars(series);
    session.set_calendar(trading_around(trading_day));
    WorkingOrders<FakeBroker> listing;
    listing.orders_ = {
      listed_row("X", OrderSide::BUY, "5", "0", OrderType::LIMIT),
      listed_row("Y", OrderSide::BUY, "5", "0", OrderType::LIMIT)
    };
    session.set_working_orders(listing);
    PhaseRunner<SellsAll> live_runner(SellsAll{}, {}, 512, live::SessionExecutor<FakeSession<WithCalendar>>(session));
    live_runner.context().set_instrument(samsung_reference());
    live_runner.set_intraday_live(true);
    PhaseSource source(session, {samsung()}, nullptr);
    runner::PollingLoop<PhaseRunner<SellsAll>, PhaseSource, runner::ManualClock> loop(
      live_runner, source, schedule, runner::ManualClock{before_close}
    );
    source = PhaseSource(session, {samsung()}, &loop.clock());
    session.on_cancel_ = [&loop]() {
      loop.clock().advance(std::chrono::seconds(30));
    };
    loop.set_maximum_portfolio_age(std::chrono::minutes(5));
    runner::StopSource stop;
    loop.run(stop, 1);
    CHECK(session.canceled_refs().size() == 1);
  }
  // Two symbols read before the close: the first one's withdrawal crosses it, and the second bar is delivered as
  // history, so its own withdrawal is not sent.
  {
    FakeSession<WithCalendar> session;
    session.set_bars_for(samsung().symbol_, series);
    auto other = series;
    session.set_bars_for(hynix().symbol_, other);
    session.set_calendar(trading_around(trading_day));
    WorkingOrders<FakeBroker> listing;
    auto own = listed_row("X-005930", OrderSide::BUY, "5", "0", OrderType::LIMIT);
    auto theirs = listed_row("X-000660", OrderSide::BUY, "5", "0", OrderType::LIMIT);
    theirs.order_.instrument_ = hynix();
    listing.orders_ = {own, theirs};
    session.set_working_orders(listing);
    PhaseRunner<WithdrawsOwn> live_runner(
      WithdrawsOwn{}, {}, 512, live::SessionExecutor<FakeSession<WithCalendar>>(session)
    );
    live_runner.context().set_instrument(samsung_reference());
    auto second = samsung_reference();
    second.id_ = hynix();
    live_runner.context().set_instrument(second);
    live_runner.set_intraday_live(true);
    PhaseSource source(session, {samsung(), hynix()}, nullptr);
    runner::PollingLoop<PhaseRunner<WithdrawsOwn>, PhaseSource, runner::ManualClock> loop(
      live_runner, source, schedule, runner::ManualClock{before_close}
    );
    source = PhaseSource(session, {samsung(), hynix()}, &loop.clock());
    session.on_cancel_ = [&loop]() {
      loop.clock().advance(std::chrono::seconds(30));
    };
    loop.set_maximum_portfolio_age(std::chrono::minutes(5));
    runner::StopSource stop;
    loop.run(stop, 1);
    CHECK(session.canceled_refs().size() == 1);
  }
  // A quote read that returns after the close: its callback and the guard both see the close, so no buy goes out.
  {
    FakeSession<WithCalendar> session;
    session.set_calendar(trading_around(trading_day));
    QuoteSnapshot quote;
    quote.last_price_ = Decimal64::parse("70000");
    session.set_quote(quote);
    PhaseRunner<BuysOnQuote> live_runner(
      BuysOnQuote{}, {}, 512, live::SessionExecutor<FakeSession<WithCalendar>>(session)
    );
    live_runner.context().set_instrument(samsung_reference());
    live_runner.set_intraday_live(true);
    PhaseSource source(session, {samsung()}, nullptr);
    auto quoted = schedule;
    quoted.quotes_ = std::chrono::seconds(10);
    runner::PollingLoop<PhaseRunner<BuysOnQuote>, PhaseSource, runner::ManualClock> loop(
      live_runner, source, quoted, runner::ManualClock{before_close}
    );
    source = PhaseSource(session, {samsung()}, &loop.clock());
    source.before_poll_ = [&loop](runner::PollKind kind) {
      if (kind == runner::PollKind::QUOTES) {
        loop.clock().advance(std::chrono::seconds(30));
      }
    };
    loop.set_maximum_portfolio_age(std::chrono::minutes(5));
    runner::StopSource stop;
    loop.run(stop, 1);
    CHECK(session.placed().empty());
  }
  // A handler that takes long enough for the close to pass while it decides sends nothing: on a bar delivered
  // before the close (its pass carries the bar's session) and on the phase announced before it (the announcement's).
  for (const int handler : {0, 1}) {
    FakeSession<WithCalendar> session;
    session.set_bars(series);
    session.set_calendar(trading_around(trading_day));
    SlowBuyer buyer;
    buyer.on_bar_ = handler == 0;
    buyer.on_phase_ = handler == 1;
    PhaseRunner<SlowBuyer> live_runner(buyer, {}, 512, live::SessionExecutor<FakeSession<WithCalendar>>(session));
    live_runner.context().set_instrument(samsung_reference());
    live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));
    live_runner.set_intraday_live(true);
    PhaseSource source(session, {samsung()}, nullptr);
    runner::PollingLoop<PhaseRunner<SlowBuyer>, PhaseSource, runner::ManualClock> loop(
      live_runner, source, schedule, runner::ManualClock{before_close}
    );
    source = PhaseSource(session, {samsung()}, &loop.clock());
    live_runner.strategy().clock_ = &loop.clock();
    loop.set_maximum_portfolio_age(std::chrono::minutes(5));
    runner::StopSource stop;
    loop.run(stop, 1);
    INFO("handler " << handler);
    CHECK(session.placed().empty());
  }
  // A sell whose sellable inquiry returns after the close is not sent.
  {
    FakeSession<WithCalendarByInquiry> session;
    session.set_bars(series);
    session.set_calendar(trading_around(trading_day));
    session.set_sellable("10");
    runner::Runner<
      SellsAll, WithCalendarByInquiry, FakeBroker, live::SessionExecutor<FakeSession<WithCalendarByInquiry>>
    >
      live_runner(SellsAll{}, {}, 512, live::SessionExecutor<FakeSession<WithCalendarByInquiry>>(session));
    live_runner.context().set_instrument(samsung_reference());
    live_runner.set_intraday_live(true);
    FreshHoldingsSource<FakeSession<WithCalendarByInquiry>, runner::ManualClock> source(session, {samsung()}, nullptr);
    runner::PollingLoop<
      runner::Runner<
        SellsAll, WithCalendarByInquiry, FakeBroker, live::SessionExecutor<FakeSession<WithCalendarByInquiry>>
      >,
      FreshHoldingsSource<FakeSession<WithCalendarByInquiry>, runner::ManualClock>, runner::ManualClock
    >
      loop(live_runner, source, schedule, runner::ManualClock{before_close});
    source =
      FreshHoldingsSource<FakeSession<WithCalendarByInquiry>, runner::ManualClock>(session, {samsung()}, &loop.clock());
    source.held_ = Decimal64::parse("10");
    source.sellable_stated_ = false;
    session.on_sellable_ = [&loop]() {
      loop.clock().advance(std::chrono::seconds(30));
    };
    loop.set_maximum_portfolio_age(std::chrono::minutes(5));
    runner::StopSource stop;
    loop.run(stop, 1);
    CHECK(session.sellable_asked().size() == 1);
    CHECK(session.placed().empty());
  }
}

TEST_CASE("under the intraday policy a pass is fenced against its event's own session", "[phase-retain]") {
  // The clock already says the session has ended; the bar began, and the phase was announced, in the session before.
  // A sale (which the guard lets out in any phase) decided on either is not sent: the pass is fenced against the
  // event's session, not the one the clock gives when the pass begins.
  const strategy::MarketSession open{strategy::MarketPhase::OPEN, date_from_epoch_days(100), false};
  const strategy::MarketSession closed{strategy::MarketPhase::POST_CLOSE, date_from_epoch_days(100), false};
  // The third: the phase announced in the regular span's evening (stated hours), the clock in the gap after it; both are
  // POST_CLOSE, but not one session.
  const strategy::MarketSession evening{strategy::MarketPhase::POST_CLOSE, date_from_epoch_days(100), false};
  const strategy::MarketSession gap{strategy::MarketPhase::POST_CLOSE, date_from_epoch_days(100), true};
  const strategy::MarketSession yesterday{strategy::MarketPhase::OPEN, date_from_epoch_days(99), false};
  for (const int event : {0, 1, 2}) {
    FakeSession<WithCalendar> session;
    PhaseRunner<SellsOnAny> live_runner(
      SellsOnAny{}, {}, 512, live::SessionExecutor<FakeSession<WithCalendar>>(session)
    );
    live_runner.context().set_instrument(samsung_reference());
    live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));
    live_runner.context().set_portfolio(held_position<WithCalendar>("10", "10"));
    live_runner.set_intraday_live(true);
    live_runner.set_session_clock([&]() {
      return event == 2 ? gap : closed;
    });
    live_runner.start();
    if (event == 0) {
      live_runner.feed(bar_at(1, "70000"), open);
    } else if (event == 1) {
      live_runner.feed(strategy::MarketPhase::OPEN);
    } else {
      live_runner.feed(strategy::MarketPhase::POST_CLOSE, evening);
    }
    INFO("event " << event);
    CHECK(session.placed().empty());
  }
  // A `stop` called inside a callback whose session has ended: `on_stop`'s sale goes out, what the callback queued
  // after it is still fenced, and what it queued before is discarded.
  for (const bool queued_before : {false, true}) {
    FakeSession<WithCalendar> session;
    std::function<void()> inside;
    StopsFromBar stopping{&inside};
    if (queued_before) {
      stopping.before_ = "0";
    } else {
      stopping.parting_ = "5";
      stopping.after_ = "0";
    }
    PhaseRunner<StopsFromBar> live_runner(stopping, {}, 512, live::SessionExecutor<FakeSession<WithCalendar>>(session));
    inside = [&live_runner]() {
      live_runner.stop();
    };
    live_runner.context().set_instrument(samsung_reference());
    live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));
    live_runner.context().set_portfolio(held_position<WithCalendar>("10", "10"));
    live_runner.set_intraday_live(true);
    live_runner.set_session_clock([&closed]() {
      return closed;
    });
    live_runner.feed(bar_at(1, "70000"), open);
    INFO("queued before " << queued_before);
    if (queued_before) {
      CHECK(session.placed().empty());
    } else {
      REQUIRE(session.placed().size() == 1);
      CHECK(session.placed()[0].quantity_ == Decimal64::parse("5"));
    }
  }
  // A feed nested in a callback settles only its own instructions: the outer callback's withdrawal is fenced against
  // the outer batch's session, whether the nested feed's session is current (the outer crossed the close first: only
  // the nested phase's withdrawal goes) or has ended (only the outer's goes). A nested announcement that throws after
  // queueing, caught by the outer callback, leaves its withdrawal unsent: only the outer's goes.
  for (const int nested : {0, 1, 2}) {
    const bool outer_crossed = nested == 0;
    FakeSession<WithCalendar> session;
    std::function<void()> inside;
    PhaseRunner<NestsAFeed> live_runner(
      NestsAFeed{&inside, nested == 2}, {}, 512, live::SessionExecutor<FakeSession<WithCalendar>>(session)
    );
    live_runner.context().set_instrument(samsung_reference());
    auto portfolio = held_position<WithCalendar>("0", "0");
    for (const char* id : {"X", "Y", "Z"}) {
      portfolio.working_.push_back(listed_row(id, OrderSide::BUY, "5", "0", OrderType::LIMIT));
    }
    live_runner.context().set_portfolio(portfolio);
    live_runner.set_intraday_live(true);
    bool flipped = false;
    live_runner.set_session_clock([&]() {
      return flipped ? closed : open;
    });
    inside = [&]() {
      // The outer pass's own session, which an executor reads during a send.
      CHECK(live_runner.batch_session() == std::optional<strategy::MarketSession>(open));
      if (nested == 0) {
        flipped = true;
        live_runner.feed(strategy::MarketPhase::POST_CLOSE, closed);
      } else if (nested == 1) {
        live_runner.feed(bar_at(2, "70000"), evening);
      } else {
        try {
          live_runner.feed(strategy::MarketPhase::OPEN, yesterday);
        } catch (const std::runtime_error&) {
        }
      }
    };
    live_runner.feed(bar_at(1, "70000"), open);
    INFO("nested " << nested);
    REQUIRE(session.canceled_refs().size() == 1);
    CHECK(session.canceled_refs()[0].primary_ == (outer_crossed ? "Y" : "X"));
  }
  // And `on_start`'s pass, whose session ends while it decides.
  FakeSession<WithCalendar> session;
  PhaseRunner<SellsAtStart> starting(
    SellsAtStart{}, {}, 512, live::SessionExecutor<FakeSession<WithCalendar>>(session)
  );
  starting.context().set_instrument(samsung_reference());
  starting.context().set_last_price(samsung(), Decimal64::parse("70000"));
  starting.context().set_portfolio(held_position<WithCalendar>("10", "10"));
  starting.set_intraday_live(true);
  int reads = 0;
  starting.set_session_clock([&]() {
    return ++reads == 1 ? open : closed;
  });
  starting.start();
  CHECK(session.placed().empty());
}

TEST_CASE(
  "under the intraday policy a send refused for the rate limit is retried once in its session", "[phase-retain]"
) {
  FakeSession<WithCalendar> session;
  session.set_bars(kst_daily_before(trading_day));
  session.set_calendar(trading_around(trading_day));
  BrokerError busy;
  busy.category_ = ErrorCategory::RATE_LIMIT;
  busy.broker_code_ = "EGW00201";
  busy.message_ = "too many requests";
  session.fail_place_with(busy);
  PhaseRunner<HoldTen> live_runner(HoldTen{}, {}, 512, live::SessionExecutor<FakeSession<WithCalendar>>(session));
  live_runner.context().set_instrument(samsung_reference());
  live_runner.set_intraday_live(true);
  PhaseSource source(session, {samsung()}, nullptr);
  runner::PollingLoop<PhaseRunner<HoldTen>, PhaseSource, runner::ManualClock> loop(
    live_runner, source, half_hourly(), runner::ManualClock{kst_midnight(trading_day) + std::chrono::hours(10)}
  );
  source = PhaseSource(session, {samsung()}, &loop.clock());
  loop.set_maximum_portfolio_age(std::chrono::hours(1));
  runner::StopSource stop;
  loop.run(stop, 1);
  REQUIRE(session.placed().size() == 1);
  CHECK(live_runner.targets_retained() == 1);
  session.heal_place();
  loop.run(stop, 4);
  CHECK(session.placed().size() == 2);
  CHECK(live_runner.targets_retained() == 0);
}

TEST_CASE("an intraday bar of a stated session is dated by the session, not by a window", "[phase-retain]") {
  // A US session, 14:30-21:00 UTC: its 14:59 UTC minute, read at 15:00:05 UTC, is the same session, though the
  // default window (KST) turns the date at 15:00 UTC.
  const auto day = std::chrono::system_clock::time_point{} + std::chrono::hours(24 * trading_day);
  TradingCalendar calendar;
  calendar.country_ = Country::US;
  for (int at = -1; at <= 1; ++at) {
    TradingDay row{date_from_epoch_days(trading_day + at), true};
    const auto open = day + std::chrono::hours(24 * at) + std::chrono::minutes(14 * 60 + 30);
    row.regular_ = SessionHours{open, open + std::chrono::minutes(390)};
    // Pre- and post-market, 04:00-20:00 New York, as Alpaca states them.
    row.extended_ = SessionHours{open - std::chrono::minutes(330), open + std::chrono::minutes(630)};
    calendar.days_.push_back(row);
  }
  BarSeries series;
  series.interval_ = BarInterval{1, BarUnit::MINUTE};
  series.stamp_ = BarStamp::OPEN;
  series.bars_ = {minute_bar(day + std::chrono::minutes(14 * 60 + 59))};
  using Runner =
    runner::Runner<HoldTen, WithStatedHours, FakeBroker, live::SessionExecutor<FakeSession<WithStatedHours>>>;
  using Source = FreshHoldingsSource<FakeSession<WithStatedHours>, runner::ManualClock>;
  FakeSession<WithStatedHours> session;
  session.set_bars(series);
  session.set_calendar(calendar);
  RecordsSessions<Runner> live_runner(HoldTen{}, {}, 512, live::SessionExecutor<FakeSession<WithStatedHours>>(session));
  live_runner.context().set_instrument(samsung_reference());
  live_runner.set_intraday_live(true);
  Source source(session, {samsung()}, nullptr);
  runner::PollSchedule schedule;
  schedule.bars_ = std::chrono::seconds(10);
  schedule.holdings_ = std::chrono::seconds(10);
  schedule.working_orders_ = std::chrono::seconds(10);
  schedule.calendar_ = std::chrono::hours(6);
  schedule.tick_ = std::chrono::seconds(10);
  runner::PollingLoop<RecordsSessions<Runner>, Source, runner::ManualClock> loop(
    live_runner, source, schedule, runner::ManualClock{day + std::chrono::hours(15) + std::chrono::seconds(5)}
  );
  source = Source(session, {samsung()}, &loop.clock());
  loop.set_maximum_portfolio_age(std::chrono::minutes(1));
  runner::StopSource stop;
  loop.run(stop, 1);
  CHECK(session.placed().size() == 1);
  // The source hands the runner the session the bar began in, which its sends are fenced against.
  REQUIRE(live_runner.began_);
  CHECK(live_runner.began_->phase_ == strategy::MarketPhase::OPEN);
  CHECK(live_runner.began_->date_ == date_from_epoch_days(trading_day));

  // With post-market permitted, its last minute (19:59 New York) first read at 02:00 New York, in the gap after
  // the stated span: both are the day's POST_CLOSE, but not one session, so it is history.
  strategy::RiskLimits after_hours;
  after_hours.permitted_phases_ =
    std::vector<strategy::MarketPhase>{strategy::MarketPhase::OPEN, strategy::MarketPhase::POST_CLOSE};
  FakeSession<WithStatedHours> late_session;
  BarSeries last;
  last.interval_ = BarInterval{1, BarUnit::MINUTE};
  last.stamp_ = BarStamp::OPEN;
  last.bars_ = {minute_bar(day + std::chrono::minutes(24 * 60 + 59))};
  late_session.set_bars(last);
  late_session.set_calendar(calendar);
  // Its phase is announced with the session it was sampled in, the gap's, not only POST_CLOSE.
  RecordsSessions<Runner> late_runner(
    HoldTen{}, after_hours, 512, live::SessionExecutor<FakeSession<WithStatedHours>>(late_session)
  );
  late_runner.context().set_instrument(samsung_reference());
  late_runner.set_intraday_live(true);
  Source late_source(late_session, {samsung()}, nullptr);
  runner::PollingLoop<RecordsSessions<Runner>, Source, runner::ManualClock> late_loop(
    late_runner, late_source, schedule, runner::ManualClock{day + std::chrono::hours(31)}
  );
  late_source = Source(late_session, {samsung()}, &late_loop.clock());
  late_loop.set_maximum_portfolio_age(std::chrono::minutes(1));
  late_loop.run(stop, 1);
  CHECK(late_session.placed().empty());
  CHECK(late_runner.warmup_instructions_discarded() == 1);
  REQUIRE(late_runner.announced_);
  CHECK(late_runner.announced_->phase_ == strategy::MarketPhase::POST_CLOSE);
  CHECK(late_runner.announced_->between_spans_);

  // A wrapper that turns the policy on and forwards no session feed is fed it as history, and counted.
  ForwardsOneArgumentFeeds<Runner> phase_only(
    HoldTen{}, after_hours, 512, live::SessionExecutor<FakeSession<WithStatedHours>>(late_session)
  );
  phase_only.context().set_instrument(samsung_reference());
  phase_only.context().set_calendar(calendar);
  phase_only.set_intraday_live(true);
  live::SessionSource<FakeSession<WithStatedHours>> forwarded(late_session, {samsung()});
  forwarded.poll(runner::PollKind::BARS, phase_only);
  CHECK(late_session.placed().empty());
  CHECK(forwarded.bars_without_session_feed() == 1);

  // So is one that says the policy is on and gives the session now but lacks the loop's clocks: the source still
  // admits by session, and the evening minute is history in the gap.
  WithoutWallClock<Runner> partial(
    HoldTen{}, after_hours, 512, live::SessionExecutor<FakeSession<WithStatedHours>>(late_session)
  );
  partial.context().set_instrument(samsung_reference());
  partial.context().set_calendar(calendar);
  partial.set_intraday_live(true);
  partial.set_session_clock([&calendar, day]() {
    return strategy::stated_market_session(calendar, day + std::chrono::hours(31));
  });
  live::SessionSource<FakeSession<WithStatedHours>> partial_direct(late_session, {samsung()});
  partial_direct.poll(runner::PollKind::BARS, partial);
  CHECK(late_session.placed().empty());
  CHECK(partial.warmup_instructions_discarded() == 1);

  // Polled by hand, with no session clock to say which session it is, the same bar is history under the policy.
  Runner by_hand(HoldTen{}, after_hours, 512, live::SessionExecutor<FakeSession<WithStatedHours>>(late_session));
  by_hand.context().set_instrument(samsung_reference());
  by_hand.set_intraday_live(true);
  live::SessionSource<FakeSession<WithStatedHours>> direct(late_session, {samsung()});
  direct.poll(runner::PollKind::BARS, by_hand);
  CHECK(late_session.placed().empty());
  CHECK(by_hand.warmup_instructions_discarded() == 1);
}

TEST_CASE("an operator's halt discards a target kept for the phase", "[phase-retain]") {
  // Decided at midnight, waiting for the open: an operator who halts at 08:50 and resumes at 10:00
  // did not ask for a decision made before the halt to go out at 10:00.
  FakeSession<WithCalendar> session;
  session.set_bars(kst_daily_before(trading_day));
  session.set_calendar(trading_around(trading_day));
  PhaseRunner<HoldTen> live_runner(HoldTen{}, {}, 512, live::SessionExecutor<FakeSession<WithCalendar>>(session));
  live_runner.context().set_instrument(samsung_reference());
  PhaseSource source(session, {samsung()}, nullptr);
  runner::PollingLoop<PhaseRunner<HoldTen>, PhaseSource, runner::ManualClock> loop(
    live_runner, source, half_hourly(), runner::ManualClock{kst_midnight(trading_day) + std::chrono::minutes(30)}
  );
  source = PhaseSource(session, {samsung()}, &loop.clock());
  loop.set_maximum_portfolio_age(std::chrono::hours(1));
  runner::StopSource stop;

  loop.run(stop, 17);
  REQUIRE(live_runner.targets_retained_for_phase() == 1);
  live_runner.guard().halt(strategy::HaltReason::OPERATOR);
  loop.run(stop, 2);
  CHECK(live_runner.targets_retained() == 0);
  live_runner.guard().resume(strategy::HaltReason::OPERATOR);
  loop.run(stop, 4);
  CHECK(session.placed().empty());
}

TEST_CASE("a replay does not keep a target the phase refused", "[phase-retain]") {
  // A replay never calls `retry_retained_targets`, so a kept target would only pile up.
  runner::DryRunner<HoldTen> dry;
  dry.context().set_instrument(samsung_reference());
  dry.context().set_phase(strategy::MarketPhase::PRE_OPEN);
  dry.context().set_last_price(samsung(), Decimal64::parse("70000"));
  strategy::Portfolio<runner::DryTag> flat;
  flat.as_of_ = std::chrono::system_clock::time_point{} + std::chrono::hours(24 * 100);
  dry.context().set_portfolio(flat);
  const auto report = dry.feed(bar_at(0, "70000"));
  REQUIRE(report.refused_.size() == 1);
  CHECK(report.refused_[0].reason_ == strategy::GuardReason::PHASE_NOT_PERMITTED);
  CHECK(dry.targets_retained() == 0);
}

namespace {

/** Buys ten on the tenth bar it sees and never says anything else: an event, not a level. */
struct EntersOnTenth {
  std::size_t bars_{0};
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    if (++bars_ != 10) {
      return;
    }
    strategy::TargetPosition target;
    target.instrument_ = bar.instrument_;
    target.target_quantity_ = Decimal64::parse("10");
    ctx.submit(target);
  }
};

/** Records the order in which bars of every instrument were shown to it. */
struct RecordsSequence {
  std::vector<std::pair<std::string, std::chrono::system_clock::time_point>> seen_;
  template <class Ctx>
  void on_bar(Ctx&, const strategy::BarEvent& bar) {
    seen_.push_back({bar.instrument_.symbol_, bar.bar_.timestamp_});
  }
};

/** A plain loop over a real `SessionSource`, placing in any phase and accepting any account age. */
template <typename Strategy>
struct WarmupRig {
  using LoopRunner = runner::Runner<Strategy, WithKey, FakeBroker, live::SessionExecutor<FakeSession<WithKey>>>;
  FakeSession<WithKey> session;
  LoopRunner live_runner;
  live::SessionSource<FakeSession<WithKey>> source;
  runner::PollingLoop<LoopRunner, live::SessionSource<FakeSession<WithKey>>, runner::ManualClock> loop;
  runner::StopSource stop;

  static strategy::RiskLimits any_phase() {
    strategy::RiskLimits limits;
    limits.permitted_phases_ = std::nullopt;
    return limits;
  }
  static runner::PollSchedule every_second() {
    runner::PollSchedule schedule;
    schedule.bars_ = std::chrono::seconds(1);
    schedule.tick_ = std::chrono::seconds(1);
    schedule.calendar_.reset();
    return schedule;
  }

  explicit WarmupRig(std::vector<InstrumentId> universe)
  : live_runner(Strategy{}, any_phase(), 512, live::SessionExecutor<FakeSession<WithKey>>(session)),
    source(session, universe),
    loop(
      live_runner, source, every_second(),
      runner::ManualClock{std::chrono::system_clock::time_point{} + std::chrono::hours(24 * 900)}
    ) {
    for (const auto& id : universe) {
      auto reference = samsung_reference();
      reference.id_ = id;
      live_runner.context().set_instrument(reference);
      live_runner.context().set_last_price(id, Decimal64::parse("70000"));
    }
    live_runner.context().set_portfolio(held_position<WithKey>("0", nullptr));
    loop.allow_unbounded_portfolio_age();
    loop.allow_absent_portfolio();
  }
};

} // namespace

TEST_CASE("a cold start does not act on an event in its history", "[warmup]") {
  // The history read is fifty bars; the strategy's entry fires on the tenth. A restarted process used
  // to send it, at today's price, for a signal forty bars old.
  WarmupRig<EntersOnTenth> rig({samsung()});
  rig.session.set_bars(history_bars(50));
  const auto report = rig.loop.run(rig.stop, 1);
  CHECK(rig.session.placed().empty());
  CHECK(rig.live_runner.strategy().bars_ == 50);
  CHECK(rig.live_runner.warmup_instructions_discarded() == 1);
  CHECK(rig.source.bars_fed_as_warmup() == 49);
  std::size_t said = 0;
  for (const auto& note : report.notes_) {
    said += note.find("decided on bars fed as history were not sent") != std::string::npos;
  }
  CHECK(said == 1);
}

TEST_CASE("only the newest of a backlog of bars sends", "[warmup]") {
  WarmupRig<BuysOne> rig({samsung()});
  rig.session.set_bars(history_bars(3));
  rig.loop.run(rig.stop, 1);
  REQUIRE(rig.session.placed().size() == 1);
  // An outage: the next read brings two new bars. Both are shown; only the newest's order goes out.
  rig.session.set_bars(history_bars(5));
  rig.loop.run(rig.stop, 1);
  CHECK(rig.session.placed().size() == 2);
  CHECK(rig.source.bars_fed_as_warmup() == 3);
}

TEST_CASE("the newest closed bar sends when the session's own bar is still forming", "[warmup]") {
  // The read ends in a bar still trading, which is held; the closed bar before it is the newest the
  // source can feed, and it sends.
  WarmupRig<BuysOne> rig({samsung()});
  rig.session.set_bars(daily_with_forming("71000"));
  rig.loop.clock() = runner::ManualClock{std::chrono::system_clock::time_point{} + std::chrono::hours(24 * 301 + 3)};
  rig.loop.run(rig.stop, 1);
  REQUIRE(rig.session.placed().size() == 1);
  CHECK(rig.source.bars_fed_as_warmup() == 0);
  CHECK(rig.source.bars_not_yet_closed() == 1);
}

TEST_CASE("a read of several instruments is fed in time order, as a replay feeds it", "[warmup]") {
  WarmupRig<RecordsSequence> rig({samsung(), hynix()});
  rig.session.set_bars(history_bars(4));
  rig.loop.run(rig.stop, 1);
  const auto& seen = rig.live_runner.strategy().seen_;
  REQUIRE(seen.size() == 8);
  for (std::size_t at = 1; at < seen.size(); ++at) {
    CHECK_FALSE(seen[at].second < seen[at - 1].second);
  }
  // Ties in universe order: Samsung, then Hynix, for every session.
  CHECK(seen[0].first == samsung().symbol_);
  CHECK(seen[1].first == hynix().symbol_);
}

TEST_CASE("an instrument whose read ends early does not send before the others' history", "[warmup]") {
  // A suspended name's last bar is days old, so it sorts ahead of the other names' older bars. Sent
  // there, a cross-sectional strategy would act on a stale cross-section at today's price; it is fed
  // as history, and the one live bar is the newest bar after all the history.
  WarmupRig<BuysOne> rig({samsung(), hynix()});
  rig.session.set_bars_for(samsung().symbol_, history_bars(6));
  rig.session.set_bars_for(hynix().symbol_, history_bars(3));
  rig.loop.run(rig.stop, 1);
  REQUIRE(rig.session.placed().size() == 1);
  CHECK(rig.session.placed()[0].instrument_ == samsung());
  CHECK(rig.source.bars_fed_as_warmup() == 8);
}

TEST_CASE("a name one bar behind waits, whatever order the universe lists it in", "[warmup]") {
  // Hynix suspended today: its newest bar ties with Samsung's history bar of the same session, and
  // it is that stale session whichever name is listed first.
  for (const bool hynix_first : {false, true}) {
    WarmupRig<BuysOne> rig(
      hynix_first ? std::vector<InstrumentId>{hynix(), samsung()} : std::vector<InstrumentId>{samsung(), hynix()}
    );
    rig.session.set_bars_for(samsung().symbol_, history_bars(6));
    rig.session.set_bars_for(hynix().symbol_, history_bars(5));
    rig.loop.run(rig.stop, 1);
    REQUIRE(rig.session.placed().size() == 1);
    CHECK(rig.session.placed()[0].instrument_ == samsung());

    // The next session: Samsung one new bar, Hynix resumed with two (its missed session and today).
    // Both send, Hynix's missed session is history, and nothing already fed is fed again.
    rig.session.set_bars_for(samsung().symbol_, history_bars(7));
    rig.session.set_bars_for(hynix().symbol_, history_bars(7));
    rig.loop.run(rig.stop, 1);
    CHECK(rig.session.placed().size() == 3);
    CHECK(rig.source.bars_fed_as_warmup() == 11);
  }
}

namespace {

/** Buys one of the first instrument on every slice, and records which instruments each slice held. */
struct BuysOnEverySlice {
  std::vector<std::vector<std::string>> seen_;
  template <class Ctx>
  void on_bars(Ctx& ctx, const strategy::BarSlice& slice) {
    std::vector<std::string> names;
    for (const auto& event : slice.bars_) {
      names.push_back(event.instrument_.symbol_);
    }
    seen_.push_back(std::move(names));
    ctx.submit(
      strategy::OrderIntent::market(
        slice.bars_.front().instrument_, OrderSide::BUY, strategy::SizeSpec::quantity(Decimal64::parse("1"))
      )
    );
  }
};

} // namespace

TEST_CASE("on_bars gets a cold start's history as slices and sends only the newest period", "[warmup]") {
  WarmupRig<BuysOnEverySlice> rig({samsung(), hynix()});
  rig.session.set_bars(history_bars(4));
  rig.loop.run(rig.stop, 1);
  const auto& seen = rig.live_runner.strategy().seen_;
  REQUIRE(seen.size() == 4);
  for (const auto& names : seen) {
    CHECK(names == std::vector<std::string>{samsung().symbol_, hynix().symbol_});
  }
  // Three periods were history, so what they asked for was discarded; the newest one sent.
  CHECK(rig.session.placed().size() == 1);
  CHECK(rig.live_runner.warmup_instructions_discarded() == 3);
  CHECK(rig.source.bars_fed_as_warmup() == 6);
  CHECK(rig.source.bars_not_delivered() == 0);
}

TEST_CASE("a bar arriving after its period was delivered is cached and not delivered", "[warmup]") {
  // Hynix misses the newest session in the first read, so that period is delivered with Samsung alone.
  // Its bar for that session arrives in the next read: delivering it would decide the period twice.
  WarmupRig<BuysOnEverySlice> rig({samsung(), hynix()});
  rig.session.set_bars_for(samsung().symbol_, history_bars(6));
  rig.session.set_bars_for(hynix().symbol_, history_bars(5));
  rig.loop.run(rig.stop, 1);
  const auto& seen = rig.live_runner.strategy().seen_;
  REQUIRE(seen.size() == 6);
  CHECK(seen.back() == std::vector<std::string>{samsung().symbol_});
  const auto placed = rig.session.placed().size();

  // A newer price for Hynix, as a quote would set it; the late bar must not overwrite it, nor turn the
  // context's clock back to its period. Polled directly, so nothing but the source moves either.
  rig.live_runner.context().set_last_price(hynix(), Decimal64::parse("99999"));
  const auto later = rig.live_runner.context().now() + std::chrono::hours(48);
  rig.live_runner.context().set_now(later);
  rig.session.set_bars_for(hynix().symbol_, history_bars(6));
  rig.source.poll(runner::PollKind::BARS, rig.live_runner);
  CHECK(rig.live_runner.context().now() == later);
  CHECK(seen.size() == 6);
  CHECK(rig.session.placed().size() == placed);
  CHECK(rig.source.bars_not_delivered() == 1);
  REQUIRE(rig.live_runner.context().last_price(hynix()));
  CHECK(*rig.live_runner.context().last_price(hynix()) == Decimal64::parse("99999"));
  // Its own series is complete all the same.
  const auto* series = rig.live_runner.context().bars(hynix(), BarInterval{1, BarUnit::DAY});
  REQUIRE(series != nullptr);
  CHECK(series->size() == 6);

  // Read again: counted once, cached once.
  rig.loop.run(rig.stop, 1);
  CHECK(rig.source.bars_not_delivered() == 1);
  CHECK(seen.size() == 6);
}

namespace {

/** `S`, declaring it reads no bar history. */
template <class S>
struct WithoutHistory : S {
  static constexpr bool reads_bar_history = false;
};

} // namespace

TEST_CASE("a live strategy reading no bar history gets the same warm-up and sends the same orders", "[warmup]") {
  // Bars: a cold start of fifty with an entry on the tenth, then a backlog.
  WarmupRig<EntersOnTenth> kept({samsung()});
  WarmupRig<WithoutHistory<EntersOnTenth>> dropped({samsung()});
  STATIC_REQUIRE_FALSE(decltype(dropped.live_runner)::records_bar_history);
  kept.session.set_bars(history_bars(50));
  dropped.session.set_bars(history_bars(50));
  kept.loop.run(kept.stop, 1);
  dropped.loop.run(dropped.stop, 1);
  CHECK(dropped.session.placed().size() == kept.session.placed().size());
  CHECK(dropped.live_runner.strategy().bars_ == 50);
  CHECK(dropped.live_runner.warmup_instructions_discarded() == kept.live_runner.warmup_instructions_discarded());
  CHECK(dropped.source.bars_fed_as_warmup() == kept.source.bars_fed_as_warmup());

  WarmupRig<BuysOne> kept_backlog({samsung()});
  WarmupRig<WithoutHistory<BuysOne>> dropped_backlog({samsung()});
  for (int bars : {3, 5}) {
    kept_backlog.session.set_bars(history_bars(bars));
    dropped_backlog.session.set_bars(history_bars(bars));
    kept_backlog.loop.run(kept_backlog.stop, 1);
    dropped_backlog.loop.run(dropped_backlog.stop, 1);
    CHECK(dropped_backlog.session.placed().size() == kept_backlog.session.placed().size());
  }
  CHECK(dropped_backlog.source.bars_fed_as_warmup() == kept_backlog.source.bars_fed_as_warmup());

  // Slices: a cold start, then a bar arriving after its period was delivered.
  WarmupRig<BuysOnEverySlice> kept_slices({samsung(), hynix()});
  WarmupRig<WithoutHistory<BuysOnEverySlice>> dropped_slices({samsung(), hynix()});
  for (auto* rig_bars : {&kept_slices.session, &dropped_slices.session}) {
    rig_bars->set_bars_for(samsung().symbol_, history_bars(6));
    rig_bars->set_bars_for(hynix().symbol_, history_bars(5));
  }
  kept_slices.loop.run(kept_slices.stop, 1);
  dropped_slices.loop.run(dropped_slices.stop, 1);
  kept_slices.session.set_bars_for(hynix().symbol_, history_bars(6));
  dropped_slices.session.set_bars_for(hynix().symbol_, history_bars(6));
  kept_slices.loop.run(kept_slices.stop, 1);
  dropped_slices.loop.run(dropped_slices.stop, 1);
  CHECK(dropped_slices.live_runner.strategy().seen_ == kept_slices.live_runner.strategy().seen_);
  CHECK(dropped_slices.session.placed().size() == kept_slices.session.placed().size());
  CHECK(
    dropped_slices.live_runner.warmup_instructions_discarded() ==
    kept_slices.live_runner.warmup_instructions_discarded()
  );
  CHECK(dropped_slices.source.bars_fed_as_warmup() == kept_slices.source.bars_fed_as_warmup());
  CHECK(dropped_slices.source.bars_not_delivered() == 1);
  CHECK(dropped_slices.source.bars_not_delivered() == kept_slices.source.bars_not_delivered());
  CHECK_THROWS_AS(dropped_slices.live_runner.context().bars(hynix(), BarInterval{1, BarUnit::DAY}), std::logic_error);
}

namespace {

/** Records each slice's period, and throws on the first slice it is given. */
struct ThrowsOnFirstSlice {
  std::vector<std::chrono::system_clock::time_point> seen_;
  template <class Ctx>
  void on_bars(Ctx&, const strategy::BarSlice& slice) {
    seen_.push_back(slice.period_end_);
    if (seen_.size() == 1) {
      throw std::runtime_error("the first slice fails");
    }
  }
};

BarSeries no_bars() {
  BarSeries series;
  series.interval_ = BarInterval{1, BarUnit::DAY};
  series.stamp_ = BarStamp::CLOSE;
  return series;
}

} // namespace

TEST_CASE("a bar poll for on_bars that throws stops the source instead of losing a bar", "[warmup]") {
  // Hynix's bar is already cached, so recording it again throws after Samsung's bar of the same period
  // was recorded. Carrying that half-recorded period into a later poll would have to reconcile it with
  // that poll's history and order; the source refuses to continue instead.
  WarmupRig<BuysOnEverySlice> rig({samsung(), hynix()});
  rig.session.set_bars(history_bars(1));
  rig.live_runner.record(
    strategy::make_bar_event(hynix(), BarInterval{1, BarUnit::DAY}, BarStamp::CLOSE, history_bars(1).bars_.front())
  );
  CHECK_THROWS_AS(rig.source.poll(runner::PollKind::BARS, rig.live_runner), std::invalid_argument);
  CHECK(rig.live_runner.strategy().seen_.empty());
  // Every later bar poll says so, whatever the broker returns now.
  rig.session.set_bars_for(hynix().symbol_, no_bars());
  CHECK_THROWS_AS(rig.source.poll(runner::PollKind::BARS, rig.live_runner), std::logic_error);
  CHECK(rig.live_runner.strategy().seen_.empty());
  CHECK(rig.session.placed().empty());
}

TEST_CASE("an on_bars handler that throws stops the source and nothing is delivered twice", "[warmup]") {
  WarmupRig<ThrowsOnFirstSlice> rig({samsung(), hynix()});
  rig.session.set_bars(history_bars(3));
  CHECK_THROWS_AS(rig.source.poll(runner::PollKind::BARS, rig.live_runner), std::runtime_error);
  REQUIRE(rig.live_runner.strategy().seen_.size() == 1);
  CHECK_THROWS_AS(rig.source.poll(runner::PollKind::BARS, rig.live_runner), std::logic_error);
  CHECK(rig.live_runner.strategy().seen_.size() == 1);
  CHECK(rig.session.placed().empty());
}

TEST_CASE("a bar fed as history changes the strategy and no counter or reservation", "[warmup]") {
  runner::DryRunner<BuysOne> dry;
  dry.context().set_instrument(samsung_reference());
  dry.context().set_phase(strategy::MarketPhase::OPEN);
  for (int hour = 0; hour < 5; ++hour) {
    dry.feed_warmup(bar_at(hour, "70000"));
  }
  CHECK(dry.warmup_instructions_discarded() == 5);
  CHECK(dry.orders_guard_refused() == 0);
  CHECK(dry.placements_at_broker() == 0);
  CHECK(dry.targets_retained() == 0);
  CHECK(dry.context().portfolio().working_.empty());
  const auto* series = dry.context().bars(samsung(), BarInterval{1, BarUnit::DAY});
  REQUIRE(series != nullptr);
  CHECK(series->size() == 5);
  // And the next ordinary bar sends as usual.
  CHECK(dry.feed(bar_at(5, "70000")).would_place_.size() == 1);
}

namespace {

/** Protects whatever it holds with a sell stop-limit, stated on every bar. */
struct StopsWhatItHolds {
  std::optional<std::string> key_;
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    const auto held = ctx.portfolio().net_quantity_of(bar.instrument_);
    if (!held || held->coefficient() <= 0) {
      return;
    }
    const auto trigger = strategy::Price::checked(Decimal64::parse("65000"), krx::equity_price_rule());
    const auto limit = strategy::Price::checked(Decimal64::parse("64900"), krx::equity_price_rule());
    auto intent = strategy::OrderIntent::stop_limit(
      bar.instrument_, OrderSide::SELL, strategy::SizeSpec::quantity(*held), *trigger, *limit
    );
    if (key_) {
      intent = intent.with_client_order_id(*key_);
    }
    ctx.submit(intent);
  }
};

/** A calendar, a listing, and idempotency keys a broker honours. */
struct WithCalendarAndKeys : WithCalendar {
  static constexpr bool has_client_order_id = true;
};

/** A phase rig: a calendar, the listing, fresh holdings, from 00:30 KST on `trading_day`. */
template <typename Strategy, typename Caps = WithCalendar>
struct KeptRig {
  using Runner = runner::Runner<Strategy, Caps, FakeBroker, live::SessionExecutor<FakeSession<Caps>>>;
  using Source = FreshHoldingsSource<FakeSession<Caps>, runner::ManualClock>;
  FakeSession<Caps> session;
  Runner live_runner;
  Source source;
  runner::PollingLoop<Runner, Source, runner::ManualClock> loop;
  runner::StopSource stop;

  explicit KeptRig(Strategy strategy = {})
  : live_runner(std::move(strategy), {}, 512, live::SessionExecutor<FakeSession<Caps>>(session)),
    source(session, {samsung()}, nullptr),
    loop(
      live_runner, source, half_hourly(), runner::ManualClock{kst_midnight(trading_day) + std::chrono::minutes(30)}
    ) {
    session.set_bars(kst_daily_before(trading_day));
    session.set_calendar(trading_around(trading_day));
    live_runner.context().set_instrument(samsung_reference());
    source = Source(session, {samsung()}, &loop.clock());
    loop.set_maximum_portfolio_age(std::chrono::hours(1));
  }

  void refuse_out_of_hours() {
    BrokerError closed;
    closed.category_ = ErrorCategory::INVALID_ARGUMENT;
    closed.broker_code_ = "40580000";
    closed.message_ = "not an order-acceptance time";
    session.fail_place_with(closed);
  }
};

} // namespace

TEST_CASE("a protective stop refused out of hours rests at the open, once", "[kept-intents]") {
  // A daily strategy decides at midnight; its stop reduces the position, so the phase limit lets it
  // out, and a broker not taking orders refuses it. Kept, it goes out at the open instead of being
  // restated -- and refused -- every midnight while the position stays unprotected.
  KeptRig<StopsWhatItHolds> rig;
  rig.source.held_ = Decimal64::parse("10");
  rig.refuse_out_of_hours();
  rig.loop.run(rig.stop, 17); // 00:30 to 08:30
  CHECK(rig.session.placed().size() == 1); // the midnight attempt, refused
  CHECK(rig.live_runner.intents_kept_for_phase() == 1);

  rig.session.heal_place();
  // And a slow read in the first open iteration, past the portfolio age, does not lose it: kept until the next
  // fresh account, then placed.
  bool slowed = false;
  SECTION("first open iteration's read on time") {}
  SECTION("first open iteration's read past the age") {
    rig.source.before_poll_ = [&rig, &slowed](runner::PollKind kind) {
      if (
        kind == runner::PollKind::BARS && !slowed && rig.live_runner.context().phase() == strategy::MarketPhase::OPEN
      ) {
        slowed = true;
        rig.loop.clock().advance(std::chrono::hours(2));
      }
    };
  }
  rig.loop.run(rig.stop, 6);
  REQUIRE(rig.session.placed().size() == 2);
  CHECK(rig.session.placed()[1].type_ == OrderType::STOP_LIMIT);
  CHECK(rig.session.placed()[1].quantity_ == Decimal64::parse("10"));
  CHECK(rig.live_runner.intents_kept_for_phase() == 0);
}

TEST_CASE("under the intraday policy a stop decided after a slow read goes out once in its session", "[kept-intents]") {
  // At 10:30 the read takes two hours, past the portfolio age: the stop's plan is too old when made and is withheld
  // before it is sent. The account was fresh when it was decided, so it is kept against the holding, and sent once
  // at the next fresh read of the same session.
  KeptRig<StopsWhatItHolds> rig;
  rig.live_runner.set_intraday_live(true);
  rig.source.held_ = Decimal64::parse("10");
  rig.loop.clock().advance(std::chrono::hours(10));
  bool slowed = false;
  rig.source.before_poll_ = [&rig, &slowed](runner::PollKind kind) {
    if (kind == runner::PollKind::BARS && !slowed) {
      slowed = true;
      rig.loop.clock().advance(std::chrono::hours(2));
    }
  };
  rig.loop.run(rig.stop, 1);
  CHECK(rig.session.placed().empty());
  CHECK(rig.live_runner.intents_kept_for_phase() == 1);
  rig.loop.run(rig.stop, 4);
  REQUIRE(rig.session.placed().size() == 1);
  CHECK(rig.session.placed()[0].type_ == OrderType::STOP_LIMIT);
  CHECK(rig.live_runner.intents_kept_for_phase() == 0);
}

TEST_CASE("an opening order decided at midnight is placed at the open, once", "[kept-intents]") {
  KeptRig<BuysOne> rig;
  rig.loop.run(rig.stop, 17);
  CHECK(rig.session.placed().empty()); // refused for the phase, never sent
  CHECK(rig.live_runner.intents_kept_for_phase() == 1);
  rig.loop.run(rig.stop, 6);
  REQUIRE(rig.session.placed().size() == 1);
  CHECK(rig.session.placed()[0].side_ == OrderSide::BUY);
}

TEST_CASE("a kept intent is dropped when the holding changed before the open", "[kept-intents]") {
  // Another client traded the account overnight: the quantity decided at midnight is no longer one
  // anybody decided for this book.
  KeptRig<BuysOne> rig;
  rig.loop.run(rig.stop, 17);
  REQUIRE(rig.live_runner.intents_kept_for_phase() == 1);
  rig.source.held_ = Decimal64::parse("5");
  rig.loop.run(rig.stop, 6);
  CHECK(rig.session.placed().empty());
  CHECK(rig.live_runner.kept_intents_dropped() == 1);
}

TEST_CASE("a kept stop is dropped when a stop rests at the open", "[kept-intents]") {
  KeptRig<StopsWhatItHolds> rig;
  rig.source.held_ = Decimal64::parse("10");
  rig.refuse_out_of_hours();
  rig.loop.run(rig.stop, 17);
  REQUIRE(rig.live_runner.intents_kept_for_phase() == 1);
  rig.session.heal_place();
  // The operator placed a stop from another terminal before the open.
  WorkingOrders<FakeBroker> listing;
  WorkingOrder<FakeBroker> stop;
  stop.order_.instrument_ = samsung();
  stop.order_.side_ = OrderSide::SELL;
  stop.order_.status_ = OrderStatus::PENDING;
  stop.order_.type_ = OrderType::STOP_LIMIT;
  stop.order_.trigger_price_ = Decimal64::parse("64000");
  stop.order_.price_ = Decimal64::parse("63900");
  stop.order_.quantity_ = Decimal64::parse("10");
  stop.order_.execution_.filled_quantity_ = Decimal64::parse("0");
  stop.amendable_quantity_ = Decimal64::parse("10");
  stop.ref_ = FakeSession<WithCalendar>::Ref{"9", ""};
  listing.orders_.push_back(stop);
  rig.session.set_working_orders(listing);
  rig.loop.run(rig.stop, 6);
  CHECK(rig.session.placed().size() == 1); // only the midnight attempt
  CHECK(rig.live_runner.kept_intents_dropped() == 1);
}

namespace {

/** States a target of ten and two orders for the instrument on every bar: the pass that is kept. */
struct TargetStopAndTakeProfit {
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    strategy::TargetPosition target;
    target.instrument_ = bar.instrument_;
    target.target_quantity_ = Decimal64::parse("10");
    ctx.submit(target);
    const auto held = ctx.portfolio().net_quantity_of(bar.instrument_);
    if (!held || held->coefficient() <= 0) {
      return;
    }
    const auto rule = krx::equity_price_rule();
    ctx.submit(
      strategy::OrderIntent::stop_limit(
        bar.instrument_, OrderSide::SELL, strategy::SizeSpec::quantity(Decimal64::parse("5")),
        *strategy::Price::checked(Decimal64::parse("65000"), rule),
        *strategy::Price::checked(Decimal64::parse("64900"), rule)
      )
    );
    ctx.submit(
      strategy::OrderIntent::limit(
        bar.instrument_, OrderSide::SELL, strategy::SizeSpec::quantity(Decimal64::parse("5")),
        *strategy::Price::checked(Decimal64::parse("80000"), rule)
      )
    );
  }
};

} // namespace

TEST_CASE("a target, a stop and a take-profit kept together go out once, in order", "[kept-intents]") {
  KeptRig<TargetStopAndTakeProfit> rig;
  rig.source.held_ = Decimal64::parse("10");
  rig.refuse_out_of_hours();
  rig.loop.run(rig.stop, 17);
  CHECK(rig.live_runner.intents_kept_for_phase() == 2);
  rig.session.heal_place();
  rig.loop.run(rig.stop, 6);
  // Two midnight attempts (the target needed no trade), then both at the open, in the order stated.
  REQUIRE(rig.session.placed().size() == 4);
  CHECK(rig.session.placed()[2].type_ == OrderType::STOP_LIMIT);
  CHECK(rig.session.placed()[3].type_ == OrderType::LIMIT);
  CHECK(rig.live_runner.intents_kept_for_phase() == 0);
}

TEST_CASE("a later bar's statement supersedes every kept intent for the instrument", "[kept-intents]") {
  KeptRig<TargetStopAndTakeProfit> rig;
  rig.source.held_ = Decimal64::parse("10");
  rig.refuse_out_of_hours();
  rig.loop.run(rig.stop, 17);
  REQUIRE(rig.live_runner.intents_kept_for_phase() == 2);
  // The strategy speaks again for the instrument before the open: a direct pass standing for the next
  // bar. Its target is met (nothing to send), and both kept intents are forgotten rather than
  // released beside the new pass's own.
  rig.live_runner.context().submit([] {
    strategy::TargetPosition target;
    target.instrument_ = samsung();
    target.target_quantity_ = Decimal64::parse("10");
    return target;
  }());
  (void)rig.live_runner.feed(strategy::MarketPhase::PRE_OPEN);
  CHECK(rig.live_runner.intents_kept_for_phase() == 0);
}

TEST_CASE("an operator's halt discards a kept intent", "[kept-intents]") {
  KeptRig<BuysOne> rig;
  rig.loop.run(rig.stop, 17);
  REQUIRE(rig.live_runner.intents_kept_for_phase() == 1);
  rig.live_runner.guard().halt(strategy::HaltReason::OPERATOR);
  rig.loop.run(rig.stop, 2);
  CHECK(rig.live_runner.intents_kept_for_phase() == 0);
  rig.live_runner.guard().resume(strategy::HaltReason::OPERATOR);
  rig.loop.run(rig.stop, 4);
  CHECK(rig.session.placed().empty());
}

TEST_CASE("a keyed intent a broker answered is not kept", "[kept-intents]") {
  // A second order at the open would reuse the idempotency key of the one refused at midnight.
  KeptRig<StopsWhatItHolds, WithCalendarAndKeys> rig(StopsWhatItHolds{std::string("stop-1")});
  rig.source.held_ = Decimal64::parse("10");
  rig.refuse_out_of_hours();
  rig.loop.run(rig.stop, 17);
  CHECK(rig.live_runner.intents_kept_for_phase() == 0);
}

TEST_CASE("a dry run keeps no intent the phase refused", "[kept-intents]") {
  runner::DryRunner<BuysOne> dry;
  dry.context().set_instrument(samsung_reference());
  dry.context().set_phase(strategy::MarketPhase::PRE_OPEN);
  dry.context().set_last_price(samsung(), Decimal64::parse("70000"));
  strategy::Portfolio<runner::DryTag> flat;
  flat.as_of_ = std::chrono::system_clock::time_point{} + std::chrono::hours(24 * 100);
  dry.context().set_portfolio(flat);
  const auto report = dry.feed(bar_at(0, "70000"));
  REQUIRE(report.refused_.size() == 1);
  CHECK(dry.intents_kept_for_phase() == 0);
}

/**
 * A real `SessionSource` that asks for a stop once it has fed something.
 *
 * The stop has to arrive **during** the run and after the polls, because a stop requested before
 * `run` makes the loop's gate `STOPPING` from its first iteration and nothing is ever placed -- a
 * fixture that arranges for its own subject not to happen.
 */
template <typename Session>
class StoppingSource {
public:
  static constexpr bool provides_working_orders = true;
  static constexpr bool reports_buying_power = Session::Caps::has_buying_power;

  StoppingSource(Session& session, std::vector<InstrumentId> universe, runner::StopSource& stop)
  : inner_(session, std::move(universe)), session_(&session), stop_(&stop) {}

  /** What the broker will say to the *closing* pass, which must be a different answer to be useful. */
  void refuse_the_stop_with(BrokerError error) {
    closing_error_ = std::move(error);
  }

  template <typename Runner>
  runner::PollOutcome poll(runner::PollKind kind, Runner& runner_instance) {
    const auto outcome = inner_.poll(kind, runner_instance);
    if (kind == runner::PollKind::BARS) {
      // The polling pass has had its refusal. From here the broker answers differently, so a report
      // that reads the record *after* the stop names an order none of its figures counted.
      if (closing_error_) {
        session_->fail_place_with(*closing_error_);
      }
      stop_->request(runner::StopIntent::FLATTEN);
    }
    return outcome;
  }

  template <typename Runner>
  runner::PollOutcome read_order_list(Runner& runner_instance) {
    return inner_.read_order_list(runner_instance);
  }

private:
  live::SessionSource<Session> inner_;
  Session* session_;
  runner::StopSource* stop_;
  std::optional<BrokerError> closing_error_;
};

TEST_CASE("a closing refusal does not relabel the polling refusal the report counted") {
  // **A report must not name an order none of its figures counted.** The counters stop at the moment
  // a stop is honoured; the record used to be read *after* it, so a refusal from the closing pass
  // replaced the polling one while the count still described the polling one. Different broker codes
  // on the two passes are what makes that visible.
  using LoopRunner = runner::Runner<SellsOnStop, WithKey, FakeBroker, live::SessionExecutor<FakeSession<WithKey>>>;
  FakeSession<WithKey> session;
  session.set_bars(two_bars("70000", "71000"));
  strategy::RiskLimits any_phase;
  any_phase.permitted_phases_ = std::nullopt;
  LoopRunner live_runner(SellsOnStop{}, any_phase, 512, live::SessionExecutor<FakeSession<WithKey>>(session));
  live_runner.context().set_instrument(samsung_reference());
  live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));
  live_runner.context().set_portfolio(held_position<WithKey>("10", "10"));

  runner::StopSource stop;
  StoppingSource<FakeSession<WithKey>> source(session, {samsung()}, stop);
  runner::PollSchedule schedule;
  schedule.bars_ = std::chrono::seconds(1);
  schedule.tick_ = std::chrono::seconds(1);
  schedule.calendar_.reset();
  runner::PollingLoop<LoopRunner, StoppingSource<FakeSession<WithKey>>, runner::ManualClock> loop(
    live_runner, source, schedule, runner::ManualClock{}
  );
  loop.allow_unbounded_portfolio_age();
  loop.allow_absent_portfolio();

  BrokerError polling;
  polling.category_ = ErrorCategory::INVALID_ARGUMENT;
  polling.broker_code_ = "WHILE-POLLING";
  polling.message_ = "refused during the polling loop";
  session.fail_place_with(polling);

  BrokerError closing;
  closing.category_ = ErrorCategory::INVALID_ARGUMENT;
  closing.broker_code_ = "WHILE-CLOSING";
  closing.message_ = "refused during the stop's flatten";
  source.refuse_the_stop_with(closing);

  const auto report = loop.run(stop, 1);

  // The stop's own flatten was refused too, under a different code -- and the record must still be
  // the polling one, because that is what the counters describe.
  REQUIRE(report.orders_broker_refused_ >= 1);
  REQUIRE(report.last_broker_refusal_.has_value());
  CHECK(report.last_broker_refusal_->code_ == "WHILE-POLLING");
  // And the runner does hold the later one, which is what makes this a boundary rather than an
  // accident: the loop chose which refusal its report describes.
  REQUIRE(live_runner.last_broker_refusal().has_value());
  CHECK(live_runner.last_broker_refusal()->code_ == "WHILE-CLOSING");
}

TEST_CASE("an inquiry answers for one instrument and certifies no other") {
  // **One declaration must not travel to a figure it says nothing about.** The inquiry is asked per
  // instrument, so writing its basis to the whole portfolio would let the asked instrument's
  // declaration make an undeclared figure on another row enforceable -- and a wrong-sized sell of
  // that other instrument would reach the wire.
  //
  // Driven through `Runner::write_sellable` rather than by setting the fields, because that is the
  // code under test: a version of this that built the portfolio by hand passed while the defect was
  // present, which is how the defect got here.
  FakeSession<SellableByInquiry> session;
  session.set_sellable("10");
  strategy::RiskLimits limits;
  limits.enforce_sellable_quantity_ = true;

  SellRunner<SellableByInquiry> live_runner(
    SellsAll{}, limits, 512, live::SessionExecutor<FakeSession<SellableByInquiry>>(session)
  );
  live_runner.context().set_instrument(samsung_reference());
  live_runner.context().set_phase(strategy::MarketPhase::OPEN);
  live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));

  // Samsung has no figure, so it is the one asked about. Hynix arrives with a figure already
  // populated and nothing said about it -- the third-party shape: a source whose author filled the
  // field they found in their own broker's response and never heard of a basis.
  auto portfolio = held_position<SellableByInquiry>("10", nullptr);
  portfolio.sellable_basis_ = SellableBasis{};
  HoldingPosition undeclared;
  undeclared.instrument_ = hynix();
  undeclared.quantity_ = Decimal64::parse("100");
  undeclared.sellable_quantity_ = Decimal64::parse("100");
  portfolio.positions_.push_back(undeclared);
  live_runner.context().set_portfolio(portfolio);

  const auto report = live_runner.feed(bar_at(1, "70000"));

  // The inquiry ran for Samsung and its order went out, so the declared path works. The *count* of
  // placements matters, not just the absence of refusals: a run that placed nothing would also have an
  // empty refusal list, and this test would then pass while the declared path did nothing at all.
  REQUIRE(session.sellable_asked().size() == 1);
  REQUIRE(session.sellable_asked()[0] == samsung());
  REQUIRE(report.refused_.empty());
  REQUIRE(session.placed().size() == 1);

  const auto& after = live_runner.context().portfolio();
  REQUIRE(after.sellable_reading_for(samsung()).basis_.is_enforceable());

  // **And Hynix is untouched.** This is the assertion the defect failed: its figure was populated
  // before the inquiry and nobody has said what it covers.
  REQUIRE_FALSE(after.sellable_reading_for(hynix()).basis_.is_enforceable());
  // The portfolio-wide basis stays unestablished too, which is what stops the promotion.
  REQUIRE_FALSE(after.sellable_basis_.is_enforceable());

  // **Through the journaling executor, the inquiry is still made.** The journal forwards
  // both the inquiry and its basis exactly when the wrapped executor has them; without the basis the
  // answer would be unenforceable and the sell refused.
  using Session = live::SessionExecutor<FakeSession<SellableByInquiry>>;
  using Journaled = runner::JournalingExecutor<Session, runner::MemoryJournal>;
  using Dry = runner::JournalingExecutor<runner::RecordingExecutor<runner::DryTag>, runner::MemoryJournal>;
  STATIC_REQUIRE(runner::runner_detail::fills_sellable<Journaled>::value);
  STATIC_REQUIRE(runner::runner_detail::states_sellable_basis<Journaled>::value);
  STATIC_REQUIRE_FALSE(runner::runner_detail::fills_sellable<Dry>::value);
  STATIC_REQUIRE_FALSE(runner::runner_detail::states_sellable_basis<Dry>::value);

  FakeSession<SellableByInquiry> journaled_session;
  journaled_session.set_sellable("10");
  runner::MemoryJournal journal;
  runner::Runner<SellsAll, SellableByInquiry, FakeBroker, Journaled> journaled_runner(
    SellsAll{}, limits, 512, Journaled(Session(journaled_session), journal)
  );
  // This fake lists no working orders, so the runner cannot serialize; the inquiry is what is tested.
  journaled_runner.allow_overlapping_orders();
  journaled_runner.context().set_instrument(samsung_reference());
  journaled_runner.context().set_phase(strategy::MarketPhase::OPEN);
  journaled_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));
  journaled_runner.context().set_portfolio(held_position<SellableByInquiry>("10", nullptr));

  const auto journaled = journaled_runner.feed(bar_at(1, "70000"));
  REQUIRE(journaled.refused_.empty());
  REQUIRE(journaled_session.sellable_asked().size() == 1);
  REQUIRE(journaled_session.placed().size() == 1);
}

TEST_CASE("a broker that publishes no band compiles no request") {
  // The `if constexpr` false branch. All three shipped adapters publish a band, so without this
  // instantiation that branch is never compiled at all -- which is how a call to a member the
  // capability set says does not exist survives in a header for a year.
  NoBandSession session;
  auto live_runner = live::bind_observer(session, CountEvents{});
  live::SessionSource<NoBandSession> source(session, {samsung()});

  CHECK(source.poll(runner::PollKind::PRICE_LIMITS, live_runner) == runner::PollOutcome::UNCHANGED);
  CHECK(session.price_limits_asked().empty());
}

TEST_CASE("a throttled band poll alone is a throttled poll, not an outage") {
  BandSession session;
  session.throttle_price_limits_for(samsung());
  auto live_runner = live::bind_observer(session, CountEvents{});
  live::SessionSource<BandSession> source(session, {samsung()});

  CHECK(source.poll(runner::PollKind::PRICE_LIMITS, live_runner) == runner::PollOutcome::RATE_LIMITED);
}

TEST_CASE("a failed band poll leaves the band it could not refresh in place") {
  // The same rule the calendar and the budget follow. Erasing the previous answer would turn a
  // timed-out request into an unclamped order, and the age policy -- not the transport -- is what
  // decides when a band has stopped being usable.
  BandSession session;
  session.set_price_limit_upper("71000");
  auto live_runner = live::bind_observer(session, CountEvents{});
  live::SessionSource<BandSession> source(session, {samsung()});
  live_runner.allow_unbounded_price_limits_age();
  REQUIRE(source.poll(runner::PollKind::PRICE_LIMITS, live_runner) == runner::PollOutcome::UPDATED);

  session.fail_price_limits_for(samsung());
  CHECK(source.poll(runner::PollKind::PRICE_LIMITS, live_runner) == runner::PollOutcome::FAILED);

  // Still clamping, which is what "left in place" means where it can be observed.
  live_runner.context().set_instrument(samsung_reference());
  live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));
  CHECK(live_runner.price_bands_withheld() == 0);
}

TEST_CASE("a bar or quote poll over an empty universe reads nothing and keeps the last error") {
  BudgetSession session;
  session.fail_buying_power_in(Currency::usd());
  auto live_runner = live::bind_observer(session, CountEvents{});
  live::SessionSource<BudgetSession> source(session, {});
  source.set_buying_power_currencies({Currency::usd()});

  CHECK(source.poll(runner::PollKind::BUYING_POWER, live_runner) == runner::PollOutcome::FAILED);
  REQUIRE(source.last_error().has_value());
  // Nothing is configured to read, so nothing succeeded: the failure stays the latest diagnostic.
  CHECK(source.poll(runner::PollKind::BARS, live_runner) == runner::PollOutcome::UNCHANGED);
  CHECK(source.poll(runner::PollKind::QUOTES, live_runner) == runner::PollOutcome::UNCHANGED);
  REQUIRE(source.last_error().has_value());
  CHECK(source.last_error()->category_ == ErrorCategory::TRANSPORT);
}

TEST_CASE("a throttled currency alone is a throttled poll, not an outage") {
  BudgetSession session;
  session.set_buying_power("5000000");
  session.throttle_buying_power_in(Currency::usd());
  auto live_runner = live::bind_observer(session, CountEvents{});
  live::SessionSource<BudgetSession> source(session, {samsung()});
  source.set_buying_power_currencies({Currency::krw(), Currency::usd()});

  CHECK(source.poll(runner::PollKind::BUYING_POWER, live_runner) == runner::PollOutcome::RATE_LIMITED);
  REQUIRE(source.last_error().has_value());
  CHECK(source.last_error()->category_ == ErrorCategory::RATE_LIMIT);
}

TEST_CASE("a buying-power poll that answers for every configured currency has succeeded") {
  BudgetSession session;
  session.set_buying_power("5000000");
  auto live_runner = live::bind_observer(session, CountEvents{});
  live::SessionSource<BudgetSession> source(session, {samsung()});
  source.set_buying_power_currencies({Currency::krw(), Currency::usd()});

  const auto outcome = source.poll(runner::PollKind::BUYING_POWER, live_runner);
  CHECK(outcome == runner::PollOutcome::UPDATED);
  CHECK_FALSE(source.last_error().has_value());
  CHECK(live_runner.context().portfolio().buying_power_.size() == 2);
  // Published so the loop's gate can hold for a budget that never arrived at all.
  CHECK(source.buying_power_currencies().size() == 2);
}

TEST_CASE("a failing order-list read leaves the gate closed") {
  // The gate exists because an empty ledger does not mean nothing is owed -- it means nothing is
  // remembered. A read that failed has established nothing, so it must not satisfy the gate.
  HistorySession session;
  session.fail_with(ErrorCategory::HTTP, 503);
  auto live_runner = live::bind_observer(session, CountEvents{});
  live::SessionSource<HistorySession> source(session, {samsung()});

  CHECK(source.read_order_list(live_runner) == runner::PollOutcome::FAILED);
  REQUIRE(source.last_error().has_value());
  CHECK(source.last_error()->http_status_ == 503);
}

TEST_CASE("a broker without the working-order inquiry never polls for one") {
  // A cadence is data, not a capability claim: a caller who sets one for an inquiry this broker lacks
  // gets a poll that does nothing rather than a build failure.
  HistorySession session;
  auto live_runner = live::bind_observer(session, CountEvents{});
  live::SessionSource<HistorySession> source(session, {samsung()});

  CHECK(source.poll(runner::PollKind::WORKING_ORDERS, live_runner) == runner::PollOutcome::UNCHANGED);
  CHECK(session.working_calls() == 0);
}

// ---------------------------------------------------------------------------
// Sweeping the ledger from a listing the source already fetched.
//
// The half of the order journal that needs a session. Everything about *what* a match means is
// decided in `runner::match_against` and tested without one; what these assert is that the rows a
// real inquiry returns reach it, that the ledger is cleared by what they settle, and that a source
// with no journal behaves exactly as it did before.
// ---------------------------------------------------------------------------

namespace {

/** The instant the journal entries below were recorded at. */
std::chrono::system_clock::time_point journaled_at() {
  return std::chrono::system_clock::time_point{} + std::chrono::hours(24 * 100);
}

/** An unanswered placement in a journal, which is what a killed process leaves behind. */
runner::JournalEntry journaled_placement(const char* id = "run-1") {
  runner::JournalEntry entry;
  entry.id_ = id;
  entry.action_ = runner::JournalAction::PLACE;
  entry.outcome_ = runner::JournalOutcome::PENDING;
  entry.recorded_at_ = journaled_at();
  entry.instrument_ = samsung();
  entry.side_ = OrderSide::BUY;
  entry.type_ = OrderType::LIMIT;
  entry.quantity_ = Decimal64::parse("10");
  entry.price_ = Decimal64::parse("70000");
  return entry;
}

/** A listing row matching `journaled_placement`, as the broker would report it. */
OrderSnapshot listed_order(const char* order_id) {
  auto snapshot = working().order_;
  snapshot.order_id_ = order_id;
  snapshot.ordered_at_ = journaled_at();
  return snapshot;
}

/** Long enough after the send that an absent row means the order never existed. */
std::chrono::system_clock::time_point swept_at() {
  return journaled_at() + std::chrono::minutes(10);
}

} // namespace

namespace {
/** A journal whose every write fails, so a sweep's resolution cannot be recorded. */
struct UnwritableJournal : runner::MemoryJournal {
  bool append(const runner::JournalEntry&) {
    return false;
  }
};
} // namespace

TEST_CASE("a sweep that finds an order whose reply was lost hands it to the runner", "[confirm]") {
  // `SessionSource::reconcile` is the one place a sweep resolves in process; the runner must hear of it.
  ConfirmRig rig;
  rig.script.push_back(target_of("10"));
  rig.script.push_back(target_of("10"));
  rig.session.fail_place_with(reply_lost());
  rig.runner_instance.feed(bar_at(1, "70000"));
  rig.session.heal_place();
  REQUIRE(rig.runner_instance.ledger().requires_reconcile(samsung()));
  REQUIRE(rig.runner_instance.unconfirmed_orders() == 1);

  // The broker lists it, resting, and the journal holds the instruction the sweep answers.
  WorkingOrders<FakeBroker> orders;
  auto listed = working();
  listed.order_ = listed_order("KRX-1");
  listed.ref_ = OrderRef<FakeBroker>{"KRX-1", ""};
  orders.orders_.push_back(listed);
  rig.session.set_working_orders(orders);
  rig.runner_instance.context().set_now(swept_at());

  SECTION("recorded: named by the listing's number, and counted on") {
    runner::MemoryJournal journal;
    journal.append(journaled_placement());
    live::SessionSource<WorkingSession, runner::MemoryJournal> source(rig.session, {samsung()});
    source.set_journal(journal);
    CHECK(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
    CHECK_FALSE(rig.runner_instance.ledger().requires_reconcile(samsung()));
    CHECK(rig.runner_instance.unconfirmed_orders() == 1);
    // The listing covers it now: one row, the broker's, and no reference-less one beside it.
    rig.runner_instance.refresh_unconfirmed();
    const auto& working_rows = rig.runner_instance.context().portfolio().working_;
    REQUIRE(working_rows.size() == 1);
    CHECK(working_rows.front().ref_.primary_ == "KRX-1");
    CHECK_FALSE(working_rows.front().reserved_);
  }

  SECTION("not recorded: the runner halts and the order stays as it was") {
    UnwritableJournal journal;
    journal.MemoryJournal::append(journaled_placement());
    live::SessionSource<WorkingSession, UnwritableJournal> source(rig.session, {samsung()});
    source.set_journal(journal);
    source.read_order_list(rig.runner_instance);
    CHECK(rig.runner_instance.local_failure().has_value());
    CHECK(rig.runner_instance.unconfirmed_orders() == 1);
    // Not named: the resolution that would have named it was never written down, so the hold stands,
    // and the broker's own row is the only one shown for the order.
    CHECK(rig.runner_instance.ledger().requires_reconcile(samsung()));
    rig.runner_instance.refresh_unconfirmed();
    const auto& rows = rig.runner_instance.context().portfolio().working_;
    REQUIRE(rows.size() == 1);
    CHECK(rows.front().ref_.primary_ == "KRX-1");
  }
}

TEST_CASE("a sweep before any bar stamps its resolution with the loop's clock", "[recovery]") {
  // Observed on a KIS demo account (2026-10-02): a process restarted after
  // `kill -9` resolved its predecessor's order at the startup read, before any bar set the decision
  // instant. The resolution line was stamped at the epoch, the journal reader takes such a line for
  // damage, and the next start halted ("lines this library did not write").
  WorkingSession session;
  WorkingOrders<FakeBroker> orders;
  auto listed = working();
  listed.order_ = listed_order("KRX-1");
  orders.orders_.push_back(listed);
  session.set_working_orders(orders);

  const auto resolution_stamp = [](const runner::MemoryJournal& journal) {
    for (const auto& entry : journal.records()) {
      if (entry.outcome_ == runner::JournalOutcome::RESOLVED) {
        return std::optional<std::chrono::system_clock::time_point>(entry.recorded_at_);
      }
    }
    return std::optional<std::chrono::system_clock::time_point>{};
  };

  SECTION("a loop's reading stands in for the unset decision instant") {
    runner::MemoryJournal journal;
    journal.append(journaled_placement());
    auto live_runner = live::bind_observer(session, CountEvents{});
    live_runner.set_observed_at(swept_at());
    live_runner.ledger().mark(samsung(), "an order request failed in transit");
    live::SessionSource<WorkingSession, runner::MemoryJournal> source(session, {samsung()});
    source.set_journal(journal);

    CHECK(source.read_order_list(live_runner) == runner::PollOutcome::UPDATED);
    CHECK_FALSE(live_runner.ledger().requires_reconcile(samsung()));
    const auto stamp = resolution_stamp(journal);
    REQUIRE(stamp.has_value());
    CHECK(*stamp == swept_at());
  }

  SECTION("with no loop either, the wall clock") {
    runner::MemoryJournal journal;
    journal.append(journaled_placement());
    auto live_runner = live::bind_observer(session, CountEvents{});
    live_runner.ledger().mark(samsung(), "an order request failed in transit");
    live::SessionSource<WorkingSession, runner::MemoryJournal> source(session, {samsung()});
    source.set_journal(journal);

    const auto before = std::chrono::system_clock::now();
    CHECK(source.read_order_list(live_runner) == runner::PollOutcome::UPDATED);
    const auto stamp = resolution_stamp(journal);
    REQUIRE(stamp.has_value());
    CHECK_FALSE(*stamp < before);
  }
}

// ---------------------------------------------------------------------------
// The journal has to be in the runner's own send path, not beside it
// ---------------------------------------------------------------------------

TEST_CASE("a journaled binding keeps the session's capabilities and tag") {
  // Same `Caps` and `BrokerTag` as a plain binding, so a capability-gated strategy compiles the
  // same branch whether or not a journal is attached.
  runner::MemoryJournal journal("test:account");
  FakeSession<WithKey> session;
  auto live_runner = live::bind_journaled(session, journal, HoldTen{}, {});
  STATIC_REQUIRE(std::is_same_v<decltype(live_runner)::Tag, FakeBroker>);
  STATIC_REQUIRE(decltype(live_runner)::Context::caps::has_client_order_id);
}

// ---------------------------------------------------------------------------
// The history query has to satisfy the production adapter, not just the fake
// ---------------------------------------------------------------------------

namespace {

/** KIS's real answers about what an order-history inquiry accepts. */
struct KisLikeCaps : strategy::NoCaps {
  static constexpr bool has_working_orders = true;
  static constexpr bool history_requires_range = true;
  static constexpr bool has_history_cursor = false;
  static constexpr bool has_history_limit = false;
};

/**
 * A session that validates every history query through KIS's own conversion.
 *
 * The gap: a fake that accepts any query shape proves nothing about a
 * query the production adapter refuses. `KisTraits::to_history_query` is the function the real
 * client calls before any network I/O, so routing the fake through it makes the test assert the
 * contract rather than an idea of it.
 */
class KisContractSession {
public:
  using Caps = KisLikeCaps;
  using BrokerTag = FakeBroker;
  using Ref = OrderRef<FakeBroker>;
  using KisTraits = BrokerTraits<kis::KisClient>;

  Result<WorkingOrders<FakeBroker>> working_orders() {
    return Result<WorkingOrders<FakeBroker>>(WorkingOrders<FakeBroker>{});
  }

  Result<OrderPage> order_history(const OrderHistoryQuery& query) {
    ++history_calls_;
    last_query_ = query;
    auto converted = KisTraits::to_history_query(kis::KisAccount{}, query);
    if (!converted) {
      rejection_ = converted.error();
      return Result<OrderPage>(converted.error());
    }
    rejection_.reset();
    return Result<OrderPage>(history_);
  }

  Result<BarSeries> bars(const BarQuery&) {
    return Result<BarSeries>(BarSeries{});
  }
  Result<QuoteSnapshot> quote(const InstrumentId&) {
    return Result<QuoteSnapshot>(QuoteSnapshot{});
  }
  Result<HoldingsSnapshot> holdings() {
    return Result<HoldingsSnapshot>(HoldingsSnapshot{});
  }

  void set_history(OrderPage page) {
    history_ = std::move(page);
  }
  std::size_t history_calls() const noexcept {
    return history_calls_;
  }
  const std::optional<BrokerError>& rejection() const noexcept {
    return rejection_;
  }
  const std::optional<OrderHistoryQuery>& last_query() const noexcept {
    return last_query_;
  }

private:
  OrderPage history_;
  std::size_t history_calls_{0};
  std::optional<BrokerError> rejection_;
  std::optional<OrderHistoryQuery> last_query_;
};

} // namespace

namespace {

/** The KIS-contract session, able to place and withdraw, so a live runner can track its orders. */
class KisContractTradingSession : public KisContractSession {
public:
  using Placed = PlacedOrder<FakeBroker>;

  Result<Placed> place(OrderRequest) {
    Placed ack;
    ack.ack_.order_id_ = "KIS-1";
    ack.ref_ = Ref{"KIS-1", ""};
    return Result<Placed>(std::move(ack));
  }

  Result<Placed> cancel(const Ref& ref, const AmendInstruction&) {
    Placed ack;
    ack.ref_ = ref;
    return Result<Placed>(std::move(ack));
  }
};

} // namespace

TEST_CASE("a sent order's history is read from the day it was sent, whatever bar was last fed", "[confirm]") {
  // The read's start is when the order was sent (the loop's
  // clock), its end was the decision instant (the last bar's period end). A daily strategy sending on
  // a Monday with Friday's bar fed asked KIS for an inverted range, which KIS's conversion refuses, so
  // every working-order poll failed and the loop gave up.
  using KisRunner = runner::Runner<Scripted, KisLikeCaps, FakeBroker, live::SessionExecutor<KisContractTradingSession>>;
  KisContractTradingSession session;
  std::deque<std::variant<strategy::TargetPosition, strategy::OrderIntent>> script;
  script.push_back(target_of("10"));
  KisRunner live_runner(Scripted{&script}, {}, 512, live::SessionExecutor<KisContractTradingSession>(session));
  live_runner.context().set_instrument(samsung_reference());
  live_runner.context().set_phase(strategy::MarketPhase::OPEN);
  live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));
  live_runner.context().set_portfolio(polled(0, "0", {}));

  // Friday's bar, decided on Monday morning: three days between the decision instant and the clock.
  const auto friday = bar_at(1, "70000");
  live_runner.set_observed_at(friday.period_end_ + std::chrono::hours(72));
  live_runner.feed(friday);
  REQUIRE(live_runner.unconfirmed_orders() == 1);

  // A listing carried it, and the next one does not: only its history can say what became of it.
  auto listed = polled(1, "0", {listed_row("KIS-1", OrderSide::BUY, "10", "0")});
  listed.working_as_of_ = listed.as_of_ = friday.period_end_ + std::chrono::hours(72);
  live_runner.context().set_portfolio(listed);
  live_runner.refresh_unconfirmed();

  live::SessionSource<KisContractTradingSession, runner::MemoryJournal> source(session, {samsung()});
  CHECK(source.poll(runner::PollKind::WORKING_ORDERS, live_runner) == runner::PollOutcome::UPDATED);
  CHECK_FALSE(session.rejection().has_value());
  REQUIRE(session.last_query().has_value());
  REQUIRE(session.last_query()->to_.has_value());
  const auto sent_day = runner::date_of(friday.period_end_ + std::chrono::hours(72));
  CHECK_FALSE(*session.last_query()->to_ < sent_day);
}

TEST_CASE("the history-limit capability says what each broker does") {
  STATIC_REQUIRE_FALSE(BrokerCaps<kis::KisClient>::has_history_limit);
  STATIC_REQUIRE(BrokerCaps<tossinvest::TossClient>::has_history_limit);
  // The range requirement is the mirror image, and the two are independent answers.
  STATIC_REQUIRE(BrokerCaps<kis::KisClient>::history_requires_range);
  STATIC_REQUIRE_FALSE(BrokerCaps<tossinvest::TossClient>::history_requires_range);
}

TEST_CASE("a failed calendar poll leaves the last answer standing") {
  // The `poll_buying_power` rule, one field over. Erasing the calendar because a reference-data
  // request timed out would take a run that knew the market was open and, with the default
  // `permitted_phases_`, refuse every order in it -- an uncovered date is `UNKNOWN`.
  static_assert(
    !live::SessionSource<BlockingSession<kis::KisBlockingClient>>::states_calendar_sessions,
    "KIS fills no session hours, so its loops keep the session window"
  );
  CalendarSession session;
  const Date today{2026, 3, 10};
  session.set_calendar(one_day_calendar(today));
  auto live_runner = live::bind_observer(session, CountEvents{});
  live::SessionSource<CalendarSession> source(session, {samsung()});

  REQUIRE(source.poll(runner::PollKind::CALENDAR, live_runner) == runner::PollOutcome::UPDATED);

  session.fail_calendar(ErrorCategory::TRANSPORT);
  CHECK(source.poll(runner::PollKind::CALENDAR, live_runner) == runner::PollOutcome::FAILED);
  REQUIRE(source.last_error().has_value());
  CHECK(source.last_error()->category_ == ErrorCategory::TRANSPORT);
  // Still there, which is the point.
  REQUIRE(live_runner.context().calendar().is_trading_day(today).has_value());

  // A rate-limit refusal is the limiter working, not an outage, and it keeps the answer too.
  session.fail_calendar(ErrorCategory::RATE_LIMIT);
  CHECK(source.poll(runner::PollKind::CALENDAR, live_runner) == runner::PollOutcome::RATE_LIMITED);
  CHECK(live_runner.context().calendar().is_trading_day(today).has_value());

  session.heal_calendar();
  CHECK(source.poll(runner::PollKind::CALENDAR, live_runner) == runner::PollOutcome::UPDATED);
  CHECK_FALSE(source.last_error().has_value());
}

TEST_CASE("a broker that publishes no calendar is asked for none") {
  // The capability is absent, and absent is not faked. The loop then never establishes a
  // phase, which it reports rather than guesses at.
  NoCalendarSession session;
  session.set_calendar(one_day_calendar(Date{2026, 3, 10}));
  auto live_runner = live::bind_observer(session, CountEvents{});
  live::SessionSource<NoCalendarSession> source(session, {samsung()});

  const auto outcome = source.poll(runner::PollKind::CALENDAR, live_runner);

  CHECK(outcome == runner::PollOutcome::UNCHANGED);
  CHECK(session.calendar_calls() == 0);
  CHECK(live_runner.context().calendar().days_.empty());
}

/** An account-only broker: it publishes neither a calendar nor a band. */
struct AccountOnlyCaps : strategy::NoCaps {
  static constexpr bool has_working_orders = true;
  static constexpr bool has_buying_power = true;
};
/** A broker read for market data alone: a calendar and a band. */
struct MarketDataCaps : strategy::NoCaps {
  static constexpr bool has_working_orders = true;
  static constexpr bool has_calendar = true;
  static constexpr bool has_price_limits = true;
};

TEST_CASE("a second session serves the market reads and the first the account") {
  // `example-live-program` on a KIS demo account: the demo host refuses the calendar and reference
  // data, so they come from a session that cannot trade. Different types, so the calendar and band
  // polls are gated on the market-data session's capabilities -- the trading one publishes neither.
  FakeSession<AccountOnlyCaps> trading;
  FakeSession<MarketDataCaps> market;
  market.set_bars(two_bars("70000", "71000"));
  market.set_calendar(one_day_calendar(Date{2026, 3, 10}));
  market.set_price_limit_upper("91000");
  auto live_runner = live::bind_observer(trading, CountEvents{});
  live::SessionSource<FakeSession<AccountOnlyCaps>, runner::MemoryJournal, FakeSession<MarketDataCaps>> source(
    trading, market, {samsung()}
  );
  source.set_buying_power_currencies({Currency{"KRW"}});

  // Every market read succeeds while the trading session fails everything, so none reached it.
  trading.fail_with(ErrorCategory::TRANSPORT);
  for (
    const auto kind :
    {runner::PollKind::BARS, runner::PollKind::QUOTES, runner::PollKind::CALENDAR, runner::PollKind::PRICE_LIMITS}
  ) {
    INFO(static_cast<int>(kind));
    CHECK(source.poll(kind, live_runner) == runner::PollOutcome::UPDATED);
  }
  CHECK(market.bar_calls() == 1);
  CHECK(market.quote_calls() == 1);
  CHECK(market.calendar_calls() == 1);
  CHECK(market.price_limits_asked().size() == 1);
  CHECK(trading.bar_calls() == 0);
  CHECK(trading.quote_calls() == 0);
  CHECK(trading.calendar_calls() == 0);
  CHECK(trading.price_limits_asked().empty());

  // And the account reads go to the trading session, never the market one.
  trading.succeed();
  market.fail_with(ErrorCategory::TRANSPORT);
  for (
    const auto kind : {runner::PollKind::HOLDINGS, runner::PollKind::WORKING_ORDERS, runner::PollKind::BUYING_POWER}
  ) {
    INFO(static_cast<int>(kind));
    CHECK(source.poll(kind, live_runner) == runner::PollOutcome::UPDATED);
  }
  CHECK(source.read_order_list(live_runner) == runner::PollOutcome::UPDATED);
  CHECK(trading.holdings_calls() == 1);
  CHECK(trading.working_calls() == 2);
  CHECK(trading.buying_power_asked().size() == 1);
  CHECK(market.holdings_calls() == 0);
  CHECK(market.working_calls() == 0);
  CHECK(market.buying_power_asked().empty());
}

namespace {

/** A working-order row with an id, a filled quantity, and optionally a stated charge. */
WorkingOrder<FakeBroker> charged_row(
  const char* id, const char* filled, std::optional<const char*> commission, const Currency& currency = Currency::krw()
) {
  auto row = working();
  row.order_.order_id_ = id;
  row.ref_ = OrderRef<FakeBroker>{id, ""};
  row.order_.execution_.filled_quantity_ = Decimal64::parse(filled);
  if (commission) {
    row.order_.execution_.commission_ = Money{Decimal64::parse(*commission), currency};
  }
  return row;
}

/** Polls working orders once against `rows`. */
template <typename Source, typename Runner>
void poll_rows(
  Source& source, Runner& live_runner, FakeSession<WithWorkingOrders>& session,
  std::vector<WorkingOrder<FakeBroker>> rows
) {
  WorkingOrders<FakeBroker> listing;
  listing.orders_ = std::move(rows);
  session.set_working_orders(std::move(listing));
  REQUIRE(source.poll(runner::PollKind::WORKING_ORDERS, live_runner) == runner::PollOutcome::UPDATED);
}

} // namespace

TEST_CASE("an order that changes the currency of its charge is a conflict, not a replacement") {
  // An order does not change the currency of its own charge. Replacing it would strand what was
  // already accumulated in the first currency and base every later delta on the second.
  WorkingSession session;
  auto live_runner = live::bind_observer(session, CountEvents{});
  live::SessionSource<WorkingSession> source(session, {samsung()});

  poll_rows(source, live_runner, session, {charged_row("A1", "10", "1400")});
  poll_rows(source, live_runner, session, {charged_row("A1", "20", "3", Currency::usd())});

  CHECK(source.charged_costs().commission_in(Currency::krw()) == std::optional<Decimal64>(Decimal64::parse("1400")));
  CHECK_FALSE(source.charged_costs().commission_in(Currency::usd()));
  CHECK(source.charged_costs().conflicting_restatements_ == 1);
}

TEST_CASE("an order that starts stating nothing and later states a charge differences cleanly") {
  // The run-scope failure: `orders_stating_none_` used to fall when an order first
  // stated a charge, and `since` subtracts it as an unsigned count -- so the ordinary transition
  // of one order across two runs reported a count of `0 - 1`, wrapping to an enormous number.
  WorkingSession session;
  auto live_runner = live::bind_observer(session, CountEvents{});
  live::SessionSource<WorkingSession> source(session, {samsung()});

  poll_rows(source, live_runner, session, {charged_row("A1", "10", std::nullopt)});
  const auto after_first_run = source.charged_costs();

  poll_rows(source, live_runner, session, {charged_row("A1", "20", "1400")});
  const auto second_run = source.charged_costs().since(after_first_run);

  CHECK(second_run.orders_stating_cost_ == 1);
  CHECK(second_run.orders_stating_none_ == 0);
  CHECK(second_run.commission_in(Currency::krw()) == std::optional<Decimal64>(Decimal64::parse("1400")));
}

TEST_CASE("a fee arriving after a silent row at the same new quantity is taken, not discarded") {
  // The sharper form of the silence case. A silent row advanced the
  // order's filled quantity while the held figure stayed at the quantity it was accepted at, so
  // the fee that then arrived **for the new quantity** looked like a second opinion about the old
  // one and was dropped as a conflict. The quantity a figure was accepted at therefore lives with
  // the figure, not with the order.
  WorkingSession session;
  auto live_runner = live::bind_observer(session, CountEvents{});
  live::SessionSource<WorkingSession> source(session, {samsung()});

  poll_rows(source, live_runner, session, {charged_row("A1", "10", "100")});
  poll_rows(source, live_runner, session, {charged_row("A1", "20", std::nullopt)});
  poll_rows(source, live_runner, session, {charged_row("A1", "20", "150")});

  CHECK(source.charged_costs().commission_in(Currency::krw()) == std::optional<Decimal64>(Decimal64::parse("150")));
  // New information, not a disagreement: nothing had been accepted at twenty shares.
  CHECK(source.charged_costs().conflicting_restatements_ == 0);

  // And a second, differing figure at that same quantity *is* a disagreement.
  poll_rows(source, live_runner, session, {charged_row("A1", "20", "900")});
  CHECK(source.charged_costs().commission_in(Currency::krw()) == std::optional<Decimal64>(Decimal64::parse("150")));
  CHECK(source.charged_costs().conflicting_restatements_ == 1);
}

TEST_CASE("a sum that will not fit is counted, not silently left out of the total") {
  // Each figure is representable on its own and their sum is not. The old accumulator swallowed the
  // failed add and the caller recorded the amount as counted anyway, so the subtotal stayed at the
  // first order's figure and nothing said it was short.
  WorkingSession session;
  auto live_runner = live::bind_observer(session, CountEvents{});
  live::SessionSource<WorkingSession> source(session, {samsung()});

  poll_rows(
    source, live_runner, session,
    {
      charged_row("A1", "10", "5000000000000000000"),
      charged_row("A2", "10", "5000000000000000000"),
    }
  );

  CHECK(source.charged_costs().unrepresentable_sums_ == 1);
  // The first figure stands; the second was left out rather than approximated, and the count is
  // what says the total is incomplete.
  CHECK(
    source.charged_costs().commission_in(Currency::krw()) ==
    std::optional<Decimal64>(Decimal64::parse("5000000000000000000"))
  );
}

TEST_CASE("a zero stated in a currency already seen is still an observation of that run") {
  // The narrower half of the case before it. Keeping a zero only when
  // its currency was *new* left the ordinary case broken: a run whose only observation is an order
  // stating zero, in a currency an earlier run already saw, moves no total -- so a delta computed
  // from the money alone omitted it and the run reported absence where the broker had spoken.
  // What decides whether something was stated is the count of accepted statements, not the money.
  WorkingSession session;
  auto live_runner = live::bind_observer(session, CountEvents{});
  live::SessionSource<WorkingSession> source(session, {samsung()});

  auto first = charged_row("A1", "10", "5");
  first.order_.execution_.tax_ = Money{Decimal64::parse("3"), Currency::krw()};
  poll_rows(source, live_runner, session, {first});
  const auto after_first_run = source.charged_costs();

  auto second = charged_row("B1", "10", "0");
  second.order_.execution_.tax_ = Money{Decimal64::parse("0"), Currency::krw()};
  poll_rows(source, live_runner, session, {second});

  const auto second_run = source.charged_costs().since(after_first_run);
  // The broker stated zero, so the run states zero -- not nothing.
  CHECK(second_run.commission_in(Currency::krw()) == std::optional<Decimal64>(Decimal64::parse("0")));
  CHECK(second_run.tax_in(Currency::krw()) == std::optional<Decimal64>(Decimal64::parse("0")));
  CHECK(second_run.commission_statements_in(Currency::krw()) == 1);
  CHECK(second_run.orders_stating_cost_ == 1);

  // And a run that observed nothing new still reports nothing, which is the other half: the
  // distinction is between a statement of zero and no statement, not between zero and non-zero.
  const auto after_second_run = source.charged_costs();
  poll_rows(source, live_runner, session, {second});
  const auto third_run = source.charged_costs().since(after_second_run);
  CHECK_FALSE(third_run.commission_in(Currency::krw()));
  CHECK(third_run.commission_.empty());
}

TEST_CASE("a per-order delta that cannot be represented is counted, not dropped") {
  // The same failure one step earlier, and it was silent for the same reason: `take_figure`
  // returned without contributing when the delta between two stated figures would not fit, so the
  // subtotal stayed put and nothing said a figure had been left out.
  WorkingSession session;
  auto live_runner = live::bind_observer(session, CountEvents{});
  live::SessionSource<WorkingSession> source(session, {samsung()});

  poll_rows(source, live_runner, session, {charged_row("A1", "10", "5000000000000000000")});
  // A greater filled quantity restating the figure at a scale that cannot be aligned with it.
  poll_rows(source, live_runner, session, {charged_row("A1", "20", "0.1")});

  CHECK(source.charged_costs().unrepresentable_sums_ == 1);
  // The held figure stands, because nothing was contributed: the invariant survives, and the
  // count is what says the answer is short.
  CHECK(
    source.charged_costs().commission_in(Currency::krw()) ==
    std::optional<Decimal64>(Decimal64::parse("5000000000000000000"))
  );
}

TEST_CASE("a hand-assembled live runner will not place against an account it never read") {
  // `live::bind` is not the only way to reach a broker: `doxygen/vignettes/binding-a-broker.md`
  // shows a `Runner` assembled directly on a `SessionExecutor`, and that path has no factory and no
  // `PollingLoop` to hold anything. The requirement therefore travels with the executor --
  // `SessionExecutor::reaches_a_broker` -- rather than being installed by whoever built the runner.
  using Runner = runner::Runner<HoldTen, WithKey, FakeBroker, live::SessionExecutor<FakeSession<WithKey>>>;
  FakeSession<WithKey> session;

  SECTION("an unread account places nothing, and says why") {
    Runner live_runner(HoldTen{}, {}, 512, live::SessionExecutor<FakeSession<WithKey>>(session));
    live_runner.context().set_instrument(samsung_reference());
    live_runner.context().set_phase(strategy::MarketPhase::OPEN);
    live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));

    const auto report = live_runner.feed(bar_at(0, "70000"));

    // Nothing reached the broker, which is the assertion that matters.
    CHECK(session.placed().empty());
    CHECK(report.would_place_.empty());
    REQUIRE(report.withheld_plans_.size() == 1);
    CHECK(report.withheld_plans_.front().reason_ == runner::WithheldPlanReason::PORTFOLIO_ABSENT);
    CHECK_FALSE(report.quiet());
  }

  SECTION("a stamped read lets the same order go") {
    Runner live_runner(HoldTen{}, {}, 512, live::SessionExecutor<FakeSession<WithKey>>(session));
    live_runner.context().set_instrument(samsung_reference());
    live_runner.context().set_phase(strategy::MarketPhase::OPEN);
    live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));
    live_runner.context().set_portfolio(held_position<WithKey>("0", nullptr));

    const auto report = live_runner.feed(bar_at(0, "70000"));

    CHECK(session.placed().size() == 1);
    CHECK(report.would_place_.size() == 1);
    CHECK(report.withheld_plans_.empty());
  }

  SECTION("so does saying the run expects no holdings") {
    Runner live_runner(HoldTen{}, {}, 512, live::SessionExecutor<FakeSession<WithKey>>(session));
    live_runner.context().set_instrument(samsung_reference());
    live_runner.context().set_phase(strategy::MarketPhase::OPEN);
    live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));
    live_runner.allow_absent_portfolio();

    const auto report = live_runner.feed(bar_at(0, "70000"));

    CHECK(session.placed().size() == 1);
    CHECK(report.withheld_plans_.empty());
  }
}

TEST_CASE("a dry run is not caught by the live requirement") {
  // The other side of the executor property, and the reason it is a property of the executor rather
  // than a default on every runner: a dry run has no holdings inquiry that could have failed.
  STATIC_REQUIRE_FALSE(runner::runner_detail::sends_to_a_broker<runner::RecordingExecutor<runner::DryTag>>::value);
  STATIC_REQUIRE(runner::runner_detail::sends_to_a_broker<live::SessionExecutor<FakeSession<WithKey>>>::value);
  // And journalling does not change who receives the order.
  STATIC_REQUIRE(
    runner::runner_detail::sends_to_a_broker<
      runner::JournalingExecutor<live::SessionExecutor<FakeSession<WithKey>>, runner::MemoryJournal>
    >::value
  );
  STATIC_REQUIRE_FALSE(
    runner::runner_detail::sends_to_a_broker<
      runner::JournalingExecutor<runner::RecordingExecutor<runner::DryTag>, runner::MemoryJournal>
    >::value
  );
}

namespace {

/**
 * A consumer's own adapter: it forwards to a real session and declares nothing.
 *
 * The shape the fail-closed default exists for. Nothing about this type tells the library it reaches
 * a broker -- it has no marker, it is not in `live/`, and its name is its author's choice -- and yet
 * every order it is handed goes to one. A trait that defaulted to "harmless" would exempt exactly
 * this, which is the one case the exemption cannot be afforded for.
 */
template <typename Session>
class UnmarkedAdapter {
public:
  explicit UnmarkedAdapter(Session& session) : inner_(session) {}

  runner::SendOutcome place(const strategy::PlannedOrder& order) {
    return inner_.place(order);
  }
  runner::SendOutcome cancel(const WorkingOrder<FakeBroker>& working) {
    return inner_.cancel(working);
  }

private:
  live::SessionExecutor<Session> inner_;
};

} // namespace

TEST_CASE("an executor that says nothing is assumed to reach a broker") {
  // The default is `true` and an executor opts out, because the two directions fail differently: an
  // unmarked adapter assumed harmless sends a real order against an account nobody read, and an
  // unmarked double assumed live refuses until it is given a portfolio. Only the second is
  // discoverable, so silence means live.
  STATIC_REQUIRE(runner::runner_detail::sends_to_a_broker<UnmarkedAdapter<FakeSession<WithKey>>>::value);

  using Runner = runner::Runner<HoldTen, WithKey, FakeBroker, UnmarkedAdapter<FakeSession<WithKey>>>;
  FakeSession<WithKey> session;

  SECTION("and so will not place against an account it never read") {
    Runner live_runner(HoldTen{}, {}, 512, UnmarkedAdapter<FakeSession<WithKey>>(session));
    live_runner.context().set_instrument(samsung_reference());
    live_runner.context().set_phase(strategy::MarketPhase::OPEN);
    live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));

    const auto report = live_runner.feed(bar_at(0, "70000"));

    CHECK(session.placed().empty());
    REQUIRE(report.withheld_plans_.size() == 1);
    CHECK(report.withheld_plans_.front().reason_ == runner::WithheldPlanReason::PORTFOLIO_ABSENT);
  }

  SECTION("a stamped read lets it through, so the default is not simply a refusal") {
    Runner live_runner(HoldTen{}, {}, 512, UnmarkedAdapter<FakeSession<WithKey>>(session));
    live_runner.context().set_instrument(samsung_reference());
    live_runner.context().set_phase(strategy::MarketPhase::OPEN);
    live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));
    live_runner.context().set_portfolio(held_position<WithKey>("0", nullptr));

    const auto report = live_runner.feed(bar_at(0, "70000"));

    CHECK(session.placed().size() == 1);
    CHECK(report.withheld_plans_.empty());
  }
}

namespace {

/** Records every order update, and what its portfolio held at the time. */
struct WatchesOrders {
  std::vector<OrderSnapshot> updates_;

  template <class Ctx>
  void on_bar(Ctx&, const strategy::BarEvent&) {}

  template <class Ctx>
  void on_order_update(Ctx&, const OrderSnapshot& order) {
    updates_.push_back(order);
  }
};

/** A working row with a stated reference, filled quantity and status. */
WorkingOrder<FakeBroker> update_row(
  const char* primary, const char* secondary, const char* filled, OrderStatus status = OrderStatus::PENDING
) {
  auto row = working();
  row.ref_ = OrderRef<FakeBroker>{primary, secondary};
  row.order_.order_id_ = primary;
  row.order_.execution_.filled_quantity_ = Decimal64::parse(filled);
  row.order_.status_ = status;
  return row;
}

} // namespace

TEST_CASE("a stop's trigger moved on its own is reported, and a disagreement about it is not") {
  // A stop's trigger can be amended at the same limit and quantity, through this library or any
  // other channel. A strategy holding the stop is owed that event, and two rows for one order that
  // disagree only about the trigger are a contradiction like any other.
  const auto stop_row = [](const char* trigger) {
    auto row = update_row("A1", "", "0");
    row.order_.type_ = OrderType::STOP_LIMIT;
    row.order_.trigger_price_ = Decimal64::parse(trigger);
    return row;
  };

  SECTION("a trigger-only change is an update, carrying the new trigger") {
    WorkingSession session;
    auto live_runner = live::bind_observer(session, WatchesOrders{});
    live::SessionSource<WorkingSession> source(session, {samsung()});
    poll_rows(source, live_runner, session, {stop_row("69500")});
    poll_rows(source, live_runner, session, {stop_row("69500")});
    REQUIRE(live_runner.strategy().updates_.size() == 1);
    poll_rows(source, live_runner, session, {stop_row("69800")});
    REQUIRE(live_runner.strategy().updates_.size() == 2);
    CHECK(live_runner.strategy().updates_[1].trigger_price_ == Decimal64::parse("69800"));
  }

  SECTION("two rows that differ only in their trigger are reported to nobody") {
    WorkingSession session;
    auto live_runner = live::bind_observer(session, WatchesOrders{});
    live::SessionSource<WorkingSession> source(session, {samsung()});
    poll_rows(source, live_runner, session, {stop_row("69500"), stop_row("69800")});
    CHECK(live_runner.strategy().updates_.empty());
  }
}

namespace {

/** Flattens on leaving the session; holds ten again if an update names the order "KEEP". */
struct FlattensOnPhase {
  template <class Ctx>
  void on_phase(Ctx& ctx, strategy::MarketPhase phase) {
    if (phase == strategy::MarketPhase::OPEN) {
      return;
    }
    strategy::TargetPosition flat;
    flat.instrument_ = samsung();
    flat.target_quantity_ = Decimal64::parse("0");
    ctx.submit(flat);
  }

  template <class Ctx>
  void on_order_update(Ctx& ctx, const OrderSnapshot& order) {
    if (order.order_id_ != "KEEP") {
      return;
    }
    strategy::TargetPosition hold;
    hold.instrument_ = samsung();
    hold.target_quantity_ = Decimal64::parse("10");
    ctx.submit(hold);
  }
};

std::chrono::system_clock::time_point live_hour(int hours) {
  return std::chrono::system_clock::time_point{} + std::chrono::hours(24 * 100 + hours);
}

/** Polls a working-order listing received at `hour`. */
template <typename Source, typename Runner, typename Session>
void poll_listing_at(
  Source& source, Runner& bound, Session& session, std::vector<WorkingOrder<FakeBroker>> rows, int hour
) {
  WorkingOrders<FakeBroker> listing;
  listing.orders_ = std::move(rows);
  listing.received_at_ = live_hour(hour);
  session.set_working_orders(std::move(listing));
  REQUIRE(source.poll(runner::PollKind::WORKING_ORDERS, bound) == runner::PollOutcome::UPDATED);
}

/** Polls holdings of `held` received at `hour`. */
template <typename Source, typename Runner, typename Session>
void poll_holdings_at(Source& source, Runner& bound, Session& session, const char* held, int hour) {
  HoldingsSnapshot snapshot;
  HoldingPosition position;
  position.instrument_ = samsung();
  position.quantity_ = Decimal64::parse(held);
  snapshot.positions_.push_back(position);
  snapshot.received_at_ = live_hour(hour);
  state_sellable(snapshot);
  session.set_holdings(snapshot);
  REQUIRE(source.poll(runner::PollKind::HOLDINGS, bound) == runner::PollOutcome::UPDATED);
}

WorkingOrder<FakeBroker> resting_stop() {
  auto stop = update_row("STOP-1", "", "0");
  stop.order_.side_ = OrderSide::SELL;
  stop.order_.type_ = OrderType::STOP_LIMIT;
  stop.order_.quantity_ = Decimal64::parse("10");
  stop.order_.price_ = Decimal64::parse("69000");
  stop.order_.trigger_price_ = Decimal64::parse("69500");
  return stop;
}

/** Binds the strategy, holds ten behind a resting stop, and leaves the session. */
template <typename Bound, typename Session>
void leave_behind_a_stop(Bound& bound, Session& session, const WorkingOrder<FakeBroker>& stop = resting_stop()) {
  bound.context().set_instrument(samsung_reference());
  bound.context().set_last_price(samsung(), Decimal64::parse("70000"));
  auto portfolio = held_position<WithWorkingOrders>("10", nullptr);
  portfolio.working_.push_back(stop);
  bound.context().set_portfolio(portfolio);
  bound.feed(strategy::MarketPhase::POST_CLOSE);
  CHECK(session.canceled().size() == 1);
  CHECK(session.placed().empty());
  REQUIRE(bound.deferred_targets().size() == 1);
}

} // namespace

/** Scripts the broker's history to hold the stop's own row, in `status` with `filled` executed. */
void record_stop(WorkingSession& session, OrderStatus status, const char* filled) {
  OrderSnapshot row;
  row.order_id_ = "STOP-1";
  row.instrument_ = samsung();
  row.side_ = OrderSide::SELL;
  row.type_ = OrderType::STOP_LIMIT;
  row.status_ = status;
  row.quantity_ = Decimal64::parse("10");
  row.execution_.filled_quantity_ = Decimal64::parse(filled);
  OrderPage page;
  page.orders_.push_back(row);
  session.set_history(std::move(page));
}

TEST_CASE("a deferred flatten does not sell again after the stop filled", "[trigger]") {
  // Holdings still say ten -- stale, the broker's endpoints promise no consistency -- and the stop's own
  // record says it filled.
  WorkingSession session;
  auto bound = live::bind(session, FlattensOnPhase{}, {});
  live::SessionSource<WorkingSession> source(session, {samsung()});
  leave_behind_a_stop(bound, session);
  poll_holdings_at(source, bound, session, "10", 2);

  record_stop(session, OrderStatus::FILLED, "10");
  poll_listing_at(source, bound, session, {}, 1);
  CHECK(session.placed().empty());
  CHECK(bound.deferred_targets().empty());
  CHECK(bound.deferred_dropped_after_fill() == 1);
}

TEST_CASE("a runner that keeps no decision across sessions drops a flatten waiting on its stop", "[trigger]") {
  // Deferred after the close behind a stop's withdrawal; the next session begins before the withdrawal is
  // confirmed. The flatten is yesterday's decision and does not go out; the withdrawal stays accounted for.
  WorkingSession session;
  auto bound = live::bind(session, FlattensOnPhase{}, {});
  live::SessionSource<WorkingSession> source(session, {samsung()});
  bound.set_intraday_live(true);
  strategy::MarketSession now{strategy::MarketPhase::POST_CLOSE, date_from_epoch_days(100), false};
  bound.set_session_clock([&now]() {
    return now;
  });
  leave_behind_a_stop(bound, session);
  // The next session begins while the history is read: the read's release finds it and drops the flatten first.
  now = strategy::MarketSession{strategy::MarketPhase::OPEN, date_from_epoch_days(101), false};
  poll_holdings_at(source, bound, session, "10", 2);
  record_stop(session, OrderStatus::CANCELED, "0");
  poll_listing_at(source, bound, session, {}, 1);
  CHECK(bound.deferred_targets().empty());
  CHECK(session.placed().empty());
}

TEST_CASE("a deferred flatten is not released by another day's order under the stop's number", "[trigger]") {
  // The history reads from the day before. Yesterday's STOP-1, cancelled with nothing filled, came first and
  // released the flatten although today's STOP-1 filled: a second sale of the ten.
  WorkingSession session;
  auto bound = live::bind(session, FlattensOnPhase{}, {});
  live::SessionSource<WorkingSession> source(session, {samsung()});
  leave_behind_a_stop(bound, session);
  poll_holdings_at(source, bound, session, "10", 2);

  OrderSnapshot yesterday;
  yesterday.order_id_ = "STOP-1";
  yesterday.instrument_ = samsung();
  yesterday.side_ = OrderSide::SELL;
  yesterday.type_ = OrderType::STOP_LIMIT;
  yesterday.status_ = OrderStatus::CANCELED;
  yesterday.quantity_ = Decimal64::parse("10");
  auto today = yesterday;
  today.status_ = OrderStatus::FILLED;
  today.execution_.filled_quantity_ = Decimal64::parse("10");
  OrderPage page;
  page.orders_ = {yesterday, today};
  session.set_history(std::move(page));
  poll_listing_at(source, bound, session, {}, 1);
  CHECK(session.placed().empty());
  CHECK(bound.deferred_targets().size() == 1);
}

namespace {
/** A broker whose history takes a date range, as KIS's does; `WorkingSession`'s is read a day at a time. */
struct RangedWorkingOrders : strategy::NoCaps {
  static constexpr bool has_working_orders = true;
  static constexpr bool history_requires_range = true;
};

/** The stop's own history row, ordered at `at`. */
OrderSnapshot stop_row(OrderStatus status, const char* filled, std::chrono::system_clock::time_point at) {
  OrderSnapshot row;
  row.order_id_ = "STOP-1";
  row.instrument_ = samsung();
  row.side_ = OrderSide::SELL;
  row.type_ = OrderType::STOP_LIMIT;
  row.status_ = status;
  row.quantity_ = Decimal64::parse("10");
  row.execution_.filled_quantity_ = Decimal64::parse(filled);
  row.ordered_at_ = at;
  return row;
}

/**
 * A stop listed with its order time, and yesterday's order under the same number in the history, cancelled
 * with nothing filled. The flatten waits for today's row, whatever the decision clock says.
 */
template <typename Caps>
void a_dated_stop_is_decided_by_its_own_row() {
  FakeSession<Caps> session;
  auto bound = live::bind(session, FlattensOnPhase{}, {});
  live::SessionSource<FakeSession<Caps>> source(session, {samsung()});
  const auto placed_at = live_hour(0) - std::chrono::minutes(10);
  auto stop = resting_stop();
  stop.order_.ordered_at_ = placed_at;
  // The loop's clock half a day past the decision instant the flatten is deferred at.
  bound.set_observed_at(live_hour(12));
  leave_behind_a_stop(bound, session, stop);
  poll_holdings_at(source, bound, session, "10", 2);
  const auto yesterday = stop_row(OrderStatus::CANCELED, "0", placed_at - std::chrono::hours(24));

  // Today's row has not reached the history yet: yesterday's does not answer for it.
  OrderPage lagging;
  lagging.orders_ = {yesterday};
  session.set_history(std::move(lagging));
  poll_listing_at(source, bound, session, {}, 1);
  CHECK(session.placed().empty());
  REQUIRE(bound.deferred_targets().size() == 1);

  SECTION("today's stop filled: no second sale") {
    OrderPage page;
    page.orders_ = {yesterday, stop_row(OrderStatus::FILLED, "10", placed_at)};
    session.set_history(std::move(page));
    poll_listing_at(source, bound, session, {}, 2);
    CHECK(session.placed().empty());
    CHECK(bound.deferred_targets().empty());
    CHECK(bound.deferred_dropped_after_fill() == 1);
  }
  SECTION("today's stop cancelled with nothing filled: the flatten goes") {
    OrderPage page;
    page.orders_ = {yesterday, stop_row(OrderStatus::CANCELED, "0", placed_at)};
    session.set_history(std::move(page));
    poll_listing_at(source, bound, session, {}, 2);
    CHECK(session.placed().size() == 1);
    CHECK(bound.deferred_targets().empty());
  }
}
} // namespace

TEST_CASE("a deferred flatten is decided by its stop's own row, read a day at a time", "[trigger]") {
  a_dated_stop_is_decided_by_its_own_row<WithWorkingOrders>();
}

TEST_CASE("a deferred flatten is decided by its stop's own row, read over a range", "[trigger]") {
  a_dated_stop_is_decided_by_its_own_row<RangedWorkingOrders>();
}

TEST_CASE("a deferred flatten waits while the stop's record is not terminal, or cannot be read", "[trigger]") {
  WorkingSession session;
  auto bound = live::bind(session, FlattensOnPhase{}, {});
  live::SessionSource<WorkingSession> source(session, {samsung()});
  leave_behind_a_stop(bound, session);

  // History lags the listing: still open. Asked again on each working-order poll, and nothing sent.
  record_stop(session, OrderStatus::PENDING, "0");
  poll_listing_at(source, bound, session, {}, 1);
  CHECK(session.history_calls() >= 1);
  CHECK(session.placed().empty());
  REQUIRE(bound.deferred_targets().size() == 1);

  // The history read fails: reported like any poll failure, and the target still waits.
  session.fail_history_with(ErrorCategory::TRANSPORT);
  WorkingOrders<FakeBroker> listing;
  listing.received_at_ = live_hour(2);
  session.set_working_orders(listing);
  CHECK(source.poll(runner::PollKind::WORKING_ORDERS, bound) != runner::PollOutcome::UPDATED);
  CHECK(session.placed().empty());
  CHECK(bound.deferred_targets().size() == 1);
}

TEST_CASE("a deferred flatten behind a good-till-cancelled stop waits for a row that ends it", "[trigger]") {
  WorkingSession session;
  auto bound = live::bind(session, FlattensOnPhase{}, {});
  live::SessionSource<WorkingSession> source(session, {samsung()});
  auto stop = resting_stop();
  stop.order_.time_in_force_ = TimeInForce::GOOD_TILL_CANCELLED;
  leave_behind_a_stop(bound, session, stop);
  poll_holdings_at(source, bound, session, "10", 3);

  record_stop(session, OrderStatus::CANCEL_REJECTED, "0");
  poll_listing_at(source, bound, session, {}, 1);
  CHECK(session.placed().empty());
  REQUIRE(bound.deferred_targets().size() == 1);

  OrderPage conflicting;
  conflicting.orders_ = {
    stop_row(OrderStatus::CANCELED, "0", live_hour(0)), stop_row(OrderStatus::CANCEL_REJECTED, "0", live_hour(0))
  };
  session.set_history(std::move(conflicting));
  poll_listing_at(source, bound, session, {}, 2);
  CHECK(session.placed().empty());
  REQUIRE(bound.deferred_targets().size() == 1);

  record_stop(session, OrderStatus::CANCELED, "0");
  poll_listing_at(source, bound, session, {}, 3);
  CHECK(session.placed().size() == 1);
  CHECK(bound.deferred_targets().empty());
}

TEST_CASE("a row from another day under the same order number is a different order", "[recovery]") {
  // Kiwoom numbers orders per day, and a sweep
  // read one date at a time can see yesterday's order under today's number. Merged by the number alone,
  // today's row -- the journalled order, filled and gone from the working list -- was dropped, the
  // older row failed the time window, and recovery said `NOT_PLACED`.
  WorkingSession session;
  session.set_working_orders(WorkingOrders<FakeBroker>{});
  auto yesterday = listed_order("KRX-1");
  yesterday.ordered_at_ = journaled_at() - std::chrono::hours(20);
  yesterday.status_ = OrderStatus::FILLED;
  auto today = listed_order("KRX-1");
  today.status_ = OrderStatus::FILLED;
  const auto today_date = runner::date_of(journaled_at());
  session.history_by_query_ = [&](const OrderHistoryQuery& query) {
    OrderPage page;
    if (query.from_ && query.from_->day_ == today_date.day_) {
      page.orders_.push_back(today);
    } else {
      page.orders_.push_back(yesterday);
    }
    return page;
  };

  runner::MemoryJournal journal;
  journal.append(journaled_placement());
  auto live_runner = live::bind_observer(session, CountEvents{});
  live_runner.context().set_now(swept_at());
  live_runner.ledger().mark(samsung(), "an order request failed in transit");
  live::SessionSource<WorkingSession, runner::MemoryJournal> source(session, {samsung()});
  source.set_journal(journal);

  CHECK(source.read_order_list(live_runner) == runner::PollOutcome::UPDATED);
  REQUIRE_FALSE(source.last_reconcile().matches_.empty());
  CHECK(source.last_reconcile().matches_.front().verdict_ == runner::MatchVerdict::MATCHED);
  CHECK(source.last_reconcile().matches_.front().order_id_ == "KRX-1");

  // Yesterday's row with no readable time does not swallow today's either: the pages
  // are never merged against each other.
  yesterday.ordered_at_.reset();
  runner::MemoryJournal again;
  again.append(journaled_placement());
  auto second = live::bind_observer(session, CountEvents{});
  second.context().set_now(swept_at());
  second.ledger().mark(samsung(), "an order request failed in transit");
  live::SessionSource<WorkingSession, runner::MemoryJournal> other(session, {samsung()});
  other.set_journal(again);
  CHECK(other.read_order_list(second) == runner::PollOutcome::UPDATED);
  REQUIRE_FALSE(other.last_reconcile().matches_.empty());
  // Both rows are kept. The unstamped one cannot be ruled out by time, so the verdict is an ambiguity
  // an operator settles -- never `NOT_PLACED`, and never today's order silently attributed away.
  CHECK(other.last_reconcile().matches_.front().verdict_ == runner::MatchVerdict::AMBIGUOUS);

  // Against the working list: an exact copy of a resting row is one candidate; a terminal row under
  // the same number is kept.
  auto resting = listed_order("KRX-1");
  resting.status_ = OrderStatus::PENDING;
  std::vector<OrderSnapshot> candidates{resting};
  runner::merge_dated_history(candidates, {resting, yesterday});
  CHECK(candidates.size() == 2);
}

// ---------------------------------------------------------------------------
// The live program: examples/live_program.hpp, driven against the in-memory session.
//
// What `main` cannot be tested for, its wiring can: the order of journal, recovery, loop and report,
// and which exit each ending takes. No broker is involved, so what these cannot show is any real
// broker's behaviour.
// ---------------------------------------------------------------------------

namespace {

using ProgramSession = FakeSession<WithWorkingOrders>;

/** The instant every program test starts at: 2026-03-30 10:00 in Seoul, a Monday. */
std::chrono::system_clock::time_point program_start() {
  return std::chrono::system_clock::time_point{} + std::chrono::seconds(1774832400);
}

/** A file path that exists only for the duration of one test, removed on the way in and out. */
class TempPath {
public:
  explicit TempPath(std::string path) : path_(std::move(path)) {
    std::remove(path_.c_str());
  }
  ~TempPath() {
    std::remove(path_.c_str());
  }
  TempPath(const TempPath&) = delete;
  TempPath& operator=(const TempPath&) = delete;
  const std::string& str() const noexcept {
    return path_;
  }

private:
  std::string path_;
};

/** Returns whether `path` names a file that exists. */
bool file_exists(const std::string& path) {
  std::FILE* handle = std::fopen(path.c_str(), "rb");
  if (!handle) {
    return false;
  }
  std::fclose(handle);
  return true;
}

/** Writes `text` to `path`. */
void write_text(const std::string& path, const std::string& text) {
  std::FILE* handle = std::fopen(path.c_str(), "wb");
  REQUIRE(handle != nullptr);
  std::fwrite(text.data(), 1, text.size(), handle);
  std::fclose(handle);
}

/** Holds a fixed quantity of Samsung: states the same target on every bar of it. */
struct HoldsShares {
  /** The shares to hold. */
  Decimal64 quantity_;

  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    if (!(bar.instrument_ == samsung())) {
      return;
    }
    strategy::TargetPosition target;
    target.instrument_ = samsung();
    target.target_quantity_ = quantity_;
    target.tag_ = "buy-and-hold";
    ctx.submit(target);
  }
};

/** A strategy that wants one share, as the program's does. */
HoldsShares one_share() {
  return HoldsShares{Decimal64::parse("1")};
}

/**
 * A session that answers everything a trading run needs, stamped at `program_start()`.
 *
 * Holdings are empty but current, so the portfolio gate opens and the strategy wants its share. The
 * loop reads the account before the bars, so the bars read at start are the ones that trade.
 *
 * The fake never lists or holds an order it accepted, so a *later* bar would buy again against a
 * broker that forgot it; the bars here never change, which keeps that out of the fixture.
 */
void script_ready(ProgramSession& session) {
  session.set_reference(samsung_reference());
  session.set_bars(two_bars("70000", "71000"));
  HoldingsSnapshot holdings;
  holdings.received_at_ = program_start();
  session.set_holdings(holdings);
}

/**
 * Settings for a short run: every kind due each second, and no phase restriction.
 *
 * `permitted_phases_` is lifted because the phase is not what these tests are about, and the fake
 * publishes no calendar; the program itself keeps the default.
 */
live_program::Settings program_settings(const TempPath& journal, const TempPath& control) {
  live_program::Settings settings;
  settings.universe_ = {samsung()};
  settings.limits_.permitted_phases_ = std::nullopt;
  settings.limits_.max_position_quantity_ = Decimal64::parse("1");
  settings.schedule_.bars_ = std::chrono::seconds(1);
  settings.schedule_.holdings_ = std::chrono::seconds(1);
  settings.schedule_.working_orders_ = std::chrono::seconds(1);
  settings.schedule_.tick_ = std::chrono::seconds(1);
  settings.schedule_.calendar_.reset();
  settings.maximum_portfolio_age_ = std::chrono::minutes(1);
  settings.journal_path_ = journal.str();
  settings.journal_scope_ = "fake:demo:1";
  settings.control_file_ = control.str();
  settings.max_iterations_ = 3;
  return settings;
}

} // namespace

TEST_CASE("the live program reads reference data and bars from its market-data session", "[live][program]") {
  // The trading session has no reference data and no bars, as a KIS demo host has no reference data:
  // the run gets past both only by reading them from the second session, and still places through
  // the first.
  const TempPath journal("atl-test-program-market-data.jsonl");
  const TempPath control("atl-test-program-market-data.stop");
  ProgramSession session;
  HoldingsSnapshot holdings;
  holdings.received_at_ = program_start();
  session.set_holdings(holdings);
  BandSession market;
  market.set_reference(samsung_reference());
  market.set_bars(two_bars("70000", "71000"));
  runner::StopSource stop;
  std::ostringstream out;

  const auto exit = live_program::trade(
    session, market, one_share(), program_settings(journal, control), stop, out, runner::ManualClock{program_start()}
  );

  INFO(out.str());
  CHECK(exit == live_program::Exit::CLEAN);
  REQUIRE(session.placed().size() == 1);
  CHECK(market.placed().empty());
  CHECK(market.bar_calls() > 0);
  CHECK(session.bar_calls() == 0);
  CHECK(market.holdings_calls() == 0);

  // The one-session form is the same program with nothing read from elsewhere: no reference data,
  // so it stops before trading.
  const TempPath again("atl-test-program-market-data-own.jsonl");
  std::ostringstream own;
  const auto alone = live_program::trade(
    session, one_share(), program_settings(again, control), stop, own, runner::ManualClock{program_start()}
  );
  CHECK(alone == live_program::Exit::REFERENCE_UNREADABLE);
}

TEST_CASE("the live program withholds what a previous run left pending", "[live][program]") {
  const TempPath journal("atl-test-program-pending.jsonl");
  const TempPath control("atl-test-program-pending.stop");
  {
    // A predecessor that died between writing the line and hearing the answer. Stamped at the
    // program's own start, so the startup sweep's window is still open and cannot call it
    // `NOT_PLACED` from an empty listing.
    runner::FileJournal previous(journal.str(), "fake:demo:1");
    REQUIRE(previous.open());
    runner::JournalEntry entry;
    entry.id_ = "previous-1";
    entry.outcome_ = runner::JournalOutcome::PENDING;
    entry.recorded_at_ = program_start();
    entry.instrument_ = samsung();
    entry.side_ = OrderSide::BUY;
    entry.quantity_ = Decimal64::parse("1");
    entry.price_ = Decimal64::parse("70000");
    REQUIRE(previous.append(entry));
  }
  ProgramSession session;
  script_ready(session);
  runner::StopSource stop;
  std::ostringstream out;

  const auto exit = live_program::trade(
    session, one_share(), program_settings(journal, control), stop, out, runner::ManualClock{program_start()}
  );

  INFO(out.str());
  CHECK(exit == live_program::Exit::CLEAN);
  CHECK(out.str().find("recovery: NOT clean") != std::string::npos);
  CHECK(out.str().find("withheld until the broker's lists resolve it: 005930") != std::string::npos);
  // The share it might already have bought is not bought again.
  CHECK(session.placed().empty());
}

TEST_CASE("the live program refuses a journal that belongs to another account", "[live][program]") {
  const TempPath journal("atl-test-program-scope.jsonl");
  const TempPath control("atl-test-program-scope.stop");
  {
    runner::FileJournal other(journal.str(), "fake:live:2");
    REQUIRE(other.open());
  }
  ProgramSession session;
  script_ready(session);
  runner::StopSource stop;
  std::ostringstream out;

  const auto exit = live_program::trade(
    session, one_share(), program_settings(journal, control), stop, out, runner::ManualClock{program_start()}
  );

  INFO(out.str());
  CHECK(exit == live_program::Exit::JOURNAL_REFUSED);
  CHECK(out.str().find("journal refused") != std::string::npos);
  CHECK(session.placed().empty());
  CHECK(session.holdings_calls() == 0);
}

TEST_CASE("the live program's observer sends nothing and opens no journal", "[live][program]") {
  const TempPath journal("atl-test-program-observe.jsonl");
  const TempPath control("atl-test-program-observe.stop");
  ProgramSession session;
  script_ready(session);
  runner::StopSource stop;
  std::ostringstream out;

  const auto exit = live_program::observe(
    session, one_share(), program_settings(journal, control), stop, out, runner::ManualClock{program_start()}
  );

  INFO(out.str());
  CHECK(exit == live_program::Exit::CLEAN);
  CHECK(session.placed().empty());
  CHECK_FALSE(file_exists(journal.str()));
  CHECK(out.str().find("observing: nothing can be sent") != std::string::npos);
  // The observer's report does not claim a close it could not have made.
  CHECK(out.str().find("closing complete") == std::string::npos);
  CHECK(out.str().find("simulated") != std::string::npos);
}

TEST_CASE("the live program stops by its control file and reports the closing pass", "[live][program]") {
  const TempPath journal("atl-test-program-control.jsonl");
  const TempPath control("atl-test-program-control.stop");
  write_text(control.str(), "withdraw\n");
  ProgramSession session;
  script_ready(session);
  runner::StopSource stop;
  std::ostringstream out;

  const auto exit = live_program::trade(
    session, one_share(), program_settings(journal, control), stop, out, runner::ManualClock{program_start()}
  );

  INFO(out.str());
  CHECK(out.str().find("stopped by      : withdraw") != std::string::npos);
  // Written before the program started, so the stop is pending at its first iteration. It reads the
  // broker's order list first -- which it used to skip, so it could never be complete and the program
  // always exited `CLOSING_INCOMPLETE` -- finds nothing resting, and exits clean.
  CHECK(out.str().find("order list read : yes") != std::string::npos);
  CHECK(out.str().find("closing complete: yes") != std::string::npos);
  CHECK(exit == live_program::Exit::CLEAN);
  CHECK(session.placed().empty());
}

TEST_CASE("the live program exits as abandoned when polling keeps failing", "[live][program]") {
  const TempPath journal("atl-test-program-abandon.jsonl");
  const TempPath control("atl-test-program-abandon.stop");
  ProgramSession session;
  script_ready(session);
  session.fail_with(ErrorCategory::TRANSPORT);
  auto settings = program_settings(journal, control);
  settings.max_iterations_ = 200;
  runner::StopSource stop;
  std::ostringstream out;

  const auto exit =
    live_program::trade(session, one_share(), settings, stop, out, runner::ManualClock{program_start()});

  INFO(out.str());
  CHECK(exit == live_program::Exit::LOOP_ABANDONED);
  CHECK(out.str().find("ABANDONED") != std::string::npos);
  CHECK(session.placed().empty());
}

// ---------------------------------------------------------------------------
// `on_fill` on a live runner: reported, never refused.
// ---------------------------------------------------------------------------

namespace {

/** A strategy that sets its protection from `on_fill`: correct in a replay, inert live. */
struct StopsOnFill {
  std::size_t fills_{0};

  template <class Ctx>
  void on_bar(Ctx&, const strategy::BarEvent&) {}

  template <class Ctx>
  void on_fill(Ctx&, const strategy::Fill&) {
    ++fills_;
  }
};

/** The same strategy without the handler. */
struct NoFillHandler {
  template <class Ctx>
  void on_bar(Ctx&, const strategy::BarEvent&) {}
};

using OnFillSession = FakeSession<WithWorkingOrders>;
using OnFillLive = live::BoundRunner<StopsOnFill, OnFillSession>;
using OnFillObserver = live::ObservingRunner<StopsOnFill, OnFillSession>;
using OnFillJournaled = live::JournaledRunner<StopsOnFill, OnFillSession, runner::FileJournal>;
using NoHandlerLive = live::BoundRunner<NoFillHandler, OnFillSession>;

static_assert(OnFillLive::on_fill_never_fires, "a session-backed runner never fires on_fill");
static_assert(OnFillJournaled::on_fill_never_fires, "journaling does not change who receives fills");
static_assert(!OnFillObserver::on_fill_never_fires, "an observer sends nothing, so it stays silent");
static_assert(!NoHandlerLive::on_fill_never_fires, "no handler, nothing to report");
static_assert(!runner::DryRunner<StopsOnFill>::on_fill_never_fires, "a dry run sends nothing, so it stays silent");
static_assert(!backtest::Backtester<StopsOnFill>::Runner::on_fill_never_fires, "a replay fires on_fill itself");

} // namespace

TEST_CASE("the live program says on_fill never fires before it trades", "[live][on_fill][program]") {
  const TempPath journal("atl-test-program-on-fill.jsonl");
  const TempPath control("atl-test-program-on-fill.stop");
  ProgramSession session;
  script_ready(session);
  runner::StopSource stop;
  std::ostringstream out;

  live_program::trade(
    session, StopsOnFill{}, program_settings(journal, control), stop, out, runner::ManualClock{program_start()}
  );

  const auto text = out.str();
  const auto before = text.find("note: this strategy defines on_fill");
  const auto loop_starts = text.find("to stop:");
  REQUIRE(before != std::string::npos);
  REQUIRE(loop_starts != std::string::npos);
  CHECK(before < loop_starts);
  CHECK(text.find("strategy defines on_fill; it never fires on this runner") != std::string::npos);
}

// ---------------------------------------------------------------------------
// The order a loop reads the account in: the listing, then holdings, then anything that can send.
// ---------------------------------------------------------------------------

namespace {

/** Restates a ten-share target whenever the broker reports a change to one of its orders. */
struct RestatesTenOnUpdate {
  template <class Ctx>
  void on_order_update(Ctx& ctx, const OrderSnapshot&) {
    strategy::TargetPosition ten;
    ten.instrument_ = samsung();
    ten.target_quantity_ = Decimal64::parse("10");
    ctx.submit(ten);
  }
};

/** Answers an order update with a fixed order rather than a target. */
struct BuysOneOnUpdate {
  template <class Ctx>
  void on_order_update(Ctx& ctx, const OrderSnapshot&) {
    ctx.submit(
      strategy::OrderIntent::market(samsung(), OrderSide::BUY, strategy::SizeSpec::quantity(Decimal64::parse("1")))
    );
  }
};

/** Binds `strategy` with no phase restriction and a reference and price for Samsung. */
template <typename Strategy>
auto bind_for_poll_order(WorkingSession& session, Strategy strategy_instance) {
  strategy::RiskLimits any_phase;
  any_phase.permitted_phases_ = std::nullopt;
  auto bound = live::bind(session, std::move(strategy_instance), any_phase);
  bound.context().set_instrument(samsung_reference());
  bound.context().set_last_price(samsung(), Decimal64::parse("70000"));
  return bound;
}

} // namespace

TEST_CASE("an order intent stated against a superseded account is withheld and not replayed", "[live][poll-order]") {
  WorkingSession session;
  auto bound = bind_for_poll_order(session, BuysOneOnUpdate{});
  live::SessionSource<WorkingSession> source(session, {samsung()});
  poll_listing_at(source, bound, session, {update_row("B-1", "", "0")}, 0);
  poll_holdings_at(source, bound, session, "0", 1);
  const auto withheld_before = bound.plans_withheld();

  poll_listing_at(source, bound, session, {update_row("B-1", "", "5")}, 2);

  CHECK(session.placed().empty());
  CHECK(bound.plans_withheld() == withheld_before + 1);
  // A fixed quantity decided against the wrong picture is not replayed later.
  CHECK(bound.targets_retained() == 0);
  poll_holdings_at(source, bound, session, "5", 3);
  bound.retry_retained_targets();
  CHECK(session.placed().empty());
}

namespace {

/** Changes the listing after the startup read, so the first scheduled listing carries an update. */
class ListingMovesAfterStartup {
public:
  static constexpr bool provides_working_orders = true;
  static constexpr bool reports_buying_power = WorkingSession::Caps::has_buying_power;

  explicit ListingMovesAfterStartup(WorkingSession& session) : inner_(session, {samsung()}), session_(&session) {}

  template <typename Runner>
  runner::PollOutcome poll(runner::PollKind kind, Runner& runner_instance) {
    return inner_.poll(kind, runner_instance);
  }

  template <typename Runner>
  runner::PollOutcome read_order_list(Runner& runner_instance) {
    const auto outcome = inner_.read_order_list(runner_instance);
    // Five of the resting ten fill between the startup read and the first scheduled listing.
    WorkingOrders<FakeBroker> moved;
    moved.orders_.push_back(update_row("B-1", "", "5"));
    moved.received_at_ = live_hour(1);
    session_->set_working_orders(moved);
    return outcome;
  }

private:
  live::SessionSource<WorkingSession> inner_;
  WorkingSession* session_;
};

} // namespace

TEST_CASE(
  "an update's target withheld for an unread account at startup is planned after holdings", "[live][poll-order]"
) {
  // The first scheduled listing runs before the first holdings read, so a target stated from its update
  // meets an account never read. It is retained and planned after the iteration's polls -- here against
  // holdings that (by this fake's script) show nothing held, so five of the ten are still wanted.
  WorkingSession session;
  WorkingOrders<FakeBroker> startup;
  startup.orders_.push_back(update_row("B-1", "", "0"));
  startup.received_at_ = live_hour(0);
  session.set_working_orders(startup);
  HoldingsSnapshot flat;
  flat.received_at_ = live_hour(2);
  session.set_holdings(flat);
  auto bound = bind_for_poll_order(session, RestatesTenOnUpdate{});
  ListingMovesAfterStartup source(session);
  runner::PollSchedule schedule;
  schedule.holdings_ = std::chrono::seconds(1);
  schedule.working_orders_ = std::chrono::seconds(1);
  schedule.tick_ = std::chrono::seconds(1);
  schedule.calendar_.reset();
  runner::PollingLoop<decltype(bound), ListingMovesAfterStartup, runner::ManualClock> loop(
    bound, source, schedule, runner::ManualClock{live_hour(2)}
  );
  loop.allow_unbounded_portfolio_age();
  runner::StopSource stop;

  const auto report = loop.run(stop, 1);

  CHECK(report.plans_withheld_ >= 1);
  CHECK(bound.targets_retained() == 0);
  REQUIRE(session.placed().size() == 1);
  CHECK(session.placed().front().quantity_ == Decimal64::parse("5"));
}

TEST_CASE("nothing stated under an operator's halt is retained", "[live][poll-order]") {
  WorkingSession session;
  auto bound = bind_for_poll_order(session, RestatesTenOnUpdate{});
  live::SessionSource<WorkingSession> source(session, {samsung()});
  poll_listing_at(source, bound, session, {update_row("B-1", "", "0")}, 0);
  poll_holdings_at(source, bound, session, "0", 1);
  bound.guard().halt(strategy::HaltReason::OPERATOR);

  poll_listing_at(source, bound, session, {update_row("B-1", "", "5")}, 2);
  CHECK(bound.targets_retained() == 0);

  bound.guard().resume(strategy::HaltReason::OPERATOR);
  poll_holdings_at(source, bound, session, "0", 3);
  bound.retry_retained_targets();
  CHECK(session.placed().empty());
}

namespace {

/** Wants half the account in Samsung, which a live runner, holding no portfolio value, cannot size. */
struct WantsHalf {
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    ctx.submit(
      strategy::OrderIntent::market(
        bar.instrument_, OrderSide::BUY, strategy::SizeSpec::target_weight(Decimal64::parse("0.5"))
      )
    );
  }
};

} // namespace

TEST_CASE("a live run's report says why reconciliation could not build an instruction") {
  // A weight-sized strategy through `live_program` once reported "not buildable: 80" and nothing else,
  // because the source discards each pass's report and its reasons with it. The run now carries the
  // last one, as it carries the broker's last refusal.
  using LoopRunner = runner::Runner<WantsHalf, WithKey, FakeBroker, live::SessionExecutor<FakeSession<WithKey>>>;
  FakeSession<WithKey> session;
  session.set_bars(two_bars("70000", "71000"));
  strategy::RiskLimits any_phase;
  any_phase.permitted_phases_ = std::nullopt;
  LoopRunner live_runner(WantsHalf{}, any_phase, 512, live::SessionExecutor<FakeSession<WithKey>>(session));
  live_runner.context().set_instrument(samsung_reference());
  live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));
  live_runner.context().set_portfolio(held_position<WithKey>("0", nullptr));

  live::SessionSource<FakeSession<WithKey>> source(session, {samsung()});
  runner::PollSchedule schedule;
  schedule.bars_ = std::chrono::seconds(1);
  schedule.tick_ = std::chrono::seconds(1);
  schedule.calendar_.reset();
  runner::PollingLoop<LoopRunner, live::SessionSource<FakeSession<WithKey>>, runner::ManualClock> loop(
    live_runner, source, schedule, runner::ManualClock{}
  );
  loop.allow_unbounded_portfolio_age();
  loop.allow_absent_portfolio();
  runner::StopSource stop;

  const auto report = loop.run(stop, 1);

  CHECK(report.orders_unbuildable_ == 1);
  REQUIRE(report.last_unbuildable_.has_value());
  CHECK(report.last_unbuildable_->reason_ == strategy::RejectReason::NO_PORTFOLIO_VALUE);
  CHECK(report.last_unbuildable_->instrument_ == samsung());
  CHECK(session.placed().empty());

  // A run that refuses nothing reports nothing, although the runner still holds the record.
  session.set_bars({});
  const auto quiet = loop.run(stop, 1);
  CHECK(quiet.orders_unbuildable_ == 0);
  CHECK_FALSE(quiet.last_unbuildable_.has_value());
  CHECK(live_runner.last_unbuildable().has_value());
}

namespace {

/** A broker that reports no buying power, as Alpaca's adapter does. */
struct WithoutBuyingPower : strategy::NoCaps {
  static constexpr bool has_client_order_id = true;
};

/** Wraps a `SessionSource` by composition and does not forward `reports_buying_power`. */
template <typename Session>
class ForgetsBuyingPower {
public:
  ForgetsBuyingPower(Session& session, std::vector<InstrumentId> universe) : inner_(session, std::move(universe)) {}

  template <typename Runner>
  runner::PollOutcome poll(runner::PollKind kind, Runner& runner_instance) {
    return inner_.poll(kind, runner_instance);
  }

  template <typename Runner>
  runner::PollOutcome read_order_list(Runner& runner_instance) {
    return inner_.read_order_list(runner_instance);
  }

private:
  live::SessionSource<Session> inner_;
};

/** A runner that sends to the fake broker. */
template <typename Caps>
using BrokerRunner = runner::Runner<LimitBuy, Caps, FakeBroker, live::SessionExecutor<FakeSession<Caps>>>;
/** A runner that records what it would send. */
template <typename Caps>
using RecordingRunner = runner::Runner<LimitBuy, Caps, FakeBroker, runner::RecordingExecutor<FakeBroker>>;

/** Any phase and Samsung only; with a budget, one in `currency` with no fees. */
strategy::RiskLimits budget_limits(bool budgeted, const char* budget = "1000000", const char* currency = "KRW") {
  strategy::RiskLimits limits;
  limits.permitted_phases_ = std::nullopt;
  limits.permitted_universe_ = std::vector<InstrumentId>{samsung()};
  if (budgeted) {
    limits.run_budget_ = Money{Decimal64::parse(budget), Currency{currency}};
    limits.run_fees_ = strategy::RunFees{};
  }
  return limits;
}

/** Runs a loop over `Source` for one iteration and returns its report. */
template <typename Source, typename Caps, typename LoopRunner>
runner::LoopReport budget_loop(FakeSession<Caps>& session, LoopRunner& live_runner) {
  session.set_bars(two_bars("70000", "71000"));
  live_runner.context().set_instrument(samsung_reference());
  live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));
  live_runner.context().set_portfolio(held_position<Caps>("0", nullptr));
  Source source(session, {samsung()});
  runner::PollSchedule schedule;
  schedule.bars_ = std::chrono::seconds(1);
  schedule.tick_ = std::chrono::seconds(1);
  schedule.calendar_.reset();
  runner::PollingLoop<LoopRunner, Source, runner::ManualClock> loop(
    live_runner, source, schedule, runner::ManualClock{}
  );
  loop.allow_unbounded_portfolio_age();
  runner::StopSource stop;
  return loop.run(stop, 1);
}

bool notes_name(const runner::LoopReport& report, const char* name) {
  for (const auto& note : report.notes_) {
    if (note.find(name) != std::string::npos) {
      return true;
    }
  }
  return false;
}

/** A source over a broker that reports no buying power, whose order-list read can feed a bar, as a source may. */
template <typename R>
struct FeedsWithoutBuyingPower : runner::ManualSource<R> {
  static constexpr bool reports_buying_power = false;
  bool feeds_on_read_{false};
  runner::PollOutcome read_order_list(R& runner_instance) {
    if (feeds_on_read_) {
      runner_instance.feed(bar_at(10, "70000"));
    }
    return runner::ManualSource<R>::read_order_list(runner_instance);
  }
};

/** A recording runner holding ten sellable Samsung, under `limits`, and a loop over `source` for it. */
template <typename Caps>
struct HeldTen {
  RecordingRunner<Caps> runner_instance;
  FeedsWithoutBuyingPower<RecordingRunner<Caps>> source;
  runner::PollingLoop<RecordingRunner<Caps>, FeedsWithoutBuyingPower<RecordingRunner<Caps>>, runner::ManualClock> loop;

  explicit HeldTen(strategy::RiskLimits limits)
  : runner_instance(LimitBuy{}, std::move(limits)),
    loop(
      runner_instance, source, schedule(),
      runner::ManualClock{std::chrono::system_clock::time_point{} + std::chrono::hours(500020)}
    ) {
    runner_instance.context().set_instrument(samsung_reference());
    runner_instance.context().set_last_price(samsung(), Decimal64::parse("70000"));
    runner_instance.context().set_portfolio(held_position<Caps>("10", "10"));
    loop.allow_unbounded_portfolio_age();
  }

  static runner::PollSchedule schedule() {
    runner::PollSchedule every;
    every.tick_ = std::chrono::seconds(1);
    every.calendar_.reset();
    return every;
  }
};

} // namespace

TEST_CASE("a broker that reports no buying power holds a run without a budget and runs one with it") {
  // Nothing else bounds a buy there, so the loop fails closed until the operator states a budget.
  static_assert(!live::SessionSource<FakeSession<WithoutBuyingPower>>::reports_buying_power);
  using Bare = live::SessionSource<FakeSession<WithoutBuyingPower>>;

  SECTION("without a budget, nothing is placed and the note names the budget") {
    FakeSession<WithoutBuyingPower> session;
    BrokerRunner<WithoutBuyingPower> live_runner(
      LimitBuy{}, budget_limits(false), 512, live::SessionExecutor<FakeSession<WithoutBuyingPower>>(session)
    );
    const auto report = budget_loop<Bare>(session, live_runner);
    CHECK(report.final_gate_ == std::optional<strategy::HaltReason>(strategy::HaltReason::BUYING_POWER_UNREAD));
    CHECK(session.placed().empty());
    CHECK(notes_name(report, "run_budget_"));
  }

  SECTION("a source that does not declare it holds the same way, and the note names the declaration") {
    // Over a broker that does report buying power: the wrapper's silence is what holds it.
    FakeSession<WithKey> session;
    BrokerRunner<WithKey> live_runner(
      LimitBuy{}, budget_limits(false), 512, live::SessionExecutor<FakeSession<WithKey>>(session)
    );
    const auto report = budget_loop<ForgetsBuyingPower<FakeSession<WithKey>>>(session, live_runner);
    CHECK(report.final_gate_ == std::optional<strategy::HaltReason>(strategy::HaltReason::BUYING_POWER_UNREAD));
    CHECK(session.placed().empty());
    CHECK(notes_name(report, "reports_buying_power"));
  }

  SECTION("a runner that sends to a broker does not take a budget") {
    FakeSession<WithoutBuyingPower> session;
    using Live = BrokerRunner<WithoutBuyingPower>;
    CHECK_THROWS_AS(
      Live(LimitBuy{}, budget_limits(true), 512, live::SessionExecutor<FakeSession<WithoutBuyingPower>>(session)),
      std::invalid_argument
    );
  }

  SECTION("a dry run with a budget passes the gate and places, unless the buying-power check is on") {
    FakeSession<WithoutBuyingPower> session;
    RecordingRunner<WithoutBuyingPower> dry(LimitBuy{}, budget_limits(true));
    const auto report = budget_loop<Bare>(session, dry);
    CHECK_FALSE(report.final_gate_);
    CHECK(dry.executor().placed().size() == 1);
    CHECK(report.orders_guard_refused_ == 0);

    auto checked = budget_limits(true);
    checked.enforce_buying_power_ = true;
    FakeSession<WithoutBuyingPower> other;
    RecordingRunner<WithoutBuyingPower> held(LimitBuy{}, checked);
    const auto refused = budget_loop<Bare>(other, held);
    CHECK(refused.final_gate_ == std::optional<strategy::HaltReason>(strategy::HaltReason::BUYING_POWER_UNREAD));
    CHECK(held.executor().placed().empty());
    CHECK(notes_name(refused, "enforce_buying_power_"));
  }

  SECTION("a dry run in dollars counts the buy it placed on the pass before") {
    // Room for one buy at 80,000: the second pass sees the first's reserved row and is refused.
    runner::DryRunner<LimitBuy> dry(LimitBuy{}, budget_limits(true, "100000", "USD"));
    auto reference = samsung_reference();
    reference.currency_ = Currency{"USD"};
    dry.context().set_instrument(reference);
    REQUIRE(dry.feed(bar_at(1, "70000")).would_place_.size() == 1);
    // A working-order listing replaces the rows, and cannot carry a dry run's order: the run keeps it itself.
    dry.context().set_portfolio(strategy::Portfolio<runner::DryTag>{});
    const auto second = dry.feed(bar_at(2, "70000"));
    CHECK(second.would_place_.empty());
    REQUIRE(second.refused_.size() == 1);
    CHECK(second.refused_.front().reason_ == strategy::GuardReason::RUN_BUDGET_EXCEEDED);
    CHECK(second.refused_.front().limit_ == std::optional<Decimal64>(Decimal64::parse("20000")));
  }

  SECTION("an order-list read that feeds, and a flatten pending or later, place nothing") {
    // No budget, or a budget with the buying-power check on: held before any call into the source, and through
    // a stop's closing pass.
    auto checked = budget_limits(true);
    checked.enforce_buying_power_ = true;
    for (const auto& limits : {budget_limits(false), checked}) {
      CAPTURE(limits.run_budget_.has_value());
      {
        HeldTen<WithoutBuyingPower> rig(limits);
        rig.source.feeds_on_read_ = true;
        runner::StopSource stop;
        const auto report = rig.loop.run(stop, 1);
        CHECK(report.final_gate_ == std::optional<strategy::HaltReason>(strategy::HaltReason::BUYING_POWER_UNREAD));
        CHECK(rig.runner_instance.executor().placed().empty());
      }
      for (const bool pending : {true, false}) {
        CAPTURE(pending);
        HeldTen<WithoutBuyingPower> rig(limits);
        runner::StopSource stop;
        if (!pending) {
          REQUIRE(rig.loop.run(stop, 1).final_gate_);
        }
        stop.request(runner::StopIntent::FLATTEN);
        const auto report = rig.loop.run(stop, 1);
        CHECK(rig.runner_instance.executor().placed().empty());
        CHECK(report.closing_refused_ == 1);
        CHECK_FALSE(report.closing_complete());
      }
    }
  }
}

namespace {

/** Buys one Samsung and one Hynix at 80,000 on every bar. */
struct BuysTwo {
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent&) {
    for (const auto& id : {samsung(), InstrumentId{Country::KR, Venue::COMBINED, "000660"}}) {
      const auto limit = strategy::Price::checked(Decimal64::parse("80000"), krx::equity_price_rule());
      ctx.submit(
        strategy::OrderIntent::limit(id, OrderSide::BUY, strategy::SizeSpec::quantity(Decimal64::parse("1")), *limit)
      );
    }
  }
};

/** Reaches no broker, and answers its first placement with an unknown outcome. */
struct UnknownFirst {
  static constexpr bool reaches_a_broker = false;
  std::size_t placed_{0};
  runner::SendOutcome place(const strategy::PlannedOrder&) {
    return ++placed_ == 1 ? runner::SendOutcome::INDETERMINATE : runner::SendOutcome::ACCEPTED;
  }
  runner::SendOutcome cancel(const WorkingOrder<runner::DryTag>&) {
    return runner::SendOutcome::ACCEPTED;
  }
};

} // namespace

TEST_CASE("an unknown outcome refuses every budgeted buy until it is resolved") {
  // Two of the 80,000 buys: the unknown one and exactly one more.
  auto limits = budget_limits(true, "160000");
  limits.permitted_universe_.reset();
  runner::Runner<BuysTwo, strategy::NoCaps, runner::DryTag, UnknownFirst> dry(BuysTwo{}, limits);
  dry.context().set_instrument(samsung_reference());
  auto hynix = samsung_reference();
  hynix.id_ = InstrumentId{Country::KR, Venue::COMBINED, "000660"};
  dry.context().set_instrument(hynix);
  // In the same pass: Samsung's send is unknown, so Hynix's buy, which the cash covers, is refused.
  const auto first = dry.feed(bar_at(1, "70000"));
  CHECK(first.indeterminate_.size() == 1);
  REQUIRE(first.refused_.size() == 1);
  CHECK(first.refused_.front().reason_ == strategy::GuardReason::RUN_LEDGER_UNSETTLED);
  // And on the next pass, while the ledger withholds Samsung.
  const auto second = dry.feed(bar_at(2, "70000"));
  CHECK(second.would_place_.empty());
  REQUIRE(second.refused_.size() == 1);
  CHECK(second.refused_.front().reason_ == strategy::GuardReason::RUN_LEDGER_UNSETTLED);
  // Resolved: the unknown buy still holds its 80,000, so one of the two buys fits and the other is refused.
  dry.ledger().resolve_after_reading_orders(samsung());
  const auto third = dry.feed(bar_at(3, "70000"));
  CHECK(third.would_place_.size() == 1);
  REQUIRE(third.refused_.size() == 1);
  CHECK(third.refused_.front().reason_ == strategy::GuardReason::RUN_BUDGET_EXCEEDED);
}

TEST_CASE("a file journal reads back a resolution a startup sweep wrote", "[recovery][file]") {
  // Through the reader that failed: a `RESOLVED` line stamped at the epoch was damage to
  // `FileJournal`, so the next open counted it as a line this library did not write and recovery halted.
  const TempPath path("atl-test-startup-sweep.jsonl");
  const auto sent = std::chrono::system_clock::now() - std::chrono::minutes(5);
  {
    runner::FileJournal previous(path.str(), "fake:demo:1");
    REQUIRE(previous.open());
    auto entry = journaled_placement();
    entry.recorded_at_ = sent;
    REQUIRE(previous.append(entry));
  }

  WorkingSession session;
  WorkingOrders<FakeBroker> orders;
  auto listed = working();
  listed.order_ = listed_order("KRX-1");
  listed.order_.ordered_at_ = sent;
  orders.orders_.push_back(listed);
  session.set_working_orders(orders);

  {
    runner::FileJournal journal(path.str(), "fake:demo:1");
    REQUIRE(journal.open());
    auto live_runner = live::bind_observer(session, CountEvents{});
    const auto recovery = runner::recover_runner(live_runner, journal);
    REQUIRE_FALSE(recovery.clean());
    live_runner.set_observed_at(std::chrono::system_clock::now());
    live::SessionSource<WorkingSession, runner::FileJournal> source(session, {samsung()});
    source.set_journal(journal);
    CHECK(source.read_order_list(live_runner) == runner::PollOutcome::UPDATED);
    CHECK_FALSE(live_runner.ledger().requires_reconcile(samsung()));
  }

  // The next start: every line readable, nothing owed.
  runner::FileJournal next(path.str(), "fake:demo:1");
  REQUIRE(next.open());
  const auto replay = next.replay();
  CHECK(replay.unreadable_lines_ == 0);
  CHECK(runner::unresolved_instructions(replay).empty());
  auto restarted = live::bind_observer(session, CountEvents{});
  CHECK(runner::recover_runner(restarted, next).clean());
}

// ---------------------------------------------------------------------------
// A history page that says there is more is never read as the whole history
// ---------------------------------------------------------------------------

namespace {

/** A broker with a working-order listing whose history pages through a cursor. */
struct WorkingWithCursor : strategy::NoCaps {
  static constexpr bool has_working_orders = true;
  static constexpr bool has_history_cursor = true;
};

/** A broker with no working-order listing whose history pages through a cursor. */
struct HistoryWithCursor : strategy::NoCaps {
  static constexpr bool has_working_orders = false;
  static constexpr bool has_history_cursor = true;
};

/** `page` saying there is another page after it. */
OrderPage saying_more(OrderPage page, const char* cursor = "more") {
  page.next_cursor_ = std::string(cursor);
  return page;
}

/** A journaled cancellation of `order_id`, unanswered. */
runner::JournalEntry journaled_cancellation(const char* order_id) {
  auto entry = journaled_placement();
  entry.action_ = runner::JournalAction::CANCEL;
  entry.order_id_ = order_id;
  return entry;
}

} // namespace

TEST_CASE("a history page saying more, from a broker with no cursor, concludes nothing", "[history]") {
  // Page one does not hold the journaled order and says there is another page this adapter cannot ask
  // for. Read as the whole history, the absence would conclude the order was never placed and clear its
  // hold -- for an order that may be on page two.
  WorkingSession session;
  session.set_working_orders(WorkingOrders<FakeBroker>{});
  session.set_history(saying_more(OrderPage{}));

  runner::MemoryJournal journal;
  journal.append(journaled_placement());
  auto live_runner = live::bind_observer(session, CountEvents{});
  live_runner.context().set_now(swept_at());
  live_runner.ledger().mark(samsung(), "an order request failed in transit");
  live::SessionSource<WorkingSession, runner::MemoryJournal> source(session, {samsung()});
  source.set_journal(journal);

  // The listing itself arrived, so the poll reports it; the history read failed and decided nothing.
  CHECK(source.poll(runner::PollKind::WORKING_ORDERS, live_runner) == runner::PollOutcome::UPDATED);
  REQUIRE(source.last_reconcile().matches_.size() == 1);
  CHECK(source.last_reconcile().matches_.front().verdict_ == runner::MatchVerdict::UNDECIDED);
  CHECK(source.last_reconcile().recorded_ == 0);
  CHECK(live_runner.ledger().requires_reconcile(samsung()));
  REQUIRE(source.last_error());
  CHECK(source.last_error()->broker_code_ == "history_not_continued");
  CHECK(source.last_error()->category_ == ErrorCategory::PROTOCOL);
}

TEST_CASE("a page that says no more, or says nothing, is the whole history", "[history]") {
  for (const char* cursor : {"", "absent"}) {
    WorkingSession session;
    session.set_working_orders(WorkingOrders<FakeBroker>{});
    OrderPage page;
    if (std::string(cursor) != "absent") {
      page.next_cursor_ = std::string(cursor);
    }
    session.set_history(page);

    runner::MemoryJournal journal;
    journal.append(journaled_placement());
    auto live_runner = live::bind_observer(session, CountEvents{});
    live_runner.context().set_now(swept_at());
    live_runner.ledger().mark(samsung(), "an order request failed in transit");
    live::SessionSource<WorkingSession, runner::MemoryJournal> source(session, {samsung()});
    source.set_journal(journal);

    source.poll(runner::PollKind::WORKING_ORDERS, live_runner);
    CHECK(source.last_reconcile().matches_.front().verdict_ == runner::MatchVerdict::NOT_PLACED);
    CHECK_FALSE(live_runner.ledger().requires_reconcile(samsung()));
  }
}

TEST_CASE("the startup read refuses a page saying more from a broker with no cursor", "[history]") {
  // No working-order listing, so the gate reads history. A page saying more, with no way to ask for it,
  // is not the broker's record; the gate stays unread.
  HistorySession session;
  session.set_history(saying_more(OrderPage{}));
  auto live_runner = live::bind_observer(session, CountEvents{});
  live::SessionSource<HistorySession> source(session, {samsung()});

  CHECK(source.read_order_list(live_runner) == runner::PollOutcome::FAILED);
  REQUIRE(source.last_error());
  CHECK(source.last_error()->broker_code_ == "history_not_continued");
}

struct RangedHistoryNoListing : strategy::NoCaps {
  static constexpr bool has_working_orders = false;
  static constexpr bool history_requires_range = true;
};

struct DatedHistoryNoListing : strategy::NoCaps {
  static constexpr bool has_working_orders = false;
  static constexpr bool history_requires_range = false;
};

/** A placement owed beside a torn line that named nothing; returns the history inquiries the sweep made. */
template <typename Caps>
std::vector<OrderHistoryQuery> history_beside_a_nameless_tail() {
  FakeSession<Caps> session;
  session.history_by_query_ = [](const OrderHistoryQuery&) {
    return OrderPage{};
  };
  runner::MemoryJournal journal;
  journal.append(journaled_placement());
  // What a reader's replay holds for a torn tail that named no instrument: no time, so the epoch.
  journal.append(runner::unattributable_journal_entry(R"({"id":"run-2","ac)"));
  auto live_runner = live::bind_observer(session, CountEvents{});
  live_runner.context().set_now(swept_at());
  live_runner.ledger().mark(samsung(), "an order request failed in transit");
  live::SessionSource<FakeSession<Caps>, runner::MemoryJournal> source(session, {samsung()});
  source.set_journal(journal);
  source.read_order_list(live_runner);
  return session.history_queries();
}

TEST_CASE("an operator-only instruction sets no bound on the history a sweep reads", "[history]") {
  // Counted, the nameless entry's epoch would start the inquiry on 1969-12-31, not the day before the
  // placement: decades of history in one range, or a date read for every day between.
  for (
    const auto& queries :
    {history_beside_a_nameless_tail<RangedHistoryNoListing>(), history_beside_a_nameless_tail<DatedHistoryNoListing>()}
  ) {
    // The startup read states no date; the sweep's own inquiries do.
    // No earlier than the day before the placement was journaled (100 days after the epoch).
    const auto floor = runner::date_of(journaled_at() - std::chrono::hours(24));
    std::size_t dated = 0;
    for (const auto& query : queries) {
      if (query.from_) {
        ++dated;
        CHECK(
          std::tie(query.from_->year_, query.from_->month_, query.from_->day_) >=
          std::tie(floor.year_, floor.month_, floor.day_)
        );
      }
    }
    CHECK(dated > 0);
    CHECK(dated < 10);
  }
}

namespace {
/** A broker whose history inquiry needs a symbol and takes no range, as Binance's does. */
struct HistoryBySymbol : strategy::NoCaps {
  static constexpr bool has_working_orders = true;
  static constexpr bool history_requires_symbol = true;
};
} // namespace

TEST_CASE("a sweep asks the history once per symbol for each UTC day", "[history]") {
  FakeSession<HistoryBySymbol> session;
  runner::MemoryJournal journal;
  journal.append(journaled_placement("run-1"));
  auto second = journaled_placement("run-2");
  second.instrument_ = hynix();
  journal.append(second);
  auto live_runner = live::bind_observer(session, CountEvents{});
  live_runner.context().set_now(swept_at());
  live_runner.ledger().mark(samsung(), "an order request failed in transit");
  live_runner.ledger().mark(hynix(), "an order request failed in transit");
  live::SessionSource<FakeSession<HistoryBySymbol>, runner::MemoryJournal> source(session, {samsung(), hynix()});
  source.set_journal(journal);
  source.read_order_list(live_runner);

  std::set<std::tuple<std::string, int, unsigned, unsigned>> asked;
  std::map<std::string, std::size_t> per_symbol;
  for (const auto& query : session.history_queries()) {
    REQUIRE(query.symbol_);
    REQUIRE(query.from_);
    REQUIRE(query.to_);
    CHECK(
      std::tie(query.from_->year_, query.from_->month_, query.from_->day_) ==
      std::tie(query.to_->year_, query.to_->month_, query.to_->day_)
    );
    CHECK(asked.emplace(*query.symbol_, query.from_->year_, query.from_->month_, query.from_->day_).second);
    ++per_symbol[*query.symbol_];
  }
  REQUIRE(per_symbol.size() == 2);
  CHECK(per_symbol[samsung().symbol_] > 0);
  CHECK(per_symbol[samsung().symbol_] == per_symbol[hynix().symbol_]);
}

TEST_CASE("the startup read follows a declared cursor", "[history]") {
  // The order a journaled cancellation names is on page two. Read as one page, the cancellation is
  // matched against a history that does not hold it.
  FakeSession<HistoryWithCursor> session;
  session.history_by_query_ = [](const OrderHistoryQuery& query) {
    OrderPage page;
    if (!query.cursor_) {
      return saying_more(page, "p2");
    }
    page.orders_.push_back(listed_order("KRX-1"));
    return page;
  };
  runner::MemoryJournal journal;
  journal.append(journaled_cancellation("KRX-1"));
  auto live_runner = live::bind_observer(session, CountEvents{});
  live_runner.context().set_now(swept_at());
  live_runner.ledger().mark(samsung(), "a cancellation request failed in transit");
  live::SessionSource<FakeSession<HistoryWithCursor>, runner::MemoryJournal> source(session, {samsung()});
  source.set_journal(journal);

  CHECK(source.read_order_list(live_runner) == runner::PollOutcome::UPDATED);
  REQUIRE(session.history_queries().size() >= 2);
  REQUIRE(session.history_queries()[1].cursor_);
  CHECK(*session.history_queries()[1].cursor_ == "p2");
  REQUIRE(source.last_reconcile().matches_.size() == 1);
  CHECK(source.last_reconcile().matches_.front().verdict_ == runner::MatchVerdict::MATCHED);
}

TEST_CASE("the startup read sends no limit to a broker that does not honour one", "[history]") {
  // `HistorySession` declares `has_history_limit = false`, as KIS does; KIS refuses a query carrying one.
  HistorySession session;
  auto live_runner = live::bind_observer(session, CountEvents{});
  live::SessionSource<HistorySession> source(session, {samsung()});

  CHECK(source.read_order_list(live_runner) == runner::PollOutcome::UPDATED);
  REQUIRE_FALSE(session.history_queries().empty());
  CHECK_FALSE(session.history_queries().front().limit_);
}

TEST_CASE("a deferred stop's evidence that runs past the page limit releases nothing", "[history][trigger]") {
  // The evidence path reports `*last_error_` when its read fails; running out of pages used to fail with no
  // error set. Every page here holds the stop's cancelled row and says there is more.
  FakeSession<WorkingWithCursor> session;
  auto bound = live::bind(session, FlattensOnPhase{}, {});
  live::SessionSource<FakeSession<WorkingWithCursor>> source(session, {samsung()});
  bound.context().set_instrument(samsung_reference());
  bound.context().set_last_price(samsung(), Decimal64::parse("70000"));
  auto portfolio = held_position<WorkingWithCursor>("10", nullptr);
  portfolio.working_.push_back(resting_stop());
  bound.context().set_portfolio(portfolio);
  bound.feed(strategy::MarketPhase::POST_CLOSE);
  REQUIRE(bound.deferred_targets().size() == 1);

  session.history_by_query_ = [](const OrderHistoryQuery&) {
    OrderSnapshot row;
    row.order_id_ = "STOP-1";
    row.instrument_ = samsung();
    row.side_ = OrderSide::SELL;
    row.type_ = OrderType::STOP_LIMIT;
    row.status_ = OrderStatus::CANCELED;
    row.quantity_ = Decimal64::parse("10");
    row.execution_.filled_quantity_ = Decimal64::parse("0");
    OrderPage page;
    page.orders_.push_back(row);
    return saying_more(page);
  };
  WorkingOrders<FakeBroker> listing;
  listing.received_at_ = live_hour(1);
  session.set_working_orders(listing);

  CHECK(source.poll(runner::PollKind::WORKING_ORDERS, bound) == runner::PollOutcome::FAILED);
  REQUIRE(source.last_error());
  CHECK(source.last_error()->broker_code_ == "history_page_limit");
  CHECK(session.placed().empty());
  CHECK(bound.deferred_targets().size() == 1);
}

// ---------------------------------------------------------------------------------------------------
// Serialized mode (`Runner::serialized`): a journaled runner owns one order per instrument until
// holdings, or the order's own ended history row, account for it.

namespace {

using Instruction = std::variant<strategy::TargetPosition, strategy::OrderIntent, strategy::AmountIntent>;

/** States every instruction of one batch per bar, then nothing. */
struct Batched {
  static constexpr bool sends_amounts = true;
  std::deque<std::vector<Instruction>>* next_{nullptr};

  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent&) {
    if (next_ == nullptr || next_->empty()) {
      return;
    }
    for (const auto& instruction : next_->front()) {
      std::visit(
        [&](const auto& stated) {
          ctx.submit(stated);
        },
        instruction
      );
    }
    next_->pop_front();
  }
};

/** A journal whose writes can be made to fail from a chosen moment, and that counts every attempt. */
struct SwitchableJournal : runner::MemoryJournal {
  using runner::MemoryJournal::MemoryJournal;
  bool fail_{false};
  // From this attempt on, an append writes the line and answers `false`, as a failed `fsync` does.
  std::size_t written_but_failed_from_{std::numeric_limits<std::size_t>::max()};
  std::size_t attempts_{0};
  bool append(const runner::JournalEntry& entry) {
    const auto attempt = attempts_++;
    return !fail_ && runner::MemoryJournal::append(entry) && attempt < written_but_failed_from_;
  }
  // Used only over a broker whose fee can come out of what a buy bought.
  std::vector<runner::OrderSettlement> settlements_;
  bool append(const runner::JournalEntry& entry, const runner::OrderSettlement& settlement) {
    settlements_.push_back(settlement);
    return append(entry);
  }
};

/** The journal's clock, moved by the rig with the bars it feeds, as one clock runs both live. */
struct SharedClock {
  const std::chrono::system_clock::time_point* at_{nullptr};
  std::chrono::system_clock::time_point now() const noexcept {
    return *at_;
  }
};

template <typename CapsType>
using SerialExecutorOf =
  runner::JournalingExecutor<live::SessionExecutor<FakeSession<CapsType>>, SwitchableJournal, SharedClock>;
template <typename CapsType, typename Strategy = Batched>
using SerialRunnerOf = runner::Runner<Strategy, CapsType, FakeBroker, SerialExecutorOf<CapsType>>;
using SerialSession = FakeSession<WithWorkingOrders>;
using SerialRunner = SerialRunnerOf<WithWorkingOrders>;

/** The instant `polled(hour, ...)` and `bar_at(hour, ...)` stand for. */
std::chrono::system_clock::time_point at_hour(int hour) {
  return std::chrono::system_clock::time_point{} + std::chrono::hours(500000 + hour);
}

/** A journal line a serialized runner writes for a market buy of ten, decided against `baseline`. */
runner::JournalEntry serial_line(
  const char* id, runner::JournalOutcome outcome, const char* order_id = "", const char* baseline = "0",
  const char* quantity = "10"
) {
  runner::JournalEntry entry;
  entry.id_ = id;
  entry.action_ = runner::JournalAction::PLACE;
  entry.outcome_ = outcome;
  entry.recorded_at_ = at_hour(-1);
  entry.instrument_ = samsung();
  entry.side_ = OrderSide::BUY;
  entry.type_ = OrderType::MARKET;
  entry.quantity_ = Decimal64::parse(quantity);
  entry.order_id_ = order_id;
  if (baseline != nullptr) {
    entry.baseline_ = Decimal64::parse(baseline);
  }
  return entry;
}

/** A dated history row for order `id`, ended as `status` with `filled` executed. */
OrderSnapshot dated_row(
  const char* id, std::chrono::system_clock::time_point ordered_at, const char* filled,
  OrderStatus status = OrderStatus::CANCELED
) {
  auto row = ended_row(id, OrderSide::BUY, "10", filled);
  row.status_ = status;
  row.ordered_at_ = ordered_at;
  return row;
}

/** A serialized runner over a broker that lists working orders, recovered from the lines given. */
template <typename CapsType = WithWorkingOrders, typename Strategy = Batched>
struct SerialRigOf {
  FakeSession<CapsType> session;
  SwitchableJournal journal{"test:account"};
  std::deque<std::vector<Instruction>> script;
  std::chrono::system_clock::time_point journal_now{at_hour(0)};
  SerialRunnerOf<CapsType, Strategy> runner_instance;

  explicit SerialRigOf(
    const std::vector<runner::JournalEntry>& lines = {}, bool recover = true, strategy::RiskLimits limits = {},
    std::optional<runner::RunOpening> opening = std::nullopt
  )
  : runner_instance(
      Strategy{&script}, std::move(limits), 512,
      SerialExecutorOf<CapsType>(
        live::SessionExecutor<FakeSession<CapsType>>(session), journal, SharedClock{&journal_now}
      )
    ) {
    for (const auto& line : lines) {
      journal.append(line);
    }
    runner_instance.set_confirmation_timeout(std::chrono::hours(24));
    runner_instance.context().set_instrument(samsung_reference());
    runner_instance.context().set_phase(strategy::MarketPhase::OPEN);
    runner_instance.context().set_last_price(samsung(), Decimal64::parse("70000"));
    if (opening) {
      runner_instance.set_run_opening(std::move(*opening));
    }
    if (recover) {
      runner::recover_runner(runner_instance, journal);
    }
    show(polled(0, "0", {}));
  }

  void show(strategy::Portfolio<FakeBroker> portfolio) {
    runner_instance.context().set_portfolio(std::move(portfolio));
  }

  /** Feeds bar `hour` with one batch of instructions; the journal's clock reads that hour. */
  typename SerialRunnerOf<CapsType, Strategy>::Report bar(int hour, std::vector<Instruction> batch) {
    journal_now = at_hour(hour);
    script.push_back(std::move(batch));
    return runner_instance.feed(bar_at(hour, "70000"));
  }

  /** The journal lines with `outcome`. */
  std::vector<runner::JournalEntry> lines(runner::JournalOutcome outcome) const {
    std::vector<runner::JournalEntry> found;
    for (const auto& entry : journal.records()) {
      if (entry.outcome_ == outcome) {
        found.push_back(entry);
      }
    }
    return found;
  }

  runner::ObligationState owed() const {
    return runner_instance.obligation_state(samsung());
  }
};
using SerialRig = SerialRigOf<>;

strategy::OrderIntent buy(const char* quantity) {
  return strategy::OrderIntent::market(
    samsung(), OrderSide::BUY, strategy::SizeSpec::quantity(Decimal64::parse(quantity))
  );
}

strategy::OrderIntent sell(const char* quantity) {
  return strategy::OrderIntent::market(
    samsung(), OrderSide::SELL, strategy::SizeSpec::quantity(Decimal64::parse(quantity))
  );
}

strategy::TargetPosition limit_target(const char* quantity, const char* limit) {
  auto target = target_of(quantity);
  target.limit_ = strategy::Price::checked(Decimal64::parse(limit), krx::equity_price_rule());
  return target;
}

} // namespace

TEST_CASE("a journaled runner is serialized unless told to overlap", "[serialized]") {
  SerialRig rig;
  CHECK(SerialRunner::journals_to_a_broker);
  CHECK(rig.runner_instance.serialized());
  // Chosen before recovery and trading, or not at all.
  CHECK_THROWS_AS(rig.runner_instance.allow_overlapping_orders(), std::logic_error);

  SerialRig overlapping({}, /*recover=*/false);
  overlapping.runner_instance.allow_overlapping_orders();
  CHECK_FALSE(overlapping.runner_instance.serialized());
  // An unjournaled runner never is.
  CHECK_FALSE(ScriptedRunner::journals_to_a_broker);
}

TEST_CASE("a serialized runner places nothing before recovery", "[serialized]") {
  SerialRig rig({}, /*recover=*/false);
  const auto report = rig.bar(1, {target_of("10")});
  CHECK(rig.session.placed().empty());
  REQUIRE(report.withheld_plans_.size() == 1);
  CHECK(report.withheld_plans_.front().reason_ == runner::WithheldPlanReason::AWAITING_CONFIRMATION);
  CHECK(report.withheld_plans_.front().detail_.find("recover_runner") != std::string::npos);
}

TEST_CASE(
  "a journaled runner over a broker listing no working orders places nothing unless told to overlap", "[serialized]"
) {
  FakeSession<WithKey> session;
  runner::MemoryJournal journal("test:account");
  auto bound = live::bind_journaled(session, journal, HoldTen{}, {});
  runner::recover_runner(bound, journal);
  CHECK(bound.serialized());
  bound.context().set_instrument(samsung_reference());
  bound.context().set_phase(strategy::MarketPhase::OPEN);
  bound.context().set_last_price(samsung(), Decimal64::parse("70000"));
  bound.context().set_portfolio(held_position<WithKey>("0", nullptr));
  const auto report = bound.feed(bar_at(0, "70000"));
  CHECK(session.placed().empty());
  REQUIRE(report.withheld_plans_.size() == 1);
  CHECK(report.withheld_plans_.front().detail_.find("cannot serialize") != std::string::npos);
}

TEST_CASE(
  "a buy and a sell on one instrument never overlap, so no fill is credited to the wrong order", "[serialized]"
) {
  // A mixed pair: a buy and a sell of 100 that both fill before holdings move. Overlapping, both are
  // retired by the unchanged holdings, and a later buy is confirmed by the first one's fill. Serialized,
  // the sell waits for the buy.
  SerialRig rig;
  rig.show(polled(0, "100", {}));
  rig.session.order_ids_ = {"B", "C", "D"};

  rig.bar(1, {buy("100")});
  const auto held_back = rig.bar(2, {sell("100")});
  REQUIRE(rig.session.placed().size() == 1);
  REQUIRE(held_back.withheld_plans_.size() == 1);
  CHECK(held_back.withheld_plans_.front().reason_ == runner::WithheldPlanReason::AWAITING_CONFIRMATION);
  CHECK(rig.owed() == runner::ObligationState::NAMED);
  REQUIRE(rig.lines(runner::JournalOutcome::PENDING).size() == 1);
  CHECK(rig.lines(runner::JournalOutcome::PENDING).front().baseline_ == Decimal64::parse("100"));

  // Holdings lag the buy: unchanged, nothing is accounted for, and a target of 200 is held back too.
  rig.show(polled(3, "100", {}));
  rig.bar(4, {target_of("200")});
  CHECK(rig.session.placed().size() == 1);

  // Holdings show the buy: accounted for, in the journal first, and the target is met by it.
  rig.show(polled(5, "200", {}));
  rig.runner_instance.refresh_unconfirmed();
  REQUIRE(rig.lines(runner::JournalOutcome::CONFIRMED).size() == 1);
  CHECK(rig.lines(runner::JournalOutcome::CONFIRMED).front().baseline_ == Decimal64::parse("200"));
  CHECK(rig.owed() == runner::ObligationState::NONE);
  rig.bar(6, {target_of("200")});
  CHECK(rig.session.placed().size() == 1);

  // The sell, stated again, goes now, measured from 200.
  rig.bar(7, {sell("100")});
  REQUIRE(rig.session.placed().size() == 2);
  CHECK(rig.session.placed().back().side_ == OrderSide::SELL);
  CHECK(rig.lines(runner::JournalOutcome::PENDING).back().baseline_ == Decimal64::parse("200"));
}

TEST_CASE("a second order for one instrument in one pass waits, and another instrument trades", "[serialized]") {
  // An entry and its exit stated together: the exit waits for the entry, which is the protective-order
  // restriction serialized mode documents. Another instrument is not held by it.
  SerialRig rig;
  const InstrumentId hynix{Country::KR, Venue::COMBINED, "000660"};
  auto hynix_reference = samsung_reference();
  hynix_reference.id_ = hynix;
  rig.runner_instance.context().set_instrument(hynix_reference);
  rig.runner_instance.context().set_last_price(hynix, Decimal64::parse("100000"));
  auto other = target_of("5");
  other.instrument_ = hynix;

  const auto report = rig.bar(1, {buy("10"), sell("10"), other});
  REQUIRE(rig.session.placed().size() == 2);
  CHECK(rig.session.placed()[0].instrument_ == samsung());
  CHECK(rig.session.placed()[1].instrument_ == hynix);
  REQUIRE(report.withheld_plans_.size() == 1);
  CHECK(report.withheld_plans_.front().detail_.find("earlier instruction in this pass") != std::string::npos);
}

TEST_CASE("a plan that would withdraw and place behind an unaccounted order is withheld whole", "[serialized]") {
  // A reversal would otherwise withdraw the resting order and leave its replacement waiting.
  SerialRig rig;
  rig.show(polled(0, "10", {}));
  rig.session.order_ids_ = {"S1", "B2"};
  rig.bar(1, {limit_target("0", "70000")});
  REQUIRE(rig.session.placed().size() == 1);
  rig.show(polled(2, "10", {listed_row("S1", OrderSide::SELL, "10", "0", OrderType::LIMIT)}));

  const auto report = rig.bar(3, {limit_target("20", "70000")});
  CHECK(rig.session.canceled().empty());
  CHECK(rig.session.placed().size() == 1);
  REQUIRE(report.withheld_plans_.size() == 1);
  CHECK_FALSE(report.withheld_plans_.front().not_canceled_.empty());
  CHECK(rig.runner_instance.targets_retained() == 1);

  // An explicit withdrawal still goes.
  rig.runner_instance.context().cancel(OrderRef<FakeBroker>{"S1", ""}, "operator");
  rig.runner_instance.settle_closing();
  CHECK(rig.session.canceled().size() == 1);
}

TEST_CASE("a serialized order is accounted for only by exact holdings or its own dated ended row", "[serialized]") {
  SerialRig rig;
  rig.session.order_ids_ = {"B"};
  rig.bar(1, {target_of("10")});
  REQUIRE(rig.session.placed().size() == 1);
  const auto sent = rig.runner_instance.context().now();
  // Listed resting, then gone, so its history is asked for.
  rig.show(polled(2, "0", {listed_row("B", OrderSide::BUY, "10", "0")}));
  rig.runner_instance.refresh_unconfirmed();
  rig.show(polled(3, "0", {}));

  SECTION("holdings show exactly what it filled") {
    rig.show(polled(4, "10", {}));
    rig.runner_instance.refresh_unconfirmed();
    CHECK(rig.owed() == runner::ObligationState::NONE);
    REQUIRE(rig.lines(runner::JournalOutcome::CONFIRMED).size() == 1);
    CHECK(rig.lines(runner::JournalOutcome::CONFIRMED).front().order_id_ == "B");
  }

  SECTION("holdings past it hold it for an operator, durably") {
    rig.show(polled(4, "15", {}));
    rig.runner_instance.refresh_unconfirmed();
    CHECK(rig.owed() == runner::ObligationState::OPERATOR);
    REQUIRE(rig.lines(runner::JournalOutcome::HELD).size() == 1);
    CHECK(rig.lines(runner::JournalOutcome::HELD).front().requires_operator_);
    CHECK(rig.runner_instance.ledger().requires_reconcile(samsung()));
    // Holdings that later look exact do not undo it.
    rig.show(polled(5, "10", {}));
    rig.runner_instance.refresh_unconfirmed();
    CHECK(rig.owed() == runner::ObligationState::OPERATOR);
    CHECK(rig.lines(runner::JournalOutcome::CONFIRMED).empty());
  }

  SECTION("its dated row ended with nothing filled: no holdings read needed") {
    rig.runner_instance.confirm_from_history({dated_row("B", sent, "0")});
    CHECK(rig.owed() == runner::ObligationState::NONE);
    CHECK(rig.lines(runner::JournalOutcome::CONFIRMED).size() == 1);
  }

  SECTION("a partial fill before the cancel is accounted for once holdings show it") {
    rig.runner_instance.confirm_from_history({dated_row("B", sent, "4")});
    CHECK(rig.owed() == runner::ObligationState::NAMED);
    rig.show(polled(4, "4", {}));
    rig.runner_instance.refresh_unconfirmed();
    CHECK(rig.owed() == runner::ObligationState::NONE);
  }

  SECTION("an undated row, a refused cancel, or another day's row says nothing") {
    auto undated = dated_row("B", sent, "0");
    undated.ordered_at_.reset();
    rig.runner_instance.confirm_from_history({undated});
    rig.runner_instance.confirm_from_history({dated_row("B", sent, "0", OrderStatus::CANCEL_REJECTED)});
    rig.runner_instance.confirm_from_history({dated_row("B", sent - std::chrono::hours(24), "0")});
    CHECK(rig.owed() == runner::ObligationState::NAMED);
    CHECK(rig.lines(runner::JournalOutcome::CONFIRMED).empty());
  }

  SECTION("a row saying it ended is not believed while a listing shows it open") {
    rig.show(polled(4, "0", {listed_row("B", OrderSide::BUY, "10", "0")}));
    rig.runner_instance.confirm_from_history({dated_row("B", sent, "0")});
    CHECK(rig.owed() == runner::ObligationState::NAMED);
  }

  SECTION("a line that cannot be written stops the runner and keeps the order") {
    rig.journal.fail_ = true;
    rig.show(polled(4, "10", {}));
    rig.runner_instance.refresh_unconfirmed();
    CHECK(rig.owed() == runner::ObligationState::NAMED);
    CHECK(rig.runner_instance.local_failure().has_value());
  }
}

TEST_CASE("a holdings read older than the last accounted order cannot size the next one", "[serialized]") {
  SerialRig rig;
  rig.bar(1, {target_of("10")});
  rig.show(polled(4, "10", {}));
  rig.runner_instance.refresh_unconfirmed();
  REQUIRE(rig.owed() == runner::ObligationState::NONE);

  rig.show(polled(3, "0", {}));
  const auto report = rig.bar(5, {target_of("10")});
  CHECK(rig.session.placed().size() == 1);
  REQUIRE(report.withheld_plans_.size() == 1);
  CHECK(report.withheld_plans_.front().detail_.find("newer read") != std::string::npos);
}

TEST_CASE("an order whose reply was lost is named only by the sweep that matched its own line", "[serialized]") {
  SerialRig rig;
  rig.session.fail_place_with(reply_lost());
  rig.bar(1, {target_of("10")});
  rig.session.heal_place();
  const auto sent = rig.runner_instance.context().now();
  REQUIRE(rig.owed() == runner::ObligationState::UNNAMED);
  const auto line = rig.lines(runner::JournalOutcome::PENDING).front().id_;

  // Holdings alone are not identity, ledger cleared or not.
  rig.runner_instance.ledger().resolve_after_reading_orders(samsung());
  rig.show(polled(2, "10", {}));
  rig.runner_instance.refresh_unconfirmed();
  CHECK(rig.owed() == runner::ObligationState::UNNAMED);

  // Absence is not proof it was never placed, and another line's answer names nothing.
  rig.runner_instance.resolve_indeterminate_placement(samsung(), OrderSide::BUY, std::nullopt, line);
  rig.runner_instance.resolve_indeterminate_placement(samsung(), OrderSide::BUY, std::string("X"), "another-line");
  rig.runner_instance.resolve_indeterminate_placement(samsung(), OrderSide::BUY, std::string("X"));
  CHECK(rig.owed() == runner::ObligationState::UNNAMED);

  // Named by its own line; the name counts once a dated row of its send confirms it, and the holdings
  // already in hand then account for it.
  rig.runner_instance.resolve_indeterminate_placement(samsung(), OrderSide::BUY, std::string("B"), line);
  CHECK(rig.owed() == runner::ObligationState::NAMED);
  REQUIRE(rig.runner_instance.obligations(samsung()).size() == 1);
  CHECK(rig.runner_instance.obligations(samsung()).front().journal_id_ == line);
  CHECK(rig.runner_instance.obligations(samsung()).front().order_id_ == "B");
  CHECK(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());
  rig.runner_instance.confirm_from_history({dated_row("B", sent, "10", OrderStatus::FILLED)});
  CHECK(rig.owed() == runner::ObligationState::NONE);
  REQUIRE(rig.lines(runner::JournalOutcome::CONFIRMED).size() == 1);
  CHECK(rig.lines(runner::JournalOutcome::CONFIRMED).front().order_id_ == "B");
  // A late answer to an order already accounted for changes nothing.
  rig.runner_instance.resolve_indeterminate_placement(samsung(), OrderSide::BUY, std::string("B"), line);
  CHECK(rig.runner_instance.unconfirmed_orders() == 0);
}

namespace {

/** A run of 1,000,000 KRW, a 0.1% commission estimated where a row states none. */
strategy::RiskLimits budgeted() {
  strategy::RiskLimits limits;
  limits.run_budget_ = Money{Decimal64::parse("1000000"), Currency::krw()};
  strategy::RunFees fees;
  fees.commission_rate_ = Decimal64::parse("0.001");
  limits.run_fees_ = fees;
  return limits;
}

/** A dated history row of order `id`, filled whole (ten) at `price`. */
OrderSnapshot filled_row(const char* id, OrderSide side, std::chrono::system_clock::time_point at, const char* price) {
  auto row = ended_row(id, side, "10", "10");
  row.status_ = OrderStatus::FILLED;
  row.ordered_at_ = at;
  row.execution_.average_filled_price_ = Decimal64::parse(price);
  return row;
}

runner::RunOpening resume() {
  runner::RunOpening opening;
  opening.resume_ = true;
  return opening;
}

runner::RunOpening transfer(const char* id, const char* amount, bool withdrawal = false) {
  auto opening = resume();
  opening.transfers_.push_back(runner::RunTransfer{id, Money{Decimal64::parse(amount), Currency::krw()}, withdrawal});
  return opening;
}

/** A line of run `run-a`: its opening, or `line` stamped as one of its placements. */
runner::JournalEntry of_run(runner::JournalEntry line) {
  runner::RunRecord record;
  record.run_ = "run-a";
  line.run_ = std::make_shared<const runner::RunRecord>(record);
  return line;
}

runner::JournalEntry run_opening() {
  runner::JournalEntry line;
  line.id_ = "run-a";
  line.action_ = runner::JournalAction::LEDGER;
  line.outcome_ = runner::JournalOutcome::RECORDED;
  line.recorded_at_ = at_hour(-2);
  runner::RunRecord record;
  record.run_ = "run-a";
  record.kind_ = runner::RunRecordKind::OPEN;
  record.amount_ = Money{Decimal64::parse("1000000"), Currency::krw()};
  line.run_ = std::make_shared<const runner::RunRecord>(record);
  return line;
}

std::size_t ledger_lines(const SwitchableJournal& journal) {
  return static_cast<std::size_t>(
    std::count_if(journal.records().begin(), journal.records().end(), [](const runner::JournalEntry& entry) {
      return entry.action_ == runner::JournalAction::LEDGER;
    })
  );
}

std::string cash_of(const SerialRig& rig) {
  const auto cash = rig.runner_instance.run_cash();
  return cash ? cash->amount_.str() : std::string("none");
}

/** A rig whose new run opened on an empty journal. */
std::unique_ptr<SerialRig> opened_run() {
  return std::make_unique<SerialRig>(std::vector<runner::JournalEntry>{}, true, budgeted());
}

} // namespace

TEST_CASE("a run opens new and books its orders and resumes and applies a deposit once", "[serialized][run-budget]") {
  // A resume on an intact journal with no run opens nothing and writes nothing, without a halt.
  SerialRig none({}, true, budgeted(), resume());
  CHECK_FALSE(none.runner_instance.local_failure().has_value());
  CHECK(none.runner_instance.run_recovery()->refusal_ == runner::RunRefusal::NO_RUN);
  CHECK(none.journal.attempts_ == 0);

  // A new run is the default, and opens at once on a journal with no run.
  SerialRig rig({}, true, budgeted());
  REQUIRE(rig.runner_instance.run_recovery().has_value());
  CHECK(rig.runner_instance.run_recovery()->opened_);
  CHECK(rig.runner_instance.run_recovery()->budget_used_);
  CHECK(ledger_lines(rig.journal) == 1);
  CHECK(cash_of(rig) == "1000000");

  // A resting limit buy asks for no history; filled, holdings alone do not account for it until a row books it.
  rig.session.order_ids_ = {"B"};
  rig.bar(1, {limit_target("10", "70000")});
  REQUIRE(rig.session.placed().size() == 1);
  const auto bought_at = rig.runner_instance.context().now();
  rig.show(polled(2, "0", {listed_row("B", OrderSide::BUY, "10", "0", OrderType::LIMIT)}));
  rig.runner_instance.refresh_unconfirmed();
  CHECK_FALSE(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());
  rig.show(polled(3, "10", {}));
  rig.runner_instance.refresh_unconfirmed();
  CHECK(rig.owed() == runner::ObligationState::NAMED);
  CHECK(rig.runner_instance.obligations_unexplained() == 1);
  rig.runner_instance.confirm_from_history({filled_row("B", OrderSide::BUY, bought_at, "70000")});
  CHECK(rig.owed() == runner::ObligationState::NONE);
  REQUIRE(rig.lines(runner::JournalOutcome::CONFIRMED).size() == 1);
  CHECK(rig.lines(runner::JournalOutcome::CONFIRMED).front().run_->fee_estimated_);
  CHECK(cash_of(rig) == "299300");
  CHECK(rig.runner_instance.run_holding(samsung())->str() == "10");

  // A market sell, booked the same way: its proceeds less the estimated commission.
  rig.session.order_ids_ = {"S"};
  rig.bar(4, {target_of("0")});
  REQUIRE(rig.session.placed().size() == 2);
  const auto sold_at = rig.runner_instance.context().now();
  rig.show(polled(5, "0", {}));
  rig.runner_instance.refresh_unconfirmed();
  rig.runner_instance.confirm_from_history({filled_row("S", OrderSide::SELL, sold_at, "71000")});
  CHECK(cash_of(rig) == "1008590");
  CHECK(rig.runner_instance.run_holding(samsung())->str() == "0");

  // A restart resumes the run; a deposit is written once, and skipped on the next restart.
  SerialRig resumed(rig.journal.records(), true, budgeted(), transfer("d-1", "1000"));
  CHECK(resumed.runner_instance.run_recovery()->resumed_);
  CHECK(resumed.runner_instance.run_recovery()->transfers_applied_ == 1);
  CHECK(cash_of(resumed) == "1009590");
  SerialRig again(resumed.journal.records(), true, budgeted(), transfer("d-1", "1000"));
  CHECK(again.journal.attempts_ == resumed.journal.records().size());
  CHECK(cash_of(again) == "1009590");

  SECTION("an opening line repeated later halts the next recovery") {
    auto lines = again.journal.records();
    lines.push_back(lines.front());
    SerialRig repeated(lines, true, budgeted());
    CHECK(repeated.runner_instance.local_failure().has_value());
    CHECK(repeated.runner_instance.run_recovery()->refusal_ == runner::RunRefusal::LEDGER);
    CHECK_FALSE(repeated.runner_instance.run_cash().has_value());
  }

  SECTION("a held order released and booked by an operator stays settled after a restart") {
    auto held = opened_run();
    held->session.order_ids_ = {"H"};
    held->bar(1, {limit_target("10", "70000")});
    held->show(polled(2, "15", {}));
    held->runner_instance.refresh_unconfirmed();
    REQUIRE(held->owed() == runner::ObligationState::OPERATOR);
    const auto id = held->runner_instance.run_unsettled().front().id_;
    const auto amount = Money{Decimal64::parse("700000"), Currency::krw()};
    const auto ten = Decimal64::parse("10");
    // Still owed, it is released first.
    CHECK_FALSE(held->runner_instance.book_run_fill(id, ten, amount, Decimal64::parse("700"), "x"));
    CHECK(held->runner_instance.release_obligations(samsung(), "read the broker's history"));
    CHECK(held->runner_instance.run_unsettled().front().state_ == runner::RunPlacementState::UNBOOKED);
    CHECK(held->runner_instance.book_run_fill(id, ten, amount, Decimal64::parse("700"), "its row"));
    CHECK_FALSE(held->runner_instance.book_run_fill(id, ten, amount, Decimal64::parse("700"), "again"));
    CHECK(held->runner_instance.run_unsettled().empty());
    CHECK(cash_of(*held) == "299300");
    SerialRig restarted(held->journal.records(), true, budgeted(), resume());
    CHECK(restarted.runner_instance.run_unsettled().empty());
    CHECK(cash_of(restarted) == "299300");
  }

  SECTION("a new run cancels the old run's resting order and books it to the old run before it opens") {
    auto old = opened_run();
    old->session.order_ids_ = {"R"};
    old->bar(1, {limit_target("10", "70000")});
    const auto sent = old->runner_instance.context().now();
    SerialRig next(old->journal.records(), true, budgeted());
    REQUIRE(next.runner_instance.run_recovery()->closing_);
    CHECK_FALSE(next.runner_instance.run_cash().has_value());
    // Listed with a second part to its reference, as KIS (branch) and Kiwoom (symbol) list theirs.
    auto listed = listed_row("R", OrderSide::BUY, "10", "0", OrderType::LIMIT);
    listed.ref_.secondary_ = "01234";
    next.show(polled(2, "0", {listed}));
    // An operator's hold sends nothing and keeps the attempt; once it lifts, the cancellation goes out once.
    next.runner_instance.guard().halt();
    next.bar(3, {target_of("10")});
    CHECK(next.session.canceled_refs().empty());
    next.runner_instance.guard().resume();
    next.bar(4, {target_of("10")});
    next.bar(5, {});
    CHECK(next.session.placed().empty());
    REQUIRE(next.session.canceled_refs().size() == 1);
    CHECK(next.session.canceled_refs().front() == listed.ref_);
    next.show(polled(6, "0", {}));
    next.runner_instance.confirm_from_history({dated_row("R", sent, "0")});
    next.runner_instance.refresh_unconfirmed();
    CHECK(next.runner_instance.run_recovery()->opened_);
    CHECK(ledger_lines(next.journal) == 2);
    CHECK(cash_of(next) == "1000000");
  }

  SECTION("under the intraday policy an old run's cancellation is not fenced by a session ending in the pass") {
    auto old = opened_run();
    old->session.order_ids_ = {"R"};
    old->bar(1, {limit_target("10", "70000")});
    SerialRig next(old->journal.records(), true, budgeted());
    REQUIRE(next.runner_instance.run_recovery()->closing_);
    next.show(polled(2, "0", {listed_row("R", OrderSide::BUY, "10", "0", OrderType::LIMIT)}));
    next.runner_instance.set_intraday_live(true);
    int reads = 0;
    next.runner_instance.set_session_clock([&reads]() {
      ++reads;
      return strategy::MarketSession{
        reads == 1 ? strategy::MarketPhase::OPEN : strategy::MarketPhase::POST_CLOSE, date_from_epoch_days(100), false
      };
    });
    next.bar(3, {});
    CHECK(next.session.canceled_refs().size() == 1);
  }

  SECTION("a released old-run order waits for its booking before the new run opens, across a restart") {
    auto old = opened_run();
    old->session.order_ids_ = {"H"};
    old->bar(1, {limit_target("10", "70000")});
    old->show(polled(2, "15", {}));
    old->runner_instance.refresh_unconfirmed();
    REQUIRE(old->owed() == runner::ObligationState::OPERATOR);
    SerialRig next(old->journal.records(), true, budgeted());
    REQUIRE(next.runner_instance.run_recovery()->closing_);
    CHECK(next.runner_instance.release_obligations(samsung(), "read the broker's history"));
    CHECK_FALSE(next.runner_instance.run_recovery()->opened_);
    // A restart between the release and the booking still closes the old run.
    SerialRig again(next.journal.records(), true, budgeted());
    REQUIRE(again.runner_instance.run_recovery()->closing_);
    REQUIRE(again.runner_instance.run_unsettled().size() == 1);
    const auto id = again.runner_instance.run_unsettled().front().id_;
    const auto amount = Money{Decimal64::parse("700000"), Currency::krw()};
    CHECK(again.runner_instance.book_run_fill(id, Decimal64::parse("10"), amount, Decimal64::parse("700"), "its row"));
    REQUIRE(again.runner_instance.run_recovery()->opened_);
    CHECK(cash_of(again) == "1000000");
    // Exactly one booking of the old order, written before the new run's opening.
    std::vector<runner::RunRecordKind> kinds;
    for (const auto& entry : again.journal.records()) {
      if (entry.action_ == runner::JournalAction::LEDGER) {
        kinds.push_back(*entry.run_->kind_);
      }
    }
    CHECK(
      kinds ==
      std::vector<runner::RunRecordKind>{
        runner::RunRecordKind::OPEN, runner::RunRecordKind::FILL, runner::RunRecordKind::OPEN
      }
    );
  }

  SECTION("a resume with no run refuses placements and still withdraws a journaled resting order") {
    const std::vector<runner::JournalEntry> lines = {
      serial_line("p-1", runner::JournalOutcome::PENDING), serial_line("p-1", runner::JournalOutcome::ACCEPTED, "X")
    };
    SerialRig resumed(lines, true, budgeted(), resume());
    REQUIRE_FALSE(resumed.runner_instance.local_failure().has_value());
    resumed.show(polled(1, "0", {listed_row("X", OrderSide::BUY, "10", "0")}));
    resumed.runner_instance.context().cancel(OrderRef<FakeBroker>{"X", ""}, "operator");
    resumed.bar(2, {});
    REQUIRE(resumed.session.canceled_refs().size() == 1);
    CHECK(resumed.session.canceled_refs().front().primary_ == "X");
    auto other = samsung_reference();
    other.id_ = hynix();
    resumed.runner_instance.context().set_instrument(other);
    const auto limit = strategy::Price::checked(Decimal64::parse("70000"), krx::equity_price_rule());
    const auto one = strategy::SizeSpec::quantity(Decimal64::parse("1"));
    const auto report = resumed.bar(3, {strategy::OrderIntent::limit(hynix(), OrderSide::BUY, one, *limit)});
    CHECK(resumed.session.placed().empty());
    REQUIRE(report.refused_.size() == 1);
    CHECK(report.refused_.front().reason_ == strategy::GuardReason::RUN_LEDGER_UNSETTLED);
    CHECK(resumed.session.canceled_refs().size() == 1);
  }

  SECTION("a run's lines with no opening refuse the run and write nothing, even after a local resume") {
    std::vector<runner::JournalEntry> lines;
    for (
      const auto& line :
      {of_run(serial_line("p-1", runner::JournalOutcome::PENDING)),
        of_run(serial_line("p-1", runner::JournalOutcome::ACCEPTED, "X"))}
    ) {
      lines.push_back(*runner::journal_entry_from_line(runner::journal_entry_to_line(line)));
    }
    SerialRig orphan(lines, true, budgeted(), resume());
    CHECK(orphan.runner_instance.run_recovery()->refusal_ == runner::RunRefusal::LEDGER);
    CHECK(orphan.runner_instance.run_writes_closed());
    orphan.runner_instance.resume_after_local_failure();
    orphan.show(polled(1, "0", {listed_row("X", OrderSide::BUY, "10", "0")}));
    orphan.runner_instance.context().cancel(OrderRef<FakeBroker>{"X", ""}, "operator");
    orphan.bar(2, {});
    CHECK_FALSE(orphan.runner_instance.release_obligations(samsung(), "operator"));
    CHECK(orphan.session.canceled_refs().empty());
    CHECK(orphan.journal.attempts_ == lines.size());
  }

  SECTION("an order of unknown outcome refuses the next buy in its pass") {
    auto unknown = opened_run();
    auto other = samsung_reference();
    other.id_ = hynix();
    unknown->runner_instance.context().set_instrument(other);
    unknown->session.fail_place_with(reply_lost());
    const auto limit = strategy::Price::checked(Decimal64::parse("70000"), krx::equity_price_rule());
    const auto one = strategy::SizeSpec::quantity(Decimal64::parse("1"));
    const auto report = unknown->bar(
      1,
      {strategy::OrderIntent::limit(samsung(), OrderSide::BUY, one, *limit),
        strategy::OrderIntent::limit(hynix(), OrderSide::BUY, one, *limit)}
    );
    CHECK(unknown->session.placed().size() == 1);
    REQUIRE(report.refused_.size() == 1);
    CHECK(report.refused_.front().reason_ == strategy::GuardReason::RUN_LEDGER_UNSETTLED);
  }

  SECTION("a cancellation whose answer cannot be written stops the run's writes, across a local resume") {
    auto run = opened_run();
    run->show(polled(1, "0", {listed_row("X", OrderSide::BUY, "10", "0", OrderType::LIMIT)}));
    run->journal.written_but_failed_from_ = run->journal.attempts_ + 1;
    run->bar(2, {target_of("0")});
    REQUIRE(run->session.canceled().size() == 1);
    const auto attempts = run->journal.attempts_;
    run->runner_instance.resume_after_local_failure();
    CHECK(run->runner_instance.run_writes_closed());
    run->bar(3, {target_of("0")});
    CHECK(run->session.canceled().size() == 1);
    CHECK(run->journal.attempts_ == attempts);
  }

  SECTION("a booking written whole but answered false is written once, and the next process folds it once") {
    auto run = opened_run();
    run->session.order_ids_ = {"B"};
    run->bar(1, {limit_target("10", "70000")});
    const auto at = run->runner_instance.context().now();
    run->show(polled(2, "10", {}));
    run->runner_instance.refresh_unconfirmed();
    run->journal.written_but_failed_from_ = run->journal.attempts_;
    run->runner_instance.confirm_from_history({filled_row("B", OrderSide::BUY, at, "70000")});
    const auto attempts = run->journal.attempts_;
    CHECK(run->runner_instance.run_writes_closed());
    run->runner_instance.resume_after_local_failure();
    run->runner_instance.confirm_from_history({filled_row("B", OrderSide::BUY, at, "70000")});
    run->runner_instance.refresh_unconfirmed();
    CHECK(run->journal.attempts_ == attempts);
    SerialRig next(run->journal.records(), true, budgeted(), resume());
    CHECK(cash_of(next) == "299300");
    CHECK(next.runner_instance.run_holding(samsung())->str() == "10");
    CHECK(next.owed() == runner::ObligationState::NONE);
  }

  SECTION("a sweep stops at its first failed resolution, and writes nothing at the next poll") {
    auto other = of_run(serial_line("p-2", runner::JournalOutcome::PENDING));
    other.instrument_ = hynix();
    SerialRig swept(
      {run_opening(), of_run(serial_line("p-1", runner::JournalOutcome::PENDING)), other}, true, budgeted(), resume()
    );
    REQUIRE(swept.runner_instance.run_recovery()->opened_);
    swept.session.set_working_orders(WorkingOrders<FakeBroker>{});
    swept.session.set_history(OrderPage{});
    live::SessionSource<SerialSession, SwitchableJournal> source(swept.session, {samsung(), hynix()});
    source.set_journal(swept.journal);
    swept.runner_instance.context().set_now(at_hour(5));
    const auto before = swept.journal.attempts_;
    swept.journal.written_but_failed_from_ = before;
    source.read_order_list(swept.runner_instance);
    CHECK(swept.journal.attempts_ == before + 1);
    swept.runner_instance.resume_after_local_failure();
    source.read_order_list(swept.runner_instance);
    CHECK(swept.journal.attempts_ == before + 1);
  }

  SECTION("a damaged journal, or a refused opening, writes nothing for a restored order") {
    const std::vector<runner::JournalEntry> lines = {
      run_opening(), of_run(serial_line("p-1", runner::JournalOutcome::PENDING)),
      of_run(serial_line("p-1", runner::JournalOutcome::ACCEPTED, "B"))
    };
    auto damaged = lines;
    runner::JournalEntry torn;
    torn.id_ = "x~damaged";
    torn.outcome_ = runner::JournalOutcome::CONFIRMED;
    torn.requires_operator_ = true;
    torn.recorded_at_ = at_hour(-1);
    damaged.push_back(torn);
    SerialRig broken(damaged, true, budgeted());
    SerialRig overdrawn(lines, true, budgeted(), transfer("w-1", "2000000", true));
    CHECK(broken.runner_instance.run_recovery()->refusal_ == runner::RunRefusal::DAMAGED);
    CHECK(overdrawn.runner_instance.run_recovery()->refusal_ == runner::RunRefusal::TRANSFER);
    for (auto* refused : {&broken, &overdrawn}) {
      CHECK(refused->runner_instance.local_failure().has_value());
      const auto attempts = refused->journal.attempts_;
      refused->show(polled(1, "10", {}));
      refused->runner_instance.refresh_unconfirmed();
      CHECK_FALSE(refused->runner_instance.unconfirmed_awaiting_evidence().has_value());
      refused->runner_instance.confirm_from_history({dated_row("B", at_hour(-1), "10", OrderStatus::FILLED)});
      live::SessionSource<SerialSession, SwitchableJournal> source(refused->session, {samsung()});
      source.set_journal(refused->journal);
      refused->session.set_working_orders(WorkingOrders<FakeBroker>{});
      source.read_order_list(refused->runner_instance);
      CHECK(refused->journal.attempts_ == attempts);
    }
  }
}

namespace {

/** A broker that takes a buy's fee from what it bought, the instrument's `SEC`. */
struct WithBaseFee : WithWorkingOrders {
  static constexpr bool has_base_fee = true;
  static std::string_view base_currency(const InstrumentId&) {
    return "SEC";
  }
};
using CoinRig = SerialRigOf<WithBaseFee>;

/** The row of buy `B`, whole at 70,000, which paid `fee` in `currency` (none stated if null). */
OrderSnapshot coin_row(const CoinRig& rig, const char* fee, const char* currency = "SEC") {
  auto row = filled_row("B", OrderSide::BUY, rig.runner_instance.context().now(), "70000");
  row.execution_.filled_amount_ = Money{Decimal64::parse("700000"), Currency::krw()};
  if (fee != nullptr) {
    row.execution_.commission_ = Money{Decimal64::parse(fee), Currency(currency)};
  }
  return row;
}

/** Sends buy `B` of ten, which leaves the book unseen and shows `held` in holdings. */
void buy_unseen(CoinRig& rig, const char* held) {
  rig.runner_instance.set_confirmation_timeout(std::chrono::hours(2));
  rig.session.order_ids_ = {"B"};
  rig.bar(1, {limit_target("10", "70000")});
  REQUIRE(rig.session.placed().size() == 1);
  rig.show(polled(2, held, {}));
}

} // namespace

TEST_CASE("a buy whose fee came out of the coin is accounted for by its own history row", "[serialized][base-fee]") {
  CoinRig rig;
  buy_unseen(rig, "9.99");
  // Shown in part and off the book, it is asked for before the timeout.
  REQUIRE(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());
  rig.runner_instance.confirm_from_history({coin_row(rig, "0.01")});
  CHECK(rig.owed() == runner::ObligationState::NONE);
  REQUIRE(rig.lines(runner::JournalOutcome::CONFIRMED).size() == 1);
  const auto line = rig.lines(runner::JournalOutcome::CONFIRMED).front();
  CHECK(line.detail_.find("the 10 it filled, less its fee of 0.01") != std::string::npos);
  CHECK(line.run_ == nullptr);
  REQUIRE(rig.journal.settlements_.size() == 1);
  CHECK(rig.journal.settlements_.front().filled_.str() == "10");
  CHECK(rig.journal.settlements_.front().amount_->amount_.str() == "700000");
  CHECK(rig.journal.settlements_.front().fee_->currency_.str() == "SEC");
}

TEST_CASE("a run books a fee in the coin against its shares and reads it back", "[serialized][base-fee][run-budget]") {
  CoinRig rig({}, true, budgeted());
  buy_unseen(rig, "9.99");
  REQUIRE(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());
  rig.runner_instance.confirm_from_history({coin_row(rig, "0.01")});
  REQUIRE(rig.lines(runner::JournalOutcome::CONFIRMED).size() == 1);
  const auto line = rig.lines(runner::JournalOutcome::CONFIRMED).front();
  CHECK_FALSE(line.run_->fee_estimated_);
  CHECK(line.run_->filled_->str() == "9.99");
  CHECK(line.run_->fee_->str() == "0");
  CHECK(line.detail_.find("less its fee of 0.01") != std::string::npos);
  CHECK(line.detail_.find("run_fees_") == std::string::npos);
  CHECK(rig.runner_instance.run_cash()->amount_.str() == "300000");
  CHECK(rig.runner_instance.run_holding(samsung())->str() == "9.99");

  std::vector<runner::JournalEntry> lines;
  for (const auto& entry : rig.journal.records()) {
    const auto read = runner::journal_entry_from_line(runner::journal_entry_to_line(entry));
    REQUIRE(read.has_value());
    lines.push_back(*read);
  }
  CoinRig resumed(lines, true, budgeted(), resume());
  REQUIRE(resumed.runner_instance.run_cash().has_value());
  CHECK(resumed.runner_instance.run_cash()->amount_.str() == "300000");
  CHECK(resumed.runner_instance.run_holding(samsung())->str() == "9.99");
}

TEST_CASE("a fee in a third currency takes neither the run's cash nor its shares", "[serialized][base-fee]") {
  CoinRig rig({}, true, budgeted());
  buy_unseen(rig, "10");
  rig.runner_instance.refresh_unconfirmed();
  // Holdings show it whole, so only its booking is missing.
  REQUIRE(rig.owed() == runner::ObligationState::NAMED);
  rig.runner_instance.confirm_from_history({coin_row(rig, "0.0005", "BNB")});
  CHECK(rig.owed() == runner::ObligationState::NONE);
  REQUIRE(rig.lines(runner::JournalOutcome::CONFIRMED).size() == 1);
  CHECK_FALSE(rig.lines(runner::JournalOutcome::CONFIRMED).front().run_->fee_estimated_);
  CHECK(rig.runner_instance.run_cash()->amount_.str() == "300000");
  CHECK(rig.runner_instance.run_holding(samsung())->str() == "10");
  CHECK(rig.journal.settlements_.front().fee_->currency_.str() == "BNB");
}

TEST_CASE("a buy whose fee is not stated waits, and one that cannot be right is held", "[serialized][base-fee]") {
  CoinRig rig;
  buy_unseen(rig, "9.99");

  SECTION("not stated: asked three times at once, then after the timeout, and counted") {
    for (int read = 0; read < 3; ++read) {
      REQUIRE(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());
      rig.runner_instance.confirm_from_history({coin_row(rig, nullptr)});
      CHECK(rig.owed() == runner::ObligationState::NAMED);
    }
    CHECK_FALSE(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());
    const auto unstated = coin_row(rig, nullptr);
    rig.bar(4, {});
    rig.show(polled(4, "9.99", {}));
    REQUIRE(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());
    rig.runner_instance.confirm_from_history({unstated});
    CHECK(rig.runner_instance.orders_unconfirmed_timed_out() == 1);
    CHECK(rig.owed() == runner::ObligationState::NAMED);
  }

  SECTION("more than it filled") {
    rig.runner_instance.confirm_from_history({coin_row(rig, "11")});
    CHECK(rig.owed() == runner::ObligationState::OPERATOR);
    REQUIRE(rig.lines(runner::JournalOutcome::HELD).size() == 1);
    CHECK(rig.lines(runner::JournalOutcome::HELD).front().detail_.find("a fee of 11 SEC") != std::string::npos);
  }

  SECTION("canceled with nothing filled: no fee to state") {
    rig.show(polled(3, "0", {}));
    rig.runner_instance.confirm_from_history({dated_row("B", rig.runner_instance.context().now(), "0")});
    CHECK(rig.owed() == runner::ObligationState::NONE);
  }
}

namespace {

/** A broker that takes an order by amount on one instrument alone. */
struct WithAmountOrders : WithWorkingOrders {
  static constexpr bool has_amount_order = true;
  static bool takes_amount(const InstrumentId& instrument) {
    return instrument == samsung();
  }
};
using AmountRig = SerialRigOf<WithAmountOrders>;

/** Sends no amount, so its runner carries nothing for them. */
struct Watching {
  std::deque<std::vector<Instruction>>* next_{nullptr};
  template <class Ctx>
  void on_bar(Ctx&, const strategy::BarEvent&) {}
};
using WatchingRig = SerialRigOf<WithAmountOrders, Watching>;
static_assert(!decltype(WatchingRig::runner_instance)::sends_amounts);

strategy::AmountIntent spend(const char* amount) {
  return strategy::AmountIntent{samsung(), Decimal64::parse(amount), {}};
}

} // namespace

TEST_CASE("a buy sent by amount is accounted for only by its own ended row", "[serialized][amount]") {
  AmountRig rig;
  rig.session.order_ids_ = {"B"};
  rig.bar(1, {spend("105000")});
  REQUIRE(rig.session.placed().size() == 1);
  CHECK(rig.session.placed().front().order_amount_ == Decimal64::parse("105000"));
  CHECK(rig.session.placed().front().quantity_.coefficient() == 0);
  // Holdings that show the estimate exactly prove nothing.
  rig.show(polled(2, "1.5", {}));
  rig.runner_instance.refresh_unconfirmed();
  CHECK(rig.owed() == runner::ObligationState::NAMED);
  CHECK(rig.runner_instance.obligations_unexplained() == 1);

  AmountRig resumed(rig.journal.records());
  resumed.show(polled(2, "1.5", {}));
  resumed.runner_instance.refresh_unconfirmed();
  CHECK(resumed.owed() == runner::ObligationState::NAMED);
  REQUIRE(resumed.runner_instance.unconfirmed_awaiting_evidence().has_value());
  resumed.show(polled(3, "1.6", {}));
  resumed.runner_instance.confirm_from_history({dated_row("B", at_hour(1), "1.6", OrderStatus::FILLED)});
  CHECK(resumed.owed() == runner::ObligationState::NONE);
  CHECK(resumed.lines(runner::JournalOutcome::CONFIRMED).size() == 1);
  CHECK(resumed.lines(runner::JournalOutcome::HELD).empty());

  // A strategy that sends no amount leaves an earlier run's to the operator.
  CHECK(WatchingRig(rig.journal.records()).owed() == runner::ObligationState::OPERATOR);

  // An amount the broker does not take is a quantity: on its other instruments, and at any other broker.
  auto other = spend("105000");
  other.instrument_.symbol_ = "000660";
  resumed.runner_instance.context().submit(other);
  CHECK(std::holds_alternative<strategy::OrderIntent>(resumed.runner_instance.context().queued().back()));
  SerialRig whole;
  whole.bar(1, {spend("150000")});
  REQUIRE(whole.session.placed().size() == 1);
  CHECK(whole.session.placed().front().quantity_ == Decimal64::parse("2"));

  // Overlapping, nothing could account for it.
  AmountRig overlapping({}, /*recover=*/false);
  overlapping.runner_instance.allow_overlapping_orders();
  const auto report = overlapping.bar(1, {spend("105000")});
  CHECK(overlapping.session.placed().empty());
  REQUIRE(report.rejected_.size() == 1);
  CHECK(report.rejected_.front().reason_ == strategy::RejectReason::BINDING_REFUSED);
}

TEST_CASE("a buy sent by amount whose reply was lost stays for the operator", "[serialized][amount]") {
  AmountRig rig;
  rig.session.fail_place_with(reply_lost());
  rig.bar(1, {spend("105000")});
  REQUIRE(rig.lines(runner::JournalOutcome::INDETERMINATE).size() == 1);
  const auto id = rig.lines(runner::JournalOutcome::INDETERMINATE).front().id_;
  rig.runner_instance.resolve_indeterminate_placement(samsung(), OrderSide::BUY, "B", id);
  rig.show(polled(2, "1.5", {}));
  rig.runner_instance.confirm_from_history({dated_row("B", at_hour(1), "1.5", OrderStatus::FILLED)});
  CHECK(rig.owed() == runner::ObligationState::OPERATOR);
  CHECK(rig.runner_instance.obligations().front().order_id_.empty());

  // Its hold unwritten, a restart still holds it, though a sweep named it.
  auto lines = rig.lines(runner::JournalOutcome::INDETERMINATE);
  lines.push_back(lines.front());
  lines.back().outcome_ = runner::JournalOutcome::RESOLVED;
  lines.back().order_id_ = "B";
  AmountRig resumed(lines);
  CHECK(resumed.owed() == runner::ObligationState::OPERATOR);
  CHECK(resumed.runner_instance.obligations().front().order_id_.empty());

  // A market buy by quantity is restored as at any other broker: the sweep's name holds.
  lines.front().detail_.clear();
  lines.back().detail_.clear();
  AmountRig quantity(lines);
  CHECK(quantity.owed() != runner::ObligationState::OPERATOR);
}

TEST_CASE("a failed read of a buy's fee is no failed poll before the timeout", "[serialized][base-fee]") {
  CoinRig rig;
  buy_unseen(rig, "9.99");
  rig.session.fail_history_with(ErrorCategory::HTTP, 503);
  live::SessionSource<FakeSession<WithBaseFee>> source(rig.session, {samsung()});
  for (int poll = 0; poll < 4; ++poll) {
    CHECK(source.poll(runner::PollKind::WORKING_ORDERS, rig.runner_instance) == runner::PollOutcome::UPDATED);
  }
  CHECK(rig.session.history_calls() == 3);
  rig.bar(5, {});
  rig.show(polled(5, "9.99", {}));
  CHECK(source.poll(runner::PollKind::WORKING_ORDERS, rig.runner_instance) == runner::PollOutcome::FAILED);
}

TEST_CASE("a buy listed again after its history had no row is asked for at its end", "[serialized][base-fee]") {
  CoinRig rig;
  buy_unseen(rig, "0");
  const auto row = coin_row(rig, "0.01");
  rig.bar(5, {});
  rig.show(polled(5, "0", {}));
  REQUIRE(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());
  rig.runner_instance.confirm_from_history({});
  REQUIRE_FALSE(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());
  rig.show(polled(6, "4.995", {listed_row("B", OrderSide::BUY, "10", "5", OrderType::LIMIT)}));
  CHECK_FALSE(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());
  rig.show(polled(7, "9.99", {}));
  REQUIRE(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());
  rig.runner_instance.confirm_from_history({row});
  CHECK(rig.owed() == runner::ObligationState::NONE);
}

TEST_CASE("a buy filling in parts past the timeout keeps its history read for its end", "[serialized][base-fee]") {
  CoinRig rig;
  buy_unseen(rig, "0");
  const auto row = coin_row(rig, "0.01");
  for (int hour = 3; hour < 9; ++hour) {
    rig.bar(hour, {});
    rig.show(polled(hour, "4.995", {listed_row("B", OrderSide::BUY, "10", "5", OrderType::LIMIT)}));
    CHECK_FALSE(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());
    // What holdings do not show stays counted, as for any order.
    CHECK(rig.runner_instance.obligations_unexplained() == 1);
  }
  CHECK(rig.runner_instance.orders_unconfirmed_timed_out() == 0);
  rig.show(polled(9, "9.99", {}));
  REQUIRE(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());
  rig.runner_instance.confirm_from_history({row});
  CHECK(rig.owed() == runner::ObligationState::NONE);
}

TEST_CASE("a restart restores every order the journal leaves unaccounted for", "[serialized]") {
  using runner::JournalOutcome;
  const auto pending = serial_line("p-1", JournalOutcome::PENDING);

  SECTION("sent with no answer: unknown, withheld") {
    SerialRig rig({pending});
    CHECK(rig.owed() == runner::ObligationState::UNNAMED);
    CHECK(rig.runner_instance.ledger().requires_reconcile(samsung()));
    rig.bar(1, {target_of("10")});
    CHECK(rig.session.placed().empty());
  }

  SECTION("accepted: owed until its history and holdings account for it") {
    SerialRig rig({pending, serial_line("p-1", JournalOutcome::ACCEPTED, "B")});
    CHECK(rig.owed() == runner::ObligationState::NAMED);
    CHECK_FALSE(rig.runner_instance.ledger().requires_reconcile(samsung()));
    rig.bar(1, {target_of("10")});
    CHECK(rig.session.placed().empty());
    // No listing ever carried it in this process, and its history is asked for all the same.
    CHECK(rig.runner_instance.unconfirmed_awaiting_evidence().has_value());
    rig.runner_instance.confirm_from_history({dated_row("B", at_hour(-1), "10", OrderStatus::FILLED)});
    rig.show(polled(2, "10", {}));
    rig.runner_instance.refresh_unconfirmed();
    CHECK(rig.owed() == runner::ObligationState::NONE);
    rig.bar(3, {target_of("10")});
    CHECK(rig.session.placed().empty());
  }

  SECTION("a cancelled reservation can only be withdrawn by the broker's own row") {
    SerialRig rig({pending, serial_line("p-1", JournalOutcome::ACCEPTED, "B")});
    rig.runner_instance.context().cancel(OrderRef<FakeBroker>{"B", ""}, "operator");
    const auto refused = rig.runner_instance.settle_closing();
    CHECK(rig.session.canceled().empty());
    REQUIRE(refused.rejected_cancel_.size() == 1);
    CHECK_FALSE(refused.rejected_cancel_.front().by_broker_);

    rig.show(polled(1, "0", {listed_row("B", OrderSide::BUY, "10", "0")}));
    rig.runner_instance.context().cancel(OrderRef<FakeBroker>{"B", ""}, "operator");
    rig.runner_instance.settle_closing();
    CHECK(rig.session.canceled().size() == 1);
  }

  SECTION("accounted for: nothing owed, and only a holdings read after it sizes the next order") {
    auto confirmed = serial_line("p-1", JournalOutcome::CONFIRMED, "B", "10");
    confirmed.recorded_at_ = at_hour(0);
    SerialRig rig({pending, serial_line("p-1", JournalOutcome::ACCEPTED, "B"), confirmed});
    CHECK(rig.owed() == runner::ObligationState::NONE);
    rig.show(polled(0, "0", {}));
    rig.bar(1, {target_of("10")});
    CHECK(rig.session.placed().empty());
    rig.show(polled(1, "10", {}));
    rig.bar(2, {target_of("20")});
    CHECK(rig.session.placed().size() == 1);
  }

  SECTION("found absent by a sweep: still owed, and unknown") {
    SerialRig rig({pending, serial_line("p-1", JournalOutcome::RESOLVED)});
    CHECK(rig.owed() == runner::ObligationState::UNNAMED);
    CHECK_FALSE(rig.runner_instance.ledger().requires_reconcile(samsung()));
  }

  SECTION("held, written without a baseline, inconsistent or doubled: for an operator") {
    auto legacy = serial_line("old-1", JournalOutcome::ACCEPTED, "A", nullptr);
    auto held = serial_line("p-1", JournalOutcome::HELD, "B");
    held.requires_operator_ = true;
    auto other_quantity = serial_line("p-1", JournalOutcome::ACCEPTED, "B", "0", "20");
    for (
      const auto& lines : std::vector<std::vector<runner::JournalEntry>>{
        {legacy},
        {pending, serial_line("p-1", JournalOutcome::ACCEPTED, "B"), held},
        {pending, other_quantity},
        {pending, serial_line("p-2", JournalOutcome::PENDING)},
      }
    ) {
      SerialRig rig(lines);
      CHECK(rig.owed() == runner::ObligationState::OPERATOR);
      CHECK(rig.runner_instance.ledger().requires_reconcile(samsung()));
    }
  }

  SECTION("an operator's release accounts for it; the next order needs a later holdings read") {
    SerialRig rig({serial_line("old-1", JournalOutcome::ACCEPTED, "A", nullptr)});
    rig.runner_instance.ledger().resolve_after_reading_orders(samsung());
    REQUIRE(rig.runner_instance.release_obligations(samsung(), "read the order list"));
    CHECK(rig.owed() == runner::ObligationState::NONE);
    REQUIRE(rig.lines(JournalOutcome::CONFIRMED).size() == 1);
    CHECK(rig.lines(JournalOutcome::CONFIRMED).front().detail_.find("released by an operator") == 0);
    rig.bar(1, {target_of("10")});
    CHECK(rig.session.placed().empty());
    rig.show(polled(1, "0", {}));
    rig.bar(2, {target_of("10")});
    CHECK(rig.session.placed().size() == 1);
  }

  SECTION("a release that cannot be written keeps the order and stops the runner") {
    SerialRig rig({serial_line("old-1", JournalOutcome::ACCEPTED, "A", nullptr)});
    rig.journal.fail_ = true;
    CHECK_FALSE(rig.runner_instance.release_obligations(samsung(), "read the order list"));
    CHECK(rig.owed() == runner::ObligationState::OPERATOR);
    CHECK(rig.runner_instance.local_failure().has_value());
  }

  SECTION("a restored order's timeout starts with the first real clock reading") {
    SerialRig rig({pending, serial_line("p-1", JournalOutcome::ACCEPTED, "B")});
    rig.runner_instance.set_confirmation_timeout(std::chrono::minutes(10));
    rig.runner_instance.set_observed_at(at_hour(1));
    rig.show(polled(1, "0", {}));
    rig.runner_instance.refresh_unconfirmed();
    rig.runner_instance.confirm_from_history({});
    rig.show(polled(1, "0", {}));
    rig.runner_instance.refresh_unconfirmed();
    CHECK_FALSE(rig.runner_instance.ledger().requires_reconcile(samsung()));
    CHECK(rig.runner_instance.orders_unconfirmed_timed_out() == 0);
  }
}

TEST_CASE("a holdings read older than the one an order was decided against cannot account for it", "[serialized]") {
  // A sell decided against the read that confirmed a buy must not be discharged by an older, empty
  // read, or a later read lets a target sell a second time.
  SerialRig rig;
  rig.bar(1, {target_of("10")});
  rig.show(polled(4, "10", {}));
  rig.runner_instance.refresh_unconfirmed();
  REQUIRE(rig.owed() == runner::ObligationState::NONE);
  rig.bar(5, {target_of("0")});
  REQUIRE(rig.session.placed().size() == 2);

  rig.show(polled(3, "0", {}));
  rig.runner_instance.refresh_unconfirmed();
  CHECK(rig.owed() == runner::ObligationState::NAMED);
  CHECK(rig.lines(runner::JournalOutcome::CONFIRMED).size() == 1);
  rig.show(polled(6, "10", {}));
  rig.bar(7, {target_of("0")});
  CHECK(rig.session.placed().size() == 2);
}

TEST_CASE("history that contradicts an order is never read as accounting for it", "[serialized]") {
  using runner::JournalOutcome;
  const std::vector<runner::JournalEntry> accepted{
    serial_line("p-1", JournalOutcome::PENDING), serial_line("p-1", JournalOutcome::ACCEPTED, "B")
  };

  SECTION("more filled than it was for, beside exact holdings: held for an operator, durably") {
    SerialRig rig(accepted);
    rig.show(polled(1, "10", {}));
    rig.runner_instance.confirm_from_history({dated_row("B", at_hour(-1), "11", OrderStatus::FILLED)});
    CHECK(rig.owed() == runner::ObligationState::OPERATOR);
    CHECK(rig.lines(JournalOutcome::CONFIRMED).empty());
    REQUIRE(rig.lines(JournalOutcome::HELD).size() == 1);
    // And across a restart, whatever holdings then say.
    SerialRig restarted(rig.journal.records());
    restarted.show(polled(2, "10", {}));
    restarted.runner_instance.refresh_unconfirmed();
    CHECK(restarted.owed() == runner::ObligationState::OPERATOR);
  }

  SECTION("more filled than it was for, before holdings move: held, and a later exact read does not undo it") {
    SerialRig rig(accepted);
    rig.runner_instance.confirm_from_history({dated_row("B", at_hour(-1), "11", OrderStatus::FILLED)});
    rig.show(polled(1, "10", {}));
    rig.runner_instance.refresh_unconfirmed();
    CHECK(rig.owed() == runner::ObligationState::OPERATOR);
  }

  SECTION("pages that disagree on whether it ended say nothing, in either order") {
    for (const bool cancelled_first : {true, false}) {
      SerialRig rig(accepted);
      auto ended = dated_row("B", at_hour(-1), "0", OrderStatus::CANCELED);
      auto refused = dated_row("B", at_hour(-1), "0", OrderStatus::CANCEL_REJECTED);
      rig.runner_instance.confirm_from_history(
        cancelled_first ? std::vector<OrderSnapshot>{ended, refused} : std::vector<OrderSnapshot>{refused, ended}
      );
      CHECK(rig.owed() == runner::ObligationState::NAMED);
      CHECK(rig.lines(JournalOutcome::CONFIRMED).empty());
    }
  }

  SECTION("an ended row with no holdings ever read accounts for nothing filled") {
    SerialRig rig(accepted);
    rig.show(strategy::Portfolio<FakeBroker>{});
    rig.runner_instance.confirm_from_history({dated_row("B", at_hour(-1), "0")});
    CHECK(rig.owed() == runner::ObligationState::NONE);
  }
}

TEST_CASE("a name a ranged sweep gave from an undated row does not account for an order", "[serialized]") {
  // Through a broker whose history takes a range, the sweep named a restored order from
  // an undated row and holdings then accounted for it.
  SerialRigOf<RangedWorkingOrders> rig({serial_line("p-1", runner::JournalOutcome::PENDING)});
  REQUIRE(rig.owed() == runner::ObligationState::UNNAMED);
  rig.show(polled(0, "10", {}));
  auto undated = ended_row("B", OrderSide::BUY, "10", "10");
  undated.status_ = OrderStatus::FILLED;
  undated.type_ = OrderType::MARKET;
  undated.time_in_force_ = TimeInForce::DAY;
  undated.session_ = OrderSession::REGULAR;
  OrderPage page;
  page.orders_.push_back(undated);
  rig.session.set_history(page);
  rig.session.set_working_orders(WorkingOrders<FakeBroker>{});
  live::SessionSource<FakeSession<RangedWorkingOrders>, SwitchableJournal> source(rig.session, {samsung()});
  source.set_journal(rig.journal);
  rig.runner_instance.context().set_now(at_hour(1));
  REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
  CHECK(rig.owed() == runner::ObligationState::NAMED);
  CHECK(rig.lines(runner::JournalOutcome::CONFIRMED).empty());

  // A dated row of its send confirms the name, and the holdings in hand then account for it.
  page.orders_.front().ordered_at_ = at_hour(-1);
  rig.session.set_history(page);
  REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
  CHECK(rig.owed() == runner::ObligationState::NONE);
}

TEST_CASE("a target behind this runner's own resting stop is withheld before the stop is withdrawn", "[serialized]") {
  // A target must not withdraw the stop and then wait on it, leaving the position unprotected.
  auto stop = serial_line("s-1", runner::JournalOutcome::PENDING, "", "10");
  stop.side_ = OrderSide::SELL;
  stop.type_ = OrderType::STOP_LIMIT;
  stop.price_ = Decimal64::parse("69000");
  stop.trigger_price_ = Decimal64::parse("69500");
  auto stop_accepted = stop;
  stop_accepted.outcome_ = runner::JournalOutcome::ACCEPTED;
  stop_accepted.order_id_ = "S";
  auto resting = listed_row("S", OrderSide::SELL, "10", "0", OrderType::STOP_LIMIT);
  resting.order_.price_ = Decimal64::parse("69000");
  resting.order_.trigger_price_ = Decimal64::parse("69500");

  SerialRig rig({stop, stop_accepted});
  rig.show(polled(0, "10", {resting}));
  REQUIRE(rig.owed() == runner::ObligationState::NAMED);
  const auto report = rig.bar(1, {target_of("0")});
  CHECK(rig.session.canceled().empty());
  REQUIRE(report.withheld_plans_.size() == 1);
  CHECK(report.withheld_plans_.front().reason_ == runner::WithheldPlanReason::AWAITING_CONFIRMATION);
  CHECK(rig.runner_instance.targets_retained() == 1);
  CHECK(rig.runner_instance.deferred_targets().empty());

  // A stop this runner does not owe withdraws and defers as before.
  SerialRig unowed;
  unowed.show(polled(0, "10", {resting}));
  unowed.bar(1, {target_of("0")});
  CHECK(unowed.session.canceled().size() == 1);
  CHECK(unowed.runner_instance.deferred_targets().size() == 1);
}

TEST_CASE("an overshoot held in one process is still held after a restart", "[serialized]") {
  SerialRig rig;
  rig.bar(1, {target_of("10")});
  rig.show(polled(2, "15", {}));
  rig.runner_instance.refresh_unconfirmed();
  REQUIRE(rig.owed() == runner::ObligationState::OPERATOR);
  SerialRig restarted(rig.journal.records());
  restarted.show(polled(3, "10", {}));
  restarted.runner_instance.refresh_unconfirmed();
  CHECK(restarted.owed() == runner::ObligationState::OPERATOR);
  CHECK(restarted.lines(runner::JournalOutcome::CONFIRMED).empty());
}

TEST_CASE("an order accounted for just before a restart needs a holdings read made after it", "[serialized]") {
  // The journal's clock and the holdings' run together here, as they do live.
  SerialRig rig;
  rig.bar(1, {target_of("10")});
  rig.journal_now = at_hour(4);
  rig.show(polled(4, "10", {}));
  rig.runner_instance.refresh_unconfirmed();
  REQUIRE(rig.lines(runner::JournalOutcome::CONFIRMED).size() == 1);

  SerialRig restarted(rig.journal.records());
  CHECK(restarted.owed() == runner::ObligationState::NONE);
  restarted.show(polled(4, "10", {}));
  restarted.bar(5, {target_of("20")});
  CHECK(restarted.session.placed().empty());
  restarted.show(polled(6, "10", {}));
  restarted.bar(7, {target_of("20")});
  CHECK(restarted.session.placed().size() == 1);
}

TEST_CASE("a final fill the history supplies is taken in before holdings can account for the order", "[serialized]") {
  // The preliminary refresh must not account for the order from holdings, or from an earlier
  // cap, before the rows just supplied were read.
  using runner::JournalOutcome;
  const std::vector<runner::JournalEntry> accepted{
    serial_line("p-1", JournalOutcome::PENDING), serial_line("p-1", JournalOutcome::ACCEPTED, "B")
  };

  SECTION("four filled, and holdings show ten: held, not accounted for") {
    SerialRig rig(accepted);
    rig.show(polled(1, "10", {}));
    rig.runner_instance.confirm_from_history({dated_row("B", at_hour(-1), "4")});
    CHECK(rig.owed() == runner::ObligationState::OPERATOR);
    CHECK(rig.lines(JournalOutcome::CONFIRMED).empty());
  }

  SECTION("four filled, then ten: held, and no second buy") {
    SerialRig rig(accepted);
    rig.runner_instance.confirm_from_history({dated_row("B", at_hour(-1), "4")});
    REQUIRE(rig.owed() == runner::ObligationState::NAMED);
    rig.show(polled(1, "4", {}));
    rig.runner_instance.confirm_from_history({dated_row("B", at_hour(-1), "10", OrderStatus::FILLED)});
    CHECK(rig.owed() == runner::ObligationState::OPERATOR);
    CHECK(rig.lines(JournalOutcome::CONFIRMED).empty());
    rig.show(polled(2, "4", {}));
    rig.bar(3, {target_of("10")});
    CHECK(rig.session.placed().empty());
  }

  SECTION("the same final fill again is no contradiction") {
    SerialRig rig(accepted);
    rig.runner_instance.confirm_from_history({dated_row("B", at_hour(-1), "4")});
    rig.show(polled(1, "4", {}));
    rig.runner_instance.confirm_from_history({dated_row("B", at_hour(-1), "4")});
    CHECK(rig.owed() == runner::ObligationState::NONE);
  }
}

TEST_CASE("a listing reporting more filled than an order's history said it ended with holds it", "[serialized]") {
  // A listing must do more than delay the discharge: once it moved on, the old cap would account for the
  // order and a target would buy six more.
  using runner::JournalOutcome;
  SerialRig rig({serial_line("p-1", JournalOutcome::PENDING), serial_line("p-1", JournalOutcome::ACCEPTED, "B")});
  rig.runner_instance.confirm_from_history({dated_row("B", at_hour(-1), "4")});
  REQUIRE(rig.owed() == runner::ObligationState::NAMED);

  rig.session.set_working_orders(WorkingOrders<FakeBroker>{});
  live::SessionSource<SerialSession, SwitchableJournal> source(rig.session, {samsung()});
  source.set_journal(rig.journal);
  rig.show(polled(1, "4", {}));
  auto listed = listed_row("B", OrderSide::BUY, "10", "5");
  listed.order_.ordered_at_ = at_hour(-1);
  WorkingOrders<FakeBroker> orders;
  orders.orders_.push_back(listed);
  rig.session.set_working_orders(orders);
  REQUIRE(source.poll(runner::PollKind::WORKING_ORDERS, rig.runner_instance) == runner::PollOutcome::UPDATED);
  // Within the poll itself, before anything else runs.
  CHECK(rig.owed() == runner::ObligationState::OPERATOR);
  CHECK(rig.lines(JournalOutcome::HELD).size() == 1);

  // Gone from the listing, holdings still four: no account, no second buy, across a restart too.
  rig.session.set_working_orders(WorkingOrders<FakeBroker>{});
  REQUIRE(source.poll(runner::PollKind::WORKING_ORDERS, rig.runner_instance) == runner::PollOutcome::UPDATED);
  rig.runner_instance.ledger().resolve_after_reading_orders(samsung());
  rig.show(polled(2, "4", {}));
  rig.bar(3, {target_of("10")});
  CHECK(rig.session.placed().empty());
  CHECK(rig.lines(JournalOutcome::CONFIRMED).empty());
  SerialRig restarted(rig.journal.records());
  CHECK(restarted.owed() == runner::ObligationState::OPERATOR);
}

TEST_CASE(
  "a hold the journal could not record is kept, written later, and never turned into an account", "[serialized]"
) {
  // A failed HELD write must not leave the order an ordinary one: a later refresh would account for it
  // from its old cap, and after a restart a target would buy six more.
  using runner::JournalOutcome;
  SerialRig rig({serial_line("p-1", JournalOutcome::PENDING), serial_line("p-1", JournalOutcome::ACCEPTED, "B")});
  rig.runner_instance.confirm_from_history({dated_row("B", at_hour(-1), "4")});
  rig.show(polled(1, "4", {}));
  rig.journal.fail_ = true;
  rig.runner_instance.confirm_from_history({dated_row("B", at_hour(-1), "10", OrderStatus::FILLED)});
  CHECK(rig.runner_instance.local_failure().has_value());
  CHECK(rig.owed() == runner::ObligationState::OPERATOR);
  CHECK(rig.lines(JournalOutcome::HELD).empty());

  // The journal works again: the hold is written, nothing is accounted for, and the halt stays.
  rig.journal.fail_ = false;
  rig.runner_instance.refresh_unconfirmed();
  CHECK(rig.lines(JournalOutcome::HELD).size() == 1);
  CHECK(rig.lines(JournalOutcome::CONFIRMED).empty());
  CHECK(rig.owed() == runner::ObligationState::OPERATOR);
  CHECK(rig.runner_instance.local_failure().has_value());

  SerialRig restarted(rig.journal.records());
  CHECK(restarted.owed() == runner::ObligationState::OPERATOR);
  restarted.show(polled(2, "4", {}));
  restarted.bar(3, {target_of("10")});
  CHECK(restarted.session.placed().empty());
}

TEST_CASE(
  "a serialized order past the timeout is counted, and its instrument trades once holdings show it", "[serialized]"
) {
  // A timeout mark outlived the holdings that accounted for the order, and only an operator could lift it.
  SerialRig rig;
  rig.session.order_ids_ = {"B", "C"};
  rig.runner_instance.set_confirmation_timeout(std::chrono::minutes(1));
  rig.bar(1, {target_of("10")});
  REQUIRE(rig.session.placed().size() == 1);
  const auto read = [&](int hour, strategy::Portfolio<FakeBroker> portfolio) {
    rig.runner_instance.set_observed_at(at_hour(hour));
    rig.show(std::move(portfolio));
    rig.runner_instance.refresh_unconfirmed();
  };
  read(2, polled(2, "0", {listed_row("B", OrderSide::BUY, "10", "0")}));
  read(3, polled(3, "0", {}));
  read(4, polled(4, "0", {}));
  rig.runner_instance.confirm_from_history({});
  read(5, polled(5, "0", {}));
  CHECK(rig.runner_instance.orders_unconfirmed_timed_out() == 1);
  CHECK(rig.owed() == runner::ObligationState::NAMED);
  CHECK_FALSE(rig.runner_instance.ledger().requires_reconcile(samsung()));

  SECTION("still owed, it withholds the instrument") {
    const auto report = rig.bar(6, {target_of("20")});
    CHECK(rig.session.placed().size() == 1);
    REQUIRE(report.withheld_plans_.size() == 1);
    CHECK(report.withheld_plans_.front().reason_ == runner::WithheldPlanReason::AWAITING_CONFIRMATION);
  }

  SECTION("holdings that show it free the instrument") {
    read(6, polled(6, "10", {}));
    CHECK(rig.owed() == runner::ObligationState::NONE);
    CHECK(rig.lines(runner::JournalOutcome::CONFIRMED).size() == 1);
    rig.runner_instance.set_observed_at(at_hour(7));
    rig.bar(7, {target_of("20")});
    REQUIRE(rig.session.placed().size() == 2);
    CHECK(rig.session.placed()[1].quantity_ == Decimal64::parse("10"));
    CHECK(rig.runner_instance.orders_unconfirmed_timed_out() == 1);
  }

  SECTION("a mark from another cause outlives the confirmation") {
    rig.runner_instance.ledger().mark(samsung(), "a withdrawal request has an unknown outcome");
    read(6, polled(6, "10", {}));
    CHECK(rig.owed() == runner::ObligationState::NONE);
    CHECK(rig.runner_instance.ledger().requires_reconcile(samsung()));
  }
}

TEST_CASE("a serialized order never named still marks the ledger past the timeout", "[serialized]") {
  SerialRig rig;
  rig.session.fail_place_with(reply_lost());
  rig.runner_instance.set_confirmation_timeout(std::chrono::minutes(1));
  rig.bar(1, {target_of("10")});
  rig.session.heal_place();
  REQUIRE(rig.owed() == runner::ObligationState::UNNAMED);
  // A sweep found nothing and lifted its hold; the order stays owed, unnamed.
  rig.runner_instance.ledger().resolve_after_reading_orders(samsung());
  for (const int hour : {2, 3}) {
    rig.runner_instance.set_observed_at(at_hour(hour));
    rig.show(polled(hour, "0", {}));
    rig.runner_instance.refresh_unconfirmed();
  }
  CHECK(rig.runner_instance.orders_unconfirmed_timed_out() == 1);
  CHECK(rig.owed() == runner::ObligationState::UNNAMED);
  CHECK(rig.runner_instance.ledger().requires_reconcile(samsung()));
}

namespace {
/** A refusal as KIS, Kiwoom and Toss state one: in the reply's body, which their adapters classify `PROTOCOL`. */
BrokerError declared_refusal() {
  BrokerError error;
  error.category_ = ErrorCategory::PROTOCOL;
  error.reached_broker_ = true;
  error.broker_code_ = "40330000";
  error.message_ = "no quantity left to amend or cancel";
  return error;
}
} // namespace

TEST_CASE(
  "a target that could only withdraw an order still owed is kept until the order is accounted for", "[serialized]"
) {
  // A buy fills at once and holdings lag it. The strategy says flat, once: the stale picture is met by
  // withdrawing the buy alone, the broker refuses (the order is done), and the exit used to be forgotten.
  SerialRig rig;
  rig.session.order_ids_ = {"B", "S"};
  rig.bar(1, {target_of("10")});
  REQUIRE(rig.session.placed().size() == 1);
  rig.show(polled(2, "0", {}));

  SECTION("the broker rejects the withdrawal") {
    rig.session.fail_cancel_with(already_finished());
    const auto reversal = rig.bar(2, {target_of("0")});
    CHECK(rig.session.canceled().size() == 1);
    CHECK(reversal.withheld_plans_.empty());
    CHECK(rig.session.placed().size() == 1);
    CHECK(rig.runner_instance.targets_retained() == 1);
    CHECK(rig.owed() == runner::ObligationState::NAMED);

    // A newer read that still lags: the target waits for the order, so no second withdrawal goes.
    rig.show(polled(3, "0", {}));
    rig.runner_instance.retry_retained_targets();
    CHECK(rig.session.canceled().size() == 1);
    CHECK(rig.runner_instance.targets_retained() == 1);

    // Holdings show the ten: accounted for, and the exit goes, once, as an order of its own.
    rig.show(polled(4, "10", {}));
    rig.runner_instance.retry_retained_targets();
    REQUIRE(rig.session.placed().size() == 2);
    CHECK(rig.session.placed().back().side_ == OrderSide::SELL);
    CHECK(rig.session.placed().back().quantity_ == Decimal64::parse("10"));
    CHECK(rig.runner_instance.targets_retained() == 0);
    CHECK(rig.owed() == runner::ObligationState::NAMED);
    rig.show(polled(5, "10", {}));
    rig.runner_instance.retry_retained_targets();
    CHECK(rig.session.placed().size() == 2);
    CHECK(rig.session.canceled().size() == 1);
  }

  SECTION("the refusal reads as an unknown outcome, which marks the instrument") {
    rig.session.fail_cancel_with(declared_refusal());
    rig.bar(2, {target_of("0")});
    CHECK(rig.runner_instance.cancels_indeterminate() == 1);
    REQUIRE(rig.runner_instance.ledger().requires_reconcile(samsung()));
    CHECK(rig.runner_instance.targets_retained() == 1);

    // Holdings show the ten before a listing has settled the withdrawal: the exit is planned, withheld for
    // the mark and kept, read after read, with nothing sent.
    for (const int hour : {3, 4}) {
      rig.show(polled(hour, "10", {}));
      const auto retried = rig.runner_instance.retry_retained_targets();
      CHECK(rig.session.placed().size() == 1);
      REQUIRE(retried.withheld_.size() == 1);
      CHECK(retried.withheld_.front().reason_ == runner::WithheldReason::RECONCILE_REQUIRED);
      CHECK(retried.withheld_.front().detail_.find("retained") != std::string::npos);
      CHECK(rig.runner_instance.targets_retained() == 1);
    }
    CHECK(rig.session.canceled().size() == 1);

    // A listing settles the withdrawal. The same holdings read sends nothing; the next one sends the exit.
    rig.runner_instance.ledger().resolve_after_reading_orders(samsung());
    rig.runner_instance.retry_retained_targets();
    CHECK(rig.session.placed().size() == 1);
    rig.show(polled(5, "10", {}));
    rig.runner_instance.retry_retained_targets();
    REQUIRE(rig.session.placed().size() == 2);
    CHECK(rig.session.placed().back().side_ == OrderSide::SELL);
    CHECK(rig.session.placed().back().quantity_ == Decimal64::parse("10"));
    CHECK(rig.runner_instance.targets_retained() == 0);
  }
}

TEST_CASE("a reduction behind an unconfirmed exit is bought back once holdings show the exit", "[serialized]") {
  // The other branch of target reconciliation: twenty held, a sell of twenty fills, holdings still say
  // twenty, and the strategy says ten. The sell side is withdrawn and the replacement, net of the reserved
  // row, is nothing.
  SerialRig rig;
  rig.show(polled(0, "20", {}));
  rig.session.order_ids_ = {"S", "B"};
  rig.bar(1, {target_of("0")});
  REQUIRE(rig.session.placed().size() == 1);

  rig.show(polled(2, "20", {}));
  rig.session.fail_cancel_with(already_finished());
  rig.bar(2, {target_of("10")});
  CHECK(rig.session.canceled().size() == 1);
  CHECK(rig.session.placed().size() == 1);
  CHECK(rig.runner_instance.targets_retained() == 1);

  rig.show(polled(3, "0", {}));
  rig.runner_instance.retry_retained_targets();
  REQUIRE(rig.session.placed().size() == 2);
  CHECK(rig.session.placed().back().side_ == OrderSide::BUY);
  CHECK(rig.session.placed().back().quantity_ == Decimal64::parse("10"));
}

TEST_CASE(
  "a target kept behind a resting order it withdrew sends nothing more when the order ends unfilled", "[serialized]"
) {
  SerialRig rig;
  rig.session.order_ids_ = {"B"};
  rig.bar(1, {limit_target("10", "69000")});
  REQUIRE(rig.session.placed().size() == 1);
  const auto sent = rig.runner_instance.context().now();
  const auto resting = listed_row("B", OrderSide::BUY, "10", "0", OrderType::LIMIT);

  // Flat, said once: the broker's own row for the owed order is withdrawn, and the target is kept.
  rig.show(polled(2, "0", {resting}));
  rig.bar(2, {target_of("0")});
  CHECK(rig.session.canceled().size() == 1);
  CHECK(rig.runner_instance.targets_retained() == 1);

  // Still listed at a newer read: a second withdrawal would be refused, and none goes.
  rig.show(polled(3, "0", {resting}));
  rig.runner_instance.retry_retained_targets();
  CHECK(rig.session.canceled().size() == 1);
  CHECK(rig.runner_instance.targets_retained() == 1);

  // Its own dated row says it ended with nothing filled: accounted for, and the target is already met.
  rig.show(polled(4, "0", {}));
  rig.runner_instance.confirm_from_history({dated_row("B", sent, "0")});
  rig.runner_instance.retry_retained_targets();
  CHECK(rig.owed() == runner::ObligationState::NONE);
  CHECK(rig.runner_instance.targets_retained() == 0);
  CHECK(rig.session.placed().size() == 1);
  CHECK(rig.session.canceled().size() == 1);
}

TEST_CASE("a target withheld for an unresolved order is kept unless the same pass restated it", "[serialized]") {
  SerialRig rig;
  rig.session.order_ids_ = {"B"};
  rig.runner_instance.ledger().mark(samsung(), "a cancellation request has an unknown outcome");
  const auto settle_and_read = [&] {
    rig.runner_instance.ledger().resolve_after_reading_orders(samsung());
    rig.show(polled(2, "0", {}));
    rig.runner_instance.retry_retained_targets();
  };

  SECTION("a later target that needs nothing still wins") {
    // Every instruction is planned before any order is sent, so the buy is withheld after the flat target
    // has spoken. Kept, it would be bought when the mark cleared.
    const auto report = rig.bar(1, {target_of("10"), target_of("0")});
    REQUIRE(report.withheld_.size() == 1);
    CHECK(rig.runner_instance.targets_retained() == 0);
    settle_and_read();
    CHECK(rig.session.placed().empty());
  }

  SECTION("a later target is the one kept") {
    rig.bar(1, {target_of("10"), target_of("20")});
    CHECK(rig.runner_instance.targets_retained() == 1);
    settle_and_read();
    REQUIRE(rig.session.placed().size() == 1);
    CHECK(rig.session.placed().front().quantity_ == Decimal64::parse("20"));
  }

  SECTION("a later order for the instrument is not undone either") {
    rig.bar(1, {target_of("10"), buy("3")});
    CHECK(rig.runner_instance.targets_retained() == 0);
    settle_and_read();
    CHECK(rig.session.placed().empty());
  }
}

TEST_CASE("a target that withdraws an order this runner does not owe is not kept", "[serialized]") {
  SerialRig rig;
  rig.show(polled(1, "0", {listed_row("X", OrderSide::BUY, "10", "0", OrderType::LIMIT)}));
  rig.bar(1, {target_of("0")});
  CHECK(rig.session.canceled().size() == 1);
  CHECK(rig.runner_instance.targets_retained() == 0);
}

TEST_CASE("a target behind a restored order is kept whichever of its rows it withdraws", "[serialized]") {
  using runner::JournalOutcome;
  SerialRig rig({serial_line("p-1", JournalOutcome::PENDING), serial_line("p-1", JournalOutcome::ACCEPTED, "B")});
  REQUIRE(rig.owed() == runner::ObligationState::NAMED);

  SECTION("its reserved row carries no reference to withdraw by: nothing is sent, the target waits") {
    const auto report = rig.bar(1, {target_of("0")});
    CHECK(rig.session.canceled().empty());
    REQUIRE(report.rejected_cancel_.size() == 1);
    CHECK_FALSE(report.rejected_cancel_.front().by_broker_);
    CHECK(rig.runner_instance.targets_retained() == 1);

    // The listing later supplies the whole reference. The kept target does not withdraw again by itself;
    // stated again, it does.
    auto listed = listed_row("B", OrderSide::BUY, "10", "0");
    listed.ref_ = OrderRef<FakeBroker>{"B", "branch-7"};
    rig.show(polled(2, "0", {listed}));
    rig.runner_instance.retry_retained_targets();
    CHECK(rig.session.canceled().empty());
    CHECK(rig.runner_instance.targets_retained() == 1);
    rig.bar(3, {target_of("0")});
    CHECK(rig.session.canceled().size() == 1);
    CHECK(rig.runner_instance.targets_retained() == 1);
  }

  SECTION("the broker's row carries more than the order's number, and is the same order") {
    auto listed = listed_row("B", OrderSide::BUY, "10", "0");
    listed.ref_ = OrderRef<FakeBroker>{"B", "branch-7"};
    rig.show(polled(1, "0", {listed}));
    rig.bar(1, {target_of("0")});
    CHECK(rig.session.canceled().size() == 1);
    CHECK(rig.runner_instance.targets_retained() == 1);
  }
}

TEST_CASE("a statement queued before a retry replaces what was retained for its instrument", "[serialized]") {
  // `retry_retained_targets` appends what it releases to the context's queue. A caller driving the runner
  // itself may have queued a newer statement there, and the older one must not be settled after it.
  SerialRig rig;
  rig.session.order_ids_ = {"B", "S"};

  SECTION("a target kept for the ledger does not buy over a queued flat target") {
    rig.runner_instance.ledger().mark(samsung(), "a cancellation request has an unknown outcome");
    rig.bar(1, {target_of("10")});
    REQUIRE(rig.runner_instance.targets_retained() == 1);
    rig.runner_instance.ledger().resolve_after_reading_orders(samsung());
    rig.show(polled(2, "0", {}));

    SECTION("a queued target") {
      rig.runner_instance.context().submit(target_of("0"));
      rig.runner_instance.retry_retained_targets();
      rig.runner_instance.settle_closing();
      CHECK(rig.session.placed().empty());
      CHECK(rig.runner_instance.targets_retained() == 0);
    }
    SECTION("a queued order is the only one sent") {
      rig.runner_instance.context().submit(buy("3"));
      rig.runner_instance.retry_retained_targets();
      rig.runner_instance.settle_closing();
      REQUIRE(rig.session.placed().size() == 1);
      CHECK(rig.session.placed().front().quantity_ == Decimal64::parse("3"));
    }
    SECTION("a queued cancellation names an order, and the kept target still goes") {
      rig.runner_instance.context().cancel(OrderRef<FakeBroker>{"X", ""}, "operator");
      rig.runner_instance.retry_retained_targets();
      REQUIRE(rig.session.placed().size() == 1);
      CHECK(rig.session.placed().front().quantity_ == Decimal64::parse("10"));
    }
    SECTION("a queued target for another instrument leaves it") {
      const InstrumentId hynix{Country::KR, Venue::COMBINED, "000660"};
      auto hynix_reference = samsung_reference();
      hynix_reference.id_ = hynix;
      rig.runner_instance.context().set_instrument(hynix_reference);
      rig.runner_instance.context().set_last_price(hynix, Decimal64::parse("100000"));
      auto other = target_of("5");
      other.instrument_ = hynix;
      rig.runner_instance.context().submit(other);
      rig.runner_instance.retry_retained_targets();
      REQUIRE(rig.session.placed().size() == 2);
      CHECK(rig.session.placed()[0].instrument_ == hynix);
      CHECK(rig.session.placed()[1].instrument_ == samsung());
    }
  }

  SECTION("an exit kept behind a filled buy does not sell under a queued target that wants the buy") {
    rig.bar(1, {target_of("10")});
    REQUIRE(rig.session.placed().size() == 1);
    rig.show(polled(2, "0", {}));
    rig.session.fail_cancel_with(already_finished());
    rig.bar(2, {target_of("0")});
    REQUIRE(rig.runner_instance.targets_retained() == 1);

    rig.show(polled(3, "10", {}));
    rig.runner_instance.context().submit(target_of("10"));
    rig.runner_instance.retry_retained_targets();
    rig.runner_instance.settle_closing();
    CHECK(rig.session.placed().size() == 1);
    CHECK(rig.runner_instance.targets_retained() == 0);
  }
}

TEST_CASE("a target below zero on a cash account is refused before anything is sent", "[serialized][short]") {
  // What a short target becomes at a broker that takes cash orders only: a sell of shares the account does
  // not hold. Sent, the broker refuses it in its reply, which reads as an unknown outcome and leaves the
  // order owed until an operator releases it. The guard's sellable check, on by default, refuses it here.
  SerialRig rig;
  rig.session.order_ids_ = {"A", "B"};

  SECTION("from flat: nothing is sent, journaled or owed, and the instrument still trades") {
    const auto report = rig.bar(1, {target_of("-1")});
    CHECK(rig.session.placed().empty());
    REQUIRE(report.refused_.size() == 1);
    CHECK(report.refused_.front().reason_ == strategy::GuardReason::QUANTITY_NOT_SELLABLE);
    CHECK(rig.journal.records().empty());
    CHECK(rig.owed() == runner::ObligationState::NONE);
    CHECK_FALSE(rig.runner_instance.ledger().requires_reconcile(samsung()));

    rig.bar(2, {target_of("10")});
    REQUIRE(rig.session.placed().size() == 1);
    CHECK(rig.session.placed().front().side_ == OrderSide::BUY);
  }

  SECTION("through zero: refused whole rather than clipped to the holding, and flat is still allowed") {
    rig.show(polled(0, "5", {}));
    const auto report = rig.bar(1, {target_of("-1")});
    CHECK(rig.session.placed().empty());
    REQUIRE(report.refused_.size() == 1);
    CHECK(report.refused_.front().reason_ == strategy::GuardReason::QUANTITY_NOT_SELLABLE);

    rig.bar(2, {target_of("0")});
    REQUIRE(rig.session.placed().size() == 1);
    CHECK(rig.session.placed().front().side_ == OrderSide::SELL);
    CHECK(rig.session.placed().front().quantity_ == Decimal64::parse("5"));
  }
}

TEST_CASE(
  "a short target behind a resting stop withdraws the stop before the guard can refuse its sell", "[serialized][short]"
) {
  // The guard refuses placements, and a target's withdrawals go out before the guard sees its orders. So a
  // target below zero behind a protective stop withdraws the stop and waits for it; the sell it then needs
  // would be refused. Pinned as what happens: a refused short is not always "nothing was sent".
  auto resting = listed_row("STOP-1", OrderSide::SELL, "10", "0", OrderType::STOP_LIMIT);
  resting.order_.price_ = Decimal64::parse("69000");
  resting.order_.trigger_price_ = Decimal64::parse("69500");

  SerialRig rig;
  rig.show(polled(0, "10", {resting}));
  const auto report = rig.bar(1, {target_of("-5")});
  CHECK(rig.session.canceled().size() == 1);
  CHECK(rig.session.placed().empty());
  CHECK(report.refused_.empty());
  REQUIRE(rig.runner_instance.deferred_targets().size() == 1);

  // The stop is gone from the listing and holdings are read again: the target is released, and the sell
  // of fifteen it needs is refused. The ten are still held, and the stop is not.
  rig.show(polled(2, "10", {}));
  const auto released = rig.runner_instance.retry_deferred_on_one_snapshot();
  CHECK(rig.runner_instance.deferred_targets().empty());
  CHECK(rig.session.placed().empty());
  REQUIRE(released.refused_.size() == 1);
  CHECK(released.refused_.front().reason_ == strategy::GuardReason::QUANTITY_NOT_SELLABLE);
}

namespace {

/** A loop clock the test and its fake broker can both read: the program takes its clock by value. */
struct SharedLoopClock {
  runner::ManualClock* clock_{nullptr};
  std::chrono::system_clock::time_point now() const noexcept {
    return clock_->now();
  }
  std::chrono::steady_clock::time_point monotonic_now() const noexcept {
    return clock_->monotonic_now();
  }
  void wait_for(std::chrono::nanoseconds duration) noexcept {
    clock_->wait_for(duration);
  }
};

/**
 * A broker whose holdings show a fill only `lag_` after the order was taken, and whose operator asks for
 * a stop the moment the program's first order is in.
 *
 * Every read is stamped at the loop's clock, as a real reply is at its arrival. The listing is always
 * empty: a market order that fills at once is never in it.
 */
struct LaggingAccount : ProgramSession {
  runner::ManualClock* clock_{nullptr};
  runner::StopSource* stop_{nullptr};
  runner::StopIntent word_{runner::StopIntent::FLATTEN};
  std::chrono::seconds lag_{3};
  Decimal64 held_at_start_{Decimal64::parse("0")};
  bool lose_first_reply_{false};
  bool lost_{false};

  Result<Placed> place(OrderRequest order) {
    if (lose_first_reply_ && !lost_) {
      // Never reached the broker; this machine cannot know that.
      lost_ = true;
      stop_->request(word_);
      BrokerError error;
      error.category_ = ErrorCategory::TRANSPORT;
      return Result<Placed>(error);
    }
    auto placed = ProgramSession::place(order);
    if (placed) {
      fills_.push_back(Fill{clock_->now(), order.side_, order.quantity_});
      if (fills_.size() == 1 && stop_ != nullptr) {
        stop_->request(word_);
      }
    }
    return placed;
  }

  Result<HoldingsSnapshot> holdings() {
    ++holdings_reads_;
    auto held = held_at_start_;
    for (const auto& fill : fills_) {
      if (clock_->now() - fill.at_ >= lag_) {
        held =
          fill.side_ == OrderSide::BUY ? *decimal_add(held, fill.quantity_) : *decimal_subtract(held, fill.quantity_);
      }
    }
    HoldingsSnapshot snapshot;
    snapshot.received_at_ = clock_->now();
    if (held.coefficient() != 0) {
      HoldingPosition position;
      position.instrument_ = samsung();
      position.quantity_ = held;
      snapshot.positions_.push_back(position);
    }
    state_sellable(snapshot);
    return Result<HoldingsSnapshot>(std::move(snapshot));
  }

  Result<WorkingOrders<FakeBroker>> working_orders() {
    ++listing_reads_;
    WorkingOrders<FakeBroker> listing;
    listing.received_at_ = clock_->now();
    return Result<WorkingOrders<FakeBroker>>(std::move(listing));
  }

  struct Fill {
    std::chrono::system_clock::time_point at_;
    OrderSide side_;
    Decimal64 quantity_;
  };
  std::vector<Fill> fills_;
  std::size_t holdings_reads_{0};
  std::size_t listing_reads_{0};
};

/** The program's settings for a run that a stop ends: the account read once a minute, bars every second. */
live_program::Settings slow_account_settings(const TempPath& journal, const TempPath& control) {
  auto settings = program_settings(journal, control);
  settings.schedule_.holdings_ = std::chrono::seconds(60);
  settings.schedule_.working_orders_ = std::chrono::seconds(60);
  settings.max_iterations_ = 0;
  return settings;
}

/** Holds `quantity` shares: one to buy from flat, none to sell what is held. */
HoldsShares holds(const char* quantity) {
  return HoldsShares{Decimal64::parse(quantity)};
}

} // namespace

TEST_CASE(
  "a flatten that lands on an order holdings do not show yet waits for them and then closes",
  "[live][program][closing-wait]"
) {
  // The production program, journaled and serialized. The order fills at once; holdings show it three
  // seconds later; the operator's flatten arrives in between. Built at once, the closing pass withdraws
  // an order that has filled and closes nothing; seen on both brokers' demo servers.
  const TempPath journal("atl-test-program-closing-wait.jsonl");
  const TempPath control("atl-test-program-closing-wait.stop");
  runner::ManualClock clock{program_start()};
  runner::StopSource stop;
  LaggingAccount session;
  session.clock_ = &clock;
  session.stop_ = &stop;
  session.set_reference(samsung_reference());
  session.set_bars(two_bars("70000", "71000"));
  std::ostringstream out;
  auto settings = slow_account_settings(journal, control);

  SECTION("a buy: the wait reads again, the share is there, and it is sold, once") {
    const auto exit = live_program::trade(session, holds("1"), settings, stop, out, SharedLoopClock{&clock});
    INFO(out.str());
    CHECK(exit == live_program::Exit::CLEAN);
    REQUIRE(session.placed().size() == 2);
    CHECK(session.placed()[0].side_ == OrderSide::BUY);
    CHECK(session.placed()[1].side_ == OrderSide::SELL);
    CHECK(session.placed()[1].quantity_ == Decimal64::parse("1"));
    CHECK(session.canceled().empty());
    CHECK(out.str().find("closing complete: yes") != std::string::npos);
    // One more read of each, five seconds after the first, not at the one-minute cadence.
    CHECK(session.holdings_reads_ == 2);
    CHECK(clock.now() - program_start() < std::chrono::seconds(15));
  }

  SECTION("a sell: the wait reads again, nothing is held, and nothing more is sent") {
    session.held_at_start_ = Decimal64::parse("1");
    const auto exit = live_program::trade(session, holds("0"), settings, stop, out, SharedLoopClock{&clock});
    INFO(out.str());
    CHECK(exit == live_program::Exit::CLEAN);
    REQUIRE(session.placed().size() == 1);
    CHECK(session.placed()[0].side_ == OrderSide::SELL);
    CHECK(session.canceled().empty());
  }

  SECTION("holdings that lag past the wait: the pass runs as it did, and says the wait ran out") {
    session.lag_ = std::chrono::seconds(300);
    const auto exit = live_program::trade(session, holds("1"), settings, stop, out, SharedLoopClock{&clock});
    INFO(out.str());
    CHECK(exit == live_program::Exit::CLOSING_INCOMPLETE);
    CHECK(session.placed().size() == 1);
    CHECK(out.str().find("the stop waited") != std::string::npos);
    // The read at the start, one every five seconds while the wait lasts, and a last one as its limit
    // passes: not once, and not every tick.
    CHECK(session.holdings_reads_ == 7);
    CHECK(clock.now() - program_start() >= std::chrono::seconds(30));
    CHECK(clock.now() - program_start() < std::chrono::seconds(40));
  }

  SECTION("with no wait, the pass is the old one") {
    settings.closing_wait_ = std::chrono::seconds(0);
    const auto exit = live_program::trade(session, holds("1"), settings, stop, out, SharedLoopClock{&clock});
    INFO(out.str());
    CHECK(exit == live_program::Exit::CLOSING_INCOMPLETE);
    CHECK(session.placed().size() == 1);
    CHECK(session.holdings_reads_ == 1);
    CHECK(out.str().find("the stop waited") == std::string::npos);
  }

  SECTION("an order whose reply was lost stays owed through empty listings and the whole wait") {
    // Serialized, a sweep only names an order: absence from a listing is not proof it was never placed.
    session.lose_first_reply_ = true;
    session.set_history(OrderPage{});
    settings.closing_wait_ = std::chrono::seconds(200);
    const auto exit = live_program::trade(session, holds("1"), settings, stop, out, SharedLoopClock{&clock});
    INFO(out.str());
    CHECK(exit == live_program::Exit::CLOSING_INCOMPLETE);
    CHECK(session.placed().empty());
    CHECK(session.canceled().empty());
    CHECK(out.str().find("the stop waited 200 s") != std::string::npos);
  }

  SECTION("a withdraw waits the same way and then has nothing to withdraw") {
    session.word_ = runner::StopIntent::WITHDRAW;
    const auto exit = live_program::trade(session, holds("1"), settings, stop, out, SharedLoopClock{&clock});
    INFO(out.str());
    CHECK(exit == live_program::Exit::CLEAN);
    CHECK(session.placed().size() == 1);
    CHECK(session.canceled().empty());
  }
}

namespace {

using SerialRunner = SerialRunnerOf<WithWorkingOrders>;

/**
 * A source for a serialized rig under a loop: every poll reports no change (the rig installs the
 * portfolio itself), and a test can have the working-order poll do something on its nth call.
 */
struct QuietSource {
  static constexpr bool provides_working_orders = true;
  static constexpr bool reports_buying_power = true;
  std::size_t working_polls_{0};
  std::size_t act_on_working_poll_{0};
  std::function<void()> act_;
  bool holdings_fail_{false};
  std::size_t holdings_polls_{0};
  std::size_t act_on_holdings_poll_{0};
  runner::ManualClock* clock_{nullptr};
  /** When the working-order endpoint was polled, on `clock_`. */
  std::vector<std::chrono::system_clock::time_point> working_asked_;

  runner::PollOutcome poll(runner::PollKind kind, SerialRunner&) {
    if (kind == runner::PollKind::WORKING_ORDERS && clock_ != nullptr) {
      working_asked_.push_back(clock_->now());
    }
    if (kind == runner::PollKind::WORKING_ORDERS && ++working_polls_ == act_on_working_poll_ && act_) {
      act_();
    }
    if (kind == runner::PollKind::HOLDINGS && ++holdings_polls_ == act_on_holdings_poll_ && act_) {
      act_();
    }
    if (kind == runner::PollKind::HOLDINGS && holdings_fail_) {
      return runner::PollOutcome::FAILED;
    }
    return runner::PollOutcome::UNCHANGED;
  }
  runner::PollOutcome read_order_list(SerialRunner&) {
    return runner::PollOutcome::UPDATED;
  }
};

using SerialLoop = runner::PollingLoop<SerialRunner, QuietSource, runner::ManualClock>;

/** A loop over a serialized rig whose account was last read at hour `hour`, polled every second. */
SerialLoop loop_over(SerialRig& rig, QuietSource& source, int hour) {
  runner::PollSchedule schedule;
  schedule.bars_.reset();
  schedule.holdings_ = std::chrono::seconds(1);
  schedule.working_orders_ = std::chrono::seconds(1);
  schedule.tick_ = std::chrono::seconds(1);
  SerialLoop loop(rig.runner_instance, source, schedule, runner::ManualClock{polled(hour, "0", {}).as_of_});
  loop.allow_unbounded_portfolio_age();
  return loop;
}

} // namespace

TEST_CASE(
  "a stop does not withdraw again an order whose withdrawal the broker already took", "[serialized][closing-wait]"
) {
  // Seen on Kiwoom's demo: a far limit withdrawn six seconds before a flatten was withdrawn again by the
  // closing pass, refused, and the refusal read as an unknown outcome.
  enum class Row { SAME_ORDER, NEXT_DAY, UNDATED };
  for (const auto word : {runner::StopIntent::WITHDRAW, runner::StopIntent::FLATTEN}) {
    for (const auto shown : {Row::SAME_ORDER, Row::NEXT_DAY, Row::UNDATED}) {
      SerialRig rig;
      rig.session.order_ids_ = {"B"};
      rig.bar(1, {limit_target("10", "69000")});
      const auto sent = rig.runner_instance.context().now();
      auto resting = listed_row("B", OrderSide::BUY, "10", "0", OrderType::LIMIT);
      resting.order_.ordered_at_ = sent;
      rig.show(polled(2, "0", {resting}));
      rig.runner_instance.context().cancel(resting.ref_, "strategy");
      rig.runner_instance.settle_closing();
      REQUIRE(rig.session.canceled().size() == 1);
      // A broker reuses its order numbers from day to day: the same number a day later, or with no date
      // at all, is not known to be the order that was withdrawn.
      if (shown == Row::NEXT_DAY) {
        resting.order_.ordered_at_ = sent + std::chrono::hours(24);
        rig.show(polled(26, "0", {resting}));
      } else if (shown == Row::UNDATED) {
        resting.order_.ordered_at_.reset();
        rig.show(polled(2, "0", {resting}));
      }

      QuietSource source;
      auto loop = loop_over(rig, source, shown == Row::NEXT_DAY ? 26 : 2);
      runner::StopSource stop;
      stop.request(word);
      const auto report = loop.run(stop, 0);

      // It waited for the order's history to account for it, which this source never brings, and then ran
      // its pass with the row still listed.
      CAPTURE(runner::stop_intent_name(word), static_cast<int>(shown));
      CHECK(report.closing_wait_expired_);
      CHECK(rig.session.placed().size() == 1);
      if (shown == Row::SAME_ORDER) {
        CHECK(rig.session.canceled().size() == 1);
        CHECK(report.withdrawn_ == 0);
      } else {
        CHECK(rig.session.canceled().size() == 2);
        CHECK(report.withdrawn_ == 1);
      }
    }
  }
}

TEST_CASE("a stop discards a target waiting on a resting stop order", "[serialized][closing-wait]") {
  auto resting = listed_row("STOP-1", OrderSide::SELL, "10", "0", OrderType::STOP_LIMIT);
  resting.order_.price_ = Decimal64::parse("69000");
  resting.order_.trigger_price_ = Decimal64::parse("69500");
  SerialRig rig;
  rig.show(polled(0, "10", {resting}));
  rig.bar(1, {target_of("0")});
  REQUIRE(rig.runner_instance.deferred_targets().size() == 1);

  QuietSource source;
  auto loop = loop_over(rig, source, 0);
  runner::StopSource stop;

  SECTION("when the stop is carried out") {
    stop.request(runner::StopIntent::QUIESCE);
    loop.run(stop, 0);
  }

  SECTION("when the run is abandoned in the iteration that first saw the stop") {
    // Before the stop is taken up at all: the first poll fails and the run ends there.
    source.holdings_fail_ = true;
    runner::FailurePolicy policy;
    policy.consecutive_limit_ = 1;
    loop.set_failure_policy(policy);
    stop.request(runner::StopIntent::WITHDRAW);
    const auto report = loop.run(stop, 0);
    REQUIRE(report.abandoned_);
    CHECK(report.closing_interrupted_);
    CHECK(rig.runner_instance.guard().halted(strategy::HaltReason::STOPPING));
  }

  // Released after the stop, by a resumed runner, it would sell what the operator stopped to keep.
  CHECK(rig.runner_instance.deferred_targets().empty());
}

TEST_CASE("a flatten waits for a mark on what it has to close", "[serialized][closing-wait]") {
  // A cancel of unknown outcome marks its instrument, and a closing sell for a marked instrument is
  // withheld. A listing read that settles the mark is worth waiting for.
  SerialRig rig;
  rig.session.order_ids_ = {"S"};
  rig.show(polled(1, "10", {}));
  rig.runner_instance.ledger().mark(samsung(), "a cancellation request has an unknown outcome");
  QuietSource source;
  auto loop = loop_over(rig, source, 1);
  runner::StopSource stop;
  stop.request(runner::StopIntent::FLATTEN);

  SECTION("settled inside the wait: the ten are sold") {
    source.act_on_working_poll_ = 3;
    source.act_ = [&] {
      rig.runner_instance.ledger().resolve_after_reading_orders(samsung());
    };
    const auto report = loop.run(stop, 0);
    CHECK_FALSE(report.closing_wait_expired_);
    CHECK(report.closing_waited_ > std::chrono::nanoseconds::zero());
    REQUIRE(rig.session.placed().size() == 1);
    CHECK(rig.session.placed().front().side_ == OrderSide::SELL);
    CHECK(rig.session.placed().front().quantity_ == Decimal64::parse("10"));
    CHECK(report.closing_complete());
  }

  SECTION("not settled in time: the sell is withheld, as it was, and the report says so") {
    const auto report = loop.run(stop, 0);
    CHECK(report.closing_wait_expired_);
    CHECK(rig.session.placed().empty());
    CHECK(report.closing_withheld_ == 1);
    CHECK_FALSE(report.closing_complete());
  }

  SECTION("under an operator's hold or the runner's own, the pass can send nothing: no wait") {
    SECTION("operator") {
      rig.runner_instance.guard().halt(strategy::HaltReason::OPERATOR);
    }
    SECTION("local failure") {
      rig.runner_instance.halt_locally("a test's failure");
    }
    const auto report = loop.run(stop, 0);
    CHECK(report.iterations_ == 1);
    CHECK_FALSE(report.closing_wait_expired_);
    CHECK(rig.session.placed().empty());
    CHECK_FALSE(report.closing_complete());
    // And nothing paced: the poll after the order-list read is made in this iteration, as without a wait.
    CHECK(source.working_polls_ == 1);
  }
}

TEST_CASE("a flatten whose withdrawal is slow still sends its close", "[serialized][closing-wait]") {
  // Ten held behind a resting sell of four: the pass withdraws the four and closes six, sized before the
  // withdrawal went out. The withdrawal takes two minutes, past the portfolio age: the close is aged when it was
  // sized, not when it goes out, so the flatten does not become a bare withdrawal.
  SerialRig rig;
  rig.session.order_ids_ = {"S"};
  rig.show(polled(1, "10", {listed_row("R", OrderSide::SELL, "4", "0", OrderType::LIMIT)}));
  QuietSource source;
  rig.runner_instance.set_intraday_live(true);
  auto loop = loop_over(rig, source, 1);
  loop.set_maximum_portfolio_age(std::chrono::minutes(1));
  rig.session.on_cancel_ = [&loop]() {
    loop.clock().advance(std::chrono::minutes(2));
  };
  runner::StopSource stop;
  stop.request(runner::StopIntent::FLATTEN);
  const auto report = loop.run(stop, 0);
  CHECK(report.withdrawn_ == 1);
  REQUIRE(rig.session.placed().size() == 1);
  CHECK(rig.session.placed().front().side_ == OrderSide::SELL);
  CHECK(rig.session.placed().front().quantity_ == Decimal64::parse("6"));
}

TEST_CASE("a flatten does not wait for an order held for an operator", "[serialized][closing-wait]") {
  // No read gives an account of it: only `release_obligations` does. Fifteen held where a buy of ten from
  // none explains ten; then still held, and marked with it, or gone since.
  for (const char* held : {"15", "0"}) {
    SerialRig rig;
    rig.session.order_ids_ = {"B"};
    rig.bar(1, {target_of("10")});
    REQUIRE(rig.session.placed().size() == 1);
    rig.show(polled(2, "15", {}));
    rig.runner_instance.refresh_unconfirmed();
    rig.show(polled(3, held, {}));
    rig.runner_instance.refresh_unconfirmed();
    REQUIRE(rig.owed() == runner::ObligationState::OPERATOR);
    REQUIRE(rig.runner_instance.ledger().requires_reconcile(samsung()));
    QuietSource source;
    auto loop = loop_over(rig, source, 3);
    runner::StopSource stop;
    stop.request(runner::StopIntent::FLATTEN);

    const auto report = loop.run(stop, 0);
    CAPTURE(held);
    CHECK(report.iterations_ == 1);
    CHECK_FALSE(report.closing_wait_expired_);
    CHECK(rig.session.placed().size() == 1);
  }
}

TEST_CASE(
  "a flatten does not wait for an order that is simply resting, and cannot close behind it in one pass",
  "[serialized][closing-wait]"
) {
  // The limit of the wait, pinned: only the pass can withdraw a resting order, and a serialized runner
  // then owes that order until it is accounted for, so the holding is not closed by this stop.
  SerialRig rig;
  rig.session.order_ids_ = {"B", "S"};
  rig.show(polled(0, "10", {}));
  rig.bar(1, {limit_target("20", "69000")});
  REQUIRE(rig.session.placed().size() == 1);
  // Dated as the broker lists it: recognizably this runner's order, and not one it has withdrawn.
  auto resting = listed_row("B", OrderSide::BUY, "10", "0", OrderType::LIMIT);
  resting.order_.ordered_at_ = rig.runner_instance.context().now();
  rig.show(polled(2, "10", {resting}));

  QuietSource source;
  auto loop = loop_over(rig, source, 2);
  runner::StopSource stop;
  stop.request(runner::StopIntent::FLATTEN);
  const auto report = loop.run(stop, 0);

  CHECK(report.closing_waited_ == std::chrono::nanoseconds::zero());
  CHECK(rig.session.canceled().size() == 1);
  CHECK(rig.session.placed().size() == 1);
  CHECK(report.closing_withheld_ == 1);
  CHECK_FALSE(report.closing_complete());
}

// ---------------------------------------------------------------------------------------------------
// An order a sweep did not find (a serialized runner keeps it owed): the search goes on, and a run stops
// placing once nobody has been able to account for it for too long.

namespace {

/** A market buy of ten as a broker's history lists it, dated. */
OrderSnapshot market_row(
  const char* id, std::chrono::system_clock::time_point ordered_at, const char* filled = "10",
  OrderStatus status = OrderStatus::FILLED
) {
  auto row = dated_row(id, ordered_at, filled, status);
  row.type_ = OrderType::MARKET;
  row.time_in_force_ = TimeInForce::DAY;
  row.session_ = OrderSession::REGULAR;
  return row;
}

OrderPage page_of(std::vector<OrderSnapshot> rows) {
  OrderPage page;
  page.orders_ = std::move(rows);
  return page;
}

/** The lines of a placement sent an hour before the rig starts, whose reply was lost and that a sweep did not find. */
std::vector<runner::JournalEntry> unfound_lines(const char* id = "p-1", const char* baseline = "0") {
  return {
    serial_line(id, runner::JournalOutcome::PENDING, "", baseline),
    serial_line(id, runner::JournalOutcome::INDETERMINATE, "", baseline),
    serial_line(id, runner::JournalOutcome::RESOLVED, "", baseline),
  };
}

using SerialSource = live::SessionSource<SerialSession, SwitchableJournal>;

/** The source of a serialized rig, reading an empty order list and `history`. */
SerialSource source_over(SerialRig& rig, OrderPage history = {}) {
  rig.session.set_working_orders(WorkingOrders<FakeBroker>{});
  rig.session.set_history(std::move(history));
  SerialSource source(rig.session, {samsung()});
  source.set_journal(rig.journal);
  return source;
}

} // namespace

TEST_CASE(
  "a sweep that finds no order says what it read, and a serialized runner goes on owing it", "[serialized][unfound]"
) {
  SerialRig rig;
  rig.session.fail_place_with(reply_lost());
  rig.bar(1, {target_of("10")});
  rig.session.heal_place();
  REQUIRE(rig.owed() == runner::ObligationState::UNNAMED);
  auto source = source_over(rig);
  rig.runner_instance.set_observed_at(at_hour(2));

  REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
  REQUIRE(source.last_reconcile().matches_.size() == 1);
  CHECK(source.last_reconcile().matches_.front().verdict_ == runner::MatchVerdict::NOT_PLACED);
  REQUIRE(rig.lines(runner::JournalOutcome::RESOLVED).size() == 1);
  const auto detail = rig.lines(runner::JournalOutcome::RESOLVED).front().detail_;
  CHECK(detail.find("does not exist") == std::string::npos);
  CHECK(detail.find("no matching order was found among the rows read") != std::string::npos);
  CHECK(detail.find("keeps the order owed") != std::string::npos);
  CHECK(rig.owed() == runner::ObligationState::UNNAMED);
  CHECK_FALSE(rig.runner_instance.ledger().requires_reconcile(samsung()));
}

TEST_CASE("an order no sweep found is named once its dated row appears", "[serialized][unfound]") {
  using runner::JournalOutcome;

  SECTION("in the process that sent it, and holdings then account for it") {
    SerialRig rig;
    rig.session.fail_place_with(reply_lost());
    rig.bar(1, {target_of("10")});
    rig.session.heal_place();
    auto source = source_over(rig);
    rig.runner_instance.set_observed_at(at_hour(2));
    REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
    REQUIRE(rig.owed() == runner::ObligationState::UNNAMED);

    // Nothing new: the search is made and changes nothing.
    const auto calls = rig.session.history_calls();
    REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
    CHECK(rig.session.history_calls() > calls);
    CHECK(rig.lines(JournalOutcome::RESOLVED).size() == 1);
    CHECK(rig.owed() == runner::ObligationState::UNNAMED);

    // The broker's history shows it at last, filled. Marked meanwhile, as its timeout would.
    rig.runner_instance.ledger().mark(samsung(), "not accounted for within the confirmation timeout");
    rig.session.set_history(page_of({market_row("B", at_hour(1))}));
    REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
    REQUIRE(rig.lines(JournalOutcome::RESOLVED).size() == 2);
    CHECK(rig.lines(JournalOutcome::RESOLVED).back().order_id_ == "B");
    CHECK(rig.owed() == runner::ObligationState::NAMED);
    CHECK_FALSE(rig.runner_instance.ledger().requires_reconcile(samsung()));
    // The one whose reply was lost; never a second.
    CHECK(rig.session.placed().size() == 1);
    // A named order is not searched for again.
    REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
    CHECK(rig.lines(JournalOutcome::RESOLVED).size() == 2);
    rig.show(polled(3, "10", {}));
    rig.runner_instance.refresh_unconfirmed();
    CHECK(rig.owed() == runner::ObligationState::NONE);
    REQUIRE(rig.lines(JournalOutcome::CONFIRMED).size() == 1);
    CHECK(rig.lines(JournalOutcome::CONFIRMED).front().order_id_ == "B");
    // And the search ends with the name.
    const auto after = rig.session.history_calls();
    REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
    CHECK(rig.session.history_calls() == after);
  }

  SECTION("after a restart, from the journal alone") {
    SerialRig rig(unfound_lines());
    REQUIRE(rig.owed() == runner::ObligationState::UNNAMED);
    auto source = source_over(rig, page_of({market_row("B", at_hour(-1))}));
    rig.runner_instance.set_observed_at(at_hour(1));
    REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
    CHECK(rig.owed() == runner::ObligationState::NAMED);
    REQUIRE(rig.runner_instance.obligations().size() == 1);
    CHECK(rig.runner_instance.obligations().front().order_id_ == "B");
    CHECK(rig.runner_instance.obligations().front().instrument_ == samsung());
    // A second restart reads the name from the second line.
    SerialRig again(rig.journal.records());
    CHECK(again.owed() == runner::ObligationState::NAMED);
  }
}

TEST_CASE("the later search acts on one dated row of the order's own and on nothing else", "[serialized][unfound]") {
  using runner::JournalOutcome;
  SerialRig rig(unfound_lines());
  rig.runner_instance.set_observed_at(at_hour(1));
  const auto unchanged = [&] {
    return rig.owed() == runner::ObligationState::UNNAMED && rig.lines(JournalOutcome::RESOLVED).size() == 1;
  };

  SECTION("an undated row of the same shape may be another day's order") {
    // In the order list, where KIS dates no row: the first sweep would take it, within its window.
    WorkingOrder<FakeBroker> undated;
    undated.order_ = market_row("B", at_hour(-1), "0", OrderStatus::PENDING);
    undated.order_.ordered_at_.reset();
    undated.ref_.primary_ = "B";
    WorkingOrders<FakeBroker> listing;
    listing.orders_.push_back(undated);
    auto source = source_over(rig);
    rig.session.set_working_orders(listing);
    REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
    CHECK(unchanged());
  }

  SECTION("a row dated outside its send is not it") {
    auto source = source_over(rig, page_of({market_row("B", at_hour(-3))}));
    REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
    CHECK(unchanged());
  }

  SECTION("two rows that could be it decide nothing") {
    auto source = source_over(rig, page_of({market_row("B", at_hour(-1)), market_row("C", at_hour(-1))}));
    REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
    CHECK(unchanged());
  }

  SECTION("a history read that fails decides nothing, and the listing still counts as read") {
    auto source = source_over(rig, page_of({market_row("B", at_hour(-1))}));
    rig.session.fail_history_with(ErrorCategory::TRANSPORT);
    CHECK(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
    CHECK(unchanged());
  }

  SECTION("a name that cannot be written stops the runner and names nothing") {
    auto source = source_over(rig, page_of({market_row("B", at_hour(-1))}));
    rig.journal.fail_ = true;
    source.read_order_list(rig.runner_instance);
    CHECK(rig.owed() == runner::ObligationState::UNNAMED);
    CHECK(rig.runner_instance.local_failure().has_value());
  }

  SECTION("the ledger stays while the journal still asks about the instrument") {
    // A cancellation of unknown outcome, sent just now: its window is open, so the sweep decides nothing.
    auto cancel = serial_line("c-1", JournalOutcome::PENDING, "Z");
    cancel.action_ = runner::JournalAction::CANCEL;
    cancel.recorded_at_ = at_hour(1);
    rig.journal.append(cancel);
    rig.runner_instance.ledger().mark(samsung(), "a cancellation of unknown outcome");
    auto source = source_over(rig, page_of({market_row("B", at_hour(-1))}));
    REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
    CHECK(rig.owed() == runner::ObligationState::NAMED);
    CHECK(rig.runner_instance.ledger().requires_reconcile(samsung()));
  }
}

TEST_CASE("while the journal's own question about an order is open, its sweep alone decides", "[serialized][unfound]") {
  // Two candidates, one of them undated: the journal's sweep calls it ambiguous and leaves it to an
  // operator. The later search, which sets undated rows aside, must not then settle it on the other.
  SerialRig rig({serial_line("p-1", runner::JournalOutcome::PENDING)});
  REQUIRE(rig.owed() == runner::ObligationState::UNNAMED);
  auto source = source_over(rig, page_of({market_row("B", at_hour(-1))}));
  WorkingOrder<FakeBroker> undated;
  undated.order_ = market_row("C", at_hour(-1), "0", OrderStatus::PENDING);
  undated.order_.ordered_at_.reset();
  undated.ref_.primary_ = "C";
  WorkingOrders<FakeBroker> listing;
  listing.orders_.push_back(undated);
  rig.session.set_working_orders(listing);
  rig.runner_instance.set_observed_at(at_hour(1));
  REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
  REQUIRE(source.last_reconcile().matches_.size() == 1);
  CHECK(source.last_reconcile().matches_.front().verdict_ == runner::MatchVerdict::AMBIGUOUS);
  CHECK(rig.owed() == runner::ObligationState::UNNAMED);
  CHECK(rig.lines(runner::JournalOutcome::RESOLVED).empty());
}

TEST_CASE(
  "the later search never takes an order this runner sent just before for the one it looks for", "[serialized][unfound]"
) {
  // A is accepted and accounted for; B, of the same shape, is sent within the
  // matching window and its request is lost. A's row reaches the history after B's negative sweep, as
  // the only candidate; named A, B could never be accounted for.
  using runner::JournalOutcome;
  SerialRig rig({
    serial_line("p-1", JournalOutcome::PENDING),
    serial_line("p-1", JournalOutcome::ACCEPTED, "A"),
    serial_line("p-1", JournalOutcome::CONFIRMED, "A", "10"),
    serial_line("p-2", JournalOutcome::PENDING, "", "10"),
    serial_line("p-2", JournalOutcome::INDETERMINATE, "", "10"),
  });
  REQUIRE(rig.owed() == runner::ObligationState::UNNAMED);
  rig.show(polled(0, "10", {}));
  auto source = source_over(rig);
  rig.runner_instance.set_observed_at(at_hour(1));

  // The first sweep finds nothing, and A's row then appears alone: it is A's.
  REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
  REQUIRE(source.last_reconcile().matches_.size() == 1);
  CHECK(source.last_reconcile().matches_.front().verdict_ == runner::MatchVerdict::NOT_PLACED);
  rig.session.set_history(page_of({market_row("A", at_hour(-1))}));
  REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
  CHECK(rig.owed() == runner::ObligationState::UNNAMED);
  CHECK(rig.lines(JournalOutcome::RESOLVED).size() == 1);
  // B's own row beside it fits A's send as well as B's: neither is named by exclusion, and B stays for
  // a person (the run stops for it).
  rig.session.set_history(page_of({market_row("A", at_hour(-1)), market_row("B", at_hour(-1))}));
  REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
  CHECK(rig.owed() == runner::ObligationState::UNNAMED);
  CHECK(rig.lines(JournalOutcome::RESOLVED).size() == 1);
}

TEST_CASE(
  "the first sweep never names an order with the number of one this runner sent just before", "[serialized][unfound]"
) {
  // A is accepted and accounted for; B, of the same shape, is sent within the matching window and its
  // request is lost. A's row is the only one in the history the sweep reads.
  using runner::JournalOutcome;

  SECTION("serialized: B stays owed without a name, which the run stops for") {
    SerialRig rig({
      serial_line("p-1", JournalOutcome::PENDING),
      serial_line("p-1", JournalOutcome::ACCEPTED, "A"),
      serial_line("p-1", JournalOutcome::CONFIRMED, "A", "10"),
      serial_line("p-2", JournalOutcome::PENDING, "", "10"),
      serial_line("p-2", JournalOutcome::INDETERMINATE, "", "10"),
    });
    REQUIRE(rig.owed() == runner::ObligationState::UNNAMED);
    rig.show(polled(0, "10", {}));
    auto source = source_over(rig, page_of({market_row("A", at_hour(-1))}));
    rig.runner_instance.set_observed_at(at_hour(1));
    REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
    REQUIRE(source.last_reconcile().matches_.size() == 1);
    CHECK(source.last_reconcile().matches_.front().verdict_ == runner::MatchVerdict::AMBIGUOUS);
    CHECK(rig.lines(JournalOutcome::RESOLVED).empty());
    CHECK(rig.owed() == runner::ObligationState::UNNAMED);
    CHECK(rig.runner_instance.ledger().requires_reconcile(samsung()));
    // Nothing is sent for the instrument meanwhile.
    rig.bar(2, {target_of("20")});
    CHECK(rig.session.placed().empty());
  }

  SECTION("overlapping: B is neither named nor forgotten") {
    SerialRig rig({}, /*recover=*/false);
    rig.runner_instance.allow_overlapping_orders();
    for (
      const auto& line : {
        serial_line("p-1", JournalOutcome::PENDING, "", nullptr),
        serial_line("p-1", JournalOutcome::ACCEPTED, "A", nullptr),
        serial_line("p-2", JournalOutcome::PENDING, "", nullptr),
        serial_line("p-2", JournalOutcome::INDETERMINATE, "", nullptr),
      }
    ) {
      rig.journal.append(line);
    }
    runner::recover_runner(rig.runner_instance, rig.journal);
    REQUIRE(rig.runner_instance.ledger().requires_reconcile(samsung()));
    auto source = source_over(rig, page_of({market_row("A", at_hour(-1))}));
    rig.runner_instance.set_observed_at(at_hour(1));
    REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
    REQUIRE(source.last_reconcile().matches_.size() == 1);
    CHECK(source.last_reconcile().matches_.front().verdict_ == runner::MatchVerdict::AMBIGUOUS);
    CHECK(rig.lines(JournalOutcome::RESOLVED).empty());
    CHECK(rig.runner_instance.ledger().requires_reconcile(samsung()));
    rig.bar(2, {target_of("20")});
    CHECK(rig.session.placed().empty());
  }
}

TEST_CASE("a listed row whose day the adapter assumed names no order", "[serialized][unfound]") {
  // A row of the same shape listed with a time of day and no date, which the adapter dated today: it may
  // be another day's order at that time, still listed.
  using runner::JournalOutcome;
  const auto when = at_hour(-1) + std::chrono::seconds(5);
  WorkingOrder<FakeBroker> assumed;
  assumed.order_ = market_row("S", when, "0", OrderStatus::PENDING);
  assumed.order_.ordered_date_assumed_ = true;
  assumed.ref_.primary_ = "S";
  WorkingOrders<FakeBroker> listing;
  listing.orders_.push_back(assumed);
  const auto verdict = [](const SerialSource& source) {
    REQUIRE(source.last_reconcile().matches_.size() == 1);
    return source.last_reconcile().matches_.front().verdict_;
  };

  SECTION("the first sweep leaves it to an operator") {
    SerialRig rig({serial_line("p-1", JournalOutcome::PENDING)});
    auto source = source_over(rig);
    rig.session.set_working_orders(listing);
    rig.runner_instance.set_observed_at(at_hour(1));
    REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
    CHECK(verdict(source) == runner::MatchVerdict::AMBIGUOUS);
    CHECK(rig.owed() == runner::ObligationState::UNNAMED);
    CHECK(rig.lines(JournalOutcome::RESOLVED).empty());
  }

  SECTION("the later search does not act on it") {
    SerialRig rig(unfound_lines());
    auto source = source_over(rig);
    rig.session.set_working_orders(listing);
    rig.runner_instance.set_observed_at(at_hour(1));
    REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
    CHECK(rig.owed() == runner::ObligationState::UNNAMED);
    CHECK(rig.lines(JournalOutcome::RESOLVED).size() == 1);
  }

  SECTION("the history dates it a day earlier: plainly another order") {
    SerialRig rig({serial_line("p-1", JournalOutcome::PENDING)});
    auto source =
      source_over(rig, page_of({market_row("S", when - std::chrono::hours(24), "0", OrderStatus::PENDING)}));
    rig.session.set_working_orders(listing);
    rig.runner_instance.set_observed_at(at_hour(1));
    REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
    CHECK(verdict(source) == runner::MatchVerdict::NOT_PLACED);
    CHECK(rig.owed() == runner::ObligationState::UNNAMED);
  }

  SECTION("the number at that time of day on an order of another shape establishes nothing") {
    // The send's own day has order S at that second, a buy of twenty: not this order. The listed S is a
    // later day's, its number reused.
    auto twenty = market_row("S", when, "0", OrderStatus::PENDING);
    twenty.quantity_ = Decimal64::parse("20");
    SECTION("the first sweep") {
      SerialRig rig({serial_line("p-1", JournalOutcome::PENDING)});
      auto source = source_over(rig, page_of({twenty}));
      rig.session.set_working_orders(listing);
      rig.runner_instance.set_observed_at(at_hour(1));
      REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
      CHECK(verdict(source) != runner::MatchVerdict::MATCHED);
      CHECK(rig.owed() == runner::ObligationState::UNNAMED);
    }
    SECTION("the later search") {
      SerialRig rig(unfound_lines());
      auto source = source_over(rig, page_of({twenty}));
      rig.session.set_working_orders(listing);
      rig.runner_instance.set_observed_at(at_hour(1));
      REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
      CHECK(rig.owed() == runner::ObligationState::UNNAMED);
      CHECK(rig.lines(JournalOutcome::RESOLVED).size() == 1);
    }
  }

  SECTION("the number at that time of day on an order of another time in force establishes nothing") {
    // The send's day has S at that second, a market order good only immediately: not this order. The
    // listed S, good for the day, is the next day's under a reused number, its date assumed.
    auto immediate = market_row("S", when, "0", OrderStatus::PENDING);
    immediate.time_in_force_ = TimeInForce::IMMEDIATE_OR_CANCEL;
    auto next_day = listing;
    next_day.orders_.front().order_.ordered_at_ = when + std::chrono::hours(24);
    SerialRig rig({serial_line("p-1", JournalOutcome::PENDING)});
    SerialRig later(unfound_lines());
    for (auto* each : {&rig, &later}) {
      auto source = source_over(*each, page_of({immediate}));
      each->session.set_working_orders(next_day);
      each->runner_instance.set_observed_at(at_hour(1));
      REQUIRE(source.read_order_list(each->runner_instance) == runner::PollOutcome::UPDATED);
      CHECK(each->owed() == runner::ObligationState::UNNAMED);
    }
    CHECK(rig.lines(JournalOutcome::RESOLVED).empty());
    CHECK(later.lines(JournalOutcome::RESOLVED).size() == 1);
  }

  SECTION("the history dates it that day: the order is named") {
    SerialRig rig({serial_line("p-1", JournalOutcome::PENDING)});
    auto source = source_over(rig, page_of({market_row("S", when, "0", OrderStatus::PENDING)}));
    rig.session.set_working_orders(listing);
    rig.runner_instance.set_observed_at(at_hour(1));
    REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
    CHECK(verdict(source) == runner::MatchVerdict::MATCHED);
    CHECK(rig.owed() == runner::ObligationState::NAMED);
  }
}

TEST_CASE(
  "an earlier order whose journal lines record no route still keeps its row from the later search",
  "[serialized][unfound][loop]"
) {
  // A is accepted and accounted for by a journal written before routes were
  // recorded; B, of the same shape, loses its request twenty seconds later. A's row cannot be confirmed
  // as A's (its route is unknown), which must not make it B's.
  using runner::JournalOutcome;
  auto unrouted = [](JournalOutcome outcome, const char* order_id = "", const char* baseline = "0") {
    auto line = serial_line("p-1", outcome, order_id, baseline);
    line.venue_.reset();
    return line;
  };
  auto later = [](JournalOutcome outcome) {
    auto line = serial_line("p-2", outcome, "", "10");
    line.recorded_at_ += std::chrono::seconds(20);
    return line;
  };
  SerialRig rig({
    unrouted(JournalOutcome::PENDING),
    unrouted(JournalOutcome::ACCEPTED, "A"),
    unrouted(JournalOutcome::CONFIRMED, "A", "10"),
    later(JournalOutcome::PENDING),
    later(JournalOutcome::INDETERMINATE),
    later(JournalOutcome::RESOLVED),
  });
  REQUIRE(rig.owed() == runner::ObligationState::UNNAMED);
  rig.show(polled(0, "10", {}));
  auto row = market_row("A", at_hour(-1));
  row.venue_ = Venue::KRX;
  auto source = source_over(rig, page_of({row}));
  rig.runner_instance.set_observed_at(at_hour(1));
  REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
  CHECK(rig.owed() == runner::ObligationState::UNNAMED);
  CHECK(rig.lines(JournalOutcome::RESOLVED).size() == 1);
  // And so the run stops for B.
  QuietSource quiet;
  auto loop = loop_over(rig, quiet, 1);
  runner::StopSource stop;
  const auto report = loop.run(stop, 3);
  REQUIRE(report.owed_stop_.has_value());
  CHECK(report.owed_stop_->journal_id_ == "p-2");
}

TEST_CASE(
  "a number a sweep once gave another order wrongly does not lend that order's row to the later search",
  "[serialized][unfound]"
) {
  // X is accepted hours earlier. A, of the same shape, loses its reply; the first
  // sweep, which has no such filter, names it X, and A's real fill lets holdings confirm that name. B
  // loses its request a little after A. When A's dated row reaches the history at last it is the only
  // candidate for B, and the journal's name for A does not say so.
  using runner::JournalOutcome;
  auto x = [](JournalOutcome outcome, const char* order_id = "", const char* baseline = "0") {
    auto line = serial_line("p-1", outcome, order_id, baseline);
    line.recorded_at_ = at_hour(-4);
    return line;
  };
  const std::vector<runner::JournalEntry> lines{
    x(JournalOutcome::PENDING),
    x(JournalOutcome::ACCEPTED, "X"),
    x(JournalOutcome::CONFIRMED, "X", "10"),
    serial_line("p-2", JournalOutcome::PENDING, "", "10"),
    serial_line("p-2", JournalOutcome::INDETERMINATE, "", "10"),
    serial_line("p-2", JournalOutcome::RESOLVED, "X", "10"),
    serial_line("p-2", JournalOutcome::CONFIRMED, "X", "20"),
    serial_line("p-3", JournalOutcome::PENDING, "", "20"),
    serial_line("p-3", JournalOutcome::INDETERMINATE, "", "20"),
    serial_line("p-3", JournalOutcome::RESOLVED, "", "20"),
  };

  SECTION("A's own row, alone") {
    SerialRig rig(lines);
    rig.show(polled(0, "20", {}));
    auto source = source_over(rig, page_of({market_row("X", at_hour(-4)), market_row("A", at_hour(-1))}));
    rig.runner_instance.set_observed_at(at_hour(1));
    REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
    CHECK(rig.owed() == runner::ObligationState::UNNAMED);
    CHECK(rig.lines(JournalOutcome::RESOLVED).size() == 2);
  }

  SECTION("A's and B's rows together") {
    SerialRig rig(lines);
    rig.show(polled(0, "20", {}));
    auto source = source_over(rig, page_of({market_row("A", at_hour(-1)), market_row("B", at_hour(-1))}));
    rig.runner_instance.set_observed_at(at_hour(1));
    REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
    CHECK(rig.owed() == runner::ObligationState::UNNAMED);
    CHECK(rig.lines(JournalOutcome::RESOLVED).size() == 2);
  }
}

TEST_CASE(
  "a listing that dates no row does not hide the dated history row of the same order", "[serialized][unfound]"
) {
  // KIS dates its history and no working-order row. A resting order the lists
  // show at last is in both; merged by number, the undated listing row stood in for the history row
  // and was then set aside, so nothing could name the order.
  SerialRigOf<RangedWorkingOrders> rig(unfound_lines());
  REQUIRE(rig.owed() == runner::ObligationState::UNNAMED);
  WorkingOrder<FakeBroker> resting;
  resting.order_ = market_row("B", at_hour(-1), "0", OrderStatus::PENDING);
  resting.order_.ordered_at_.reset();
  resting.ref_.primary_ = "B";
  WorkingOrders<FakeBroker> listing;
  listing.orders_.push_back(resting);
  rig.session.set_working_orders(listing);
  rig.session.set_history(page_of({market_row("B", at_hour(-1), "0", OrderStatus::PENDING)}));
  live::SessionSource<FakeSession<RangedWorkingOrders>, SwitchableJournal> source(rig.session, {samsung()});
  source.set_journal(rig.journal);
  rig.runner_instance.set_observed_at(at_hour(1));
  REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
  CHECK(rig.owed() == runner::ObligationState::NAMED);
  REQUIRE(rig.lines(runner::JournalOutcome::RESOLVED).size() == 2);
  CHECK(rig.lines(runner::JournalOutcome::RESOLVED).back().order_id_ == "B");
}

TEST_CASE("a name that turns the order into an operator's leaves the ledger marked", "[serialized][unfound]") {
  // Naming rebuilds the runner's picture at once, and a listing row of that
  // number reporting more filled than the order was for holds it for an operator, with a mark. The
  // later search must not then lift it.
  SerialRig rig(unfound_lines());
  WorkingOrder<FakeBroker> overfilled;
  overfilled.order_ = market_row("B", at_hour(-1), "20", OrderStatus::PARTIAL_FILLED);
  overfilled.ref_.primary_ = "B";
  WorkingOrders<FakeBroker> listing;
  listing.orders_.push_back(overfilled);
  auto source = source_over(rig, page_of({market_row("B", at_hour(-1), "20", OrderStatus::PARTIAL_FILLED)}));
  rig.session.set_working_orders(listing);
  rig.runner_instance.set_observed_at(at_hour(1));
  REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
  CHECK(rig.owed() == runner::ObligationState::OPERATOR);
  CHECK(rig.runner_instance.ledger().requires_reconcile(samsung()));
}

TEST_CASE("a cancellation of unknown outcome still finds the order it names in the listing", "[serialized][unfound]") {
  // The row a cancellation names is another placement's by definition. Filtered out of the first sweep
  // as such, the journal would say the order was no longer listed while it was.
  using runner::JournalOutcome;
  auto cancel = serial_line("c-1", JournalOutcome::PENDING, "B");
  cancel.action_ = runner::JournalAction::CANCEL;
  auto unknown = cancel;
  unknown.outcome_ = JournalOutcome::INDETERMINATE;
  SerialRig rig(
    {serial_line("p-1", JournalOutcome::PENDING), serial_line("p-1", JournalOutcome::ACCEPTED, "B"), cancel, unknown}
  );
  WorkingOrder<FakeBroker> resting;
  resting.order_ = market_row("B", at_hour(-1), "0", OrderStatus::PENDING);
  resting.ref_.primary_ = "B";
  WorkingOrders<FakeBroker> listing;
  listing.orders_.push_back(resting);
  auto source = source_over(rig, page_of({market_row("B", at_hour(-1), "0", OrderStatus::PENDING)}));
  rig.session.set_working_orders(listing);
  rig.runner_instance.set_observed_at(at_hour(1));
  REQUIRE(source.read_order_list(rig.runner_instance) == runner::PollOutcome::UPDATED);
  REQUIRE(source.last_reconcile().matches_.size() == 1);
  CHECK(source.last_reconcile().matches_.front().verdict_ == runner::MatchVerdict::MATCHED);
  CHECK(source.last_reconcile().matches_.front().order_id_ == "B");
}

TEST_CASE("a run stops placing for an order nobody has been able to account for", "[serialized][unfound][loop]") {
  using runner::JournalOutcome;
  const InstrumentId hynix{Country::KR, Venue::COMBINED, "000660"};
  // What the strategy would do on another instrument at the first poll that feeds it.
  const auto trade_elsewhere = [&](SerialRig& rig, QuietSource& source, int hour = 1) {
    auto reference = samsung_reference();
    reference.id_ = hynix;
    rig.runner_instance.context().set_instrument(reference);
    rig.runner_instance.context().set_last_price(hynix, Decimal64::parse("100000"));
    source.act_on_working_poll_ = 1;
    source.act_ = [&rig, hynix, hour] {
      auto other = target_of("5");
      other.instrument_ = hynix;
      // The loop installs the phase it derives, and this fixture has no calendar.
      rig.runner_instance.context().set_phase(strategy::MarketPhase::OPEN);
      rig.bar(hour, {other});
    };
  };
  const auto noted = [](const runner::LoopReport& report, const char* text) {
    return std::any_of(report.notes_.begin(), report.notes_.end(), [&](const std::string& note) {
      return note.find("stopped placing: the buy of 10 005930") == 0 && note.find(text) != std::string::npos;
    });
  };

  SECTION("left unnamed by an earlier day: nothing is placed anywhere, and the report names the order") {
    SerialRig rig(unfound_lines());
    QuietSource source;
    trade_elsewhere(rig, source);
    auto loop = loop_over(rig, source, 1);
    runner::StopSource stop;
    const auto report = loop.run(stop, 5);
    CHECK(rig.session.placed().empty());
    CHECK(report.iterations_ == 1);
    REQUIRE(report.stopped_by_.has_value());
    CHECK(*report.stopped_by_ == runner::StopIntent::QUIESCE);
    REQUIRE(report.owed_stop_.has_value());
    CHECK(report.owed_stop_->journal_id_ == "p-1");
    CHECK(report.owed_stop_->instrument_ == samsung());
    CHECK(report.owed_stop_->state_ == runner::ObligationState::UNNAMED);
    CHECK(rig.session.canceled().empty());
    CHECK(rig.owed() == runner::ObligationState::UNNAMED);
    CHECK(noted(report, "no sweep has found its order"));
    CHECK(noted(report, "journal id p-1"));
    CHECK(stop.requested());
  }

  SECTION("held for an operator by an older journal: the same") {
    SerialRig rig({serial_line("old-1", JournalOutcome::ACCEPTED, "A", nullptr)});
    REQUIRE(rig.owed() == runner::ObligationState::OPERATOR);
    QuietSource source;
    trade_elsewhere(rig, source);
    auto loop = loop_over(rig, source, 1);
    runner::StopSource stop;
    const auto report = loop.run(stop, 5);
    CHECK(rig.session.placed().empty());
    REQUIRE(report.owed_stop_.has_value());
    CHECK(report.owed_stop_->state_ == runner::ObligationState::OPERATOR);
    CHECK(noted(report, "is held for an operator"));
  }

  SECTION("of two such orders the report names the older") {
    auto lines = unfound_lines();
    for (auto line : unfound_lines("h-1")) {
      line.instrument_ = hynix;
      line.recorded_at_ = at_hour(-3);
      lines.push_back(line);
    }
    SerialRig rig(lines);
    QuietSource source;
    auto loop = loop_over(rig, source, 1);
    runner::StopSource stop;
    const auto report = loop.run(stop, 5);
    REQUIRE(report.owed_stop_.has_value());
    CHECK(report.owed_stop_->instrument_ == hynix);
    CHECK(report.owed_stop_->journal_id_ == "h-1");
  }

  SECTION("with the limit off the run goes on beside it") {
    SerialRig rig(unfound_lines());
    QuietSource source;
    trade_elsewhere(rig, source);
    auto loop = loop_over(rig, source, 1);
    loop.set_owed_order_limit(std::chrono::nanoseconds::zero());
    runner::StopSource stop;
    const auto report = loop.run(stop, 3);
    CHECK_FALSE(report.owed_stop_.has_value());
    CHECK_FALSE(report.stopped_by_.has_value());
    REQUIRE(rig.session.placed().size() == 1);
    CHECK(rig.session.placed().front().instrument_ == hynix);
  }

  SECTION("an order the broker named, however old, does not stop it") {
    SerialRig rig({serial_line("p-1", JournalOutcome::PENDING), serial_line("p-1", JournalOutcome::ACCEPTED, "B")});
    QuietSource source;
    trade_elsewhere(rig, source);
    auto loop = loop_over(rig, source, 1);
    runner::StopSource stop;
    const auto report = loop.run(stop, 3);
    CHECK_FALSE(report.owed_stop_.has_value());
    CHECK(rig.session.placed().size() == 1);
  }

  SECTION("not until it has been owed for the limit, on the loop's clock") {
    // Sent two hours before the loop starts; a limit a few seconds beyond that age.
    SerialRig rig(unfound_lines());
    QuietSource source;
    auto loop = loop_over(rig, source, 1);
    loop.set_owed_order_limit(std::chrono::hours(2) + std::chrono::milliseconds(3500));
    runner::StopSource stop;
    const auto report = loop.run(stop, 10);
    REQUIRE(report.owed_stop_.has_value());
    // One-second ticks from the hour: 0, 1, 2 and 3 s are within the limit, 4 s is past it.
    CHECK(report.iterations_ == 5);
  }

  SECTION("a list read less often than the limit gets its read before the run stops") {
    // Sent as the loop starts and read at once; the next read of the list is ten seconds later. A limit
    // of two and a half seconds has passed long before it, and the sweep at that read has its chance.
    SerialRig rig;
    rig.session.fail_place_with(reply_lost());
    rig.bar(1, {target_of("10")});
    rig.session.heal_place();
    REQUIRE(rig.owed() == runner::ObligationState::UNNAMED);
    QuietSource source;
    runner::PollSchedule schedule;
    schedule.bars_.reset();
    schedule.holdings_ = std::chrono::seconds(1);
    schedule.working_orders_ = std::chrono::seconds(10);
    schedule.tick_ = std::chrono::seconds(1);
    SerialLoop loop(rig.runner_instance, source, schedule, runner::ManualClock{at_hour(1)});
    loop.allow_unbounded_portfolio_age();
    loop.set_owed_order_limit(std::chrono::milliseconds(2500));
    runner::StopSource stop;
    const auto report = loop.run(stop, 30);
    REQUIRE(report.owed_stop_.has_value());
    CHECK(report.iterations_ == 11);
  }

  SECTION("the read that decides runs under the hold: what its handlers ask for is not sent") {
    // Sent as the loop starts, limit 2.5 s, the list read every 10 s. A handler
    // called inside the second read of the list submits on another instrument.
    for (const bool limit_off : {false, true}) {
      SerialRig rig;
      rig.session.fail_place_with(reply_lost());
      rig.bar(1, {target_of("10")});
      rig.session.heal_place();
      QuietSource source;
      trade_elsewhere(rig, source, 2);
      source.act_on_working_poll_ = 2;
      runner::PollSchedule schedule;
      schedule.bars_.reset();
      schedule.holdings_ = std::chrono::seconds(1);
      schedule.working_orders_ = std::chrono::seconds(10);
      schedule.tick_ = std::chrono::seconds(1);
      SerialLoop loop(rig.runner_instance, source, schedule, runner::ManualClock{at_hour(1)});
      loop.allow_unbounded_portfolio_age();
      loop.set_owed_order_limit(limit_off ? std::chrono::milliseconds(0) : std::chrono::milliseconds(2500));
      runner::StopSource stop;
      const auto report = loop.run(stop, 15);
      // The placement whose reply was lost, and with the limit off the handler's order too.
      CHECK(rig.session.placed().size() == (limit_off ? 2u : 1u));
      CHECK(report.owed_stop_.has_value() == !limit_off);
      if (!limit_off) {
        CHECK(report.iterations_ == 11);
      }
    }
  }

  SECTION("a sweep that names the order in that read lifts the hold, and the run goes on") {
    SerialRig rig;
    rig.session.fail_place_with(reply_lost());
    rig.bar(1, {target_of("10")});
    rig.session.heal_place();
    const auto line = rig.lines(JournalOutcome::PENDING).front().id_;
    QuietSource source;
    source.act_on_working_poll_ = 2;
    source.act_ = [&rig, line] {
      rig.runner_instance.resolve_indeterminate_placement(samsung(), OrderSide::BUY, std::string("B"), line);
    };
    runner::PollSchedule schedule;
    schedule.bars_.reset();
    schedule.holdings_ = std::chrono::seconds(1);
    schedule.working_orders_ = std::chrono::seconds(10);
    schedule.tick_ = std::chrono::seconds(1);
    SerialLoop loop(rig.runner_instance, source, schedule, runner::ManualClock{at_hour(1)});
    loop.allow_unbounded_portfolio_age();
    loop.set_owed_order_limit(std::chrono::milliseconds(2500));
    runner::StopSource stop;
    // Held from the limit to the read...
    CHECK_FALSE(loop.run(stop, 6).owed_stop_.has_value());
    CHECK(rig.runner_instance.guard().halted(strategy::HaltReason::STOPPING));
    CHECK_FALSE(stop.requested());
    // ...and free again after the read that named it.
    const auto report = loop.run(stop, 9);
    CHECK_FALSE(report.owed_stop_.has_value());
    CHECK_FALSE(report.stopped_by_.has_value());
    CHECK(rig.owed() == runner::ObligationState::NAMED);
    CHECK_FALSE(rig.runner_instance.guard().halted(strategy::HaltReason::STOPPING));
  }

  SECTION("a startup read that feeds is held too") {
    // The source is a template parameter: its first read of the order list may call a handler.
    struct FeedingStartup : QuietSource {
      std::function<void()> on_read_;
      runner::PollOutcome read_order_list(SerialRunner&) {
        if (on_read_) {
          on_read_();
        }
        return runner::PollOutcome::UPDATED;
      }
    };
    for (const bool limit_off : {false, true}) {
      SerialRig rig(unfound_lines());
      FeedingStartup source;
      trade_elsewhere(rig, source);
      source.on_read_ = source.act_;
      source.act_ = nullptr;
      runner::PollSchedule schedule;
      schedule.bars_.reset();
      schedule.holdings_ = std::chrono::seconds(1);
      schedule.working_orders_ = std::chrono::seconds(1);
      schedule.tick_ = std::chrono::seconds(1);
      runner::PollingLoop<SerialRunner, FeedingStartup, runner::ManualClock> loop(
        rig.runner_instance, source, schedule, runner::ManualClock{at_hour(1)}
      );
      loop.allow_unbounded_portfolio_age();
      if (limit_off) {
        loop.set_owed_order_limit(std::chrono::nanoseconds::zero());
      }
      runner::StopSource stop;
      const auto report = loop.run(stop, 3);
      CHECK(rig.session.placed().size() == (limit_off ? 1u : 0u));
      CHECK(report.owed_stop_.has_value() == !limit_off);
    }
  }

  SECTION("a source that publishes no working orders stops at its startup read") {
    // Such a source never refreshes a listing, and a restored order must still stop the run.
    struct NoListing {
      runner::PollOutcome poll(runner::PollKind, SerialRunner&) {
        return runner::PollOutcome::UNCHANGED;
      }
      runner::PollOutcome read_order_list(SerialRunner&) {
        return runner::PollOutcome::UPDATED;
      }
    };
    SerialRig rig(unfound_lines());
    NoListing source;
    runner::PollSchedule schedule;
    schedule.bars_.reset();
    schedule.holdings_ = std::chrono::seconds(1);
    schedule.tick_ = std::chrono::seconds(1);
    runner::PollingLoop<SerialRunner, NoListing, runner::ManualClock> loop(
      rig.runner_instance, source, schedule, runner::ManualClock{at_hour(1)}
    );
    loop.allow_unbounded_portfolio_age();
    runner::StopSource stop;
    const auto report = loop.run(stop, 3);
    REQUIRE(report.owed_stop_.has_value());
    CHECK(report.iterations_ == 1);
  }

  SECTION("a read that fails keeps the hold, at a start and when the run gives up, and a later run takes it up") {
    // The loop's hold for an unread list or for failing polls lets a withdrawal through, and must not
    // replace the owed-order stop.
    struct Failing : QuietSource {
      bool list_fails_{true};
      runner::PollOutcome read_order_list(SerialRunner&) {
        return list_fails_ ? runner::PollOutcome::FAILED : runner::PollOutcome::UPDATED;
      }
    };
    using FailingLoop = runner::PollingLoop<SerialRunner, Failing, runner::ManualClock>;
    runner::PollSchedule schedule;
    schedule.bars_.reset();
    schedule.holdings_ = std::chrono::seconds(1);
    schedule.working_orders_ = std::chrono::seconds(10);
    schedule.tick_ = std::chrono::seconds(1);
    const auto stopping = strategy::HaltReason::STOPPING;

    // A start with an old order and a list that cannot be read.
    SerialRig restored(unfound_lines());
    Failing unreadable;
    FailingLoop first(restored.runner_instance, unreadable, schedule, runner::ManualClock{at_hour(1)});
    first.allow_unbounded_portfolio_age();
    runner::StopSource stop;
    auto report = first.run(stop, 2);
    CHECK_FALSE(report.order_list_read_);
    CHECK_FALSE(report.owed_stop_.has_value());
    CHECK_FALSE(stop.requested());
    REQUIRE(report.final_gate_.has_value());
    CHECK(*report.final_gate_ == stopping);
    CHECK(restored.runner_instance.guard().halted(stopping));
    CHECK_FALSE(restored.runner_instance.guard().halted(strategy::HaltReason::ORDER_LIST_UNREAD));
    // The list is read at last: the order is still nobody's, and the run stops.
    unreadable.list_fails_ = false;
    report = first.run(stop, 2);
    CHECK(report.owed_stop_.has_value());

    // Sent as the loop starts; holdings fail until the loop gives up, before any read could decide.
    SerialRig rig;
    rig.session.fail_place_with(reply_lost());
    rig.bar(1, {target_of("10")});
    rig.session.heal_place();
    const auto line = rig.lines(JournalOutcome::PENDING).front().id_;
    Failing source;
    source.list_fails_ = false;
    source.holdings_fail_ = true;
    FailingLoop loop(rig.runner_instance, source, schedule, runner::ManualClock{at_hour(1)});
    loop.allow_unbounded_portfolio_age();
    loop.set_owed_order_limit(std::chrono::milliseconds(2500));
    runner::StopSource untouched;
    report = loop.run(untouched, 20);
    REQUIRE(report.abandoned_);
    CHECK_FALSE(report.owed_stop_.has_value());
    CHECK_FALSE(untouched.requested());
    REQUIRE(report.final_gate_.has_value());
    CHECK(*report.final_gate_ == stopping);
    CHECK(rig.runner_instance.guard().halted(stopping));
    CHECK_FALSE(rig.runner_instance.guard().halted(strategy::HaltReason::POLL_FAILING));
    // Recovery on the same loop: a read names the order, and the hold goes.
    source.holdings_fail_ = false;
    source.act_on_working_poll_ = source.working_polls_ + 1;
    source.act_ = [&rig, line] {
      rig.runner_instance.resolve_indeterminate_placement(samsung(), OrderSide::BUY, std::string("B"), line);
    };
    report = loop.run(untouched, 12);
    CHECK_FALSE(report.owed_stop_.has_value());
    CHECK_FALSE(report.abandoned_);
    CHECK(rig.owed() == runner::ObligationState::NAMED);
    CHECK_FALSE(rig.runner_instance.guard().halted(stopping));
  }

  SECTION("a call in flight when the limit passes is not interrupted; the next one is held") {
    // The limit of the hold rather than a guarantee: the loop checks its holds
    // before each poll, and a read that began before the limit and took three seconds feeds its handler.
    SerialRig rig(unfound_lines());
    QuietSource source;
    trade_elsewhere(rig, source);
    auto loop = loop_over(rig, source, 1);
    loop.set_owed_order_limit(std::chrono::hours(2) + std::chrono::milliseconds(1500));
    const auto feed = source.act_;
    source.act_ = [&loop, feed] {
      loop.clock().advance(std::chrono::seconds(3));
      feed();
    };
    runner::StopSource stop;
    auto report = loop.run(stop, 1);
    CHECK(rig.session.placed().size() == 1);
    CHECK_FALSE(report.owed_stop_.has_value());
    REQUIRE(report.final_gate_.has_value());
    CHECK(*report.final_gate_ == strategy::HaltReason::STOPPING);
    // From the next check on nothing goes out, and the next read of the list decides.
    report = loop.run(stop, 3);
    CHECK(rig.session.placed().size() == 1);
    CHECK(report.owed_stop_.has_value());
  }

  SECTION("a stop already asked for is carried out as it is") {
    SerialRig rig(unfound_lines());
    QuietSource source;
    auto loop = loop_over(rig, source, 1);
    runner::StopSource stop;
    stop.request(runner::StopIntent::WITHDRAW);
    const auto report = loop.run(stop, 5);
    CHECK_FALSE(report.owed_stop_.has_value());
    REQUIRE(report.stopped_by_.has_value());
    CHECK(*report.stopped_by_ == runner::StopIntent::WITHDRAW);
  }
}

TEST_CASE(
  "a journal set aside while an order it tracks can still fill lets that order be sent again", "[serialized][unfound]"
) {
  // Why the example's way on after exit 8 demands that every order has
  // ended first. Y, a buy of ten, was accepted and rests. It then fills and leaves the order list while
  // a holdings read made after that still shows nothing.
  using runner::JournalOutcome;

  SECTION("the journal that tracked it holds the instrument through that") {
    SerialRig kept({serial_line("p-1", JournalOutcome::PENDING), serial_line("p-1", JournalOutcome::ACCEPTED, "Y")});
    kept.show(polled(2, "0", {}));
    kept.bar(3, {target_of("10")});
    CHECK(kept.session.placed().empty());
  }

  SECTION("a new journal counts the order only while the list shows it") {
    SerialRig fresh;
    fresh.show(polled(1, "0", {listed_row("Y", OrderSide::BUY, "10", "0")}));
    fresh.bar(1, {target_of("10")});
    CHECK(fresh.session.placed().empty());
    fresh.show(polled(2, "0", {}));
    fresh.bar(3, {target_of("10")});
    // The second ten: nothing remembered the first.
    CHECK(fresh.session.placed().size() == 1);
  }
}

TEST_CASE(
  "the live program exits apart when it stopped for an order nobody can account for", "[live][program][unfound]"
) {
  // Left by an earlier day on an instrument this run does not even trade: the run would buy its share
  // on the first bars, and places nothing.
  const InstrumentId hynix{Country::KR, Venue::COMBINED, "000660"};
  for (const bool limit_off : {false, true}) {
    const TempPath journal_path("atl-test-program-owed.jsonl");
    const TempPath control("atl-test-program-owed.stop");
    {
      runner::FileJournal journal(journal_path.str(), "fake:demo:1");
      REQUIRE(journal.open());
      for (auto line : unfound_lines()) {
        line.instrument_ = hynix;
        line.recorded_at_ = program_start() - std::chrono::hours(20);
        REQUIRE(journal.append(line));
      }
    }
    ProgramSession session;
    script_ready(session);
    auto settings = program_settings(journal_path, control);
    if (limit_off) {
      settings.owed_order_limit_ = std::chrono::nanoseconds::zero();
    }
    runner::StopSource stop;
    std::ostringstream out;
    const auto exit =
      live_program::trade(session, one_share(), settings, stop, out, runner::ManualClock{program_start()});
    INFO(out.str());
    if (limit_off) {
      CHECK(exit == live_program::Exit::CLEAN);
      CHECK(session.placed().size() == 1);
    } else {
      CHECK(exit == live_program::Exit::OWED_ORDER);
      CHECK(session.placed().empty());
      CHECK(out.str().find("stopped placing: the buy of 10 000660") != std::string::npos);
      CHECK(out.str().find("OWED ORDER") != std::string::npos);
    }
  }
}

TEST_CASE(
  "the live program starts nothing on a journal line it cannot read, and says when the journal may be set aside",
  "[live][program]"
) {
  const TempPath journal_path("atl-test-program-halted.jsonl");
  const TempPath control("atl-test-program-halted.stop");
  {
    runner::FileJournal journal(journal_path.str(), "fake:demo:1");
    REQUIRE(journal.open());
    for (const auto& line : unfound_lines()) {
      REQUIRE(journal.append(line));
    }
  }
  {
    // A complete line that is not a journal line: damage that names no instrument.
    std::FILE* handle = std::fopen(journal_path.str().c_str(), "ab");
    REQUIRE(handle != nullptr);
    std::fputs("{\"not\":\"a journal line\"}\n", handle);
    std::fclose(handle);
  }
  ProgramSession session;
  script_ready(session);
  runner::StopSource stop;
  std::ostringstream out;
  const auto exit = live_program::trade(
    session, one_share(), program_settings(journal_path, control), stop, out, runner::ManualClock{program_start()}
  );
  INFO(out.str());
  CHECK(exit == live_program::Exit::RECOVERY_HALTED);
  CHECK(session.placed().empty());
  // The procedure gives up the whole journal, so it has to demand what the owed-order exit demands:
  // every order ended and its fills in holdings, before the file is moved.
  CHECK(out.str().find("only once no order the journal may track can execute any more") != std::string::npos);
  CHECK(out.str().find("each must have ended") != std::string::npos);
  CHECK(out.str().find("holdings must show the final fills of each") != std::string::npos);
  // A damaged journal cannot be trusted to list its own orders.
  CHECK(out.str().find("every order sent on this") != std::string::npos);
  CHECK(out.str().find("on every day and every page of the order history") != std::string::npos);
  CHECK(out.str().find("leave the journal where it") != std::string::npos);
  CHECK(out.str().find("Do NOT move it aside while an order it may track is left working") != std::string::npos);
  CHECK(out.str().find("accept that it exists") == std::string::npos);
}

namespace {

/** A runner offering an overload for a mutable slice beside the const one, counting which the source calls. */
template <typename Base>
struct CountsSliceOverloads : Base {
  using Base::Base;
  using Base::feed;
  using Base::feed_warmup;
  int mutable_feeds_{0};
  int const_feeds_{0};
  int mutable_warmups_{0};
  int const_warmups_{0};

  auto feed(strategy::BarSlice& slice) {
    ++mutable_feeds_;
    return Base::feed(static_cast<const strategy::BarSlice&>(slice));
  }
  auto feed(const strategy::BarSlice& slice) {
    ++const_feeds_;
    return Base::feed(slice);
  }
  void feed_warmup(strategy::BarSlice& slice) {
    ++mutable_warmups_;
    Base::feed_warmup(static_cast<const strategy::BarSlice&>(slice));
  }
  void feed_warmup(const strategy::BarSlice& slice) {
    ++const_warmups_;
    Base::feed_warmup(slice);
  }
};

} // namespace

TEST_CASE("a live source hands a runner its slices only as const", "[warmup]") {
  // A delivered slice finds its bars through the bucket's table, which describes the bars as delivered; a
  // runner able to change them must not be given one. History and the newest period both go to the const overloads.
  using Rig = WarmupRig<BuysOnEverySlice>;
  Rig rig({samsung(), hynix()});
  CountsSliceOverloads<Rig::LoopRunner> counted(
    BuysOnEverySlice{}, Rig::any_phase(), 512, live::SessionExecutor<FakeSession<WithKey>>(rig.session)
  );
  for (const auto& id : {samsung(), hynix()}) {
    auto reference = samsung_reference();
    reference.id_ = id;
    counted.context().set_instrument(reference);
    counted.context().set_last_price(id, Decimal64::parse("70000"));
  }
  counted.context().set_portfolio(held_position<WithKey>("0", nullptr));
  rig.session.set_bars(history_bars(4));
  rig.source.poll(runner::PollKind::BARS, counted);
  CHECK(counted.mutable_feeds_ == 0);
  CHECK(counted.mutable_warmups_ == 0);
  CHECK(counted.const_warmups_ == 3);
  CHECK(counted.const_feeds_ == 1);
  CHECK(counted.strategy().seen_.size() == 4);
}

namespace {

/** An order stream counting what the source asks of it; it raises notices, throws, or gives up when told to. */
class CountingStream {
public:
  static constexpr std::chrono::seconds settle{2};

  void start() {
    ++starts_;
    if (give_up_at_start_) {
      inbox_.gave_up("refused");
    }
  }

  void prepare() {
    ++prepares_;
    if (throw_at_prepare_) {
      throw std::runtime_error("prepare failed");
    }
    if (notices_at_prepare_ > 0) {
      --notices_at_prepare_;
      inbox_.notice();
    }
  }

  // Gives up once the loop's clock reaches `give_up_at_`, as a connection lost while the loop waits.
  OrderNoticeInbox& inbox() {
    if (clock_ != nullptr && give_up_at_ && clock_->monotonic_now() >= *give_up_at_) {
      inbox_.gave_up("lost");
    }
    return inbox_;
  }

  int starts_{0};
  int prepares_{0};
  int notices_at_prepare_{0};
  bool throw_at_prepare_{false};
  bool give_up_at_start_{false};
  const runner::ManualClock* clock_{nullptr};
  std::optional<std::chrono::steady_clock::time_point> give_up_at_;

private:
  OrderNoticeInbox inbox_;
};

using StreamingSource = live::SessionSource<
  FakeSession<WithWorkingOrders>, runner::MemoryJournal, FakeSession<WithWorkingOrders>, CountingStream
>;
static_assert(StreamingSource::streams_order_notices, "a source with a stream says so");
// A streaming source cannot be built without its stream.
static_assert(!std::is_constructible_v<StreamingSource, FakeSession<WithWorkingOrders>&, std::vector<InstrumentId>>);
static_assert(
  std::is_constructible_v<StreamingSource, FakeSession<WithWorkingOrders>&, CountingStream&, std::vector<InstrumentId>>
);

} // namespace

// As on main: a source without a stream instantiates explicitly.
template class algotradelib::live::SessionSource<FakeSession<WithWorkingOrders>>;

TEST_CASE("a source's order stream makes the loop read soon after a notice, until the stream gives up", "[stream]") {
  using LoopRunner =
    runner::Runner<RecordsCloses, WithWorkingOrders, FakeBroker, live::SessionExecutor<FakeSession<WithWorkingOrders>>>;
  FakeSession<WithWorkingOrders> session;
  LoopRunner live_runner(RecordsCloses{}, {}, 512, live::SessionExecutor<FakeSession<WithWorkingOrders>>(session));
  // As on main: deduced from a market-data session, not taken for a stream.
  live::SessionSource deduced(session, session, std::vector<InstrumentId>{samsung()});
  static_assert(std::is_same_v<decltype(deduced), live::SessionSource<FakeSession<WithWorkingOrders>>>);
  (void)deduced;
  CountingStream stream;
  StreamingSource source(session, session, stream, {samsung()});

  // A notice raised during the first iteration's reads is read 2 s later, past the 1 s tick: holdings at 0 s and 2 s.
  runner::PollSchedule schedule;
  schedule.working_orders_ = std::chrono::seconds(10);
  schedule.holdings_ = std::chrono::seconds(10);
  schedule.tick_ = std::chrono::seconds(1);
  schedule.calendar_.reset();
  const auto start = std::chrono::system_clock::time_point{} + std::chrono::hours(24 * 301 + 3);
  runner::PollingLoop<LoopRunner, StreamingSource, runner::ManualClock> loop(
    live_runner, source, schedule, runner::ManualClock{start}
  );
  loop.allow_unbounded_portfolio_age();
  loop.allow_absent_portfolio();
  stream.notices_at_prepare_ = 1;
  runner::StopSource stop;
  loop.run(stop, 3);
  CHECK(session.holdings_calls() == 2);
  CHECK(loop.clock().now() == start + std::chrono::seconds(3));
  CHECK(stream.starts_ == 1);

  // A stream that gives up 250 ms after its notice armed a read is heard no more: holdings only at the iteration.
  stream.clock_ = &loop.clock();
  stream.give_up_at_ = loop.clock().monotonic_now() + std::chrono::milliseconds(250);
  stream.notices_at_prepare_ = 1;
  loop.run(stop, 3);
  CHECK(session.holdings_calls() == 3);
  CHECK(stream.inbox().given_up());

  // A stream that gives up in start(), or whose prepare throws: the poll is unaffected, and prepare is not called again.
  CountingStream refused;
  refused.give_up_at_start_ = true;
  StreamingSource refused_source(session, session, refused, {samsung()});
  CHECK(refused_source.poll(runner::PollKind::HOLDINGS, live_runner) == runner::PollOutcome::UPDATED);
  CHECK(refused.prepares_ == 0);
  CountingStream throwing;
  throwing.throw_at_prepare_ = true;
  StreamingSource throwing_source(session, session, throwing, {samsung()});
  CHECK(throwing_source.poll(runner::PollKind::HOLDINGS, live_runner) == runner::PollOutcome::UPDATED);
  CHECK(throwing.inbox().given_up());
  CHECK(throwing_source.poll(runner::PollKind::HOLDINGS, live_runner) == runner::PollOutcome::UPDATED);
  CHECK(throwing.prepares_ == 1);
}

namespace {

/** An order stream that also carries trades: the test adds them to its buckets by hand. */
class TradeCountingStream : public CountingStream {
public:
  void set_trades(const std::vector<InstrumentId>& universe) {
    flow_.set_lanes(universe.size());
    for (std::size_t lane = 0; lane < universe.size(); ++lane) {
      flow_.acknowledged(lane);
    }
  }

  FlowBuckets& flow() {
    return flow_;
  }

private:
  FlowBuckets flow_;
};

static_assert(is_trade_stream<TradeCountingStream>);
static_assert(!is_trade_stream<CountingStream> && !is_trade_stream<NoStream>);

/** Records each bar's flow. */
struct RecordsFlow {
  std::vector<std::optional<TradeFlow>> flows_;

  template <class Ctx>
  void on_bar(Ctx&, const strategy::BarEvent& bar) {
    flows_.push_back(bar.flow_);
  }
};

/** One one-minute bar stamped at its open, `minute` minutes into the day, with `volume`. */
BarSeries minute_bar(std::chrono::system_clock::time_point day, int minute, std::int64_t volume) {
  BarSeries series;
  series.interval_ = BarInterval{1, BarUnit::MINUTE};
  series.stamp_ = BarStamp::OPEN;
  Bar bar;
  bar.timestamp_ = day + std::chrono::minutes(minute);
  bar.open_ = Decimal64::parse("70000");
  bar.close_ = bar.high_ = bar.low_ = Decimal64::parse("70000");
  bar.volume_ = Decimal64(volume, 0);
  series.bars_ = {bar};
  return series;
}

/** A buyer-initiated trade on a lane whose day volume reaches `cumulative`, stamped 30 s into `minute`. */
TradeRow bought(std::size_t lane, std::chrono::system_clock::time_point day, int minute, std::int64_t cumulative) {
  TradeRow print;
  print.lane_ = lane;
  print.stamp_ = day + std::chrono::minutes(minute) + std::chrono::seconds(30);
  print.day_ = strategy::SessionWindow::krx().local_date(print.stamp_);
  print.volume_ = Decimal64(1, 0);
  print.cumulative_ = Decimal64(cumulative, 0);
  print.buy_total_ = print.cumulative_;
  print.side_ = TradeSide::BUY;
  return print;
}

} // namespace

TEST_CASE("a trade stream's flow is frozen as each symbol's bars arrive and attached only on a match", "[stream]") {
  using FlowRunner =
    runner::Runner<RecordsFlow, WithWorkingOrders, FakeBroker, live::SessionExecutor<FakeSession<WithWorkingOrders>>>;
  FakeSession<WithWorkingOrders> session;
  FlowRunner live_runner(RecordsFlow{}, {}, 512, live::SessionExecutor<FakeSession<WithWorkingOrders>>(session));
  for (const auto& id : {samsung(), hynix()}) {
    auto reference = samsung_reference();
    reference.id_ = id;
    live_runner.context().set_instrument(reference);
  }
  TradeCountingStream stream;
  live::SessionSource<
    FakeSession<WithWorkingOrders>, runner::MemoryJournal, FakeSession<WithWorkingOrders>, TradeCountingStream
  >
    source(session, session, stream, {samsung(), hynix()});
  // 09:00 KST: each lane's chain starts in minute 0 at day volume zero; one share a trade.
  const auto day = std::chrono::system_clock::time_point{} + std::chrono::hours(24 * 20425);
  REQUIRE(source.poll(runner::PollKind::HOLDINGS, live_runner) == runner::PollOutcome::UPDATED);
  auto& flow = stream.flow();
  flow.add(bought(0, day, 0, 1));
  flow.add(bought(0, day, 1, 2));
  flow.add(bought(1, day, 0, 1));
  flow.add(bought(1, day, 1, 2));
  flow.add(bought(1, day, 2, 3));
  // Samsung's minute 1 closes while Hynix's bars are read, and that read fails: too late for Samsung's bar, read
  // first, in this poll and in the next.
  bool close_samsung = true;
  bool fail_hynix = true;
  session.on_bars_ = [&](const BarQuery& query) {
    if (query.instrument_.symbol_ != hynix().symbol_) {
      return;
    }
    if (close_samsung) {
      close_samsung = false;
      flow.add(bought(0, day, 2, 3));
    }
    if (fail_hynix) {
      fail_hynix = false;
      session.fail_with(ErrorCategory::HTTP, 500);
    }
  };
  session.set_bars_for(samsung().symbol_, minute_bar(day, 1, 1));
  session.set_bars_for(hynix().symbol_, minute_bar(day, 1, 1));
  const auto& flows = live_runner.strategy().flows_;
  REQUIRE(source.poll(runner::PollKind::BARS, live_runner) == runner::PollOutcome::FAILED);
  CHECK(flows.empty());
  session.succeed();
  REQUIRE(source.poll(runner::PollKind::BARS, live_runner) == runner::PollOutcome::UPDATED);
  REQUIRE(flows.size() == 2);
  CHECK_FALSE(flows[0]);
  REQUIRE(flows[1]);
  CHECK(flows[1]->buy_ == Decimal64(1, 0));

  // Minute 2: Samsung's volume matches at its read, but Hynix's read fails and the retry's Samsung row has changed;
  // Hynix's REST bar disagrees with the trades.
  flow.add(bought(0, day, 3, 4));
  flow.add(bought(1, day, 3, 4));
  session.set_bars_for(samsung().symbol_, minute_bar(day, 2, 1));
  session.set_bars_for(hynix().symbol_, minute_bar(day, 2, 2));
  fail_hynix = true;
  REQUIRE(source.poll(runner::PollKind::BARS, live_runner) == runner::PollOutcome::FAILED);
  session.succeed();
  session.set_bars_for(samsung().symbol_, minute_bar(day, 2, 2));
  REQUIRE(source.poll(runner::PollKind::BARS, live_runner) == runner::PollOutcome::UPDATED);
  REQUIRE(flows.size() == 4);
  CHECK_FALSE(flows[2]);
  CHECK_FALSE(flows[3]);
  CHECK(flow.count(FlowGap::NONE) == 2);
  CHECK(flow.count(FlowGap::NOT_CLOSED) == 1);
  CHECK(flow.count(FlowGap::VOLUME_MISMATCH) == 1);

  // Two failed scans, the second a minute further on: Samsung's first verdict for minute 3 still holds on the third.
  int failures = 2;
  session.on_bars_ = [&](const BarQuery& query) {
    if (query.instrument_.symbol_ != hynix().symbol_ || failures == 0) {
      return;
    }
    if (failures == 2) {
      flow.add(bought(0, day, 4, 5));
    }
    --failures;
    session.fail_with(ErrorCategory::HTTP, 500);
  };
  session.set_bars_for(samsung().symbol_, minute_bar(day, 3, 1));
  session.set_bars_for(hynix().symbol_, minute_bar(day, 3, 1));
  REQUIRE(source.poll(runner::PollKind::BARS, live_runner) == runner::PollOutcome::FAILED);
  session.succeed();
  auto longer = minute_bar(day, 3, 1);
  longer.bars_.push_back(minute_bar(day, 4, 1).bars_.front());
  session.set_bars_for(samsung().symbol_, longer);
  REQUIRE(source.poll(runner::PollKind::BARS, live_runner) == runner::PollOutcome::FAILED);
  session.succeed();
  session.set_bars_for(samsung().symbol_, minute_bar(day, 3, 1));
  REQUIRE(source.poll(runner::PollKind::BARS, live_runner) == runner::PollOutcome::UPDATED);
  REQUIRE(flows.size() == 6);
  CHECK_FALSE(flows[4]);

  // A REST minute offset from the buckets' minutes (09:05:40 to 09:06:40) gets none, though 09:05 is covered.
  flow.add(bought(0, day, 5, 6));
  flow.add(bought(0, day, 6, 7));
  flow.add(bought(0, day, 7, 8));
  auto offset = minute_bar(day, 5, 1);
  offset.bars_.front().timestamp_ += std::chrono::seconds(40);
  session.set_bars_for(samsung().symbol_, offset);
  REQUIRE(source.poll(runner::PollKind::BARS, live_runner) == runner::PollOutcome::UPDATED);
  REQUIRE(flows.size() == 7);
  CHECK_FALSE(flows[6]);

  // A refusal at the cutoff stays one: Samsung's minute 6 mismatches REST at its read (8 against 1), Hynix's read
  // fails, and the retry's row agrees with the trades but gets none.
  failures = 1;
  session.set_bars_for(samsung().symbol_, minute_bar(day, 6, 8));
  REQUIRE(source.poll(runner::PollKind::BARS, live_runner) == runner::PollOutcome::FAILED);
  session.succeed();
  session.set_bars_for(samsung().symbol_, minute_bar(day, 6, 1));
  REQUIRE(source.poll(runner::PollKind::BARS, live_runner) == runner::PollOutcome::UPDATED);
  REQUIRE(flows.size() == 8);
  CHECK_FALSE(flows[7]);

  // Without a trade stream the same bar carries no flow.
  FlowRunner plain_runner(RecordsFlow{}, {}, 512, live::SessionExecutor<FakeSession<WithWorkingOrders>>(session));
  plain_runner.context().set_instrument(samsung_reference());
  live::SessionSource<FakeSession<WithWorkingOrders>> plain(session, {samsung()});
  REQUIRE(plain.poll(runner::PollKind::BARS, plain_runner) == runner::PollOutcome::UPDATED);
  REQUIRE(plain_runner.strategy().flows_.size() == 1);
  CHECK_FALSE(plain_runner.strategy().flows_[0]);
}

namespace {

/** An order stream that also carries books: `start()` puts three frames on lane 0, after `set_books`. */
class DepthCountingStream : public CountingStream {
public:
  void set_books(const std::vector<InstrumentId>& universe) {
    books_.set_lanes(universe.size());
  }

  void start() {
    CountingStream::start();
    for (int frame = 1; frame <= 3; ++frame) {
      books_.put(0, book(frame));
    }
  }

  BookSlots& books() {
    return books_;
  }

  /** A one-level book of Samsung on KRX, the venue served, bid at 70,000 won plus `frame`. */
  static DepthSnapshot book(int frame) {
    DepthSnapshot snapshot;
    snapshot.instrument_ = InstrumentId{Country::KR, Venue::KRX, "005930"};
    snapshot.bids_ = {DepthLevel{Decimal64(70000 + frame, 0), Decimal64(1, 0)}};
    snapshot.received_at_ = std::chrono::system_clock::time_point{} + std::chrono::hours(24 * 200);
    return snapshot;
  }

private:
  BookSlots books_;
};

/** Sessions whose `Traits` name a depth stream, name only a trade stream, or are absent (`FakeSession`). */
struct NamesDepthStream {
  struct Traits {
    using DepthStream = DepthCountingStream;
  };
};
struct NamesTradeStreamOnly {
  struct Traits {
    using TradeStream = TradeCountingStream;
  };
};

static_assert(is_depth_stream<DepthCountingStream>);
static_assert(!is_depth_stream<CountingStream> && !is_depth_stream<NoStream>);
static_assert(std::is_same_v<depth_stream_t<NamesDepthStream>, DepthCountingStream>);
static_assert(std::is_same_v<depth_stream_t<NamesTradeStreamOnly>, NoStream>);
static_assert(std::is_same_v<depth_stream_t<FakeSession<WithWorkingOrders>>, NoStream>);

/** A broker reporting buying power without a working-order inquiry: its order list is read from history. */
struct HistoryListing : strategy::NoCaps {
  static constexpr bool has_working_orders = false;
  static constexpr bool has_buying_power = true;
};

/** Records whether each bar saw a book, and each book; buys one share on each book. */
struct BuysOnDepth {
  std::vector<bool> bar_saw_book_;
  std::vector<strategy::DepthEvent> books_;
  std::function<void()> on_depth_;

  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    bar_saw_book_.push_back(ctx.depth(bar.instrument_) != nullptr);
  }

  template <class Ctx>
  void on_depth(Ctx& ctx, const strategy::DepthEvent& event) {
    books_.push_back(event);
    if (on_depth_) {
      on_depth_();
    }
    ctx.submit(
      strategy::OrderIntent::market(event.instrument_, OrderSide::BUY, strategy::SizeSpec::quantity(Decimal64(1, 0)))
    );
  }
};

} // namespace

TEST_CASE("a depth stream's latest book reaches on_depth once and no warm-up bar sees it", "[stream]") {
  using Session = FakeSession<HistoryListing>;
  using DepthRunner = runner::Runner<BuysOnDepth, HistoryListing, FakeBroker, live::SessionExecutor<Session>>;
  using DepthSource = live::SessionSource<Session, runner::MemoryJournal, Session, DepthCountingStream>;
  Session session;
  session.set_bars(history_bars(3));
  // The startup order-list read fails at every iteration, so its hold stands through the depth poll.
  session.fail_history_with(ErrorCategory::HTTP, 500);
  strategy::RiskLimits any_phase;
  any_phase.permitted_phases_ = std::nullopt;
  const strategy::RiskGuard* guard = nullptr;
  std::optional<strategy::HaltReason> hold_at_depth;
  BuysOnDepth strategy;
  strategy.on_depth_ = [&] {
    hold_at_depth = guard->blocking_reason();
  };
  DepthRunner live_runner(std::move(strategy), any_phase, 512, live::SessionExecutor<Session>(session));
  guard = &live_runner.guard();
  live_runner.context().set_instrument(samsung_reference());
  live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));
  DepthCountingStream stream;
  DepthSource source(session, session, stream, {samsung()});

  runner::PollSchedule schedule;
  schedule.bars_ = std::chrono::seconds(1);
  schedule.holdings_ = std::chrono::seconds(1);
  schedule.depth_ = std::chrono::seconds(1);
  schedule.tick_ = std::chrono::seconds(1);
  schedule.calendar_.reset();
  const auto start = std::chrono::system_clock::time_point{} + std::chrono::hours(24 * 200);
  runner::PollingLoop<DepthRunner, DepthSource, runner::ManualClock> loop(
    live_runner, source, schedule, runner::ManualClock{start}
  );
  loop.allow_unbounded_portfolio_age();
  loop.allow_absent_portfolio();
  runner::StopSource stop;
  loop.run(stop, 1);

  const auto& seen = live_runner.strategy();
  // Two warm-up bars saw no book; the newest, live, saw the book polled before it.
  CHECK(seen.bar_saw_book_ == std::vector<bool>{false, false, true});
  // Only the third frame, keyed by the instrument subscribed.
  REQUIRE(seen.books_.size() == 1);
  CHECK(seen.books_[0].book_.sequence_ == 3);
  CHECK(seen.books_[0].instrument_.venue_ == Venue::COMBINED);
  CHECK(seen.books_[0].book_.instrument_.venue_ == Venue::KRX);
  // Its order met the startup hold and nothing was sent.
  CHECK(hold_at_depth == strategy::HaltReason::ORDER_LIST_UNREAD);
  CHECK(live_runner.orders_guard_refused() == 1);
  CHECK(session.placed().empty());

  // A frame put before the books give up and first polled after is not delivered; the last book stays.
  stream.books().put(0, DepthCountingStream::book(4));
  stream.books().give_up("lost");
  CHECK(source.poll(runner::PollKind::DEPTH, live_runner) == runner::PollOutcome::UNCHANGED);
  CHECK(seen.books_.size() == 1);
  const auto* kept = live_runner.context().depth(samsung());
  REQUIRE(kept != nullptr);
  CHECK(kept->sequence_ == 3);
}

namespace {

/** A stream that carries books and no notices: `start()` puts one book on lane 0; `prepare()` throws when told to. */
class BooksOnlyStream {
public:
  void set_books(const std::vector<InstrumentId>& universe) {
    calls_.push_back("set_books");
    books_.set_lanes(universe.size());
  }

  void start() {
    calls_.push_back("start");
    books_.put(0, DepthCountingStream::book(1));
  }

  void prepare() {
    ++prepares_;
    if (throw_at_prepare_) {
      throw std::runtime_error("prepare failed");
    }
  }

  void stop() {}

  BookSlots& books() {
    return books_;
  }

  std::vector<std::string> calls_;
  int prepares_{0};
  bool throw_at_prepare_{false};

private:
  BookSlots books_;
};

/** A notice stream whose `inbox()` returns a forwarding proxy. */
class ProxyInboxStream : public CountingStream {
public:
  struct Proxy {
    OrderNoticeInbox* inbox_;

    bool take() {
      return inbox_->take();
    }

    bool given_up() const {
      return inbox_->given_up();
    }

    void gave_up(std::string reason) {
      inbox_->gave_up(std::move(reason));
    }
  };

  Proxy inbox() {
    return Proxy{&CountingStream::inbox()};
  }
};

/** A notice stream with an unrelated member that a name-based opt-out would have read. */
class OddMemberStream : public CountingStream {
public:
  static constexpr bool order_notices = false;
};

} // namespace

namespace algotradelib {
template <>
struct stream_order_notices<BooksOnlyStream> : std::false_type {};
} // namespace algotradelib

namespace {

using BooksSession = FakeSession<HistoryListing>;
using BooksSource = live::SessionSource<BooksSession, runner::MemoryJournal, BooksSession, BooksOnlyStream>;

template <typename Stream>
using SourceOver =
  live::SessionSource<FakeSession<WithWorkingOrders>, runner::MemoryJournal, FakeSession<WithWorkingOrders>, Stream>;

static_assert(is_notice_stream<CountingStream> && is_notice_stream<ProxyInboxStream>);
static_assert(!OddMemberStream::order_notices && is_notice_stream<OddMemberStream>);
static_assert(is_notice_stream<TradeCountingStream>);
static_assert(!is_notice_stream<NoStream> && !is_notice_stream<BooksOnlyStream>);
static_assert(
  SourceOver<ProxyInboxStream>::streams_order_notices && SourceOver<OddMemberStream>::streams_order_notices
);
static_assert(!BooksSource::streams_order_notices);
static_assert(!std::is_constructible_v<BooksSource, BooksSession&, std::vector<InstrumentId>>);
static_assert(std::is_constructible_v<BooksSource, BooksSession&, BooksOnlyStream&, std::vector<InstrumentId>>);

} // namespace

TEST_CASE("a books-only stream feeds books, claims no notices, and gives up on a throwing prepare", "[stream]") {
  using DepthRunner = runner::Runner<BuysOnDepth, HistoryListing, FakeBroker, live::SessionExecutor<BooksSession>>;
  BooksSession session;
  session.set_bars(history_bars(3));
  session.fail_history_with(ErrorCategory::HTTP, 500);
  strategy::RiskLimits any_phase;
  any_phase.permitted_phases_ = std::nullopt;
  DepthRunner live_runner(BuysOnDepth{}, any_phase, 512, live::SessionExecutor<BooksSession>(session));
  live_runner.context().set_instrument(samsung_reference());
  live_runner.context().set_last_price(samsung(), Decimal64::parse("70000"));
  BooksOnlyStream stream;
  BooksSource source(session, session, stream, {samsung()});

  runner::PollSchedule schedule;
  schedule.bars_ = std::chrono::seconds(1);
  schedule.depth_ = std::chrono::seconds(1);
  schedule.tick_ = std::chrono::seconds(1);
  schedule.calendar_.reset();
  const auto start = std::chrono::system_clock::time_point{} + std::chrono::hours(24 * 200);
  runner::PollingLoop<DepthRunner, BooksSource, runner::ManualClock> loop(
    live_runner, source, schedule, runner::ManualClock{start}
  );
  loop.allow_unbounded_portfolio_age();
  loop.allow_absent_portfolio();
  runner::StopSource stop;
  loop.run(stop, 1);

  // The first poll gave the stream its lanes, then started it; the depth poll delivered its book.
  CHECK(stream.calls_ == std::vector<std::string>{"set_books", "start"});
  REQUIRE(live_runner.strategy().books_.size() == 1);
  CHECK(live_runner.strategy().books_[0].book_.sequence_ == 1);
  const int prepared = stream.prepares_;
  CHECK(prepared >= 1);

  // A throwing prepare() gives the books up, and no later poll calls it.
  stream.throw_at_prepare_ = true;
  source.poll(runner::PollKind::DEPTH, live_runner);
  CHECK(stream.books().given_up());
  CHECK(stream.prepares_ == prepared + 1);
  CHECK(source.poll(runner::PollKind::DEPTH, live_runner) == runner::PollOutcome::UNCHANGED);
  CHECK(stream.prepares_ == prepared + 1);
}

namespace {

/** An order stream carrying books that puts none itself: the test scripts the store at explicit instants. */
class ScriptedDepthStream : public CountingStream {
public:
  void set_books(const std::vector<InstrumentId>& universe) {
    books_.set_lanes(universe.size());
  }

  BookSlots& books() {
    return books_;
  }

private:
  BookSlots books_;
};

/** Reads the top of the book: records each bar's top, warm-up bars included. */
struct RecordsTop {
  static constexpr bool reads_top_of_book = true;
  std::vector<std::optional<TopOfBook>> tops_;

  template <class Ctx>
  void on_bar(Ctx&, const strategy::BarEvent& bar) {
    tops_.push_back(bar.top_of_book_);
  }
};

/** A book with a bid at 70,000 won plus `frame` for one share and an offer at 70,100 for two. */
DepthSnapshot top_book(int frame, std::chrono::system_clock::time_point received_at) {
  DepthSnapshot book;
  book.instrument_ = InstrumentId{Country::KR, Venue::KRX, "005930"};
  book.bids_ = {DepthLevel{Decimal64(70000 + frame, 0), Decimal64(1, 0)}};
  book.asks_ = {DepthLevel{Decimal64(70100, 0), Decimal64(2, 0)}};
  book.received_at_ = received_at;
  return book;
}

/** Two one-minute bars stamped at their opens, `minute` and the next minute into the day. */
BarSeries two_minutes(std::chrono::system_clock::time_point day, int minute) {
  auto series = minute_bar(day, minute, 1);
  series.bars_.push_back(minute_bar(day, minute + 1, 1).bars_.front());
  return series;
}

} // namespace

TEST_CASE("a live bar takes the top published before its end on an acknowledged lane, and is counted", "[stream]") {
  using Session = FakeSession<WithWorkingOrders>;
  using TopRunner = runner::Runner<RecordsTop, WithWorkingOrders, FakeBroker, live::SessionExecutor<Session>>;
  static_assert(TopRunner::reads_top_of_book);
  Session session;
  TopRunner live_runner(RecordsTop{}, {}, 512, live::SessionExecutor<Session>(session));
  for (const auto& id : {samsung(), hynix()}) {
    auto reference = samsung_reference();
    reference.id_ = id;
    live_runner.context().set_instrument(reference);
  }
  // 09:00 KST.
  const auto day = std::chrono::system_clock::time_point{} + std::chrono::hours(24 * 20425);
  const auto at = [&](int seconds) {
    return day + std::chrono::seconds(seconds);
  };

  // Fed directly, before any source said books come, a live bar is refused.
  CHECK_THROWS_AS(
    live_runner.feed(
      strategy::make_bar_event(
        samsung(), BarInterval{1, BarUnit::MINUTE}, BarStamp::OPEN, minute_bar(day, 0, 1).bars_.front()
      )
    ),
    std::logic_error
  );

  ScriptedDepthStream stream;
  live::SessionSource<Session, runner::MemoryJournal, Session, ScriptedDepthStream> source(
    session, session, stream, {samsung(), hynix()}
  );
  REQUIRE(source.poll(runner::PollKind::HOLDINGS, live_runner) == runner::PollOutcome::UPDATED);
  auto& books = stream.books();
  // Lane 0 is acknowledged; lane 1's first book comes before its acknowledgement.
  books.acknowledged(0);
  books.put(1, top_book(9, at(20)), at(20));
  books.put(0, top_book(1, at(30)), at(30));
  CHECK(books.readiness(at(40)) == BookSlots::Readiness::WAITING);
  books.put(0, top_book(2, at(60)), at(60));
  books.acknowledged(1);
  books.put(1, top_book(8, at(80)), at(80));
  CHECK(books.readiness(at(90)) == BookSlots::Readiness::READY);
  // The connection ends at 09:02:10; a book before the next acknowledgement gives none.
  books.lost(at(130));
  books.put(0, top_book(3, at(140)), at(140));
  books.acknowledged(0);
  books.acknowledged(1);
  CHECK(books.readiness(at(150)) == BookSlots::Readiness::WAITING);
  books.put(0, top_book(4, at(190)), at(190));

  const auto& tops = live_runner.strategy().tops_;
  // Bars ending 09:00 (warm-up) and 09:01 (live): Samsung's takes the 09:00:30 book, not the one at 09:01:00 exactly;
  // Hynix's book came before its acknowledgement.
  session.set_bars_for(samsung().symbol_, two_minutes(day, -1));
  session.set_bars_for(hynix().symbol_, two_minutes(day, -1));
  REQUIRE(source.poll(runner::PollKind::BARS, live_runner) == runner::PollOutcome::UPDATED);
  REQUIRE(tops.size() == 4);
  CHECK_FALSE(tops[0]);
  CHECK_FALSE(tops[1]);
  REQUIRE(tops[2]);
  CHECK(tops[2]->bid_price_ == Decimal64(70001, 0));
  CHECK(tops[2]->bid_quantity_ == Decimal64(1, 0));
  CHECK(tops[2]->ask_price_ == Decimal64(70100, 0));
  CHECK(tops[2]->ask_quantity_ == Decimal64(2, 0));
  CHECK_FALSE(tops[3]);

  // Bars ending 09:02 (warm-up, which a live bar's top would have reached) and 09:03 (live, after the loss).
  session.set_bars_for(samsung().symbol_, two_minutes(day, 1));
  session.set_bars_for(hynix().symbol_, two_minutes(day, 1));
  REQUIRE(source.poll(runner::PollKind::BARS, live_runner) == runner::PollOutcome::UPDATED);
  REQUIRE(tops.size() == 8);
  CHECK(std::none_of(tops.begin() + 4, tops.end(), [](const auto& top) {
    return top.has_value();
  }));

  // The bar ending 09:04 takes the book put after the new acknowledgement.
  session.set_bars_for(samsung().symbol_, minute_bar(day, 3, 1));
  REQUIRE(source.poll(runner::PollKind::BARS, live_runner) == runner::PollOutcome::UPDATED);
  REQUIRE(tops.size() == 9);
  REQUIRE(tops[8]);
  CHECK(tops[8]->bid_price_ == Decimal64(70004, 0));

  // Live intraday bars only: two with a top, three without, the first Hynix's at 09:01.
  CHECK(source.tops_attached() == 2);
  CHECK(source.tops_missing() == 3);
  REQUIRE(source.first_missing());
  CHECK(source.first_missing()->instrument_ == hynix());
  CHECK(source.first_missing()->period_end_ == day + std::chrono::minutes(1));
}
