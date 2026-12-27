#pragma once

/**
 * @file
 * @brief The environment variables a broker's login is read from: the names, and the reading.
 *
 * A demo login's variables have `_DEMO` after the prefix.
 *
 * | Broker | Real | Demo |
 * |---|---|---|
 * | KIS | `KIS_API_KEY`, `KIS_SECRET_KEY`, `KIS_ACCOUNT_NUMBER`, `KIS_ACCOUNT_PRODUCT_CODE` (`01` when unset), `KIS_HTS_ID` (optional) | `KIS_DEMO_API_KEY`, `KIS_DEMO_SECRET_KEY`, `KIS_DEMO_ACCOUNT_NUMBER`, `KIS_DEMO_ACCOUNT_PRODUCT_CODE`, `KIS_DEMO_HTS_ID` |
 * | Kiwoom | `KIWOOM_API_KEY`, `KIWOOM_SECRET_KEY` | `KIWOOM_DEMO_API_KEY`, `KIWOOM_DEMO_SECRET_KEY` |
 * | Toss | `TOSS_API_KEY` (the client ID), `TOSS_SECRET_KEY` | none |
 * | Alpaca | `ALPACA_API_KEY`, `ALPACA_SECRET_KEY` | `ALPACA_DEMO_API_KEY`, `ALPACA_DEMO_SECRET_KEY` (paper) |
 * | Upbit | `UPBIT_API_KEY` (the access key), `UPBIT_SECRET_KEY` | none |
 * | Binance | `BINANCE_API_KEY`, `BINANCE_SECRET_KEY` (its config refuses a real login) | `BINANCE_DEMO_API_KEY`, `BINANCE_DEMO_SECRET_KEY` (testnet; the private key's PEM text) |
 */

#include "../core/broker_traits.hpp"

#include <boost/json.hpp>

#include <array>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace algotradelib {
namespace network {

/** @brief A login field and the end of its variable's name. */
struct LoginVariableField {
  /** @brief The field's name in the credential document, as `LoginField::name_`. */
  std::string_view field_;
  /** @brief What follows the prefix, such as `API_KEY`. */
  std::string_view suffix_;
};

/** @brief The environment variables of one broker's login, at most five; an adapter's own row passes `covers_login`. */
struct LoginVariableRow {
  /** @brief The broker's name, as its traits give it. */
  std::string_view broker_;
  /** @brief What its variables start with. */
  std::string_view prefix_;
  /** @brief Its fields; the unused ones are empty. */
  std::array<LoginVariableField, 5> fields_;
};

/** @brief The built-in brokers' login variables. */
inline constexpr std::array<LoginVariableRow, 6> BUILTIN_LOGIN_VARIABLES{{
  {"kis", "KIS",
    {{
      {"app_key", "API_KEY"},
      {"app_secret", "SECRET_KEY"},
      {"account_number", "ACCOUNT_NUMBER"},
      {"account_product_code", "ACCOUNT_PRODUCT_CODE"},
      {"hts_id", "HTS_ID"},
    }}},
  {"kiwoom", "KIWOOM", {{{"appkey", "API_KEY"}, {"secretkey", "SECRET_KEY"}}}},
  {"tossinvest", "TOSS", {{{"client_id", "API_KEY"}, {"client_secret", "SECRET_KEY"}}}},
  {"alpaca", "ALPACA", {{{"key_id", "API_KEY"}, {"secret_key", "SECRET_KEY"}}}},
  {"upbit", "UPBIT", {{{"access_key", "API_KEY"}, {"secret_key", "SECRET_KEY"}}}},
  {"binance", "BINANCE", {{{"api_key", "API_KEY"}, {"secret_key", "SECRET_KEY"}}}},
}};

/**
 * @brief A built-in broker's row of `BUILTIN_LOGIN_VARIABLES`.
 * @tparam Client The broker's client.
 * @return The row; one with no name for a client the table does not have.
 */
template <typename Client>
constexpr LoginVariableRow login_variable_row() {
  for (const auto& row : BUILTIN_LOGIN_VARIABLES) {
    if (row.broker_ == BrokerTraits<Client>::name) {
      return row;
    }
  }
  return {};
}

/**
 * @brief Whether a row has a variable for every field of a client's login.
 * @tparam Client The broker's client.
 * @param row The row.
 * @return Whether it has.
 */
template <typename Client>
constexpr bool covers_login(const LoginVariableRow& row) {
  for (const auto& field : BrokerSetup<BrokerTraits<Client>>::login_fields) {
    bool found = false;
    for (const auto& variable : row.fields_) {
      found = found || (variable.field_ == field.name_ && !variable.suffix_.empty());
    }
    if (!found) {
      return false;
    }
  }
  return !row.prefix_.empty();
}

/** @brief An environment variable and the login field it holds. */
struct LoginVariable {
  /** @brief The variable, such as `KIS_DEMO_API_KEY`. */
  std::string name_;
  /** @brief The field. */
  LoginField field_;
};

/**
 * @brief The variables of a broker's login.
 * @tparam Client The broker's client.
 * @param demo Whether the demo login's.
 * @param row The broker's row; an adapter outside the library gives its own.
 * @return The variables in the order of the login's fields; none for the demo of a broker without one.
 */
template <typename Client>
std::vector<LoginVariable> login_variables(bool demo, const LoginVariableRow& row = login_variable_row<Client>()) {
  using Setup = BrokerSetup<BrokerTraits<Client>>;
  std::vector<LoginVariable> out;
  if (demo && !Setup::has_demo) {
    return out;
  }
  const std::string prefix = std::string(row.prefix_) + (demo ? "_DEMO_" : "_");
  for (const auto& field : Setup::login_fields) {
    for (const auto& variable : row.fields_) {
      if (variable.field_ == field.name_) {
        out.push_back({prefix + std::string(variable.suffix_), field});
      }
    }
  }
  return out;
}

/**
 * @brief Reads a login from environment variables; an empty variable counts as unset.
 * @param variables The variables, such as a generated adapter's `login_variables(demo)`.
 * @param demo What the document's `demo` says; none for a document without it.
 * @return The credential document; none if a variable every login needs is unset, or all are.
 */
inline std::optional<std::string> login_from_variables(
  const std::vector<LoginVariable>& variables, std::optional<bool> demo = std::nullopt
) {
  boost::json::object document;
  for (const auto& variable : variables) {
    const char* value = std::getenv(variable.name_.c_str());
    if (value != nullptr && *value != '\0') {
      document[variable.field_.name_] = value;
    } else if (!variable.field_.optional_ && !variable.field_.trading_only_) {
      return std::nullopt;
    }
  }
  if (document.empty()) {
    return std::nullopt;
  }
  if (demo) {
    document["demo"] = *demo;
  }
  return boost::json::serialize(document);
}

/**
 * @brief Reads a broker's login from its environment variables; an empty variable counts as unset.
 * @tparam Client The broker's client.
 * @param demo Whether the demo login.
 * @param row The broker's row; an adapter outside the library gives its own.
 * @return The credential document for the config's `from_json_text`, and for the account's where the variables of
 *   the fields only trading needs are set; none if a variable every login needs is unset.
 */
template <typename Client>
std::optional<std::string> login_from_variables(bool demo, const LoginVariableRow& row = login_variable_row<Client>()) {
  constexpr bool has_demo = BrokerSetup<BrokerTraits<Client>>::has_demo;
  return login_from_variables(login_variables<Client>(demo, row), has_demo ? std::optional<bool>(demo) : std::nullopt);
}

} // namespace network
} // namespace algotradelib
