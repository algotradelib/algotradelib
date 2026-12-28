// Upbit adapter: the refusals before any order request, the order bodies and signature, and how a send's reply reads.
// Replies are trimmed from the samples in Upbit's documents (new-order.md, cancel-order.md, rest-api-guide.md).

#include <algotradelib/broker>
#include <algotradelib/runner>
#include <algotradelib/upbit>

#include <catch2/catch_test_macros.hpp>

#include "local_https_server.hpp"

#include <chrono>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace algotradelib;

namespace algotradelib::upbit {

/** Reaches the client's connection and clock, which are private by design. */
struct UpbitClientTestAccess {
  /** Points the client at the loopback server, keeping a budget so a hold has somewhere to go. */
  static void connect(UpbitBlockingClient& client, ssl::context& context, const std::string& port) {
    network::HttpClientOptions options;
    options.rate_limit_ = UpbitBlockingClient::default_rate_limit();
    client.http_ =
      std::make_shared<network::AsyncHttpClient>(client.ioc_.get_executor(), context, "localhost", port, options);
  }

  static void set_now(UpbitBlockingClient& client, std::chrono::system_clock::time_point now) {
    client.clock_ = [now] {
      return now;
    };
  }

  static network::RateLimitBudget budget(const UpbitBlockingClient& client) {
    return client.http_->rate_limits()->budget();
  }
};

} // namespace algotradelib::upbit

namespace {

using upbit::UpbitBlockingClient;
using upbit::UpbitClientTestAccess;
using Server = test::LocalHttpsServer;

constexpr const char* kUuid = "9ca023a5-851b-4fec-9f0a-48cd83c2eaae";

upbit::UpbitConfig test_config() {
  upbit::UpbitConfig config;
  config.from_json_text(R"({"access_key":"test-access","secret_key":"test-secret"})", "test");
  return config;
}

struct Loopback {
  Server server;
  ssl::context context{ssl::context::tls_client};
  std::shared_ptr<UpbitBlockingClient> client;

  Loopback() {
    test::trustLocalhostCertificate(context);
    client = std::make_shared<UpbitBlockingClient>(context, test_config());
    UpbitClientTestAccess::connect(*client, context, server.port());
    UpbitClientTestAccess::set_now(*client, *parse_iso8601_timestamp("2026-12-10T03:00:00Z"));
  }
};

OrderRequest limit_buy(const char* price = "5000000", const char* quantity = "0.001") {
  OrderRequest order;
  order.instrument_ = InstrumentId{Country::KR, Venue::UNSPECIFIED, "KRW-ETH"};
  order.side_ = OrderSide::BUY;
  order.type_ = OrderType::LIMIT;
  order.time_in_force_ = TimeInForce::GOOD_TILL_CANCELLED;
  order.quantity_ = Decimal64::parse(quantity);
  order.price_ = Decimal64::parse(price);
  return order;
}

std::string created(const char* side, const char* type, const char* price, const char* volume) {
  return std::string(R"({"uuid":")") + kUuid + R"(","market":"KRW-ETH","side":")" + side + R"(","ord_type":")" + type +
    R"(",)" + (price ? std::string(R"("price":")") + price + R"(",)" : std::string()) + R"("volume":")" + volume +
    R"(","state":"wait","created_at":"2026-12-10T12:00:00+09:00","executed_volume":"0","smp_type":"cancel_taker"})";
}

std::string with_condition(std::string body, const char* condition) {
  return body.insert(1, std::string(R"("time_in_force":")") + condition + R"(",)");
}

} // namespace

ATL_ASSERT_BROKER(upbit::UpbitBlockingClient);

TEST_CASE("an Upbit client paces under every stated limit and signs each request with HS512") {
  ssl::context context{ssl::context::tls_client};
  UpbitBlockingClient client(context, test_config());
  const auto budget = UpbitClientTestAccess::budget(client);
  CHECK(budget.burst_ == 6);
  CHECK(budget.per_second_ == 6);
  CHECK(budget.trading_reserve_ == 2);
  static_assert(!BrokerCaps<UpbitBlockingClient>::has_amount_order);

  // Vectors computed outside the library (Python's hmac and hashlib): repeated keys hashed as written, and no hash
  // claims when there are no parameters.
  const std::string nonce = "00000000-0000-4000-8000-000000000000";
  const upbit::detail::Fields fields{{"states[]", "wait"}, {"states[]", "watch"}, {"page", "1"}, {"limit", "100"}};
  CHECK(upbit::detail::url_query(fields) == "states[]=wait&states[]=watch&page=1&limit=100");
  CHECK(
    upbit::detail::token(test_config(), upbit::detail::signed_query(fields), nonce) ==
    "eyJhbGciOiJIUzUxMiIsInR5cCI6IkpXVCJ9."
    "eyJhY2Nlc3Nfa2V5IjoidGVzdC1hY2Nlc3MiLCJub25jZSI6IjAwMDAwMDAwLTAwMDAtNDAwMC04MDAwLTAwMDAwMDAwMDAwMCIsInF1ZXJ5X2"
    "hhc2giOiI3NGJmNDQ5Mjg1YmFlOTNkNzY1MDMzYTRlZWMyZTMzNWQ4ZDYxZjk5NzA3Yzc1NjJjODcxMGQwOWZmMGZjOGVkN2IyNTZhMjg3MjBi"
    "ZTI5MjJmYzBkYTk2NTk1ZjQ2MDRiMWQyMzdkNzM5ZmU4MGM5Yzk2NTM1NmY3N2ZhYzRmMiIsInF1ZXJ5X2hhc2hfYWxnIjoiU0hBNTEyIn0."
    "I6pN4pgtOSFruKPv4voPlFl18uXSY_5DS-lOyW5hy-qaAUM6L-OOAqacTR0KeHxX94CbElyxRyyB_ruzCdfZlA"
  );
  CHECK(
    upbit::detail::token(test_config(), "", nonce) ==
    "eyJhbGciOiJIUzUxMiIsInR5cCI6IkpXVCJ9."
    "eyJhY2Nlc3Nfa2V5IjoidGVzdC1hY2Nlc3MiLCJub25jZSI6IjAwMDAwMDAwLTAwMDAtNDAwMC04MDAwLTAwMDAwMDAwMDAwMCJ9."
    "rmutGYeHM1ko1EHVS0dNpr64dB1ikifkgPsM6MF2LxkHq4V5HFgycACUGepJj6xr4HAX00Bxxq5HT5HHb0ULPQ"
  );
  CHECK(upbit::detail::random_uuid() != upbit::detail::random_uuid());
  CHECK(upbit::detail::valid_uuid(upbit::detail::random_uuid()));
}

TEST_CASE("an Upbit order the adapter does not send is refused alike by the session and the client, unsent") {
  Loopback loop;
  loop.server.script("/v1/orders", 201, created("bid", "limit", "5000000", "0.001"));
  BlockingSession<UpbitBlockingClient> session(loop.client, upbit::UpbitAccount{});

  const auto refused = [&](const OrderRequest& order) {
    const auto direct = loop.client->place_order({}, order);
    const auto through = session.place(order);
    REQUIRE_FALSE(direct);
    REQUIRE_FALSE(through);
    CHECK(direct.error().broker_code_ == through.error().broker_code_);
    CHECK(direct.error().message_ == through.error().message_);
    CHECK(runner::outcome_of(direct.error()) == runner::SendOutcome::REFUSED_LOCALLY);
    return direct.error().broker_code_;
  };

  auto order = limit_buy();
  order.order_amount_ = Decimal64::parse("10000");
  const auto direct = loop.client->place_order({}, order);
  REQUIRE_FALSE(direct);
  CHECK(direct.error().broker_code_ == "unsupported_order_amount");
  CHECK_FALSE(session.place(order));

  order = limit_buy("5000001");
  CHECK(refused(order) == "off_tick");
  CHECK(refused(limit_buy("1000", "1")) == "order_total_out_of_range");
  CHECK(refused(limit_buy("5000000", "1000")) == "order_total_out_of_range");
  CHECK(refused(limit_buy("5000000", "0.000000001")) == "invalid_quantity");
  order = limit_buy();
  order.type_ = OrderType::MARKET;
  order.price_.reset();
  CHECK(refused(order) == "market_buy_unsupported");
  order.side_ = OrderSide::SELL;
  order.time_in_force_ = TimeInForce::IMMEDIATE_OR_CANCEL;
  CHECK(refused(order) == "time_in_force_unsupported");
  order = limit_buy();
  order.type_ = OrderType::BEST_LIMIT;
  CHECK(refused(order) == "order_type_unsupported");
  order = limit_buy();
  order.venue_ = Venue::KRX;
  CHECK(refused(order) == "venue_unsupported");
  order = limit_buy();
  order.instrument_.symbol_ = "BTC-ETH";
  CHECK(refused(order) == "instrument_unsupported");
  order = limit_buy();
  order.client_order_id_ = std::string(65, 'a');
  CHECK(refused(order) == "invalid_identifier");

  // A partial or routed cancellation, or one that names no UUID, is refused before the DELETE as well.
  AmendInstruction partial;
  partial.quantity_ = Decimal64::parse("0.0005");
  CHECK_FALSE(session.cancel(OrderRef<upbit::Broker>{kUuid, ""}, partial));
  AmendInstruction whole;
  whole.all_remaining_ = true;
  CHECK_FALSE(session.cancel(OrderRef<upbit::Broker>{"not-a-uuid", ""}, whole));
  CHECK_FALSE(loop.client->cancel_order({}, upbit::UpbitAmendment{"not-a-uuid"}));
  CHECK_FALSE(session.replace(OrderRef<upbit::Broker>{kUuid, ""}, whole));

  CHECK(loop.server.scriptedCount("/v1/orders") == 0);
  CHECK(loop.server.connectionCount() == 0);
}

TEST_CASE("an Upbit order is sent once with its shape, cancel_taker and its identifier") {
  Loopback loop;
  auto& server = loop.server;

  auto order = limit_buy();
  order.client_order_id_ = "atl-1";
  server.script(
    "/v1/orders", 201, std::string(created("bid", "limit", "5000000", "0.001")).insert(1, R"("identifier":"atl-1",)")
  );
  auto placed = loop.client->place_order({}, order);
  REQUIRE(placed);
  CHECK(placed.value().order_id_ == kUuid);
  CHECK(
    server.lastBody("/v1/orders") ==
    R"({"market":"KRW-ETH","side":"bid","volume":"0.001","price":"5000000","ord_type":"limit","identifier":"atl-1",)"
    R"("smp_type":"cancel_taker"})"
  );
  CHECK(server.lastHeader("/v1/orders", "Authorization").rfind("Bearer eyJ", 0) == 0);

  server.script("/v1/orders", 201, created("bid", "limit", "5000000", "0.001"));
  order = limit_buy();
  order.time_in_force_ = TimeInForce::DAY;
  REQUIRE(loop.client->place_order({}, order));
  CHECK(server.lastBody("/v1/orders").find("time_in_force") == std::string::npos);

  server.script("/v1/orders", 201, with_condition(created("bid", "limit", "5000000", "0.001"), "ioc"));
  order = limit_buy();
  order.time_in_force_ = TimeInForce::IMMEDIATE_OR_CANCEL;
  REQUIRE(loop.client->place_order({}, order));
  CHECK(server.lastBody("/v1/orders").find(R"("time_in_force":"ioc")") != std::string::npos);
  server.script("/v1/orders", 201, with_condition(created("bid", "limit", "5000000", "0.001"), "fok"));
  order.time_in_force_ = TimeInForce::FILL_OR_KILL;
  REQUIRE(loop.client->place_order({}, order));
  CHECK(
    server.lastBody("/v1/orders") ==
    R"({"market":"KRW-ETH","side":"bid","volume":"0.001","price":"5000000","ord_type":"limit","time_in_force":"fok",)"
    R"("smp_type":"cancel_taker"})"
  );

  server.script("/v1/orders", 201, created("ask", "market", nullptr, "0.5"));
  order = limit_buy();
  order.side_ = OrderSide::SELL;
  order.type_ = OrderType::MARKET;
  order.time_in_force_ = TimeInForce::DAY;
  order.price_.reset();
  order.quantity_ = Decimal64::parse("0.5");
  REQUIRE(loop.client->place_order({}, order));
  CHECK(
    server.lastBody("/v1/orders") ==
    R"({"market":"KRW-ETH","side":"ask","volume":"0.5","ord_type":"market","smp_type":"cancel_taker"})"
  );
  CHECK(server.scriptedCount("/v1/orders") == 1);
}

TEST_CASE("Upbit's documented refusals reject a send and everything else leaves it unknown") {
  Loopback loop;
  auto& server = loop.server;
  const auto placed = [&](unsigned status, const std::string& body) {
    server.script("/v1/orders", status, body);
    const auto result = loop.client->place_order({}, limit_buy());
    REQUIRE_FALSE(result);
    CHECK(result.error().reached_broker_);
    CHECK(server.scriptedCount("/v1/orders") == 1);
    return runner::outcome_of(result.error());
  };
  const auto named = [](const char* name) {
    return std::string(R"({"error":{"name":")") + name + R"(","message":"x"}})";
  };
  CHECK(placed(400, named("insufficient_funds_bid")) == runner::SendOutcome::REJECTED);
  CHECK(placed(400, named("under_min_total_bid")) == runner::SendOutcome::REJECTED);
  CHECK(placed(403, named("market_offline")) == runner::SendOutcome::REJECTED);
  CHECK(placed(401, named("jwt_verification")) == runner::SendOutcome::REJECTED);
  CHECK(placed(400, named("duplicated_identifier")) == runner::SendOutcome::INDETERMINATE);
  CHECK(placed(401, named("nonce_used")) == runner::SendOutcome::INDETERMINATE);
  CHECK(placed(400, named("market_offline")) == runner::SendOutcome::INDETERMINATE);
  CHECK(placed(500, named("server_error")) == runner::SendOutcome::INDETERMINATE);
  CHECK(placed(400, "<html>bad</html>") == runner::SendOutcome::INDETERMINATE);
  CHECK(placed(201, "not json") == runner::SendOutcome::INDETERMINATE);
  CHECK(placed(201, created("ask", "limit", "5000000", "0.001")) == runner::SendOutcome::INDETERMINATE);
  CHECK(placed(201, created("bid", "limit", "5000000", "0.002")) == runner::SendOutcome::INDETERMINATE);
  auto maker = created("bid", "limit", "5000000", "0.001");
  maker.replace(maker.find("cancel_taker"), 12, "cancel_maker");
  CHECK(placed(201, maker) == runner::SendOutcome::INDETERMINATE);
  auto unstated = created("bid", "limit", "5000000", "0.001");
  unstated.insert(1, R"("time_in_force":false,)");
  CHECK(placed(201, unstated) == runner::SendOutcome::INDETERMINATE);
  auto invalid = created("bid", "limit", "5000000", "0.001");
  invalid.replace(invalid.find(R"("5000000")"), 9, "05e6");
  CHECK(placed(201, invalid) == runner::SendOutcome::INDETERMINATE);
  CHECK(
    placed(201, with_condition(created("bid", "limit", "5000000", "0.001"), "ioc")) ==
    runner::SendOutcome::INDETERMINATE
  );
  // An immediate-or-cancel order acknowledged as a resting limit is unproven.
  auto ioc = limit_buy();
  ioc.time_in_force_ = TimeInForce::IMMEDIATE_OR_CANCEL;
  server.script("/v1/orders", 201, created("bid", "limit", "5000000", "0.001"));
  const auto resting = loop.client->place_order({}, ioc);
  REQUIRE_FALSE(resting);
  CHECK(runner::outcome_of(resting.error()) == runner::SendOutcome::INDETERMINATE);

  // A cancellation of an order that already ended refuses only the cancellation; a reply naming another order is
  // unknown.
  const auto cancelled = [&](unsigned status, const std::string& body) {
    server.script("/v1/order", status, body);
    const auto result = loop.client->cancel_order({}, upbit::UpbitAmendment{kUuid});
    REQUIRE_FALSE(result);
    return runner::outcome_of(result.error());
  };
  CHECK(cancelled(404, named("order_not_found")) == runner::SendOutcome::REJECTED);
  CHECK(cancelled(404, named("not_found")) == runner::SendOutcome::INDETERMINATE);
  CHECK(
    cancelled(200, R"({"uuid":"0ca023a5-851b-4fec-9f0a-48cd83c2eaae","state":"wait"})") ==
    runner::SendOutcome::INDETERMINATE
  );
  server.script("/v1/order", 200, created("bid", "limit", "5000000", "0.001"));
  BlockingSession<UpbitBlockingClient> session(loop.client, upbit::UpbitAccount{});
  AmendInstruction whole;
  whole.all_remaining_ = true;
  CHECK(session.cancel(OrderRef<upbit::Broker>{kUuid, ""}, whole));
  CHECK(server.scriptedCount("/v1/order") == 1);
  CHECK(server.lastHeader("/v1/order", "Authorization").rfind("Bearer eyJ", 0) == 0);
}

TEST_CASE("an Upbit 418 holds every later request, which then sends nothing") {
  Loopback loop;
  auto& server = loop.server;
  server.script("/v1/orders", 418, R"({"error":{"name":"too_many_requests","message":"banned"}})");
  server.script("/v1/ticker", 200, R"([{"market":"KRW-ETH","trade_price":5000000}])");
  const auto banned = loop.client->place_order({}, limit_buy());
  REQUIRE_FALSE(banned);
  CHECK(runner::outcome_of(banned.error()) == runner::SendOutcome::INDETERMINATE);
  CHECK(banned.error().retry_after_ == std::chrono::seconds(60));

  const auto held = loop.client->quote(InstrumentId{Country::KR, Venue::UNSPECIFIED, "KRW-ETH"});
  REQUIRE_FALSE(held);
  CHECK_FALSE(held.error().reached_broker_);
  CHECK(server.scriptedCount("/v1/ticker") == 0);
  CHECK(server.scriptedCount("/v1/orders") == 1);
}

TEST_CASE("an Upbit 418 holds for the wait its message states, and a zero Retry-After for the default") {
  const auto held_for = [](const std::string& message, std::map<std::string, std::string> headers) {
    Loopback loop;
    loop.server.scriptSequence(
      "/v1/orders",
      {{418, R"({"error":{"name":"too_many_requests","message":")" + message + R"("}})", std::move(headers)}}
    );
    loop.server.script("/v1/ticker", 200, R"([{"market":"KRW-ETH","trade_price":5000000}])");
    const auto banned = loop.client->place_order({}, limit_buy());
    REQUIRE_FALSE(banned);
    CHECK_FALSE(loop.client->quote(InstrumentId{Country::KR, Venue::UNSPECIFIED, "KRW-ETH"}));
    CHECK(loop.server.scriptedCount("/v1/ticker") == 0);
    return banned.error().retry_after_;
  };
  CHECK(held_for("banned for 2 minutes", {}) == std::chrono::seconds(120));
  const std::string korean = "\xEC\x9A\x94\xEC\xB2\xAD \xEC\xA0\x9C\xED\x95\x9C 300\xEC\xB4\x88"; // 300 seconds
  CHECK(held_for(korean, {}) == std::chrono::seconds(300));
  CHECK(held_for("banned", {{"Retry-After", "0"}}) == std::chrono::seconds(60));
  CHECK(held_for("banned", {{"Retry-After", "99999999999"}}) == std::chrono::seconds(86400));
  CHECK(upbit::detail::stated_wait("wait 90 sec, 1 hour if repeated") == 3600);
  CHECK_FALSE(upbit::detail::stated_wait("error 4185"));
  CHECK(upbit::detail::stated_wait("1 minute 30 seconds") == 90);
  const std::string composite = "1\xEB\xB6\x84 30\xEC\xB4\x88"; // 1 minute 30 seconds
  CHECK(upbit::detail::stated_wait(composite) == 90);
  CHECK(held_for(composite, {}) == std::chrono::seconds(90));
}

TEST_CASE("an Upbit order row keeps a partly filled cancellation's fills from its trades") {
  Loopback loop;
  // The documented individual-order shape: no aggregate `executed_funds`, the value in `trades`.
  const std::string row = std::string(R"({"market":"KRW-ETH","uuid":")") + kUuid +
    R"(","side":"bid","ord_type":"limit","price":"5000000","state":"cancel","created_at":"2026-12-10T12:00:00+09:00",)"
    R"("volume":"0.003","remaining_volume":"0.001","executed_volume":"0.002","paid_fee":"5","smp_type":"cancel_taker",)"
    R"("trades_count":2,"trades":[{"market":"KRW-ETH","price":"5000000","volume":"0.0015","funds":"7500"},)"
    R"({"market":"KRW-ETH","price":"5000000","volume":"0.0005","funds":"2500"}]})";
  loop.server.script("/v1/order", 200, row);
  const auto order = loop.client->order_by_id({}, kUuid);
  REQUIRE(order);
  CHECK(order.value().status_ == OrderStatus::CANCELED);
  CHECK(order.value().execution_.filled_quantity_ == Decimal64::parse("0.002"));
  REQUIRE(order.value().execution_.filled_amount_);
  CHECK(order.value().execution_.filled_amount_->amount_ == Decimal64::parse("10000"));

  auto missing = row;
  missing.replace(missing.find(R"("executed_volume":"0.002",)"), 26, "");
  loop.server.script("/v1/order", 200, missing);
  const auto unread = loop.client->order_by_id({}, kUuid);
  REQUIRE_FALSE(unread);
  CHECK(unread.error().category_ == ErrorCategory::PROTOCOL);
}

TEST_CASE("an Upbit 429 with Retry-After 1 holds a full second even late in the second") {
  Loopback loop;
  UpbitClientTestAccess::set_now(*loop.client, *parse_iso8601_timestamp("2026-12-10T03:00:00.950Z"));
  loop.server.scriptSequence(
    "/v1/ticker",
    {{429, R"({"error":{"name":"too_many_requests","message":"x"}})", {{"Retry-After", "1"}}},
      {200, R"([{"market":"KRW-ETH","trade_price":5000000}])", {}}}
  );
  const InstrumentId eth{Country::KR, Venue::UNSPECIFIED, "KRW-ETH"};
  REQUIRE_FALSE(loop.client->quote(eth));
  const auto started = std::chrono::steady_clock::now();
  CHECK(loop.client->quote(eth));
  CHECK(std::chrono::steady_clock::now() - started >= std::chrono::milliseconds(900));
}

TEST_CASE("an Upbit closed list keeps a fill without its value beside a valued one") {
  Loopback loop;
  // The documented example's row (no executed_funds, no trades), then the recorded reply's shape
  // (api.upbit.com, 2026-12-05).
  loop.server.script(
    "/v1/orders/closed", 200,
    R"([{"uuid":"d098ceaf-6811-4df8-97f2-b7e01aefc03f","side":"bid","ord_type":"limit","price":"140000000",)"
    R"("state":"done","market":"KRW-BTC","created_at":"2025-07-04T15:00:00+09:00","volume":"1.0",)"
    R"("remaining_volume":"0.0","executed_volume":"1.0","reserved_fee":"0.0","remaining_fee":"0.0",)"
    R"("paid_fee":"70000.0","locked":"0.0","smp_type":"none","prevented_volume":"0","prevented_locked":"0",)"
    R"("trades_count":1},)"
    R"({"uuid":"00000000-0000-4000-8001-000000000001","side":"ask","ord_type":"limit","price":"770",)"
    R"("state":"done","market":"KRW-QTUM","created_at":"2026-12-05T14:45:52+09:00","volume":"150",)"
    R"("remaining_volume":"0","prevented_volume":"0","reserved_fee":"0","remaining_fee":"0","paid_fee":"57.75",)"
    R"("locked":"0","prevented_locked":"0","executed_volume":"150","executed_funds":"115500","trades_count":3,)"
    R"("smp_type":"none"}])"
  );
  loop.server.script("/v1/order", 200, "{}");
  const auto page = loop.client->order_history({}, OrderHistoryQuery{});
  REQUIRE(page);
  REQUIRE(page.value().orders_.size() == 2);
  const auto& unvalued = page.value().orders_[0];
  CHECK(unvalued.order_id_ == "d098ceaf-6811-4df8-97f2-b7e01aefc03f");
  CHECK(unvalued.status_ == OrderStatus::FILLED);
  CHECK(unvalued.execution_.filled_quantity_ == Decimal64::parse("1.0"));
  REQUIRE(unvalued.execution_.commission_);
  CHECK(unvalued.execution_.commission_->amount_ == Decimal64::parse("70000"));
  CHECK_FALSE(unvalued.execution_.filled_amount_);
  CHECK_FALSE(unvalued.execution_.average_filled_price_);
  const auto& valued = page.value().orders_[1];
  CHECK(valued.order_id_ == "00000000-0000-4000-8001-000000000001");
  REQUIRE(valued.execution_.filled_amount_);
  CHECK(valued.execution_.filled_amount_->amount_ == Decimal64::parse("115500"));
  CHECK(loop.server.scriptedCount("/v1/orders/closed") == 1);
  CHECK(loop.server.scriptedCount("/v1/order") == 0);
}

TEST_CASE("an Upbit 429 on a read is a rate limit and holds the connection briefly") {
  Loopback loop;
  auto& server = loop.server;
  server.scriptSequence(
    "/v1/ticker",
    {{429, R"({"error":{"name":"too_many_requests","message":"x"}})", {}},
      {200, R"([{"market":"KRW-ETH","trade_price":5000000}])", {}}}
  );
  const InstrumentId eth{Country::KR, Venue::UNSPECIFIED, "KRW-ETH"};
  const auto limited = loop.client->quote(eth);
  REQUIRE_FALSE(limited);
  CHECK(limited.error().category_ == ErrorCategory::RATE_LIMIT);
  CHECK(limited.error().retry_after_ == std::chrono::seconds(1));
  CHECK(loop.client->rate_limit_stats()->broker_rejections_ == 1);
  CHECK(loop.client->quote(eth));
  CHECK(server.scriptedCount("/v1/ticker") == 2);
}
