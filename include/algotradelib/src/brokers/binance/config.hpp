#pragma once

#include <boost/json.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>

namespace algotradelib {

namespace json = boost::json;

namespace binance {

/**
 * @brief Binance Spot testnet credentials: the API key and the path of its Ed25519 private key file.
 *
 * Load them with `from_json(filename)` or `from_json_text(text, origin)`:
 * `{"api_key": "...", "private_key_path": "/absolute/path.pem"}`. Neither reads the key file; the client opens it.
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
    std::ifstream ifs(filename);
    if (!ifs.is_open()) {
      throw std::runtime_error("Cannot open Binance credential file: " + filename);
    }
    const std::string content(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>{});
    from_json_text(content, "file " + filename);
  }

  /**
   * @brief Reads a credential document, without opening the key file. Nothing changes if it throws.
   * @param text The JSON document.
   * @param origin What error messages call the source; not a secret.
   * @throws std::runtime_error if the text is not a JSON object, the API key is missing, empty or not a string, the
   *   key path is missing, empty or not absolute, or `"demo"` is not `true` when present.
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
    const auto* path = doc.if_contains(private_key_path_field());
    if (!key || !path || !key->is_string() || !path->is_string() || key->get_string().empty()) {
      throw std::runtime_error(
        "Binance credential " + origin + " should contain api_key and private_key_path as strings"
      );
    }
    const std::string file = path->get_string().c_str();
    if (file.empty() || !std::filesystem::path(file).is_absolute()) {
      throw std::runtime_error("Binance credential " + origin + " should give private_key_path as an absolute path");
    }
    api_key_ = key->get_string().c_str();
    private_key_path_ = file;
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
   * @brief The credential document's field for the private key file's path.
   * @return `"private_key_path"`.
   */
  static constexpr std::string_view private_key_path_field() noexcept {
    return "private_key_path";
  }

  /**
   * @brief Returns the API key.
   * @return The key; do not log it.
   */
  const std::string& api_key() const noexcept {
    return api_key_;
  }

  /**
   * @brief Returns the path of the Ed25519 private key file.
   * @return The absolute path.
   */
  const std::string& private_key_path() const noexcept {
    return private_key_path_;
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
  std::string private_key_path_;
};

} // namespace binance
} // namespace algotradelib
