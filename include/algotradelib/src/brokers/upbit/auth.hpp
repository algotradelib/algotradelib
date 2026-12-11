#pragma once

#include "./config.hpp"

#include "../common/adapter.hpp"

#include <openssl/evp.h>
#include <openssl/rand.h>
#include <boost/json.hpp>

#include <array>
#include <cstddef>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace algotradelib::upbit::detail {

// https://docs.upbit.com/kr/reference/auth

/** @brief Request parameters in the order they are sent and signed. */
using Fields = std::vector<std::pair<std::string, std::string>>;

/**
 * @brief The parameters as Upbit hashes them: `key=value&...`, not URL-encoded, repeated keys repeated.
 * @param fields The parameters.
 * @return The text.
 */
inline std::string signed_query(const Fields& fields) {
  std::string text;
  for (const auto& [key, value] : fields) {
    if (!text.empty()) {
      text += '&';
    }
    text += key + '=' + value;
  }
  return text;
}

/**
 * @brief The parameters as a URL query: values percent-encoded, keys (such as `states[]`) as written.
 * @param fields The parameters.
 * @return The text, without the leading `?`.
 */
inline std::string url_query(const Fields& fields) {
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
 * @brief The parameters as a JSON body, every value a string, in order.
 * @param fields The parameters.
 * @return The body.
 */
inline std::string json_body(const Fields& fields) {
  json::object body;
  for (const auto& [key, value] : fields) {
    body[key] = value;
  }
  return json::serialize(body);
}

/**
 * @brief Lowercase SHA-512 hex of a text.
 * @param text The text.
 * @return 128 hex digits.
 */
inline std::string sha512_hex(std::string_view text) {
  static constexpr char hex[] = "0123456789abcdef";
  std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
  unsigned length = 0;
  if (EVP_Digest(text.data(), text.size(), digest.data(), &length, EVP_sha512(), nullptr) != 1 || length != 64) {
    throw std::runtime_error("SHA-512 failed");
  }
  std::string out;
  out.reserve(128);
  for (unsigned i = 0; i < length; ++i) {
    out += hex[digest[i] >> 4];
    out += hex[digest[i] & 0x0F];
  }
  return out;
}

/**
 * @brief Base64url without padding.
 * @param input The bytes.
 * @return The text.
 */
inline std::string base64url(std::string_view input) {
  std::string out(4 * ((input.size() + 2) / 3) + 1, '\0');
  const auto count = EVP_EncodeBlock(
    reinterpret_cast<unsigned char*>(out.data()), reinterpret_cast<const unsigned char*>(input.data()),
    static_cast<int>(input.size())
  );
  out.resize(static_cast<std::size_t>(count));
  for (auto& ch : out) {
    if (ch == '+') {
      ch = '-';
    } else if (ch == '/') {
      ch = '_';
    }
  }
  while (!out.empty() && out.back() == '=') {
    out.pop_back();
  }
  return out;
}

/**
 * @brief A random UUID, version 4.
 * @return The UUID in its 36-character form.
 * @throws std::runtime_error if no random bytes are available.
 */
inline std::string random_uuid() {
  std::array<unsigned char, 16> bytes{};
  if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) {
    throw std::runtime_error("no random bytes for a nonce");
  }
  bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0F) | 0x40);
  bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3F) | 0x80);
  char text[37];
  std::snprintf(
    text, sizeof text, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", bytes[0], bytes[1],
    bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7], bytes[8], bytes[9], bytes[10], bytes[11], bytes[12],
    bytes[13], bytes[14], bytes[15]
  );
  return std::string(text, 36);
}

/**
 * @brief An HS512 token for one request.
 * @param config The keys.
 * @param query The parameters as `signed_query` writes them; empty for none (no hash is sent).
 * @param nonce The nonce; a fresh UUID for every request.
 * @return The token, for `Authorization: Bearer`.
 * @throws std::runtime_error if hashing or signing fails.
 */
inline std::string token(const UpbitConfig& config, std::string_view query, const std::string& nonce) {
  json::object claims;
  claims["access_key"] = config.key();
  claims["nonce"] = nonce;
  if (!query.empty()) {
    claims["query_hash"] = sha512_hex(query);
    claims["query_hash_alg"] = "SHA512";
  }
  auto message = base64url(R"({"alg":"HS512","typ":"JWT"})") + "." + base64url(json::serialize(claims));
  std::array<unsigned char, EVP_MAX_MD_SIZE> mac{};
  std::size_t length = 0;
  const auto& secret = config.secret();
  if (
    EVP_Q_mac(
      nullptr, "HMAC", nullptr, "SHA512", nullptr, secret.data(), secret.size(),
      reinterpret_cast<const unsigned char*>(message.data()), message.size(), mac.data(), mac.size(), &length
    ) == nullptr ||
    length != 64
  ) {
    throw std::runtime_error("HMAC-SHA512 failed");
  }
  message += '.';
  message += base64url(std::string_view(reinterpret_cast<const char*>(mac.data()), length));
  return message;
}

/**
 * @brief The `Authorization` header value for one request, with a fresh nonce.
 * @param config The keys.
 * @param fields The request's parameters (query or body).
 * @return `Bearer <token>`.
 * @throws std::runtime_error if hashing, signing or the nonce fails.
 */
inline std::string authorization(const UpbitConfig& config, const Fields& fields) {
  return "Bearer " + token(config, signed_query(fields), random_uuid());
}

} // namespace algotradelib::upbit::detail
