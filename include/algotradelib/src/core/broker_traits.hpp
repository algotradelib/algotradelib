#pragma once

#include <string>
#include <string_view>
#include <type_traits>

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
 * | every other `BrokerCaps` constant (`true` or `false`), and `sellable_source`, except the two below | always; none has a default |
 * | `working_orders_state_terminal` | where `has_working_orders` |
 * | `sellable_inquiry_basis` | where `sellable_source` is `INQUIRY` |
 * | `quote`, `bars`, `validate_bars`, `holdings`, `validate_place`, `place_order`, `replace_order`, `cancel_order`, `order_history`, `normalize_place`, `to_replacement`, `to_cancellation`, `to_history_query`, `rate_limit_stats` | always: every session calls them |
 * | `buying_power`, `sellable_quantity`, `commissions`, `working_orders` and `normalize_working_orders`, `instrument`, `calendar` and `validate_calendar`, `price_limits`, `trades`, `prices`, `depth`, `order_by_id`, `accounts` with `selector_of`, `display_of` and `type_of` (each taking a listing row) | where the capability that gates it is claimed |
 * | `display_of(const Account&)`, the account's number | where `has_account_discovery` is not claimed and `resolve_account` is used |
 * | `no_account()`, an `Account` for a session that reads market data only | optional: only where every account path refuses that value before I/O |
 * | `effective_route(Venue)`, the venue an order naming the given one reaches | optional: without it, the venue asked for is taken as the route |
 * | `demo_needs_real_market_data`, `requires_order_venue`, `token_minute_code` | optional: read them through `BrokerSetup`, which gives each a default |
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
struct TokenMinuteCode {
  static constexpr std::string_view value{};
};
template <typename Traits>
struct TokenMinuteCode<Traits, std::void_t<decltype(Traits::token_minute_code)>> {
  static constexpr std::string_view value = Traits::token_minute_code;
};

} // namespace port_detail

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
  /** @brief The broker's code for a second access token asked within a minute; empty if not stated. */
  static constexpr std::string_view token_minute_code = port_detail::TokenMinuteCode<Traits>::value;
};

} // namespace algotradelib
