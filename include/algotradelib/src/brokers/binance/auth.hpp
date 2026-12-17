#pragma once

#include "../common/adapter.hpp"

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace algotradelib::binance::detail {

// https://developers.binance.com/docs/binance-spot-api-docs/rest-api/request-security

/** @brief Request parameters in the order they are sent and signed. */
using Fields = std::vector<std::pair<std::string, std::string>>;

/**
 * @brief The parameters as a URL query, `key=value&...`, values percent-encoded; also the text an Ed25519 signature
 *   covers.
 * @param fields The parameters.
 * @return The text, without the leading `?`.
 */
inline std::string query(const Fields& fields) {
  std::string text;
  for (const auto& [key, value] : fields) {
    if (!text.empty()) {
      text += '&';
    }
    text += key + '=' + broker_detail::query_encode(value);
  }
  return text;
}

/**
 * @brief Standard base64 with padding.
 * @param input The bytes.
 * @return The text.
 */
inline std::string base64(std::string_view input) {
  std::string out(4 * ((input.size() + 2) / 3) + 1, '\0');
  const auto count = EVP_EncodeBlock(
    reinterpret_cast<unsigned char*>(out.data()), reinterpret_cast<const unsigned char*>(input.data()),
    static_cast<int>(input.size())
  );
  out.resize(static_cast<std::size_t>(count));
  return out;
}

/**
 * @brief An Ed25519 private key held by OpenSSL, which signs requests; its bytes are never copied out.
 */
class Signer {
public:
  /**
   * @brief Loads an unencrypted private key and requires it to be Ed25519.
   * @param text The key's PEM text, or its base64 body on one line; whitespace around it is ignored.
   * @return The signer.
   * @throws std::runtime_error if the text is not an unencrypted PEM key or the key is not Ed25519; the message
   *   carries nothing of the text.
   */
  static Signer from_pem(std::string_view text) {
    constexpr std::string_view space = " \t\r\n";
    text.remove_prefix(std::min(text.find_first_not_of(space), text.size()));
    text = text.substr(0, text.find_last_not_of(space) + 1);
    const std::string pem = text.find("-----BEGIN") != std::string_view::npos ?
      std::string(text) + "\n" :
      "-----BEGIN PRIVATE KEY-----\n" + std::string(text) + "\n-----END PRIVATE KEY-----\n";
    std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new_mem_buf(pem.c_str(), -1), &BIO_free);
    if (!bio) {
      throw std::runtime_error("Binance: the secret key could not be read");
    }
    // A password callback that gives none, so an encrypted key is refused instead of prompting on a terminal.
    Key key(
      PEM_read_bio_PrivateKey(
        bio.get(), nullptr,
        [](char*, int, int, void*) {
          return -1;
        },
        nullptr
      ),
      &EVP_PKEY_free
    );
    if (!key) {
      throw std::runtime_error("Binance: the secret key is not an unencrypted PEM private key");
    }
    if (EVP_PKEY_get_id(key.get()) != EVP_PKEY_ED25519) {
      throw std::runtime_error("Binance: the private key is not Ed25519");
    }
    return Signer(std::move(key));
  }

  /**
   * @brief Signs a payload.
   * @param payload The text, such as a request's query.
   * @return The signature in base64.
   * @throws std::runtime_error if signing fails.
   */
  std::string sign(std::string_view payload) const {
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    unsigned char signature[64];
    std::size_t length = sizeof(signature);
    if (
      !context || EVP_DigestSignInit(context.get(), nullptr, nullptr, nullptr, key_.get()) != 1 ||
      EVP_DigestSign(
        context.get(), signature, &length, reinterpret_cast<const unsigned char*>(payload.data()), payload.size()
      ) != 1 ||
      length != sizeof(signature)
    ) {
      throw std::runtime_error("Ed25519 signing failed");
    }
    return base64(std::string_view(reinterpret_cast<const char*>(signature), length));
  }

private:
  using Key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;

  explicit Signer(Key key) : key_(std::move(key)) {}

  Key key_;
};

/**
 * @brief A signed request's query: the parameters, then `timestamp`, then the `signature` over everything before it.
 * @param fields The parameters.
 * @param timestamp The request time, in Unix milliseconds.
 * @param signer The key.
 * @return The query, without the leading `?`.
 * @throws std::runtime_error if signing fails.
 */
inline std::string signed_query(const Fields& fields, std::int64_t timestamp, const Signer& signer) {
  auto all = fields;
  all.emplace_back("timestamp", std::to_string(timestamp));
  auto text = query(all);
  const auto signature = signer.sign(text);
  text += "&signature=" + broker_detail::query_encode(signature);
  return text;
}

} // namespace algotradelib::binance::detail
