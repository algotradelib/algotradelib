#include <algotradelib/adapter>
#include <algotradelib/broker>
#include <algotradelib/kis>
#include <algotradelib/network>
#include <algotradelib/src/live/broker_sessions.hpp>
#include <algotradelib/tossinvest>

#include "mock_broker.hpp"

#include <boost/asio/bind_executor.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/use_future.hpp>
#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace algotradelib;

namespace {

/** Returns the instrument used throughout these tests. */
InstrumentId samsung() {
  return InstrumentId{Country::KR, Venue::COMBINED, "005930"};
}

/** Returns a KIS acknowledgement as the adapter would hand one back. */
kis::KisOrderAck kis_ack() {
  kis::KisOrderAck ack;
  ack.ack_.order_id_ = "0000117057";
  ack.ack_.accepted_at_ = std::chrono::system_clock::now();
  ack.order_ = kis::KisOrderRef{"00950", "0000117057"};
  ack.broker_order_time_ = "121052";
  return ack;
}

/** Returns one KIS amendable-order row with the supplied original order number. */
kis::KisOpenOrder kis_open_order(std::string order_number, std::string original_number) {
  kis::KisOpenOrder open_order;
  open_order.order_ref_ = kis::KisOrderRef{"06010", std::move(order_number)};
  open_order.original_order_ = kis::KisOrderRef{"06010", std::move(original_number)};
  open_order.amendable_quantity_ = Decimal64::parse("7");
  open_order.order_.order_id_ = open_order.order_ref_.order_number_;
  open_order.order_.instrument_ = samsung();
  open_order.order_.type_ = OrderType::LIMIT;
  open_order.order_.price_ = Decimal64::parse("70000");
  open_order.order_.quantity_ = Decimal64::parse("10");
  open_order.order_.status_ = OrderStatus::PENDING;
  return open_order;
}

/** Returns a working order carrying an amendable quantity, as KIS reports one. */
template <typename Broker>
WorkingOrder<Broker> working_order() {
  WorkingOrder<Broker> working;
  working.ref_ = OrderRef<Broker>{"0000117057", "00950"};
  working.order_.instrument_ = samsung();
  working.order_.type_ = OrderType::LIMIT;
  working.order_.price_ = Decimal64::parse("70000");
  working.order_.quantity_ = Decimal64::parse("10");
  working.amendable_quantity_ = Decimal64::parse("7");
  return working;
}

/** Completion handler accepting any signature, for compile-time probes only. */
struct AnySink {
  /** Accepts and discards any completion argument. */
  template <typename T>
  void operator()(T) const {}
};

/** Detects whether `Session` accepts a cancellation addressed by `Ref`. */
template <typename Session, typename Ref, typename = void>
struct can_cancel : std::false_type {};

template <typename Session, typename Ref>
struct can_cancel<
  Session, Ref,
  std::void_t<decltype(std::declval<Session&>().async_cancel(
    std::declval<Ref>(), std::declval<AmendInstruction>(), AnySink{}
  ))>
> : std::true_type {};

} // namespace

TEST_CASE("capabilities record each broker's real differences") {
  static_assert(!BrokerCaps<kis::KisClient>::has_account_discovery);
  static_assert(BrokerCaps<tossinvest::TossClient>::has_account_discovery);

  static_assert(!BrokerCaps<kis::KisClient>::has_client_order_id);
  static_assert(BrokerCaps<tossinvest::TossClient>::has_client_order_id);

  static_assert(BrokerCaps<kis::KisClient>::has_amendable_quantity);
  static_assert(!BrokerCaps<tossinvest::TossClient>::has_amendable_quantity);

  static_assert(!BrokerCaps<kis::KisClient>::has_order_by_id);
  static_assert(BrokerCaps<tossinvest::TossClient>::has_order_by_id);

  static_assert(BrokerCaps<kis::KisClient>::has_partial_cancel);
  static_assert(!BrokerCaps<tossinvest::TossClient>::has_partial_cancel);

  static_assert(BrokerCaps<kis::KisClient>::history_requires_range);
  static_assert(!BrokerCaps<tossinvest::TossClient>::history_requires_range);

  static_assert(!BrokerCaps<kis::KisClient>::has_history_cursor);
  static_assert(BrokerCaps<tossinvest::TossClient>::has_history_cursor);

  // A blocking facade answers the same capability questions as its async client.
  static_assert(
    BrokerCaps<kis::KisClient>::has_partial_cancel == BrokerCaps<kis::KisBlockingClient>::has_partial_cancel
  );
  static_assert(
    BrokerCaps<tossinvest::TossClient>::has_order_by_id == BrokerCaps<tossinvest::TossBlockingClient>::has_order_by_id
  );
  // Both answer what may be spent; neither client returns an affordable quantity.
  static_assert(BrokerCaps<kis::KisClient>::has_buying_power);
  static_assert(BrokerCaps<tossinvest::TossClient>::has_buying_power);
  static_assert(!BrokerCaps<kis::KisClient>::has_buying_power_quantity);
  static_assert(!BrokerCaps<tossinvest::TossClient>::has_buying_power_quantity);

  // Only one publishes a commission schedule, and the absent one is absent rather than empty.
  static_assert(BrokerCaps<tossinvest::TossClient>::has_commission_schedule);
  static_assert(!BrokerCaps<kis::KisClient>::has_commission_schedule);

  // Where the sellable figure comes from, which is what a runner branches on: free at KIS, one
  // request per sold instrument at Toss. This deliberately says nothing about which endpoints the
  // brokers publish -- KIS publishes a dedicated inquiry this library does not use.
  static_assert(BrokerCaps<kis::KisClient>::sellable_source == SellableSource::HOLDINGS);
  static_assert(BrokerCaps<tossinvest::TossClient>::sellable_source == SellableSource::INQUIRY);

  static_assert(BrokerCaps<kis::KisClient>::sellable_source == BrokerCaps<kis::KisBlockingClient>::sellable_source);
  static_assert(
    BrokerCaps<tossinvest::TossClient>::has_commission_schedule ==
    BrokerCaps<tossinvest::TossBlockingClient>::has_commission_schedule
  );
  SUCCEED("capabilities are compile-time constants");
}

TEST_CASE("a broker's two clients share one order-reference type") {
  // A reference read through the blocking facade must be usable with the
  // asynchronous client of the same broker, and with no other broker.
  static_assert(std::is_same_v<BrokerSession<kis::KisClient>::Ref, BlockingSession<kis::KisBlockingClient>::Ref>);
  static_assert(
    std::is_same_v<BrokerSession<tossinvest::TossClient>::Ref, BlockingSession<tossinvest::TossBlockingClient>::Ref>
  );
  static_assert(!std::is_same_v<BrokerSession<kis::KisClient>::Ref, BrokerSession<tossinvest::TossClient>::Ref>);
  SUCCEED("reference identity is a compile-time property");
}

TEST_CASE("a reference from another broker cannot be compiled into a cancellation") {
  static_assert(can_cancel<BrokerSession<kis::KisClient>, OrderRef<kis::Broker>>::value);
  static_assert(can_cancel<BrokerSession<tossinvest::TossClient>, OrderRef<tossinvest::Broker>>::value);

  // The broker lives in the reference's type, so mixing brokers is ill-formed
  // rather than a run-time rejection, and costs nothing to enforce.
  static_assert(!can_cancel<BrokerSession<kis::KisClient>, OrderRef<tossinvest::Broker>>::value);
  static_assert(!can_cancel<BrokerSession<tossinvest::TossClient>, OrderRef<kis::Broker>>::value);
  static_assert(!can_cancel<BrokerSession<kis::KisClient>, OrderRef<vendor::Broker>>::value);
  SUCCEED("broker mismatch is rejected at compile time");
}

TEST_CASE("an order reference is opaque, comparable, and hashable") {
  using KisRef = OrderRef<kis::Broker>;
  const KisRef reference{"0000117057", "00950"};
  const KisRef same{"0000117057", "00950"};
  const KisRef other_number{"0000117058", "00950"};
  const OrderRef<tossinvest::Broker> toss_ref{"order-1", ""};

  REQUIRE(reference == same);
  REQUIRE(reference != other_number);

  // The broker name is available without being stored in the value.
  static_assert(KisRef::broker() == std::string_view("kis"));
  static_assert(OrderRef<tossinvest::Broker>::broker() == std::string_view("tossinvest"));
  REQUIRE(reference.str() == "kis:0000117057:00950");
  REQUIRE(toss_ref.str() == "tossinvest:order-1");

  std::unordered_set<KisRef> book;
  book.insert(reference);
  book.insert(same);
  book.insert(other_number);
  REQUIRE(book.size() == 2);
  REQUIRE(book.count(reference) == 1);
}

TEST_CASE("each broker says where an order actually goes", "[broker][route]") {
  // **The real policies, not a double.** The journal test drives this through a
  // local executor with its own hardcoded rule, so it pins the wiring and says
  // nothing about what either broker answers -- verified, because replacing
  // KIS's policy with the identity failed nothing. A test had exercised a
  // reimplementation rather than the thing reimplemented.
  using KisTraits = BrokerTraits<kis::KisClient>;
  using TossTraits = BrokerTraits<tossinvest::TossClient>;

  // KIS documents an omitted EXCG_ID_DVSN_CD as proceeding at KRX, so an order
  // that named no venue is not one that reaches nowhere. Recording UNSPECIFIED
  // for it would let recovery confirm a row from any venue against it.
  REQUIRE(KisTraits::effective_route(Venue::UNSPECIFIED) == Venue::KRX);
  // A stated route is itself, not re-resolved.
  REQUIRE(KisTraits::effective_route(Venue::KRX) == Venue::KRX);
  REQUIRE(KisTraits::effective_route(Venue::NXT) == Venue::NXT);
  REQUIRE(KisTraits::effective_route(Venue::COMBINED) == Venue::COMBINED);

  // Both KIS clients share the policy, so a blocking caller records the same
  // thing an asynchronous one does.
  REQUIRE(BrokerTraits<kis::KisBlockingClient>::effective_route(Venue::UNSPECIFIED) == Venue::KRX);

  // Toss routes nowhere and its listings carry no venue, so UNSPECIFIED is the
  // truth about a Toss order rather than an unrecorded fact.
  REQUIRE(TossTraits::effective_route(Venue::UNSPECIFIED) == Venue::UNSPECIFIED);
  REQUIRE(TossTraits::effective_route(Venue::KRX) == Venue::UNSPECIFIED);
}

TEST_CASE("an amendment changes what it states and leaves the rest alone") {
  using TossTraits = BrokerTraits<tossinvest::TossClient>;
  const OrderRef<tossinvest::Broker> toss_ref{"order-1", ""};

  const auto resting_closing_auction = [] {
    WorkingOrder<tossinvest::Broker> resting;
    resting.order_.instrument_ = InstrumentId{Country::US, Venue::UNSPECIFIED, "AAPL"};
    resting.order_.type_ = OrderType::LIMIT;
    resting.order_.time_in_force_ = TimeInForce::DAY;
    resting.order_.session_ = OrderSession::CLOSING_AUCTION;
    resting.order_.price_ = Decimal64::parse("185.5");
    resting.amendable_quantity_ = Decimal64::parse("10");
    return resting;
  };

  SECTION("the plain form states a price and nothing else, so it is safe") {
    // `OrderShape`'s condition and session are optional, so this states a new
    // price and says nothing about either. That is what a caller writing this
    // form means, and it is now what the type records.
    //
    // It has been wrong twice in opposite directions. Taking the shape as
    // written with `DAY`/`REGULAR` *defaults* made this silently request a move
    // out of the closing auction, which Toss cannot make and cannot refuse.
    // Copying the condition and session from the resting order instead silently
    // discarded a caller's deliberate change. An unset optional is neither.
    const auto instruction =
      replace_with(resting_closing_auction(), OrderShape{OrderType::LIMIT, Decimal64::parse("186.0")});
    REQUIRE_FALSE(instruction.shape_.time_in_force_.has_value());
    REQUIRE_FALSE(instruction.shape_.session_.has_value());
    REQUIRE(instruction.resting_);
    REQUIRE(instruction.resting_->session_ == OrderSession::CLOSING_AUCTION);
    // No change requested, so Toss takes it.
    REQUIRE(TossTraits::to_replacement(toss_ref, instruction).has_value());
  }

  SECTION("reprice says the same thing and is the name for it") {
    const auto instruction = reprice(resting_closing_auction(), Decimal64::parse("186.0"));
    REQUIRE(instruction.shape_.price_ == std::optional<Decimal64>(Decimal64::parse("186.0")));
    REQUIRE(TossTraits::to_replacement(toss_ref, instruction).has_value());
  }

  SECTION("a stated session that differs is a change, and Toss refuses it") {
    auto instruction = replace_with(resting_closing_auction(), OrderShape{OrderType::LIMIT, Decimal64::parse("186.0")});
    // Stated, not defaulted. Toss's modify request has no validity field, so
    // sending this would report a move that did not happen.
    instruction.shape_.session_ = OrderSession::REGULAR;
    const auto refused = TossTraits::to_replacement(toss_ref, instruction);
    REQUIRE_FALSE(refused);
    REQUIRE(refused.error().broker_code_ == "unsupported_session");
    REQUIRE_FALSE(refused.error().reached_broker_);

    instruction.shape_.session_.reset();
    instruction.shape_.time_in_force_ = TimeInForce::IMMEDIATE_OR_CANCEL;
    const auto condition_refused = TossTraits::to_replacement(toss_ref, instruction);
    REQUIRE_FALSE(condition_refused);
    REQUIRE(condition_refused.error().broker_code_ == "unsupported_time_in_force");
  }

  SECTION("an instruction that cannot say what the order is is refused, not assumed") {
    // The hole a presence bit closes. `resting_` was a plain `OrderShape` whose
    // defaults are DAY/REGULAR, so a hand-built instruction naming DAY/REGULAR
    // compared equal to a defaulted original and was sent -- and if the order
    // was really CLS it stayed CLS while the caller was told otherwise.
    AmendInstruction hand_built;
    hand_built.shape_.type_ = OrderType::LIMIT;
    hand_built.shape_.price_ = Decimal64::parse("186.0");
    hand_built.shape_.time_in_force_ = TimeInForce::DAY;
    hand_built.shape_.session_ = OrderSession::REGULAR;
    hand_built.quantity_ = Decimal64::parse("10");
    REQUIRE_FALSE(hand_built.resting_.has_value());

    const auto refused = TossTraits::to_replacement(toss_ref, hand_built);
    REQUIRE_FALSE(refused);
    REQUIRE(refused.error().broker_code_ == "unknown_resting_shape");
    REQUIRE_FALSE(refused.error().reached_broker_);

    // Saying what the order is makes the same instruction answerable.
    hand_built.resting_ = hand_built.shape_;
    REQUIRE(TossTraits::to_replacement(toss_ref, hand_built).has_value());
  }

  SECTION("KIS honours a deliberate change and refuses one it cannot compose") {
    using Traits = BrokerTraits<kis::KisClient>;
    WorkingOrder<kis::Broker> resting;
    resting.order_.instrument_ = InstrumentId{Country::KR, Venue::COMBINED, "005930"};
    resting.order_.type_ = OrderType::LIMIT;
    resting.order_.time_in_force_ = TimeInForce::IMMEDIATE_OR_CANCEL;
    resting.order_.session_ = OrderSession::REGULAR;
    resting.order_.venue_ = Venue::KRX;
    resting.order_.price_ = Decimal64::parse("70000");
    resting.amendable_quantity_ = Decimal64::parse("10");

    OrderRef<kis::Broker> ref;
    ref.primary_ = "0000117057";
    ref.secondary_ = "00950";

    // Unstated: the order keeps its condition, so KIS composes 11 rather than 00.
    const auto kept = Traits::to_replacement(ref, reprice(resting, Decimal64::parse("71000")));
    REQUIRE(kept.has_value());
    REQUIRE(kept.value().time_in_force_ == TimeInForce::IMMEDIATE_OR_CANCEL);
    REQUIRE(kept.value().venue_ == Venue::KRX);

    // Stated: KIS re-sends ORD_DVSN on an amendment and *can* change it, unlike
    // Toss, so a deliberate change is honoured rather than discarded.
    auto to_day = replace_with(resting, OrderShape{OrderType::LIMIT, Decimal64::parse("71000")});
    to_day.shape_.time_in_force_ = TimeInForce::DAY;
    const auto changed = Traits::to_replacement(ref, to_day);
    REQUIRE(changed.has_value());
    REQUIRE(changed.value().time_in_force_ == TimeInForce::DAY);

    // Unstated with nothing to resolve from: refused rather than defaulted,
    // because defaulting it here is how 00 was sent for an IOC order.
    AmendInstruction blind;
    blind.shape_.type_ = OrderType::LIMIT;
    blind.shape_.price_ = Decimal64::parse("71000");
    blind.quantity_ = Decimal64::parse("10");
    const auto refused = Traits::to_replacement(ref, blind);
    REQUIRE_FALSE(refused);
    REQUIRE(refused.error().broker_code_ == "incomplete_shape");
    REQUIRE_FALSE(refused.error().reached_broker_);
  }
}

TEST_CASE("KIS normalizes an acknowledgement into a reference that can amend it") {
  using Traits = BrokerTraits<kis::KisClient>;

  auto placed = Traits::normalize_place(Result<kis::KisOrderAck>(kis_ack()));
  REQUIRE(placed.has_value());
  REQUIRE(placed.value().ack_.order_id_ == "0000117057");
  REQUIRE(placed.value().ref_.primary_ == "0000117057");
  REQUIRE(placed.value().ref_.secondary_ == "00950");

  // Both KIS parts survive the round trip through the opaque reference.
  auto amendment = Traits::to_replacement(
    placed.value().ref_,
    AmendInstruction{
      OrderShape{OrderType::LIMIT, Decimal64::parse("70000")},
      Venue::KRX,
      Decimal64::parse("1"),
      false,
      false,
      // The shape the order already has. Stating it is what lets an adapter tell
      // a change from a value it merely supports, and KIS cannot compose an
      // order code without the condition and session, so it is stated in full.
      OrderShape{OrderType::LIMIT, Decimal64::parse("70000"), TimeInForce::DAY, OrderSession::REGULAR},
    }
  );
  REQUIRE(amendment.has_value());
  REQUIRE(amendment.value().order_.order_number_ == "0000117057");
  REQUIRE(amendment.value().order_.branch_number_ == "00950");

  BrokerError transport;
  transport.category_ = ErrorCategory::TRANSPORT;
  transport.message_ = "connection closed";
  auto failed = Traits::normalize_place(Result<kis::KisOrderAck>(transport));
  REQUIRE_FALSE(failed.has_value());
  REQUIRE(failed.error().category_ == ErrorCategory::TRANSPORT);
}

TEST_CASE("Toss normalizes an acknowledgement into a single-part reference") {
  using Traits = BrokerTraits<tossinvest::TossClient>;

  OrderAck ack;
  ack.order_id_ = "order-1";
  ack.client_order_id_ = std::string("key-1");
  auto placed = Traits::normalize_place(Result<OrderAck>(ack));
  REQUIRE(placed.has_value());
  REQUIRE(placed.value().ref_.primary_ == "order-1");
  REQUIRE(placed.value().ref_.secondary_.empty());
  REQUIRE(placed.value().ack_.client_order_id_.has_value());
}

TEST_CASE("a KIS amendment addresses the live order, never the superseded one") {
  using Traits = BrokerTraits<kis::KisClient>;

  // KIS documents the inquiry's `odno` as the order number assigned when the
  // order was placed, and `orgn_odno` as "정정/취소주문 인경우 원주문번호" — present
  // only when the row is itself a correction, naming the order that correction
  // replaced. These values are the inquiry's own documented response example: the
  // live amendable order is 0001569139 and 0001569136 is already superseded.
  kis::KisOpenOrderPage page;
  page.received_at_ = std::chrono::system_clock::now();
  page.orders_.push_back(kis_open_order("0001569139", "0001569136"));
  page.orders_.push_back(kis_open_order("0001569138", ""));

  auto orders = Traits::normalize_working_orders(Result<kis::KisOpenOrderPage>(page));
  REQUIRE(orders.has_value());
  REQUIRE(orders.value().orders_.size() == 2);

  const auto& corrected = orders.value().orders_[0];
  REQUIRE(corrected.ref_.primary_ == "0001569139");
  REQUIRE(corrected.ref_.primary_ != "0001569136");
  REQUIRE(corrected.amendable_quantity_.has_value());
  REQUIRE(*corrected.amendable_quantity_ == Decimal64::parse("7"));

  // The amendment KIS receives must carry the live order number in ORGN_ODNO.
  auto amendment = Traits::to_cancellation(corrected.ref_, cancel_all(corrected));
  REQUIRE(amendment.has_value());
  REQUIRE(amendment.value().order_.order_number_ == "0001569139");

  const auto& plain = orders.value().orders_[1];
  REQUIRE(plain.ref_.primary_ == "0001569138");
  auto plain_amendment = Traits::to_cancellation(plain.ref_, cancel_all(plain));
  REQUIRE(plain_amendment.value().order_.order_number_ == "0001569138");
}

TEST_CASE("Toss working orders report no amendable quantity rather than zero") {
  using Traits = BrokerTraits<tossinvest::TossClient>;

  OrderPage page;
  page.received_at_ = std::chrono::system_clock::now();
  OrderSnapshot snapshot;
  snapshot.order_id_ = "order-1";
  snapshot.instrument_ = samsung();
  snapshot.quantity_ = Decimal64::parse("10");
  page.orders_.push_back(snapshot);

  auto orders = Traits::normalize_working_orders(Result<OrderPage>(page));
  REQUIRE(orders.has_value());
  REQUIRE(orders.value().orders_.size() == 1);
  REQUIRE(orders.value().orders_[0].ref_.primary_ == "order-1");
  REQUIRE_FALSE(orders.value().orders_[0].amendable_quantity_.has_value());
}

TEST_CASE("KIS refuses an amendment with no quantity instead of inventing one") {
  using Traits = BrokerTraits<kis::KisClient>;
  const OrderRef<kis::Broker> reference{"0000117057", "00950"};

  AmendInstruction without_quantity;
  without_quantity.shape_ = OrderShape{OrderType::LIMIT, Decimal64::parse("70000")};
  without_quantity.all_remaining_ = true;

  auto refused = Traits::to_cancellation(reference, without_quantity);
  REQUIRE_FALSE(refused.has_value());
  REQUIRE(refused.error().category_ == ErrorCategory::INVALID_ARGUMENT);
  REQUIRE(refused.error().broker_code_ == "quantity_required");

  auto accepted = Traits::to_cancellation(reference, cancel_all(working_order<kis::Broker>()));
  REQUIRE(accepted.has_value());
  REQUIRE(accepted.value().all_remaining_);
  REQUIRE(accepted.value().quantity_ == Decimal64::parse("7"));

  auto partial =
    Traits::to_cancellation(reference, cancel_quantity(working_order<kis::Broker>(), Decimal64::parse("3")));
  REQUIRE(partial.has_value());
  REQUIRE_FALSE(partial.value().all_remaining_);
  REQUIRE(partial.value().quantity_ == Decimal64::parse("3"));
}

TEST_CASE("Toss refuses a partial cancellation instead of widening it") {
  using Traits = BrokerTraits<tossinvest::TossClient>;
  const OrderRef<tossinvest::Broker> reference{"order-1", ""};

  auto order = working_order<tossinvest::Broker>();
  order.amendable_quantity_.reset();

  auto refused = Traits::to_cancellation(reference, cancel_quantity(order, Decimal64::parse("3")));
  REQUIRE_FALSE(refused.has_value());
  REQUIRE(refused.error().category_ == ErrorCategory::INVALID_ARGUMENT);
  REQUIRE(refused.error().broker_code_ == "partial_cancel_unsupported");

  auto accepted = Traits::to_cancellation(reference, cancel_all(order));
  REQUIRE(accepted.has_value());
  REQUIRE(accepted.value().order_id_ == "order-1");
}

TEST_CASE("KIS refuses a history filter it cannot express") {
  using Traits = BrokerTraits<kis::KisClient>;
  const kis::KisAccount account{"12345678", "01"};

  OrderHistoryQuery empty;
  auto no_range = Traits::to_history_query(account, empty);
  REQUIRE_FALSE(no_range.has_value());
  REQUIRE(no_range.error().broker_code_ == "range_required");

  OrderHistoryQuery ranged;
  ranged.from_ = Date{2026, 9, 1};
  ranged.to_ = Date{2026, 9, 20};
  auto accepted = Traits::to_history_query(account, ranged);
  REQUIRE(accepted.has_value());
  REQUIRE(accepted.value().from_ == Date{2026, 9, 1});
  REQUIRE(accepted.value().to_ == Date{2026, 9, 20});

  auto with_symbol = ranged;
  with_symbol.symbol_ = std::string("005930");
  REQUIRE(Traits::to_history_query(account, with_symbol).error().broker_code_ == "symbol_filter_unsupported");

  auto with_cursor = ranged;
  with_cursor.cursor_ = std::string("cursor");
  REQUIRE(Traits::to_history_query(account, with_cursor).error().broker_code_ == "cursor_unsupported");

  auto with_limit = ranged;
  with_limit.limit_ = 20;
  REQUIRE(Traits::to_history_query(account, with_limit).error().broker_code_ == "limit_unsupported");
}

TEST_CASE("Toss maps a history query onto its closed listing") {
  using Traits = BrokerTraits<tossinvest::TossClient>;

  OrderHistoryQuery query;
  query.symbol_ = std::string("005930");
  query.cursor_ = std::string("cursor");
  query.limit_ = 50;
  query.from_ = Date{2026, 9, 1};

  auto converted = Traits::to_history_query(77, query);
  REQUIRE(converted.has_value());
  REQUIRE(converted.value().account_sequence_ == 77);
  REQUIRE(converted.value().scope_ == tossinvest::TossOrderScope::CLOSED);
  REQUIRE(converted.value().symbol_ == std::string("005930"));
  REQUIRE(converted.value().cursor_ == std::string("cursor"));
  REQUIRE(converted.value().limit_ == 50);
  REQUIRE(converted.value().from_ == Date{2026, 9, 1});

  // Working orders are the open listing, not a date-filtered history.
  REQUIRE(Traits::open_query(77).scope_ == tossinvest::TossOrderScope::OPEN);
  REQUIRE(Traits::open_query(77).account_sequence_ == 77);
}

TEST_CASE("a pre-flight rejection never reaches the client and never runs inline") {
  net::io_context ioc;
  auto client = std::make_shared<vendor::MockClient>(ioc.get_executor());
  client->ack_ = vendor::MockAck{"ticket-1", std::chrono::system_clock::now()};

  BrokerSession<vendor::MockClient> session(client, vendor::MockAccount{"cust", 1});
  auto strand = net::make_strand(ioc);

  OrderRequest order;
  order.instrument_ = samsung();
  order.quantity_ = Decimal64::parse("1");
  order.price_ = Decimal64::parse("70000");
  order.client_order_id_ = std::string("key-1");

  bool completed = false;
  session.async_place(order, net::bind_executor(strand, [&](Result<PlacedOrder<vendor::Broker>> result) {
    completed = true;
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error().category_ == ErrorCategory::INVALID_ARGUMENT);
    REQUIRE(result.error().broker_code_ == "idempotency_key_unsupported");
  }));

  REQUIRE_FALSE(completed);
  ioc.run();
  REQUIRE(completed);
  REQUIRE(client->place_calls_ == 0);
}

TEST_CASE("the port normalizes and plumbs a full order round trip") {
  net::io_context ioc;
  auto client = std::make_shared<vendor::MockClient>(ioc.get_executor());
  const auto stamped = std::chrono::system_clock::now();
  client->ack_ = vendor::MockAck{"ticket-1", stamped};

  vendor::MockLiveOrders live;
  live.read_at_ = stamped;
  vendor::MockLiveOrder row;
  row.ticket_ = "ticket-1";
  row.open_quantity_ = Decimal64::parse("7");
  row.order_.order_id_ = "ticket-1";
  row.order_.instrument_ = samsung();
  row.order_.type_ = OrderType::LIMIT;
  row.order_.price_ = Decimal64::parse("70000");
  row.order_.quantity_ = Decimal64::parse("10");
  live.rows_.push_back(row);
  client->live_orders_ = live;

  using Session = BrokerSession<vendor::MockClient>;
  Session session(client, vendor::MockAccount{"cust", 1});
  auto strand = net::make_strand(ioc);

  OrderRequest order;
  order.instrument_ = samsung();
  order.quantity_ = Decimal64::parse("10");
  order.price_ = Decimal64::parse("70000");

  Session::Ref placed_ref;
  session.async_quote(samsung(), net::bind_executor(strand, [](Result<QuoteSnapshot>) {}));
  session.async_place(order, net::bind_executor(strand, [&](Result<Session::Placed> result) {
    REQUIRE(result.has_value());
    REQUIRE(result.value().ack_.order_id_ == "ticket-1");
    REQUIRE(result.value().ack_.accepted_at_ == stamped);
    placed_ref = result.value().ref_;
  }));
  ioc.run();

  REQUIRE(placed_ref.primary_ == "ticket-1");
  REQUIRE(placed_ref.str() == "mock:ticket-1");
  REQUIRE(client->place_calls_ == 1);

  Session::WorkingSet working;
  ioc.restart();
  session.async_working_orders(net::bind_executor(strand, [&](Result<Session::WorkingSet> result) {
    REQUIRE(result.has_value());
    working = std::move(result.value());
  }));
  ioc.run();

  REQUIRE(working.orders_.size() == 1);
  REQUIRE(working.orders_[0].ref_ == placed_ref);
  REQUIRE(working.orders_[0].amendable_quantity_ == Decimal64::parse("7"));

  ioc.restart();
  session.async_cancel(
    working.orders_[0].ref_, cancel_all(working.orders_[0]),
    net::bind_executor(strand, [](Result<Session::Placed> result) {
      REQUIRE(result.has_value());
    })
  );
  ioc.run();

  REQUIRE(client->cancel_calls_ == 1);
  REQUIRE(client->last_amendment_.has_value());
  REQUIRE(client->last_amendment_->ticket_ == "ticket-1");
  REQUIRE(client->last_amendment_->whole_);
  REQUIRE(client->last_amendment_->quantity_ == Decimal64::parse("7"));

  session.close();
  REQUIRE(client->close_calls_ == 1);
}

TEST_CASE("the port passes an expressible history filter through unchanged") {
  net::io_context ioc;
  auto client = std::make_shared<vendor::MockClient>(ioc.get_executor());
  OrderPage page;
  page.received_at_ = std::chrono::system_clock::now();
  page.next_cursor_ = std::string("next");
  client->history_ = page;

  BrokerSession<vendor::MockClient> session(client, vendor::MockAccount{"cust-7", 2});
  auto strand = net::make_strand(ioc);

  OrderHistoryQuery query;
  query.cursor_ = std::string("page-2");

  session.async_order_history(query, net::bind_executor(strand, [](Result<OrderPage> result) {
    REQUIRE(result.has_value());
    REQUIRE(result.value().next_cursor_ == std::string("next"));
  }));
  ioc.run();

  REQUIRE(client->history_calls_ == 1);
  REQUIRE(client->last_selector_.has_value());
  REQUIRE(client->last_selector_->customer_ == "cust-7");
  REQUIRE(client->last_selector_->cursor_ == std::string("page-2"));
}

namespace basic_fakes {

/** Answers set by the test; counts the calls that reach it. */
struct Operations {
  static constexpr std::string_view name = "basic";
  static constexpr bool has_buying_power = true;
  static constexpr bool unique_order_references = false;

  Result<QuoteSnapshot> quote(const InstrumentId&) {
    return QuoteSnapshot{};
  }

  Result<BarSeries> bars(const BarQuery&) {
    return BarSeries{};
  }

  Result<HoldingsSnapshot> holdings() {
    return HoldingsSnapshot{};
  }

  Result<Instrument> instrument(const InstrumentId&) {
    return Instrument{};
  }

  Result<BuyingPower> buying_power(const Currency&) {
    return BuyingPower{};
  }

  Result<std::string> place(const OrderRequest&) {
    ++calls_;
    if (throws_) {
      throw std::runtime_error("no reply");
    }
    return placed_;
  }

  std::optional<BrokerError> cancel(const std::string& reference, const OrderRequest&) {
    ++calls_;
    cancelled_ = reference;
    return std::nullopt;
  }

  Result<std::vector<OrderSnapshot>> working_orders() {
    ++calls_;
    return rows_;
  }

  Result<std::vector<OrderSnapshot>> order_history(const Date&, const Date&) {
    ++calls_;
    return rows_;
  }

  int calls_{0};
  bool throws_{false};
  Result<std::string> placed_{std::string("A-1")};
  std::string cancelled_;
  std::vector<OrderSnapshot> rows_;
};

/** Without buying power, checking the hold where it sends. */
struct CheckedOperations {
  static constexpr std::string_view name = "checked";
  static constexpr bool has_fractional_quantity = true;
  static constexpr bool has_buying_power = false;
  static constexpr bool unique_order_references = true;

  Result<QuoteSnapshot> quote(const InstrumentId&, const adapter::HoldCheck& held) {
    return held().value_or(BrokerError{});
  }

  Result<BarSeries> bars(const BarQuery&, const adapter::HoldCheck& held) {
    return held().value_or(BrokerError{});
  }

  Result<HoldingsSnapshot> holdings(const adapter::HoldCheck& held) {
    return held().value_or(BrokerError{});
  }

  Result<Instrument> instrument(const InstrumentId&, const adapter::HoldCheck& held) {
    return held().value_or(BrokerError{});
  }

  Result<std::string> place(const OrderRequest&, const adapter::HoldCheck& held) {
    return held().value_or(BrokerError{});
  }

  std::optional<BrokerError> cancel(const std::string&, const OrderRequest&, const adapter::HoldCheck& held) {
    return held();
  }

  Result<std::vector<OrderSnapshot>> working_orders(const adapter::HoldCheck& held) {
    return held().value_or(BrokerError{});
  }

  Result<std::vector<OrderSnapshot>> order_history(const Date&, const Date&, const adapter::HoldCheck& held) {
    return held().value_or(BrokerError{});
  }
};

/** With a calendar, answering what the test sets. */
struct CalendarOperations : Operations {
  static constexpr bool has_calendar_range = true;

  Result<TradingCalendar> calendar(Country, const std::optional<Date>&) {
    ++calls_;
    return days_;
  }

  Result<TradingCalendar> days_{TradingCalendar{}};
};

/** With a calendar, read with a real login on a demo account; counts every account call. */
struct DemoCalendarOperations : CalendarOperations {
  static constexpr bool demo_needs_real_market_data = true;

  bool is_demo() const {
    return demo_;
  }

  Result<HoldingsSnapshot> holdings() {
    ++calls_;
    return HoldingsSnapshot{};
  }

  Result<BuyingPower> buying_power(const Currency&) {
    ++calls_;
    return BuyingPower{};
  }

  bool demo_{true};
};

/** With a calendar, checking the hold where it sends. */
struct CheckedCalendarOperations : CheckedOperations {
  Result<TradingCalendar> calendar(Country country, const std::optional<Date>&, const adapter::HoldCheck& held) {
    if (auto refused = held()) {
      return *refused;
    }
    TradingCalendar days;
    days.country_ = country;
    return days;
  }
};

} // namespace basic_fakes

using BasicClient = adapter::BasicBroker<basic_fakes::Operations>;
using CalendarClient = adapter::BasicBroker<basic_fakes::CalendarOperations>;
using CheckedCalendarClient = adapter::BasicBroker<basic_fakes::CheckedCalendarOperations>;
using DemoCalendarClient = adapter::BasicBroker<basic_fakes::DemoCalendarOperations>;
ATL_ASSERT_BROKER(BasicClient);
template class adapter::BasicBroker<basic_fakes::Operations>;
ATL_ASSERT_BROKER(adapter::BasicBroker<basic_fakes::CheckedOperations>);
ATL_ASSERT_BROKER(CalendarClient);
ATL_ASSERT_BROKER(CheckedCalendarClient);
ATL_ASSERT_BROKER(DemoCalendarClient);
static_assert(
  BrokerSetup<BrokerTraits<DemoCalendarClient>>::demo_needs_real_market_data &&
  BrokerSetup<BrokerTraits<DemoCalendarClient>>::has_demo
);
static_assert(
  !BrokerSetup<BrokerTraits<BasicClient>>::demo_needs_real_market_data &&
  !BrokerSetup<BrokerTraits<BasicClient>>::has_demo
);
static_assert(!BrokerCaps<BasicClient>::has_calendar);
static_assert(
  BrokerCaps<adapter::BasicBroker<basic_fakes::CheckedOperations>>::has_fractional_quantity &&
  !BrokerCaps<BasicClient>::has_fractional_quantity
);
static_assert(!BrokerCaps<adapter::BasicBroker<basic_fakes::CheckedOperations>>::has_calendar);
static_assert(BrokerCaps<CalendarClient>::has_calendar && BrokerCaps<CalendarClient>::has_calendar_range);
static_assert(
  BrokerCaps<CheckedCalendarClient>::has_calendar && !BrokerCaps<CheckedCalendarClient>::has_calendar_range
);

TEST_CASE("a basic broker cancels only an order it placed", "[port][basic]") {
  auto client = std::make_shared<BasicClient>(basic_fakes::Operations{});
  BlockingSession<BasicClient> session(client, adapter::BasicAccount{});
  auto& operations = client->operations();
  OrderRequest order;
  order.instrument_ = samsung();
  order.quantity_ = Decimal64::parse("10");
  order.price_ = Decimal64::parse("70000");

  const auto placed = session.place(order);
  REQUIRE(placed.has_value());
  OrderSnapshot row;
  row.order_id_ = "A-1";
  row.instrument_ = samsung();
  operations.rows_ = {row};
  const auto working = session.working_orders();
  REQUIRE(working.has_value());
  REQUIRE(working.value().orders_.size() == 1);
  REQUIRE(working.value().orders_[0].ref_ == placed.value().ref_);

  OrderHistoryQuery dates;
  dates.from_ = Date{2026, 12, 18};
  dates.to_ = dates.from_;
  REQUIRE(session.order_history(dates).value().orders_.size() == 1);
  const int calls = operations.calls_;
  dates.symbol_ = std::string("005930");
  REQUIRE(session.order_history(dates).error().broker_code_ == "history_query_unsupported");
  REQUIRE(operations.calls_ == calls);

  REQUIRE(session.cancel(working.value().orders_[0].ref_, cancel_all(working.value().orders_[0])).has_value());
  REQUIRE(operations.cancelled_ == "A-1");
  auto stranger = working.value().orders_[0];
  stranger.ref_.primary_ = "B-2";
  const auto refused = session.cancel(stranger.ref_, cancel_all(stranger));
  REQUIRE_FALSE(refused.error().reached_broker_);
  REQUIRE(operations.calls_ == calls + 1);
}

TEST_CASE("a basic broker passes a refusal on and holds after retry_after", "[port][basic]") {
  auto client = std::make_shared<BasicClient>(basic_fakes::Operations{});
  BlockingSession<BasicClient> session(client, adapter::BasicAccount{});
  auto& operations = client->operations();
  OrderRequest order;
  order.instrument_ = samsung();
  order.quantity_ = Decimal64::parse("10");
  order.price_ = Decimal64::parse("70000");

  BrokerError refusal;
  refusal.category_ = ErrorCategory::INVALID_ARGUMENT;
  refusal.broker_code_ = "R1";
  operations.placed_ = refusal;
  const auto refused = session.place(order);
  REQUIRE(refused.error().category_ == ErrorCategory::INVALID_ARGUMENT);
  REQUIRE(refused.error().broker_code_ == "R1");

  operations.throws_ = true;
  const auto thrown = session.place(order);
  REQUIRE(thrown.error().category_ == ErrorCategory::PROTOCOL);
  REQUIRE(thrown.error().reached_broker_);
  operations.throws_ = false;
  operations.placed_ = std::string();
  const auto empty = session.place(order);
  REQUIRE(empty.error().category_ == ErrorCategory::PROTOCOL);
  REQUIRE(empty.error().reached_broker_);

  BasicClient stopped_clock(basic_fakes::Operations{}, []() -> std::chrono::system_clock::time_point {
    throw std::runtime_error("no clock");
  });
  const auto unstamped = stopped_clock.place(order);
  REQUIRE(unstamped.error().category_ == ErrorCategory::PROTOCOL);
  REQUIRE(unstamped.error().reached_broker_);

  BrokerError wait;
  wait.category_ = ErrorCategory::RATE_LIMIT;
  wait.retry_after_ = std::chrono::seconds(60);
  wait.reached_broker_ = false;
  operations.placed_ = wait;
  REQUIRE(session.place(order).error().category_ == ErrorCategory::RATE_LIMIT);
  REQUIRE(session.working_orders().has_value());

  wait.reached_broker_ = true;
  wait.retry_after_ = std::chrono::seconds::max();
  operations.placed_ = wait;
  const auto waited = session.place(order);
  REQUIRE(waited.error().category_ == ErrorCategory::RATE_LIMIT);
  REQUIRE(waited.error().reached_broker_);
  const int calls = operations.calls_;
  const auto held = session.working_orders();
  REQUIRE(held.error().category_ == ErrorCategory::RATE_LIMIT);
  REQUIRE_FALSE(held.error().reached_broker_);
  REQUIRE(operations.calls_ == calls);
}

TEST_CASE("a basic broker reads a calendar and refuses one for another market or out of order", "[port][basic]") {
  const auto stamp = std::chrono::system_clock::time_point(std::chrono::hours(1));
  auto client = std::make_shared<CalendarClient>(basic_fakes::CalendarOperations{}, [stamp] {
    return stamp;
  });
  BlockingSession<CalendarClient> session(client, adapter::BasicAccount{});
  auto& operations = client->operations();
  TradingCalendar days;
  days.country_ = Country::US;
  days.days_ = {TradingDay{Date{2026, 12, 18}, true}, TradingDay{Date{2026, 12, 19}, false}};
  operations.days_ = days;

  const auto read = session.calendar(Country::US, Date{2026, 12, 18});
  REQUIRE(read.value().days_.size() == 2);
  REQUIRE(read.value().received_at_ == stamp);
  REQUIRE(operations.calls_ == 1);
  REQUIRE(session.calendar(Country::US, Date{2026, 2, 30}).error().broker_code_ == "invalid_date");
  REQUIRE(operations.calls_ == 1);

  const auto elsewhere = session.calendar(Country::KR);
  REQUIRE(elsewhere.error().category_ == ErrorCategory::PROTOCOL);
  REQUIRE(elsewhere.error().reached_broker_);
  days.days_.push_back(days.days_.back());
  operations.days_ = days;
  REQUIRE(session.calendar(Country::US).error().category_ == ErrorCategory::PROTOCOL);

  BlockingSession<CheckedCalendarClient> checked(
    std::make_shared<CheckedCalendarClient>(basic_fakes::CheckedCalendarOperations{}), adapter::BasicAccount{}
  );
  REQUIRE(checked.calendar(Country::US).value().country_ == Country::US);
}

TEST_CASE("a basic broker on a demo reads market data with a real login that cannot trade", "[port][basic]") {
  auto demo = std::make_shared<DemoCalendarClient>(basic_fakes::DemoCalendarOperations{});
  basic_fakes::DemoCalendarOperations real_login;
  real_login.demo_ = false;
  auto real = std::make_shared<DemoCalendarClient>(real_login);
  live::BrokerSessions<DemoCalendarClient> sessions(demo, real);
  sessions.bind(BrokerTraits<DemoCalendarClient>::Account{}, {});
  auto& market = sessions.market();

  REQUIRE(market.calendar(Country::KR).has_value());
  REQUIRE(real->operations().calls_ == 1);
  REQUIRE(demo->operations().calls_ == 0);

  OrderRequest order;
  order.instrument_ = samsung();
  order.quantity_ = Decimal64::parse("1");
  order.price_ = Decimal64::parse("70000");
  const auto placed = real->place(order);
  REQUIRE(placed.has_value());
  AmendInstruction whole;
  whole.all_remaining_ = true;
  OrderHistoryQuery dates;
  dates.from_ = Date{2026, 12, 18};
  dates.to_ = Date{2026, 12, 19};
  const int calls = real->operations().calls_;

  const auto refused = [](const auto& result, const char* path) {
    INFO(path);
    REQUIRE_FALSE(result);
    CHECK(result.error().broker_code_ == "invalid_account");
    CHECK_FALSE(result.error().reached_broker_);
  };
  refused(market.holdings(), "holdings");
  refused(market.buying_power(Currency::krw()), "buying_power");
  refused(market.place(order), "place");
  refused(market.cancel(placed.value().ref_, whole), "cancel");
  refused(market.working_orders(), "working_orders");
  refused(market.order_history(dates), "order_history");
  REQUIRE(real->operations().calls_ == calls);
}

TEST_CASE("bar intervals are a per-interval capability, not one flag") {
  // Both brokers publish minute and daily bars; only KIS publishes the longer
  // periods, so a strategy wanting weekly bars knowingly binds itself to KIS.
  static_assert(BrokerCaps<kis::KisClient>::supports_interval(BarInterval{1, BarUnit::MINUTE}));
  static_assert(BrokerCaps<kis::KisClient>::supports_interval(BarInterval{1, BarUnit::DAY}));
  static_assert(BrokerCaps<kis::KisClient>::supports_interval(BarInterval{1, BarUnit::WEEK}));
  static_assert(BrokerCaps<kis::KisClient>::supports_interval(BarInterval{1, BarUnit::YEAR}));

  static_assert(BrokerCaps<tossinvest::TossClient>::supports_interval(BarInterval{1, BarUnit::MINUTE}));
  static_assert(BrokerCaps<tossinvest::TossClient>::supports_interval(BarInterval{1, BarUnit::DAY}));
  static_assert(!BrokerCaps<tossinvest::TossClient>::supports_interval(BarInterval{1, BarUnit::WEEK}));
  static_assert(!BrokerCaps<tossinvest::TossClient>::supports_interval(BarInterval{1, BarUnit::MONTH}));

  // A blocking facade answers as its asynchronous client does.
  static_assert(
    BrokerCaps<tossinvest::TossBlockingClient>::supports_interval(BarInterval{1, BarUnit::WEEK}) ==
    BrokerCaps<tossinvest::TossClient>::supports_interval(BarInterval{1, BarUnit::WEEK})
  );
  SUCCEED("interval support is a compile-time predicate");
}

TEST_CASE("an interval a broker does not publish is refused before any request") {
  net::io_context ioc;
  auto client = std::make_shared<vendor::MockClient>(ioc.get_executor());
  BarSeries scripted;
  scripted.instrument_ = samsung();
  client->bars_ = scripted;

  BrokerSession<vendor::MockClient> session(client, vendor::MockAccount{"cust", 1});
  auto strand = net::make_strand(ioc);

  BarQuery weekly;
  weekly.instrument_ = samsung();
  weekly.interval_ = BarInterval{1, BarUnit::WEEK};

  bool completed = false;
  session.async_bars(weekly, net::bind_executor(strand, [&](Result<BarSeries> result) {
    completed = true;
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error().category_ == ErrorCategory::INVALID_ARGUMENT);
    REQUIRE(result.error().broker_code_ == "unsupported_interval");
  }));

  REQUIRE_FALSE(completed);
  ioc.run();
  REQUIRE(completed);

  // Refused before the wire: resampling a shorter interval would have answered a
  // different question from the one asked.
  REQUIRE(client->bar_calls_ == 0);
}

TEST_CASE("an order book verb exists only on a broker that publishes one") {
  static_assert(BrokerCaps<kis::KisClient>::has_depth);
  static_assert(BrokerCaps<tossinvest::TossClient>::has_depth);
  static_assert(BrokerCaps<kis::KisBlockingClient>::has_depth);
  static_assert(!BrokerCaps<vendor::MockClient>::has_depth);

  // Unlike a reference from the wrong broker, this one cannot be probed with the
  // detection idiom. A foreign reference fails overload resolution, which is
  // SFINAE-friendly; an unsupported verb exists as a member and fails a
  // `static_assert` inside its body, which is a hard error by design — the message
  // naming the verb and the capability is worth more to whoever hits it than
  // detectability is to this test. The diagnostic itself is verified by hand and
  // recorded in the pull-request report.
  SUCCEED("order book support is a compile-time capability");
}

TEST_CASE("market-data capabilities record what each broker actually offers") {
  // Both publish a book, price bounds, and recent executions.
  static_assert(BrokerCaps<kis::KisClient>::has_price_limits);
  static_assert(BrokerCaps<tossinvest::TossClient>::has_price_limits);
  static_assert(BrokerCaps<kis::KisClient>::has_trade_prints);
  static_assert(BrokerCaps<tossinvest::TossClient>::has_trade_prints);

  // Only Toss quotes a list in one request. Looping single quotes instead would
  // wear the same signature with several times the request cost, so the absence is
  // a compile error rather than an emulation.
  static_assert(!BrokerCaps<kis::KisClient>::has_batch_prices);
  static_assert(BrokerCaps<tossinvest::TossClient>::has_batch_prices);
  static_assert(!BrokerCaps<kis::KisBlockingClient>::has_batch_prices);
  static_assert(BrokerCaps<tossinvest::TossBlockingClient>::has_batch_prices);

  // The in-memory broker offers only bars, which is what keeps the gates honest.
  static_assert(!BrokerCaps<vendor::MockClient>::has_price_limits);
  static_assert(!BrokerCaps<vendor::MockClient>::has_trade_prints);
  static_assert(!BrokerCaps<vendor::MockClient>::has_batch_prices);
  SUCCEED("market-data support is a compile-time capability");
}

TEST_CASE("calendar capabilities record how much one request answers") {
  static_assert(BrokerCaps<kis::KisClient>::has_calendar);
  static_assert(BrokerCaps<tossinvest::TossClient>::has_calendar);

  // KIS answers from a base date onwards; Toss answers with the requested day and
  // the business day either side. A caller needing a month in one call can have it
  // from one broker and not the other.
  static_assert(BrokerCaps<kis::KisClient>::has_calendar_range);
  static_assert(!BrokerCaps<tossinvest::TossClient>::has_calendar_range);

  // The capability means an adapter that fills each day's session hours, which none in the library
  // does yet: Toss publishes them and its adapter drops them.
  static_assert(!BrokerCaps<kis::KisClient>::has_calendar_sessions);
  static_assert(!BrokerCaps<tossinvest::TossClient>::has_calendar_sessions);

  static_assert(!BrokerCaps<vendor::MockClient>::has_calendar);
  SUCCEED("calendar reach is a compile-time capability");
}

TEST_CASE("KIS refuses a calendar for a market it does not publish") {
  // Its holiday inquiry is the domestic market's, so another country is refused
  // rather than answered with Korea's dates.
  const auto refused = BrokerTraits<kis::KisClient>::validate_calendar(Country::US, std::nullopt);
  REQUIRE(refused.has_value());
  REQUIRE(refused->category_ == ErrorCategory::INVALID_ARGUMENT);
  REQUIRE(refused->broker_code_ == "unsupported_market");

  REQUIRE_FALSE(BrokerTraits<kis::KisClient>::validate_calendar(Country::KR, std::nullopt).has_value());

  // Toss publishes both markets it serves.
  REQUIRE_FALSE(BrokerTraits<tossinvest::TossClient>::validate_calendar(Country::US, std::nullopt).has_value());

  // An impossible date is refused by both, before any request.
  REQUIRE(BrokerTraits<kis::KisClient>::validate_calendar(Country::KR, Date{2026, 2, 30}).has_value());
  REQUIRE(BrokerTraits<tossinvest::TossClient>::validate_calendar(Country::KR, Date{2026, 2, 30}).has_value());
}

TEST_CASE("reference data is answered one instrument at a time by both brokers") {
  static_assert(BrokerCaps<kis::KisClient>::has_reference_data);
  static_assert(BrokerCaps<tossinvest::TossClient>::has_reference_data);
  static_assert(!BrokerCaps<vendor::MockClient>::has_reference_data);

  // Toss answers for up to two hundred symbols and KIS for one, so the port asks for
  // one — which both can do — and a caller building a universe goes through
  // `session.client()` rather than having the verb loop on its behalf.
  static_assert(!BrokerCaps<kis::KisClient>::has_batch_reference_data);
  static_assert(BrokerCaps<tossinvest::TossClient>::has_batch_reference_data);
  SUCCEED("reference-data reach is a compile-time capability");
}

namespace {

/** A capability set that lists no working orders and says nothing about their terminal states. */
struct ListsNoWorkingOrders {
  static constexpr bool has_working_orders = false;
};

/** A capability set whose sellable figure comes with the holdings and that states no inquiry basis. */
struct SellableWithHoldings {
  static constexpr SellableSource sellable_source = SellableSource::HOLDINGS;
};

} // namespace

TEST_CASE("the terminal-state answer is read only where working orders are listed") {
  // **Both answers are instantiated here on purpose.** Every shipped adapter answers `false`, so
  // without the mock's `true` that branch of the public member would never be compiled, and a
  // capability constant that nothing instantiates is not checked.
  static_assert(BrokerCaps<vendor::MockClient>::working_orders_state_terminal);
  // None of the shipped working-order inquiries states a terminal status.
  static_assert(!BrokerCaps<kis::KisClient>::working_orders_state_terminal);
  static_assert(!BrokerCaps<tossinvest::TossClient>::working_orders_state_terminal);

  // A broker with no listing is not asked, so it need not answer, and reads `false`.
  static_assert(!caps_detail::terminal_working_state<ListsNoWorkingOrders>());
  // And an inquiry basis is asked only of a broker that makes the inquiry.
  static_assert(!caps_detail::inquiry_basis<SellableWithHoldings>().is_enforceable());
  // Where it is asked, the stated basis is what the session reads: Toss's, all three fields.
  constexpr SellableBasis toss = BrokerCaps<tossinvest::TossClient>::sellable_inquiry_basis;
  static_assert(toss.coverage_ == SellableBasis::Coverage::WHOLE_HOLDING);
  static_assert(toss.resting_ == SellableBasis::RestingTreatment::DEDUCT);
  static_assert(!toss.verified_);
  static_assert(
    BrokerCaps<tossinvest::TossBlockingClient>::sellable_inquiry_basis.coverage_ ==
    SellableBasis::Coverage::WHOLE_HOLDING
  );
  SUCCEED("the capability is read at compile time");
}

TEST_CASE("every adapter states whether it transmits a trigger", "[port][trigger]") {
  // Required on every traits specialization: an adapter that never reads a trigger says `false`, and
  // the session refuses a trigger to it before the adapter runs.
  static_assert(!BrokerCaps<vendor::MockClient>::has_trigger_price);
  static_assert(BrokerCaps<kis::KisClient>::has_trigger_price);
  static_assert(BrokerCaps<kis::KisBlockingClient>::has_trigger_price);
  static_assert(!BrokerCaps<tossinvest::TossClient>::has_trigger_price);
  static_assert(!BrokerCaps<tossinvest::TossBlockingClient>::has_trigger_price);
}

// The trigger rules on place, replace and cancel are held for both sessions at once, through one scripted
// broker, in tests/test-session-parity.cpp. This file keeps the real Toss facade's case below.

TEST_CASE("a blocking session refuses a trigger to a broker without the capability", "[port][trigger]") {
  ssl::context tls(ssl::context::tls_client);
  BlockingSession<tossinvest::TossBlockingClient> session(
    std::make_shared<tossinvest::TossBlockingClient>(tls, tossinvest::TossConfig{}), 1
  );
  OrderRequest order;
  order.instrument_ = samsung();
  order.quantity_ = Decimal64::parse("1");
  order.price_ = Decimal64::parse("70000");
  order.trigger_price_ = Decimal64::parse("69000");

  const auto placed = session.place(order);
  REQUIRE_FALSE(placed);
  CHECK(placed.error().broker_code_ == "unsupported_trigger_price");
  // The session's own refusal, not the Toss client's: the message names the capability.
  CHECK(placed.error().message_.find("has_trigger_price") != std::string::npos);
  CHECK_FALSE(placed.error().reached_broker_);
}

TEST_CASE("a live KIS session bound to no_account refuses every account path before I/O", "[port][kis][account]") {
  // The market-data session `example-live-program` builds from the real account's keys. Live, not
  // demo, because the demo client also refuses the working-order inquiry for its own reason, and a
  // test on a demo config would pass that path without the account check.
  ssl::context tls(ssl::context::tls_client);
  kis::KisConfig config;
  config.is_demo_ = false;
  BlockingSession<kis::KisBlockingClient> session(
    std::make_shared<kis::KisBlockingClient>(tls, std::move(config)), BrokerTraits<kis::KisBlockingClient>::no_account()
  );

  OrderRequest order;
  order.instrument_ = samsung();
  order.side_ = OrderSide::SELL;
  order.quantity_ = Decimal64::parse("1");
  order.price_ = Decimal64::parse("70000");
  const BlockingSession<kis::KisBlockingClient>::Ref ref{"0000123456", "06010"};
  AmendInstruction amendment;
  amendment.shape_.type_ = OrderType::LIMIT;
  amendment.shape_.time_in_force_ = TimeInForce::DAY;
  amendment.shape_.session_ = OrderSession::REGULAR;
  amendment.shape_.price_ = Decimal64::parse("71000");
  amendment.quantity_ = Decimal64::parse("1");
  OrderHistoryQuery history;
  history.from_ = Date{2026, 10, 1};
  history.to_ = Date{2026, 10, 1};

  const auto refused = [](const auto& result, const char* path) {
    INFO(path);
    REQUIRE_FALSE(result);
    CHECK(result.error().broker_code_ == "invalid_account");
    CHECK_FALSE(result.error().reached_broker_);
  };
  refused(session.place(order), "place");
  refused(session.replace(ref, amendment), "replace");
  refused(session.cancel(ref, amendment), "cancel");
  refused(session.holdings(), "holdings");
  refused(session.buying_power(Currency::krw()), "buying_power");
  refused(session.working_orders(), "working_orders");
  refused(session.order_history(history), "order_history");
}

TEST_CASE("with_broker visits the named client and no other", "[port][list]") {
  using Listed = type_list<kis::KisBlockingClient, tossinvest::TossBlockingClient>;
  static_assert(Listed::size == 2);
  int calls = 0;
  const auto visit = [&calls](auto tag) {
    ++calls;
    return std::string(BrokerTraits<typename decltype(tag)::type>::name);
  };
  CHECK(with_broker<Listed>("kis", visit) == std::optional<std::string>("kis"));
  CHECK(with_broker<Listed>("tossinvest", visit) == std::optional<std::string>("tossinvest"));
  CHECK(calls == 2);
  for (const char* other : {"toss", "KIS", ""}) {
    INFO(other);
    CHECK_FALSE(with_broker<Listed>(other, visit));
  }
  CHECK(calls == 2);
}

namespace {

/** The configuration of the fake clients below. */
struct FakeConfig {
  std::string key_;
};

/** A client with the four-argument constructor `make_client` documents, and no default arguments. */
struct FourArgumentClient {
  FourArgumentClient(
    ssl::context&, FakeConfig config, network::HttpClientOptions, std::shared_ptr<network::TokenStore> tokens
  )
  : key_(std::move(config.key_)), tokens_(std::move(tokens)) {}

  std::string key_;
  std::shared_ptr<network::TokenStore> tokens_;
};

/** A client that also takes a calendar cache, as KIS's does. */
struct FiveArgumentClient {
  FiveArgumentClient(
    ssl::context&, FakeConfig config, network::HttpClientOptions, std::shared_ptr<network::TokenStore> tokens,
    std::shared_ptr<network::CalendarCache> calendars
  )
  : key_(std::move(config.key_)), tokens_(std::move(tokens)), calendars_(std::move(calendars)) {}

  std::string key_;
  std::shared_ptr<network::TokenStore> tokens_;
  std::shared_ptr<network::CalendarCache> calendars_;
};

/** A token store the fakes only hold; never called (the file store is POSIX only). */
struct UnusedTokens : network::TokenStore {
  Result<std::unique_ptr<Lock>> lock(const std::string&) override {
    return std::unique_ptr<Lock>();
  }
  Result<std::optional<network::StoredToken>> load(const std::string&) override {
    return std::optional<network::StoredToken>();
  }
  std::optional<BrokerError> publish(const std::string&, const network::StoredToken&) override {
    return std::nullopt;
  }
  std::optional<BrokerError> discard(const std::string&, const std::string&) override {
    return std::nullopt;
  }
  std::optional<BrokerError> remove(const std::string&) override {
    return std::nullopt;
  }
};

/** A calendar cache the fakes only hold; never called. */
struct UnusedCalendars : network::CalendarCache {
  Result<std::optional<TradingCalendar>> load(const std::string&) override {
    return std::optional<TradingCalendar>();
  }
  std::optional<BrokerError> publish(const std::string&, const TradingCalendar&) override {
    return std::nullopt;
  }
};

} // namespace

TEST_CASE("make_client hands each client the stores its constructor takes", "[port][make_client]") {
  using Tokens = std::shared_ptr<network::TokenStore>;
  using Calendars = std::shared_ptr<network::CalendarCache>;
  // The facts make_client relies on: only the KIS client takes a calendar cache.
  static_assert(std::is_constructible_v<
    kis::KisBlockingClient, ssl::context&, kis::KisConfig, network::HttpClientOptions, Tokens, Calendars
  >);
  static_assert(std::is_constructible_v<
    tossinvest::TossBlockingClient, ssl::context&, tossinvest::TossConfig, network::HttpClientOptions, Tokens
  >);
  static_assert(!std::is_constructible_v<
    tossinvest::TossBlockingClient, ssl::context&, tossinvest::TossConfig, network::HttpClientOptions, Tokens, Calendars
  >);

  ssl::context tls(ssl::context::tls_client);
  const network::ClientStores stores{std::make_shared<UnusedTokens>(), std::make_shared<UnusedCalendars>()};
  const auto four = network::make_client<FourArgumentClient>(tls, FakeConfig{"four"}, {}, stores);
  CHECK(four->key_ == "four");
  CHECK(four->tokens_ == stores.tokens_);
  const auto five = network::make_client<FiveArgumentClient>(tls, FakeConfig{"five"}, {}, stores);
  CHECK(five->key_ == "five");
  CHECK(five->tokens_ == stores.tokens_);
  CHECK(five->calendars_ == stores.calendars_);
}

TEST_CASE("a Toss session bound to no_account refuses every account path before I/O", "[port][toss][account]") {
  ssl::context tls(ssl::context::tls_client);
  using Client = tossinvest::TossBlockingClient;
  BlockingSession<Client> session(
    std::make_shared<Client>(tls, tossinvest::TossConfig{}), BrokerTraits<Client>::no_account()
  );

  OrderRequest order;
  order.instrument_ = samsung();
  order.quantity_ = Decimal64::parse("1");
  order.price_ = Decimal64::parse("70000");
  BlockingSession<Client>::Ref ref;
  ref.primary_ = "0000123456";
  AmendInstruction amendment;
  amendment.shape_.type_ = OrderType::LIMIT;
  amendment.shape_.time_in_force_ = TimeInForce::DAY;
  amendment.shape_.session_ = OrderSession::REGULAR;
  amendment.shape_.price_ = Decimal64::parse("71000");
  amendment.quantity_ = Decimal64::parse("1");
  amendment.resting_ = amendment.shape_;
  AmendInstruction cancellation;
  cancellation.all_remaining_ = true;
  OrderHistoryQuery history;
  history.from_ = Date{2026, 10, 1};
  history.to_ = Date{2026, 10, 1};

  const auto refused = [](const auto& result, const char* path) {
    INFO(path);
    REQUIRE_FALSE(result);
    CHECK(result.error().broker_code_ == "invalid_account");
    CHECK_FALSE(result.error().reached_broker_);
  };
  refused(session.place(order), "place");
  refused(session.replace(ref, amendment), "replace");
  refused(session.cancel(ref, cancellation), "cancel");
  refused(session.holdings(), "holdings");
  refused(session.buying_power(Currency::krw()), "buying_power");
  refused(session.sellable_quantity(samsung()), "sellable_quantity");
  refused(session.commissions(), "commissions");
  refused(session.working_orders(), "working_orders");
  refused(session.order_history(history), "order_history");
  refused(session.order(ref), "order");
}

namespace resolve_fakes {

/** One row of the lister's account listing. */
struct Row {
  std::string number_;
  std::string type_;
  int selector_{0};
};

/** A blocking client that lists accounts: the rows or an error, and how often it was asked. */
struct Lister {
  Result<std::vector<Row>> listing_{std::vector<Row>{}};
  int requests_{0};
};

/** A blocking client that lists none, as KIS: the account comes from configuration. */
struct Configured {};

} // namespace resolve_fakes

namespace algotradelib {

/** The lister's traits: only what resolve_account reads, plus every capability BrokerCaps reads. */
template <>
struct BrokerTraits<resolve_fakes::Lister> : mock_port::Capabilities {
  using Account = int;
  static constexpr std::string_view name = "lister";
  static constexpr bool blocking = true;
  static constexpr bool data_only = false;
  static constexpr bool working_orders_state_terminal = false;
  static constexpr bool has_account_discovery = true;
  static Result<std::vector<resolve_fakes::Row>> accounts(resolve_fakes::Lister& client) {
    ++client.requests_;
    return client.listing_;
  }
  static int selector_of(const resolve_fakes::Row& row) {
    return row.selector_;
  }
  static std::string display_of(const resolve_fakes::Row& row) {
    return row.number_;
  }
  static std::string type_of(const resolve_fakes::Row& row) {
    return row.type_;
  }
};

/** The configured client's traits: its account's number is the account itself, none for zero. */
template <>
struct BrokerTraits<resolve_fakes::Configured> : mock_port::Capabilities {
  using Account = int;
  static constexpr std::string_view name = "configured";
  static constexpr bool blocking = true;
  static constexpr bool data_only = false;
  static constexpr bool working_orders_state_terminal = false;
  static std::string display_of(int account) {
    return account > 0 ? std::to_string(account) : std::string();
  }
};

} // namespace algotradelib

TEST_CASE("resolve_account names one account or refuses", "[port][account]") {
  using resolve_fakes::Row;
  const auto refused = [](const auto& result, const char* code, bool reached_broker) {
    REQUIRE_FALSE(result);
    CHECK(result.error().category_ == ErrorCategory::INVALID_ARGUMENT);
    CHECK(result.error().broker_code_ == code);
    CHECK(result.error().reached_broker_ == reached_broker);
  };
  resolve_fakes::Lister lister;
  resolve_fakes::Configured configured;

  SECTION("a configured account is the one candidate where the broker lists none") {
    const auto resolved = resolve_account(configured, 12345678);
    REQUIRE(resolved);
    CHECK(resolved.value().display_number_ == "12345678");
    CHECK(resolved.value().selector_ == 12345678);
    CHECK(resolve_account(configured, 12345678, "1234-5678"));
    refused(resolve_account(configured, std::nullopt), "account_missing", false);
    refused(resolve_account(configured, 12345678, "999"), "account_not_found", false);
    refused(resolve_account(configured, 0), "account_without_number", false);
  }
  SECTION("a configured account is refused where the broker lists them, before any request") {
    lister.listing_ = std::vector<Row>{{"12345678", "cash", 1}};
    refused(resolve_account(lister, 1), "account_configured", false);
    CHECK(lister.requests_ == 0);
  }
  SECTION("a failed listing is returned unchanged") {
    BrokerError error;
    error.category_ = ErrorCategory::TRANSPORT;
    error.broker_code_ = "listing_failed";
    lister.listing_ = error;
    const auto resolved = resolve_account(lister, std::nullopt);
    REQUIRE_FALSE(resolved);
    CHECK(resolved.error().category_ == ErrorCategory::TRANSPORT);
    CHECK(resolved.error().broker_code_ == "listing_failed");
    CHECK(lister.requests_ == 1);
  }
  SECTION("an empty listing is no_accounts, number or not") {
    refused(resolve_account(lister, std::nullopt, "12345678"), "no_accounts", true);
  }
  SECTION("the only listed account, or the one the number names") {
    lister.listing_ = std::vector<Row>{{"12345678", "cash", 1}};
    const auto only = resolve_account(lister, std::nullopt);
    REQUIRE(only);
    CHECK(only.value().selector_ == 1);
    lister.listing_ = std::vector<Row>{{"12345678", "cash", 1}, {"87654321", "margin", 2}};
    const auto named = resolve_account(lister, std::nullopt, "1234-5678");
    REQUIRE(named);
    CHECK(named.value().selector_ == 1);
    CHECK(named.value().type_ == "cash");
    refused(resolve_account(lister, std::nullopt, "--"), "account_not_found", true);
    lister.listing_ = std::vector<Row>{{"DU1234567", "paper", 1}};
    refused(resolve_account(lister, std::nullopt, "U1234567"), "account_not_found", true);
  }
  SECTION("several accounts are refused, showing the last four characters of each") {
    lister.listing_ = std::vector<Row>{{"1234-5678", "cash", 1}, {"87654321", "margin", 2}};
    const auto resolved = resolve_account(lister, std::nullopt);
    refused(resolved, "several_accounts", true);
    CHECK(resolved.error().message_.find("...5678 (cash)") != std::string::npos);
    CHECK(resolved.error().message_.find("...4321 (margin)") != std::string::npos);
    CHECK(resolved.error().message_.find("1234") == std::string::npos);
  }
  SECTION("an account without a number is refused") {
    lister.listing_ = std::vector<Row>{{"", "cash", 1}};
    refused(resolve_account(lister, std::nullopt), "account_without_number", true);
  }
  SECTION("KIS names its account by number and product code, and refuses one it cannot address") {
    ssl::context tls(ssl::context::tls_client);
    using Client = kis::KisBlockingClient;
    Client client(tls, kis::KisConfig{});
    const auto resolved = resolve_account(client, kis::KisAccount{"12345678", "01"}, "1234567801");
    REQUIRE(resolved);
    CHECK(resolved.value().display_number_ == "12345678-01");
    CHECK(resolved.value().selector_.account_number_ == "12345678");
    refused(resolve_account(client, BrokerTraits<Client>::no_account()), "account_without_number", false);
    refused(resolve_account(client, kis::KisAccount{"12345678", ""}), "account_without_number", false);
    refused(resolve_account(client, kis::KisAccount{"1234", "01"}), "account_without_number", false);
  }
}
