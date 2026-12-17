#pragma once

#include "./auth.hpp"

#include "../common/credentials.hpp"

#include <boost/json.hpp>

#include <stdexcept>
#include <string>
#include <string_view>

namespace algotradelib {

namespace json = boost::json;

namespace binance {

/**
 * @brief Binance Spot testnet credentials: the API key and its Ed25519 private key.
 *
 * Load them with `from_json(filename)` or `from_json_text(text, origin)`:
 * `{"api_key": "...", "secret_key": "..."}`, the secret key being the key's PEM text or its base64 body on one line.
 * Both load the key and refuse one that does not load.
 * The library speaks to the Spot testnet only, which is its demo environment: `"demo": false` is refused here, and
 * `is_demo_ = false` by the client.
 */
struct Config {
  /** @brief Whether this is the testnet, the only environment the library serves; `true` unless set otherwise. */
  bool is_demo_ = true;

  /**
   * @brief Reads a credential file. Nothing changes if it throws.
   * @param filename The file.
   * @throws std::runtime_error if the file cannot be read, or `from_json_text` refuses it.
   */
  void from_json(const std::string& filename) {
    const std::string content = adapter::read_credential_file(filename, "Binance");
    from_json_text(content, "file " + filename);
  }

  /**
   * @brief Reads a credential document and loads its key. Nothing changes if it throws.
   * @param text The JSON document.
   * @param origin What error messages call the source; not a secret.
   * @throws std::runtime_error if the text is not a JSON object, a key is missing or not a string, the API key is
   *   empty, the secret key does not load as an unencrypted Ed25519 key, or `"demo"` is not `true` when present; no
   *   message carries the secret key.
   */
  void from_json_text(std::string_view text, const std::string& origin) {
    boost::system::error_code ec;
    const auto value = json::parse(text, ec);
    if (ec || !value.is_object()) {
      throw std::runtime_error("Failed to parse Binance credential " + origin + ": not a JSON object");
    }
    const auto& doc = value.as_object();
    if (const auto* demo = doc.if_contains("demo")) {
      if (!demo->is_bool() || !demo->get_bool()) {
        throw std::runtime_error(
          "Binance credential " + origin + " has a \"demo\" that is not true: the library serves the Spot testnet only"
        );
      }
    }
    const auto* key = doc.if_contains(api_key_field());
    const auto* secret = doc.if_contains(secret_key_field());
    if (!key || !secret || !key->is_string() || !secret->is_string() || key->get_string().empty()) {
      throw std::runtime_error("Binance credential " + origin + " should contain api_key and secret_key as strings");
    }
    const std::string_view secret_text(secret->get_string().data(), secret->get_string().size());
    try {
      detail::Signer::from_pem(secret_text);
    } catch (const std::runtime_error&) {
      throw std::runtime_error(
        "Binance credential " + origin +
        ": secret_key is not an unencrypted Ed25519 private key, as PEM text or its whole base64 body on one line"
      );
    }
    api_key_ = key->get_string().c_str();
    secret_key_ = std::string(secret_text);
    is_demo_ = true;
  }

  /**
   * @brief The credential document's field for the API key.
   * @return `"api_key"`.
   */
  static constexpr std::string_view api_key_field() noexcept {
    return "api_key";
  }

  /**
   * @brief The credential document's field for the private key.
   * @return `"secret_key"`.
   */
  static constexpr std::string_view secret_key_field() noexcept {
    return "secret_key";
  }

  /**
   * @brief Returns the API key.
   * @return The key; do not log it.
   */
  const std::string& api_key() const noexcept {
    return api_key_;
  }

  /**
   * @brief Returns the Ed25519 private key, as the document gave it.
   * @return The key's PEM text or base64 body; do not log it.
   */
  const std::string& secret_key() const noexcept {
    return secret_key_;
  }

  /**
   * @brief The Spot testnet's REST host; the library has no other.
   * @return `"testnet.binance.vision"`.
   */
  const char* host() const noexcept {
    return "testnet.binance.vision";
  }

  /**
   * @brief The Spot testnet's WebSocket API host, which carries the user data stream; the library has no other.
   * @return `"ws-api.testnet.binance.vision"`.
   */
  const char* ws_api_host() const noexcept {
    return "ws-api.testnet.binance.vision";
  }

  /**
   * @brief The HTTPS port.
   * @return `"443"`.
   */
  const char* port() const noexcept {
    return "443";
  }

private:
  std::string api_key_;
  std::string secret_key_;
};

} // namespace binance
} // namespace algotradelib
