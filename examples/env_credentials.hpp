#pragma once

/**
 * @file
 * @brief The examples' credentials from environment variables.
 *
 * Not part of the library, which reads no environment: these examples choose the variable names and
 * pass the values to a broker's `from_json_text`, which checks them as it checks a credential file.
 * Copy and change it as your program needs.
 */

#include <boost/json.hpp>

#include <cstdlib>
#include <initializer_list>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace env_credentials {

/**
 * @brief Reads an environment variable.
 * @param name The variable.
 * @return Its value, or `std::nullopt` if it is unset.
 */
inline std::optional<std::string> variable(const char* name) {
  const char* value = std::getenv(name);
  return value != nullptr ? std::optional<std::string>(value) : std::nullopt;
}

/**
 * @brief Reads a demo setting: unset or `1` is demo, `0` is live.
 * @param name The variable, such as `"KIS_DEMO"`.
 * @return `true` for demo, `false` for live.
 * @throws std::runtime_error for any other value; the message repeats it, as it is not a secret.
 */
inline bool demo(const char* name) {
  const auto value = variable(name);
  if (!value || *value == "1") {
    return true;
  }
  if (*value == "0") {
    return false;
  }
  throw std::runtime_error(
    std::string(name) + " is \"" + *value + "\"; set it to 1 for demo or 0 to trade live, or leave it unset for demo."
  );
}

/**
 * @brief Loads a broker's credentials from environment variables, through its `from_json_text`.
 *
 * Builds the credential document from the variables, so the broker's own checks apply and a refused
 * load changes nothing.
 *
 * @tparam Config The broker's credentials class, such as `kis::KisConfig`.
 * @param config The configuration to load into.
 * @param fields Each document field and the variable that holds it, such as `{"app_key", "KIS_APP_KEY"}`.
 * @param demo_variable The variable read by `demo()` into the document's `"demo"`, or null for a broker with no
 *   demo environment.
 * @throws std::runtime_error naming the variables if one is missing, or whatever `demo()` or `from_json_text`
 *   throws; no message carries a key.
 */
template <typename Config>
void load(
  Config& config, std::initializer_list<std::pair<const char*, const char*>> fields, const char* demo_variable = nullptr
) {
  boost::json::object document;
  std::string names;
  bool missing = false;
  for (const auto& [field, name] : fields) {
    names += (names.empty() ? "" : " and ") + std::string(name);
    if (const auto value = variable(name)) {
      document[field] = *value;
    } else {
      missing = true;
    }
  }
  if (missing) {
    throw std::runtime_error("Add " + names + " environment variables.");
  }
  if (demo_variable != nullptr) {
    document["demo"] = demo(demo_variable);
  }
  config.from_json_text(boost::json::serialize(document), "environment variables");
}

/**
 * @brief Loads Toss credentials from `TOSS_CLIENT_ID` and `TOSS_CLIENT_SECRET`.
 * @tparam Config `tossinvest::TossConfig`.
 * @param config The configuration to load into.
 * @throws std::runtime_error if either is missing.
 */
template <typename Config>
void load_toss(Config& config) {
  load(config, {{"client_id", "TOSS_CLIENT_ID"}, {"client_secret", "TOSS_CLIENT_SECRET"}});
}

} // namespace env_credentials
