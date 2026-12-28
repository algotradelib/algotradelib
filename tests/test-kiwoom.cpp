// Reply bodies are the published specification's response examples, trimmed, unless a test says otherwise.

#include <algotradelib/kis>
#include <algotradelib/kiwoom>
#include <algotradelib/live>
#include <algotradelib/tossinvest>

#include <boost/asio/use_future.hpp>
#include <catch2/catch_test_macros.hpp>

#include "local_https_server.hpp"

#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace algotradelib;

namespace algotradelib::kiwoom {

/** Reaches the client's pure request builders and parsers, which are private by design. */
struct KiwoomClientTestAccess {
  /** Points `client` at a loopback server in place of Kiwoom's host; its configuration is unchanged. */
  static void connect(KiwoomClient& client, ssl::context& context, const std::string& port) {
    client.http_ = std::make_shared<network::AsyncHttpClient>(client.strand_, context, "localhost", port);
  }

  static Result<QuoteSnapshot> quote(InstrumentId instrument, network::HttpResponse response) {
    return KiwoomClient::parse_quote(std::move(instrument), Result<network::HttpResponse>(std::move(response)));
  }

  static Result<PriceLimits> price_limits(network::HttpResponse response) {
    return KiwoomClient::parse_price_limits(InstrumentId{}, Result<network::HttpResponse>(std::move(response)));
  }

  static Result<DepthSnapshot> depth(InstrumentId instrument, network::HttpResponse response) {
    return KiwoomClient::parse_depth(std::move(instrument), Result<network::HttpResponse>(std::move(response)));
  }

  static Result<std::vector<TradePrint>> trades(network::HttpResponse response, int count) {
    return KiwoomClient::parse_trades(Result<network::HttpResponse>(std::move(response)), count);
  }

  static Result<Instrument> instrument(InstrumentId subject, network::HttpResponse response) {
    return KiwoomClient::parse_instrument(std::move(subject), Result<network::HttpResponse>(std::move(response)));
  }

  static Result<KiwoomDeposit> deposit(network::HttpResponse response) {
    return KiwoomClient::parse_deposit(Result<network::HttpResponse>(std::move(response)));
  }

  static Result<KiwoomOrderableAmount> orderable(network::HttpResponse response) {
    return KiwoomClient::parse_orderable_amount(Result<network::HttpResponse>(std::move(response)));
  }

  static Result<std::vector<KiwoomAccountInfo>> accounts(network::HttpResponse response) {
    return KiwoomClient::parse_accounts(Result<network::HttpResponse>(std::move(response)));
  }

  static Result<KiwoomOrderAck> order_ack(const std::string& symbol, network::HttpResponse response) {
    return KiwoomClient::parse_order_ack(symbol, Result<network::HttpResponse>(std::move(response)));
  }

  static Result<KiwoomOrderAck> order_ack(network::HttpResponse response, KiwoomOrderOperation operation, bool demo) {
    return KiwoomClient::parse_order_ack("005930", Result<network::HttpResponse>(std::move(response)), operation, demo);
  }

  static KiwoomOpenOrder open_order(const json::object& row) {
    return KiwoomClient::parse_open_order(row);
  }

  static OrderSnapshot history_row(const json::object& row, const Date& date, bool demo = false) {
    return KiwoomClient::parse_history_row(row, date, demo);
  }

  /** @brief A day's history as the completed listing returns it. */
  static std::vector<OrderSnapshot> history_rows(const std::vector<std::string>& rows, const Date& date, bool demo) {
    std::vector<OrderSnapshot> orders;
    std::vector<KiwoomClient::HistoryLink> links;
    for (const auto& row : rows) {
      const auto object = json::parse(row).as_object();
      orders.push_back(KiwoomClient::parse_history_row(object, date, demo));
      links.push_back(KiwoomClient::history_link(object, demo));
    }
    KiwoomClient::close_cancelled_originals(orders, links);
    return orders;
  }

  static void holdings_page(HoldingsSnapshot& snapshot, bool& totals_seen, const json::object& p) {
    KiwoomClient::append_holdings_page(snapshot, totals_seen, p);
  }

  /** @brief Drives the real basis decision the holdings path uses. */
  static SellableBasis holdings_sellable_basis(kiwoom::KiwoomSellableScope scope) {
    return KiwoomClient::holdings_sellable_basis(scope);
  }

  static std::optional<BrokerError> validate_order(
    const OrderRequest& order, std::string& code, KiwoomPositionScope scope = KiwoomPositionScope::UNSPECIFIED
  ) {
    return KiwoomClient::validate_order(scope, order, code);
  }

  static std::optional<BrokerError> validate_amendment(
    const KiwoomAmendment& amendment, bool cancel, KiwoomPositionScope scope = KiwoomPositionScope::UNSPECIFIED
  ) {
    return KiwoomClient::validate_amendment(scope, amendment, cancel);
  }

  /** Drives the real paging decision the three account listings share. */
  static int page_step(std::string& key, int& pages, bool grew, std::optional<std::string> next_key) {
    return static_cast<int>(KiwoomClient::advance_page(key, pages, grew, std::move(next_key)));
  }

  static BrokerError incomplete(std::string_view what, int pages) {
    return KiwoomClient::incomplete_listing(what, pages);
  }

  static constexpr int kFinish = static_cast<int>(KiwoomClient::PageStep::FINISH);
  static constexpr int kContinue = static_cast<int>(KiwoomClient::PageStep::CONTINUE);
  static constexpr int kIncomplete = static_cast<int>(KiwoomClient::PageStep::INCOMPLETE);

  static std::optional<std::string> continuation(const network::HttpResponse& response) {
    return KiwoomClient::continuation_key(response);
  }

  /** Builds a placement request through the same function the submission path uses. */
  static network::HttpRequest place_request(
    const KiwoomClient& client, const OrderRequest& order, std::string_view division
  ) {
    return KiwoomClient::place_order_request(client, order, division);
  }

  /** Builds an amendment request through the same function the submission path uses. */
  static network::HttpRequest amend_request(const KiwoomClient& client, const KiwoomAmendment& amendment, bool cancel) {
    return KiwoomClient::amend_order_request(client, amendment, cancel);
  }

  static std::string market_body(const KiwoomClient& client, const InstrumentId& instrument) {
    return client.symbol_body(instrument);
  }

  static std::string holdings_body(const KiwoomClient& client) {
    return client.holdings_body();
  }

  static std::optional<BrokerError> holdings_venue(const KiwoomClient& client) {
    return client.validate_holdings_venue();
  }

  /**
   * Runs one step of the real bar walk: accumulate a page, record its continuation, decide, finish.
   *
   * Neither function needed a seam to be reachable: `advance_bars` records the continuation and
   * decides, `compose_bars` produces the series, and the walk is the two of them plus a request.
   *
   * `pages` is a list of (bars this page added, continuation key the response carried). The walk
   * stops when `advance_bars` says so, and `compose_bars` produces the series -- both the functions
   * the asynchronous walk itself calls. Only the HTTP round trip is left out.
   */
  static Result<BarSeries> walk(BarQuery query, const std::vector<std::pair<int, std::optional<std::string>>>& pages) {
    KiwoomClient::BarOperation operation(std::move(query), KiwoomClient::BarsHandler());
    for (const auto& page : pages) {
      const std::size_t before = operation.descending_.size();
      for (int index = 0; index < page.first; ++index) {
        Bar bar;
        // One bar per day, descending, as Kiwoom sends them.
        bar.timestamp_ = std::chrono::system_clock::from_time_t(
          1774483200 - 86400 * static_cast<std::int64_t>(operation.descending_.size())
        );
        bar.close_ = Decimal64(70000, 0);
        operation.descending_.push_back(bar);
      }
      const auto step = KiwoomClient::advance_bars(operation, page.second, before);
      if (step == KiwoomClient::PageStep::INCOMPLETE) {
        return Result<BarSeries>(KiwoomClient::incomplete_listing("bars", operation.pages_));
      }
      if (step == KiwoomClient::PageStep::FINISH) {
        break;
      }
    }
    return Result<BarSeries>(KiwoomClient::compose_bars(operation));
  }

  static void forget_refused_token(KiwoomClient& client, const std::string& authorization) {
    client.forget_refused_token(authorization);
  }
};

} // namespace algotradelib::kiwoom

namespace {

/** Returns the instrument used throughout these tests. */
InstrumentId samsung() {
  return InstrumentId{Country::KR, Venue::COMBINED, "005930"};
}

/** Wraps a JSON body as a successful HTTP response. */
network::HttpResponse ok_body(std::string body) {
  network::HttpResponse response{http::status::ok, 11};
  response.body() = std::move(body);
  return response;
}

/** Parses a request body so a field can be asserted without matching serialization. */
json::object body_of(const network::HttpRequest& request) {
  return json::parse(request.body_).as_object();
}

/** Builds a client against a throwaway loop; none of these tests performs I/O. */
struct ClientFixture {
  net::io_context ioc_;
  ssl::context tls_{ssl::context::tls_client};
  std::shared_ptr<kiwoom::KiwoomClient> client_;

  explicit ClientFixture(kiwoom::KiwoomConfig config = {})
  : client_(std::make_shared<kiwoom::KiwoomClient>(ioc_.get_executor(), tls_, std::move(config))) {}
};

} // namespace

TEST_CASE("a token response is read under the field its own broker names", "[core][oauth]") {
  // Kiwoom's au10001 response example, verbatim apart from the truncated token.
  kiwoom::KiwoomRest kiwoom_token;
  kiwoom_token.from_json(
    json::parse(
      R"({"expires_dt":"20991107083713","token_type":"bearer","token":"WQJCwyqInphKnR3bSRtB9NE1lv","return_code":0})"
    )
      .as_object()
  );
  CHECK(kiwoom_token.access_token_ == "WQJCwyqInphKnR3bSRtB9NE1lv");
  CHECK(kiwoom_token.token_type_ == "bearer");
  CHECK(kiwoom_token.valid());

  tossinvest::TossRest toss_token;
  CHECK_THROWS(toss_token.from_json(json::parse(R"({"token":"x","expires_in":86400})").as_object()));

  toss_token.from_json(json::parse(R"({"access_token":"x","expires_in":86400})").as_object());
  CHECK(toss_token.access_token_ == "x");
  CHECK(toss_token.valid());

  kis::KisRest kis_token;
  kis_token.from_json(
    json::parse(R"({"access_token":"y","expires_in":86400,"access_token_token_expired":"2099-08-30 08:10:10"})")
      .as_object()
  );
  CHECK(kis_token.access_token_ == "y");
  CHECK(kis_token.valid());
}

TEST_CASE("a token whose lifetime nobody stated is refused, not given one", "[core][oauth]") {
  tossinvest::TossRest silent;
  CHECK_THROWS(silent.from_json(json::parse(R"({"access_token":"x"})").as_object()));
  CHECK_FALSE(silent.valid());

  tossinvest::TossRest malformed;
  CHECK_THROWS(malformed.from_json(json::parse(R"({"access_token":"x","expires_in":"soon"})").as_object()));
  CHECK_FALSE(malformed.valid());

  kiwoom::KiwoomRest bad_date;
  CHECK_THROWS(bad_date.from_json(json::parse(R"({"token":"x","expires_dt":"2099-11-07"})").as_object()));
  CHECK_FALSE(bad_date.valid());
}

TEST_CASE("every requestable shape maps to the code Kiwoom publishes", "[kiwoom][orders]") {
  for (const auto& row : kiwoom::kOrderShapes) {
    std::string code;
    const auto refusal = kiwoom::order_division(row.type_, row.time_in_force_, row.session_, code);
    if (row.requestable_) {
      INFO("row " << row.name_);
      REQUIRE_FALSE(refusal);
      CHECK(code == row.code_);
    } else {
      INFO("read-only row " << row.name_);
      REQUIRE(refusal);
      CHECK(refusal->category_ == ErrorCategory::INVALID_ARGUMENT);
      CHECK_FALSE(refusal->reached_broker_);
      CHECK(refusal->broker_code_ == "unsupported_order");
    }
  }
}

TEST_CASE("a working-order row flagged sor_yn Y reads as SOR whatever stex_tp says", "[kiwoom][orders][sor]") {
  // ka10075 documents stex_tp and sor_yn separately: a SOR order may be listed under the book it rests on.
  CHECK(kiwoom::listed_venue("1", "Y") == Venue::COMBINED);
  CHECK(kiwoom::listed_venue("2", "Y") == Venue::COMBINED);
  CHECK(kiwoom::listed_venue("1", "N") == Venue::KRX);
  CHECK(kiwoom::listed_venue("2", "") == Venue::NXT);
  CHECK(kiwoom::listed_venue("0", "N") == Venue::COMBINED);
  // An unreadable flag: stex_tp answers.
  CHECK(kiwoom::listed_venue("1", "y") == Venue::KRX);
  CHECK(kiwoom::listed_venue("", "") == Venue::UNSPECIFIED);

  auto row =
    json::parse(
      R"({"ord_no":"0000071","stk_cd":"005930","ord_stt":"접수","stk_nm":"삼성전자",
        "ord_qty":"1","ord_pric":"70000","oso_qty":"1","orig_ord_no":"0000000",
        "io_tp_nm":"+매수","trde_tp":"보통","tm":"154113","cntr_qty":"0",
        "stex_tp":"1","stex_tp_txt":"KRX","sor_yn":"Y"})"
    )
      .as_object();
  const auto sor = kiwoom::KiwoomClientTestAccess::open_order(row);
  CHECK(sor.order_.venue_ == Venue::COMBINED);

  row["sor_yn"] = "N";
  CHECK(kiwoom::KiwoomClientTestAccess::open_order(row).order_.venue_ == Venue::KRX);
  row.erase("sor_yn");
  CHECK(kiwoom::KiwoomClientTestAccess::open_order(row).order_.venue_ == Venue::KRX);

  // A runner bound with Venue::COMBINED journals COMBINED.
  runner::OpenInstruction instruction;
  instruction.entry_.venue_ = Venue::COMBINED;
  CHECK(runner::route_evidence(instruction, sor.order_) == runner::RouteEvidence::CONFIRMS);
  row["sor_yn"] = "N";
  CHECK(
    runner::route_evidence(instruction, kiwoom::KiwoomClientTestAccess::open_order(row).order_) ==
    runner::RouteEvidence::CONTRADICTS
  );
}

TEST_CASE("a combination Kiwoom has no code for is refused before any I/O", "[kiwoom][orders]") {
  std::string code;
  // Kiwoom publishes no market order in the closing auction.
  const auto refusal = kiwoom::order_division(OrderType::MARKET, TimeInForce::DAY, OrderSession::CLOSING_AUCTION, code);
  REQUIRE(refusal);
  CHECK(refusal->category_ == ErrorCategory::INVALID_ARGUMENT);
  CHECK_FALSE(refusal->reached_broker_);
  CHECK(code.empty());
}

TEST_CASE("every documented return_code lands in the right category", "[kiwoom][errors]") {
  // The whole of the specification's errorCodeList.
  struct Row {
    const char* code_;
    ErrorCategory category_;
  };
  static constexpr Row kCodes[] = {
    {"1501", ErrorCategory::INVALID_ARGUMENT},
    {"1504", ErrorCategory::INVALID_ARGUMENT},
    {"1505", ErrorCategory::INVALID_ARGUMENT},
    {"1511", ErrorCategory::INVALID_ARGUMENT},
    {"1512", ErrorCategory::AUTHENTICATION},
    {"1513", ErrorCategory::AUTHENTICATION},
    {"1514", ErrorCategory::AUTHENTICATION},
    {"1515", ErrorCategory::AUTHENTICATION},
    {"1516", ErrorCategory::AUTHENTICATION},
    {"1517", ErrorCategory::INVALID_ARGUMENT},
    {"1687", ErrorCategory::RATE_LIMIT},
    {"1700", ErrorCategory::RATE_LIMIT},
    {"1701", ErrorCategory::RATE_LIMIT},
    {"1702", ErrorCategory::RATE_LIMIT},
    {"1901", ErrorCategory::INVALID_ARGUMENT},
    {"1902", ErrorCategory::INVALID_ARGUMENT},
    {"1903", ErrorCategory::INVALID_ARGUMENT},
    {"1999", ErrorCategory::PROTOCOL},
    {"8001", ErrorCategory::AUTHENTICATION},
    {"8002", ErrorCategory::AUTHENTICATION},
    {"8003", ErrorCategory::AUTHENTICATION},
    {"8005", ErrorCategory::AUTHENTICATION},
    {"8006", ErrorCategory::AUTHENTICATION},
    {"8009", ErrorCategory::AUTHENTICATION},
    {"8010", ErrorCategory::AUTHENTICATION},
    {"8011", ErrorCategory::AUTHENTICATION},
    {"8012", ErrorCategory::AUTHENTICATION},
    {"8015", ErrorCategory::AUTHENTICATION},
    {"8016", ErrorCategory::AUTHENTICATION},
    {"8020", ErrorCategory::AUTHENTICATION},
    {"8030", ErrorCategory::AUTHENTICATION},
    {"8031", ErrorCategory::AUTHENTICATION},
    {"8040", ErrorCategory::AUTHENTICATION},
    {"8050", ErrorCategory::AUTHENTICATION},
    {"8103", ErrorCategory::AUTHENTICATION},
    {"8104", ErrorCategory::INVALID_ARGUMENT},
    {"8200", ErrorCategory::INVALID_ARGUMENT},
  };
  static_assert(sizeof(kCodes) / sizeof(kCodes[0]) == 37, "errorCodeList has 37 entries");

  for (const auto& row : kCodes) {
    INFO("return_code " << row.code_);
    CHECK(kiwoom::kiwoom_error_category(row.code_) == row.category_);
  }
  // An undocumented code.
  CHECK(kiwoom::kiwoom_error_category("9999") == ErrorCategory::PROTOCOL);
}

TEST_CASE("a market-data sign is a direction, not a minus", "[kiwoom][parsing]") {
  // `-91200` is a price of 91,200 won that fell.
  auto quote = kiwoom::KiwoomClientTestAccess::quote(
    samsung(),
    ok_body(
      R"({"return_code":0,"cur_prc":"-91200","trde_qty":"8735","date":"20260325","tm":"093000",
          "sel_1bid":"+91300","sel_1bid_req":"120","buy_1bid":"-91200","buy_1bid_req":"340"})"
    )
  );
  REQUIRE(quote);
  CHECK(quote.value().last_price_ == Decimal64(91200, 0));
  CHECK(quote.value().volume_ == Decimal64(8735, 0));
  REQUIRE(quote.value().top_of_book_);
  CHECK(quote.value().top_of_book_->ask_price_ == Decimal64(91300, 0));
  CHECK(quote.value().top_of_book_->bid_price_ == Decimal64(91200, 0));
  REQUIRE(quote.value().exchange_time_);
}

TEST_CASE("the market-data tape is one setting for every verb", "[kiwoom][requests]") {
  kiwoom::KiwoomConfig consolidated;
  ClientFixture combined(consolidated);
  CHECK(
    json::parse(kiwoom::KiwoomClientTestAccess::market_body(*combined.client_, samsung()))
      .as_object()
      .at("stk_cd")
      .as_string() == "005930_AL"
  );

  kiwoom::KiwoomConfig nxt;
  nxt.market_tape_ = kiwoom::MarketTape::NXT;
  ClientFixture next(nxt);
  CHECK(
    json::parse(kiwoom::KiwoomClientTestAccess::market_body(*next.client_, samsung()))
      .as_object()
      .at("stk_cd")
      .as_string() == "005930_NX"
  );

  kiwoom::KiwoomConfig krx;
  krx.market_tape_ = kiwoom::MarketTape::KRX;
  ClientFixture korea(krx);
  CHECK(
    json::parse(kiwoom::KiwoomClientTestAccess::market_body(*korea.client_, samsung()))
      .as_object()
      .at("stk_cd")
      .as_string() == "005930"
  );

  // An order carries the bare symbol whatever the tape.
  OrderRequest order;
  order.instrument_ = samsung();
  order.type_ = OrderType::MARKET;
  order.venue_ = Venue::NXT;
  order.quantity_ = Decimal64(1, 0);
  const auto request = kiwoom::KiwoomClientTestAccess::place_request(*next.client_, order, "3");
  CHECK(body_of(request).at("stk_cd").as_string() == "005930");
}

TEST_CASE("a continuation is followed only when the broker offers one", "[kiwoom][requests]") {
  network::HttpResponse more{http::status::ok, 11};
  more.set("cont-yn", "Y");
  more.set("next-key", "page-2");
  const auto offered = kiwoom::KiwoomClientTestAccess::continuation(more);
  REQUIRE(offered);
  CHECK(*offered == "page-2");

  network::HttpResponse last{http::status::ok, 11};
  last.set("cont-yn", "N");
  last.set("next-key", "page-2");
  CHECK_FALSE(kiwoom::KiwoomClientTestAccess::continuation(last));

  network::HttpResponse silent{http::status::ok, 11};
  CHECK_FALSE(kiwoom::KiwoomClientTestAccess::continuation(silent));

  network::HttpResponse keyless{http::status::ok, 11};
  keyless.set("cont-yn", "Y");
  const auto unusable = kiwoom::KiwoomClientTestAccess::continuation(keyless);
  REQUIRE(unusable);
  CHECK(unusable->empty());

  network::HttpResponse blank{http::status::ok, 11};
  blank.set("cont-yn", "Y");
  blank.set("next-key", "");
  const auto empty_key = kiwoom::KiwoomClientTestAccess::continuation(blank);
  REQUIRE(empty_key);
  CHECK(empty_key->empty());
}

TEST_CASE("an order naming no venue is refused rather than routed", "[kiwoom][orders]") {
  OrderRequest order;
  order.instrument_ = samsung();
  order.type_ = OrderType::MARKET;
  order.quantity_ = Decimal64(1, 0);
  order.venue_ = Venue::UNSPECIFIED;

  std::string code;
  const auto refusal = kiwoom::KiwoomClientTestAccess::validate_order(order, code);
  REQUIRE(refusal);
  CHECK(refusal->broker_code_ == "venue_required");
  CHECK_FALSE(refusal->reached_broker_);
  CHECK(kiwoom::kiwoom_effective_route(Venue::UNSPECIFIED) == Venue::UNSPECIFIED);
}

TEST_CASE("a Kiwoom runner's order passes the venue check once its binding states a route", "[kiwoom][orders][route]") {
  // The holdings scope is left unasserted: its refusal comes after the venue's, so it shows the venue passed.
  ssl::context tls(ssl::context::tls_client);
  kiwoom::KiwoomConfig config;
  config.holdings_venue_ = Venue::KRX;
  using Session = BlockingSession<kiwoom::KiwoomBlockingClient>;
  Session session(std::make_shared<kiwoom::KiwoomBlockingClient>(tls, config), kiwoom::KiwoomAccount{});

  strategy::PlannedOrder order;
  order.instrument_ = samsung();
  order.side_ = OrderSide::BUY;
  order.type_ = OrderType::LIMIT;
  order.quantity_ = Decimal64(1, 0);
  order.price_ = Decimal64(70000, 0);
  REQUIRE(order.venue_ == Venue::UNSPECIFIED);

  live::SessionExecutor<Session> unrouted(session);
  CHECK(unrouted.place(order) == runner::SendOutcome::REFUSED_LOCALLY);
  REQUIRE(unrouted.last_error());
  CHECK(unrouted.last_error()->broker_code_ == "venue_required");
  CHECK_FALSE(unrouted.last_error()->reached_broker_);
  CHECK(unrouted.last_error()->message_.find("default route") != std::string::npos);

  live::SessionExecutor<Session> routed(session, Venue::KRX);
  CHECK(routed.place(order) == runner::SendOutcome::REFUSED_LOCALLY);
  REQUIRE(routed.last_error());
  CHECK(routed.last_error()->broker_code_ == "holdings_scope_unestablished");
  CHECK(routed.effective_route(Venue::UNSPECIFIED) == Venue::KRX);

  ClientFixture fixture;
  OrderRequest request;
  request.instrument_ = order.instrument_;
  request.side_ = order.side_;
  request.type_ = order.type_;
  request.quantity_ = order.quantity_;
  request.price_ = order.price_;
  request.venue_ = routed.requested_route(order.venue_);
  const auto body = body_of(kiwoom::KiwoomClientTestAccess::place_request(*fixture.client_, request, "0"));
  CHECK(body.at("dmst_stex_tp").as_string() == "KRX");
}

TEST_CASE("an instrument naming a routing venue is refused", "[kiwoom][orders]") {
  OrderRequest order;
  order.instrument_ = InstrumentId{Country::KR, Venue::NXT, "005930"};
  order.type_ = OrderType::MARKET;
  order.venue_ = Venue::NXT;
  order.quantity_ = Decimal64(1, 0);

  std::string code;
  const auto refusal = kiwoom::KiwoomClientTestAccess::validate_order(order, code);
  REQUIRE(refusal);
  CHECK(refusal->broker_code_ == "invalid_instrument");
}

TEST_CASE("a priced basis needs its price and an unpriced one refuses it", "[kiwoom][orders]") {
  OrderRequest order;
  order.instrument_ = samsung();
  order.venue_ = Venue::KRX;
  order.quantity_ = Decimal64(1, 0);
  std::string code;

  // 조건부지정가 is a limit instruction until the close, so it carries a caller price.
  order.type_ = OrderType::CONDITIONAL_LIMIT;
  auto refusal = kiwoom::KiwoomClientTestAccess::validate_order(order, code);
  REQUIRE(refusal);
  CHECK(refusal->broker_code_ == "invalid_price");

  order.price_ = Decimal64(70000, 0);
  // The holdings refusal comes last, so it shows the shape is valid.
  const auto remaining = kiwoom::KiwoomClientTestAccess::validate_order(order, code);
  REQUIRE(remaining);
  CHECK(remaining->broker_code_ == "holdings_scope_unestablished");
  CHECK(code == "5");

  // A best-limit order is priced by the book.
  order.type_ = OrderType::BEST_LIMIT;
  refusal = kiwoom::KiwoomClientTestAccess::validate_order(order, code);
  REQUIRE(refusal);
  CHECK(refusal->broker_code_ == "invalid_price");
}

TEST_CASE("a history query wider than a day is refused", "[kiwoom][history]") {
  using Traits = BrokerTraits<kiwoom::KiwoomClient>;
  OrderHistoryQuery query;
  query.from_ = Date{2026, 3, 23};
  query.to_ = Date{2026, 3, 25};
  auto converted = Traits::to_history_query(kiwoom::KiwoomAccount{}, query);
  REQUIRE_FALSE(converted);
  CHECK(converted.error().broker_code_ == "single_date_only");
  CHECK_FALSE(converted.error().reached_broker_);

  query.to_ = query.from_;
  query.symbol_ = "005930";
  converted = Traits::to_history_query(kiwoom::KiwoomAccount{}, query);
  REQUIRE(converted);
  CHECK(converted.value().symbol_ == "005930");
  CHECK(converted.value().date_.day_ == 23);

  query.to_.reset();
  query.limit_ = 10;
  converted = Traits::to_history_query(kiwoom::KiwoomAccount{}, query);
  REQUIRE_FALSE(converted);
  CHECK(converted.error().broker_code_ == "limit_unsupported");

  OrderHistoryQuery undated;
  converted = Traits::to_history_query(kiwoom::KiwoomAccount{}, undated);
  REQUIRE_FALSE(converted);
  CHECK(converted.error().broker_code_ == "date_required");
}

TEST_CASE("a holdings venue must be stated, and COMBINED cannot be", "[kiwoom][holdings]") {
  kiwoom::KiwoomConfig unstated;
  CHECK(unstated.holdings_venue_ == Venue::UNSPECIFIED);
  ClientFixture silent(unstated);
  auto refusal = kiwoom::KiwoomClientTestAccess::holdings_venue(*silent.client_);
  REQUIRE(refusal);
  CHECK(refusal->broker_code_ == "holdings_venue_required");
  CHECK_FALSE(refusal->reached_broker_);

  kiwoom::KiwoomConfig combined;
  combined.holdings_venue_ = Venue::COMBINED;
  ClientFixture wrong(combined);
  refusal = kiwoom::KiwoomClientTestAccess::holdings_venue(*wrong.client_);
  REQUIRE(refusal);
  CHECK(refusal->broker_code_ == "holdings_venue_required");

  kiwoom::KiwoomConfig krx;
  krx.holdings_venue_ = Venue::KRX;
  ClientFixture right(krx);
  CHECK_FALSE(kiwoom::KiwoomClientTestAccess::holdings_venue(*right.client_));
  const auto body = json::parse(kiwoom::KiwoomClientTestAccess::holdings_body(*right.client_)).as_object();
  CHECK(body.at("dmst_stex_tp").as_string() == "KRX");
  CHECK(body.at("qry_tp").as_string() == "1");
}

TEST_CASE("a holdings listing that comes back split is refused", "[kiwoom][holdings]") {
  // The specification's own example of a summed request (`qry_tp` 1): two A005930 rows.
  HoldingsSnapshot snapshot;
  bool totals_seen = false;
  CHECK_THROWS(
    kiwoom::KiwoomClientTestAccess::holdings_page(
      snapshot, totals_seen,
      json::parse(
        R"({"tot_pur_amt":"000000017598258","tot_evlt_amt":"000000025789890",
          "tot_evlt_pl":"000000008138825",
          "acnt_evlt_remn_indv_tot":[
            {"stk_cd":"A005930","stk_nm":"삼성전자","rmnd_qty":"000000000000003",
             "trde_able_qty":"000000000000003","pur_pric":"000000000124500",
             "cur_prc":"000000059000","evltv_prft":"-00000000196888","prft_rt":"-52.71",
             "pur_amt":"000000000373500","evlt_amt":"000000000177000"},
            {"stk_cd":"A005930","stk_nm":"삼성전자","rmnd_qty":"000000000000008",
             "trde_able_qty":"000000000000008","pur_pric":"000000000209178",
             "cur_prc":"000000085000","evltv_prft":"-00000000995004","prft_rt":"-59.46",
             "pur_amt":"000000001673430","evlt_amt":"000000000680000"}]})"
      )
        .as_object()
    )
  );

  HoldingsSnapshot two;
  bool seen = false;
  CHECK_NOTHROW(
    kiwoom::KiwoomClientTestAccess::holdings_page(
      two, seen,
      json::parse(
        R"({"tot_pur_amt":"0","tot_evlt_amt":"0","tot_evlt_pl":"0",
          "acnt_evlt_remn_indv_tot":[
            {"stk_cd":"A005930","rmnd_qty":"3","trde_able_qty":"3","pur_pric":"124500",
             "cur_prc":"59000","pur_amt":"373500","evlt_amt":"177000","evltv_prft":"-196888"},
            {"stk_cd":"A000660","rmnd_qty":"8","trde_able_qty":"8","pur_pric":"209178",
             "cur_prc":"85000","pur_amt":"1673430","evlt_amt":"680000","evltv_prft":"-995004"}]})"
      )
        .as_object()
    )
  );
  CHECK(two.positions_.size() == 2);
}

TEST_CASE("the book reads ten levels from Kiwoom's irregular field names", "[kiwoom][depth]") {
  auto depth = kiwoom::KiwoomClientTestAccess::depth(
    samsung(),
    ok_body(
      R"({"return_code":0,"bid_req_base_tm":"162000",
          "sel_fpr_bid":"+91300","sel_fpr_req":"120",
          "sel_2th_pre_bid":"+91400","sel_2th_pre_req":"200",
          "buy_fpr_bid":"-91200","buy_fpr_req":"340",
          "buy_2th_pre_bid":"-91100","buy_2th_pre_req":"410",
          "buy_3th_pre_bid":"0","buy_3th_pre_req":"0"})"
    )
  );
  REQUIRE(depth);
  const auto& book = depth.value();
  REQUIRE(book.asks_.size() == 2);
  REQUIRE(book.bids_.size() == 2);
  CHECK(book.asks_.front().price_ == Decimal64(91300, 0));
  CHECK(book.bids_.front().price_ == Decimal64(91200, 0));
  CHECK(book.bids_.front().quantity_ == Decimal64(340, 0));
  // An empty level is not a level at zero.
  CHECK(book.bids_.size() == 2);
}

TEST_CASE("price bounds come off the quote response", "[kiwoom][market-data]") {
  auto limits = kiwoom::KiwoomClientTestAccess::price_limits(
    ok_body(R"({"return_code":0,"upl_pric":"+118500","lst_pric":"-63900","date":"20260325","tm":"093000"})")
  );
  REQUIRE(limits);
  CHECK(limits.value().upper_ == Decimal64(118500, 0));
  CHECK(limits.value().lower_ == Decimal64(63900, 0));

  auto blank =
    kiwoom::KiwoomClientTestAccess::price_limits(ok_body(R"({"return_code":0,"upl_pric":"","lst_pric":"0"})"));
  REQUIRE(blank);
  CHECK_FALSE(blank.value().upper_);
  CHECK_FALSE(blank.value().lower_);
}

TEST_CASE("recent executions stop at the count asked for", "[kiwoom][market-data]") {
  auto prints = kiwoom::KiwoomClientTestAccess::trades(
    ok_body(
      R"({"return_code":0,"cntr_infr":[
           {"tm":"130429","cur_prc":"+53500","cntr_trde_qty":"1010"},
           {"tm":"130153","cur_prc":"+68900","cntr_trde_qty":"456"},
           {"tm":"125947","cur_prc":"+55000","cntr_trde_qty":"1000"}]})"
    ),
    2
  );
  REQUIRE(prints);
  REQUIRE(prints.value().size() == 2);
  CHECK(prints.value().front().price_ == Decimal64(53500, 0));
  CHECK(prints.value().front().quantity_ == Decimal64(1010, 0));
  REQUIRE(prints.value().front().exchange_time_);
}

TEST_CASE("Kiwoom reads a listing date as stated, not stated, or unreadable", "[kiwoom][reference]") {
  const auto parse = [](std::string_view reg_day) {
    return kiwoom::KiwoomClientTestAccess::instrument(
      samsung(),
      ok_body(
        std::string(R"({"return_code":0,"code":"005930","name":"x","marketCode":"0",)") +
        R"("auditInfo":"정상","listCount":"0000000026034239")" +
        (reg_day.empty() ? std::string() : std::string(R"(,"regDay":)") + std::string(reg_day)) + "}"
      )
    );
  };
  using State = StatedDate::State;

  const auto read = parse(R"("20090803")");
  REQUIRE(read);
  CHECK(read.value().listed_on_ == StatedDate::stated(Date{2009, 8, 3}));

  for (const auto* blank : {"", R"("")", "null"}) {
    const auto result = parse(blank);
    REQUIRE(result);
    CHECK(result.value().listed_on_.state() == State::NOT_STATED);
  }

  // A zero date is damage here: nothing in Kiwoom's specification uses one as a blank.
  for (const auto* damaged : {R"("00000000")", R"("2009083x")", R"("20091332")", "20090803"}) {
    const auto result = parse(damaged);
    REQUIRE(result);
    CHECK(result.value().listed_on_.state() == State::UNREADABLE);
    CHECK(result.value().currency_ == Currency::krw());
  }
  // Kiwoom publishes no delisting date at all.
  CHECK(read.value().delisted_on_.state() == State::NOT_STATED);
}

TEST_CASE("reference data normalizes Kiwoom's market code", "[kiwoom][reference]") {
  auto listed = kiwoom::KiwoomClientTestAccess::instrument(
    samsung(),
    ok_body(
      R"({"return_code":0,"code":"005930","name":"삼성전자","listCount":"0000000026034239",
          "auditInfo":"정상","regDay":"20090803","marketCode":"0","marketName":"거래소"})"
    )
  );
  REQUIRE(listed);
  CHECK(listed.value().name_ == "삼성전자");
  CHECK(listed.value().segment_.known_ == MarketSegment::Known::KOSPI);
  CHECK(listed.value().status_ == InstrumentStatus::ACTIVE);
  CHECK(listed.value().shares_outstanding_ == Decimal64(26034239, 0));
  CHECK(listed.value().listed_on_ == StatedDate::stated(Date{2009, 8, 3}));

  auto kosdaq = kiwoom::KiwoomClientTestAccess::instrument(
    samsung(), ok_body(R"({"return_code":0,"name":"x","marketCode":"10","auditInfo":"관리종목"})")
  );
  REQUIRE(kosdaq);
  CHECK(kosdaq.value().segment_.known_ == MarketSegment::Known::KOSDAQ);
  // Supervision is not delisting.
  CHECK(kosdaq.value().status_ == InstrumentStatus::ACTIVE);

  auto etn = kiwoom::KiwoomClientTestAccess::instrument(
    samsung(), ok_body(R"({"return_code":0,"name":"x","marketCode":"60","auditInfo":"정상"})")
  );
  REQUIRE(etn);
  CHECK(etn.value().segment_.known_ == MarketSegment::Known::UNKNOWN);
  CHECK(etn.value().segment_.other_.str() == "60");
}

TEST_CASE("a Kiwoom HTTP error keeps the return_code from its whole body", "[kiwoom][errors]") {
  const auto failed = [](http::status status, std::string body) {
    network::HttpResponse response{status, 11};
    response.body() = std::move(body);
    return kiwoom::KiwoomClientTestAccess::quote(samsung(), response);
  };

  // A number or a string, as Kiwoom writes either.
  const auto numeric = failed(http::status::internal_server_error, R"({"return_code":1700,"return_msg":"m"})");
  REQUIRE_FALSE(numeric);
  CHECK(numeric.error().broker_code_ == "1700");
  CHECK(numeric.error().category_ == ErrorCategory::HTTP);
  CHECK(numeric.error().http_status_ == 500);
  const auto text = failed(http::status::too_many_requests, R"({"return_code":"1700","return_msg":"m"})");
  REQUIRE_FALSE(text);
  CHECK(text.error().broker_code_ == "1700");
  CHECK(text.error().category_ == ErrorCategory::RATE_LIMIT);

  // The code is past the excerpt the message keeps.
  const std::string long_message(900, 'x');
  const auto late = failed(http::status::bad_gateway, R"({"return_msg":")" + long_message + R"(","return_code":8005})");
  REQUIRE_FALSE(late);
  CHECK(late.error().broker_code_ == "8005");
  CHECK(late.error().message_.find("8005") == std::string::npos);

  for (const char* body : {"<html>bad gateway</html>", R"({"return_msg":"m"})", R"({"return_code":[1]})", R"([1])"}) {
    CAPTURE(body);
    const auto none = failed(http::status::bad_gateway, body);
    REQUIRE_FALSE(none);
    CHECK(none.error().broker_code_.empty());
    CHECK(none.error().category_ == ErrorCategory::HTTP);
  }
}

TEST_CASE("every auditInfo phrase Kiwoom publishes reads as listed", "[kiwoom][reference]") {
  const auto status = [](const std::string& audit) {
    auto result = kiwoom::KiwoomClientTestAccess::instrument(
      samsung(), ok_body(R"({"return_code":0,"name":"x","marketCode":"0","auditInfo":")" + audit + "\"}")
    );
    REQUIRE(result);
    return result.value().status_;
  };
  for (const char* audit : {"정상", "관리종목", "거래정지", "단기과열", "투자주의", "투자경고", "투자주의환기종목"}) {
    CAPTURE(audit);
    CHECK(status(audit) == InstrumentStatus::ACTIVE);
  }
  // Phrases Kiwoom does not publish.
  for (const char* audit : {"상장폐지", "", "정상 "}) {
    CAPTURE(audit);
    CHECK(status(audit) == InstrumentStatus::UNKNOWN);
  }
}

TEST_CASE("buying power is the credit-free figure, not the orderable one", "[kiwoom][account]") {
  // Kiwoom's own kt00001 example: 3,915,500 of 대용금 is collateral, not cash.
  auto deposit = kiwoom::KiwoomClientTestAccess::deposit(ok_body(
    R"({"return_code":0,"entr":"000000000017534","repl_amt":"000000003915500",
          "pymn_alow_amt":"000000000085341","ord_alow_amt":"000000000085341",
          "100stk_ord_alow_amt":"000000000012550","d2_entra":"000000000012550"})"
  ));
  REQUIRE(deposit);
  CHECK(deposit.value().spendable_ == Decimal64(12550, 0));
  CHECK(deposit.value().orderable_ == Decimal64(85341, 0));
  CHECK(deposit.value().substitute_amount_ == Decimal64(3915500, 0));
  CHECK(deposit.value().spendable_ == deposit.value().settled_deposit_);
}

TEST_CASE("Kiwoom publishes an affordable quantity per margin tier", "[kiwoom][account]") {
  STATIC_REQUIRE(BrokerCaps<kiwoom::KiwoomClient>::has_buying_power_quantity);
  auto orderable = kiwoom::KiwoomClientTestAccess::orderable(ok_body(
    R"({"return_code":0,"profa_20ord_alow_amt":"000000012550","profa_20ord_alowq":"0000000012",
          "profa_30ord_alow_amt":"000000012550","profa_30ord_alowq":"0000000008",
          "profa_40ord_alow_amt":"000000012550","profa_40ord_alowq":"0000000006",
          "profa_50ord_alow_amt":"000000012550","profa_50ord_alowq":"0000000005",
          "profa_60ord_alow_amt":"000000012550","profa_60ord_alowq":"0000000004",
          "profa_rdex_60ord_alow_amt":"000000012550","profa_rdex_60ord_alowq":"0000000004",
          "profa_100ord_alow_amt":"000000012550","profa_100ord_alowq":"0000000002",
          "ord_alowa":"000000085341","wthd_alowa":"000000085341","d2entra":"000000012550",
          "profa_rdex_aplc_tp":"0"})"
  ));
  REQUIRE(orderable);
  REQUIRE(orderable.value().tiers_.size() == 7);
  CHECK(orderable.value().tiers_.front().margin_percent_ == 20);
  CHECK(orderable.value().tiers_.front().quantity_ == Decimal64(12, 0));
  CHECK(orderable.value().tiers_.back().reduced_);
  CHECK(orderable.value().tiers_.back().margin_percent_ == 60);
  CHECK_FALSE(orderable.value().margin_reduction_applies_);
  CHECK(orderable.value().orderable_cash_ == Decimal64(85341, 0));
}

TEST_CASE("the account listing names the one account the credential drives", "[kiwoom][account]") {
  auto accounts = kiwoom::KiwoomClientTestAccess::accounts(ok_body(R"({"acctNo":"0123456789","return_code":0})"));
  REQUIRE(accounts);
  REQUIRE(accounts.value().size() == 1);
  CHECK(accounts.value().front().account_number_ == "0123456789");

  // Kiwoom publishes no account type.
  using Traits = BrokerTraits<kiwoom::KiwoomClient>;
  CHECK(Traits::display_of(accounts.value().front()) == "0123456789");
  CHECK(Traits::type_of(accounts.value().front()).empty());
}

TEST_CASE("an order acknowledgement carries the symbol from the request", "[kiwoom][orders]") {
  // Kiwoom's order response has no stk_cd.
  auto placed = kiwoom::KiwoomClientTestAccess::order_ack(
    "005930", ok_body(R"({"ord_no":"00024","return_code":0,"return_msg":"정상"})")
  );
  REQUIRE(placed);
  CHECK(placed.value().order_.order_number_ == "00024");
  CHECK(placed.value().order_.symbol_ == "005930");

  const auto ref = BrokerTraits<kiwoom::KiwoomClient>::make_ref(placed.value().order_);
  CHECK(ref.primary_ == "00024");
  CHECK(ref.secondary_ == "005930");
  const auto round_trip = BrokerTraits<kiwoom::KiwoomClient>::from_ref(ref);
  CHECK(round_trip.order_number_ == placed.value().order_.order_number_);
  CHECK(round_trip.symbol_ == placed.value().order_.symbol_);

  auto amended = kiwoom::KiwoomClientTestAccess::order_ack(
    "005930", ok_body(R"({"ord_no":"00025","base_orig_ord_no":"00024","mdfy_qty":"3","return_code":0})")
  );
  REQUIRE(amended);
  CHECK(amended.value().base_order_number_ == "00024");
  CHECK(amended.value().amended_quantity_ == Decimal64(3, 0));
}

namespace {

using kiwoom::KiwoomOrderOperation;

/**
 * @brief As Kiwoom's demo server sent it, like the messages below (2026-10-12 to 2026-10-14).
 *
 * No reply body was recorded: the envelopes around the messages are constructed.
 */
constexpr const char* KIWOOM_NOTHING_TO_CANCEL = "[2000](RC4033:모의투자 정정/취소할 수량이 없습니다.)";
constexpr const char* KIWOOM_NOTHING_TO_SELL = "[2000](800033:모의투자 매도가능수량이 부족합니다.)";
constexpr const char* KIWOOM_MARKET_CLOSED = "[2000](RC4058:모의투자 장종료)";
constexpr const char* KIWOOM_MARKET_NOT_OPEN = "[2000](RC4057:모의투자 장시작전)";

/** A Kiwoom failure envelope with outer code 20 and the given message, and `extra` appended inside the object. */
std::string kiwoom_refusal_body(const std::string& message, const std::string& extra = "") {
  return R"({"return_code":20,"return_msg":")" + message + "\"" + extra + "}";
}

/** A response with the given status. */
network::HttpResponse body_with_status(std::string body, int status) {
  network::HttpResponse response{static_cast<http::status>(status), 11};
  response.body() = std::move(body);
  return response;
}

/** Whether an order reply is read as the recognized refusal `code`. */
bool kiwoom_recognized(const Result<kiwoom::KiwoomOrderAck>& result, const std::string& code) {
  return !result && result.error().category_ == ErrorCategory::INVALID_ARGUMENT && result.error().reached_broker_ &&
    result.error().broker_code_ == code;
}

/** Whether an order reply keeps the unknown-outcome reading of outer code 20. */
bool kiwoom_unknown(const Result<kiwoom::KiwoomOrderAck>& result) {
  return !result && result.error().category_ == ErrorCategory::PROTOCOL &&
    runner::outcome_of(result.error()) == runner::SendOutcome::INDETERMINATE;
}

} // namespace

TEST_CASE("the code inside a Kiwoom order refusal is read from the whole message only", "[kiwoom][orders]") {
  CHECK(kiwoom::kiwoom_refusal_code(KIWOOM_NOTHING_TO_CANCEL) == "RC4033");
  CHECK(kiwoom::kiwoom_refusal_code(KIWOOM_NOTHING_TO_SELL) == "800033");
  CHECK(kiwoom::kiwoom_refusal_code("[2000](A:b)") == "A");
  CHECK(kiwoom::kiwoom_refusal_code("[2000](RC4033:a:b (c))") == "RC4033");

  for (
    const char* message : {
      "",
      "[2000]",
      "[2000](",
      "[2000]()",
      "[2000](:text)",
      "[2000](RC4033)",
      "[2000](RC4033:)",
      "[2000](RC4033:text",
      "[2000](RC4033:text) ",
      " [2000](RC4033:text)",
      "[2001](RC4033:text)",
      "[2000] (RC4033:text)",
      "(RC4033:text)",
      "[2000](rc4033:text)",
      "[2000](RC 4033:text)",
      "[2000](RC-4033:text)",
      "주문이 거부되었습니다 [2000](RC4033:text)",
      "RC4033",
      "모의투자 정정/취소할 수량이 없습니다. RC4033",
    }
  ) {
    CAPTURE(message);
    CHECK(kiwoom::kiwoom_refusal_code(message).empty());
  }
}

TEST_CASE("a Kiwoom demo cash order refusal the client recognizes is a rejection", "[kiwoom][orders]") {
  SECTION("a cancellation with nothing left to cancel") {
    const auto result = kiwoom::KiwoomClientTestAccess::order_ack(
      ok_body(kiwoom_refusal_body(KIWOOM_NOTHING_TO_CANCEL)), KiwoomOrderOperation::CANCEL, true
    );
    REQUIRE_FALSE(result);
    CHECK(result.error().category_ == ErrorCategory::INVALID_ARGUMENT);
    CHECK(result.error().reached_broker_);
    CHECK(result.error().http_status_ == 200);
    CHECK(result.error().broker_code_ == "RC4033");
    CHECK(
      result.error().message_ ==
      std::string(KIWOOM_NOTHING_TO_CANCEL) +
        " (return_code 20; recognized refusal: Kiwoom demo, cash cancellation, RC4033)"
    );
    CHECK(runner::outcome_of(result.error()) == runner::SendOutcome::REJECTED);
  }

  SECTION("a placement with not enough to sell") {
    const auto result = kiwoom::KiwoomClientTestAccess::order_ack(
      ok_body(kiwoom_refusal_body(KIWOOM_NOTHING_TO_SELL)), KiwoomOrderOperation::PLACE, true
    );
    REQUIRE_FALSE(result);
    CHECK(result.error().category_ == ErrorCategory::INVALID_ARGUMENT);
    CHECK(result.error().reached_broker_);
    CHECK(result.error().http_status_ == 200);
    CHECK(result.error().broker_code_ == "800033");
    CHECK(
      result.error().message_ ==
      std::string(KIWOOM_NOTHING_TO_SELL) + " (return_code 20; recognized refusal: Kiwoom demo, cash placement, 800033)"
    );
    CHECK(runner::outcome_of(result.error()) == runner::SendOutcome::REJECTED);
  }

  SECTION("a placement after the market has closed") {
    const auto result = kiwoom::KiwoomClientTestAccess::order_ack(
      ok_body(kiwoom_refusal_body(KIWOOM_MARKET_CLOSED)), KiwoomOrderOperation::PLACE, true
    );
    REQUIRE_FALSE(result);
    CHECK(result.error().category_ == ErrorCategory::INVALID_ARGUMENT);
    CHECK(result.error().reached_broker_);
    CHECK(result.error().http_status_ == 200);
    CHECK(result.error().broker_code_ == "RC4058");
    CHECK(
      result.error().message_ ==
      std::string(KIWOOM_MARKET_CLOSED) + " (return_code 20; recognized refusal: Kiwoom demo, cash placement, RC4058)"
    );
    CHECK(runner::outcome_of(result.error()) == runner::SendOutcome::REJECTED);
  }

  SECTION("a placement before the market has opened") {
    const auto result = kiwoom::KiwoomClientTestAccess::order_ack(
      ok_body(kiwoom_refusal_body(KIWOOM_MARKET_NOT_OPEN)), KiwoomOrderOperation::PLACE, true
    );
    REQUIRE_FALSE(result);
    CHECK(result.error().category_ == ErrorCategory::INVALID_ARGUMENT);
    CHECK(result.error().reached_broker_);
    CHECK(result.error().http_status_ == 200);
    CHECK(result.error().broker_code_ == "RC4057");
    CHECK(
      result.error().message_ ==
      std::string(KIWOOM_MARKET_NOT_OPEN) + " (return_code 20; recognized refusal: Kiwoom demo, cash placement, RC4057)"
    );
    CHECK(runner::outcome_of(result.error()) == runner::SendOutcome::REJECTED);

    using Access = kiwoom::KiwoomClientTestAccess;
    const std::string body = kiwoom_refusal_body(KIWOOM_MARKET_NOT_OPEN);
    CHECK(kiwoom_unknown(Access::order_ack(ok_body(body), KiwoomOrderOperation::PLACE, false)));
    CHECK(kiwoom_unknown(Access::order_ack(ok_body(body), KiwoomOrderOperation::CANCEL, true)));
    CHECK(kiwoom_unknown(Access::order_ack(ok_body(body), KiwoomOrderOperation::AMEND, true)));
    CHECK(kiwoom_unknown(Access::order_ack(ok_body(body), KiwoomOrderOperation::UNCLASSIFIED, true)));
    for (
      const char* message : {
        "[2000](RC4056:모의투자 장시작전)",
        "[2000](RC40570:모의투자 장시작전)",
        "[2000](XRC4057:모의투자 장시작전)",
        "[2001](RC4057:모의투자 장시작전)",
        "[2000](RC4057:모의투자 장시작전) ",
      }
    ) {
      CAPTURE(message);
      CHECK(
        kiwoom_unknown(Access::order_ack(ok_body(kiwoom_refusal_body(message)), KiwoomOrderOperation::PLACE, true))
      );
    }
    CHECK(kiwoom_unknown(
      Access::order_ack(
        ok_body(kiwoom_refusal_body(KIWOOM_MARKET_NOT_OPEN, R"(,"ord_no":"0036038")")), KiwoomOrderOperation::PLACE,
        true
      )
    ));
  }

  SECTION("the outer code as the string 20, empty acknowledgement fields, or the original order echoed") {
    CHECK(kiwoom_recognized(
      kiwoom::KiwoomClientTestAccess::order_ack(
        ok_body(std::string(R"({"return_code":"20","return_msg":")") + KIWOOM_NOTHING_TO_CANCEL + "\"}"),
        KiwoomOrderOperation::CANCEL, true
      ),
      "RC4033"
    ));
    for (
      const char* extra : {
        R"(,"ord_no":"")",
        R"(,"ord_no":"","cncl_qty":"","mdfy_qty":"")",
        R"(,"cncl_qty":"000000000000")",
        R"(,"base_orig_ord_no":"0036037")",
        R"(,"dmst_stex_tp":"KRX")",
      }
    ) {
      CAPTURE(extra);
      CHECK(kiwoom_recognized(
        kiwoom::KiwoomClientTestAccess::order_ack(
          ok_body(kiwoom_refusal_body(KIWOOM_NOTHING_TO_CANCEL, extra)), KiwoomOrderOperation::CANCEL, true
        ),
        "RC4033"
      ));
    }
  }
}

TEST_CASE("a Kiwoom order refusal outside the recognized replies stays an unknown outcome", "[kiwoom][orders]") {
  const std::string cancel = kiwoom_refusal_body(KIWOOM_NOTHING_TO_CANCEL);
  const std::string place = kiwoom_refusal_body(KIWOOM_NOTHING_TO_SELL);
  const std::string closed = kiwoom_refusal_body(KIWOOM_MARKET_CLOSED);
  using Access = kiwoom::KiwoomClientTestAccess;

  SECTION("the real server, another operation, or no operation") {
    CHECK(kiwoom_unknown(Access::order_ack(ok_body(closed), KiwoomOrderOperation::PLACE, false)));
    CHECK(kiwoom_unknown(Access::order_ack(ok_body(closed), KiwoomOrderOperation::CANCEL, true)));
    CHECK(kiwoom_unknown(Access::order_ack(ok_body(closed), KiwoomOrderOperation::AMEND, true)));
    CHECK(kiwoom_unknown(Access::order_ack(ok_body(closed), KiwoomOrderOperation::UNCLASSIFIED, true)));
    CHECK(kiwoom_unknown(Access::order_ack("005930", ok_body(closed))));
    CHECK(kiwoom_unknown(Access::order_ack(ok_body(cancel), KiwoomOrderOperation::CANCEL, false)));
    CHECK(kiwoom_unknown(Access::order_ack(ok_body(place), KiwoomOrderOperation::PLACE, false)));
    CHECK(kiwoom_unknown(Access::order_ack(ok_body(cancel), KiwoomOrderOperation::PLACE, true)));
    CHECK(kiwoom_unknown(Access::order_ack(ok_body(cancel), KiwoomOrderOperation::AMEND, true)));
    CHECK(kiwoom_unknown(Access::order_ack(ok_body(place), KiwoomOrderOperation::CANCEL, true)));
    CHECK(kiwoom_unknown(Access::order_ack(ok_body(place), KiwoomOrderOperation::AMEND, true)));
    CHECK(kiwoom_unknown(Access::order_ack(ok_body(cancel), KiwoomOrderOperation::UNCLASSIFIED, true)));
    CHECK(kiwoom_unknown(Access::order_ack("005930", ok_body(cancel))));

    const auto live = Access::order_ack(ok_body(cancel), KiwoomOrderOperation::CANCEL, false);
    CHECK(live.error().broker_code_ == "20");
    CHECK(live.error().message_ == KIWOOM_NOTHING_TO_CANCEL);
    CHECK(live.error().http_status_ == 0);
  }

  SECTION("a reply that is not an order reply never states an operation") {
    const auto deposit = Access::deposit(ok_body(cancel));
    REQUIRE_FALSE(deposit);
    CHECK(deposit.error().category_ == ErrorCategory::PROTOCOL);
    CHECK(deposit.error().broker_code_ == "20");
  }

  SECTION("a success status other than 200") {
    CHECK(kiwoom_unknown(Access::order_ack(body_with_status(cancel, 201), KiwoomOrderOperation::CANCEL, true)));
    CHECK(kiwoom_unknown(Access::order_ack(body_with_status(cancel, 202), KiwoomOrderOperation::CANCEL, true)));
  }

  SECTION("another outer code, or one of another type") {
    for (const char* code : {"2", "21", "200", "20.0", "\"20 \"", "\" 20\"", "\"020\"", "\"2000\""}) {
      CAPTURE(code);
      const auto result = Access::order_ack(
        ok_body(std::string(R"({"return_code":)") + code + R"(,"return_msg":")" + KIWOOM_NOTHING_TO_CANCEL + "\"}"),
        KiwoomOrderOperation::CANCEL, true
      );
      REQUIRE_FALSE(result);
      CHECK(result.error().category_ != ErrorCategory::INVALID_ARGUMENT);
      CHECK(result.error().message_.find("recognized refusal") == std::string::npos);
    }
    // A code this client already classifies keeps its class.
    const auto limited = Access::order_ack(
      ok_body(std::string(R"({"return_code":1700,"return_msg":")") + KIWOOM_NOTHING_TO_CANCEL + "\"}"),
      KiwoomOrderOperation::CANCEL, true
    );
    REQUIRE_FALSE(limited);
    CHECK(limited.error().category_ == ErrorCategory::RATE_LIMIT);
  }

  SECTION("another inner code, a message of another shape, or none") {
    for (
      const char* message : {
        "[2000](RC4034:모의투자 정정/취소할 수량이 없습니다.)",
        "[2000](800033:모의투자 매도가능수량이 부족합니다.)",
        "[2000](RC40330:text)",
        "[2000](XRC4033:text)",
        "[2001](RC4033:text)",
        "RC4033",
        "[2000](RC4033:text) ",
        "the order was refused: [2000](RC4033:text)",
        "모의투자 정정/취소할 수량이 없습니다.",
        "",
      }
    ) {
      CAPTURE(message);
      CHECK(
        kiwoom_unknown(Access::order_ack(ok_body(kiwoom_refusal_body(message)), KiwoomOrderOperation::CANCEL, true))
      );
    }
    for (
      const char* message : {
        "[2000](RC4059:모의투자 장종료)",
        "[2000](RC40580:모의투자 장종료)",
        "[2000](XRC4058:모의투자 장종료)",
        "[2000](RC4033:모의투자 장종료)",
        "[2001](RC4058:모의투자 장종료)",
        "[2000](RC4058:모의투자 장종료) ",
        "RC4058",
        "모의투자 장종료",
      }
    ) {
      CAPTURE(message);
      CHECK(
        kiwoom_unknown(Access::order_ack(ok_body(kiwoom_refusal_body(message)), KiwoomOrderOperation::PLACE, true))
      );
    }
    for (
      const char* body : {
        R"({"return_code":20})",
        R"({"return_code":20,"return_msg":null})",
        R"x({"return_code":20,"return_msg":["[2000](RC4033:text)"]})x",
      }
    ) {
      CAPTURE(body);
      CHECK(kiwoom_unknown(Access::order_ack(ok_body(body), KiwoomOrderOperation::CANCEL, true)));
    }
  }

  SECTION("anything an acknowledgement carries") {
    for (
      const char* extra : {
        R"(,"ord_no":"0036038")",
        R"(,"ord_no":36038)",
        R"(,"ord_no":0)",
        R"(,"ord_no":null)",
        R"(,"ord_no":" ")",
        R"(,"cncl_qty":"1")",
        R"(,"cncl_qty":"000000000001")",
        R"(,"cncl_qty":1)",
        R"(,"cncl_qty":0)",
        R"(,"cncl_qty":"+0")",
        R"(,"mdfy_qty":"3")",
        R"(,"mdfy_qty":null)",
      }
    ) {
      CAPTURE(extra);
      CHECK(kiwoom_unknown(
        Access::order_ack(
          ok_body(kiwoom_refusal_body(KIWOOM_NOTHING_TO_CANCEL, extra)), KiwoomOrderOperation::CANCEL, true
        )
      ));
      CHECK(kiwoom_unknown(
        Access::order_ack(
          ok_body(kiwoom_refusal_body(KIWOOM_NOTHING_TO_SELL, extra)), KiwoomOrderOperation::PLACE, true
        )
      ));
      CHECK(kiwoom_unknown(
        Access::order_ack(ok_body(kiwoom_refusal_body(KIWOOM_MARKET_CLOSED, extra)), KiwoomOrderOperation::PLACE, true)
      ));
    }
  }

  SECTION("an HTTP error with the same body keeps its own reading") {
    const auto server = Access::order_ack(body_with_status(cancel, 500), KiwoomOrderOperation::CANCEL, true);
    REQUIRE_FALSE(server);
    CHECK(server.error().category_ == ErrorCategory::HTTP);
    CHECK(runner::outcome_of(server.error()) == runner::SendOutcome::INDETERMINATE);

    const auto client = Access::order_ack(body_with_status(cancel, 400), KiwoomOrderOperation::CANCEL, true);
    REQUIRE_FALSE(client);
    CHECK(client.error().category_ == ErrorCategory::HTTP);
    CHECK(client.error().http_status_ == 400);
  }

  SECTION("an accepted order is read as before") {
    const auto accepted = Access::order_ack(
      ok_body(R"x({"ord_no":"00024","return_code":0,"return_msg":"[2000](RC4033:text)"})x"),
      KiwoomOrderOperation::CANCEL, true
    );
    REQUIRE(accepted);
    CHECK(accepted.value().order_.order_number_ == "00024");
  }
}

namespace {

constexpr const char* KIWOOM_ORDER = "/api/dostk/ordr";
/** @brief As Kiwoom's real server sent it, like the message below (2026-10-14); the envelopes are constructed. */
constexpr const char* KIWOOM_REAL_NOTHING_TO_CANCEL = "[2000](506550:취소가능수량이 없습니다.)";
constexpr const char* KIWOOM_REAL_NO_BALANCE = "[2000](571445:유가증권 잔고가 존재하지 않습니다)";

enum class KiwoomCall { PLACE_BUY, PLACE_SELL, CANCEL, AMEND };

/** Makes one public order call with `reply` scripted on the order endpoint, and returns what the client returned. */
Result<kiwoom::KiwoomOrderAck> kiwoom_call(
  bool demo, KiwoomCall call, const std::string& reply, test::LocalHttpsServer& server
) {
  net::io_context ioc;
  ssl::context context(ssl::context::tls_client);
  test::trustLocalhostCertificate(context);
  server.script(
    "/oauth2/token", 200,
    R"({"expires_dt":"20991231235959","token_type":"bearer","token":"test-token","return_code":0,"return_msg":"ok"})"
  );
  server.script(KIWOOM_ORDER, 200, reply);
  kiwoom::KiwoomConfig config;
  config.is_demo_ = demo;
  config.holdings_position_scope_ = kiwoom::KiwoomPositionScope::VALUATION_ONLY;
  auto client = std::make_shared<kiwoom::KiwoomClient>(ioc.get_executor(), context, std::move(config));
  kiwoom::KiwoomClientTestAccess::connect(*client, context, server.port());

  kiwoom::KiwoomAmendment amendment;
  amendment.order_ = kiwoom::KiwoomOrderRef{"0000069", "005930"};
  amendment.venue_ = Venue::KRX;
  amendment.quantity_ = Decimal64(1, 0);
  OrderRequest order;
  order.instrument_ = samsung();
  order.side_ = call == KiwoomCall::PLACE_SELL ? OrderSide::SELL : OrderSide::BUY;
  order.type_ = OrderType::LIMIT;
  order.time_in_force_ = TimeInForce::DAY;
  order.session_ = OrderSession::REGULAR;
  order.venue_ = Venue::KRX;
  order.quantity_ = Decimal64(1, 0);
  order.price_ = Decimal64(70000, 0);

  std::future<Result<kiwoom::KiwoomOrderAck>> result;
  switch (call) {
    case KiwoomCall::PLACE_BUY:
    case KiwoomCall::PLACE_SELL:
      result = client->async_place_order(kiwoom::KiwoomAccount{}, order, net::use_future);
      break;
    case KiwoomCall::CANCEL:
      result = client->async_cancel_order(kiwoom::KiwoomAccount{}, amendment, net::use_future);
      break;
    case KiwoomCall::AMEND:
      amendment.price_ = Decimal64(71000, 0);
      result = client->async_replace_order(kiwoom::KiwoomAccount{}, amendment, net::use_future);
      break;
  }
  ioc.run();
  return result.get();
}

/** The `api-id` each call sends. */
const char* kiwoom_api_id(KiwoomCall call) {
  switch (call) {
    case KiwoomCall::PLACE_BUY:
      return "kt10000";
    case KiwoomCall::PLACE_SELL:
      return "kt10001";
    case KiwoomCall::AMEND:
      return "kt10002";
    case KiwoomCall::CANCEL:
      return "kt10003";
  }
  return "";
}

} // namespace

TEST_CASE(
  "a Kiwoom order reply is read with the operation and environment of the call that sent it", "[kiwoom][orders]"
) {
  test::LocalHttpsServer server;
  const std::string no_balance = kiwoom_refusal_body(KIWOOM_REAL_NO_BALANCE);
  const std::string real_nothing_to_cancel = kiwoom_refusal_body(KIWOOM_REAL_NOTHING_TO_CANCEL);
  const std::string demo_nothing_to_cancel = kiwoom_refusal_body(KIWOOM_NOTHING_TO_CANCEL);
  const std::string demo_nothing_to_sell = kiwoom_refusal_body(KIWOOM_NOTHING_TO_SELL);

  SECTION("the real server's refusals of a placement and of a cancellation") {
    for (const auto call : {KiwoomCall::PLACE_BUY, KiwoomCall::PLACE_SELL}) {
      const auto result = kiwoom_call(false, call, no_balance, server);
      REQUIRE_FALSE(result);
      CHECK(result.error().category_ == ErrorCategory::INVALID_ARGUMENT);
      CHECK(result.error().reached_broker_);
      CHECK(result.error().http_status_ == 200);
      CHECK(result.error().broker_code_ == "571445");
      CHECK(
        result.error().message_ ==
        std::string(KIWOOM_REAL_NO_BALANCE) +
          " (return_code 20; recognized refusal: Kiwoom real, cash placement, 571445)"
      );
      CHECK(runner::outcome_of(result.error()) == runner::SendOutcome::REJECTED);
      CHECK(server.lastHeader(KIWOOM_ORDER, "api-id") == kiwoom_api_id(call));
    }

    const auto cancelled = kiwoom_call(false, KiwoomCall::CANCEL, real_nothing_to_cancel, server);
    REQUIRE_FALSE(cancelled);
    CHECK(cancelled.error().category_ == ErrorCategory::INVALID_ARGUMENT);
    CHECK(cancelled.error().reached_broker_);
    CHECK(cancelled.error().http_status_ == 200);
    CHECK(cancelled.error().broker_code_ == "506550");
    CHECK(
      cancelled.error().message_ ==
      std::string(KIWOOM_REAL_NOTHING_TO_CANCEL) +
        " (return_code 20; recognized refusal: Kiwoom real, cash cancellation, 506550)"
    );
    CHECK(runner::outcome_of(cancelled.error()) == runner::SendOutcome::REJECTED);
    CHECK(server.lastHeader(KIWOOM_ORDER, "api-id") == "kt10003");
  }

  SECTION("the same replies from the demo server, or on another operation, stay unknown") {
    const auto unknown = [](const Result<kiwoom::KiwoomOrderAck>& result) {
      return !result && result.error().category_ == ErrorCategory::PROTOCOL &&
        runner::outcome_of(result.error()) == runner::SendOutcome::INDETERMINATE;
    };
    CHECK(unknown(kiwoom_call(true, KiwoomCall::PLACE_SELL, no_balance, server)));
    CHECK(unknown(kiwoom_call(true, KiwoomCall::CANCEL, real_nothing_to_cancel, server)));
    CHECK(unknown(kiwoom_call(false, KiwoomCall::AMEND, real_nothing_to_cancel, server)));
    CHECK(server.lastHeader(KIWOOM_ORDER, "api-id") == "kt10002");
    CHECK(unknown(kiwoom_call(false, KiwoomCall::PLACE_SELL, real_nothing_to_cancel, server)));
    CHECK(unknown(kiwoom_call(false, KiwoomCall::CANCEL, no_balance, server)));
    // A demo server's code from the real server.
    CHECK(unknown(kiwoom_call(false, KiwoomCall::CANCEL, demo_nothing_to_cancel, server)));
    CHECK(unknown(kiwoom_call(false, KiwoomCall::PLACE_SELL, demo_nothing_to_sell, server)));
  }

  SECTION("a demo server's refusal is recognized from the demo server") {
    const auto sell = kiwoom_call(true, KiwoomCall::PLACE_SELL, demo_nothing_to_sell, server);
    CHECK(kiwoom_recognized(sell, "800033"));
    CHECK(sell.error().message_.find("recognized refusal: Kiwoom demo, cash placement, 800033)") != std::string::npos);
    const auto cancel = kiwoom_call(true, KiwoomCall::CANCEL, demo_nothing_to_cancel, server);
    CHECK(kiwoom_recognized(cancel, "RC4033"));
    CHECK(
      cancel.error().message_.find("recognized refusal: Kiwoom demo, cash cancellation, RC4033)") != std::string::npos
    );
    const auto amend = kiwoom_call(true, KiwoomCall::AMEND, demo_nothing_to_cancel, server);
    REQUIRE_FALSE(amend);
    CHECK(amend.error().category_ == ErrorCategory::PROTOCOL);
  }
}

namespace {

constexpr const char* KIWOOM_TOKEN = "/oauth2/token";
constexpr const char* KIWOOM_ACCOUNT = "/api/dostk/acnt";
constexpr const char* KIWOOM_ACCOUNTS_REPLY = R"({"acctNo":"0123456789","return_code":0,"return_msg":"ok"})";

/** A Kiwoom token reply issuing `token`. */
std::string kiwoom_token_body(const std::string& token) {
  return R"({"expires_dt":"20991231235959","token_type":"bearer","token":")" + token +
    R"(","return_code":0,"return_msg":"ok"})";
}

/** A token valid for the next twenty hours. */
kiwoom::KiwoomRest kiwoom_live_token(const std::string& token) {
  kiwoom::KiwoomRest rest;
  rest.access_token_ = token;
  rest.expires_at_ = std::chrono::system_clock::now() + std::chrono::hours(20);
  return rest;
}

/** A real-server client pointed at `server`, with the holdings setting an order needs. */
std::shared_ptr<kiwoom::KiwoomClient> scripted_kiwoom(
  net::io_context& ioc, ssl::context& context, const test::LocalHttpsServer& server
) {
  kiwoom::KiwoomConfig config;
  config.is_demo_ = false;
  config.holdings_position_scope_ = kiwoom::KiwoomPositionScope::VALUATION_ONLY;
  auto client = std::make_shared<kiwoom::KiwoomClient>(ioc.get_executor(), context, std::move(config));
  kiwoom::KiwoomClientTestAccess::connect(*client, context, server.port());
  return client;
}

/** Asks `client` for its accounts and runs the exchange to completion. */
Result<std::vector<kiwoom::KiwoomAccountInfo>> kiwoom_accounts_from(
  net::io_context& ioc, kiwoom::KiwoomClient& client
) {
  auto result = client.async_accounts(net::use_future);
  ioc.restart();
  ioc.run();
  return result.get();
}

/** A reply with `status` and `body`. */
network::HttpResponse kiwoom_reply(unsigned status, std::string body) {
  network::HttpResponse response{static_cast<http::status>(status), 11};
  response.body() = std::move(body);
  return response;
}

/** Checks that a client returned the error a parser reads from the same reply, field by field. */
void check_same_error(const BrokerError& returned, const BrokerError& read) {
  CHECK(returned.category_ == read.category_);
  CHECK(returned.broker_code_ == read.broker_code_);
  CHECK(returned.http_status_ == read.http_status_);
  CHECK(returned.message_ == read.message_);
  CHECK(returned.reached_broker_ == read.reached_broker_);
}

/** A token refusal as Kiwoom may send it: the reply's status and body, and the code it states. */
struct KiwoomTokenRefusal {
  unsigned status_;
  const char* body_;
  const char* code_;
};

constexpr KiwoomTokenRefusal KIWOOM_TOKEN_REFUSALS[] = {
  {200, R"({"return_code":8005,"return_msg":"Token이 유효하지 않습니다"})", "8005"},
  {200, R"({"return_code":"8005","return_msg":"Token이 유효하지 않습니다"})", "8005"},
  {500, R"({"return_code":8005,"return_msg":"Token이 유효하지 않습니다"})", "8005"},
  // The same code with each digit escaped.
  {200, R"({"return_code":"\u0038\u0030\u0030\u0035","return_msg":"invalid"})", "8005"},
  // A token issued to another address, as after the machine changes network.
  {200, R"({"return_code":8010,"return_msg":"Token을 발급받은 IP와 서비스를 요청한 IP가 동일하지 않습니다"})", "8010"},
  {200, R"({"return_code":"8010","return_msg":"Token을 발급받은 IP와 서비스를 요청한 IP가 동일하지 않습니다"})",
    "8010"},
};

} // namespace

TEST_CASE("a Kiwoom client carries a token another client obtained and asks for none", "[kiwoom][auth]") {
  test::LocalHttpsServer server;
  net::io_context ioc;
  ssl::context context(ssl::context::tls_client);
  test::trustLocalhostCertificate(context);
  server.script(KIWOOM_TOKEN, 200, kiwoom_token_body("issued"));
  server.script(KIWOOM_ACCOUNT, 200, KIWOOM_ACCOUNTS_REPLY);

  auto first = scripted_kiwoom(ioc, context, server);
  REQUIRE(kiwoom_accounts_from(ioc, *first));
  REQUIRE(server.scriptedCount(KIWOOM_TOKEN) == 1);
  const auto handed = first->token();
  REQUIRE(handed.access_token_ == "issued");
  // The loopback server serves one connection at a time: the first client lets go of its own.
  first->close();
  ioc.restart();
  ioc.run();

  auto second = scripted_kiwoom(ioc, context, server);
  REQUIRE(second->adopt_token(handed));
  REQUIRE(kiwoom_accounts_from(ioc, *second));
  CHECK(server.scriptedCount(KIWOOM_TOKEN) == 1);
  CHECK(server.scriptedCount(KIWOOM_ACCOUNT) == 2);
  CHECK(server.lastHeader(KIWOOM_ACCOUNT, "authorization") == "Bearer issued");
}

TEST_CASE("a Kiwoom order refused for its token is reported as before and not sent again", "[kiwoom][auth]") {
  for (const auto& refusal : KIWOOM_TOKEN_REFUSALS) {
    CAPTURE(refusal.status_, refusal.body_);
    test::LocalHttpsServer server;
    net::io_context ioc;
    ssl::context context(ssl::context::tls_client);
    test::trustLocalhostCertificate(context);
    server.script(KIWOOM_TOKEN, 200, kiwoom_token_body("fresh"));
    server.script(KIWOOM_ORDER, refusal.status_, refusal.body_);
    server.script(KIWOOM_ACCOUNT, 200, KIWOOM_ACCOUNTS_REPLY);
    auto client = scripted_kiwoom(ioc, context, server);
    REQUIRE(client->adopt_token(kiwoom_live_token("adopted")));

    OrderRequest order;
    order.instrument_ = samsung();
    order.side_ = OrderSide::BUY;
    order.type_ = OrderType::LIMIT;
    order.time_in_force_ = TimeInForce::DAY;
    order.session_ = OrderSession::REGULAR;
    order.venue_ = Venue::KRX;
    order.quantity_ = Decimal64(1, 0);
    order.price_ = Decimal64(70000, 0);
    auto placed = client->async_place_order(kiwoom::KiwoomAccount{}, order, net::use_future);
    ioc.run();
    const auto refused = placed.get();
    const auto read = kiwoom::KiwoomClientTestAccess::order_ack(
      kiwoom_reply(refusal.status_, refusal.body_), KiwoomOrderOperation::PLACE, false
    );
    REQUIRE_FALSE(refused);
    REQUIRE_FALSE(read);
    check_same_error(refused.error(), read.error());
    CHECK(runner::outcome_of(refused.error()) == runner::outcome_of(read.error()));
    CHECK(server.scriptedCount(KIWOOM_ORDER) == 1);
    CHECK(server.lastHeader(KIWOOM_ORDER, "authorization") == "Bearer adopted");
    CHECK(client->token().access_token_.empty());

    REQUIRE(kiwoom_accounts_from(ioc, *client));
    CHECK(server.scriptedCount(KIWOOM_TOKEN) == 1);
    CHECK(server.lastHeader(KIWOOM_ACCOUNT, "authorization") == "Bearer fresh");
    CHECK(server.scriptedCount(KIWOOM_ORDER) == 1);
  }
}

TEST_CASE("a Kiwoom client keeps its token through a refusal that is not about the token", "[kiwoom][auth]") {
  test::LocalHttpsServer server;
  net::io_context ioc;
  ssl::context context(ssl::context::tls_client);
  test::trustLocalhostCertificate(context);
  server.script(KIWOOM_TOKEN, 200, kiwoom_token_body("fresh"));
  // 8050 is an unregistered address, 8031 the other environment; the last names 8005 only in its message.
  const std::vector<std::string> others = {
    R"({"return_code":8031,"return_msg":"투자구분(실전/모의)이 달라서 Token를 사용할수가 없습니다"})",
    R"({"return_code":8050,"return_msg":"IP가 등록되지 않았습니다"})",
    R"({"return_code":1999,"return_msg":"예기치 못한 에러가 발생했습니다. 실패사유=8005"})",
  };
  std::vector<test::LocalHttpsServer::Scripted> replies;
  for (const auto& body : others) {
    replies.push_back({200, body, {}});
  }
  replies.push_back({200, KIWOOM_ACCOUNTS_REPLY, {}});
  server.scriptSequence(KIWOOM_ACCOUNT, replies);
  auto client = scripted_kiwoom(ioc, context, server);
  REQUIRE(client->adopt_token(kiwoom_live_token("adopted")));

  for (const auto& body : others) {
    CAPTURE(body);
    const auto refused = kiwoom_accounts_from(ioc, *client);
    REQUIRE_FALSE(refused);
    const auto read = kiwoom::KiwoomClientTestAccess::accounts(kiwoom_reply(200, body));
    REQUIRE_FALSE(read);
    check_same_error(refused.error(), read.error());
    CHECK(client->token().access_token_ == "adopted");
  }
  REQUIRE(kiwoom_accounts_from(ioc, *client));
  CHECK(server.scriptedCount(KIWOOM_ACCOUNT) == others.size() + 1);
  CHECK(server.scriptedCount(KIWOOM_TOKEN) == 0);
  CHECK(server.lastHeader(KIWOOM_ACCOUNT, "authorization") == "Bearer adopted");
}

TEST_CASE("a Kiwoom client keeps a newer token when a request carrying an older one is refused", "[kiwoom][auth]") {
  net::io_context ioc;
  ssl::context context(ssl::context::tls_client);
  auto client = std::make_shared<kiwoom::KiwoomClient>(ioc.get_executor(), context, kiwoom::KiwoomConfig{});
  REQUIRE(client->adopt_token(kiwoom_live_token("second")));

  kiwoom::KiwoomClientTestAccess::forget_refused_token(*client, "Bearer first");
  CHECK(client->token().access_token_ == "second");

  kiwoom::KiwoomClientTestAccess::forget_refused_token(*client, "Bearer second");
  CHECK(client->token().access_token_.empty());
}

TEST_CASE("a Kiwoom reply whose body is not a JSON object keeps its HTTP status", "[kiwoom][orders]") {
  for (const char* body : {"", "<html></html>", "[]"}) {
    CAPTURE(body);
    const auto result = kiwoom::KiwoomClientTestAccess::order_ack(ok_body(body), KiwoomOrderOperation::PLACE, false);
    REQUIRE_FALSE(result);
    CHECK(result.error().category_ == ErrorCategory::PROTOCOL);
    CHECK(result.error().broker_code_ == "invalid_json");
    CHECK(result.error().http_status_ == 200);
    CHECK(runner::outcome_of(result.error()) == runner::SendOutcome::INDETERMINATE);
  }
}

TEST_CASE("a Kiwoom real-server refusal is recognized under the same conditions as a demo one", "[kiwoom][orders]") {
  using Access = kiwoom::KiwoomClientTestAccess;
  const std::string cancel = kiwoom_refusal_body(KIWOOM_REAL_NOTHING_TO_CANCEL);
  const std::string place = kiwoom_refusal_body(KIWOOM_REAL_NO_BALANCE);

  SECTION("the two rows, with the empty acknowledgement fields a refusal may carry") {
    CHECK(kiwoom_recognized(Access::order_ack(ok_body(cancel), KiwoomOrderOperation::CANCEL, false), "506550"));
    CHECK(kiwoom_recognized(Access::order_ack(ok_body(place), KiwoomOrderOperation::PLACE, false), "571445"));
    CHECK(kiwoom_recognized(
      Access::order_ack(
        ok_body(std::string(R"({"return_code":"20","return_msg":")") + KIWOOM_REAL_NOTHING_TO_CANCEL + "\"}"),
        KiwoomOrderOperation::CANCEL, false
      ),
      "506550"
    ));
    for (const char* extra : {R"(,"ord_no":"")", R"(,"cncl_qty":"000000000000")", R"(,"base_orig_ord_no":"0417354")"}) {
      CAPTURE(extra);
      CHECK(kiwoom_recognized(
        Access::order_ack(
          ok_body(kiwoom_refusal_body(KIWOOM_REAL_NOTHING_TO_CANCEL, extra)), KiwoomOrderOperation::CANCEL, false
        ),
        "506550"
      ));
    }
  }

  SECTION("a status, an outer code or an envelope the rows do not cover") {
    for (const int status : {201, 202}) {
      CHECK(kiwoom_unknown(Access::order_ack(body_with_status(cancel, status), KiwoomOrderOperation::CANCEL, false)));
      CHECK(kiwoom_unknown(Access::order_ack(body_with_status(place, status), KiwoomOrderOperation::PLACE, false)));
    }
    for (const char* code : {"0", "2", "21", "\"20 \"", "\"020\""}) {
      CAPTURE(code);
      const auto result = Access::order_ack(
        ok_body(std::string(R"({"return_code":)") + code + R"(,"return_msg":")" + KIWOOM_REAL_NO_BALANCE + "\"}"),
        KiwoomOrderOperation::PLACE, false
      );
      CHECK((!result || result.error().category_ != ErrorCategory::INVALID_ARGUMENT));
      if (!result) {
        CHECK(result.error().message_.find("recognized refusal") == std::string::npos);
      }
    }
    for (
      const char* message : {
        "[2000](506551:취소가능수량이 없습니다.)",
        "[2000](5065500:취소가능수량이 없습니다.)",
        "[2000](X506550:취소가능수량이 없습니다.)",
        "[2001](506550:취소가능수량이 없습니다.)",
        "[2000](506550:취소가능수량이 없습니다.) ",
        "[2000](506550:)",
        "506550",
        "취소가능수량이 없습니다.",
      }
    ) {
      CAPTURE(message);
      CHECK(
        kiwoom_unknown(Access::order_ack(ok_body(kiwoom_refusal_body(message)), KiwoomOrderOperation::CANCEL, false))
      );
    }
    for (
      const char* message : {
        "[2000](571446:유가증권 잔고가 존재하지 않습니다)",
        "[2000](57144:유가증권 잔고가 존재하지 않습니다)",
        "[2000](571445:유가증권 잔고가 존재하지 않습니다",
        " [2000](571445:유가증권 잔고가 존재하지 않습니다)",
      }
    ) {
      CAPTURE(message);
      CHECK(
        kiwoom_unknown(Access::order_ack(ok_body(kiwoom_refusal_body(message)), KiwoomOrderOperation::PLACE, false))
      );
    }
    for (
      const char* body : {
        R"({"return_code":20})",
        R"({"return_code":20,"return_msg":null})",
        R"x({"return_code":20,"return_msg":["[2000](506550:text)"]})x",
      }
    ) {
      CAPTURE(body);
      CHECK(kiwoom_unknown(Access::order_ack(ok_body(body), KiwoomOrderOperation::CANCEL, false)));
    }
  }

  SECTION("anything an acknowledgement carries") {
    for (
      const char* extra : {
        R"(,"ord_no":"0417393")",
        R"(,"ord_no":417393)",
        R"(,"ord_no":null)",
        R"(,"ord_no":" ")",
        R"(,"cncl_qty":"1")",
        R"(,"cncl_qty":"000000000001")",
        R"(,"cncl_qty":1)",
        R"(,"mdfy_qty":"1")",
        R"(,"mdfy_qty":null)",
      }
    ) {
      CAPTURE(extra);
      CHECK(kiwoom_unknown(
        Access::order_ack(
          ok_body(kiwoom_refusal_body(KIWOOM_REAL_NOTHING_TO_CANCEL, extra)), KiwoomOrderOperation::CANCEL, false
        )
      ));
      CHECK(kiwoom_unknown(
        Access::order_ack(
          ok_body(kiwoom_refusal_body(KIWOOM_REAL_NO_BALANCE, extra)), KiwoomOrderOperation::PLACE, false
        )
      ));
    }
  }

  SECTION("a reply that is not an order reply never states an operation") {
    for (const std::string& body : {cancel, place}) {
      const auto deposit = Access::deposit(ok_body(body));
      REQUIRE_FALSE(deposit);
      CHECK(deposit.error().category_ == ErrorCategory::PROTOCOL);
      CHECK(deposit.error().broker_code_ == "20");
    }
  }

  SECTION("an HTTP error with the same body keeps its own reading") {
    for (const int status : {400, 500}) {
      const auto result = Access::order_ack(body_with_status(cancel, status), KiwoomOrderOperation::CANCEL, false);
      REQUIRE_FALSE(result);
      CHECK(result.error().category_ == ErrorCategory::HTTP);
      CHECK(result.error().http_status_ == status);
    }
  }
}

TEST_CASE("a working-order row's date is assumed until the day's history states it", "[kiwoom][orders][history]") {
  // ka10075 states `tm` and no date: the demo server has listed the previous day's order after midnight.
  const auto listed =
    kiwoom::KiwoomClientTestAccess::open_order(
      json::parse(
        R"({"ord_no":"0000050","stk_cd":"005930","ord_stt":"접수","stk_nm":"삼성전자",
          "ord_qty":"10","ord_pric":"70000","oso_qty":"10","orig_ord_no":"0000000",
          "io_tp_nm":"+매수","trde_tp":"보통","tm":"130543","cntr_qty":"0","stex_tp":"1"})"
      )
        .as_object()
    )
      .order_;
  REQUIRE(listed.ordered_at_.has_value());
  CHECK(listed.ordered_date_assumed_);

  const auto history = [](const Date& date, const char* time) {
    return kiwoom::KiwoomClientTestAccess::history_row(
      json::parse(
        std::string(R"({"ord_no":"0000050","stk_cd":"A005930","trde_tp":"지정가","ord_qty":"0000000010",
          "ord_uv":"0000070000","stk_nm":"삼성전자","io_tp_nm":"현금매수","dmst_stex_tp":"KRX","ord_tm":")") +
        time + R"(","acpt_tp":"접수","cntr_qty":"0","ord_remnq":"10"})"
      )
        .as_object(),
      date
    );
  };
  const auto today = kiwoom::today_in_seoul();
  CHECK_FALSE(history(today, "13:05:43").ordered_date_assumed_);

  const auto merged = [&](const OrderSnapshot& row) {
    std::vector<OrderSnapshot> rows{listed};
    runner::merge_dated_history(rows, {row});
    return rows;
  };
  SECTION("today's history row of the order stands for it") {
    const auto rows = merged(history(today, "13:05:43"));
    REQUIRE(rows.size() == 1);
    CHECK_FALSE(rows.front().ordered_date_assumed_);
    CHECK(rows.front().time_in_force_ == TimeInForce::DAY);
  }
  SECTION("an earlier day's row of the order at the same time stands for it, with its own date") {
    const auto earlier = history(Date{2026, 3, 25}, "13:05:43");
    const auto rows = merged(earlier);
    REQUIRE(rows.size() == 1);
    CHECK_FALSE(rows.front().ordered_date_assumed_);
    CHECK(rows.front().ordered_at_ == earlier.ordered_at_);
  }
  SECTION("another time of day under that number is another order: nothing is established") {
    const auto rows = merged(history(today, "13:05:44"));
    REQUIRE(rows.size() == 2);
    CHECK(rows.front().ordered_date_assumed_);
  }
  SECTION("the number and the time of day of an order of another shape establish nothing") {
    // A number reused on another day, at the same second: the history row says buy 20, the listing buy 10.
    auto other = history(Date{2026, 3, 25}, "13:05:43");
    other.quantity_ = Decimal64::parse("20");
    const auto rows = merged(other);
    REQUIRE(rows.size() == 2);
    CHECK(rows.front().ordered_date_assumed_);
    auto sold = history(Date{2026, 3, 25}, "13:05:43");
    sold.side_ = OrderSide::SELL;
    CHECK(merged(sold).front().ordered_date_assumed_);
    auto priced = history(Date{2026, 3, 25}, "13:05:43");
    priced.price_ = Decimal64::parse("70100");
    CHECK(merged(priced).front().ordered_date_assumed_);
    auto immediate = history(Date{2026, 3, 25}, "13:05:43");
    immediate.time_in_force_ = TimeInForce::IMMEDIATE_OR_CANCEL;
    CHECK(merged(immediate).size() == 2);
    auto immediate_today = history(today, "13:05:43");
    immediate_today.time_in_force_ = TimeInForce::IMMEDIATE_OR_CANCEL;
    CHECK(merged(immediate_today).size() == 2);
  }
  SECTION("what the history row does not state is not taken from the listing row") {
    runner::OpenInstruction placement;
    placement.entry_.id_ = "p-1";
    placement.entry_.action_ = runner::JournalAction::PLACE;
    placement.entry_.instrument_ = listed.instrument_;
    placement.entry_.side_ = OrderSide::BUY;
    placement.entry_.type_ = OrderType::LIMIT;
    placement.entry_.time_in_force_ = TimeInForce::DAY;
    placement.entry_.session_ = OrderSession::REGULAR;
    placement.entry_.venue_ = Venue::UNSPECIFIED;
    placement.entry_.quantity_ = Decimal64::parse("10");
    placement.entry_.price_ = Decimal64::parse("70000");
    auto unread = history(Date{2026, 3, 25}, "13:05:43");
    unread.type_ = OrderType::UNKNOWN;
    unread.time_in_force_ = TimeInForce::UNKNOWN;
    unread.session_ = OrderSession::UNKNOWN;
    placement.entry_.recorded_at_ = *unread.ordered_at_;
    placement.opened_at_ = placement.entry_.recorded_at_;
    const auto later = *unread.ordered_at_ + std::chrono::hours(1);
    REQUIRE(runner::match_against(placement, {unread}, later).verdict_ == runner::MatchVerdict::AMBIGUOUS);
    CHECK(runner::match_against(placement, merged(unread), later).verdict_ == runner::MatchVerdict::AMBIGUOUS);
  }
}

TEST_CASE("a working-order row whose time cannot be read names no order", "[kiwoom][orders]") {
  runner::OpenInstruction placement;
  placement.entry_.id_ = "p-1";
  placement.entry_.action_ = runner::JournalAction::PLACE;
  placement.entry_.instrument_ = InstrumentId{Country::KR, Venue::COMBINED, "005930"};
  placement.entry_.side_ = OrderSide::BUY;
  placement.entry_.type_ = OrderType::LIMIT;
  placement.entry_.time_in_force_ = TimeInForce::DAY;
  placement.entry_.session_ = OrderSession::REGULAR;
  placement.entry_.quantity_ = Decimal64::parse("10");
  placement.entry_.price_ = Decimal64::parse("70000");
  placement.entry_.recorded_at_ = std::chrono::system_clock::now();
  placement.opened_at_ = placement.entry_.recorded_at_;
  for (const char* time : {"", "bad", "130543"}) {
    INFO("tm '" << time << "'");
    const auto listed =
      kiwoom::KiwoomClientTestAccess::open_order(
        json::parse(
          std::string(R"({"ord_no":"0000050","stk_cd":"005930","ord_stt":"접수","stk_nm":"삼성전자",
          "ord_qty":"10","ord_pric":"70000","oso_qty":"10","orig_ord_no":"0000000",
          "io_tp_nm":"+매수","trde_tp":"보통","tm":")") +
          time + R"(","cntr_qty":"0","stex_tp":"1"})"
        )
          .as_object()
      )
        .order_;
    CHECK(listed.ordered_date_assumed_);
    const auto match = runner::match_against(placement, {listed}, placement.opened_at_ + std::chrono::hours(1));
    CHECK(match.verdict_ == runner::MatchVerdict::AMBIGUOUS);
    CHECK(match.order_id_.empty());
  }
}

TEST_CASE("a history row's state comes from two columns, not one", "[kiwoom][history]") {
  const auto date = Date{2026, 3, 25};
  const auto base = std::string(
    R"("ord_no":"0000050","stk_cd":"A005930","trde_tp":"지정가","ord_qty":"0000000010",
        "ord_uv":"0000070000","stk_nm":"삼성전자","io_tp_nm":"현금매수","dmst_stex_tp":"KRX",
        "ord_tm":"13:05:43")"
  );

  const auto canceled = kiwoom::KiwoomClientTestAccess::history_row(
    json::parse("{" + base + R"(,"acpt_tp":"접수","mdfy_cncl":"취소확인","cntr_qty":"0","ord_remnq":"0")" + "}")
      .as_object(),
    date
  );
  CHECK(canceled.status_ == OrderStatus::CANCELED);

  const auto replaced = kiwoom::KiwoomClientTestAccess::history_row(
    json::parse("{" + base + R"(,"acpt_tp":"접수","mdfy_cncl":"정정확인","cntr_qty":"0","ord_remnq":"0")" + "}")
      .as_object(),
    date
  );
  CHECK(replaced.status_ == OrderStatus::REPLACED);

  // kt00007 publishes no 체결 state, so a fill is read from the quantities.
  const auto filled = kiwoom::KiwoomClientTestAccess::history_row(
    json::parse(
      "{" + base +
      R"(,"acpt_tp":"접수","mdfy_cncl":"","cntr_qty":"0000000010","cntr_uv":"0000070000","ord_remnq":"0000000000")" +
      "}"
    )
      .as_object(),
    date
  );
  CHECK(filled.status_ == OrderStatus::FILLED);
  CHECK(filled.execution_.average_filled_price_ == Decimal64(70000, 0));

  const auto partial = kiwoom::KiwoomClientTestAccess::history_row(
    json::parse(
      "{" + base + R"(,"acpt_tp":"접수","mdfy_cncl":"","cntr_qty":"0000000004","ord_remnq":"0000000006")" + "}"
    )
      .as_object(),
    date
  );
  CHECK(partial.status_ == OrderStatus::PARTIAL_FILLED);

  const auto pending = kiwoom::KiwoomClientTestAccess::history_row(
    json::parse("{" + base + R"(,"acpt_tp":"접수","mdfy_cncl":"","cntr_qty":"0","ord_remnq":"0000000010")" + "}")
      .as_object(),
    date
  );
  CHECK(pending.status_ == OrderStatus::PENDING);
  CHECK(pending.type_ == OrderType::LIMIT);
  CHECK(pending.time_in_force_ == TimeInForce::DAY);
  REQUIRE(pending.ordered_at_);
}

TEST_CASE("a cancelled order's own history row ends once its cancellation names it", "[kiwoom][history]") {
  const auto date = Date{2026, 10, 6};
  // The demo server's rows for a far limit buy and its cancel (observed 2026-10-06 with 1 share, 10 here).
  const auto row =
    [](
      const std::string& number, const std::string& original, const std::string& amendment, const std::string& filled,
      const std::string& remaining, const std::string& side = "현금매수"
    ) {
      auto text = std::string(R"({"ord_no":")") + number + R"(","ori_ord":")" + original +
        R"(","stk_cd":"A005930","stk_nm":"삼성전자","io_tp_nm":")" + side +
        R"(","trde_tp":"보통가","acpt_tp":"주문완료","mdfy_cncl":")" + amendment +
        R"(","ord_qty":"10","ord_uv":"221000","cntr_qty":")" + filled + R"(","dmst_stex_tp":"KRX","ord_tm":"09:01:12")";
      if (!remaining.empty()) {
        text += R"(,"ord_remnq":")" + remaining + "\"";
      }
      return text + "}";
    };
  const auto original = row("0013356", "0000000", "일반", "0", "0");
  const auto cancel = row("0013459", "0013356", "취소", "0", "0");
  const auto confirmed = row("0013459", "0013356", "취소확인", "0", "0");
  using Access = kiwoom::KiwoomClientTestAccess;

  SECTION("the demo's words close the original, with nothing filled") {
    const auto orders = Access::history_rows({original, cancel}, date, true);
    CHECK(orders[0].status_ == OrderStatus::CANCELED);
    CHECK(orders[0].execution_.filled_quantity_.coefficient() == 0);
    CHECK(orders[1].status_ == OrderStatus::UNKNOWN);
  }
  SECTION("the demo's label for an ordinary limit order gives the row its shape") {
    // 보통가 is in neither column of Kiwoom's table.
    const auto orders = Access::history_rows({row("0013356", "0000000", "일반", "0", "10")}, date, true);
    CHECK(orders[0].type_ == OrderType::LIMIT);
    CHECK(orders[0].time_in_force_ == TimeInForce::DAY);
    CHECK(orders[0].session_ == OrderSession::REGULAR);
    const auto real = Access::history_rows({row("0013356", "0000000", "일반", "0", "10")}, date, false);
    CHECK(real[0].type_ == OrderType::UNKNOWN);
    CHECK(real[0].time_in_force_ == TimeInForce::UNKNOWN);
    CHECK(real[0].session_ == OrderSession::UNKNOWN);
    // A longer label, which the demo has not been seen to write.
    auto other = json::parse(row("0013356", "0000000", "일반", "0", "10")).as_object();
    other["trde_tp"] = "보통가(IOC)";
    CHECK(Access::history_row(other, date, true).type_ == OrderType::UNKNOWN);
    other["trde_tp"] = "지정가";
    CHECK(Access::history_row(other, date, false).type_ == OrderType::LIMIT);
    CHECK(Access::history_row(other, date, true).time_in_force_ == TimeInForce::DAY);
  }
  SECTION("a cancellation's own row, now a limit row without a price, is nobody's placement") {
    // The demo writes the cancellation's row with the same label and no price.
    auto object = json::parse(cancel).as_object();
    object["ord_uv"] = "0";
    const auto cancelled = Access::history_row(object, date, true);
    CHECK(cancelled.type_ == OrderType::LIMIT);
    CHECK_FALSE(cancelled.price_.has_value());
    REQUIRE(cancelled.ordered_at_);

    runner::OpenInstruction limit;
    limit.entry_.action_ = runner::JournalAction::PLACE;
    limit.entry_.outcome_ = runner::JournalOutcome::PENDING;
    limit.entry_.recorded_at_ = *cancelled.ordered_at_;
    limit.entry_.instrument_ = cancelled.instrument_;
    limit.entry_.side_ = OrderSide::BUY;
    limit.entry_.type_ = OrderType::LIMIT;
    limit.entry_.time_in_force_ = TimeInForce::DAY;
    limit.entry_.session_ = OrderSession::REGULAR;
    limit.entry_.venue_ = cancelled.venue_;
    limit.entry_.quantity_ = Decimal64::parse("10");
    limit.entry_.price_ = Decimal64::parse("221000");
    limit.opened_at_ = limit.entry_.recorded_at_;
    auto market = limit;
    market.entry_.type_ = OrderType::MARKET;
    market.entry_.price_.reset();
    auto unrouted = limit;
    unrouted.entry_.venue_.reset();
    for (const auto& instruction : {limit, market, unrouted}) {
      CHECK_FALSE(runner::row_corresponds(instruction, cancelled, runner::MatchWindow{}));
      CHECK_FALSE(runner::row_might_correspond(instruction, cancelled, runner::MatchWindow{}));
    }
    const auto placed = Access::history_row(json::parse(original).as_object(), date, true);
    CHECK(runner::row_corresponds(limit, placed, runner::MatchWindow{}));
    CHECK_FALSE(
      runner::row_corresponds(
        limit, Access::history_row(json::parse(original).as_object(), date, false), runner::MatchWindow{}
      )
    );
  }
  SECTION("a bare 취소 on a real account is not a completed cancellation") {
    const auto orders = Access::history_rows({original, cancel}, date, false);
    CHECK(orders[0].status_ == OrderStatus::UNKNOWN);
  }
  SECTION("the documented 취소확인 closes it on either server, from a later page too") {
    CHECK(Access::history_rows({original, confirmed}, date, false)[0].status_ == OrderStatus::CANCELED);
    CHECK(Access::history_rows({confirmed, original}, date, true)[1].status_ == OrderStatus::CANCELED);
  }
  SECTION("a partial fill stays the filled quantity") {
    const auto orders = Access::history_rows({row("0013356", "0000000", "일반", "3", "0"), confirmed}, date, false);
    CHECK(orders[0].status_ == OrderStatus::CANCELED);
    CHECK(orders[0].execution_.filled_quantity_ == Decimal64(3, 0));
  }
  SECTION("a cancel that lost to a full fill leaves it filled") {
    const auto orders = Access::history_rows({row("0013356", "0000000", "일반", "10", "0"), confirmed}, date, false);
    CHECK(orders[0].status_ == OrderStatus::FILLED);
  }
  SECTION("a remainder, or none stated, keeps it open") {
    CHECK(
      Access::history_rows({row("0013356", "0000000", "일반", "0", "10"), confirmed}, date, false)[0].status_ !=
      OrderStatus::CANCELED
    );
    CHECK(
      Access::history_rows({row("0013356", "0000000", "일반", "0", ""), confirmed}, date, false)[0].status_ !=
      OrderStatus::CANCELED
    );
  }
  SECTION("an ambiguous or mismatched original is left alone") {
    const auto twice = Access::history_rows({original, original, confirmed}, date, false);
    CHECK(twice[0].status_ != OrderStatus::CANCELED);
    CHECK(twice[1].status_ != OrderStatus::CANCELED);
    const auto sell =
      Access::history_rows({row("0013356", "0000000", "일반", "0", "0", "현금매도"), confirmed}, date, false);
    CHECK(sell[0].status_ != OrderStatus::CANCELED);
  }
}

TEST_CASE("Kiwoom's capability answers are what the adapter can back", "[kiwoom][port]") {
  using Caps = BrokerCaps<kiwoom::KiwoomClient>;
  STATIC_REQUIRE(Caps::has_account_discovery);
  STATIC_REQUIRE_FALSE(Caps::has_client_order_id);
  STATIC_REQUIRE(Caps::has_working_orders);
  STATIC_REQUIRE(Caps::has_amendable_quantity);
  // ka10075's specification documents `ord_stt` as `접수` alone.
  STATIC_REQUIRE_FALSE(Caps::working_orders_state_terminal);
  STATIC_REQUIRE_FALSE(Caps::has_order_by_id);
  STATIC_REQUIRE(Caps::has_partial_cancel);
  STATIC_REQUIRE_FALSE(Caps::history_requires_range);
  STATIC_REQUIRE_FALSE(Caps::has_history_cursor);
  STATIC_REQUIRE_FALSE(Caps::has_history_limit);
  STATIC_REQUIRE(Caps::has_history_symbol_filter);
  STATIC_REQUIRE(Caps::has_depth);
  STATIC_REQUIRE(Caps::has_price_limits);
  STATIC_REQUIRE(Caps::has_trade_prints);
  STATIC_REQUIRE_FALSE(Caps::has_batch_prices);
  STATIC_REQUIRE(Caps::has_buying_power);
  // kt00018 reports trde_able_qty, but the port serves no holdings while the scope is unestablished.
  STATIC_REQUIRE(Caps::sellable_source == SellableSource::NONE);
  STATIC_REQUIRE_FALSE(Caps::has_commission_schedule);
  STATIC_REQUIRE(Caps::has_reference_data);
  STATIC_REQUIRE_FALSE(Caps::has_batch_reference_data);
  STATIC_REQUIRE_FALSE(Caps::has_calendar);
  STATIC_REQUIRE(Caps::supports_interval(BarInterval{1, BarUnit::MINUTE}));
  STATIC_REQUIRE(Caps::supports_interval(BarInterval{1, BarUnit::YEAR}));

  STATIC_REQUIRE(BrokerCaps<kis::KisClient>::history_requires_range);
  STATIC_REQUIRE(BrokerCaps<kis::KisClient>::has_calendar);
  STATIC_REQUIRE(BrokerCaps<tossinvest::TossClient>::has_calendar);
}

TEST_CASE("both Kiwoom clients share one broker tag", "[kiwoom][port]") {
  STATIC_REQUIRE(
    std::is_same_v<BrokerTraits<kiwoom::KiwoomClient>::BrokerTag, BrokerTraits<kiwoom::KiwoomBlockingClient>::BrokerTag>
  );
  STATIC_REQUIRE_FALSE(std::is_same_v<OrderRef<kiwoom::Broker>, OrderRef<kis::Broker>>);
}

TEST_CASE("a Kiwoom session binds an account that carries nothing", "[kiwoom][port]") {
  ssl::context tls(ssl::context::tls_client);
  BlockingSession<kiwoom::KiwoomBlockingClient> session(
    std::make_shared<kiwoom::KiwoomBlockingClient>(tls, kiwoom::KiwoomConfig{}), kiwoom::KiwoomAccount{}
  );
  CHECK(session.broker_name() == "kiwoom");
  // A Kiwoom credential is its account.
  CHECK(session.account() == kiwoom::KiwoomAccount{});
}

TEST_CASE("a calendar request to Kiwoom is refused rather than answered", "[kiwoom][port]") {
  using Traits = BrokerTraits<kiwoom::KiwoomClient>;
  const auto refusal = Traits::validate_calendar(Country::KR, std::nullopt);
  REQUIRE(refusal);
  CHECK(refusal->broker_code_ == "calendar_unsupported");
  CHECK_FALSE(refusal->reached_broker_);
}

TEST_CASE("a Kiwoom minute series is stamped at the start of each minute", "[kiwoom][bars]") {
  // ka10080's cntr_tm is "봉의 시작시간": a session's first rows are 08:00:00 and 09:00:00.
  BarQuery query;
  query.instrument_ = samsung();
  query.interval_ = BarInterval{1, BarUnit::MINUTE};
  query.count_ = 3;
  const auto series = kiwoom::KiwoomClientTestAccess::walk(query, {{3, std::nullopt}});
  REQUIRE(series);
  CHECK(series.value().stamp_ == BarStamp::OPEN);
}

TEST_CASE("a bar walk reports a cursor exactly when it can be acted on", "[kiwoom][bars]") {
  BarQuery query;
  query.instrument_ = samsung();
  query.interval_ = BarInterval{1, BarUnit::DAY};
  query.count_ = 6;

  // Satisfied by two pages of three, while Kiwoom still offers more.
  const auto satisfied =
    kiwoom::KiwoomClientTestAccess::walk(query, {{3, std::string("page-2")}, {3, std::string("page-3")}});
  REQUIRE(satisfied);
  CHECK(satisfied.value().bars_.size() == 6);
  REQUIRE(satisfied.value().next_cursor_);
  CHECK(*satisfied.value().next_cursor_ == format_iso8601_utc(satisfied.value().bars_.front().timestamp_));
  CHECK(satisfied.value().bars_.front().timestamp_ < satisfied.value().bars_.back().timestamp_);
  CHECK(satisfied.value().stamp_ == BarStamp::OPEN);

  const auto exhausted = kiwoom::KiwoomClientTestAccess::walk(query, {{3, std::string("page-2")}, {2, std::nullopt}});
  REQUIRE(exhausted);
  CHECK(exhausted.value().bars_.size() == 5);
  CHECK_FALSE(exhausted.value().next_cursor_);

  // A page that adds nothing while Kiwoom still offers more.
  const auto stalled = kiwoom::KiwoomClientTestAccess::walk(
    query, {{2, std::string("page-2")}, {0, std::string("page-3")}, {9, std::string("page-4")}}
  );
  REQUIRE_FALSE(stalled);
  CHECK(stalled.error().broker_code_ == "incomplete_listing");

  // Another page offered with no key to ask for it.
  const auto keyless = kiwoom::KiwoomClientTestAccess::walk(query, {{2, std::string("page-2")}, {2, std::string()}});
  REQUIRE_FALSE(keyless);
  CHECK(keyless.error().broker_code_ == "incomplete_listing");

  const auto trimmed = kiwoom::KiwoomClientTestAccess::walk(query, {{10, std::nullopt}});
  REQUIRE(trimmed);
  CHECK(trimmed.value().bars_.size() == 6);

  CHECK(trimmed.value().adjusted_);
  query.adjusted_ = false;
  const auto raw = kiwoom::KiwoomClientTestAccess::walk(query, {{10, std::nullopt}});
  REQUIRE(raw);
  CHECK_FALSE(raw.value().adjusted_);
  query.adjusted_ = true;
}

TEST_CASE("a modification with no resting shape is refused", "[kiwoom][orders]") {
  // `OrderShape::type_` defaults to LIMIT, so a hand-built instruction cannot leave the basis unstated.
  using Traits = BrokerTraits<kiwoom::KiwoomClient>;
  OrderRef<kiwoom::Broker> ref;
  ref.primary_ = "0000069";
  ref.secondary_ = "005930";

  AmendInstruction bare;
  bare.quantity_ = Decimal64(3, 0);
  bare.venue_ = Venue::KRX;
  bare.shape_ = OrderShape(OrderType::LIMIT, Decimal64(71000, 0));
  const auto refused = Traits::to_replacement(ref, bare);
  REQUIRE_FALSE(refused);
  CHECK(refused.error().broker_code_ == "incomplete_shape");
  CHECK_FALSE(refused.error().reached_broker_);

  AmendInstruction cancel;
  cancel.quantity_ = Decimal64(3, 0);
  cancel.venue_ = Venue::KRX;
  const auto accepted = Traits::to_cancellation(ref, cancel);
  REQUIRE(accepted);
  CHECK(accepted.value().quantity_ == Decimal64(3, 0));
  CHECK_FALSE(accepted.value().price_);

  AmendInstruction basis;
  basis.quantity_ = Decimal64(3, 0);
  basis.venue_ = Venue::KRX;
  basis.shape_ = OrderShape(OrderType::LIMIT, Decimal64(71000, 0), TimeInForce::DAY, OrderSession::REGULAR);
  basis.resting_ = OrderShape(OrderType::BEST_LIMIT, std::nullopt, TimeInForce::DAY, OrderSession::REGULAR);
  const auto wrong_basis = Traits::to_replacement(ref, basis);
  REQUIRE_FALSE(wrong_basis);
  CHECK(wrong_basis.error().broker_code_ == "shape_change_unsupported");
  CHECK(wrong_basis.error().message_.find("price basis") != std::string::npos);
}

TEST_CASE("a row whose side cannot be read fails the listing", "[kiwoom][orders]") {
  // `OrderSide` has no unknown member; its default is BUY.
  const auto unreadable =
    json::parse(
      R"({"ord_no":"0000069","stk_cd":"005930","ord_stt":"접수","stk_nm":"삼성전자",
        "ord_qty":"1","ord_pric":"0","oso_qty":"1","io_tp_nm":"장내이체","trde_tp":"보통",
        "tm":"154113","cntr_qty":"0","stex_tp":"1"})"
    )
      .as_object();
  CHECK_THROWS(kiwoom::KiwoomClientTestAccess::open_order(unreadable));

  // Every spelling the two listings document.
  for (
    const char* label :
    {"+매수", "-매도", "매수", "매도", "현금매수", "현금매도", "융자매수", "융자매도", "매수정정", "매도취소",
      "매수신용"}
  ) {
    INFO(label);
    CHECK(kiwoom::normalized_order_side(label).has_value());
  }
  CHECK(*kiwoom::normalized_order_side("현금매도") == OrderSide::SELL);
  CHECK(*kiwoom::normalized_order_side("매수정정") == OrderSide::BUY);
}

TEST_CASE("all remaining is Kiwoom's own zero, not a quantity read from a listing", "[kiwoom][orders]") {
  // kt10002 and kt10003 document a quantity of 0 as all that remains (잔량 전부).
  using Traits = BrokerTraits<kiwoom::KiwoomClient>;
  OrderRef<kiwoom::Broker> ref;
  ref.primary_ = "0000069";
  ref.secondary_ = "005930";

  AmendInstruction everything;
  everything.venue_ = Venue::KRX;
  everything.all_remaining_ = true;
  const auto converted = Traits::to_cancellation(ref, everything);
  REQUIRE(converted);
  CHECK(converted.value().quantity_ == Decimal64());

  ClientFixture fixture;
  const auto request = kiwoom::KiwoomClientTestAccess::amend_request(*fixture.client_, converted.value(), true);
  CHECK(body_of(request).at("cncl_qty").as_string() == "0");
  CHECK_FALSE(kiwoom::KiwoomClientTestAccess::validate_amendment(converted.value(), true));

  OrderRequest nothing;
  nothing.instrument_ = samsung();
  nothing.type_ = OrderType::MARKET;
  nothing.venue_ = Venue::KRX;
  nothing.quantity_ = Decimal64();
  std::string code;
  const auto refused = kiwoom::KiwoomClientTestAccess::validate_order(nothing, code);
  REQUIRE(refused);
  CHECK(refused->broker_code_ == "invalid_quantity");

  // Neither all_remaining_ nor a quantity.
  AmendInstruction bare;
  bare.venue_ = Venue::KRX;
  const auto empty = Traits::to_cancellation(ref, bare);
  REQUIRE_FALSE(empty);
  CHECK(empty.error().broker_code_ == "quantity_required");
}

TEST_CASE("a listing that stops with pages remaining is refused, not returned", "[kiwoom][paging]") {
  using Access = kiwoom::KiwoomClientTestAccess;
  std::string key;
  int pages = 0;

  // No further page offered.
  CHECK(Access::page_step(key, pages, true, std::nullopt) == Access::kFinish);
  CHECK(key.empty());

  // Another page offered, and this one grew.
  pages = 0;
  CHECK(Access::page_step(key, pages, true, std::string("page-2")) == Access::kContinue);
  CHECK(key == "page-2");

  // Another page offered, and this one added nothing.
  pages = 0;
  key.clear();
  CHECK(Access::page_step(key, pages, false, std::string("page-2")) == Access::kIncomplete);

  // The page budget is reached while Kiwoom still offers more.
  pages = 49;
  key.clear();
  CHECK(Access::page_step(key, pages, true, std::string("page-51")) == Access::kIncomplete);
  CHECK(pages == 50);

  // Another page offered with no key for it.
  pages = 0;
  key.clear();
  CHECK(Access::page_step(key, pages, true, std::string()) == Access::kIncomplete);
  CHECK(key.empty());

  const auto error = Access::incomplete("holdings", 50);
  CHECK(error.category_ == ErrorCategory::PROTOCOL);
  CHECK(error.broker_code_ == "incomplete_listing");
  CHECK(error.reached_broker_);
  CHECK(error.message_.find("holdings") != std::string::npos);
}

TEST_CASE("the shape table is the codes Kiwoom publishes, and only those", "[kiwoom][orders]") {
  // Transcribed from `kt10000.requestIo.trde_tp.desc`, not read from the table under test.
  static constexpr std::pair<const char*, const char*> kPublished[] = {
    {"0", "보통"},
    {"3", "시장가"},
    {"5", "조건부지정가"},
    {"81", "장마감후시간외"},
    {"61", "장시작전시간외"},
    {"6", "최유리지정가"},
    {"7", "최우선지정가"},
    {"10", "보통(IOC)"},
    {"13", "시장가(IOC)"},
    {"16", "최유리(IOC)"},
    {"20", "보통(FOK)"},
    {"23", "시장가(FOK)"},
    {"26", "최유리(FOK)"},
    {"28", "스톱지정가"},
    {"29", "중간가"},
    {"30", "중간가(IOC)"},
    {"31", "중간가(FOK)"},
    {"40", "보통(GTP)"},
    {"46", "최유리(GTP)"},
    {"47", "최우선(GTP)"},
  };
  static_assert(sizeof(kPublished) / sizeof(kPublished[0]) == 20, "kt10000 publishes 20 codes");

  for (const auto& published : kPublished) {
    INFO(published.first << ' ' << published.second);
    const auto* by_code = kiwoom::shape_by_code(published.first);
    REQUIRE(by_code != nullptr);
    CHECK(std::string_view(by_code->name_) == published.second);
    CHECK(kiwoom::shape_by_name(published.second) == by_code);
  }

  // `시간외단일가` is the one row with no code.
  int coded = 0;
  int codeless = 0;
  for (const auto& row : kiwoom::kOrderShapes) {
    if (row.code_ == nullptr) {
      ++codeless;
      CHECK_FALSE(row.requestable_);
      continue;
    }
    ++coded;
    bool published = false;
    for (const auto& entry : kPublished) {
      published = published || std::string_view(row.code_) == entry.first;
    }
    INFO("table code " << row.code_);
    CHECK(published);
  }
  CHECK(coded == 20);
  CHECK(codeless == 1);
}

TEST_CASE("each interval the client serves has its own chart", "[kiwoom][bars]") {
  std::set<std::string_view> charts;
  std::set<std::string_view> fields;
  for (const auto interval : kiwoom::served_intervals) {
    INFO(bar_interval_name(interval));
    CHECK_FALSE(kiwoom::unsupported_bar_interval(interval));
    const auto chart = kiwoom::chart_of(interval.unit());
    CHECK(*chart.api_id_ != '\0');
    CHECK(charts.insert(chart.api_id_).second);
    CHECK(fields.insert(chart.rows_field_).second);
  }
  CHECK(std::string_view(kiwoom::chart_of(BarUnit::WEEK).api_id_) == "ka10082");
  CHECK(std::string_view(kiwoom::chart_of(BarUnit::WEEK).rows_field_) == "stk_stk_pole_chart_qry");
  CHECK(std::string_view(kiwoom::chart_of(BarUnit::YEAR).api_id_) == "ka10094");
  // Kiwoom serves it through ka10080's tic_scope, but how it stamps the rows is not established.
  const auto refused = kiwoom::unsupported_bar_interval({5, BarUnit::MINUTE});
  REQUIRE(refused);
  CHECK(refused->broker_code_ == "unsupported_interval");
  CHECK_FALSE(refused->reached_broker_);
}

TEST_CASE("a priced limit order can be cancelled through the runner's own helper", "[kiwoom][orders]") {
  // `cancel_all` copies the resting order's whole shape, its price included.
  using Traits = BrokerTraits<kiwoom::KiwoomClient>;

  WorkingOrder<kiwoom::Broker> working;
  working.ref_ = OrderRef<kiwoom::Broker>{"0000069", "005930"};
  working.order_.instrument_ = samsung();
  working.order_.type_ = OrderType::LIMIT;
  working.order_.time_in_force_ = TimeInForce::DAY;
  working.order_.session_ = OrderSession::REGULAR;
  working.order_.venue_ = Venue::KRX;
  working.order_.price_ = Decimal64(70000, 0);
  working.order_.quantity_ = Decimal64(10, 0);
  working.amendable_quantity_ = Decimal64(7, 0);

  const auto withdraw = Traits::to_cancellation(working.ref_, cancel_all(working));
  REQUIRE(withdraw);
  // Kiwoom's zero for all that remains, not the 7 the listing reported.
  CHECK(withdraw.value().quantity_ == Decimal64());
  CHECK(withdraw.value().order_.symbol_ == "005930");
  CHECK_FALSE(withdraw.value().price_);

  const auto partial = Traits::to_cancellation(working.ref_, cancel_quantity(working, Decimal64(3, 0)));
  REQUIRE(partial);
  CHECK(partial.value().quantity_ == Decimal64(3, 0));

  WorkingOrder<kiwoom::Broker> unpriced = working;
  unpriced.order_.type_ = OrderType::MARKET;
  unpriced.order_.price_.reset();
  CHECK(Traits::to_cancellation(unpriced.ref_, cancel_all(unpriced)));

  auto repricing = cancel_all(working);
  repricing.shape_.price_ = Decimal64(71000, 0);
  const auto refused = Traits::to_cancellation(working.ref_, repricing);
  REQUIRE_FALSE(refused);
  CHECK(refused.error().broker_code_ == "price_on_cancellation");

  // A price stated with no resting shape to compare it with.
  AmendInstruction bare;
  bare.venue_ = Venue::KRX;
  bare.quantity_ = Decimal64(3, 0);
  bare.shape_ = OrderShape(OrderType::LIMIT, Decimal64(70000, 0));
  const auto unknown = Traits::to_cancellation(working.ref_, bare);
  REQUIRE_FALSE(unknown);
  CHECK(unknown.error().broker_code_ == "price_on_cancellation");
}

TEST_CASE("the two holdings assertions are independent of each other", "[kiwoom][holdings]") {
  // kt00018 does not tie `rmnd_qty`'s scope to `trde_able_qty`'s.
  using Access = kiwoom::KiwoomClientTestAccess;

  const auto unstated = Access::holdings_sellable_basis(kiwoom::KiwoomSellableScope::UNSPECIFIED);
  CHECK(unstated.coverage_ == SellableBasis::Coverage::UNESTABLISHED);
  CHECK_FALSE(unstated.is_enforceable());

  const auto stated = Access::holdings_sellable_basis(kiwoom::KiwoomSellableScope::WHOLE_HOLDING);
  CHECK(stated.coverage_ == SellableBasis::Coverage::WHOLE_HOLDING);
  CHECK(stated.is_enforceable());

  CHECK_FALSE(unstated.verified_);
  CHECK_FALSE(stated.verified_);

  CHECK(unstated.resting_ == SellableBasis::RestingTreatment::DEDUCT);
  CHECK(stated.resting_ == SellableBasis::RestingTreatment::DEDUCT);

  kiwoom::KiwoomConfig fresh;
  CHECK(fresh.holdings_position_scope_ == kiwoom::KiwoomPositionScope::UNSPECIFIED);
  CHECK(fresh.holdings_sellable_scope_ == kiwoom::KiwoomSellableScope::UNSPECIFIED);
}

TEST_CASE("the normalized holdings verb refuses while its scope is unestablished", "[kiwoom][holdings]") {
  ssl::context tls(ssl::context::tls_client);
  kiwoom::KiwoomConfig config;
  config.holdings_venue_ = Venue::KRX;
  BlockingSession<kiwoom::KiwoomBlockingClient> session(
    std::make_shared<kiwoom::KiwoomBlockingClient>(tls, config), kiwoom::KiwoomAccount{}
  );

  const auto refused = session.holdings();
  REQUIRE_FALSE(refused);
  CHECK(refused.error().broker_code_ == "holdings_scope_unestablished");
  CHECK(refused.error().category_ == ErrorCategory::INVALID_ARGUMENT);
  CHECK_FALSE(refused.error().reached_broker_);
  CHECK(refused.error().message_.find("session.client().holdings()") != std::string::npos);

  STATIC_REQUIRE(BrokerCaps<kiwoom::KiwoomBlockingClient>::sellable_source == SellableSource::NONE);

  kiwoom::KiwoomConfig unstated;
  ClientFixture silent(unstated);
  REQUIRE(kiwoom::KiwoomClientTestAccess::holdings_venue(*silent.client_));
}

TEST_CASE("an unreadable risk quantity fails the row rather than reading as zero", "[kiwoom][parsing]") {
  const auto holding = [](const char* quantity) {
    const std::string before = R"({"tot_pur_amt":"0","tot_evlt_amt":"0","tot_evlt_pl":"0",
          "acnt_evlt_remn_indv_tot":[{"stk_cd":"A005930","rmnd_qty":")";
    return before + quantity +
      R"(","trde_able_qty":"3","pur_pric":"124500","cur_prc":"59000","pur_amt":"373500",
          "evlt_amt":"177000","evltv_prft":"-196888"}]})";
  };

  for (const char* unreadable : {"garbled", "", "3 shares", "--3"}) {
    INFO("rmnd_qty " << unreadable);
    HoldingsSnapshot snapshot;
    bool seen = false;
    CHECK_THROWS(
      kiwoom::KiwoomClientTestAccess::holdings_page(snapshot, seen, json::parse(holding(unreadable)).as_object())
    );
  }

  HoldingsSnapshot empty;
  bool seen = false;
  CHECK_NOTHROW(
    kiwoom::KiwoomClientTestAccess::holdings_page(empty, seen, json::parse(holding("000000000000000")).as_object())
  );
  REQUIRE(empty.positions_.size() == 1);
  CHECK(empty.positions_.front().quantity_ == Decimal64());

  // A row with the quantity and none of the reporting figures.
  HoldingsSnapshot sparse;
  bool sparse_seen = false;
  CHECK_NOTHROW(
    kiwoom::KiwoomClientTestAccess::holdings_page(
      sparse, sparse_seen,
      json::parse(R"({"acnt_evlt_remn_indv_tot":[{"stk_cd":"A005930","rmnd_qty":"3","trde_able_qty":"3"}]})")
        .as_object()
    )
  );
  REQUIRE(sparse.positions_.size() == 1);
  CHECK(sparse.positions_.front().quantity_ == Decimal64(3, 0));
  CHECK(sparse.positions_.front().sellable_quantity_ == Decimal64(3, 0));
  CHECK(sparse.positions_.front().market_value_.amount_ == Decimal64());
  CHECK(sparse.totals_.size() == 1);

  const auto order = [](const char* quantity, const char* filled) {
    return std::string(R"({"ord_no":"0000069","stk_cd":"005930","ord_stt":"접수","stk_nm":"삼성전자","ord_qty":")") +
      quantity + R"(","ord_pric":"70000","oso_qty":"7","io_tp_nm":"+매수","trde_tp":"보통",
          "tm":"154113","cntr_qty":")" +
      filled + R"(","stex_tp":"1"})";
  };
  CHECK_THROWS(kiwoom::KiwoomClientTestAccess::open_order(json::parse(order("garbled", "3")).as_object()));
  CHECK_THROWS(kiwoom::KiwoomClientTestAccess::open_order(json::parse(order("10", "garbled")).as_object()));
  const auto readable = kiwoom::KiwoomClientTestAccess::open_order(json::parse(order("10", "3")).as_object());
  CHECK(readable.order_.quantity_ == Decimal64(10, 0));
  CHECK(readable.order_.execution_.filled_quantity_ == Decimal64(3, 0));
}

TEST_CASE("a placement is refused while the holdings scope is unestablished", "[kiwoom][orders]") {
  using Traits = BrokerTraits<kiwoom::KiwoomClient>;

  OrderRequest order;
  order.instrument_ = samsung();
  order.side_ = OrderSide::BUY;
  order.type_ = OrderType::LIMIT;
  order.venue_ = Venue::KRX;
  order.quantity_ = Decimal64(10, 0);
  order.price_ = Decimal64(70000, 0);

  std::string code;
  const auto direct = kiwoom::KiwoomClientTestAccess::validate_order(order, code);
  REQUIRE(direct);
  CHECK(direct->broker_code_ == "holdings_scope_unestablished");
  CHECK(direct->category_ == ErrorCategory::INVALID_ARGUMENT);
  CHECK_FALSE(direct->reached_broker_);

  // The port's own check refuses only an idempotency key, which Kiwoom does not take.
  CHECK_FALSE(Traits::validate_place(order));
  OrderRequest keyed = order;
  keyed.client_order_id_ = "abc";
  const auto through_port = Traits::validate_place(keyed);
  REQUIRE(through_port);
  CHECK(through_port->broker_code_ == "client_order_id_unsupported");

  // An order that names no venue hears about that first.
  OrderRequest unrouted = order;
  unrouted.venue_ = Venue::UNSPECIFIED;
  const auto own_mistake = kiwoom::KiwoomClientTestAccess::validate_order(unrouted, code);
  REQUIRE(own_mistake);
  CHECK(own_mistake->broker_code_ == "venue_required");

  WorkingOrder<kiwoom::Broker> working;
  working.ref_ = OrderRef<kiwoom::Broker>{"0000069", "005930"};
  working.order_.instrument_ = samsung();
  working.order_.type_ = OrderType::LIMIT;
  working.order_.time_in_force_ = TimeInForce::DAY;
  working.order_.session_ = OrderSession::REGULAR;
  working.order_.venue_ = Venue::KRX;
  working.order_.price_ = Decimal64(70000, 0);
  working.amendable_quantity_ = Decimal64(7, 0);

  CHECK(Traits::to_cancellation(working.ref_, cancel_all(working)));
  kiwoom::KiwoomAmendment amendment;
  amendment.order_ = kiwoom::KiwoomOrderRef{"0000069", "005930"};
  amendment.venue_ = Venue::KRX;
  amendment.quantity_ = Decimal64(3, 0);
  CHECK_FALSE(kiwoom::KiwoomClientTestAccess::validate_amendment(amendment, true));
}

TEST_CASE("a reprice is refused while the holdings scope is unestablished", "[kiwoom][orders]") {
  // A reprice can move a resting buy to a fillable price.
  using Traits = BrokerTraits<kiwoom::KiwoomClient>;

  WorkingOrder<kiwoom::Broker> working;
  working.ref_ = OrderRef<kiwoom::Broker>{"0000069", "005930"};
  working.order_.instrument_ = samsung();
  working.order_.type_ = OrderType::LIMIT;
  working.order_.time_in_force_ = TimeInForce::DAY;
  working.order_.session_ = OrderSession::REGULAR;
  working.order_.venue_ = Venue::KRX;
  working.order_.price_ = Decimal64(70000, 0);
  working.amendable_quantity_ = Decimal64(7, 0);

  const auto converted = Traits::to_replacement(working.ref_, reprice(working, Decimal64(71000, 0)));
  REQUIRE(converted);
  const auto refused = kiwoom::KiwoomClientTestAccess::validate_amendment(converted.value(), false);
  REQUIRE(refused);
  CHECK(refused->broker_code_ == "holdings_scope_unestablished");
  CHECK_FALSE(refused->reached_broker_);

  const auto withdraw = Traits::to_cancellation(working.ref_, cancel_all(working));
  REQUIRE(withdraw);
  CHECK_FALSE(kiwoom::KiwoomClientTestAccess::validate_amendment(withdraw.value(), true));

  const auto partial = Traits::to_cancellation(working.ref_, cancel_quantity(working, Decimal64(3, 0)));
  REQUIRE(partial);
  CHECK_FALSE(kiwoom::KiwoomClientTestAccess::validate_amendment(partial.value(), true));

  // An amendment without its symbol.
  kiwoom::KiwoomAmendment nameless;
  nameless.order_ = kiwoom::KiwoomOrderRef{"0000069", ""};
  nameless.venue_ = Venue::KRX;
  nameless.quantity_ = Decimal64(3, 0);
  const auto own_mistake = kiwoom::KiwoomClientTestAccess::validate_amendment(nameless, false);
  REQUIRE(own_mistake);
  CHECK(own_mistake->broker_code_ == "invalid_order_reference");
}

TEST_CASE("a cancellation refuses a trigger it cannot carry", "[kiwoom][orders]") {
  // Reachable only through `session.client()`: the normalized helpers never set the trigger.
  kiwoom::KiwoomAmendment amendment;
  amendment.order_ = kiwoom::KiwoomOrderRef{"0000069", "005930"};
  amendment.venue_ = Venue::KRX;
  amendment.quantity_ = Decimal64(3, 0);
  amendment.condition_price_ = Decimal64(69000, 0);

  const auto refused = kiwoom::KiwoomClientTestAccess::validate_amendment(amendment, true);
  REQUIRE(refused);
  CHECK(refused->broker_code_ == "invalid_condition_price");
  CHECK_FALSE(refused->reached_broker_);

  ClientFixture fixture;
  const auto request = kiwoom::KiwoomClientTestAccess::amend_request(*fixture.client_, amendment, true);
  const auto body = body_of(request);
  CHECK_FALSE(body.contains("mdfy_cond_uv"));
  CHECK_FALSE(body.contains("cond_uv"));

  amendment.condition_price_.reset();
  CHECK_FALSE(kiwoom::KiwoomClientTestAccess::validate_amendment(amendment, true));
}

TEST_CASE("a cancellation refuses every shape change it cannot carry", "[kiwoom][orders]") {
  using Traits = BrokerTraits<kiwoom::KiwoomClient>;

  WorkingOrder<kiwoom::Broker> working;
  working.ref_ = OrderRef<kiwoom::Broker>{"0000069", "005930"};
  working.order_.instrument_ = samsung();
  working.order_.type_ = OrderType::LIMIT;
  working.order_.time_in_force_ = TimeInForce::DAY;
  working.order_.session_ = OrderSession::REGULAR;
  working.order_.venue_ = Venue::KRX;
  working.order_.price_ = Decimal64(70000, 0);
  working.amendable_quantity_ = Decimal64(7, 0);

  // `cancel_all` copies the resting shape into both halves.
  REQUIRE(Traits::to_cancellation(working.ref_, cancel_all(working)));
  REQUIRE(Traits::to_cancellation(working.ref_, cancel_quantity(working, Decimal64(3, 0))));

  auto condition = cancel_all(working);
  condition.shape_.time_in_force_ = TimeInForce::FILL_OR_KILL;
  auto refused = Traits::to_cancellation(working.ref_, condition);
  REQUIRE_FALSE(refused);
  CHECK(refused.error().broker_code_ == "shape_change_unsupported");
  CHECK(refused.error().message_.find("validity condition") != std::string::npos);

  auto session = cancel_all(working);
  session.shape_.session_ = OrderSession::AFTER_HOURS;
  refused = Traits::to_cancellation(working.ref_, session);
  REQUIRE_FALSE(refused);
  CHECK(refused.error().message_.find("session") != std::string::npos);

  auto basis = cancel_all(working);
  basis.shape_.type_ = OrderType::MARKET;
  refused = Traits::to_cancellation(working.ref_, basis);
  REQUIRE_FALSE(refused);
  CHECK(refused.error().message_.find("price basis") != std::string::npos);

  // A condition with no resting shape to compare it with.
  AmendInstruction bare;
  bare.venue_ = Venue::KRX;
  bare.quantity_ = Decimal64(3, 0);
  bare.shape_.time_in_force_ = TimeInForce::IMMEDIATE_OR_CANCEL;
  refused = Traits::to_cancellation(working.ref_, bare);
  REQUIRE_FALSE(refused);
  CHECK(refused.error().broker_code_ == "shape_change_unsupported");

  // States nothing: `type_` defaults to `LIMIT`.
  AmendInstruction plain;
  plain.venue_ = Venue::KRX;
  plain.quantity_ = Decimal64(3, 0);
  CHECK(Traits::to_cancellation(working.ref_, plain));

  // Differs from the default, so it is stated.
  AmendInstruction stated = plain;
  stated.shape_.type_ = OrderType::MARKET;
  refused = Traits::to_cancellation(working.ref_, stated);
  REQUIRE_FALSE(refused);
  CHECK(refused.error().broker_code_ == "shape_change_unsupported");
  CHECK(refused.error().message_.find("price basis") != std::string::npos);
}

TEST_CASE("a row with nothing outstanding keeps the status the broker stated", "[kiwoom][orders]") {
  const auto settled = kiwoom::KiwoomClientTestAccess::open_order(
    json::parse(
      R"({"ord_no":"0000069","stk_cd":"005930","ord_stt":"체결","stk_nm":"삼성전자",
          "ord_qty":"10","ord_pric":"70000","oso_qty":"0","orig_ord_no":"0000068",
          "io_tp_nm":"-매도","trde_tp":"보통","tm":"154113","cntr_qty":"10","stex_tp":"1"})"
    )
      .as_object()
  );
  CHECK(settled.order_.status_ == OrderStatus::FILLED);
}

TEST_CASE("an unfilled row that states nothing has filled reports pending", "[kiwoom][orders]") {
  const auto untouched = kiwoom::KiwoomClientTestAccess::open_order(
    json::parse(
      R"({"ord_no":"0000069","stk_cd":"005930","ord_stt":"취소","stk_nm":"삼성전자",
          "ord_qty":"10","ord_pric":"70000","oso_qty":"10","orig_ord_no":"0000068",
          "io_tp_nm":"+매수","trde_tp":"보통","tm":"154113","cntr_qty":"0","stex_tp":"1"})"
    )
      .as_object()
  );
  CHECK(untouched.order_.status_ == OrderStatus::PENDING);
}

TEST_CASE("Kiwoom places, amends and reads back a stop-limit order's trigger", "[kiwoom][trigger]") {
  using Traits = BrokerTraits<kiwoom::KiwoomClient>;
  ClientFixture fixture;

  OrderRequest stop;
  stop.instrument_ = samsung();
  stop.side_ = OrderSide::SELL;
  stop.type_ = OrderType::STOP_LIMIT;
  stop.venue_ = Venue::KRX;
  stop.quantity_ = Decimal64(10, 0);
  stop.price_ = Decimal64(69000, 0);
  stop.trigger_price_ = Decimal64(69500, 0);

  SECTION("28 is composed, and the trigger goes in cond_uv") {
    std::string code;
    // A settled holdings scope, so the only refusals possible are about the order itself.
    REQUIRE_FALSE(
      kiwoom::KiwoomClientTestAccess::validate_order(stop, code, kiwoom::KiwoomPositionScope::VALUATION_ONLY)
    );
    CHECK(code == "28");
    const auto body =
      json::parse(kiwoom::KiwoomClientTestAccess::place_request(*fixture.client_, stop, code).body_).as_object();
    CHECK(body.at("trde_tp").as_string() == "28");
    CHECK(body.at("ord_uv").as_string() == "69000");
    CHECK(body.at("cond_uv").as_string() == "69500");
  }

  SECTION("every other body keeps its empty cond_uv") {
    auto limit = stop;
    limit.type_ = OrderType::LIMIT;
    limit.trigger_price_.reset();
    const auto body =
      json::parse(kiwoom::KiwoomClientTestAccess::place_request(*fixture.client_, limit, "0").body_).as_object();
    CHECK(body.at("cond_uv").as_string() == "");
  }

  SECTION("a trigger the order cannot carry, or a stop without one, is refused before I/O") {
    const auto refused = [](OrderRequest order) {
      std::string code;
      const auto error =
        kiwoom::KiwoomClientTestAccess::validate_order(order, code, kiwoom::KiwoomPositionScope::VALUATION_ONLY);
      REQUIRE(error);
      CHECK(error->broker_code_ == "invalid_trigger_price");
      CHECK_FALSE(error->reached_broker_);
    };
    auto missing = stop;
    missing.trigger_price_.reset();
    refused(missing);
    auto on_limit = stop;
    on_limit.type_ = OrderType::LIMIT;
    refused(on_limit);
    for (const auto* value : {"0", "-69500", "69500.5"}) {
      auto bad = stop;
      bad.trigger_price_ = Decimal64::parse(value);
      INFO("trigger " << value);
      refused(bad);
    }
  }

  WorkingOrder<kiwoom::Broker> working;
  working.ref_.primary_ = "0000069";
  working.ref_.secondary_ = "005930";
  working.order_.type_ = OrderType::STOP_LIMIT;
  working.order_.time_in_force_ = TimeInForce::DAY;
  working.order_.session_ = OrderSession::REGULAR;
  working.order_.venue_ = Venue::KRX;
  working.order_.price_ = Decimal64(69000, 0);
  working.order_.trigger_price_ = Decimal64(69500, 0);
  working.amendable_quantity_ = Decimal64(10, 0);

  SECTION("a reprice restates the trigger in mdfy_cond_uv rather than sending it empty") {
    auto amendment = Traits::to_replacement(working.ref_, reprice(working, Decimal64(68000, 0)));
    REQUIRE(amendment);
    CHECK(amendment.value().condition_price_ == Decimal64(69500, 0));
    const auto body =
      json::parse(kiwoom::KiwoomClientTestAccess::amend_request(*fixture.client_, amendment.value(), false).body_)
        .as_object();
    CHECK(body.at("mdfy_uv").as_string() == "68000");
    CHECK(body.at("mdfy_cond_uv").as_string() == "69500");
  }

  SECTION("a stated trigger is sent as the new one") {
    auto amendment = Traits::to_replacement(
      working.ref_,
      replace_with(
        working, OrderShape{OrderType::STOP_LIMIT, Decimal64(69000, 0), std::nullopt, std::nullopt, Decimal64(69800, 0)}
      )
    );
    REQUIRE(amendment);
    CHECK(amendment.value().condition_price_ == Decimal64(69800, 0));
  }

  SECTION("a stop is withdrawn by cancel_all, which carries no trigger to kt10003") {
    // `cancel_all` restates the resting trigger.
    auto amendment = Traits::to_cancellation(working.ref_, cancel_all(working));
    REQUIRE(amendment);
    CHECK_FALSE(amendment.value().condition_price_);
    CHECK_FALSE(kiwoom::KiwoomClientTestAccess::validate_amendment(amendment.value(), true));
  }

  SECTION("a cancellation stating a different trigger is refused as a change it cannot make") {
    auto instruction = cancel_all(working);
    instruction.shape_.trigger_price_ = Decimal64(69800, 0);
    const auto amendment = Traits::to_cancellation(working.ref_, instruction);
    REQUIRE_FALSE(amendment);
    CHECK(amendment.error().broker_code_ == "trigger_on_cancellation");
  }

  SECTION("a trigger on a modification of a basis that takes none is refused") {
    auto limit = working;
    limit.order_.type_ = OrderType::LIMIT;
    const auto amendment = Traits::to_replacement(limit.ref_, reprice(limit, Decimal64(68000, 0)));
    REQUIRE_FALSE(amendment);
    CHECK(amendment.error().broker_code_ == "invalid_trigger_price");
  }

  SECTION("the working listing reports the trigger from stop_pric") {
    const auto row = kiwoom::KiwoomClientTestAccess::open_order(
      json::parse(
        R"({"ord_no":"0000069","stk_cd":"005930","ord_stt":"접수","stk_nm":"삼성전자",
          "ord_qty":"10","ord_pric":"69000","oso_qty":"10","orig_ord_no":"0000000",
          "io_tp_nm":"-매도","trde_tp":"스톱지정가","tm":"154113","cntr_qty":"0","stex_tp":"1",
          "stop_pric":"69500"})"
      )
        .as_object()
    );
    CHECK(row.order_.type_ == OrderType::STOP_LIMIT);
    CHECK(row.order_.trigger_price_ == Decimal64(69500, 0));
  }

  SECTION("an ordinary order's zero is not a trigger, and an unreadable one costs only the trigger") {
    const auto plain = kiwoom::KiwoomClientTestAccess::open_order(
      json::parse(
        R"({"ord_no":"0000070","stk_cd":"005930","ord_stt":"접수","stk_nm":"삼성전자",
          "ord_qty":"10","ord_pric":"70000","oso_qty":"10","orig_ord_no":"0000000",
          "io_tp_nm":"+매수","trde_tp":"보통","tm":"154113","cntr_qty":"0","stex_tp":"1",
          "stop_pric":"0"})"
      )
        .as_object()
    );
    CHECK_FALSE(plain.order_.trigger_price_);
    const auto unreadable = kiwoom::KiwoomClientTestAccess::open_order(
      json::parse(
        R"({"ord_no":"0000071","stk_cd":"005930","ord_stt":"접수","stk_nm":"삼성전자",
          "ord_qty":"10","ord_pric":"69000","oso_qty":"10","orig_ord_no":"0000000",
          "io_tp_nm":"-매도","trde_tp":"스톱지정가","tm":"154113","cntr_qty":"0","stex_tp":"1",
          "stop_pric":"69.5.0"})"
      )
        .as_object()
    );
    CHECK(unreadable.order_.type_ == OrderType::STOP_LIMIT);
    CHECK_FALSE(unreadable.order_.trigger_price_);
  }

  SECTION("a positive trigger on a row that is not a stop is recorded, and blocks a modification") {
    // Kiwoom contradicting its own `trde_tp`.
    const auto row = kiwoom::KiwoomClientTestAccess::open_order(
      json::parse(
        R"({"ord_no":"0000072","stk_cd":"005930","ord_stt":"접수","stk_nm":"삼성전자",
          "ord_qty":"10","ord_pric":"70000","oso_qty":"10","orig_ord_no":"0000000",
          "io_tp_nm":"-매도","trde_tp":"보통","tm":"154113","cntr_qty":"0","stex_tp":"1",
          "stop_pric":"69500"})"
      )
        .as_object()
    );
    REQUIRE(row.order_.type_ == OrderType::LIMIT);
    REQUIRE(row.order_.trigger_price_ == Decimal64(69500, 0));

    WorkingOrder<kiwoom::Broker> contradicted;
    contradicted.ref_.primary_ = "0000072";
    contradicted.ref_.secondary_ = "005930";
    contradicted.order_ = row.order_;
    contradicted.order_.venue_ = Venue::KRX;
    contradicted.amendable_quantity_ = row.amendable_quantity_;
    const auto modified = Traits::to_replacement(contradicted.ref_, reprice(contradicted, Decimal64(69000, 0)));
    REQUIRE_FALSE(modified);
    CHECK(modified.error().broker_code_ == "invalid_trigger_price");
    const auto canceled = Traits::to_cancellation(contradicted.ref_, cancel_all(contradicted));
    REQUIRE(canceled);
    CHECK_FALSE(canceled.value().condition_price_);
  }

  SECTION("the history listing reports the trigger from cond_uv") {
    const auto row = kiwoom::KiwoomClientTestAccess::history_row(
      json::parse(
        R"({"ord_no":"0000050","stk_cd":"A005930","trde_tp":"스톱지정가","crd_tp":"보통매매",
            "ord_qty":"0000000010","ord_uv":"0000069000","cnfm_qty":"0000000000","acpt_tp":"접수",
            "rsrv_tp":"","ord_tm":"13:05:43","ori_ord":"0000000","stk_nm":"삼성전자",
            "io_tp_nm":"현금매도","loan_dt":"","cntr_qty":"0000000000","cntr_uv":"0000000000",
            "ord_remnq":"0000000010","comm_ord_tp":"영웅문4","mdfy_cncl":"","cnfm_tm":"",
            "dmst_stex_tp":"KRX","cond_uv":"0000069500"})"
      )
        .as_object(),
      Date{2026, 3, 28}
    );
    CHECK(row.type_ == OrderType::STOP_LIMIT);
    CHECK(row.trigger_price_ == Decimal64(69500, 0));
  }
}

namespace {

/**
 * @brief A 0B row recorded from the Kiwoom demo host; `lost` marks a reconnect instead.
 *
 * No raw frame was kept: frames are rebuilt with the fields the stream reads, in their raw formats.
 */
struct ZeroBRow {
  const char* code;
  const char* clock;
  const char* volume;
  const char* cumulative;
  const char* sells;
  const char* buys;
  const char* sell_count;
  const char* buy_count;
  const char* session;
  bool lost;
};

std::string zero_b_frame(const std::vector<ZeroBRow>& rows) {
  boost::json::array data;
  for (const auto& row : rows) {
    data.push_back(
      boost::json::object{
        {"type", "0B"}, {"name", "주식체결"}, {"item", row.code},
        {"values",
          {{"20", row.clock}, {"15", row.volume}, {"13", row.cumulative}, {"1030", row.sells}, {"1031", row.buys},
            {"1071", row.sell_count}, {"1072", row.buy_count}, {"290", row.session}, {"9081", "KRX"}}}
      }
    );
  }
  return boost::json::serialize(boost::json::object{{"trnm", "REAL"}, {"data", std::move(data)}});
}

} // namespace

TEST_CASE("Kiwoom 0B rows recorded on 2026-12-04 replay into flow", "[kiwoom][trades]") {
  using Traits = BrokerTraits<kiwoom::KiwoomBlockingClient>;
  static_assert(
    std::is_same_v<trade_stream_t<BlockingSession<kiwoom::KiwoomBlockingClient>>, kiwoom::KiwoomTradeStream>
  );
  static_assert(is_trade_stream<kiwoom::KiwoomTradeStream> && !is_trade_stream<kiwoom::KiwoomOrderStream>);
  static_assert(
    std::is_same_v<depth_stream_t<BlockingSession<kiwoom::KiwoomBlockingClient>>, kiwoom::KiwoomDepthStream>
  );
  static_assert(is_depth_stream<kiwoom::KiwoomDepthStream> && is_trade_stream<kiwoom::KiwoomDepthStream>);
  static_assert(!is_depth_stream<kiwoom::KiwoomTradeStream>);
  static_assert(Traits::trade_merges == MergeQualification::CONSTITUENTS_ORDERED);
  static_assert(!Traits::trade_flow_enabled, "enabled only after the 2026-12-04 side dispute is settled");

  // 000815 from its opening print to 09:09 across two reconnects (09:02:56, 09:05:04), a row whose counts moved by 3
  // (09:07:25); 035720's pre-market row (290 = 1) and opening print.
  const std::vector<std::vector<ZeroBRow>> frames{
    {{"035720", "083407", "-29", "29", "29", "0", "1", "0", "1", false}},
    {{"035720", "090013", " 21375", "21404", "29", "0", "1", "0", "2", false},
      {"035720", "090013", "+2372", "23776", "29", "2372", "1", "25", "2", false}},
    {{"000815", "090030", " 5", "5", "0", "0", "0", "0", "2", false}},
    {{"000815", "090035", "-1", "6", "1", "0", "1", "0", "2", false}},
    {{"000815", "090040", "+5", "11", "1", "5", "1", "1", "2", false}},
    {{"", "", "", "", "", "", "", "", "", true}},
    {{"000815", "090302", "-16", "27", "17", "5", "2", "1", "2", false}},
    {{"000815", "090336", "-13", "40", "30", "5", "3", "1", "2", false},
      {"000815", "090336", "-3", "43", "33", "5", "4", "1", "2", false}},
    {{"", "", "", "", "", "", "", "", "", true}},
    {{"000815", "090507", "+1", "127", "41", "81", "7", "23", "2", false}},
    {{"000815", "090541", "+1", "128", "41", "82", "7", "24", "2", false}},
    {{"000815", "090622", "+1", "129", "41", "83", "7", "25", "2", false}},
    {{"000815", "090638", "+5", "134", "41", "88", "7", "26", "2", false}},
    {{"000815", "090656", "-20", "154", "61", "88", "8", "26", "2", false}},
    {{"000815", "090725", "-17", "171", "78", "88", "11", "26", "2", false},
      {"000815", "090725", "-1", "172", "79", "88", "12", "26", "2", false},
      {"000815", "090725", "-1", "173", "80", "88", "13", "26", "2", false},
      {"000815", "090725", "-1", "174", "81", "88", "14", "26", "2", false}},
    {{"000815", "090850", "+1", "175", "81", "89", "14", "27", "2", false}},
    {{"000815", "090852", "+1", "176", "81", "90", "14", "28", "2", false}},
    {{"000815", "090914", "+6", "182", "81", "96", "14", "29", "2", false},
      {"000815", "090914", "-4", "186", "85", "96", "15", "29", "2", false}},
  };
  const Date day{2026, 12, 4};
  const std::vector<InstrumentId> universe{
    InstrumentId{Country::KR, Venue::KRX, "000815"}, InstrumentId{Country::KR, Venue::KRX, "035720"}
  };
  const auto at = [&day](const char* clock) {
    return *kiwoom::detail::seoul_timestamp(day, clock);
  };
  CHECK(strategy::SessionWindow::krx().local_date(at("090850")) == day);

  // Reads a frame's rows into `flow` through the test sink, which the stream itself never uses.
  const auto read = [&day](kiwoom::stream_detail::TradeTape& tape, FlowBuckets& flow, const std::string& frame) {
    const auto value = boost::json::parse(frame);
    tape.read_rows(&value, day, [&flow](const TradeRow& row) {
      flow.add(row);
    });
  };
  // Replays the frames into buckets qualified as the traits say: through the test sink, or as the stream does.
  const auto replay = [&](FlowBuckets& flow, bool sink) {
    flow.set_lanes(universe.size(), Traits::trade_merges);
    kiwoom::stream_detail::TradeTape tape;
    tape.assign(universe, flow);
    CHECK(
      boost::json::parse(tape.request()) ==
      boost::json::parse(
        R"({"trnm":"REG","grp_no":"2","refresh":"1","data":[{"item":["000815","035720"],"type":["0B"]}]})"
      )
    );
    tape.acknowledged();
    for (const auto& frame : frames) {
      if (frame.front().lost) {
        tape.lost();
      } else if (sink) {
        read(tape, flow, zero_b_frame(frame));
      } else {
        const auto value = boost::json::parse(zero_b_frame(frame));
        tape.take(&value, day);
      }
    }
  };

  SECTION("qualified: the auction, both reconnects and the merged row withhold; 09:08 attaches") {
    FlowBuckets flow;
    replay(flow, true);
    CHECK(flow.flow(1, day, at("090000"), Decimal64(51073, 0)).gap_ == FlowGap::AUCTION);
    // ka10080's final KRX bars of 000815 that day.
    const std::vector<std::pair<const char*, FlowGap>> expected{
      {"090000", FlowGap::AUCTION},
      {"090300", FlowGap::BROKEN},
      {"090400", FlowGap::BROKEN},
      {"090500", FlowGap::BROKEN},
      {"090600", FlowGap::AMBIGUOUS},
      {"090700", FlowGap::AMBIGUOUS},
      {"090800", FlowGap::NONE},
      {"090900", FlowGap::NOT_CLOSED},
    };
    const std::vector<std::int64_t> rest{11, 32, 83, 2, 26, 20, 2, 10};
    for (std::size_t index = 0; index < expected.size(); ++index) {
      INFO(expected[index].first);
      const auto verdict = flow.flow(0, day, at(expected[index].first), Decimal64(rest[index], 0));
      CHECK(verdict.gap_ == expected[index].second);
      if (verdict.gap_ == FlowGap::NONE) {
        CHECK(verdict.flow_.buy_ == Decimal64(2, 0));
        CHECK(verdict.flow_.sell_ == Decimal64());
        CHECK(verdict.flow_.unknown_ == Decimal64());
      }
    }
  }

  SECTION("a row outside the regular session is left out: a loss after it finds no chain to break") {
    for (const char* session : {"1", "2"}) {
      FlowBuckets flow;
      flow.set_lanes(universe.size(), Traits::trade_merges);
      kiwoom::stream_detail::TradeTape tape;
      tape.assign(universe, flow);
      tape.acknowledged();
      auto row = frames.front();
      row.front().session = session;
      read(tape, flow, zero_b_frame(row));
      tape.lost();
      INFO(session);
      CHECK(
        flow.flow(1, day, at("083500"), Decimal64()).gap_ ==
        (session == std::string_view("1") ? FlowGap::NOT_CLOSED : FlowGap::BROKEN)
      );
    }
  }

  SECTION("counts out of range flag the row; a clock out of range or a frame that did not parse is a loss") {
    const char* most = "9223372036854775807";
    std::vector<TradeRow> rows;
    const auto collect = [&](kiwoom::stream_detail::TradeTape& tape, FlowBuckets& flow, const ZeroBRow& row) {
      const auto value = boost::json::parse(zero_b_frame({row}));
      tape.read_rows(&value, day, [&](const TradeRow& read) {
        rows.push_back(read);
        flow.add(read);
      });
    };
    const auto fresh = [&](FlowBuckets& flow, kiwoom::stream_detail::TradeTape& tape) {
      flow.set_lanes(universe.size(), Traits::trade_merges);
      tape.assign(universe, flow);
      tape.acknowledged();
    };
    FlowBuckets counted;
    kiwoom::stream_detail::TradeTape counts;
    fresh(counted, counts);
    collect(counts, counted, {"000815", "091030", "+1", "1", "0", "1", "1", most, "2", false}); // the day's first row
    collect(counts, counted, {"035720", "091030", "+1", "1", "0", "1", "0", "0", "2", false});
    collect(counts, counted, {"035720", "091031", "+1", "2", "0", "2", "1", most, "2", false}); // deltas 1 and most
    REQUIRE(rows.size() == 3);
    CHECK(rows[0].may_hold_several_);
    CHECK_FALSE(rows[1].may_hold_several_);
    CHECK(rows[2].may_hold_several_);

    FlowBuckets flow;
    kiwoom::stream_detail::TradeTape tape;
    fresh(flow, tape);
    collect(tape, flow, {"000815", "091030", "+1", "1", "0", "1", "0", "0", "2", false});
    collect(tape, flow, {"035720", "091030", "+1", "1", "0", "1", "0", "0", "2", false});
    // 09:60:01 is not read as 10:00:01: a loss on its lane alone.
    collect(tape, flow, {"035720", "096001", "+1", "2", "0", "2", "0", "1", "2", false});
    CHECK(rows.size() == 5);
    CHECK(flow.flow(1, day, at("091000"), Decimal64(1, 0)).gap_ == FlowGap::BROKEN);
    CHECK(flow.flow(0, day, at("091000"), Decimal64(1, 0)).gap_ == FlowGap::NOT_CLOSED);
    tape.take(nullptr, day);
    CHECK(flow.flow(0, day, at("091000"), Decimal64(1, 0)).gap_ == FlowGap::BROKEN);
  }

  SECTION("an empty trnm, type or item is a loss before the first REST verdict") {
    for (
      const char* malformed :
      {"", R"({"trnm":""})", R"({"trnm":"REAL","data":[{"type":"","item":"000815","values":{}}]})",
        R"({"trnm":"REAL","data":[{"type":"0B","item":"","values":{}}]})"}
    ) {
      FlowBuckets flow;
      flow.set_lanes(universe.size(), Traits::trade_merges);
      kiwoom::stream_detail::TradeTape tape;
      tape.assign(universe, flow);
      tape.acknowledged();
      // 09:10 closed by 09:11's row, not yet read.
      read(tape, flow, zero_b_frame({{"000815", "091030", "+1", "1", "0", "1", "0", "0", "2", false}}));
      read(tape, flow, zero_b_frame({{"000815", "091105", "+2", "3", "0", "3", "0", "1", "2", false}}));
      if (*malformed != '\0') {
        const auto value = boost::json::parse(malformed);
        tape.take(&value, day);
      }
      INFO(malformed);
      CHECK(
        flow.flow(0, day, at("091000"), Decimal64(1, 0)).gap_ == (*malformed == '\0' ? FlowGap::NONE : FlowGap::BROKEN)
      );
    }
  }

  SECTION("as shipped the rows never reach the buckets, so no minute gets flow") {
    FlowBuckets flow;
    replay(flow, false);
    CHECK(flow.all_acknowledged());
    CHECK_FALSE(flow.given_up());
    for (const char* minute : {"090000", "090300", "090600", "090800"}) {
      CHECK(flow.flow(0, day, at(minute), Decimal64(2, 0)).gap_ != FlowGap::NONE);
    }
  }

  SECTION("the stream refuses before it starts: no symbols, more than 200, another tape than KRX") {
    ssl::context tls(ssl::context::tls_client);
    kiwoom::KiwoomConfig krx;
    krx.market_tape_ = kiwoom::MarketTape::KRX;
    const auto refused = [&tls](const kiwoom::KiwoomConfig& config, const std::vector<InstrumentId>& symbols) {
      kiwoom::KiwoomTradeStream stream(
        tls, std::make_shared<kiwoom::KiwoomBlockingClient>(tls, config), kiwoom::KiwoomAccount{}
      );
      stream.set_trades(symbols);
      return stream.flow().given_up();
    };
    CHECK_FALSE(refused(krx, universe));
    CHECK(refused(kiwoom::KiwoomConfig{}, universe));
    CHECK(refused(krx, {}));
    CHECK(refused(krx, std::vector<InstrumentId>(kiwoom::KiwoomTradeStream::max_symbols + 1, universe.front())));
  }
}
