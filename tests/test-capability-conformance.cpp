#include <algotradelib/alpaca>
#include <algotradelib/binance>
#include <algotradelib/builtin_brokers>
#include <algotradelib/kis>
#include <algotradelib/kiwoom>
#include <algotradelib/live>
#include <algotradelib/mock>
#include <algotradelib/network>
#include <algotradelib/strategy>
#include <algotradelib/tossinvest>
#include <algotradelib/upbit>

#include "mock_broker.hpp"

#include <boost/asio/bind_executor.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/use_future.hpp>
#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

using namespace algotradelib;

// Every shipped client, through the check a third-party adapter author runs. The plain callback is
// the shape that exposed Kiwoom's holdings refusal under a Boost whose default associated executor is
// `inline_executor`; the move-only one proves no shipped thunk copies its token.
ATL_ASSERT_BROKER(kis::KisClient);
ATL_ASSERT_BROKER(kis::KisBlockingClient);
ATL_ASSERT_BROKER(tossinvest::TossClient);
ATL_ASSERT_BROKER(tossinvest::TossBlockingClient);
ATL_ASSERT_BROKER(kiwoom::KiwoomClient);
ATL_ASSERT_BROKER(kiwoom::KiwoomBlockingClient);
ATL_ASSERT_BROKER(alpaca::AlpacaBlockingClient);
ATL_ASSERT_BROKER(binance::Client<>);
ATL_ASSERT_BROKER(mock::MockClient);
ATL_ASSERT_BROKER(vendor::MockClient);
ATL_ASSERT_BROKER(vendor::MockBlockingClient);

// Every shipped stream with order notices claims them, and each session names its own.
static_assert(is_notice_stream<alpaca::AlpacaOrderStream>);
static_assert(is_notice_stream<order_stream_t<BlockingSession<kis::KisBlockingClient>>>);
static_assert(std::is_same_v<order_stream_t<BlockingSession<upbit::UpbitBlockingClient>>, upbit::UpbitOrderStream>);
static_assert(is_notice_stream<upbit::UpbitOrderStream>);
static_assert(
  std::is_same_v<order_stream_t<BlockingSession<binance::Client<>>>, binance::OrderStream> &&
  is_notice_stream<binance::OrderStream>
);
static_assert(is_notice_stream<kiwoom::KiwoomOrderStream> && is_notice_stream<kiwoom::KiwoomTradeStream>);
static_assert(is_notice_stream<kiwoom::KiwoomDepthStream>);
static_assert(is_notice_stream<tossinvest::TossDepthStream> && is_depth_stream<tossinvest::TossDepthStream>);
static_assert(
  std::is_same_v<depth_stream_t<BlockingSession<tossinvest::TossBlockingClient>>, tossinvest::TossDepthStream>
);
static_assert(
  std::is_same_v<order_stream_t<BlockingSession<tossinvest::TossBlockingClient>>, tossinvest::TossOrderStream> &&
  is_notice_stream<tossinvest::TossOrderStream> && !is_depth_stream<tossinvest::TossOrderStream>
);

// The optional set-up members: a misspelled one would read as its default.
template <typename Client>
constexpr bool setup_is(bool real_market_data, bool order_venue, std::string_view token_code) {
  using Setup = BrokerSetup<BrokerTraits<Client>>;
  return Setup::demo_needs_real_market_data == real_market_data && Setup::requires_order_venue == order_venue &&
    Setup::token_minute_code == token_code;
}
static_assert(setup_is<kis::KisClient>(true, false, "EGW00133"));
static_assert(setup_is<kis::KisBlockingClient>(true, false, "EGW00133"));
static_assert(setup_is<kiwoom::KiwoomClient>(false, true, ""));
static_assert(setup_is<kiwoom::KiwoomBlockingClient>(false, true, ""));
static_assert(setup_is<tossinvest::TossClient>(false, false, ""));
static_assert(setup_is<tossinvest::TossBlockingClient>(false, false, ""));
static_assert(setup_is<vendor::MockBlockingClient>(false, false, ""));
static_assert(BrokerSetup<BrokerTraits<alpaca::AlpacaBlockingClient>>::unique_order_references);
static_assert(BrokerSetup<BrokerTraits<upbit::UpbitBlockingClient>>::unique_order_references);
static_assert(!BrokerSetup<BrokerTraits<kis::KisClient>>::unique_order_references);
static_assert(!BrokerSetup<BrokerTraits<binance::Client<binance::Rest>>>::unique_order_references);
static_assert(!BrokerCaps<binance::Client<>>::supports_interval({10, BarUnit::MINUTE}));
static_assert(BrokerCaps<binance::Client<>>::supports_interval({3, BarUnit::DAY}));
static_assert(BrokerCaps<upbit::UpbitBlockingClient>::supports_interval({1, BarUnit::SECOND}));
static_assert(BrokerCaps<binance::Client<>>::has_base_fee && !BrokerCaps<upbit::UpbitBlockingClient>::has_base_fee);
static_assert(
  BrokerCaps<upbit::UpbitBlockingClient>::has_fractional_quantity &&
  !BrokerCaps<kiwoom::KiwoomBlockingClient>::has_fractional_quantity
);
static_assert(!runner::runner_detail::takes_base_fee<strategy::AllCaps>::value);

// Every built-in states its login and its market; an adapter that states neither still conforms.
template <typename... Clients>
constexpr bool all_state_a_login(type_list<Clients...>) {
  return (
    (BrokerSetup<BrokerTraits<Clients>>::login_fields.size() >= 2 &&
      BrokerSetup<BrokerTraits<Clients>>::market.has_value()) &&
    ...
  );
}
static_assert(all_state_a_login(builtin_brokers{}));
static_assert(BrokerSetup<BrokerTraits<vendor::MockBlockingClient>>::login_fields.empty());
static_assert(!BrokerSetup<BrokerTraits<vendor::MockBlockingClient>>::market);

// An adapter's own members of those names are not taken for the library's.
struct UnrelatedMembers {
  static constexpr bool requires_order_venue = true;
  inline static const std::string login_fields = "mine";
  static constexpr std::string_view market = "mine";
};
static_assert(BrokerSetup<UnrelatedMembers>::requires_order_venue);
static_assert(BrokerSetup<UnrelatedMembers>::login_fields.empty() && !BrokerSetup<UnrelatedMembers>::market);
static_assert(!BrokerSetup<UnrelatedMembers>::has_demo);

// An adapter whose traits specialization is `final` and inherits no shipped broker's: nothing in the
// check derives from the traits, so it conforms like any other.
namespace conformance_fakes {
struct FinalTraitsClient : vendor::MockClient {};
} // namespace conformance_fakes

namespace algotradelib {
template <>
struct BrokerTraits<conformance_fakes::FinalTraitsClient> final : mock_port::Members, mock_port::Capabilities {
  static constexpr bool data_only = false;
  static constexpr bool working_orders_state_terminal = false;
};
} // namespace algotradelib

ATL_ASSERT_BROKER(conformance_fakes::FinalTraitsClient);

// Account listings whose rows are walkable in unusual ways, walked for real by `list_accounts`.
namespace conformance_fakes {

/** A row type a broker might list accounts as. */
struct AccountRow {
  std::string number_;
};

/** The sentinel of the cursor range below. */
struct RowsEnd {};

/**
 * A cursor whose dereference accepts only lvalues -- valid for a range-for, which holds its iterator
 * in a named variable, and for `to_account_info`, which does too. Its comparison takes const
 * references: GCC rejects a range-for whose `!=` takes non-const ones, which Clang accepts.
 */
struct LvalueCursor {
  const AccountRow* at_;
  const AccountRow& operator*() & {
    return *at_;
  }
  LvalueCursor& operator++() {
    ++at_;
    return *this;
  }
  friend bool operator!=(const LvalueCursor& cursor, const RowsEnd&) {
    return cursor.at_ != nullptr;
  }
};

/** A range over `LvalueCursor`, empty. */
struct LvalueRows {
  LvalueCursor begin() const {
    return LvalueCursor{nullptr};
  }
  RowsEnd end() const {
    return {};
  }
  std::size_t size() const {
    return 0;
  }
};

/** A range with `begin`, `end` and `size` and no `value_type`, which a range-for accepts. */
struct AccountRange {
  const AccountRow* begin() const {
    return nullptr;
  }
  const AccountRow* end() const {
    return nullptr;
  }
  std::size_t size() const {
    return 0;
  }
};

struct AccountsWithoutValueType {};
struct AccountsOverLvalueCursor {};

/**
 * Every constant `BrokerCaps` reads, answered `false`: a traits specialization must answer them all, and
 * MSVC evaluates every one as soon as `BrokerCaps<Client>` is used, where GCC and Clang evaluate only the
 * ones read.
 */
struct NoCapabilities {
  static constexpr bool data_only = false;
  static constexpr bool has_account_discovery = false;
  static constexpr bool has_client_order_id = false;
  static constexpr bool has_trigger_price = false;
  static constexpr bool has_notional_order = false;
  static constexpr bool has_working_orders = false;
  static constexpr bool has_amendable_quantity = false;
  static constexpr bool has_order_by_id = false;
  static constexpr bool has_partial_cancel = false;
  static constexpr bool history_requires_range = false;
  static constexpr bool has_history_cursor = false;
  static constexpr bool has_history_limit = false;
  static constexpr bool has_history_symbol_filter = false;
  static constexpr bool history_requires_symbol = false;
  static constexpr bool has_depth = false;
  static constexpr bool has_price_limits = false;
  static constexpr bool has_trade_prints = false;
  static constexpr bool has_batch_prices = false;
  static constexpr bool has_buying_power = false;
  static constexpr bool has_buying_power_quantity = false;
  static constexpr SellableSource sellable_source = SellableSource::NONE;
  static constexpr bool has_commission_schedule = false;
  static constexpr bool has_reference_data = false;
  static constexpr bool has_batch_reference_data = false;
  static constexpr bool has_calendar = false;
  static constexpr bool has_calendar_range = false;
  static constexpr bool has_calendar_sessions = false;
};

} // namespace conformance_fakes

namespace algotradelib {

/** Account discovery over a range with no `value_type`: `to_account_info` iterates it fine. */
template <>
struct BrokerTraits<conformance_fakes::AccountsWithoutValueType> : conformance_fakes::NoCapabilities {
  using Account = int;
  static constexpr bool blocking = true;
  static constexpr bool has_account_discovery = true;
  static Result<conformance_fakes::AccountRange> accounts(conformance_fakes::AccountsWithoutValueType&) {
    return Result<conformance_fakes::AccountRange>(conformance_fakes::AccountRange{});
  }
  static std::string display_of(const conformance_fakes::AccountRow& row) {
    return row.number_;
  }
  static std::string type_of(const conformance_fakes::AccountRow&) {
    return "cash";
  }
  static int selector_of(const conformance_fakes::AccountRow&) {
    return 1;
  }
};

/** Account discovery over a range whose cursor works only as a named lvalue. */
template <>
struct BrokerTraits<conformance_fakes::AccountsOverLvalueCursor> : conformance_fakes::NoCapabilities {
  using Account = int;
  static constexpr bool blocking = true;
  static constexpr bool has_account_discovery = true;
  static Result<conformance_fakes::LvalueRows> accounts(conformance_fakes::AccountsOverLvalueCursor&) {
    return Result<conformance_fakes::LvalueRows>(conformance_fakes::LvalueRows{});
  }
  static std::string display_of(const conformance_fakes::AccountRow& row) {
    return row.number_;
  }
  static std::string type_of(const conformance_fakes::AccountRow&) {
    return "cash";
  }
  static int selector_of(const conformance_fakes::AccountRow&) {
    return 1;
  }
};

} // namespace algotradelib

TEST_CASE("no built-in broker needs a symbol to read its order history", "[port][conformance]") {
  STATIC_REQUIRE_FALSE(
    BrokerCaps<kis::KisClient>::history_requires_symbol ||
    BrokerCaps<tossinvest::TossClient>::history_requires_symbol ||
    BrokerCaps<kiwoom::KiwoomClient>::history_requires_symbol ||
    BrokerCaps<alpaca::AlpacaBlockingClient>::history_requires_symbol ||
    BrokerCaps<upbit::UpbitBlockingClient>::history_requires_symbol ||
    BrokerCaps<mock::MockClient>::history_requires_symbol || strategy::NoCaps::history_requires_symbol
  );
}

TEST_CASE("Binance's user data stream frames: an order notice, the subscription's answers, a shutdown", "[binance]") {
  using binance::detail::classify_stream_frame;
  using binance::detail::StreamFrame;
  // Constructed from docs/api/binance/testnet/web-socket-api.md and user-data-stream.md.
  CHECK(
    classify_stream_frame(
      R"({"subscriptionId":0,"event":{"e":"executionReport","s":"BTCUSDT","x":"CANCELED","X":"CANCELED","i":4293153}})"
    ) == StreamFrame::NOTICE
  );
  CHECK(
    classify_stream_frame(R"({"id":"atl-user-stream","status":200,"result":{"subscriptionId":0}})") ==
    StreamFrame::SUBSCRIBED
  );
  CHECK(
    classify_stream_frame(R"({"id":"atl-user-stream","status":400,"error":{"code":-1022,"msg":"bad"}})") ==
    StreamFrame::REFUSED
  );
  CHECK(classify_stream_frame(R"({"id":"atl-user-stream","status":503})") == StreamFrame::RETRY);
  CHECK(classify_stream_frame(R"({"event":{"e":"serverShutdown","E":1,"T":2}})") == StreamFrame::LOST);
  CHECK(classify_stream_frame(R"({"subscriptionId":0,"event":{"e":"balanceUpdate"}})") == StreamFrame::OTHER);
  CHECK(classify_stream_frame(R"({"id":"other","status":400})") == StreamFrame::OTHER);
}

TEST_CASE("account rows a range-for can walk are listed", "[port][conformance]") {
  using namespace conformance_fakes;
  // No `value_type`, and a cursor that works only as a named lvalue, which is how a range-for holds it.
  AccountsWithoutValueType plain;
  const auto listed_plain = list_accounts(plain);
  REQUIRE(listed_plain);
  CHECK(listed_plain.value().empty());
  AccountsOverLvalueCursor lvalue_only;
  const auto listed_lvalue = list_accounts(lvalue_only);
  REQUIRE(listed_lvalue);
  CHECK(listed_lvalue.value().empty());
}

TEST_CASE("Kiwoom's holdings refusal completes later, once, for a plain callback", "[kiwoom][holdings]") {
  // A plain callback names no executor. Under Boost 1.92 its default associated executor is
  // `inline_executor`, and the refusal used to post to it, which did not compile.
  boost::asio::io_context ioc;
  boost::asio::ssl::context tls(boost::asio::ssl::context::tls_client);
  kiwoom::KiwoomConfig config;
  config.holdings_venue_ = Venue::KRX;
  REQUIRE(config.holdings_position_scope_ == kiwoom::KiwoomPositionScope::UNSPECIFIED);
  BrokerSession<kiwoom::KiwoomClient> session(
    std::make_shared<kiwoom::KiwoomClient>(ioc.get_executor(), tls, config), kiwoom::KiwoomAccount{}
  );

  int calls = 0;
  std::optional<Result<HoldingsSnapshot>> answer;
  session.async_holdings([&](Result<HoldingsSnapshot> result) {
    ++calls;
    answer.emplace(std::move(result));
  });
  // Never inside the initiating call: a refusal completes the way a broker failure would.
  CHECK(calls == 0);

  // The io_context running the client counts the refusal as work, so run() waits for it.
  ioc.run();
  CHECK(calls == 1);
  REQUIRE(answer);
  REQUIRE_FALSE(*answer);
  CHECK(answer->error().broker_code_ == "holdings_scope_unestablished");
  CHECK_FALSE(answer->error().reached_broker_);
}

TEST_CASE("a broker's two sessions: one trades, one reads market data", "[live]") {
  const auto tls = network::verified_tls();
  const auto kis = [&](bool demo) {
    kis::KisConfig config;
    config.is_demo_ = demo;
    return network::make_client<kis::KisBlockingClient>(*tls, config, {}, {});
  };
  using Kis = live::BrokerSessions<kis::KisBlockingClient>;
  kis::KisAccount account;
  account.account_number_ = "12345678";
  Kis demo(kis(true), kis(false));
  CHECK_THROWS_AS(demo.trading(), std::logic_error);
  CHECK_THROWS_AS(demo.market(), std::logic_error);
  demo.bind(account, {});
  CHECK(demo.trading().account().account_number_ == "12345678");
  CHECK(demo.market().account().account_number_.empty());
  Kis real(kis(false));
  real.bind(account, {});
  CHECK(&real.market() == &real.trading());
  CHECK_THROWS_AS(Kis(nullptr), std::invalid_argument);
  CHECK_THROWS_AS(Kis(kis(true)), std::invalid_argument);
  CHECK_THROWS_AS(Kis(kis(false), kis(true)), std::invalid_argument);
  CHECK_THROWS_AS(Kis(kis(false), kis(false)), std::invalid_argument);

  const std::string login = R"({"appkey":"k","secretkey":"s"})";
  CHECK(krx::login_config<kiwoom::KiwoomConfig>(login, "test", false).holdings_venue_ != Venue::KRX);
  const auto kiwoom = [&] {
    const auto config = krx::login_config<kiwoom::KiwoomConfig>(login, "test", true);
    CHECK(config.holdings_venue_ == Venue::KRX);
    return network::make_client<kiwoom::KiwoomBlockingClient>(*tls, config, {}, {});
  };
  using Kiwoom = live::BrokerSessions<kiwoom::KiwoomBlockingClient>;
  CHECK_THROWS_AS(Kiwoom(kiwoom(), kiwoom()), std::invalid_argument);
  static_assert(Kiwoom::MarketSession::Caps::has_calendar);
}

TEST_CASE("a run takes a client's own pace, and a command one request a second", "[network]") {
  STATIC_REQUIRE(network::client_stores_detail::has_default_rate_limit<binance::Client<>>::value);
  STATIC_REQUIRE_FALSE(network::client_stores_detail::has_default_rate_limit<kis::KisBlockingClient>::value);
  using network::paced_client;
  using network::run_paced_client;
  using Pace = std::pair<int, int>;
  const auto pace = [](const auto& client) {
    const auto* stats = client->rate_limit_stats();
    REQUIRE(stats);
    return Pace{stats->burst_, stats->per_second_};
  };
  const auto tls = network::verified_tls();
  const network::ClientStores stores;
  // The example key Binance's documents publish (fix-api.md, "How to sign Logon"), its base64 body alone.
  binance::Config binance;
  binance.from_json_text(
    R"({"api_key":"k","secret_key":"MC4CAQAwBQYDK2VwBCIEIIJEYWtGBrhACmb9Dvy+qa8WEf0lQOl1s4CLIAB9m89u"})", "test"
  );
  CHECK(pace(run_paced_client<binance::Client<>>(*tls, binance, stores)) == Pace{10, 1});
  CHECK(pace(paced_client<binance::Client<>>(*tls, binance, stores)) == Pace{1, 1});
  const upbit::UpbitConfig upbit;
  CHECK(pace(run_paced_client<upbit::UpbitBlockingClient>(*tls, upbit, stores)) == Pace{6, 6});
  CHECK(pace(paced_client<upbit::UpbitBlockingClient>(*tls, upbit, stores)) == Pace{1, 1});
  const alpaca::AlpacaConfig alpaca;
  CHECK(pace(run_paced_client<alpaca::AlpacaBlockingClient>(*tls, alpaca, stores)) == Pace{2, 1});
  CHECK(pace(paced_client<alpaca::AlpacaBlockingClient>(*tls, alpaca, stores)) == Pace{1, 1});
  CHECK(pace(run_paced_client<kis::KisBlockingClient>(*tls, kis::KisConfig{}, stores)) == Pace{1, 1});
}
