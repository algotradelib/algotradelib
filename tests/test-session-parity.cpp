// Both sessions held to the same order behaviour, through the same scripted broker.
//
// `BrokerSession` and `BlockingSession` each write their own place, replace and cancel. The rules that matter
// -- an unsupported trigger refused before the adapter, on placement and modification but never on cancellation
// -- are shared through `port_detail::prepare_place` / `prepare_replace`, and this file is what makes a drift
// between the two classes a failing test rather than a review item. Every case runs once per session.
#include "mock_broker.hpp"

#include <boost/asio/io_context.hpp>
#include <boost/asio/use_future.hpp>
#include <catch2/catch_template_test_macros.hpp>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <memory>
#include <string>

using namespace algotradelib;

namespace {

InstrumentId samsung() {
  return InstrumentId{Country::KR, Venue::COMBINED, "005930"};
}

const vendor::MockAccount kAccount{"cust", 1};

using Placed = PlacedOrder<vendor::Broker>;
using Ref = OrderRef<vendor::Broker>;

/** The asynchronous session, each verb run to completion on its own loop. */
struct AsyncDriver {
  net::io_context ioc_;
  std::shared_ptr<vendor::MockClient> client_ = std::make_shared<vendor::MockClient>(ioc_.get_executor());
  BrokerSession<vendor::MockClient> session_{client_, kAccount};

  vendor::MockClient& mock() {
    return *client_;
  }

  template <typename Future>
  auto finish(Future future) {
    ioc_.restart();
    ioc_.run();
    return future.get();
  }
  Result<Placed> place(OrderRequest order) {
    return finish(session_.async_place(std::move(order), net::use_future));
  }
  Result<Placed> replace(const Ref& ref, AmendInstruction instruction) {
    return finish(session_.async_replace(ref, std::move(instruction), net::use_future));
  }
  Result<Placed> cancel(const Ref& ref, AmendInstruction instruction) {
    return finish(session_.async_cancel(ref, std::move(instruction), net::use_future));
  }
  Result<OrderPage> order_history(OrderHistoryQuery query) {
    return finish(session_.async_order_history(std::move(query), net::use_future));
  }
};

/** The blocking session over the blocking mock, which drives the same in-memory client. */
struct BlockingDriver {
  std::shared_ptr<vendor::MockBlockingClient> client_ = std::make_shared<vendor::MockBlockingClient>();
  BlockingSession<vendor::MockBlockingClient> session_{client_, kAccount};

  vendor::MockClient& mock() {
    return client_->mock();
  }

  Result<Placed> place(OrderRequest order) {
    return session_.place(std::move(order));
  }
  Result<Placed> replace(const Ref& ref, AmendInstruction instruction) {
    return session_.replace(ref, instruction);
  }
  Result<Placed> cancel(const Ref& ref, AmendInstruction instruction) {
    return session_.cancel(ref, instruction);
  }
  Result<OrderPage> order_history(OrderHistoryQuery query) {
    return session_.order_history(query);
  }
};

/** A resting stop-limit order, as a working-order listing would report it. */
WorkingOrder<vendor::Broker> resting_stop() {
  WorkingOrder<vendor::Broker> working;
  working.ref_.primary_ = "ticket-1";
  working.order_.instrument_ = samsung();
  working.order_.type_ = OrderType::STOP_LIMIT;
  working.order_.price_ = Decimal64::parse("69000");
  working.order_.trigger_price_ = Decimal64::parse("69500");
  working.order_.time_in_force_ = TimeInForce::DAY;
  working.order_.session_ = OrderSession::REGULAR;
  working.amendable_quantity_ = Decimal64::parse("10");
  return working;
}

/** A plain resting limit order, with no trigger. */
WorkingOrder<vendor::Broker> resting_limit() {
  auto working = resting_stop();
  working.order_.type_ = OrderType::LIMIT;
  working.order_.trigger_price_.reset();
  return working;
}

/** Scripts the mock to accept every order instruction, and zeroes the adapter-hook counters. */
template <typename Driver>
void accept_orders(Driver& driver) {
  driver.mock().ack_ = vendor::MockAck{"ticket-1", std::chrono::system_clock::now()};
  mock_port::Normalizers::validate_place_calls_ = 0;
  mock_port::Normalizers::to_replacement_calls_ = 0;
}

} // namespace

TEMPLATE_TEST_CASE(
  "both sessions refuse a modification that would carry a trigger", "[port][parity]", AsyncDriver, BlockingDriver
) {
  TestType driver;
  accept_orders(driver);
  const auto stop = resting_stop();

  SECTION("restating it") {
    const auto replaced = driver.replace(stop.ref_, reprice(stop, Decimal64::parse("68000")));
    REQUIRE_FALSE(replaced);
    CHECK(replaced.error().broker_code_ == "unsupported_trigger_price");
    CHECK_FALSE(replaced.error().reached_broker_);
  }
  SECTION("keeping the resting one") {
    const auto replaced =
      driver.replace(stop.ref_, replace_with(stop, OrderShape{OrderType::STOP_LIMIT, Decimal64::parse("68000")}));
    REQUIRE_FALSE(replaced);
    CHECK(replaced.error().broker_code_ == "unsupported_trigger_price");
  }
  CHECK(driver.mock().replace_calls_ == 0);
  CHECK(mock_port::Normalizers::to_replacement_calls_ == 0);
}

TEMPLATE_TEST_CASE("both sessions send a valid modification once", "[port][parity]", AsyncDriver, BlockingDriver) {
  TestType driver;
  accept_orders(driver);
  const auto limit = resting_limit();

  const auto replaced = driver.replace(limit.ref_, reprice(limit, Decimal64::parse("68000")));
  REQUIRE(replaced);
  CHECK(driver.mock().replace_calls_ == 1);
  REQUIRE(driver.mock().last_amendment_);
  CHECK(driver.mock().last_amendment_->ticket_ == "ticket-1");
}

TEMPLATE_TEST_CASE(
  "both sessions refuse an order by amount before the adapter", "[port][parity]", AsyncDriver, BlockingDriver
) {
  TestType driver;
  accept_orders(driver);
  OrderRequest order;
  order.instrument_ = samsung();
  order.type_ = OrderType::MARKET;
  order.order_amount_ = Decimal64::parse("100000");

  const auto unsupported = driver.place(order);
  REQUIRE_FALSE(unsupported);
  CHECK(unsupported.error().broker_code_ == "unsupported_order_amount");
  CHECK_FALSE(unsupported.error().reached_broker_);

  order.quantity_ = Decimal64::parse("1");
  const auto invalid = driver.place(order);
  REQUIRE_FALSE(invalid);
  CHECK(invalid.error().broker_code_ == "invalid_order_amount");
  CHECK(driver.mock().place_calls_ == 0);
  CHECK(mock_port::Normalizers::validate_place_calls_ == 0);
}
