#pragma once

#include "../../network/oauth.hpp"

#include <boost/json.hpp>

#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>

namespace algotradelib {
namespace upbit {

/**
 * @brief Upbit API keys (access key and secret key). Upbit has no demo environment: every order is real.
 *
 * Load them with `from_json(filename)` or `from_json_text(text, origin)`: `{"access_key": "...", "secret_key": "..."}`.
 * Each request is signed with a fresh token, so nothing is requested or stored before a call.
 */
struct UpbitConfig : public network::ClientCredentials<UpbitConfig> {
  /**
   * @brief Reads the keys from a JSON file; called by `from_json(filename)`. Nothing changes if it throws.
   * @param filename The file.
   * @throws std::runtime_error if the file cannot be read or parsed, or a key is missing, empty or not a string.
   */
  void from_json_impl(const std::string& filename) {
    std::ifstream ifs(filename);
    if (!ifs.is_open()) {
      throw std::runtime_error("Cannot open Upbit credential file: " + filename);
    }
    const std::string content(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>{});
    from_json_text_impl(content, "file " + filename);
  }

  /**
   * @brief Reads the keys from JSON text in the file's format; called by `from_json_text`. Nothing changes if it
   *   throws.
   * @param text The JSON document.
   * @param origin What error messages call the source; not a secret.
   * @throws std::runtime_error if the text cannot be parsed, or a key is missing, empty or not a string.
   */
  void from_json_text_impl(std::string_view text, const std::string& origin) {
    boost::system::error_code ec;
    const auto jv = json::parse(text, ec);
    if (ec || !jv.is_object()) {
      throw std::runtime_error("Failed to parse Upbit credential " + origin + ": not a JSON object");
    }
    const auto& doc = jv.as_object();
    const json::value* key = doc.if_contains(key_field());
    const json::value* secret = doc.if_contains(secret_field());
    if (
      !key || !secret || !key->is_string() || !secret->is_string() || key->get_string().empty() ||
      secret->get_string().empty()
    ) {
      throw std::runtime_error("Upbit credential " + origin + " should contain access_key and secret_key as strings");
    }
    key_ = key->get_string().c_str();
    secret_ = secret->get_string().c_str();
  }

  /**
   * @brief The credential file's field for the access key.
   * @return `"access_key"`.
   */
  static constexpr std::string_view key_field() noexcept {
    return "access_key";
  }

  /**
   * @brief The credential file's field for the secret key.
   * @return `"secret_key"`.
   */
  static constexpr std::string_view secret_field() noexcept {
    return "secret_key";
  }

  /**
   * @brief The API host.
   * @return `"api.upbit.com"`.
   */
  const char* host() const noexcept {
    return "api.upbit.com";
  }

  /**
   * @brief The HTTPS port.
   * @return `"443"`.
   */
  const char* port() const noexcept {
    return "443";
  }
};

} // namespace upbit
} // namespace algotradelib
