#include <algotradelib/builtin_brokers>
#include <algotradelib/network>

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <string>
#include <vector>

using namespace algotradelib;

namespace {

template <typename... Clients>
constexpr bool all_covered(type_list<Clients...>) {
  return (network::covers_login<Clients>(network::login_variable_row<Clients>()) && ...);
}
static_assert(all_covered(builtin_brokers{}));

void set(const std::string& name, const char* value) {
#if defined(_WIN32)
  ::_putenv_s(name.c_str(), value);
#else
  ::setenv(name.c_str(), value, 1);
#endif
}

template <typename Client>
void clear() {
  for (const bool demo : {false, true}) {
    for (const auto& variable : network::login_variables<Client>(demo)) {
      set(variable.name_, "");
    }
  }
}

template <typename Client>
typename BrokerTraits<Client>::Config config_of(const std::string& document) {
  typename BrokerTraits<Client>::Config config;
  config.from_json_text(document, "variables");
  return config;
}

} // namespace

TEST_CASE("Login variables keep demo and real apart", "[login_variables]") {
  using Kis = kis::KisBlockingClient;
  clear<Kis>();
  CHECK_FALSE(network::login_from_variables<Kis>(true));

  set("KIS_DEMO_API_KEY", "demo-key");
  set("KIS_DEMO_SECRET_KEY", "demo-secret");
  set("KIS_DEMO_ACCOUNT_NUMBER", "12345678");
  CHECK_FALSE(network::login_from_variables<Kis>(false));
  const auto demo = network::login_from_variables<Kis>(true);
  REQUIRE(demo);
  CHECK(config_of<Kis>(*demo).is_demo_);
  kis::KisAccount account;
  account.from_json_text(*demo, "variables");
  CHECK(account.account_number_ == "12345678");
  CHECK(account.product_code_ == "01");

  // The key pair alone reads market data; the account's loader refuses it for trading.
  set("KIS_API_KEY", "real-key");
  set("KIS_SECRET_KEY", "real-secret");
  const auto real = network::login_from_variables<Kis>(false);
  REQUIRE(real);
  CHECK_FALSE(config_of<Kis>(*real).is_demo_);
  CHECK_THROWS(account.from_json_text(*real, "variables"));
  clear<Kis>();
}

TEST_CASE("A broker without a demo has no demo login", "[login_variables]") {
  using Toss = tossinvest::TossBlockingClient;
  clear<Toss>();
  set("TOSS_API_KEY", "id");
  set("TOSS_SECRET_KEY", "secret");
  CHECK(network::login_variables<Toss>(true).empty());
  CHECK_FALSE(network::login_from_variables<Toss>(true));
  const auto real = network::login_from_variables<Toss>(false);
  REQUIRE(real);
  CHECK_NOTHROW(config_of<Toss>(*real));
  clear<Toss>();
}

TEST_CASE("An adapter's own variables give its login", "[login_variables]") {
  const std::vector<network::LoginVariable> variables{
    {"ATL_TEST_API_KEY", {"key"}}, {"ATL_TEST_PRODUCT", {"product", false, true}}
  };
  set("ATL_TEST_API_KEY", "");
  CHECK_FALSE(network::login_from_variables(variables));
  set("ATL_TEST_API_KEY", "made-up");
  CHECK(network::login_from_variables(variables) == R"({"key":"made-up"})");
  set("ATL_TEST_API_KEY", "");
}
