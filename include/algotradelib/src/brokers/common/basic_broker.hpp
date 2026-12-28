#pragma once

#include "../../core/adapter_errors.hpp"
#include "../../core/broker_caps.hpp"
#include "../../core/broker_traits.hpp"
#include "../../core/calendar.hpp"
#include "../../core/market_data.hpp"
#include "../../core/types.hpp"

#include "../../network/rate_limit.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace algotradelib::adapter {

/** @brief A basic broker's account and configuration: its operations hold both. */
struct BasicAccount {};

/** @brief A basic broker's login, where a demo reads market data with a real one. */
struct BasicLogin {
  /** @brief Whether the login is a demo's. */
  bool is_demo_{false};
};

/** @brief A basic broker's account, where a demo reads market data with a real login. */
struct BasicLoginAccount {
  /** @brief Whether it only reads market data: every account request refuses it before I/O. */
  bool market_data_only_{false};
};

/** @brief The hold a broker asked for, read where an operation sends: the unsent `RATE_LIMIT` error while it lasts. */
class HoldCheck {
public:
  /** @brief Reads the hold. @param limiter The client's, which outlives it. @param what The call, for the message. */
  HoldCheck(const network::RateLimitController& limiter, const char* what) noexcept : limiter_(&limiter), what_(what) {}

  /** @brief Checks the hold. @return The unsent error while the hold lasts, or nothing. */
  std::optional<BrokerError> operator()() const {
    if (limiter_->delay_until(network::RateLimitGroup::TRADING) <= network::RateLimitController::Duration::zero()) {
      return std::nullopt;
    }
    BrokerError error;
    error.category_ = ErrorCategory::RATE_LIMIT;
    error.reached_broker_ = false;
    error.message_ = std::string(what_) + " not called: the broker asked to wait";
    return error;
  }

private:
  const network::RateLimitController* limiter_;
  const char* what_;
};

namespace basic_detail {

// The intervals `Operations::served_intervals` lists; one that states none is asked for any up to a day.
template <typename Operations, typename = void>
struct Intervals {
  static constexpr bool serves(BarInterval interval) {
    return within_a_day(interval);
  }
};
template <typename Operations>
struct Intervals<Operations, std::void_t<decltype(Operations::served_intervals)>> {
  static constexpr bool serves(BarInterval interval) {
    return interval_served(Operations::served_intervals, interval);
  }
};

template <typename Operations, typename = void>
struct NamesCalendar : std::false_type {};
template <typename Operations>
struct NamesCalendar<Operations, std::void_t<decltype(&Operations::calendar)>> : std::true_type {};

template <typename Void, typename Operations, typename... Hold>
struct CallsCalendar : std::false_type {};
template <typename Operations, typename... Hold>
struct CallsCalendar<
  std::void_t<decltype(std::declval<Operations&>().calendar(
    std::declval<const Country&>(), std::declval<const std::optional<Date>&>(), std::declval<Hold>()...
  ))>,
  Operations, Hold...
> : std::true_type {};

template <typename Operations, typename = void>
struct CalendarRange : std::false_type {};
template <typename Operations>
struct CalendarRange<Operations, std::void_t<decltype(Operations::has_calendar_range)>>
: std::bool_constant<Operations::has_calendar_range> {};

template <typename Operations, typename = void>
struct CalendarSessions : std::false_type {};
template <typename Operations>
struct CalendarSessions<Operations, std::void_t<decltype(Operations::has_calendar_sessions)>>
: std::bool_constant<Operations::has_calendar_sessions> {};

template <typename Operations, typename = void>
struct DemoNeedsRealMarketData : std::false_type {};
template <typename Operations>
struct DemoNeedsRealMarketData<Operations, std::void_t<decltype(Operations::demo_needs_real_market_data)>>
: std::bool_constant<Operations::demo_needs_real_market_data> {};

template <typename Operations, typename = void>
struct StatesDemo : std::false_type {};
template <typename Operations>
struct StatesDemo<Operations, std::void_t<decltype(std::declval<const Operations&>().is_demo())>>
: std::is_same<decltype(std::declval<const Operations&>().is_demo()), bool> {};

/** @brief Whether a demo login of `Operations` reads market data with a real one. */
template <typename Operations>
struct LoginOption {
  static constexpr bool demo_market = DemoNeedsRealMarketData<Operations>::value;
  static_assert(
    std::disjunction_v<std::bool_constant<!demo_market>, StatesDemo<Operations>>,
    "demo_needs_real_market_data needs bool is_demo() const"
  );
};

/** @brief Whether `Operations` has a calendar, refusing one the client would not call. */
template <typename Operations>
struct CalendarOption {
  static constexpr bool has = NamesCalendar<Operations>::value;
  static_assert(
    has || !(CallsCalendar<void, Operations>::value || CallsCalendar<void, Operations, HoldCheck>::value),
    "Operations::calendar must be one public non-template member function"
  );
  static constexpr bool range = CalendarRange<Operations>::value;
  static constexpr bool sessions = CalendarSessions<Operations>::value;
  static_assert(has || !(range || sessions), "has_calendar_range and has_calendar_sessions need Operations::calendar");
};

} // namespace basic_detail

/**
 * @brief A blocking client made of a few operations in library types, as the broker-port guide shows them.
 *
 * An operation returns a `BrokerError` for every outcome it knows, `reached_broker_ = false` before sending; a reply it
 * cannot read after sending is an unknown outcome. A thrown `std::exception` and an empty reference are `PROTOCOL` with
 * `reached_broker_`; nothing is retried. After a refusal with `retry_after_` no operation is called until then; one
 * that takes a final `const HoldCheck&` checks it itself. One client serves one logged-in account; a caller that
 * cancels a reference the broker reuses on a later day keeps its own gate.
 */
template <typename Operations>
class BasicBroker {
public:
  /** @brief The clock of the client's own stamps. */
  using Clock = std::function<std::chrono::system_clock::time_point()>;
  /** @brief An acknowledgement and its reference. */
  using Placed = PlacedOrder<Operations>;

  /** @brief Owns the operations. @param operations The operations. @param now The clock of its own stamps. */
  explicit BasicBroker(
    Operations operations,
    Clock now =
      [] {
        return std::chrono::system_clock::now();
      }
  )
  : operations_(std::move(operations)), now_(std::move(now)), limiter_(network::RateLimitBudget{1, 1, 0}) {}

  /** @brief The operations. @return The operations. */
  Operations& operations() noexcept {
    return operations_;
  }

  /** @brief The login, where `Operations::demo_needs_real_market_data`. @return Whether it is a demo's. */
  template <typename Ops = Operations, typename = std::enable_if_t<basic_detail::LoginOption<Ops>::demo_market>>
  BasicLogin config() const {
    return {operations_.is_demo()};
  }

  /** @brief The hold's counts. @return The counts. */
  const network::RateLimitStats& stats() const noexcept {
    return limiter_.stats();
  }

  /** @brief A quote. @param id The instrument. @return The quote, or an error. */
  Result<QuoteSnapshot> quote(const InstrumentId& id) {
    return call<Result<QuoteSnapshot>>("quote", &Operations::quote, id);
  }

  /**
   * @brief Bars.
   * @param query The bars asked, of an interval in `served_intervals`; without that list, of any up to a day, and the operation refuses the others.
   * @return The bars, or an error.
   */
  Result<BarSeries> bars(const BarQuery& query) {
    return call<Result<BarSeries>>("bars", &Operations::bars, query);
  }

  /** @brief Holdings, with the sellable basis the operation states. @return The holdings, or an error. */
  Result<HoldingsSnapshot> holdings() {
    return call<Result<HoldingsSnapshot>>("holdings", &Operations::holdings);
  }

  /** @brief An instrument's reference data. @param id The instrument. @return The data, or an error. */
  Result<Instrument> instrument(const InstrumentId& id) {
    return call<Result<Instrument>>("instrument", &Operations::instrument, id);
  }

  /** @brief Buying power, if `Operations::has_buying_power`. @param currency The currency. @return It, or an error. */
  Result<BuyingPower> buying_power(const Currency& currency) {
    return call<Result<BuyingPower>>("buying_power", &Operations::buying_power, currency);
  }

  /** @brief Places an order, kept for `cancel`. @param request The order. @return The acknowledgement, or an error. */
  Result<Placed> place(const OrderRequest& request) {
    return guarded<Result<Placed>>("place", [&] {
      auto reference = call<Result<std::string>>("place", &Operations::place, request);
      if (!reference) {
        return Result<Placed>(std::move(reference.error()));
      }
      if (reference.value().empty()) {
        return Result<Placed>(unknown("place returned an empty reference"));
      }
      placed_[reference.value()] = request;
      return Result<Placed>(placed_as(reference.value()));
    });
  }

  /** @brief Cancels an order this client placed. @param reference Its reference. @return The acknowledgement. */
  Result<Placed> cancel(const std::string& reference) {
    const auto placed = placed_.find(reference);
    if (placed == placed_.end()) {
      return Result<Placed>(local_refusal("unknown_order", "not sent: the order was not placed by this client"));
    }
    return guarded<Result<Placed>>("cancel", [&] {
      if (auto refused = call<std::optional<BrokerError>>("cancel", &Operations::cancel, reference, placed->second)) {
        return Result<Placed>(std::move(*refused));
      }
      return Result<Placed>(placed_as(reference));
    });
  }

  /** @brief Every open order, by the reference it was placed under. @return The listing, or an error. */
  Result<WorkingOrders<Operations>> working_orders() {
    using Out = Result<WorkingOrders<Operations>>;
    return guarded<Out>("working_orders", [&] {
      auto rows = call<Result<std::vector<OrderSnapshot>>>("working_orders", &Operations::working_orders);
      if (auto failed = unlisted(rows, "working_orders")) {
        return Out(std::move(*failed));
      }
      WorkingOrders<Operations> out;
      for (auto& row : rows.value()) {
        WorkingOrder<Operations> listed;
        listed.ref_.primary_ = row.order_id_;
        listed.order_ = std::move(row);
        out.orders_.push_back(std::move(listed));
      }
      out.received_at_ = now_();
      return Out(std::move(out));
    });
  }

  /**
   * @brief The trading calendar, from an optional `Operations::calendar` of the same form.
   *
   * The operation refuses a market it does not serve, `reached_broker_ = false`. It returns valid market-local dates:
   * an asked `from` is the first; without one, they are anchored to today in that market and may start earlier. It may
   * cover fewer; a row it cannot read is dropped and counted in `unreadable_days_`. With
   * `Operations::has_calendar_sessions` it fills each open day's regular hours, and any extended span around them;
   * without it, no hours. An answer for another market, or with dates not strictly ascending, is `PROTOCOL`.
   * @tparam Ops `Operations`; a template so that a client without a calendar never instantiates it.
   * @param country The market.
   * @param from The first date asked; empty means anchored to today in that market.
   * @return The calendar, stamped on receipt, or an error.
   */
  template <typename Ops = Operations>
  Result<TradingCalendar> calendar(Country country, const std::optional<Date>& from) {
    using Out = Result<TradingCalendar>;
    return guarded<Out>("calendar", [&] {
      auto answer = call<Out>("calendar", &Ops::calendar, country, from);
      if (!answer) {
        return answer;
      }
      if (answer.value().country_ != country) {
        return Out(unknown("calendar answered for another market"));
      }
      const auto& days = answer.value().days_;
      const auto unordered = std::adjacent_find(days.begin(), days.end(), [](const auto& before, const auto& after) {
        return !(before.date_ < after.date_);
      });
      if (unordered != days.end()) {
        return Out(unknown("calendar listed a date out of order or twice"));
      }
      answer.value().received_at_ = now_();
      return answer;
    });
  }

  /** @brief One page of orders. @param start The first market-local date. @param end The last. @return The page. */
  Result<OrderPage> order_history(const Date& start, const Date& end) {
    return guarded<Result<OrderPage>>("order_history", [&] {
      auto rows = call<Result<std::vector<OrderSnapshot>>>("order_history", &Operations::order_history, start, end);
      if (auto failed = unlisted(rows, "order_history")) {
        return Result<OrderPage>(std::move(*failed));
      }
      OrderPage out;
      out.orders_ = std::move(rows.value());
      out.received_at_ = now_();
      return Result<OrderPage>(std::move(out));
    });
  }

private:
  // Whatever throws after the operation was called is an unknown outcome, stamps and the cache included.
  template <typename R, typename Body>
  R guarded(const char* what, Body body) {
    try {
      return body();
    } catch (const std::exception& raised) {
      return R(unknown(std::string(what) + ": " + raised.what()));
    }
  }

  template <typename R, typename Method, typename... Args>
  R call(const char* what, Method method, const Args&... args) {
    return guarded<R>(what, [&] {
      return held_or_called<R>(what, method, args...);
    });
  }

  template <typename R, typename Method, typename... Args>
  R held_or_called(const char* what, Method method, const Args&... args) {
    R out = [&]() -> R {
      if constexpr (std::is_invocable_v<Method, Operations&, const Args&...>) {
        if (auto held = HoldCheck(limiter_, what)()) {
          return R(std::move(*held));
        }
        return std::invoke(method, operations_, args...);
      } else {
        return std::invoke(method, operations_, args..., HoldCheck(limiter_, what));
      }
    }();
    if (
      const BrokerError* error = error_of(out);
      error && error->reached_broker_ && error->retry_after_ && error_category_is_rate_limit(error->category_)
    ) {
      const auto wait = std::clamp(*error->retry_after_, std::chrono::seconds(0), std::chrono::seconds(86400));
      limiter_.hold(std::chrono::duration_cast<network::RateLimitController::Duration>(wait));
    }
    return out;
  }

  template <typename T>
  static const BrokerError* error_of(const Result<T>& result) {
    return result ? nullptr : &result.error();
  }

  static const BrokerError* error_of(const std::optional<BrokerError>& error) {
    return error ? &*error : nullptr;
  }

  static BrokerError unknown(std::string message) {
    BrokerError error;
    error.category_ = ErrorCategory::PROTOCOL;
    error.reached_broker_ = true;
    error.message_ = std::move(message);
    return error;
  }

  static std::optional<BrokerError> unlisted(const Result<std::vector<OrderSnapshot>>& rows, const char* what) {
    if (!rows) {
      return rows.error();
    }
    for (const auto& row : rows.value()) {
      if (row.order_id_.empty()) {
        return incomplete_listing(std::string(what) + " listed an order without its reference");
      }
    }
    return std::nullopt;
  }

  Placed placed_as(const std::string& reference) const {
    Placed placed;
    placed.ack_.order_id_ = reference;
    placed.ack_.accepted_at_ = now_();
    placed.ref_.primary_ = reference;
    return placed;
  }

  Operations operations_;
  Clock now_;
  network::RateLimitController limiter_;
  std::map<std::string, OrderRequest> placed_;
};

} // namespace algotradelib::adapter

namespace algotradelib {

/**
 * @brief `adapter::BasicBroker`'s one profile, as the broker-port guide lists it: blocking; limit and market orders;
 *   open orders; history by two dates; a calendar if `Operations` has one; no amendment or partial cancel.
 */
template <typename Operations>
struct BrokerTraits<adapter::BasicBroker<Operations>> {
  /// \cond ATL_BASIC_BROKER_TRAITS
  using Client = adapter::BasicBroker<Operations>;
  using Config = std::conditional_t<
    adapter::basic_detail::LoginOption<Operations>::demo_market, adapter::BasicLogin, adapter::BasicAccount
  >;
  using Account = std::conditional_t<
    adapter::basic_detail::LoginOption<Operations>::demo_market, adapter::BasicLoginAccount, adapter::BasicAccount
  >;
  using BrokerTag = Operations;
  using PlaceAck = PlacedOrder<Operations>;
  using Amendment = OrderRef<Operations>;
  using HistoryQuery = OrderHistoryQuery;
  using WorkingOrdersResult = WorkingOrders<Operations>;

  static constexpr std::string_view name = Operations::name;
  static constexpr bool unique_order_references = Operations::unique_order_references;
  static constexpr bool demo_needs_real_market_data = adapter::basic_detail::LoginOption<Operations>::demo_market;
  static constexpr bool blocking = true;
  static constexpr bool data_only = false;
  static constexpr bool has_account_discovery = false;
  static constexpr bool has_client_order_id = false;
  static constexpr bool has_working_orders = true;
  static constexpr bool has_amendable_quantity = false;
  static constexpr bool working_orders_state_terminal = false;
  static constexpr bool has_trigger_price = false;
  static constexpr bool has_amount_order = false;
  static constexpr bool has_fractional_quantity = caps_detail::takes_fractions<Operations>::value;
  static constexpr bool has_order_by_id = false;
  static constexpr bool has_partial_cancel = false;
  static constexpr bool history_requires_range = true;
  static constexpr bool has_history_cursor = false;
  static constexpr bool has_history_limit = false;
  static constexpr bool has_history_symbol_filter = false;
  static constexpr bool history_requires_symbol = false;
  static constexpr bool has_depth = false;
  static constexpr bool has_price_limits = false;
  static constexpr bool has_trade_prints = false;
  static constexpr bool has_batch_prices = false;
  static constexpr bool has_buying_power = Operations::has_buying_power;
  static constexpr bool has_buying_power_quantity = false;
  static constexpr SellableSource sellable_source = SellableSource::HOLDINGS;
  static constexpr bool has_commission_schedule = false;
  static constexpr bool has_reference_data = true;
  static constexpr bool has_batch_reference_data = false;
  static constexpr bool has_calendar = adapter::basic_detail::CalendarOption<Operations>::has;
  static constexpr bool has_calendar_range = adapter::basic_detail::CalendarOption<Operations>::range;
  static constexpr bool has_calendar_sessions = adapter::basic_detail::CalendarOption<Operations>::sessions;

  static constexpr bool supports_interval(BarInterval interval) {
    return adapter::basic_detail::Intervals<Operations>::serves(interval);
  }

  static std::optional<BrokerError> validate_bars(const BarQuery& query) {
    if (supports_interval(query.interval_)) {
      return std::nullopt;
    }
    return adapter::local_refusal(
      "unsupported_interval", name, " gives no " + bar_interval_name(query.interval_) + " bars"
    );
  }

  static std::optional<BrokerError> validate_calendar(Country, std::optional<Date> from) {
    if (!from || is_valid_date(*from)) {
      return std::nullopt;
    }
    return adapter::local_refusal("invalid_date", name, "'s calendar takes a valid Gregorian date");
  }

  static std::optional<BrokerError> validate_place(const OrderRequest& order) {
    const auto lasts = order.time_in_force_;
    const bool known = lasts == TimeInForce::DAY || lasts == TimeInForce::IMMEDIATE_OR_CANCEL ||
      lasts == TimeInForce::FILL_OR_KILL ||
      (lasts == TimeInForce::GOOD_TILL_CANCELLED && Operations::unique_order_references);
    if (
      (order.type_ == OrderType::LIMIT || order.type_ == OrderType::MARKET) && known &&
      order.session_ == OrderSession::REGULAR && !order.client_order_id_
    ) {
      return std::nullopt;
    }
    return adapter::local_refusal(
      "order_unsupported", name,
      " takes limit and market orders in the regular session, without a client id, and good till cancelled only with "
      "unique order references"
    );
  }

  static Result<PlaceAck> normalize_place(Result<PlaceAck> raw) {
    return raw;
  }

  static Result<WorkingOrdersResult> normalize_working_orders(Result<WorkingOrdersResult> raw) {
    return raw;
  }

  static Result<Amendment> to_replacement(const OrderRef<Operations>&, const AmendInstruction&) {
    return Result<Amendment>(adapter::local_refusal("replace_unsupported", name, " cancels and places"));
  }

  static Result<Amendment> to_cancellation(const OrderRef<Operations>& ref, const AmendInstruction& instruction) {
    if (!instruction.all_remaining_) {
      return Result<Amendment>(
        adapter::local_refusal("partial_cancel_unsupported", name, " cancels the whole remainder only")
      );
    }
    return Result<Amendment>(ref);
  }

  static Result<HistoryQuery> to_history_query(const Account&, const OrderHistoryQuery& query) {
    if (!query.from_ || !query.to_ || query.symbol_ || query.limit_ || query.cursor_) {
      return Result<HistoryQuery>(
        adapter::local_refusal("history_query_unsupported", name, "'s history takes two dates alone")
      );
    }
    return Result<HistoryQuery>(query);
  }

  template <
    typename Ops = Operations, typename = std::enable_if_t<adapter::basic_detail::LoginOption<Ops>::demo_market>
  >
  static Account no_account() {
    return {true};
  }

  static std::optional<BrokerError> refused(const Account& account) {
    if constexpr (std::is_same_v<Account, adapter::BasicLoginAccount>) {
      if (account.market_data_only_) {
        return adapter::local_refusal("invalid_account", name, "'s market data login does not trade");
      }
    } else {
      static_cast<void>(account);
    }
    return std::nullopt;
  }

  static const network::RateLimitStats* rate_limit_stats(const Client& client) {
    return &client.stats();
  }

  static Result<QuoteSnapshot> quote(Client& client, InstrumentId instrument) {
    return client.quote(instrument);
  }

  static Result<Instrument> instrument(Client& client, InstrumentId instrument) {
    return client.instrument(instrument);
  }

  static Result<TradingCalendar> calendar(Client& client, Country country, std::optional<Date> from) {
    return client.calendar(country, from);
  }

  static Result<BarSeries> bars(Client& client, BarQuery query) {
    return client.bars(query);
  }

  static Result<HoldingsSnapshot> holdings(Client& client, const Account& account) {
    if (auto refusal = refused(account)) {
      return Result<HoldingsSnapshot>(std::move(*refusal));
    }
    return client.holdings();
  }

  static Result<BuyingPower> buying_power(Client& client, const Account& account, Currency currency) {
    if (auto refusal = refused(account)) {
      return Result<BuyingPower>(std::move(*refusal));
    }
    return client.buying_power(currency);
  }

  static Result<PlaceAck> place_order(Client& client, const Account& account, OrderRequest order) {
    if (auto refusal = refused(account)) {
      return Result<PlaceAck>(std::move(*refusal));
    }
    return client.place(order);
  }

  static Result<PlaceAck> replace_order(Client&, const Account&, Amendment) {
    return Result<PlaceAck>(adapter::local_refusal("replace_unsupported", name, " cancels and places"));
  }

  static Result<PlaceAck> cancel_order(Client& client, const Account& account, Amendment amendment) {
    if (auto refusal = refused(account)) {
      return Result<PlaceAck>(std::move(*refusal));
    }
    return client.cancel(amendment.primary_);
  }

  static Result<WorkingOrdersResult> working_orders(Client& client, const Account& account) {
    if (auto refusal = refused(account)) {
      return Result<WorkingOrdersResult>(std::move(*refusal));
    }
    return client.working_orders();
  }

  static Result<OrderPage> order_history(Client& client, const Account& account, HistoryQuery query) {
    if (auto refusal = refused(account)) {
      return Result<OrderPage>(std::move(*refusal));
    }
    return client.order_history(*query.from_, *query.to_);
  }
  /// \endcond
};

} // namespace algotradelib
