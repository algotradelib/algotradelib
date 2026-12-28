#pragma once

#include "./broker_traits.hpp"
#include "./market_data.hpp"
#include "./types.hpp"

#include <string_view>
#include <type_traits>
#include <utility>

namespace algotradelib {

namespace caps_detail {

/**
 * Reads `T::working_orders_state_terminal` where `T::has_working_orders` is true, and answers false where
 * it is not: the question is asked only of a broker that lists working orders, so only that broker must
 * answer it. `T` is a traits specialization or a hand-written capability set.
 */
template <typename T>
constexpr bool terminal_working_state() {
  if constexpr (T::has_working_orders) {
    return T::working_orders_state_terminal;
  } else {
    return false;
  }
}

/**
 * Reads `T::sellable_inquiry_basis` where `T::sellable_source` is `INQUIRY`, and answers an unestablished
 * basis where it is not: no inquiry is made there, so no figure needs one. `T` is a traits
 * specialization or a hand-written capability set.
 */
template <typename T>
constexpr SellableBasis inquiry_basis() {
  if constexpr (T::sellable_source == SellableSource::INQUIRY) {
    return T::sellable_inquiry_basis;
  } else {
    return SellableBasis{};
  }
}

/** Whether traits `T` declare `base_currency(instrument)`; see `BrokerCaps::has_base_fee`. */
template <typename T, typename = void>
struct names_base_currency : std::false_type {};

template <typename T>
struct names_base_currency<T, std::void_t<decltype(T::base_currency(std::declval<const InstrumentId&>()))>>
: std::true_type {};

/** Whether traits `T` declare `has_fractional_quantity` as `true`. */
template <typename T, typename = void>
struct takes_fractions : std::false_type {};

template <typename T>
struct takes_fractions<T, std::void_t<decltype(T::has_fractional_quantity)>>
: std::bool_constant<T::has_fractional_quantity> {};

/** Whether traits or capability set `T` declare `has_amount_order` as `true`. */
template <typename T, typename = void>
struct takes_amounts : std::false_type {};

template <typename T>
struct takes_amounts<T, std::void_t<decltype(T::has_amount_order)>> : std::bool_constant<T::has_amount_order> {};

/** Whether `T` declares `takes_amount(instrument)`; see `BrokerCaps::takes_amount`. */
template <typename T, typename = void>
struct names_amount_instruments : std::false_type {};

template <typename T>
struct names_amount_instruments<T, std::void_t<decltype(T::takes_amount(std::declval<const InstrumentId&>()))>>
: std::true_type {};

/** Returns `T::takes_amount(instrument)`, `true` where `T` does not declare it. */
template <typename T>
bool takes_amount([[maybe_unused]] const InstrumentId& instrument) {
  if constexpr (names_amount_instruments<T>::value) {
    return T::takes_amount(instrument);
  } else {
    return true;
  }
}

} // namespace caps_detail

/**
 * @brief What one broker client implements, as compile-time constants.
 *
 * Gate broker-specific code with `if constexpr` on these, so one strategy compiles against every
 * broker. A traits specialization must answer every constant (none has a default);
 * `working_orders_state_terminal` and `sellable_inquiry_basis` only where the inquiry they describe
 * exists. `ATL_ASSERT_BROKER` reads them all.
 *
 * A capability says the broker implements an operation, not that every account may call it: KIS
 * does not offer its modifiable-order inquiry to demo accounts, so its adapter answers that read
 * from the daily order inquiry there instead.
 *
 * @tparam Client The broker client type.
 */
template <typename Client>
struct BrokerCaps {
  /** @brief The traits specialization the constants are read from. */
  using Traits = BrokerTraits<Client>;

  /** @brief Whether the broker lists the selectable accounts. */
  static constexpr bool has_account_discovery = Traits::has_account_discovery;

  /** @brief Whether the broker accepts an idempotency key (`OrderRequest::client_order_id_`). */
  static constexpr bool has_client_order_id = Traits::has_client_order_id;

  /**
   * @brief Whether the broker lists the orders still open to amendment. A listing shows only what the
   *   broker's API lists (at Toss, not orders of types placed outside it).
   */
  static constexpr bool has_working_orders = Traits::has_working_orders;

  /** @brief Whether the broker reports the quantity still amendable on an open order. */
  static constexpr bool has_amendable_quantity = Traits::has_amendable_quantity;

  /**
   * @brief Whether the working-order listing can show a terminal status (filled, cancelled, ...).
   *
   * `false` for KIS, Toss and Kiwoom: their listings show only open orders. Then an order that
   * leaves the listing has no terminal `on_order_update`; read its outcome from holdings or an order
   * inquiry instead of waiting for one. `false` here when `has_working_orders` is `false`.
   */
  static constexpr bool working_orders_state_terminal = caps_detail::terminal_working_state<Traits>();

  /**
   * @brief Whether the adapter sends trigger prices (stop-limit orders).
   *
   * When `false`, `BrokerSession` refuses a placement or modification carrying a trigger
   * (`unsupported_trigger_price`) before the adapter runs; cancellations are unaffected. `true` for
   * KIS and Kiwoom, `false` for Toss.
   */
  static constexpr bool has_trigger_price = Traits::has_trigger_price;

  /** @brief Whether the adapter sends a market buy sized by `OrderRequest::order_amount_`; when `false`, `BrokerSession` refuses one. */
  static constexpr bool has_amount_order = Traits::has_amount_order;

  /**
   * @brief Tests whether the broker takes an order by amount on an instrument; requires `has_amount_order`.
   * @param instrument The instrument.
   * @return `true` for every instrument where the traits do not declare it.
   */
  static bool takes_amount(const InstrumentId& instrument) {
    return caps_detail::takes_amount<Traits>(instrument);
  }

  /**
   * @brief Whether the client is a market-data source that takes no orders (built on
   *   `DataOnlyTraits`).
   *
   * Binding such a client as the trading session of `live::SessionExecutor` or `live::SessionSource`
   * does not compile. Calling `place` or `holdings` on its session directly fails at run time.
   */
  static constexpr bool data_only = Traits::data_only;

  /** @brief Whether the broker can look up one order by its id. */
  static constexpr bool has_order_by_id = Traits::has_order_by_id;

  /** @brief Whether the broker can cancel part of an order. */
  static constexpr bool has_partial_cancel = Traits::has_partial_cancel;

  /** @brief Whether an order-history inquiry needs a date range (`OrderHistoryQuery::from_`). */
  static constexpr bool history_requires_range = Traits::history_requires_range;

  /**
   * @brief Whether an order-history answer can carry a cursor to the next page.
   *
   * When `false`, the adapter returns the whole history in one answer.
   */
  static constexpr bool has_history_cursor = Traits::has_history_cursor;

  /**
   * @brief Whether an order-history inquiry accepts a row limit (`OrderHistoryQuery::limit_`).
   *
   * `false` for KIS, which refuses a query with a limit (`INVALID_ARGUMENT`, before any I/O).
   */
  static constexpr bool has_history_limit = Traits::has_history_limit;

  /** @brief Whether an order-history inquiry can filter by symbol. */
  static constexpr bool has_history_symbol_filter = Traits::has_history_symbol_filter;

  /**
   * @brief Whether an order-history inquiry needs a symbol (`OrderHistoryQuery::symbol_`).
   *
   * When `true`, `live::SessionSource` asks the history once per instrument it must settle.
   */
  static constexpr bool history_requires_symbol = Traits::history_requires_symbol;

  /** @brief Whether the broker publishes the order book (`depth`). */
  static constexpr bool has_depth = Traits::has_depth;

  /** @brief Whether the broker publishes the day's price limits. */
  static constexpr bool has_price_limits = Traits::has_price_limits;

  /** @brief Whether the broker publishes recent trades. */
  static constexpr bool has_trade_prints = Traits::has_trade_prints;

  /** @brief Whether the broker quotes several instruments in one request. */
  static constexpr bool has_batch_prices = Traits::has_batch_prices;

  /** @brief Whether the broker reports buying power. */
  static constexpr bool has_buying_power = Traits::has_buying_power;

  /**
   * @brief Whether the broker can also say how many shares are affordable.
   *
   * `true` for Kiwoom (per margin tier), `false` for Toss and KIS. The port returns only the
   * amount; reach the quantity through `session.client()`.
   */
  static constexpr bool has_buying_power_quantity = Traits::has_buying_power_quantity;

  /**
   * @brief Where the library gets the sellable quantity: `HOLDINGS` costs nothing, `INQUIRY` one
   *   request per instrument sold, `NONE` means it is not available.
   */
  static constexpr SellableSource sellable_source = Traits::sellable_source;

  /**
   * @brief What a sellable figure from the per-instrument inquiry covers.
   *
   * Set only where `sellable_source` is `INQUIRY` (unestablished otherwise). If unestablished,
   * checked sells are refused.
   */
  static constexpr SellableBasis sellable_inquiry_basis = caps_detail::inquiry_basis<Traits>();

  /** @brief Whether the broker publishes the account's commission rates. */
  static constexpr bool has_commission_schedule = Traits::has_commission_schedule;

  /** @brief Whether the broker publishes instrument reference data. */
  static constexpr bool has_reference_data = Traits::has_reference_data;

  /**
   * @brief Whether one reference-data request can cover several instruments.
   *
   * Toss takes up to 200 symbols; KIS one. The port asks for one; use `session.client()` for more.
   */
  static constexpr bool has_batch_reference_data = Traits::has_batch_reference_data;

  /** @brief Whether the broker publishes the trading calendar. */
  static constexpr bool has_calendar = Traits::has_calendar;

  /**
   * @brief Whether one calendar request covers a span of dates.
   *
   * KIS answers from a base date onward; Toss answers the requested day and the trading day either
   * side.
   */
  static constexpr bool has_calendar_range = Traits::has_calendar_range;

  /**
   * @brief Whether the adapter fills each open day's session hours (`TradingDay::regular_`, `extended_`); a live
   *   loop over such a broker takes the market phase from them (`strategy::stated_session_phase`).
   */
  static constexpr bool has_calendar_sessions = Traits::has_calendar_sessions;

  /**
   * @brief Whether a buy's fee can be taken from what it bought, so that holdings show less than it filled.
   *
   * `true` where the traits declare `base_currency(instrument)`. A hand-written capability set may leave it out,
   * which reads as `false`.
   */
  static constexpr bool has_base_fee = caps_detail::names_base_currency<Traits>::value;

  /**
   * @brief Returns what an order on an instrument buys, such as `BTC` for `BTCUSDT`; requires `has_base_fee`.
   * @param instrument The instrument; the view points into its symbol.
   * @return The currency code.
   */
  static std::string_view base_currency(const InstrumentId& instrument) {
    return Traits::base_currency(instrument);
  }

  /**
   * @brief Whether a limit order can state a fraction of a share or coin as its quantity.
   *
   * How fine is each instrument's `Instrument::lot_size_`. `false` where the traits do not declare it.
   */
  static constexpr bool has_fractional_quantity = caps_detail::takes_fractions<Traits>::value;

  /**
   * @brief Tests whether the broker publishes bars of an interval.
   *
   * KIS and Toss both publish minute and daily bars; only KIS publishes weekly, monthly and yearly.
   * An interval a broker does not publish is refused, not aggregated from shorter bars.
   *
   * @param interval The interval.
   * @return `true` if the broker publishes it.
   */
  static constexpr bool supports_interval(BarInterval interval) {
    return Traits::supports_interval(interval);
  }
};

/**
 * @brief Reads every capability constant of a capability set, so a missing one fails to compile here.
 *
 * @tparam Caps `BrokerCaps<Client>`, or a hand-written set such as `strategy::NoCaps`.
 * @return Always `true`.
 */
// A constant added to `BrokerCaps` must be added here, except the two a set may leave out: `has_base_fee` and
// `has_fractional_quantity`.
template <typename Caps>
constexpr bool reads_every_capability() {
  constexpr bool read[] = {
    Caps::has_account_discovery,
    Caps::has_client_order_id,
    Caps::has_working_orders,
    Caps::has_amendable_quantity,
    Caps::working_orders_state_terminal,
    Caps::has_trigger_price,
    Caps::has_amount_order,
    Caps::data_only,
    Caps::has_order_by_id,
    Caps::has_partial_cancel,
    Caps::history_requires_range,
    Caps::has_history_cursor,
    Caps::has_history_limit,
    Caps::has_history_symbol_filter,
    Caps::history_requires_symbol,
    Caps::has_depth,
    Caps::has_price_limits,
    Caps::has_trade_prints,
    Caps::has_batch_prices,
    Caps::has_buying_power,
    Caps::has_buying_power_quantity,
    Caps::sellable_source == SellableSource::INQUIRY,
    Caps::sellable_inquiry_basis.coverage_ == SellableBasis::Coverage::UNESTABLISHED,
    Caps::has_commission_schedule,
    Caps::has_reference_data,
    Caps::has_batch_reference_data,
    Caps::has_calendar,
    Caps::has_calendar_range,
    Caps::has_calendar_sessions,
  };
  static_cast<void>(read);
  // Named, not called: the predicate need not be usable in a constant expression to be conforming.
  static_cast<void>(&Caps::supports_interval);
  return true;
}

/**
 * @brief Reads every capability of a client's traits (see `reads_every_capability`).
 * @tparam Client The broker client type.
 * @return Always `true`; a missing capability fails to compile.
 */
template <typename Client>
constexpr bool answers_every_capability() {
  return reads_every_capability<BrokerCaps<Client>>();
}

} // namespace algotradelib
