#pragma once

#include "./live.hpp"
#include "./steps.hpp"

#include "../brokers/builtin.hpp"
#include "../brokers/common/krx.hpp"
#include "../core/broker_caps.hpp"
#include "../core/broker_list.hpp"
#include "../core/broker_session.hpp"
#include "../core/broker_traits.hpp"
#include "../core/path_text.hpp"
#include "../live/broker_sessions.hpp"
#include "../live/start_read.hpp"
#include "../network/client_stores.hpp"
#include "../network/file_stores.hpp"
#include "../network/folders.hpp"
#include "../network/login_variables.hpp"
#include "../network/token_store.hpp"

#include <boost/asio/ssl/context.hpp>
#include <boost/json.hpp>

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace algotradelib {
namespace bindings {

/** @brief What a broker states of itself. */
template <class Client>
using SetupOf = BrokerSetup<BrokerTraits<Client>>;

/** @brief Whether a demo account reads market data with a real login beside it. */
template <class Client>
inline constexpr bool split_login = SetupOf<Client>::has_demo && SetupOf<Client>::demo_needs_real_market_data;

/**
 * @brief Reads the environment asked for: the broker's demo by default, or real money where it is written out.
 * @param package The package's object.
 * @param broker The broker's name.
 * @param env The environment; none: the demo.
 * @return `demo` or `real`.
 * @throws std::invalid_argument for one the broker does not have, and for none where it has no demo.
 */
template <class Client, class Package>
std::string env_of(const Package& package, const std::string& broker, const std::optional<std::string>& env) {
  constexpr bool has_demo = SetupOf<Client>::has_demo;
  if (!env && !has_demo) {
    throw std::invalid_argument(
      broker + " has no demo: write " + package.argument("env", "real") + " to trade with real money"
    );
  }
  auto asked = env.value_or("demo");
  if (asked != "real" && !(has_demo && asked == "demo")) {
    throw std::invalid_argument(
      "env '" + asked + "' is not available at " + broker + "; use " + (has_demo ? "'demo' or 'real'" : "'real'")
    );
  }
  return asked;
}

/**
 * @brief Lists the fields of a login; a real one that a demo may read market data with can name no account.
 * @param env The login's environment.
 * @return The fields.
 */
template <class Client>
std::vector<LoginField> fields_of(const std::string& env) {
  const auto& stated = SetupOf<Client>::login_fields;
  std::vector<LoginField> fields(stated.begin(), stated.end());
  for (auto& field : fields) {
    field.optional_ = field.optional_ || (split_login<Client> && env == "real" && field.trading_only_);
  }
  return fields;
}

/**
 * @brief Tells whether a login's document holds every field an account that trades needs.
 * @param document The document.
 * @return `true` if it does.
 */
template <class Client>
bool names_account(const std::string& document) {
  const auto object = boost::json::parse(document).as_object();
  const auto& fields = SetupOf<Client>::login_fields;
  return std::all_of(fields.begin(), fields.end(), [&](const LoginField& field) {
    return field.optional_ || object.contains(field.name_);
  });
}

/** @brief A login as the library takes it. */
template <class Client>
struct Login {
  /** @brief What the client is made of. */
  typename BrokerTraits<Client>::Config config_;
  /** @brief The document it was read from. */
  std::string document_;
  /** @brief Where that was, for messages, such as `stored as kis/demo`. */
  std::string origin_;
};

/**
 * @brief Reads the account a login names.
 * @param login The login.
 * @return The account; none where the broker lists its accounts.
 */
template <class Client>
std::optional<typename BrokerTraits<Client>::Account> account_of(const Login<Client>& login) {
  if constexpr (BrokerCaps<Client>::has_account_discovery) {
    return std::nullopt;
  } else {
    typename BrokerTraits<Client>::Account account;
    account.from_json_text(login.document_, login.origin_);
    return account;
  }
}

/**
 * @brief Reads a login.
 * @param document Its document.
 * @param env The environment it must be for.
 * @param origin Where the document was, for messages.
 * @param trades Whether it must name its account.
 * @return The login.
 * @throws std::invalid_argument naming a field or `origin`, never a value.
 */
template <class Client>
Login<Client> read_login(std::string document, const std::string& env, std::string origin, bool trades) {
  Login<Client> login{{}, std::move(document), std::move(origin)};
  try {
    login.config_ = krx::login_config<typename BrokerTraits<Client>::Config>(login.document_, login.origin_, trades);
    if (is_demo_login(login.config_) != (env == "demo")) {
      throw std::invalid_argument("the login " + login.origin_ + " is not for env '" + env + "'");
    }
    if (trades) {
      (void)account_of(login);
    }
  } catch (const std::exception& error) {
    throw std::invalid_argument(error.what());
  }
  return login;
}

/**
 * @brief Makes a login's document.
 * @param env Its environment.
 * @param values One value per field, empty for none.
 * @return The document.
 * @throws std::invalid_argument if a field it needs is empty.
 */
template <class Client>
std::string document_of(const std::string& env, const std::vector<std::string>& values) {
  boost::json::object document;
  if (SetupOf<Client>::has_demo) {
    document["demo"] = env == "demo";
  }
  const auto fields = fields_of<Client>(env);
  for (std::size_t i = 0; i < fields.size(); ++i) {
    if (!values.at(i).empty()) {
      document[fields[i].name_] = values[i];
    } else if (!fields[i].optional_) {
      throw std::invalid_argument(std::string(fields[i].name_) + " is empty");
    }
  }
  return boost::json::serialize(document);
}

/**
 * @brief Finds the login stored as `broker/env`, else the environment variables' (`network::login_variables`).
 * @param package The package's object.
 * @param broker The broker's name.
 * @param env The environment.
 * @param trades Whether it must name its account.
 * @return The login.
 * @throws std::invalid_argument if there is none or it cannot be used.
 */
template <class Client, class Package>
Login<Client> find_login(Package& package, const std::string& broker, const std::string& env, bool trades) {
  const auto name = broker + "/" + env;
  if (auto document = package.stored_login(name)) {
    return read_login<Client>(std::move(*document), env, "stored as " + name, trades);
  }
  const bool demo = env == "demo";
  std::string variables;
  for (const auto& [variable, field] : network::login_variables<Client>(demo)) {
    if (!field.optional_ && (trades || !field.trading_only_)) {
      variables += (variables.empty() ? "" : " and ") + variable;
    }
  }
  if (auto document = network::login_from_variables<Client>(demo)) {
    return read_login<Client>(std::move(*document), env, "from " + variables, trades);
  }
  throw std::invalid_argument(
    "no login is stored as " + name + ": call " + Package::login_function + "(\"" + broker + "\", " +
    package.argument("env", env) + "), or set " + variables
  );
}

/**
 * @brief Opens the stores of tokens and calendars in the user's cache folder.
 * @param name The stores' folder in it, such as `Package::cache_folder`.
 * @return The stores.
 * @throws std::runtime_error if the user has no cache folder.
 */
inline network::ClientStores client_stores(const std::filesystem::path& name) {
  const auto tokens = network::cache_folder(name / "tokens");
  const auto calendars = network::cache_folder(name / "calendars");
  if (!tokens || !calendars) {
    throw std::runtime_error("set HOME or XDG_CACHE_HOME to an absolute path");
  }
  return network::file_stores(*tokens, *calendars);
}

/**
 * @brief Makes a client at a run's pace (`network::run_paced_client`); sends nothing.
 * @param tls The TLS context.
 * @param login The login.
 * @param stores The stores.
 * @return The client.
 * @throws std::invalid_argument for a login it cannot be made of.
 */
template <class Client>
std::shared_ptr<Client> connect(
  boost::asio::ssl::context& tls, const Login<Client>& login, const network::ClientStores& stores
) {
  try {
    return network::run_paced_client<Client>(tls, login.config_, stores);
  } catch (const std::exception& error) {
    throw std::invalid_argument(std::string(error.what()) + " (login " + login.origin_ + ")");
  }
}

/**
 * @brief Makes the journal's scope: the broker, the environment, and a digest of the login's first field and the account.
 * @param broker The broker's name.
 * @param env The environment.
 * @param login The login.
 * @param account The account's number.
 * @return The scope.
 * @throws std::runtime_error if OpenSSL fails.
 */
template <class Client>
std::string scope_of(
  const std::string& broker, const std::string& env, const Login<Client>& login, const std::string& account
) {
  const auto document = boost::json::parse(login.document_).as_object();
  const std::string first(document.at(SetupOf<Client>::login_fields[0].name_).as_string());
  const auto scope = network::token_identity(
    broker, env, std::to_string(first.size()) + ":" + first + std::to_string(account.size()) + ":" + account
  );
  if (scope.empty()) {
    throw std::runtime_error("OpenSSL could not compute the journal's digest");
  }
  return scope;
}

/**
 * @brief Trades at `Client`'s broker until a stop. **This places orders.**
 * @param strategy The strategy.
 * @param package The package's object.
 * @param asked What the run is asked for.
 * @return The result.
 * @throws Before anything is sent, for a login, a setting or a lock the run cannot start with; then as `run_steps`.
 */
template <class Client, class Strategy, class Package>
TradeResult trade_at(Strategy strategy, Package& package, const BrokerRun& asked) {
  using Setup = SetupOf<Client>;
  using Sessions = live::BrokerSessions<Client>;
  static_assert(
    Setup::market && !Setup::login_fields.empty(), "a run trades where the traits state a market and login"
  );
  constexpr auto market = *Setup::market;
  const auto env = env_of<Client>(package, asked.broker_, asked.env_);

  auto run = broker_settings<typename Sessions::MarketSession>(
    asked, asked.broker_, market, BrokerCaps<Client>::has_buying_power, BrokerCaps<Client>::supports_interval
  );
  run.default_route_ = Setup::requires_order_venue ? market.order_venue_ : Venue::UNSPECIFIED;

  package.before_login();
  const auto login = find_login<Client>(package, asked.broker_, env, true);
  std::optional<Login<Client>> reader;
  if (split_login<Client> && env == "demo") {
    reader = find_login<Client>(package, asked.broker_, "real", false);
  }
  const RunLock lock(lock_folder_of(asked, Package::lock_folder), asked.broker_ + "-" + env, Package::lock_holders);
  const auto tls = network::verified_tls();
  const auto stores = client_stores(Package::cache_folder);
  Sessions sessions(connect(*tls, login, stores), reader ? connect(*tls, *reader, stores) : nullptr);
  live::StartBudget budget;
  budget.token_minute_code_ = Setup::token_minute_code;
  auto market_budget = budget; // a session's own token minute
  const auto account = read_at_start(
    package, "the account",
    [&] {
      return resolve_account(*sessions.client(), account_of(login));
    },
    budget
  );
  sessions.bind(account.selector_, run.universe_);
  package.print(
    "trading at " + asked.broker_ + " (" + env + "), login " + login.origin_ + ", journal " + path_text(asked.journal_)
  );
  return run_steps(
    std::move(strategy), package, sessions.trading(), sessions.market(), asked.journal_,
    scope_of(asked.broker_, env, login, account.display_number_), run, asked.warmup_,
    RunFacts{Setup::unique_order_references, market.utc_offset_}, broker_clock(package), budget,
    reader ? market_budget : budget
  );
}

/** @brief Returns the names of `Clients`' brokers. @return The names. */
template <class... Clients>
std::vector<std::string> names_of(type_list<Clients...>) {
  return {std::string(BrokerTraits<Clients>::name)...};
}

/** @brief Returns the built-in brokers' names. @return The names. */
inline std::vector<std::string> broker_names() {
  return names_of(builtin_brokers{});
}

/**
 * @brief Calls `visit` with the named broker's `type_tag`.
 * @param broker The broker's name.
 * @param visit What to call.
 * @return What it returns.
 * @throws std::invalid_argument for another name.
 */
template <class Visit>
auto at_broker(const std::string& broker, Visit visit) {
  auto result = with_broker<builtin_brokers>(broker, visit);
  if (!result) {
    std::string names;
    for (const auto& name : broker_names()) {
      names += ", '" + name + "'";
    }
    throw std::invalid_argument("broker '" + broker + "' is not supported; 'mock'" + names + " are");
  }
  return std::move(*result);
}

/**
 * @brief Lists what to ask for a login.
 * @param package The package's object.
 * @param broker The broker's name.
 * @param env The environment; none: the demo.
 * @return The environment it is for, and the prompts in order.
 */
template <class Package>
std::pair<std::string, std::vector<std::string>> login_prompts(
  const Package& package, const std::string& broker, const std::optional<std::string>& env
) {
  return at_broker(broker, [&](auto tag) {
    using Client = typename decltype(tag)::type;
    std::pair<std::string, std::vector<std::string>> out{env_of<Client>(package, broker, env), {}};
    for (const auto& field : fields_of<Client>(out.first)) {
      auto prompt = std::string(field.name_);
      std::replace(prompt.begin(), prompt.end(), '_', ' ');
      if (field.optional_) {
        prompt +=
          field.default_.empty() ? " (Enter to leave it out)" : " (Enter for " + std::string(field.default_) + ")";
      }
      out.second.push_back(std::move(prompt));
    }
    return out;
  });
}

/**
 * @brief Makes the document to store, checked by the library; nothing is sent.
 * @param package The package's object.
 * @param broker The broker's name.
 * @param env The environment.
 * @param answers One per prompt.
 * @return The document.
 * @throws std::invalid_argument naming a field that cannot be used, never its value.
 */
template <class Package>
std::string login_document(
  const Package& package, const std::string& broker, const std::string& env, const std::vector<std::string>& answers
) {
  return at_broker(broker, [&](auto tag) {
    using Client = typename decltype(tag)::type;
    auto text = document_of<Client>(env_of<Client>(package, broker, env), answers);
    (void)read_login<Client>(text, env, "as typed", names_account<Client>(text));
    return text;
  });
}

} // namespace bindings
} // namespace algotradelib
