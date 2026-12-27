#pragma once

/**
 * @brief Defined as 1 once a broker adapter header is included.
 *
 * The library's tests use it to check that the strategy headers include no broker.
 */
#define ATL_BROKER_ADAPTER_PRESENT 1

#include "./client.hpp"

#include "../../core/broker_session.hpp"
#include "../../core/broker_traits.hpp"

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace algotradelib {
namespace binance {

class OrderStream;

} // namespace binance

/**
 * @brief The `BrokerSession` adapter for `binance::Client<binance::Rest>`.
 *
 * A USDT market is `InstrumentId{Country::KR, Venue::UNSPECIFIED, "BTCUSDT"}`, in USDT. Every placement is checked by
 * `binance::detail::validate_order` (this traits' `validate_place` and the client's own `place_order` alike). A target's
 * `DAY` limit is sent good till cancelled: Binance has no day order. Order history is asked per symbol and UTC date, and returns the orders created on it.
 * Replacements are refused: cancel and place instead, as a runner does.
 */
template <>
struct BrokerTraits<binance::Client<binance::Rest>> {
  /** @brief The client type. */
  using Client = binance::Client<binance::Rest>;
  /** @brief The credentials. */
  using Config = binance::Config;
  /** @brief The account selector, which carries nothing. */
  using Account = binance::Account;
  /** @brief The broker tag. */
  using BrokerTag = binance::Broker;
  /** @brief Binance's acknowledgement of a placement or cancellation. */
  using PlaceAck = binance::Ack;
  /** @brief A cancellation of one whole order. */
  using Amendment = binance::Amendment;
  /** @brief The history query, the library's own. */
  using HistoryQuery = OrderHistoryQuery;
  /** @brief The open orders, already normalized by the client. */
  using WorkingOrdersResult = WorkingOrders<binance::Broker>;
  /** @brief The order stream, the user data stream's `executionReport` (`stream.hpp`). */
  using OrderStream = binance::OrderStream;

  /** @brief The broker's name. */
  static constexpr std::string_view name = binance::Broker::name;
  /** @brief `true`: requests return their result directly. */
  static constexpr bool blocking = true;
  /** @brief A broker that takes orders, not a market-data source. */
  static constexpr bool data_only = false;
  /** @brief The login's fields. */
  static constexpr std::array<LoginField, 2> login_fields{{{"api_key"}, {"secret_key", true}}};
  /** @brief Crypto in USDT, day and night. */
  static constexpr BrokerMarket market{Country::KR, Venue::UNSPECIFIED, Venue::UNSPECIFIED, "USDT"};
  /** @brief `false`: the key is the account, and Binance lists none. */
  static constexpr bool has_account_discovery = false;
  /** @brief `true`: `newClientOrderId`, 1 to 36 characters. */
  static constexpr bool has_client_order_id = true;
  /** @brief `true`: `/api/v3/openOrders`. */
  static constexpr bool has_working_orders = true;
  /** @brief `true`: each order's quantity less what filled. */
  static constexpr bool has_amendable_quantity = true;
  /** @brief `false`: the open listing shows open orders only. */
  static constexpr bool working_orders_state_terminal = false;
  /** @brief `false`: this adapter sends no stop orders. */
  static constexpr bool has_trigger_price = false;
  /** @brief `false`: orders are sized by quantity only. */
  static constexpr bool has_notional_order = false;
  /** @brief `true`: to the market's step. */
  static constexpr bool has_fractional_quantity = true;
  /** @brief `true`: `/api/v3/order` by `SYMBOL:orderId`. */
  static constexpr bool has_order_by_id = true;
  /** @brief `false`: Binance cancels the whole order. */
  static constexpr bool has_partial_cancel = false;
  /** @brief `false`: asked one UTC date at a time. */
  static constexpr bool history_requires_range = false;
  /** @brief `true`: a full page carries the next order id. */
  static constexpr bool has_history_cursor = true;
  /** @brief `true`: up to `history_limit` rows a page. */
  static constexpr bool has_history_limit = true;
  /** @brief The most rows one history page may ask for. */
  static constexpr int history_limit = binance::detail::history_limit;
  /** @brief `true`: the symbol names the market asked. */
  static constexpr bool has_history_symbol_filter = true;
  /** @brief `true`: `/api/v3/allOrders` requires a symbol. */
  static constexpr bool history_requires_symbol = true;
  /** @brief `false`: served by Binance, not adapted. */
  static constexpr bool has_depth = false;
  /** @brief `false`: Binance publishes no daily price band. */
  static constexpr bool has_price_limits = false;
  /** @brief `false`: served by Binance, not adapted. */
  static constexpr bool has_trade_prints = false;
  /** @brief `true`: `/api/v3/ticker/price?symbols=`. */
  static constexpr bool has_batch_prices = true;
  /** @brief `true`: the free USDT. */
  static constexpr bool has_buying_power = true;
  /** @brief `false`: the figure is in USDT only. */
  static constexpr bool has_buying_power_quantity = false;
  /** @brief `HOLDINGS`: each asset's `free`, with the basis `binance::Client::holdings` states. */
  static constexpr SellableSource sellable_source = SellableSource::HOLDINGS;
  /** @brief `false`: the commission is per trade, not read here. */
  static constexpr bool has_commission_schedule = false;
  /** @brief `true`: `/api/v3/exchangeInfo`. */
  static constexpr bool has_reference_data = true;
  /** @brief `false`: one instrument a call. */
  static constexpr bool has_batch_reference_data = false;
  /** @brief `true`: built locally, every day open. */
  static constexpr bool has_calendar = true;
  /** @brief `true`: one call covers three days. */
  static constexpr bool has_calendar_range = true;
  /** @brief `true`: each day's session is the whole UTC day, so a live loop stays open across midnight. */
  static constexpr bool has_calendar_sessions = true;

  /**
   * @brief Returns what an order buys, the coin Binance takes a buy's commission in unless it is paid in BNB.
   * @param instrument The market.
   * @return Its symbol without `USDT`.
   */
  static std::string_view base_currency(const InstrumentId& instrument) {
    const std::string_view symbol = instrument.symbol_;
    return symbol.substr(0, symbol.size() - binance::detail::quote_asset.size());
  }

  /** @brief The intervals this adapter serves bars at. */
  static constexpr const auto& served_intervals = binance::detail::served_intervals;

  /**
   * @brief Tests whether this adapter serves bars at an interval.
   * @param interval The interval.
   * @return Whether `served_intervals` lists it.
   */
  static constexpr bool supports_interval(BarInterval interval) {
    return interval_served(served_intervals, interval);
  }

  /**
   * @brief Returns where an order goes: Binance has one book, and no venue can be asked for.
   * @return `Venue::UNSPECIFIED`.
   */
  static constexpr Venue effective_route(Venue) noexcept {
    return Venue::UNSPECIFIED;
  }

  /**
   * @brief Refuses a bar request this adapter cannot answer as asked, before any I/O.
   * @param query The query.
   * @return An error if refused (nothing is sent), otherwise `std::nullopt`.
   */
  static std::optional<BrokerError> validate_bars(const BarQuery& query) {
    return binance::detail::validate_bar_query(query);
  }

  /**
   * @brief Refuses a calendar for any market but `Country::KR`, or with an invalid date.
   * @param country The market.
   * @param from The first date.
   * @return An error if refused, otherwise `std::nullopt`.
   */
  static std::optional<BrokerError> validate_calendar(Country country, std::optional<Date> from) {
    if (country != Country::KR) {
      return binance::detail::refusal("market_unsupported", "Binance's calendar is Country::KR's");
    }
    if (from && !is_valid_date(*from)) {
      return binance::detail::refusal("invalid_date", "the calendar needs a valid date");
    }
    return std::nullopt;
  }

  /**
   * @brief Refuses an order this adapter does not send as described, before any I/O; the same check the client's
   *   `place_order` makes first.
   * @param order The order.
   * @return An error if refused (nothing is sent), otherwise `std::nullopt`.
   */
  static std::optional<BrokerError> validate_place(const OrderRequest& order) {
    return binance::detail::validate_order(order);
  }

  /**
   * @brief Normalizes Binance's acknowledgement; the reference is `SYMBOL:orderId`.
   * @param raw The client's result.
   * @return The placed order, or the error.
   */
  static Result<PlacedOrder<binance::Broker>> normalize_place(Result<PlaceAck> raw) {
    if (!raw) {
      return Result<PlacedOrder<binance::Broker>>(std::move(raw.error()));
    }
    PlacedOrder<binance::Broker> placed;
    placed.ack_.order_id_ = raw.value().order_id_;
    placed.ack_.client_order_id_ = raw.value().client_order_id_;
    placed.ack_.accepted_at_ = raw.value().received_at_;
    placed.ref_.primary_ = raw.value().order_id_;
    return Result<PlacedOrder<binance::Broker>>(std::move(placed));
  }

  /**
   * @brief Passes the open orders through; the client already normalized them.
   * @param raw The client's result.
   * @return The working orders, or the error.
   */
  static Result<WorkingOrders<binance::Broker>> normalize_working_orders(Result<WorkingOrdersResult> raw) {
    return raw;
  }

  /**
   * @brief Refuses every replacement: cancel and place instead, as a runner does.
   * @return An `INVALID_ARGUMENT` error (`replace_unsupported`, not sent).
   */
  static Result<Amendment> to_replacement(const OrderRef<binance::Broker>&, const AmendInstruction&) {
    return Result<Amendment>(binance::detail::refusal("replace_unsupported", "the adapter does not replace orders"));
  }

  /**
   * @brief Converts a cancellation of one whole, unrouted order named by `SYMBOL:orderId`.
   * @param ref The order.
   * @param instruction The cancellation.
   * @return The amendment, or an `INVALID_ARGUMENT` error.
   */
  static Result<Amendment> to_cancellation(const OrderRef<binance::Broker>& ref, const AmendInstruction& instruction) {
    if (!instruction.all_remaining_) {
      return Result<Amendment>(
        binance::detail::refusal("partial_cancel_unsupported", "Binance cancels the whole order")
      );
    }
    if (instruction.venue_ != Venue::UNSPECIFIED) {
      return Result<Amendment>(binance::detail::refusal("venue_unsupported", "Binance takes no route"));
    }
    const auto named = binance::detail::parse_reference(ref.primary_);
    if (!ref.secondary_.empty() || !named) {
      return Result<Amendment>(binance::detail::invalid_reference());
    }
    return Result<Amendment>(*named);
  }

  /**
   * @brief Admits a history query the client accepts (`binance::detail::history_refusal`).
   * @param query The query.
   * @return The query, or an `INVALID_ARGUMENT` error.
   */
  static Result<HistoryQuery> to_history_query(const Account&, const OrderHistoryQuery& query) {
    if (auto refused = binance::detail::history_refusal(query)) {
      return Result<HistoryQuery>(std::move(*refused));
    }
    return Result<HistoryQuery>(query);
  }

  /**
   * @brief Returns the account's display name: one key drives one account, which has no number to show.
   * @return `"binance"`.
   */
  static std::string display_of(const Account&) {
    return "binance";
  }
  /**
   * @brief Returns the connection's rate-limit statistics.
   * @param client The client.
   * @return The statistics, or null if the connection has no budget.
   */
  static const network::RateLimitStats* rate_limit_stats(const Client& client) {
    return client.rate_limit_stats();
  }

  /**
   * @brief Returns a quote.
   * @param client The client.
   * @param instrument The instrument.
   * @return The result, or an error.
   */
  static Result<QuoteSnapshot> quote(Client& client, InstrumentId instrument) {
    return client.quote(std::move(instrument));
  }

  /**
   * @brief Returns quotes for several instruments in one request.
   * @param client The client.
   * @param instruments The instruments.
   * @return The result, or an error.
   */
  static Result<std::vector<QuoteSnapshot>> prices(Client& client, std::vector<InstrumentId> instruments) {
    return client.prices(std::move(instruments));
  }

  /**
   * @brief Returns bars.
   * @param client The client.
   * @param query The query.
   * @return The result, or an error.
   */
  static Result<BarSeries> bars(Client& client, BarQuery query) {
    return client.bars(std::move(query));
  }

  /**
   * @brief Returns reference data for one instrument.
   * @param client The client.
   * @param subject The instrument.
   * @return The result, or an error.
   */
  static Result<Instrument> instrument(Client& client, InstrumentId subject) {
    return client.instrument(std::move(subject));
  }

  /**
   * @brief Returns the calendar.
   * @param client The client.
   * @param country The market.
   * @param from The first date, or empty for yesterday.
   * @return The result, or an error.
   */
  static Result<TradingCalendar> calendar(Client& client, Country country, std::optional<Date> from) {
    return client.calendar(country, from);
  }

  /**
   * @brief Returns the holdings.
   * @param client The client.
   * @param account The bound account.
   * @return The result, or an error.
   */
  static Result<HoldingsSnapshot> holdings(Client& client, const Account& account) {
    return client.holdings(account);
  }

  /**
   * @brief Returns the buying power.
   * @param client The client.
   * @param account The bound account.
   * @param currency The currency.
   * @return The result, or an error.
   */
  static Result<BuyingPower> buying_power(Client& client, const Account& account, Currency currency) {
    return client.buying_power(currency, account);
  }

  /**
   * @brief Places an order.
   * @param client The client.
   * @param account The bound account.
   * @param order The order.
   * @return The result, or an error.
   */
  static Result<PlaceAck> place_order(Client& client, const Account& account, OrderRequest order) {
    return client.place_order(account, std::move(order));
  }

  /**
   * @brief Refuses a replacement; `to_replacement` refuses first, so a session never calls it.
   * @return An `INVALID_ARGUMENT` error (`replace_unsupported`, not sent).
   */
  static Result<PlaceAck> replace_order(Client&, const Account&, Amendment) {
    return Result<PlaceAck>(binance::detail::refusal("replace_unsupported", "the adapter does not replace orders"));
  }

  /**
   * @brief Cancels an order.
   * @param client The client.
   * @param account The bound account.
   * @param amendment The order.
   * @return The result, or an error.
   */
  static Result<PlaceAck> cancel_order(Client& client, const Account& account, Amendment amendment) {
    return client.cancel_order(account, std::move(amendment));
  }

  /**
   * @brief Returns the open orders.
   * @param client The client.
   * @param account The bound account.
   * @return The result, or an error.
   */
  static Result<WorkingOrdersResult> working_orders(Client& client, const Account& account) {
    return client.working_orders(account);
  }

  /**
   * @brief Returns one order by its reference.
   * @param client The client.
   * @param account The bound account.
   * @param id The reference, `SYMBOL:orderId`.
   * @return The result, or an error.
   */
  static Result<OrderSnapshot> order_by_id(Client& client, const Account& account, const std::string& id) {
    return client.order_by_id(account, id);
  }

  /**
   * @brief Returns a page of one market's orders on one UTC date.
   * @param client The client.
   * @param account The bound account.
   * @param query The admitted query.
   * @return The result, or an error.
   */
  static Result<OrderPage> order_history(Client& client, const Account& account, HistoryQuery query) {
    return client.order_history(account, std::move(query));
  }
};

} // namespace algotradelib

// After the specialization, which the stream's start() instantiates.
#include "./stream.hpp"
