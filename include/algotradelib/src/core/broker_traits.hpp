#pragma once

#include "./instrument.hpp"

#include <array>
#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace algotradelib {

/**
 * @brief Describes one broker client to the library: its types, capabilities, call thunks and
 *   normalizers.
 *
 * Declared but never defined. To add a broker, specialize it for your client type in your own
 * code; no library file changes. A specialization holds only:
 *
 * - associated types and constants: `Client`, `Config`, `Account`, `BrokerTag`, `PlaceAck`,
 *   `Amendment`, `HistoryQuery`, `WorkingOrdersResult`, `name`, and the capability constants that
 *   `BrokerCaps` reads;
 * - call thunks that forward to the client's own functions, with the broker's own argument types;
 * - normalizers and converters, which hold no state and perform no I/O.
 *
 * A missing member is a compile error where it is first used. Assert
 * `ATL_ASSERT_BROKER(Client)` (`broker_verbs.hpp`) in one source file to compile every operation and
 * read every capability at once; it does not call `broker_name()` or `rate_limit_stats()`.
 *
 * | Member | Required |
 * |---|---|
 * | `Account`, `BrokerTag`, `Config`, `PlaceAck`, `Amendment`, `HistoryQuery`, `WorkingOrdersResult` | always |
 * | `name`, `blocking`, `data_only`, `has_trigger_price`, `supports_interval(BarInterval)` | always |
 * | `served_intervals`, the list `supports_interval` reads, for tools that name a broker's bars | never |
 * | every other `BrokerCaps` constant (`true` or `false`), and `sellable_source`, except the two below | always; none has a default |
 * | `working_orders_state_terminal` | where `has_working_orders` |
 * | `sellable_inquiry_basis` | where `sellable_source` is `INQUIRY` |
 * | `quote`, `bars`, `validate_bars`, `holdings`, `validate_place`, `place_order`, `replace_order`, `cancel_order`, `order_history`, `normalize_place`, `to_replacement`, `to_cancellation`, `to_history_query`, `rate_limit_stats` | always: every session calls them |
 * | `buying_power`, `sellable_quantity`, `commissions`, `working_orders` and `normalize_working_orders`, `instrument`, `calendar` and `validate_calendar`, `price_limits`, `trades`, `prices`, `depth`, `order_by_id`, `accounts` with `selector_of`, `display_of` and `type_of` (each taking a listing row) | where the capability that gates it is claimed |
 * | `display_of(const Account&)`, the account's number | where `has_account_discovery` is not claimed and `resolve_account` is used |
 * | `no_account()`, an `Account` for a session that reads market data only | optional: only where every account path refuses that value before I/O |
 * | `effective_route(Venue)`, the venue an order naming the given one reaches | optional: without it, the venue asked for is taken as the route |
 * | `demo_needs_real_market_data`, `requires_order_venue`, `token_minute_code`, `unique_order_references` | optional: read them through `BrokerSetup`, which gives each a default |
 * | `login_fields`, `market`: what a login asks for, and the market an account trades | optional, as `std::array<LoginField, N>` and `BrokerMarket`: read them through `BrokerSetup` |
 * | `base_currency(const InstrumentId&)`, what an order buys, as a currency code | optional: only where a buy's fee can be taken from it (`BrokerCaps::has_base_fee`) |
 * | `takes_amount(const InstrumentId&)`, whether an instrument takes an order by amount | optional: every instrument does without it, where `has_amount_order` |
 * | `has_fractional_quantity`, `true` where a limit order takes a fraction of a share or coin | optional: `false` without it |
 * | `OrderStream`, the broker's order-notice stream (`core/order_stream.hpp`) | optional: without it, `order_stream_t` is `NoStream` |
 * | `TradeStream`, the broker's stream that carries trades (`core/order_stream.hpp`) | optional: without it, `trade_stream_t` is `NoStream` |
 * | `DepthStream`, the broker's stream that carries books (`core/order_stream.hpp`) | optional: without it, `depth_stream_t` is `NoStream` |
 *
 * A blocking client (`blocking = true`) returns each result; an asynchronous one takes a
 * completion handler as its last argument. A market-data vendor can inherit `DataOnlyTraits<Tag>`,
 * which answers the account side.
 *
 * @tparam Client The broker client type.
 */
template <typename Client>
struct BrokerTraits;

/**
 * @brief One account from a broker's account list.
 *
 * @tparam Client The broker client type.
 */
template <typename Client>
struct AccountInfo {
  /**
   * @brief The account number as the broker reports it, for display only. Kiwoom and Toss give the full
   *   number: mask it before printing output that may be shared (the examples show the last four).
   *   `resolve_account` also uses it as the account's identity, matched against its `number` and required
   *   non-empty.
   */
  std::string display_number_;
  /** @brief The account type as the broker reported it; for display only. */
  std::string type_;
  /** @brief The value to bind a `BrokerSession` to this account with; its type is broker-specific. */
  typename BrokerTraits<Client>::Account selector_;
};

/** @brief One field of the JSON document a broker's config and account are read from (`from_json_text`). */
struct LoginField {
  /** @brief Its name in the document. */
  std::string_view name_;
  /** @brief Whether it must not be shown. */
  bool secret_{false};
  /** @brief Whether the document may leave it out. */
  bool optional_{false};
  /** @brief The value a document without it gets, or empty. */
  std::string_view default_{};
  /** @brief Whether only an account that trades needs it, not a login that reads market data. */
  bool trading_only_{false};
};

/** @brief The market a broker's account trades; without hours, the whole UTC day. */
struct BrokerMarket {
  /** @brief The instruments' and the calendar's country. */
  Country country_;
  /** @brief The instruments' venue. */
  Venue venue_;
  /** @brief The venue to name on an order where `BrokerSetup::requires_order_venue`. */
  Venue order_venue_;
  /** @brief The currency's code. */
  std::string_view currency_;
  /** @brief The regular session's open, from local midnight. */
  std::chrono::minutes open_{0};
  /** @brief Its close, from local midnight. */
  std::chrono::minutes close_{std::chrono::hours(24)};
  /** @brief The fixed offset from UTC that dates the account's day. */
  std::chrono::minutes utc_offset_{0};
};

namespace port_detail {

/** Always false, but dependent, so a `static_assert` fires only on instantiation. */
template <typename T>
constexpr bool dependent_false = false;

template <typename Traits, typename = void>
struct DemoNeedsRealMarketData : std::false_type {};
template <typename Traits>
struct DemoNeedsRealMarketData<Traits, std::void_t<decltype(Traits::demo_needs_real_market_data)>>
: std::bool_constant<Traits::demo_needs_real_market_data> {};

template <typename Traits, typename = void>
struct RequiresOrderVenue : std::false_type {};
template <typename Traits>
struct RequiresOrderVenue<Traits, std::void_t<decltype(Traits::requires_order_venue)>>
: std::bool_constant<Traits::requires_order_venue> {};

template <typename Traits, typename = void>
struct UniqueOrderReferences : std::false_type {};
template <typename Traits>
struct UniqueOrderReferences<Traits, std::void_t<decltype(Traits::unique_order_references)>>
: std::bool_constant<Traits::unique_order_references> {};

template <typename Traits, typename = void>
struct TokenMinuteCode {
  static constexpr std::string_view value{};
};
template <typename Traits>
struct TokenMinuteCode<Traits, std::void_t<decltype(Traits::token_minute_code)>> {
  static constexpr std::string_view value = Traits::token_minute_code;
};

template <typename Traits, typename = void>
struct LoginFields {
  static constexpr std::array<LoginField, 0> value{};
};
template <typename Traits>
struct LoginFields<
  Traits, std::enable_if_t<std::is_same_v<typename decltype(Traits::login_fields)::value_type, LoginField>>
> {
  static constexpr auto value = Traits::login_fields;
};

template <typename Traits, typename = void>
struct StatedMarket {
  static constexpr std::optional<BrokerMarket> value{};
};
template <typename Traits>
struct StatedMarket<Traits, std::enable_if_t<std::is_same_v<decltype(Traits::market), const BrokerMarket>>> {
  static constexpr std::optional<BrokerMarket> value{Traits::market};
};

template <typename Config, typename = void>
struct HasDemo : std::false_type {};
template <typename Config>
struct HasDemo<Config, std::void_t<decltype(std::declval<const Config&>().is_demo_)>> : std::true_type {};

template <typename Traits, typename = void>
struct StatedDemo : std::false_type {};
template <typename Traits>
struct StatedDemo<Traits, std::void_t<typename Traits::Config>> : HasDemo<typename Traits::Config> {};

} // namespace port_detail

/**
 * @brief Whether a config is a demo login's.
 * @param config The config, after `from_json_text`.
 * @return Its `is_demo_`; `false` for a broker whose config has none.
 */
template <typename Config>
bool is_demo_login(const Config& config) {
  if constexpr (port_detail::HasDemo<Config>::value) {
    return config.is_demo_;
  } else {
    static_cast<void>(config);
    return false;
  }
}

/**
 * @brief What a program must know to set up a broker, from the optional members of its traits.
 * @tparam Traits The broker's `BrokerTraits<Client>`, or a session's `Traits`.
 */
template <typename Traits>
struct BrokerSetup {
  /** @brief Whether a demo account reads reference data and the calendar with a real login; `false` if not stated. */
  static constexpr bool demo_needs_real_market_data = port_detail::DemoNeedsRealMarketData<Traits>::value;
  /** @brief Whether the broker refuses an order that names no venue; `false` if not stated. */
  static constexpr bool requires_order_venue = port_detail::RequiresOrderVenue<Traits>::value;
  /** @brief Whether the broker never gives an order's reference to another order; `false` if not stated. */
  static constexpr bool unique_order_references = port_detail::UniqueOrderReferences<Traits>::value;
  /** @brief The broker's code for a second access token asked within a minute; empty if not stated. */
  static constexpr std::string_view token_minute_code = port_detail::TokenMinuteCode<Traits>::value;
  /** @brief The login's fields, an array of `LoginField`; empty if not stated. */
  static constexpr auto login_fields = port_detail::LoginFields<Traits>::value;
  /** @brief The market an account trades; empty if not stated. */
  static constexpr std::optional<BrokerMarket> market = port_detail::StatedMarket<Traits>::value;
  /** @brief Whether the broker's config has a demo environment; `false` if not stated. */
  static constexpr bool has_demo = port_detail::StatedDemo<Traits>::value;
};

} // namespace algotradelib
