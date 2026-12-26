#pragma once

#include "./calendar_cache.hpp"
#include "./http_client.hpp"
#include "./token_store.hpp"

#include <memory>
#include <type_traits>
#include <utility>

namespace algotradelib {
namespace network {

/** @brief What the clients of a run share, across processes too; each takes those its constructor accepts. */
struct ClientStores {
  /** @brief Where clients share access tokens, or null for each to keep its own (Toss needs it shared). */
  std::shared_ptr<TokenStore> tokens_;
  /** @brief Where clients share a trading calendar, or null; only KIS's client takes one, to save requests. */
  std::shared_ptr<CalendarCache> calendars_;
};

/**
 * @brief Returns a TLS context for brokers' clients that verifies certificates with the system's roots.
 * @return The context; clients borrow it, so it outlives them.
 */
inline std::unique_ptr<ssl::context> verified_tls() {
  auto tls = std::make_unique<ssl::context>(ssl::context::tls_client);
  tls->set_default_verify_paths();
#if defined(_WIN32)
  if (::SSL_CTX_load_verify_store(tls->native_handle(), "org.openssl.winstore:") != 1) {
    throw beast::system_error(beast::error_code(static_cast<int>(::ERR_get_error()), net::error::get_ssl_category()));
  }
#endif
  tls->set_verify_mode(ssl::verify_peer);
  return tls;
}

/**
 * @brief Constructs a blocking client with the run's stores; sends nothing.
 *
 * The client gets the token store always, and the calendar cache when its constructor takes one as a fifth
 * argument. A client of another shape, or whose constructor is a variadic forwarding template (it counts as
 * taking five arguments and then fails in its own body), is constructed by hand. The stores are passed as const
 * lvalues, so a constructor taking `std::shared_ptr<TokenStore>&&` fails inside `std::make_shared`.
 *
 * @tparam Client A client constructible as `Client(ssl::context&, Config, HttpClientOptions,
 *   std::shared_ptr<TokenStore>)`, optionally with a trailing `std::shared_ptr<CalendarCache>`.
 * @tparam Config The client's configuration type, `BrokerTraits<Client>::Config`.
 * @param context The TLS context; borrowed, and must outlive the client.
 * @param config The credentials and environment.
 * @param options HTTP options, pacing included; nothing is added here, and a client may choose its own pacing when
 *   none is set (Alpaca, Upbit and Binance do).
 * @param stores The run's stores.
 * @return The client.
 */
template <typename Client, typename Config>
std::shared_ptr<Client> make_client(
  ssl::context& context, Config config, HttpClientOptions options, const ClientStores& stores
) {
  constexpr bool takes4 =
    std::is_constructible_v<Client, ssl::context&, Config, HttpClientOptions, std::shared_ptr<TokenStore>>;
  constexpr bool takes5 = std::is_constructible_v<
    Client, ssl::context&, Config, HttpClientOptions, std::shared_ptr<TokenStore>, std::shared_ptr<CalendarCache>
  >;
  static_assert(
    takes4 || takes5,
    "Client is not constructible from (ssl::context&, Config, HttpClientOptions, shared_ptr<TokenStore>[, "
    "shared_ptr<CalendarCache>]): check that Config is BrokerTraits<Client>::Config, or construct it by hand"
  );
  if constexpr (takes5) {
    return std::make_shared<Client>(context, std::move(config), std::move(options), stores.tokens_, stores.calendars_);
  } else if constexpr (takes4) {
    return std::make_shared<Client>(context, std::move(config), std::move(options), stores.tokens_);
  }
}

/**
 * @brief `make_client` paced at one request a second, the rate a KIS demo key is refused above; sends nothing.
 * @tparam Client The broker's blocking client.
 * @tparam Config Its config.
 * @param context The TLS context; borrowed, and must outlive the client.
 * @param config The config.
 * @param stores The stores.
 * @return The client.
 */
template <typename Client, typename Config>
std::shared_ptr<Client> paced_client(ssl::context& context, Config config, const ClientStores& stores) {
  HttpClientOptions paced;
  paced.rate_limit_ = RateLimitBudget{1, 1, 0};
  return make_client<Client>(context, std::move(config), std::move(paced), stores);
}

namespace client_stores_detail {

/** @brief Whether `Client::default_rate_limit()` gives a `RateLimitBudget`. */
template <typename Client, typename = void>
struct has_default_rate_limit : std::false_type {};

/** @brief Whether `Client::default_rate_limit()` gives a `RateLimitBudget`. */
template <typename Client>
struct has_default_rate_limit<Client, std::void_t<decltype(Client::default_rate_limit())>>
: std::is_convertible<decltype(Client::default_rate_limit()), RateLimitBudget> {};

} // namespace client_stores_detail

/**
 * @brief `make_client` paced for a long-lived run: the client's own `default_rate_limit()` when it has one, else as
 *   `paced_client`; sends nothing.
 * @tparam Client The broker's blocking client.
 * @tparam Config Its config.
 * @param context The TLS context; borrowed, and must outlive the client.
 * @param config The config.
 * @param stores The stores.
 * @return The client.
 */
template <typename Client, typename Config>
std::shared_ptr<Client> run_paced_client(ssl::context& context, Config config, const ClientStores& stores) {
  if constexpr (client_stores_detail::has_default_rate_limit<Client>::value) {
    HttpClientOptions paced;
    paced.rate_limit_ = Client::default_rate_limit();
    return make_client<Client>(context, std::move(config), std::move(paced), stores);
  } else {
    return paced_client<Client>(context, std::move(config), stores);
  }
}

} // namespace network
} // namespace algotradelib
