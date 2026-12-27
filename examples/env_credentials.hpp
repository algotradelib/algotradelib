#pragma once

/**
 * @file
 * @brief The examples' credentials from environment variables, read by the library's `network::login_from_variables`.
 *
 * Not part of the library. Copy and change it as your program needs.
 */

#include <algotradelib/network>

#include <stdexcept>
#include <string>

namespace env_credentials {

/**
 * @brief Names the variables a broker's login needs.
 * @tparam Client The broker's client.
 * @param demo Whether the demo login's.
 * @return The names, for a message.
 */
template <typename Client>
std::string names(bool demo) {
  std::string out;
  for (const auto& variable : algotradelib::network::login_variables<Client>(demo)) {
    if (!variable.field_.optional_) {
      out += (out.empty() ? "" : ", ") + variable.name_ + (variable.field_.trading_only_ ? " (for an account)" : "");
    }
  }
  return out;
}

/**
 * @brief Reads a broker's login from its environment variables.
 * @tparam Client The broker's client.
 * @param demo Whether the demo login; `false` for a broker without one.
 * @return The credential document for `from_json_text`.
 * @throws std::runtime_error naming the variables if a key is missing.
 */
template <typename Client>
std::string login(bool demo) {
  const auto document = algotradelib::network::login_from_variables<Client>(demo);
  if (!document) {
    throw std::runtime_error("Set the environment variables " + names<Client>(demo) + ".");
  }
  return *document;
}

} // namespace env_credentials
