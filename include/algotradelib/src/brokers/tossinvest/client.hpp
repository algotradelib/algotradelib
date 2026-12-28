#pragma once

#include "../common/adapter.hpp"
#include "../common/krx.hpp"
#include "./config.hpp"

#include <boost/asio/any_completion_handler.hpp>
#include <boost/asio/associated_executor.hpp>
#include <boost/asio/async_result.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/strand.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace algotradelib::tossinvest {

/** @brief A Toss account, as account discovery (`async_accounts`) returns it. */
struct TossAccount {
  /** @brief The account number as Toss reports it (`accountNo`): the full number, not masked. */
  std::string account_number_;
  /** @brief Toss's account sequence, which every account request names. */
  std::int64_t sequence_{0};
  /** @brief The account type as Toss reports it, for display. */
  std::string account_type_;
};

/**
 * @brief Which orders a Toss order listing returns.
 */
enum class TossOrderScope {
  /** @brief Open orders: pending, partly filled, or with an amendment or cancellation pending. */
  OPEN,
  /** @brief Ended orders (including a partly filled order that ended). */
  CLOSED,
};

/**
 * @brief A Toss order-listing query.
 *
 * For `OPEN`, Toss returns all matching open orders at once (`cursor_` and `limit_` are not sent).
 * Only orders placed as limit, market or closing-auction limit orders are listed; orders of other
 * types placed outside the API are not.
 */
struct TossOrderQuery {
  /** @brief The account (`TossAccount::sequence_`). */
  std::int64_t account_sequence_{0};
  /** @brief Open or closed orders. */
  TossOrderScope scope_{TossOrderScope::OPEN};
  /** @brief Only this symbol, if set. */
  std::optional<std::string> symbol_;
  /** @brief The first order date to include (Korean date; any scope). */
  std::optional<Date> from_;
  /** @brief The last order date to include; before `from_` is refused. */
  std::optional<Date> to_;
  /** @brief The cursor from a previous page (`OrderPage::next_cursor_`); ignored for `OPEN`. */
  std::optional<std::string> cursor_;
  /** @brief The most rows to return, 1 to 100 (outside that range is refused, even for `OPEN`); not sent for `OPEN`. */
  std::optional<int> limit_;
};

/**
 * @brief An amendment of a Toss order: a new price, and for a Korean order a new quantity.
 *
 * `quantity_` is required for a Korean order and must be empty for a US order (whose quantity cannot
 * change); it is sent as given.
 */
struct TossAmendment {
  /** @brief Toss's order id. */
  std::string order_id_;
  /** @brief The order type it should have. */
  OrderType type_{OrderType::LIMIT};
  /** @brief The new quantity: required for a Korean order, empty for a US one. */
  std::optional<Decimal64> quantity_;
  /** @brief The new price. */
  std::optional<Decimal64> price_;
  /** @brief Confirms a high-value order, which Toss otherwise refuses. */
  bool confirm_high_value_{false};
};

/**
 * @brief Reads the `Retry-After` header of a Toss rate-limit refusal.
 * @param response The response.
 * @return The delay, or `std::nullopt` if absent or not a whole number.
 */
inline std::optional<std::chrono::seconds> retry_after(const network::HttpResponse& response) {
  const auto seconds = broker_detail::integer_header(response, "Retry-After");
  if (!seconds) {
    return std::nullopt;
  }
  return std::chrono::seconds(*seconds);
}

/**
 * @brief Reads the `X-RateLimit-Limit` header of a Toss rate-limit refusal (requests per second).
 * @param response The response.
 * @return The limit, or `std::nullopt` if absent or not a positive whole number.
 */
inline std::optional<int> reported_rate_limit(const network::HttpResponse& response) {
  const auto limit = broker_detail::integer_header(response, "X-RateLimit-Limit");
  if (!limit || *limit < 1 || *limit > std::numeric_limits<int>::max()) {
    return std::nullopt;
  }
  return static_cast<int>(*limit);
}

/** @brief The intervals Toss publishes; its codes are the library's names. */
inline constexpr BarInterval served_intervals[] = {{1, BarUnit::MINUTE}, {1, BarUnit::DAY}};

/**
 * @brief Refuses a bar interval Toss does not publish (it publishes one-minute and one-day bars
 *   only; nothing is aggregated).
 * @param interval The interval.
 * @return An `INVALID_ARGUMENT` error (`unsupported_interval`, not sent), or `std::nullopt`.
 */
inline std::optional<BrokerError> unsupported_bar_interval(BarInterval interval) {
  if (interval_served(served_intervals, interval)) {
    return std::nullopt;
  }
  return adapter::local_refusal(
    "unsupported_interval",
    "Toss publishes one-minute and one-day bars only; gate on "
    "BrokerCaps<Client>::supports_interval before asking for another"
  );
}

namespace detail {

/**
 * @brief Reads one side of a Toss order book into `levels`, in the order sent.
 * @param payload The book.
 * @param key `bids` or `asks`.
 * @param levels Where the levels go.
 * @throws std::runtime_error if the side is not an array of objects with decimal `price` and `volume`.
 */
inline void append_levels(const json::object& payload, std::string_view key, std::vector<DepthLevel>& levels) {
  const auto rows = payload.if_contains(key);
  if (!rows || !rows->is_array()) {
    throw std::runtime_error("missing array field: " + std::string(key));
  }
  levels.reserve(rows->as_array().size());
  for (const auto& value : rows->as_array()) {
    if (!value.is_object()) {
      throw std::runtime_error("order book entry is not an object");
    }
    const auto& row = value.as_object();
    levels.push_back(
      DepthLevel{
        Decimal64::parse(broker_detail::json_string(row, "price")),
        Decimal64::parse(broker_detail::json_string(row, "volume")),
      }
    );
  }
}

/**
 * @brief Reads one Toss order book, the REST reply's `result` or a stream frame's `data` (the same shape).
 *
 * The levels are sorted (`order_depth`) rather than taken in the order they arrive: Toss documents `asks` as
 * ascending and its own example lists them descending. Every level sent is kept, and a crossed or locked book is
 * kept as sent. `exchange_time_` is Toss's `timestamp`, when the book last changed; empty when it is `null` or
 * absent. `received_at_` is now; `sequence_` and `indicative_` are left for the caller.
 *
 * @param data The book: `currency`, `bids`, `asks`, and `timestamp` (a string or `null`).
 * @param instrument The instrument the book is stamped with.
 * @return The book.
 * @throws std::runtime_error if a field is missing or unreadable, a `timestamp` string included.
 */
inline DepthSnapshot read_book(const json::object& data, InstrumentId instrument) {
  DepthSnapshot book;
  book.instrument_ = std::move(instrument);
  book.currency_ = Currency(broker_detail::json_string(data, "currency"));
  append_levels(data, "bids", book.bids_);
  append_levels(data, "asks", book.asks_);
  order_depth(book);
  if (const auto stamp = data.if_contains("timestamp"); stamp && stamp->is_string()) {
    // The whole string: a view from `c_str()` would end at an embedded NUL and accept a valid prefix.
    const auto& text = stamp->as_string();
    book.exchange_time_ = parse_iso8601_timestamp(std::string_view(text.data(), text.size()));
    if (!book.exchange_time_) {
      throw std::runtime_error("invalid order book timestamp");
    }
  }
  book.received_at_ = std::chrono::system_clock::now();
  return book;
}

} // namespace detail

class TossBlockingClient;

/**
 * @brief The asynchronous Toss Securities REST client: market data, accounts and orders.
 *
 * It requests an access token when first needed, and again after Toss refuses the one it holds (as it
 * does once another program issues a token with the same key); one refresh is shared among concurrent
 * requests, and a refused request is not sent again.
 * Create it with `std::make_shared`. Each completion runs on the handler's associated executor, or on
 * the client's strand if it has none. A blocking wrapper is `TossBlockingClient`.
 */
class TossClient : public std::enable_shared_from_this<TossClient> {
public:
  /** @brief Completion handler for one normalized quote. */
  using QuoteHandler = net::any_completion_handler<void(Result<QuoteSnapshot>)>;

  /** @brief Completion handler for one normalized bar series. */
  using BarsHandler = net::any_completion_handler<void(Result<BarSeries>)>;

  /** @brief Completion handler for one normalized order book. */
  using DepthHandler = net::any_completion_handler<void(Result<DepthSnapshot>)>;

  /** @brief Completion handler for one instrument's price bounds. */
  using PriceLimitsHandler = net::any_completion_handler<void(Result<PriceLimits>)>;

  /** @brief Completion handler for recent executions. */
  using TradesHandler = net::any_completion_handler<void(Result<std::vector<TradePrint>>)>;

  /** @brief Completion handler for several instruments quoted at once. */
  using PricesHandler = net::any_completion_handler<void(Result<std::vector<QuoteSnapshot>>)>;

  /** @brief Completion handler for one trading calendar. */
  using CalendarHandler = net::any_completion_handler<void(Result<TradingCalendar>)>;

  /** @brief Completion handler for one instrument's reference data. */
  using InstrumentHandler = net::any_completion_handler<void(Result<Instrument>)>;
  /** @brief Completion handler for Toss account discovery. */
  using AccountsHandler = net::any_completion_handler<void(Result<std::vector<TossAccount>>)>;

  /** @brief Completion handler for one normalized holdings snapshot. */
  using HoldingsHandler = net::any_completion_handler<void(Result<HoldingsSnapshot>)>;
  /** @brief Completion handler for one normalized buying-power reading. */
  using BuyingPowerHandler = net::any_completion_handler<void(Result<BuyingPower>)>;
  /** @brief Completion handler for one instrument's sellable quantity. */
  using SellableQuantityHandler = net::any_completion_handler<void(Result<Decimal64>)>;
  /** @brief Completion handler for the account's commission schedule. */
  using CommissionScheduleHandler = net::any_completion_handler<void(Result<CommissionSchedule>)>;

  /** @brief Completion handler for one accepted Toss order instruction. */
  using OrderAckHandler = net::any_completion_handler<void(Result<OrderAck>)>;

  /** @brief Completion handler for one normalized page of orders. */
  using OrderPageHandler = net::any_completion_handler<void(Result<OrderPage>)>;

  /** @brief Completion handler for one normalized order. */
  using OrderHandler = net::any_completion_handler<void(Result<OrderSnapshot>)>;

  /** @brief Internal completion handler for a shared access-token refresh. */
  using TokenHandler = net::any_completion_handler<void(std::optional<BrokerError>)>;

  /** @brief The completion handler type of `async_ensure_token`. */
  using TokenResultHandler = net::any_completion_handler<void(Result<TossRest>)>;

  /**
   * @brief Constructs a client; nothing is sent until the first request.
   * @param executor The executor its strand runs on.
   * @param context The TLS context; borrowed, and must outlive the client.
   * @param config The credentials.
   * @param options HTTP options (set `rate_limit_` to pace requests).
   */
  TossClient(
    net::any_io_executor executor, ssl::context& context, TossConfig config, network::HttpClientOptions options = {}
  )
  : strand_(net::make_strand(std::move(executor))),
    config_(std::move(config)),
    http_(std::make_shared<network::AsyncHttpClient>(strand_, context, "openapi.tossinvest.com", "443", options)) {}

  /**
   * @brief Requests up to `count_` bars, oldest first.
   *
   * Fewer are returned, with `next_cursor_` set when more remain, if history runs out or after 50
   * pages (at most 10,000 bars). One-minute and one-day bars only.
   *
   * @tparam CompletionToken An Asio completion token.
   * @param query The query (one-minute or one-day bars only).
   * @param token The completion token, called with `Result<BarSeries>`.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_bars(BarQuery query, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<BarSeries>)>(
      [self = shared_from_this(), query = std::move(query)](auto&& handler) mutable {
        auto completion = BarsHandler(std::forward<decltype(handler)>(handler));
        net::post(self->strand_, [self, query = std::move(query), completion = std::move(completion)]() mutable {
          self->start_bars(std::move(query), std::move(completion));
        });
      },
      token
    );
  }

  /**
   * @brief Requests the trading calendar around a date: that date and the business days either side of it (three days).
   * @tparam CompletionToken An Asio completion token.
   * @param country The market.
   * @param from The date (empty: Toss's today).
   * @param token The completion token, called with `Result<TradingCalendar>`: a reply whose `today`
   *   has a readable date but no hours field for that market (`regularMarket` for US, `integrated` for
   *   KR) is refused with `invalid_calendar_response` rather than read as closed.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_calendar(Country country, std::optional<Date> from, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<TradingCalendar>)>(
      [self = shared_from_this(), country, from](auto&& handler) mutable {
        auto completion = CalendarHandler(std::forward<decltype(handler)>(handler));
        net::post(self->strand_, [self, country, from, completion = std::move(completion)]() mutable {
          self->start_calendar(country, from, std::move(completion));
        });
      },
      token
    );
  }

  /**
   * @brief Requests static reference data for one instrument.
   * @tparam CompletionToken An Asio completion token.
   * @param instrument The instrument.
   * @param token The completion token.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_instrument(InstrumentId instrument, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<Instrument>)>(
      [self = shared_from_this(), instrument = std::move(instrument)](auto&& handler) mutable {
        auto completion = InstrumentHandler(std::forward<decltype(handler)>(handler));
        net::post(
          self->strand_, [self, instrument = std::move(instrument), completion = std::move(completion)]() mutable {
            self->start_market_read(
              std::move(instrument), "/api/v1/stocks?symbols=", std::move(completion), parse_instrument
            );
          }
        );
      },
      token
    );
  }

  /**
   * @brief Requests today's upper and lower price bound for one instrument.
   * @tparam CompletionToken An Asio completion token.
   * @param instrument The instrument.
   * @param token The completion token.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_price_limits(InstrumentId instrument, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<PriceLimits>)>(
      [self = shared_from_this(), instrument = std::move(instrument)](auto&& handler) mutable {
        auto completion = PriceLimitsHandler(std::forward<decltype(handler)>(handler));
        net::post(
          self->strand_, [self, instrument = std::move(instrument), completion = std::move(completion)]() mutable {
            self->start_market_read(
              std::move(instrument), "/api/v1/price-limits?symbol=", std::move(completion), parse_price_limits
            );
          }
        );
      },
      token
    );
  }

  /**
   * @brief Requests recent executions for one instrument, newest first.
   * @tparam CompletionToken An Asio completion token.
   * @param instrument The instrument.
   * @param count The most trades to return, clamped to 1-50 (today's trades only).
   * @param token The completion token.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_trades(InstrumentId instrument, int count, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<std::vector<TradePrint>>)>(
      [self = shared_from_this(), instrument = std::move(instrument), count](auto&& handler) mutable {
        auto completion = TradesHandler(std::forward<decltype(handler)>(handler));
        net::post(
          self->strand_,
          [self, instrument = std::move(instrument), count, completion = std::move(completion)]() mutable {
            const int wanted = count < 1 ? 1 : (count > trade_limit_ ? trade_limit_ : count);
            self->start_market_read(
              std::move(instrument),
              "/api/v1/trades?count=" + std::to_string(wanted) + "&symbol=", std::move(completion), parse_trades
            );
          }
        );
      },
      token
    );
  }

  /**
   * @brief Quotes up to 200 instruments in one request.
   * @tparam CompletionToken An Asio completion token.
   * @param instruments The instruments; a longer list is refused, not split.
   * @param token The completion token, called with `Result<std::vector<QuoteSnapshot>>`.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_prices(std::vector<InstrumentId> instruments, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<std::vector<QuoteSnapshot>>)>(
      [self = shared_from_this(), instruments = std::move(instruments)](auto&& handler) mutable {
        auto completion = PricesHandler(std::forward<decltype(handler)>(handler));
        net::post(
          self->strand_, [self, instruments = std::move(instruments), completion = std::move(completion)]() mutable {
            self->start_prices(std::move(instruments), std::move(completion));
          }
        );
      },
      token
    );
  }

  /**
   * @brief Requests and normalizes the resting orders on both sides of the book.
   * @tparam CompletionToken An Asio completion token.
   * @param instrument The instrument.
   * @param token The completion token.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_depth(InstrumentId instrument, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<DepthSnapshot>)>(
      [self = shared_from_this(), instrument = std::move(instrument)](auto&& handler) mutable {
        auto completion = DepthHandler(std::forward<decltype(handler)>(handler));
        net::post(
          self->strand_, [self, instrument = std::move(instrument), completion = std::move(completion)]() mutable {
            self->start_depth(std::move(instrument), std::move(completion));
          }
        );
      },
      token
    );
  }

  /**
   * @brief Requests a quote for a Korean or US instrument.
   * @tparam CompletionToken An Asio completion token.
   * @param instrument The instrument.
   * @param token The completion token.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_quote(InstrumentId instrument, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<QuoteSnapshot>)>(
      [self = shared_from_this(), instrument = std::move(instrument)](auto&& handler) mutable {
        auto completion = QuoteHandler(std::forward<decltype(handler)>(handler));
        net::post(
          self->strand_, [self, instrument = std::move(instrument), completion = std::move(completion)]() mutable {
            self->start_quote(std::move(instrument), std::move(completion));
          }
        );
      },
      token
    );
  }

  /**
   * @brief Discovers the brokerage accounts available to the current credentials.
   * @tparam CompletionToken An Asio completion token.
   * @param token The completion token.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_accounts(CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<std::vector<TossAccount>>)>(
      [self = shared_from_this()](auto&& handler) mutable {
        auto completion = AccountsHandler(std::forward<decltype(handler)>(handler));
        net::post(self->strand_, [self, completion = std::move(completion)]() mutable {
          self->start_accounts(std::move(completion));
        });
      },
      token
    );
  }

  /**
   * @brief Requests the account's buying power in a currency.
   * @tparam CompletionToken An Asio completion token.
   * @param currency The currency; Toss answers KRW and USD, and any other is refused before sending.
   * @param account_sequence The account (`TossAccount::sequence_`).
   * @param token The completion token, called with `Result<BuyingPower>`.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_buying_power(Currency currency, std::int64_t account_sequence, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<BuyingPower>)>(
      [self = shared_from_this(), currency, account_sequence](auto&& handler) mutable {
        auto completion = BuyingPowerHandler(std::forward<decltype(handler)>(handler));
        net::post(self->strand_, [self, currency, account_sequence, completion = std::move(completion)]() mutable {
          self->start_buying_power(currency, account_sequence, std::move(completion));
        });
      },
      token
    );
  }

  /**
   * @brief Requests how much of one instrument the account may sell.
   * @tparam CompletionToken An Asio completion token.
   * @param instrument The instrument.
   * @param account_sequence The account (`TossAccount::sequence_`).
   * @param token The completion token.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_sellable_quantity(InstrumentId instrument, std::int64_t account_sequence, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<Decimal64>)>(
      [self = shared_from_this(), instrument = std::move(instrument), account_sequence](auto&& handler) mutable {
        auto completion = SellableQuantityHandler(std::forward<decltype(handler)>(handler));
        net::post(
          self->strand_,
          [self, instrument = std::move(instrument), account_sequence, completion = std::move(completion)]() mutable {
            self->start_sellable_quantity(std::move(instrument), account_sequence, std::move(completion));
          }
        );
      },
      token
    );
  }

  /**
   * @brief Requests the commission rates in force for the account.
   * @tparam CompletionToken An Asio completion token.
   * @param account_sequence The account (`TossAccount::sequence_`).
   * @param token The completion token.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_commissions(std::int64_t account_sequence, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<CommissionSchedule>)>(
      [self = shared_from_this(), account_sequence](auto&& handler) mutable {
        auto completion = CommissionScheduleHandler(std::forward<decltype(handler)>(handler));
        net::post(self->strand_, [self, account_sequence, completion = std::move(completion)]() mutable {
          self->start_commissions(account_sequence, std::move(completion));
        });
      },
      token
    );
  }

  /**
   * @brief Requests and normalizes holdings for one discovered account sequence.
   * @tparam CompletionToken An Asio completion token.
   * @param account_sequence The account (`TossAccount::sequence_`).
   * @param token The completion token.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_holdings(std::int64_t account_sequence, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<HoldingsSnapshot>)>(
      [self = shared_from_this(), account_sequence](auto&& handler) mutable {
        auto completion = HoldingsHandler(std::forward<decltype(handler)>(handler));
        net::post(self->strand_, [self, account_sequence, completion = std::move(completion)]() mutable {
          self->start_holdings(account_sequence, std::move(completion));
        });
      },
      token
    );
  }

  /**
   * @brief Places an order.
   *
   * The request is never resent. After an error for which `runner::outcome_of` returns
   * `INDETERMINATE` (`BrokerError::reached_broker_` set and a category of `TRANSPORT`, `CANCELLED`
   * or `PROTOCOL`, or `HTTP` with a status of 500 or more), the outcome is unknown. Toss's
   * refusals other than a rate limit are reported as `PROTOCOL`, so they count too, with two exceptions:
   * `409 opposite-pending-order-exists`, which Toss documents as a refusal while an opposite order on
   * the instrument is open or its cancel is in progress, is `INVALID_ARGUMENT` with
   * `BrokerError::opposing_order_pending_` set, so the order does not exist, and so are the `422` codes of a
   * fractional order outside its hours. With
   * `OrderRequest::client_order_id_` set, Toss treats it as an idempotency key for ten minutes, so
   * sending the same order again returns the original result; without one, read `async_orders` before
   * placing again.
   *
   * Refused before sending, among others: an instrument whose venue is not Toss's own (`COMBINED`
   * for Korea, `UNSPECIFIED` for the US); an `OrderRequest::venue_`; a trigger price; a type other
   * than limit or market; a condition other than `DAY`; an unsupported session; a fractional
   * quantity (except a US market sell, up to six decimals); an `OrderRequest::order_amount_` other than on a
   * US market buy with no quantity; a Korean price that is not whole won; a
   * client order id that is not 1-36 characters of `[A-Za-z0-9_-]`.
   *
   * @tparam CompletionToken An Asio completion token.
   * @param account_sequence The account (`TossAccount::sequence_`).
   * @param order The order.
   * @param token The completion token, called with `Result<OrderAck>`.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_place_order(std::int64_t account_sequence, OrderRequest order, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<OrderAck>)>(
      [self = shared_from_this(), account_sequence, order = std::move(order)](auto&& handler) mutable {
        auto completion = OrderAckHandler(std::forward<decltype(handler)>(handler));
        net::post(
          self->strand_,
          [self, account_sequence, order = std::move(order), completion = std::move(completion)]() mutable {
            self->start_place_order(account_sequence, std::move(order), std::move(completion));
          }
        );
      },
      token
    );
  }

  /**
   * @brief Amends an open order's price, and for a Korean order its quantity.
   *
   * After an error of unknown outcome (see `async_place_order`) the amendment may have been made; an
   * amendment has no idempotency key. `409 opposite-pending-order-exists` is a refusal, as for a
   * placement: the amendment was not made.
   * Toss answers with a new id in `OrderAck::order_id_`, naming this amendment. If Toss carries it
   * out, the original becomes `REPLACED` and the order rests under the new id; if Toss rejects it,
   * the new id names a `REPLACE_REJECTED` row and the original rests unchanged under its own id. Read
   * the order's state before acting on either id.
   *
   * @tparam CompletionToken An Asio completion token.
   * @param account_sequence The account (`TossAccount::sequence_`).
   * @param amendment The amendment.
   * @param token The completion token, called with `Result<OrderAck>`.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_replace_order(std::int64_t account_sequence, TossAmendment amendment, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<OrderAck>)>(
      [self = shared_from_this(), account_sequence, amendment = std::move(amendment)](auto&& handler) mutable {
        auto completion = OrderAckHandler(std::forward<decltype(handler)>(handler));
        net::post(
          self->strand_,
          [self, account_sequence, amendment = std::move(amendment), completion = std::move(completion)]() mutable {
            self->start_replace_order(account_sequence, std::move(amendment), std::move(completion));
          }
        );
      },
      token
    );
  }

  /**
   * @brief Cancels an open order.
   *
   * After an error of unknown outcome (see `async_place_order`) the order may still rest.
   * Toss answers with a new id in `OrderAck::order_id_` that names this cancellation, not the order.
   * If Toss rejects the cancellation, that row is `CANCEL_REJECTED` and the original order rests
   * under its own id.
   *
   * @tparam CompletionToken An Asio completion token.
   * @param account_sequence The account (`TossAccount::sequence_`).
   * @param order_id Toss's order id.
   * @param token The completion token, called with `Result<OrderAck>`.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_cancel_order(std::int64_t account_sequence, std::string order_id, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<OrderAck>)>(
      [self = shared_from_this(), account_sequence, order_id = std::move(order_id)](auto&& handler) mutable {
        auto completion = OrderAckHandler(std::forward<decltype(handler)>(handler));
        net::post(
          self->strand_,
          [self, account_sequence, order_id = std::move(order_id), completion = std::move(completion)]() mutable {
            self->start_cancel_order(account_sequence, std::move(order_id), std::move(completion));
          }
        );
      },
      token
    );
  }

  /**
   * @brief Requests a page of orders.
   *
   * Only orders placed as limit, market or closing-auction limit orders are listed or readable;
   * orders of other types placed outside the API (such as after-hours closing-price orders placed in
   * the app) are not.
   *
   * An `OPEN` listing returns all matching open orders and no cursor. A `CLOSED` listing pages: pass
   * `OrderPage::next_cursor_` back as `cursor_` to continue.
   *
   * @tparam CompletionToken An Asio completion token.
   * @param query The query.
   * @param token The completion token, called with `Result<OrderPage>`.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_orders(TossOrderQuery query, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<OrderPage>)>(
      [self = shared_from_this(), query = std::move(query)](auto&& handler) mutable {
        auto completion = OrderPageHandler(std::forward<decltype(handler)>(handler));
        net::post(self->strand_, [self, query = std::move(query), completion = std::move(completion)]() mutable {
          self->start_orders(std::move(query), std::move(completion));
        });
      },
      token
    );
  }

  /**
   * @brief Requests one order by id, in any state.
   *
   * Only orders placed as limit, market or closing-auction limit orders are listed or readable;
   * orders of other types placed outside the API (such as after-hours closing-price orders placed in
   * the app) are not.
   *
   * @tparam CompletionToken An Asio completion token.
   * @param account_sequence The account (`TossAccount::sequence_`).
   * @param order_id Toss's order id.
   * @param token The completion token.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_order(std::int64_t account_sequence, std::string order_id, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<OrderSnapshot>)>(
      [self = shared_from_this(), account_sequence, order_id = std::move(order_id)](auto&& handler) mutable {
        auto completion = OrderHandler(std::forward<decltype(handler)>(handler));
        net::post(
          self->strand_,
          [self, account_sequence, order_id = std::move(order_id), completion = std::move(completion)]() mutable {
            self->start_order(account_sequence, std::move(order_id), std::move(completion));
          }
        );
      },
      token
    );
  }

  /**
   * @brief Returns the rate limiter's statistics.
   *
   * Read them on the client's strand or while no request is in progress (between calls on the
   * blocking client).
   *
   * @return The statistics, or null if the client has no rate-limit budget.
   */
  const network::RateLimitStats* rate_limit_stats() const {
    const auto* limiter = http_->rate_limits();
    return limiter ? &limiter->stats() : nullptr;
  }

  /**
   * @brief Returns the access token the client holds, to reuse in another client or a later process
   *   (`adopt_token`).
   *
   * Toss keeps one valid token per key: issuing a token revokes the one issued before it, so programs
   * running with the same key share one token rather than each requesting its own. **The token is a
   * bearer credential**: store it as carefully as the key and secret.
   *
   * Read it on the client's strand or before any request; on the blocking client, between calls.
   *
   * @return The token, empty until a request has obtained one.
   */
  TossRest token() const {
    return token_;
  }

  /**
   * @brief Uses a token issued earlier for the same key instead of requesting one.
   *
   * When Toss refuses the token a request carried (HTTP 401), that request fails with Toss's code and
   * is not sent again, and the client drops the token: the next request asks for a new one, which
   * revokes the token every other holder of it has and which `token()` then returns. The token does
   * not identify its key, so key stored tokens by key, and discard one Toss refused. **The token is a
   * bearer credential**: store it as carefully as the key and secret.
   *
   * Call it on the client's strand or before any request; on the blocking client, between calls. A blocking client given a
   * `network::TokenStore` shares its token with other clients and programs without this call.
   *
   * @param token The token.
   * @return `false` (nothing adopted) if the token is empty or expires within five minutes.
   */
  bool adopt_token(TossRest token) {
    if (!token.valid()) {
      return false;
    }
    token_ = std::move(token);
    return true;
  }

  /**
   * @brief Requests an access token unless the held one stays valid for five more minutes, as any request
   *   does first, and reports the token held afterwards.
   * @tparam CompletionToken An Asio completion token.
   * @param token The completion token, called with `Result<TossRest>`: a bearer credential, never to be logged.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_ensure_token(CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<TossRest>)>(
      [self = shared_from_this()](auto&& handler) mutable {
        auto completion = TokenResultHandler(std::forward<decltype(handler)>(handler));
        net::post(self->strand_, [self, completion = std::move(completion)]() mutable {
          self->request_token(
            TokenHandler([self, completion = std::move(completion)](std::optional<BrokerError> error) mutable {
              self->deliver(
                std::move(completion), error ? Result<TossRest>(std::move(*error)) : Result<TossRest>(self->token_)
              );
            })
          );
        });
      },
      token
    );
  }

  /**
   * @brief Drops the held token: the next request asks for one.
   *
   * Call it on the client's strand or before any request; on the blocking client, between calls.
   */
  void forget_token() {
    token_ = TossRest{};
  }

  /** @brief Cancels transport work and queued HTTP operations. */
  void close() {
    http_->close();
  }

private:
  friend struct TossClientTestAccess;
  friend class TossBlockingClient;

  /** @brief Which order instruction a reply answers, as stated by the request's builder. */
  enum class OrderOperation { UNCLASSIFIED, PLACE, REPLACE, CANCEL };

  net::strand<net::any_io_executor> strand_;
  TossConfig config_;
  std::shared_ptr<network::AsyncHttpClient> http_;
  TossRest token_;
  bool refreshing_{false};
  std::deque<TokenHandler> token_waiters_;
  /** @brief Whether a blocking client's token store prepares every token, under the store's lock. */
  bool store_managed_{false};

  /** @brief One bar request spanning however many Toss pages it needs; `descending_` holds the bars newest first. */
  struct BarOperation {
    BarQuery query_;
    Currency currency_;
    std::vector<Bar> descending_;
    std::optional<std::string> before_;
    std::optional<std::string> last_cursor_;
    int pages_{0};
    BarsHandler completion_;

    BarOperation(BarQuery query, BarsHandler completion)
    : query_(std::move(query)), completion_(std::move(completion)) {
      if (query_.before_) {
        before_ = format_iso8601_utc(*query_.before_);
      }
    }
  };

  /** @brief Largest number of bars Toss returns in one page. */
  static constexpr int bar_page_limit_ = 200;

  /** @brief Most pages one bar request may consume. */
  static constexpr int bar_page_budget_ = 50;

  /** @brief Validates a bar request and starts paging. */
  void start_bars(BarQuery query, BarsHandler completion) {
    if (auto invalid = validate_bar_query(query)) {
      deliver(std::move(completion), Result<BarSeries>(std::move(*invalid)));
      return;
    }

    auto operation = std::make_shared<BarOperation>(std::move(query), std::move(completion));
    ensure_token(TokenHandler([self = shared_from_this(), operation](std::optional<BrokerError> token_error) mutable {
      if (token_error) {
        self->deliver(std::move(operation->completion_), Result<BarSeries>(std::move(*token_error)));
        return;
      }
      self->request_bars(operation);
    }));
  }

  /** @brief Returns an error when Toss cannot answer the request as described. */
  static std::optional<BrokerError> validate_bar_query(const BarQuery& query) {
    if (!broker_detail::valid_symbol(query.instrument_.symbol_)) {
      return adapter::local_refusal("invalid_instrument", "bar request requires a symbol");
    }
    if (query.count_ < 1) {
      return adapter::local_refusal("invalid_count", "bar request must ask for at least one bar");
    }
    return unsupported_bar_interval(query.interval_);
  }

  /** @brief Sends the next page of a bar request. */
  void request_bars(const std::shared_ptr<BarOperation>& operation) {
    const int outstanding = operation->query_.count_ - static_cast<int>(operation->descending_.size());
    const int wanted = outstanding > bar_page_limit_ ? bar_page_limit_ : outstanding;

    std::string target =
      "/api/v1/candles?symbol=" + broker_detail::query_encode(operation->query_.instrument_.symbol_) +
      "&interval=" + bar_interval_name(operation->query_.interval_) + "&count=" + std::to_string(wanted) +
      "&adjusted=" + (operation->query_.adjusted_ ? "true" : "false");
    if (operation->before_) {
      target += "&before=" + broker_detail::query_encode(*operation->before_);
    }

    network::HttpRequest request;
    request.group_ = network::RateLimitGroup::MARKET_DATA;
    request.method_ = http::verb::get;
    request.target_ = std::move(target);
    request.headers_.emplace_back("Authorization", "Bearer " + token_.access_token_);

    ++operation->pages_;
    send(std::move(request), [self = shared_from_this(), operation](Result<network::HttpResponse> result) mutable {
      self->handle_bars_page(operation, std::move(result));
    });
  }

  /** @brief Accumulates one page and either continues or finishes the request. */
  void handle_bars_page(const std::shared_ptr<BarOperation>& operation, Result<network::HttpResponse> result) {
    std::optional<std::string> cursor;
    auto appended =
      parse_bars_page(std::move(result), operation->query_, operation->descending_, cursor, operation->currency_);
    if (appended) {
      deliver(std::move(operation->completion_), Result<BarSeries>(std::move(*appended)));
      return;
    }

    const int collected = static_cast<int>(operation->descending_.size());
    const bool satisfied = collected >= operation->query_.count_;
    const bool exhausted = !cursor || cursor->empty();
    const bool repeated = cursor && operation->last_cursor_ && *cursor == *operation->last_cursor_;
    const bool spent = operation->pages_ >= bar_page_budget_;
    if (satisfied || exhausted || repeated || spent) {
      finish_bars(operation, cursor);
      return;
    }

    operation->last_cursor_ = cursor;
    operation->before_ = cursor;
    request_bars(operation);
  }

  /**
   * @brief Appends one page's bars to `into` and sets `cursor`, or returns the error that ends the request.
   *
   * A page with no bar clears the cursor, which ends the request.
   */
  static std::optional<BrokerError> parse_bars_page(
    Result<network::HttpResponse> result, const BarQuery& query, std::vector<Bar>& into,
    std::optional<std::string>& cursor, Currency& currency
  ) {
    if (!result) {
      return std::move(result.error());
    }
    BrokerError parse_error;
    auto document = broker_detail::parse_object(result.value(), parse_error);
    if (!document) {
      return parse_error;
    }
    if (result.value().result_int() < 200 || result.value().result_int() >= 300) {
      return toss_error(result.value(), *document);
    }

    try {
      const auto& payload = required_object(*document, "result");
      const auto rows = payload.if_contains("candles");
      if (!rows || !rows->is_array()) {
        throw std::runtime_error("missing array field: candles");
      }
      const auto before = into.size();
      for (const auto& value : rows->as_array()) {
        if (!value.is_object()) {
          throw std::runtime_error("candle entry is not an object");
        }
        const auto& row = value.as_object();
        const auto stated = Currency(broker_detail::json_string(row, "currency"));
        if (into.empty() && before == 0) {
          currency = stated;
        } else if (!(stated == currency)) {
          throw std::runtime_error("candle currency changed within one series");
        }
        into.push_back(parse_bar(row, query));
      }
      if (into.size() == before) {
        cursor.reset();
        return std::nullopt;
      }
      if (const auto next = payload.if_contains("nextBefore"); next && next->is_string()) {
        cursor = std::string(next->as_string());
      } else {
        cursor.reset();
      }
      return std::nullopt;
    } catch (const std::exception& exception) {
      BrokerError error;
      error.category_ = ErrorCategory::PROTOCOL;
      error.broker_code_ = "invalid_candle_response";
      error.message_ = exception.what();
      return error;
    }
  }

  /** @brief Normalizes one Toss candle: a one-minute bar is stamped at its close, a one-day bar at its open. */
  static Bar parse_bar(const json::object& row, const BarQuery& query) {
    static_cast<void>(query);
    Bar bar;
    const auto timestamp = parse_iso8601_timestamp(broker_detail::json_string(row, "timestamp"));
    if (!timestamp) {
      throw std::runtime_error("invalid candle timestamp");
    }
    bar.timestamp_ = *timestamp;
    bar.open_ = Decimal64::parse(broker_detail::json_string(row, "openPrice"));
    bar.high_ = Decimal64::parse(broker_detail::json_string(row, "highPrice"));
    bar.low_ = Decimal64::parse(broker_detail::json_string(row, "lowPrice"));
    bar.close_ = Decimal64::parse(broker_detail::json_string(row, "closePrice"));
    bar.volume_ = Decimal64::parse(broker_detail::json_string(row, "volume"));
    return bar;
  }

  /** @brief Delivers the series, oldest bar first and trimmed to the newest `count_` bars. */
  void finish_bars(const std::shared_ptr<BarOperation>& operation, const std::optional<std::string>& cursor) {
    BarSeries series;
    series.instrument_ = operation->query_.instrument_;
    series.interval_ = operation->query_.interval_;
    series.stamp_ = operation->query_.interval_ == BarInterval{1, BarUnit::MINUTE} ? BarStamp::CLOSE : BarStamp::OPEN;
    series.currency_ = operation->currency_;
    series.adjusted_ = operation->query_.adjusted_;
    series.received_at_ = std::chrono::system_clock::now();

    auto& bars = operation->descending_;
    if (static_cast<int>(bars.size()) > operation->query_.count_) {
      bars.resize(static_cast<std::size_t>(operation->query_.count_));
    }
    series.bars_.assign(bars.rbegin(), bars.rend());
    if (cursor && !cursor->empty()) {
      series.next_cursor_ = *cursor;
    }
    deliver(std::move(operation->completion_), Result<BarSeries>(std::move(series)));
  }

  /** @brief Returns the `result` member of a market-data response, or the error ending it. */
  static Result<json::value> market_result(Result<network::HttpResponse> response) {
    if (!response) {
      return Result<json::value>(std::move(response.error()));
    }
    BrokerError parse_error;
    auto document = broker_detail::parse_object(response.value(), parse_error);
    if (!document) {
      return Result<json::value>(std::move(parse_error));
    }
    if (response.value().result_int() < 200 || response.value().result_int() >= 300) {
      return Result<json::value>(toss_error(response.value(), *document));
    }
    const auto payload = document->if_contains("result");
    if (!payload) {
      BrokerError error;
      error.category_ = ErrorCategory::PROTOCOL;
      error.broker_code_ = "invalid_market_response";
      error.message_ = "response carries no result";
      return Result<json::value>(std::move(error));
    }
    return Result<json::value>(std::move(*payload));
  }

  /**
   * @brief Normalizes Toss's reference data, keeping the instrument the caller asked about.
   *
   * `price_rule_` is the library's own: Toss names a tick only when it refuses a price off it.
   */
  static Result<Instrument> parse_instrument(InstrumentId requested, Result<network::HttpResponse> result) {
    auto payload = market_result(std::move(result));
    if (!payload) {
      return Result<Instrument>(std::move(payload.error()));
    }
    try {
      if (!payload.value().is_array() || payload.value().as_array().empty()) {
        throw std::runtime_error("reference data result is not a non-empty array");
      }
      const auto& row = payload.value().as_array().front().as_object();
      if (broker_detail::json_string(row, "symbol") != requested.symbol_) {
        throw std::runtime_error("reference data response symbol does not match request");
      }

      Instrument instrument;
      instrument.id_ = std::move(requested);
      instrument.name_ = broker_detail::json_string(row, "name");
      instrument.english_name_ = broker_detail::json_string(row, "englishName");
      instrument.isin_ = broker_detail::json_string(row, "isinCode");
      instrument.segment_ = market_segment(broker_detail::json_string(row, "market"));
      instrument.type_ = normalized_security_type(broker_detail::json_string(row, "securityType"));
      instrument.status_ = normalized_listing_status(broker_detail::json_string(row, "status"));
      instrument.currency_ = Currency(broker_detail::json_string(row, "currency"));
      if (const auto value = row.if_contains("isCommonShare"); value && value->is_bool()) {
        instrument.common_share_ = value->as_bool();
      }
      instrument.listed_on_ = stated_calendar_date(row, "listDate");
      instrument.delisted_on_ = stated_calendar_date(row, "delistDate");
      instrument.shares_outstanding_ = nullable_decimal(row, "sharesOutstanding");
      // A cast country keeps the unknown rule.
      instrument.price_rule_ = PriceRule::unknown("no price grid is known for this market");
      switch (instrument.id_.country_) {
        case Country::KR:
          instrument.price_rule_ = krx::price_rule_for(instrument.type_);
          break;
        case Country::US:
          instrument.price_rule_ = PriceRule::unconstrained();
          break;
      }
      return Result<Instrument>(std::move(instrument));
    } catch (const std::exception& exception) {
      return Result<Instrument>(market_error("invalid_reference_response", exception));
    }
  }

  /** @brief Maps Toss's security type, tolerating a value this library has not normalized. */
  static SecurityType normalized_security_type(std::string_view code) {
    if (code == "STOCK") {
      return SecurityType::STOCK;
    }
    if (code == "FOREIGN_STOCK") {
      return SecurityType::FOREIGN_STOCK;
    }
    if (code == "DEPOSITARY_RECEIPT") {
      return SecurityType::DEPOSITARY_RECEIPT;
    }
    if (code == "INFRASTRUCTURE_FUND") {
      return SecurityType::INFRASTRUCTURE_FUND;
    }
    if (code == "REIT") {
      return SecurityType::REIT;
    }
    if (code == "ETF") {
      return SecurityType::ETF;
    }
    if (code == "FOREIGN_ETF") {
      return SecurityType::FOREIGN_ETF;
    }
    if (code == "ETN") {
      return SecurityType::ETN;
    }
    if (code == "STOCK_WARRANTS") {
      return SecurityType::STOCK_WARRANT;
    }
    return SecurityType::UNKNOWN;
  }

  /** @brief Maps Toss's listing status, tolerating an unfamiliar value. */
  static InstrumentStatus normalized_listing_status(std::string_view code) {
    if (code == "SCHEDULED") {
      return InstrumentStatus::SCHEDULED;
    }
    if (code == "ACTIVE") {
      return InstrumentStatus::ACTIVE;
    }
    if (code == "DELISTED") {
      return InstrumentStatus::DELISTED;
    }
    return InstrumentStatus::UNKNOWN;
  }

  /**
   * @brief Reads a listing or delisting date: absent or `null` is not stated, anything but a real date is unreadable.
   */
  static StatedDate stated_calendar_date(const json::object& row, std::string_view key) {
    const auto bound = calendar_bound(row, key);
    if (bound.unreadable_) {
      return StatedDate::unreadable();
    }
    return bound.date_ ? StatedDate::stated(*bound.date_) : StatedDate{};
  }

  /** @brief Validates the request and asks for the calendar of one market. */
  void start_calendar(Country country, std::optional<Date> from, CalendarHandler completion) {
    if (from && !is_valid_date(*from)) {
      auto error = adapter::local_refusal("invalid_date", "calendar request requires a valid Gregorian date");
      deliver(std::move(completion), Result<TradingCalendar>(std::move(error)));
      return;
    }

    ensure_token(TokenHandler(
      [self = shared_from_this(), country, from,
        completion = std::move(completion)](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->deliver(std::move(completion), Result<TradingCalendar>(std::move(*token_error)));
          return;
        }
        network::HttpRequest request;
        request.group_ = network::RateLimitGroup::REFERENCE;
        request.method_ = http::verb::get;
        request.target_ = std::string("/api/v1/market-calendar/") + std::string(market_code(country));
        if (from) {
          request.target_ += "?date=" + iso_date(*from);
        }
        request.headers_.emplace_back("Authorization", "Bearer " + self->token_.access_token_);
        self->send(
          std::move(request),
          [self, country, completion = std::move(completion)](Result<network::HttpResponse> result) mutable {
            self->deliver(std::move(completion), parse_calendar(country, std::move(result)));
          }
        );
      }
    ));
  }

  /**
   * @brief Normalizes Toss's calendar into the three days it reports; the hours are not kept.
   *
   * Today is open if its market's hours are not `null`; a `today` without the field is refused.
   */
  static Result<TradingCalendar> parse_calendar(Country country, Result<network::HttpResponse> result) {
    auto payload = market_result(std::move(result));
    if (!payload) {
      return Result<TradingCalendar>(std::move(payload.error()));
    }
    try {
      if (!payload.value().is_object()) {
        throw std::runtime_error("calendar result is not an object");
      }
      const auto& object = payload.value().as_object();
      TradingCalendar calendar;
      calendar.country_ = country;
      const std::string_view hours = calendar_hours_field(country);
      append_calendar_day(object, "previousBusinessDay", hours, true, calendar);
      append_calendar_day(object, "today", hours, false, calendar);
      append_calendar_day(object, "nextBusinessDay", hours, true, calendar);
      std::sort(calendar.days_.begin(), calendar.days_.end(), [](const TradingDay& lhs, const TradingDay& rhs) {
        return lhs.date_ < rhs.date_;
      });
      calendar.received_at_ = std::chrono::system_clock::now();
      return Result<TradingCalendar>(std::move(calendar));
    } catch (const std::exception& exception) {
      return Result<TradingCalendar>(market_error("invalid_calendar_response", exception));
    }
  }

  /** @brief Reads one reported day, deciding whether the market opens on it. */
  static void append_calendar_day(
    const json::object& object, std::string_view key, std::string_view hours_key, bool business_day,
    TradingCalendar& calendar
  ) {
    const auto value = object.if_contains(key);
    if (!value || !value->is_object()) {
      return;
    }
    const auto& row = value->as_object();
    const auto date = parse_calendar_date(broker_detail::json_string(row, "date"));
    if (!date) {
      // Counted, not refused: `today` must survive a damaged neighbour.
      ++calendar.unreadable_days_;
      return;
    }
    TradingDay day;
    day.date_ = *date;
    if (business_day) {
      day.open_ = true;
    } else {
      const auto hours = row.if_contains(hours_key);
      if (!hours) {
        throw std::runtime_error("calendar day has no " + std::string(hours_key) + " field");
      }
      day.open_ = !hours->is_null();
    }
    calendar.days_.push_back(day);
  }

  /** @brief Parses a `YYYY-MM-DD` calendar date, or nothing if the text is not one. */
  static std::optional<Date> parse_calendar_date(std::string_view text) {
    if (text.size() != 10 || text[4] != '-' || text[7] != '-') {
      return std::nullopt;
    }
    const auto digits = [&](std::size_t at, std::size_t count) -> std::optional<int> {
      int value = 0;
      for (std::size_t index = at; index < at + count; ++index) {
        const auto character = text[index];
        if (character < '0' || character > '9') {
          return std::nullopt;
        }
        value = value * 10 + (character - '0');
      }
      return value;
    };
    const auto year = digits(0, 4);
    const auto month = digits(5, 2);
    const auto day = digits(8, 2);
    if (!year || !month || !day) {
      return std::nullopt;
    }
    Date date;
    date.year_ = *year;
    date.month_ = static_cast<unsigned>(*month);
    date.day_ = static_cast<unsigned>(*day);
    return is_valid_date(date) ? std::optional<Date>(date) : std::nullopt;
  }

  /** @brief A date bound as the wire gave it: absent, readable, or stated and unreadable. */
  struct CalendarBound {
    std::optional<Date> date_;
    bool unreadable_{false};
  };

  /** @brief Reads an optional date bound; absent or `null` is not stated (a rate with no scheduled change). */
  static CalendarBound calendar_bound(const json::object& row, std::string_view key) {
    CalendarBound bound;
    const auto value = row.if_contains(key);
    if (!value || value->is_null()) {
      return bound;
    }
    if (!value->is_string()) {
      bound.unreadable_ = true;
      return bound;
    }
    bound.date_ = parse_calendar_date(value->as_string().c_str());
    bound.unreadable_ = !bound.date_;
    return bound;
  }

  /** @brief Most executions Toss returns in one request. */
  static constexpr int trade_limit_ = 50;

  /** @brief Most instruments Toss quotes in one request. */
  static constexpr int price_batch_limit_ = 200;

  /** @brief Issues one authenticated market-data GET for a single instrument and hands the response to `parse`. */
  template <typename Handler, typename Parse>
  void start_market_read(InstrumentId instrument, std::string prefix, Handler completion, Parse parse) {
    using ResultType = decltype(parse(InstrumentId{}, Result<network::HttpResponse>(BrokerError{})));
    static_assert(!std::is_void<ResultType>::value, "a market-data parser must return a Result");
    if (!broker_detail::valid_symbol(instrument.symbol_)) {
      auto error = adapter::local_refusal("invalid_instrument", "market data request requires a symbol");
      deliver(std::move(completion), ResultType(std::move(error)));
      return;
    }

    ensure_token(TokenHandler(
      [self = shared_from_this(), instrument = std::move(instrument), prefix = std::move(prefix),
        completion = std::move(completion), parse](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->deliver(std::move(completion), ResultType(std::move(*token_error)));
          return;
        }
        network::HttpRequest request;
        request.group_ = network::RateLimitGroup::MARKET_DATA;
        request.method_ = http::verb::get;
        request.target_ = prefix + broker_detail::query_encode(instrument.symbol_);
        request.headers_.emplace_back("Authorization", "Bearer " + self->token_.access_token_);
        self->send(
          std::move(request),
          [self, instrument = std::move(instrument), completion = std::move(completion),
            parse](Result<network::HttpResponse> result) mutable {
            self->deliver(std::move(completion), parse(std::move(instrument), std::move(result)));
          }
        );
      }
    ));
  }

  /** @brief Normalizes Toss's price limits; both are `null` in a market without one, and stay absent. */
  static Result<PriceLimits> parse_price_limits(InstrumentId instrument, Result<network::HttpResponse> result) {
    static_cast<void>(instrument);
    auto payload = market_result(std::move(result));
    if (!payload) {
      return Result<PriceLimits>(std::move(payload.error()));
    }
    try {
      if (!payload.value().is_object()) {
        throw std::runtime_error("price limit result is not an object");
      }
      const auto& object = payload.value().as_object();
      PriceLimits limits;
      limits.currency_ = Currency(broker_detail::json_string(object, "currency"));
      limits.upper_ = nullable_decimal(object, "upperLimitPrice");
      limits.lower_ = nullable_decimal(object, "lowerLimitPrice");
      if (const auto stamp = object.if_contains("timestamp"); stamp && stamp->is_string()) {
        limits.exchange_time_ = parse_iso8601_timestamp(stamp->as_string().c_str());
      }
      return Result<PriceLimits>(std::move(limits));
    } catch (const std::exception& exception) {
      return Result<PriceLimits>(market_error("invalid_price_limit_response", exception));
    }
  }

  /** @brief Normalizes Toss's recent executions. */
  static Result<std::vector<TradePrint>> parse_trades(InstrumentId instrument, Result<network::HttpResponse> result) {
    static_cast<void>(instrument);
    auto payload = market_result(std::move(result));
    if (!payload) {
      return Result<std::vector<TradePrint>>(std::move(payload.error()));
    }
    try {
      if (!payload.value().is_array()) {
        throw std::runtime_error("trade result is not an array");
      }
      const auto& rows = payload.value().as_array();
      std::vector<TradePrint> prints;
      prints.reserve(rows.size());
      for (const auto& value : rows) {
        if (!value.is_object()) {
          throw std::runtime_error("trade entry is not an object");
        }
        const auto& row = value.as_object();
        TradePrint print;
        print.price_ = Decimal64::parse(broker_detail::json_string(row, "price"));
        print.quantity_ = Decimal64::parse(broker_detail::json_string(row, "volume"));
        print.currency_ = Currency(broker_detail::json_string(row, "currency"));
        print.exchange_time_ = parse_iso8601_timestamp(broker_detail::json_string(row, "timestamp"));
        if (!print.exchange_time_) {
          throw std::runtime_error("invalid trade timestamp");
        }
        prints.push_back(std::move(print));
      }
      return Result<std::vector<TradePrint>>(std::move(prints));
    } catch (const std::exception& exception) {
      return Result<std::vector<TradePrint>>(market_error("invalid_trade_response", exception));
    }
  }

  /** @brief Validates a batch and requests every instrument's price in one call. */
  void start_prices(std::vector<InstrumentId> instruments, PricesHandler completion) {
    if (instruments.empty()) {
      auto error = adapter::local_refusal("empty_batch", "a batch price request needs at least one instrument");
      deliver(std::move(completion), Result<std::vector<QuoteSnapshot>>(std::move(error)));
      return;
    }
    if (static_cast<int>(instruments.size()) > price_batch_limit_) {
      auto error = adapter::local_refusal(
        "batch_too_large",
        "Toss quotes at most two hundred instruments per request; a longer list is "
        "refused rather than split, because splitting would spend several times the "
        "request budget a batch call exists to save"
      );
      deliver(std::move(completion), Result<std::vector<QuoteSnapshot>>(std::move(error)));
      return;
    }

    std::string symbols;
    for (const auto& instrument : instruments) {
      if (!broker_detail::valid_symbol(instrument.symbol_)) {
        auto error =
          adapter::local_refusal("invalid_instrument", "batch price request requires a symbol for every instrument");
        deliver(std::move(completion), Result<std::vector<QuoteSnapshot>>(std::move(error)));
        return;
      }
      if (!symbols.empty()) {
        symbols += ',';
      }
      symbols += instrument.symbol_;
    }

    ensure_token(TokenHandler(
      [self = shared_from_this(), instruments = std::move(instruments), symbols = std::move(symbols),
        completion = std::move(completion)](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->deliver(std::move(completion), Result<std::vector<QuoteSnapshot>>(std::move(*token_error)));
          return;
        }
        network::HttpRequest request;
        request.group_ = network::RateLimitGroup::MARKET_DATA;
        request.method_ = http::verb::get;
        request.target_ = "/api/v1/prices?symbols=" + broker_detail::query_encode(symbols);
        request.headers_.emplace_back("Authorization", "Bearer " + self->token_.access_token_);
        self->send(
          std::move(request),
          [self, instruments = std::move(instruments),
            completion = std::move(completion)](Result<network::HttpResponse> result) mutable {
            self->deliver(std::move(completion), parse_prices(instruments, std::move(result)));
          }
        );
      }
    ));
  }

  /** @brief Normalizes a batch of quotes, keeping the caller's instruments; a symbol not asked for is an error. */
  static Result<std::vector<QuoteSnapshot>> parse_prices(
    const std::vector<InstrumentId>& requested, Result<network::HttpResponse> result
  ) {
    auto payload = market_result(std::move(result));
    if (!payload) {
      return Result<std::vector<QuoteSnapshot>>(std::move(payload.error()));
    }
    try {
      if (!payload.value().is_array()) {
        throw std::runtime_error("price result is not an array");
      }
      const auto& rows = payload.value().as_array();
      std::vector<QuoteSnapshot> quotes;
      quotes.reserve(rows.size());
      for (const auto& value : rows) {
        if (!value.is_object()) {
          throw std::runtime_error("price entry is not an object");
        }
        const auto& row = value.as_object();
        const auto symbol = broker_detail::json_string(row, "symbol");
        const auto match = std::find_if(requested.begin(), requested.end(), [&symbol](const InstrumentId& candidate) {
          return candidate.symbol_ == symbol;
        });
        if (match == requested.end()) {
          throw std::runtime_error("price response carries an unrequested symbol");
        }
        QuoteSnapshot quote;
        quote.instrument_ = *match;
        quote.last_price_ = Decimal64::parse(broker_detail::json_string(row, "lastPrice"));
        quote.currency_ = Currency(broker_detail::json_string(row, "currency"));
        if (const auto stamp = row.if_contains("timestamp"); stamp && stamp->is_string()) {
          quote.exchange_time_ = parse_iso8601_timestamp(stamp->as_string().c_str());
        }
        quote.received_at_ = std::chrono::system_clock::now();
        quotes.push_back(std::move(quote));
      }
      return Result<std::vector<QuoteSnapshot>>(std::move(quotes));
    } catch (const std::exception& exception) {
      return Result<std::vector<QuoteSnapshot>>(market_error("invalid_price_response", exception));
    }
  }

  /** @brief Returns a protocol error naming the response that could not be read. */
  static BrokerError market_error(const char* code, const std::exception& cause) {
    BrokerError error;
    error.category_ = ErrorCategory::PROTOCOL;
    error.broker_code_ = code;
    error.message_ = cause.what();
    return error;
  }

  /** @brief Validates the instrument and requests its book. */
  void start_depth(InstrumentId instrument, DepthHandler completion) {
    if (!broker_detail::valid_symbol(instrument.symbol_)) {
      auto error = adapter::local_refusal("invalid_instrument", "order book request requires a symbol");
      deliver(std::move(completion), Result<DepthSnapshot>(std::move(error)));
      return;
    }

    ensure_token(TokenHandler(
      [self = shared_from_this(), instrument = std::move(instrument),
        completion = std::move(completion)](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->deliver(std::move(completion), Result<DepthSnapshot>(std::move(*token_error)));
          return;
        }
        network::HttpRequest request;
        request.group_ = network::RateLimitGroup::MARKET_DATA;
        request.method_ = http::verb::get;
        request.target_ = "/api/v1/orderbook?symbol=" + broker_detail::query_encode(instrument.symbol_);
        request.headers_.emplace_back("Authorization", "Bearer " + self->token_.access_token_);
        self->send(
          std::move(request),
          [self, instrument = std::move(instrument),
            completion = std::move(completion)](Result<network::HttpResponse> result) mutable {
            self->deliver(std::move(completion), parse_depth(std::move(instrument), std::move(result)));
          }
        );
      }
    ));
  }

  /** @brief Normalizes one Toss order book, stamped with the instrument asked for. */
  static Result<DepthSnapshot> parse_depth(InstrumentId instrument, Result<network::HttpResponse> result) {
    if (!result) {
      return Result<DepthSnapshot>(std::move(result.error()));
    }
    BrokerError parse_error;
    auto document = broker_detail::parse_object(result.value(), parse_error);
    if (!document) {
      return Result<DepthSnapshot>(std::move(parse_error));
    }
    if (result.value().result_int() < 200 || result.value().result_int() >= 300) {
      return Result<DepthSnapshot>(toss_error(result.value(), *document));
    }
    try {
      return Result<DepthSnapshot>(detail::read_book(required_object(*document, "result"), std::move(instrument)));
    } catch (const std::exception& exception) {
      BrokerError error;
      error.category_ = ErrorCategory::PROTOCOL;
      error.broker_code_ = "invalid_orderbook_response";
      error.message_ = exception.what();
      return Result<DepthSnapshot>(std::move(error));
    }
  }

  void start_quote(InstrumentId instrument, QuoteHandler completion) {
    if (!trades_country(instrument.country_) || !broker_detail::valid_symbol(instrument.symbol_)) {
      auto error = adapter::local_refusal("invalid_instrument", "Toss quotes Korean and US symbols only");
      complete(std::move(completion), Result<QuoteSnapshot>(std::move(error)));
      return;
    }
    ensure_token(TokenHandler(
      [self = shared_from_this(), instrument = std::move(instrument),
        completion = std::move(completion)](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->complete(std::move(completion), Result<QuoteSnapshot>(std::move(*token_error)));
          return;
        }
        self->request_quote(std::move(instrument), std::move(completion));
      }
    ));
  }

  void start_accounts(AccountsHandler completion) {
    ensure_token(TokenHandler(
      [self = shared_from_this(), completion = std::move(completion)](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->complete_accounts(std::move(completion), Result<std::vector<TossAccount>>(std::move(*token_error)));
          return;
        }
        self->request_accounts(std::move(completion));
      }
    ));
  }

  void start_buying_power(Currency currency, std::int64_t account_sequence, BuyingPowerHandler completion) {
    auto invalid = validate_account_sequence(account_sequence);
    if (!invalid && !priced_currency(currency)) {
      invalid = adapter::local_refusal(
        "unsupported_currency", "Toss prices buying power in KRW and USD only, not " + currency.str()
      );
    }
    if (invalid) {
      complete_buying_power(std::move(completion), Result<BuyingPower>(std::move(*invalid)));
      return;
    }
    ensure_token(TokenHandler(
      [self = shared_from_this(), currency, account_sequence,
        completion = std::move(completion)](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->complete_buying_power(std::move(completion), Result<BuyingPower>(std::move(*token_error)));
          return;
        }
        self->request_buying_power(currency, account_sequence, std::move(completion));
      }
    ));
  }

  void request_buying_power(Currency currency, std::int64_t account_sequence, BuyingPowerHandler completion) {
    network::HttpRequest request;
    request.group_ = network::RateLimitGroup::ACCOUNT;
    request.method_ = http::verb::get;
    request.target_ = "/api/v1/buying-power?currency=" + currency.str();
    request.headers_ = {
      {"Authorization", "Bearer " + token_.access_token_},
      {"X-Tossinvest-Account", std::to_string(account_sequence)},
    };
    send(
      std::move(request),
      [self = shared_from_this(), completion = std::move(completion)](Result<network::HttpResponse> result) mutable {
        net::post(self->strand_, [self, completion = std::move(completion), result = std::move(result)]() mutable {
          self->complete_buying_power(std::move(completion), parse_buying_power(std::move(result)));
        });
      }
    );
  }

  void start_sellable_quantity(
    InstrumentId instrument, std::int64_t account_sequence, SellableQuantityHandler completion
  ) {
    if (auto invalid = validate_account_sequence(account_sequence)) {
      complete_sellable_quantity(std::move(completion), Result<Decimal64>(std::move(*invalid)));
      return;
    }
    if (!broker_detail::valid_symbol(instrument.symbol_)) {
      auto error = adapter::local_refusal("invalid_instrument", "sellable-quantity request requires a symbol");
      complete_sellable_quantity(std::move(completion), Result<Decimal64>(std::move(error)));
      return;
    }
    ensure_token(TokenHandler(
      [self = shared_from_this(), instrument = std::move(instrument), account_sequence,
        completion = std::move(completion)](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->complete_sellable_quantity(std::move(completion), Result<Decimal64>(std::move(*token_error)));
          return;
        }
        self->request_sellable_quantity(std::move(instrument), account_sequence, std::move(completion));
      }
    ));
  }

  void request_sellable_quantity(
    InstrumentId instrument, std::int64_t account_sequence, SellableQuantityHandler completion
  ) {
    network::HttpRequest request;
    request.group_ = network::RateLimitGroup::ACCOUNT;
    request.method_ = http::verb::get;
    request.target_ = "/api/v1/sellable-quantity?symbol=" + broker_detail::query_encode(instrument.symbol_);
    request.headers_ = {
      {"Authorization", "Bearer " + token_.access_token_},
      {"X-Tossinvest-Account", std::to_string(account_sequence)},
    };
    send(
      std::move(request),
      [self = shared_from_this(), completion = std::move(completion)](Result<network::HttpResponse> result) mutable {
        net::post(self->strand_, [self, completion = std::move(completion), result = std::move(result)]() mutable {
          self->complete_sellable_quantity(std::move(completion), parse_sellable_quantity(std::move(result)));
        });
      }
    );
  }

  void start_commissions(std::int64_t account_sequence, CommissionScheduleHandler completion) {
    if (auto invalid = validate_account_sequence(account_sequence)) {
      complete_commissions(std::move(completion), Result<CommissionSchedule>(std::move(*invalid)));
      return;
    }
    ensure_token(TokenHandler(
      [self = shared_from_this(), account_sequence,
        completion = std::move(completion)](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->complete_commissions(std::move(completion), Result<CommissionSchedule>(std::move(*token_error)));
          return;
        }
        self->request_commissions(account_sequence, std::move(completion));
      }
    ));
  }

  void request_commissions(std::int64_t account_sequence, CommissionScheduleHandler completion) {
    network::HttpRequest request;
    request.group_ = network::RateLimitGroup::ACCOUNT;
    request.method_ = http::verb::get;
    request.target_ = "/api/v1/commissions";
    request.headers_ = {
      {"Authorization", "Bearer " + token_.access_token_},
      {"X-Tossinvest-Account", std::to_string(account_sequence)},
    };
    send(
      std::move(request),
      [self = shared_from_this(), completion = std::move(completion)](Result<network::HttpResponse> result) mutable {
        net::post(self->strand_, [self, completion = std::move(completion), result = std::move(result)]() mutable {
          self->complete_commissions(std::move(completion), parse_commissions(std::move(result)));
        });
      }
    );
  }

  void start_holdings(std::int64_t account_sequence, HoldingsHandler completion) {
    if (auto invalid = validate_account_sequence(account_sequence)) {
      complete_holdings(std::move(completion), Result<HoldingsSnapshot>(std::move(*invalid)));
      return;
    }
    ensure_token(TokenHandler(
      [self = shared_from_this(), account_sequence,
        completion = std::move(completion)](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->complete_holdings(std::move(completion), Result<HoldingsSnapshot>(std::move(*token_error)));
          return;
        }
        self->request_holdings(account_sequence, std::move(completion));
      }
    ));
  }

  /** @brief Runs the handler with a valid token held, requesting one if needed (an error with a token store). */
  void ensure_token(TokenHandler handler) {
    if (store_managed_) {
      if (token_.valid()) {
        std::move(handler)(std::nullopt);
      } else {
        std::move(handler)(network::token_unusable_error());
      }
      return;
    }
    request_token(std::move(handler));
  }

  /** @brief Requests a token unless the held one is valid; concurrent callers wait for one request. */
  void request_token(TokenHandler handler) {
    if (token_.valid()) {
      std::move(handler)(std::nullopt);
      return;
    }
    token_waiters_.push_back(std::move(handler));
    if (refreshing_) {
      return;
    }
    refreshing_ = true;
    network::HttpRequest request;
    request.group_ = network::RateLimitGroup::AUTH;
    request.method_ = http::verb::post;
    request.target_ = "/oauth2/token";
    request.body_ = config_.to_form_urlencoded_body();
    request.headers_.emplace_back("content-type", "application/x-www-form-urlencoded");
    http_->async_request(std::move(request), [self = shared_from_this()](Result<network::HttpResponse> result) mutable {
      net::post(self->strand_, [self, result = std::move(result)]() mutable {
        self->finish_token(std::move(result));
      });
    });
  }

  void finish_token(Result<network::HttpResponse> result) {
    refreshing_ = false;
    std::optional<BrokerError> failure;
    if (!result) {
      failure = std::move(result.error());
    } else {
      BrokerError parse_error;
      auto document = broker_detail::parse_object(result.value(), parse_error);
      if (!document) {
        failure = std::move(parse_error);
      } else if (result.value().result_int() < 200 || result.value().result_int() >= 300) {
        failure = toss_error(result.value(), *document);
        failure->category_ = ErrorCategory::AUTHENTICATION;
      } else {
        try {
          token_.from_json(*document);
        } catch (const std::exception& exception) {
          BrokerError error;
          error.category_ = ErrorCategory::AUTHENTICATION;
          error.broker_code_ = "invalid_token_response";
          error.message_ = exception.what();
          failure = std::move(error);
        }
      }
    }
    if (failure) {
      // None of the waiters' own requests was sent.
      failure->reached_broker_ = false;
    }
    auto waiters = std::move(token_waiters_);
    token_waiters_.clear();
    for (auto& waiter : waiters) {
      if (failure) {
        std::move(waiter)(*failure);
      } else {
        std::move(waiter)(std::nullopt);
      }
    }
  }

  void request_quote(InstrumentId instrument, QuoteHandler completion) {
    network::HttpRequest request;
    request.group_ = network::RateLimitGroup::MARKET_DATA;
    request.method_ = http::verb::get;
    request.target_ = "/api/v1/prices?symbols=" + broker_detail::query_encode(instrument.symbol_);
    request.headers_.emplace_back("Authorization", "Bearer " + token_.access_token_);
    send(
      std::move(request),
      [self = shared_from_this(), instrument = std::move(instrument),
        completion = std::move(completion)](Result<network::HttpResponse> result) mutable {
        net::post(
          self->strand_,
          [self, instrument = std::move(instrument), completion = std::move(completion),
            result = std::move(result)]() mutable {
            self->complete(std::move(completion), parse_quote(std::move(instrument), std::move(result)));
          }
        );
      }
    );
  }

  void request_accounts(AccountsHandler completion) {
    network::HttpRequest request;
    request.group_ = network::RateLimitGroup::ACCOUNT;
    request.method_ = http::verb::get;
    request.target_ = "/api/v1/accounts";
    request.headers_.emplace_back("Authorization", "Bearer " + token_.access_token_);
    send(
      std::move(request),
      [self = shared_from_this(), completion = std::move(completion)](Result<network::HttpResponse> result) mutable {
        net::post(self->strand_, [self, completion = std::move(completion), result = std::move(result)]() mutable {
          self->complete_accounts(std::move(completion), parse_accounts(std::move(result)));
        });
      }
    );
  }

  void request_holdings(std::int64_t account_sequence, HoldingsHandler completion) {
    network::HttpRequest request;
    request.group_ = network::RateLimitGroup::ACCOUNT;
    request.method_ = http::verb::get;
    request.target_ = "/api/v1/holdings";
    request.headers_ = {
      {"Authorization", "Bearer " + token_.access_token_},
      {"X-Tossinvest-Account", std::to_string(account_sequence)},
    };
    send(
      std::move(request),
      [self = shared_from_this(), completion = std::move(completion)](Result<network::HttpResponse> result) mutable {
        net::post(self->strand_, [self, completion = std::move(completion), result = std::move(result)]() mutable {
          self->complete_holdings(std::move(completion), parse_holdings(std::move(result)));
        });
      }
    );
  }

  static Result<QuoteSnapshot> parse_quote(InstrumentId instrument, Result<network::HttpResponse> result) {
    if (!result) {
      return Result<QuoteSnapshot>(std::move(result.error()));
    }
    BrokerError parse_error;
    auto document = broker_detail::parse_object(result.value(), parse_error);
    if (!document) {
      return Result<QuoteSnapshot>(std::move(parse_error));
    }
    if (result.value().result_int() < 200 || result.value().result_int() >= 300) {
      auto error = toss_error(result.value(), *document);
      return Result<QuoteSnapshot>(std::move(error));
    }
    try {
      const auto payload = document->if_contains("result");
      if (!payload || !payload->is_array() || payload->as_array().empty() || !payload->as_array().front().is_object()) {
        throw std::runtime_error("missing non-empty result array");
      }
      const auto& output = payload->as_array().front().as_object();
      if (broker_detail::json_string(output, "symbol") != instrument.symbol_) {
        throw std::runtime_error("quote response symbol does not match request");
      }
      QuoteSnapshot quote;
      quote.instrument_ = std::move(instrument);
      quote.last_price_ = Decimal64::parse(broker_detail::json_string(output, "lastPrice"));
      quote.currency_ = Currency(broker_detail::json_string(output, "currency"));
      if (const auto timestamp = output.if_contains("timestamp"); timestamp && timestamp->is_string()) {
        quote.exchange_time_ = parse_iso8601_timestamp(timestamp->as_string().c_str());
        if (!quote.exchange_time_) {
          throw std::runtime_error("invalid timestamp");
        }
      }
      quote.received_at_ = std::chrono::system_clock::now();
      return Result<QuoteSnapshot>(std::move(quote));
    } catch (const std::exception& exception) {
      BrokerError error;
      error.category_ = ErrorCategory::PROTOCOL;
      error.broker_code_ = "invalid_quote_response";
      error.message_ = exception.what();
      return Result<QuoteSnapshot>(std::move(error));
    }
  }

  static Result<std::vector<TossAccount>> parse_accounts(Result<network::HttpResponse> result) {
    if (!result) {
      return Result<std::vector<TossAccount>>(std::move(result.error()));
    }
    BrokerError parse_error;
    auto document = broker_detail::parse_object(result.value(), parse_error);
    if (!document) {
      return Result<std::vector<TossAccount>>(std::move(parse_error));
    }
    if (result.value().result_int() < 200 || result.value().result_int() >= 300) {
      auto error = toss_error(result.value(), *document);
      return Result<std::vector<TossAccount>>(std::move(error));
    }
    try {
      const auto payload = document->if_contains("result");
      if (!payload || !payload->is_array()) {
        throw std::runtime_error("missing array field: result");
      }
      std::vector<TossAccount> accounts;
      accounts.reserve(payload->as_array().size());
      for (const auto& value : payload->as_array()) {
        if (!value.is_object()) {
          throw std::runtime_error("account item is not an object");
        }
        const auto& account = value.as_object();
        const auto sequence = broker_detail::json_int64(account, "accountSeq");
        if (sequence <= 0) {
          throw std::runtime_error("accountSeq must be positive");
        }
        accounts.push_back(
          TossAccount{
            broker_detail::json_string(account, "accountNo"),
            sequence,
            broker_detail::json_string(account, "accountType"),
          }
        );
      }
      return Result<std::vector<TossAccount>>(std::move(accounts));
    } catch (const std::exception& exception) {
      BrokerError error;
      error.category_ = ErrorCategory::PROTOCOL;
      error.broker_code_ = "invalid_accounts_response";
      error.message_ = exception.what();
      return Result<std::vector<TossAccount>>(std::move(error));
    }
  }

  /** @brief Returns whether Toss prices buying power in `currency`. */
  static bool priced_currency(const Currency& currency) {
    return currency == Currency::krw() || currency == Currency::usd();
  }

  /** @brief Normalizes one buying-power reading, in the currency the response states. */
  static Result<BuyingPower> parse_buying_power(Result<network::HttpResponse> result) {
    auto payload = account_payload(result);
    if (!payload) {
      return Result<BuyingPower>(std::move(payload.error()));
    }
    try {
      if (!payload.value().is_object()) {
        throw std::runtime_error("buying power result is not an object");
      }
      const auto& output = payload.value().as_object();
      BuyingPower power;
      power.cash_ = Money{
        Decimal64::parse(broker_detail::json_string(output, "cashBuyingPower")),
        Currency(broker_detail::json_string(output, "currency")),
      };
      // Toss states no timestamp for this figure.
      power.received_at_ = std::chrono::system_clock::now();
      return Result<BuyingPower>(std::move(power));
    } catch (const std::exception& exception) {
      return Result<BuyingPower>(account_error("invalid_buying_power_response", exception));
    }
  }

  /** @brief Normalizes one instrument's sellable quantity, which Toss may report fractionally. */
  static Result<Decimal64> parse_sellable_quantity(Result<network::HttpResponse> result) {
    auto payload = account_payload(result);
    if (!payload) {
      return Result<Decimal64>(std::move(payload.error()));
    }
    try {
      if (!payload.value().is_object()) {
        throw std::runtime_error("sellable quantity result is not an object");
      }
      const auto& output = payload.value().as_object();
      return Result<Decimal64>(Decimal64::parse(broker_detail::json_string(output, "sellableQuantity")));
    } catch (const std::exception& exception) {
      return Result<Decimal64>(account_error("invalid_sellable_quantity_response", exception));
    }
  }

  /**
   * @brief Normalizes the account's commission schedule.
   *
   * An unfamiliar market keeps its code in `other_`; a row whose market cannot be stored is counted in `dropped_`.
   */
  static Result<CommissionSchedule> parse_commissions(Result<network::HttpResponse> result) {
    auto payload = account_payload(result);
    if (!payload) {
      return Result<CommissionSchedule>(std::move(payload.error()));
    }
    try {
      if (!payload.value().is_array()) {
        throw std::runtime_error("commission result is not an array");
      }
      CommissionSchedule schedule;
      schedule.rates_.reserve(payload.value().as_array().size());
      for (const auto& value : payload.value().as_array()) {
        if (!value.is_object()) {
          throw std::runtime_error("commission item is not an object");
        }
        const auto& row = value.as_object();
        const auto market = broker_detail::json_string(row, "marketCountry");
        CommissionRate rate;
        if (market == "KR") {
          rate.country_ = Country::KR;
        } else if (market == "US") {
          rate.country_ = Country::US;
        } else if (const auto preserved = market.empty() ? std::nullopt : Code<16>::try_make(market)) {
          // An empty code would store as a normalized market, and so as a Korean rate.
          rate.other_ = *preserved;
        } else {
          ++schedule.dropped_;
          continue;
        }
        rate.rate_ = Decimal64::parse(broker_detail::json_string(row, "commissionRate"));
        // `venue_` and `institution_rate_` stay empty: Toss names no venue and no institution charge.
        const auto from = calendar_bound(row, "startDate");
        const auto until = calendar_bound(row, "endDate");
        rate.from_ = from.date_;
        rate.until_ = until.date_;
        rate.from_unreadable_ = from.unreadable_;
        rate.until_unreadable_ = until.unreadable_;
        if (rate.from_unreadable_ || rate.until_unreadable_) {
          ++schedule.unreadable_bounds_;
        }
        schedule.rates_.push_back(std::move(rate));
      }
      schedule.received_at_ = std::chrono::system_clock::now();
      schedule.origin_ = CommissionOrigin::BROKER_PUBLISHED;
      schedule.tariff_ = "tossinvest published commission schedule";
      return Result<CommissionSchedule>(std::move(schedule));
    } catch (const std::exception& exception) {
      return Result<CommissionSchedule>(account_error("invalid_commission_response", exception));
    }
  }

  /** @brief Returns the `result` field of an account response, or the error that stopped it. */
  static Result<json::value> account_payload(Result<network::HttpResponse>& result) {
    if (!result) {
      return Result<json::value>(std::move(result.error()));
    }
    BrokerError parse_error;
    auto document = broker_detail::parse_object(result.value(), parse_error);
    if (!document) {
      return Result<json::value>(std::move(parse_error));
    }
    if (result.value().result_int() < 200 || result.value().result_int() >= 300) {
      return Result<json::value>(toss_error(result.value(), *document));
    }
    const auto payload = document->if_contains("result");
    if (!payload) {
      BrokerError error;
      error.category_ = ErrorCategory::PROTOCOL;
      error.broker_code_ = "missing_result";
      error.message_ = "response carries no result field";
      return Result<json::value>(std::move(error));
    }
    return Result<json::value>(std::move(*payload));
  }

  /** @brief Builds the protocol error an account-capacity parse failure reports. */
  static BrokerError account_error(std::string code, const std::exception& exception) {
    BrokerError error;
    error.category_ = ErrorCategory::PROTOCOL;
    error.broker_code_ = std::move(code);
    error.message_ = exception.what();
    return error;
  }

  static Result<HoldingsSnapshot> parse_holdings(Result<network::HttpResponse> result) {
    if (!result) {
      return Result<HoldingsSnapshot>(std::move(result.error()));
    }
    BrokerError parse_error;
    auto document = broker_detail::parse_object(result.value(), parse_error);
    if (!document) {
      return Result<HoldingsSnapshot>(std::move(parse_error));
    }
    if (result.value().result_int() < 200 || result.value().result_int() >= 300) {
      auto error = toss_error(result.value(), *document);
      return Result<HoldingsSnapshot>(std::move(error));
    }
    try {
      const auto payload = document->if_contains("result");
      if (!payload || !payload->is_object()) {
        throw std::runtime_error("missing object field: result");
      }
      const auto& output = payload->as_object();
      const auto items = output.if_contains("items");
      if (!items || !items->is_array()) {
        throw std::runtime_error("missing array field: items");
      }

      HoldingsSnapshot snapshot;
      snapshot.positions_.reserve(items->as_array().size());
      for (const auto& value : items->as_array()) {
        if (!value.is_object()) {
          throw std::runtime_error("holdings item is not an object");
        }
        snapshot.positions_.push_back(parse_position(value.as_object()));
      }
      append_totals(output, snapshot.totals_);
      snapshot.received_at_ = std::chrono::system_clock::now();
      // Unestablished: a Toss holdings row carries no sellable quantity.
      snapshot.sellable_basis_ = SellableBasis{};
      return Result<HoldingsSnapshot>(std::move(snapshot));
    } catch (const std::exception& exception) {
      BrokerError error;
      error.category_ = ErrorCategory::PROTOCOL;
      error.broker_code_ = "invalid_holdings_response";
      error.message_ = exception.what();
      return Result<HoldingsSnapshot>(std::move(error));
    }
  }

  /** @brief Returns the venue that identifies an instrument at Toss, which publishes none per order. */
  static Venue instrument_venue(Country country) {
    switch (country) {
      case Country::KR:
        return Venue::COMBINED;
      case Country::US:
        return Venue::UNSPECIFIED;
    }
    return Venue::UNSPECIFIED;
  }

  /** @brief Whether Toss trades `country`'s listings through this client. */
  static constexpr bool trades_country(Country country) noexcept {
    switch (country) {
      case Country::KR:
      case Country::US:
        return true;
    }
    return false;
  }

  /** @brief The path segment Toss names a market by (`/api/v1/market-calendar/{KR,US}`). */
  static constexpr std::string_view market_code(Country country) noexcept {
    switch (country) {
      case Country::KR:
        return "KR";
      case Country::US:
        return "US";
    }
    return "";
  }

  /** @brief The session a calendar day's hours are read from: KR's integrated session, US's regular one. */
  static constexpr std::string_view calendar_hours_field(Country country) noexcept {
    switch (country) {
      case Country::KR:
        return "integrated";
      case Country::US:
        return "regularMarket";
    }
    return "";
  }

  /** @brief Whether Toss takes a limit price in `country` only as a whole number of its currency's units (won). */
  static constexpr bool prices_in_whole_units(Country country) noexcept {
    switch (country) {
      case Country::KR:
        return true;
      case Country::US:
        return false;
    }
    return true;
  }

  static HoldingPosition parse_position(const json::object& output) {
    const auto market_country = broker_detail::json_string(output, "marketCountry");
    const auto currency = Currency(broker_detail::json_string(output, "currency"));
    Country country;
    Venue venue = Venue::UNSPECIFIED;
    if (market_country == "KR") {
      country = Country::KR;
      venue = instrument_venue(Country::KR);
      if (!(currency == Currency::krw())) {
        throw std::runtime_error("KR holding currency is not KRW");
      }
    } else if (market_country == "US") {
      country = Country::US;
      if (!(currency == Currency::usd())) {
        throw std::runtime_error("US holding currency is not USD");
      }
    } else {
      throw std::runtime_error("unsupported marketCountry: " + market_country);
    }

    const auto& market_value = required_object(output, "marketValue");
    const auto& profit_loss = required_object(output, "profitLoss");
    HoldingPosition position;
    position.instrument_ = InstrumentId{country, venue, broker_detail::json_string(output, "symbol")};
    position.name_ = broker_detail::json_string(output, "name");
    position.quantity_ = Decimal64::parse(broker_detail::json_string(output, "quantity"));
    position.average_purchase_price_ = Decimal64::parse(broker_detail::json_string(output, "averagePurchasePrice"));
    position.last_price_ = Decimal64::parse(broker_detail::json_string(output, "lastPrice"));
    position.purchase_value_ =
      Money{Decimal64::parse(broker_detail::json_string(market_value, "purchaseAmount")), currency};
    position.market_value_ = Money{Decimal64::parse(broker_detail::json_string(market_value, "amount")), currency};
    position.unrealized_profit_loss_ =
      Money{Decimal64::parse(broker_detail::json_string(profit_loss, "amount")), currency};
    position.unrealized_return_ = Decimal64::parse(broker_detail::json_string(profit_loss, "rate"));
    return position;
  }

  static const json::object& required_object(const json::object& parent, std::string_view key) {
    const auto value = parent.if_contains(key);
    if (!value || !value->is_object()) {
      throw std::runtime_error("missing object field: " + std::string(key));
    }
    return value->as_object();
  }

  static std::optional<Decimal64> optional_decimal(const json::object& object, std::string_view key) {
    const auto value = object.if_contains(key);
    if (!value) {
      throw std::runtime_error("missing decimal field: " + std::string(key));
    }
    if (value->is_null()) {
      return std::nullopt;
    }
    if (!value->is_string()) {
      throw std::runtime_error("invalid decimal field: " + std::string(key));
    }
    return Decimal64::parse(value->as_string().c_str());
  }

  static void append_totals(const json::object& output, std::vector<HoldingsTotals>& totals) {
    const auto& purchase = required_object(output, "totalPurchaseAmount");
    const auto& market = required_object(required_object(output, "marketValue"), "amount");
    const auto& profit_loss = required_object(required_object(output, "profitLoss"), "amount");
    totals.push_back(
      HoldingsTotals{
        Currency::krw(),
        Decimal64::parse(broker_detail::json_string(purchase, "krw")),
        Decimal64::parse(broker_detail::json_string(market, "krw")),
        Decimal64::parse(broker_detail::json_string(profit_loss, "krw")),
      }
    );

    const auto usd_purchase = optional_decimal(purchase, "usd");
    const auto usd_market = optional_decimal(market, "usd");
    const auto usd_profit_loss = optional_decimal(profit_loss, "usd");
    const bool any_usd = usd_purchase || usd_market || usd_profit_loss;
    const bool all_usd = usd_purchase && usd_market && usd_profit_loss;
    if (any_usd != all_usd) {
      throw std::runtime_error("USD overview fields have inconsistent nullability");
    }
    if (all_usd) {
      totals.push_back(
        HoldingsTotals{
          Currency::usd(),
          *usd_purchase,
          *usd_market,
          *usd_profit_loss,
        }
      );
    }
  }

  static BrokerError toss_error(const network::HttpResponse& response, const json::object& document) {
    const int status = response.result_int();
    BrokerError result;
    result.http_status_ = status;
    result.category_ = status == 429 ? ErrorCategory::RATE_LIMIT : ErrorCategory::PROTOCOL;
    if (result.category_ == ErrorCategory::RATE_LIMIT) {
      result.retry_after_ = retry_after(response);
      result.rate_limit_ = reported_rate_limit(response);
    }
    const auto error = document.if_contains("error");
    if (!error || !error->is_object()) {
      result.message_ = "Toss response has no error object";
      return result;
    }
    const auto& object = error->as_object();
    // Copied whole, an embedded NUL included, so a code is compared as Toss sent it.
    if (const auto value = object.if_contains("code"); value && value->is_string()) {
      result.broker_code_ = std::string(value->as_string());
    }
    if (const auto value = object.if_contains("requestId"); value && value->is_string()) {
      result.request_id_ = std::string(value->as_string());
    }
    if (const auto value = object.if_contains("message"); value && value->is_string()) {
      result.message_ = std::string(value->as_string());
    }
    return result;
  }

  /** @brief Returns an error when the account sequence cannot address a Toss account. */
  static std::optional<BrokerError> validate_account_sequence(std::int64_t account_sequence) {
    if (account_sequence > 0) {
      return std::nullopt;
    }
    return adapter::local_refusal("invalid_account", "Toss account sequence must be positive");
  }

  /** @brief Returns an error when an order identifier is empty. */
  static std::optional<BrokerError> validate_order_id(std::string_view order_id) {
    if (!order_id.empty()) {
      return std::nullopt;
    }
    return adapter::local_refusal("invalid_order_reference", "Toss order identifier must not be empty");
  }

  /** @brief Refuses a client order identifier Toss does not take: 1 to 36 letters, digits, `-` or `_`. */
  static std::optional<BrokerError> validate_client_order_id(std::string_view client_order_id) {
    bool valid = !client_order_id.empty() && client_order_id.size() <= 36;
    for (const char ch : client_order_id) {
      const bool allowed =
        (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_';
      valid = valid && allowed;
    }
    if (valid) {
      return std::nullopt;
    }
    return adapter::local_refusal(
      "invalid_client_order_id",
      "Toss client order id must be 1-36 characters of letters, digits, hyphen, or underscore"
    );
  }

  /** @brief Refuses a quantity that is not above zero with no decimal places, or at most six if `fraction_allowed`. */
  static std::optional<BrokerError> validate_quantity(const Decimal64& quantity, bool fraction_allowed = false) {
    const auto max_scale = fraction_allowed ? 6 : 0;
    if (quantity.coefficient() > 0 && quantity.scale() <= max_scale) {
      return std::nullopt;
    }
    return adapter::local_refusal(
      "invalid_quantity",
      "Toss order quantity must be a positive whole number of shares; Toss accepts a fraction, "
      "to six decimal places, only on a US market sell"
    );
  }

  /** @brief Returns an error when a price does not match its order type. */
  static std::optional<BrokerError> validate_price(OrderType type, const std::optional<Decimal64>& price) {
    if (type == OrderType::LIMIT) {
      if (!price) {
        return adapter::local_refusal("invalid_price", "Toss limit order requires a price");
      }
      if (price->coefficient() <= 0) {
        return adapter::local_refusal("invalid_price", "Toss limit order price must be positive");
      }
      return std::nullopt;
    }
    if (type == OrderType::MARKET) {
      if (price) {
        return adapter::local_refusal("invalid_price", "Toss market order must not carry a price");
      }
      return std::nullopt;
    }
    // Not reached by the callers, which judge the basis first; `nullopt` would let the order through.
    return adapter::local_refusal("unsupported_order", "Toss orders currently support limit and market orders only");
  }

  /**
   * @brief Returns an error when Toss cannot express this order shape.
   *
   * Toss takes day-valid limit and market orders; the closing auction is US limit only, the opening auction KR only.
   */
  static std::optional<BrokerError> validate_order_shape(
    OrderType type, TimeInForce time_in_force, OrderSession session, Country country
  ) {
    if (type != OrderType::LIMIT && type != OrderType::MARKET) {
      return adapter::local_refusal("unsupported_order_type", "Toss accepts a limit or market order only");
    }
    if (time_in_force != TimeInForce::DAY) {
      return adapter::local_refusal(
        "unsupported_time_in_force",
        "Toss orders are day-valid; it publishes no immediate-or-cancel or "
        "fill-or-kill condition"
      );
    }

    switch (session) {
      case OrderSession::REGULAR:
        return std::nullopt;
      case OrderSession::CLOSING_AUCTION:
        if (country == Country::US && type == OrderType::LIMIT) {
          return std::nullopt;
        }
        return adapter::local_refusal(
          "unsupported_session", "Toss accepts a closing-auction order only for a US limit order"
        );
      case OrderSession::OPENING_AUCTION:
        if (country == Country::KR) {
          return std::nullopt;
        }
        return adapter::local_refusal(
          "unsupported_session", "Toss accepts an opening-auction order only for a Korean order"
        );
      default:
        return adapter::local_refusal("unsupported_session", "Toss publishes no order code for this trading session");
    }
  }

  /** @brief Returns an error when the order cannot be represented as a Toss order. */
  static std::optional<BrokerError> validate_order(const OrderRequest& order) {
    if (
      order.order_amount_ &&
      (order.instrument_.country_ != Country::US || order.type_ != OrderType::MARKET || order.side_ != OrderSide::BUY ||
        order.quantity_.coefficient() != 0 || order.order_amount_->coefficient() <= 0)
    ) {
      return adapter::local_refusal(
        "invalid_order_amount", "Toss takes an amount only for a US market buy, positive and with no quantity"
      );
    }
    if (!trades_country(order.instrument_.country_)) {
      return adapter::local_refusal("unsupported_market", "Toss trades Korean and US listings only");
    }
    if (!broker_detail::valid_symbol(order.instrument_.symbol_)) {
      return adapter::local_refusal("invalid_instrument", "Toss order symbol contains unsupported characters");
    }
    // Any other identity would not match the order's own holding, and its resting quantity would read as zero.
    if (order.instrument_.venue_ != instrument_venue(order.instrument_.country_)) {
      return adapter::local_refusal(
        "invalid_instrument",
        "Toss identifies an instrument by the venue its own listings report; it offers no venue "
        "choice, so an order may not name one"
      );
    }
    if (order.venue_ != Venue::UNSPECIFIED) {
      return adapter::local_refusal(
        "venue_unavailable", "Toss publishes no venue choice on an order; leave OrderRequest::venue_ unspecified"
      );
    }
    if (order.client_order_id_) {
      if (auto error = validate_client_order_id(*order.client_order_id_)) {
        return error;
      }
    }
    if (order.trigger_price_) {
      return adapter::local_refusal(
        "unsupported_trigger_price", "this Toss client does not place conditional orders, so it takes no trigger price"
      );
    }
    // Before the price: whether one is required depends on the basis.
    if (
      auto error = validate_order_shape(order.type_, order.time_in_force_, order.session_, order.instrument_.country_)
    ) {
      return error;
    }
    // Not reached while the shape check above refuses every session without a code.
    if (session_code(order.session_)[0] == '\0') {
      return adapter::local_refusal("unsupported_session", "Toss publishes no order code for this trading session");
    }
    // Toss's one fractional quantity (`createOrder`, `fractionalQuantityUsSellOnly`).
    const bool fraction_allowed =
      order.instrument_.country_ == Country::US && order.type_ == OrderType::MARKET && order.side_ == OrderSide::SELL;
    if (auto error = order.order_amount_ ? std::nullopt : validate_quantity(order.quantity_, fraction_allowed)) {
      return error;
    }
    if (auto error = validate_price(order.type_, order.price_)) {
      return error;
    }
    if (prices_in_whole_units(order.instrument_.country_) && order.price_ && order.price_->scale() != 0) {
      return adapter::local_refusal("invalid_price", "Toss Korean limit order price must be a whole number of won");
    }
    return std::nullopt;
  }

  /** @brief Returns Toss's `orderType` code; callers validate the basis first. */
  static const char* order_type_code(OrderType type) {
    switch (type) {
      case OrderType::MARKET:
        return "MARKET";
      case OrderType::LIMIT:
        return "LIMIT";
      default:
        break;
    }
    throw std::logic_error("Toss order body built from an unvalidated price basis");
  }

  /** @brief Returns an error when Toss cannot express an amendment's price basis. */
  static std::optional<BrokerError> validate_amendment_shape(OrderType type) {
    if (type == OrderType::LIMIT || type == OrderType::MARKET) {
      return std::nullopt;
    }
    return adapter::local_refusal("unsupported_order_type", "Toss modifies an order to a limit or market basis only");
  }

  /** @brief Returns the `timeInForce` value Toss names a session by, or `""` for a session it takes no order in. */
  static const char* session_code(OrderSession session) {
    switch (session) {
      case OrderSession::REGULAR:
        return "DAY";
      case OrderSession::CLOSING_AUCTION:
        return "CLS";
      case OrderSession::OPENING_AUCTION:
        return "OPG";
      case OrderSession::UNKNOWN:
      case OrderSession::PRE_MARKET:
      case OrderSession::AFTER_HOURS:
      case OrderSession::AFTER_HOURS_AUCTION:
      case OrderSession::AFTER_MARKET:
      case OrderSession::GTP:
        return "";
    }
    return "";
  }

  /** @brief Returns a listed order's condition from its session: day-valid, or unknown if the session is. */
  static TimeInForce read_time_in_force(OrderSession session) {
    switch (session) {
      case OrderSession::UNKNOWN:
        return TimeInForce::UNKNOWN;
      case OrderSession::REGULAR:
      case OrderSession::OPENING_AUCTION:
      case OrderSession::CLOSING_AUCTION:
      case OrderSession::PRE_MARKET:
      case OrderSession::AFTER_HOURS:
      case OrderSession::AFTER_HOURS_AUCTION:
      case OrderSession::AFTER_MARKET:
      case OrderSession::GTP:
        return TimeInForce::DAY;
    }
    return TimeInForce::UNKNOWN;
  }

  /** @brief Builds the authenticated Toss order-placement POST request. */
  static network::HttpRequest make_place_order_request(
    std::int64_t account_sequence, std::string_view access_token, const OrderRequest& order
  ) {
    json::object body{
      {"symbol", order.instrument_.symbol_},
      {"side", order.side_ == OrderSide::SELL ? "SELL" : "BUY"},
      {"orderType", order_type_code(order.type_)},
      {"timeInForce", session_code(order.session_)},
      {"quantity", order.quantity_.str()},
    };
    if (order.order_amount_) {
      // Toss's amount order has neither field.
      body.erase("timeInForce");
      body.erase("quantity");
      body.emplace("orderAmount", order.order_amount_->str());
    }
    if (order.client_order_id_) {
      body.emplace("clientOrderId", *order.client_order_id_);
    }
    if (order.price_) {
      body.emplace("price", order.price_->str());
    }
    if (order.confirm_high_value_) {
      body.emplace("confirmHighValueOrder", true);
    }

    network::HttpRequest request;
    request.group_ = network::RateLimitGroup::TRADING;
    request.method_ = http::verb::post;
    request.target_ = "/api/v1/orders";
    request.body_ = json::serialize(body);
    request.headers_ = {
      {"Authorization", "Bearer " + std::string(access_token)},
      {"X-Tossinvest-Account", std::to_string(account_sequence)},
      {"Content-Type", "application/json"},
    };
    return request;
  }

  /** @brief Builds the authenticated Toss order-modification POST request. */
  static network::HttpRequest make_replace_order_request(
    std::int64_t account_sequence, std::string_view access_token, const TossAmendment& amendment
  ) {
    json::object body{{"orderType", order_type_code(amendment.type_)}};
    if (amendment.quantity_) {
      body.emplace("quantity", amendment.quantity_->str());
    }
    if (amendment.price_) {
      body.emplace("price", amendment.price_->str());
    }
    if (amendment.confirm_high_value_) {
      body.emplace("confirmHighValueOrder", true);
    }

    network::HttpRequest request;
    request.group_ = network::RateLimitGroup::TRADING;
    request.method_ = http::verb::post;
    request.target_ = "/api/v1/orders/" + broker_detail::query_encode(amendment.order_id_) + "/modify";
    request.body_ = json::serialize(body);
    request.headers_ = {
      {"Authorization", "Bearer " + std::string(access_token)},
      {"X-Tossinvest-Account", std::to_string(account_sequence)},
      {"Content-Type", "application/json"},
    };
    return request;
  }

  /** @brief Builds the authenticated Toss order-cancellation POST request. */
  static network::HttpRequest make_cancel_order_request(
    std::int64_t account_sequence, std::string_view access_token, std::string_view order_id
  ) {
    network::HttpRequest request;
    request.group_ = network::RateLimitGroup::TRADING;
    request.method_ = http::verb::post;
    request.target_ = "/api/v1/orders/" + broker_detail::query_encode(order_id) + "/cancel";
    request.body_ = "{}";
    request.headers_ = {
      {"Authorization", "Bearer " + std::string(access_token)},
      {"X-Tossinvest-Account", std::to_string(account_sequence)},
      {"Content-Type", "application/json"},
    };
    return request;
  }

  /** @brief Builds a Toss order-list request from the supplied filters. */
  static network::HttpRequest make_orders_request(std::string_view access_token, const TossOrderQuery& query) {
    bool open = false;
    switch (query.scope_) {
      case TossOrderScope::OPEN:
        open = true;
        break;
      case TossOrderScope::CLOSED:
        break;
    }
    std::string target = "/api/v1/orders?status=";
    target += open ? "OPEN" : "CLOSED";
    if (query.symbol_) {
      target += "&symbol=" + broker_detail::query_encode(*query.symbol_);
    }
    if (query.from_) {
      target += "&from=" + iso_date(*query.from_);
    }
    if (query.to_) {
      target += "&to=" + iso_date(*query.to_);
    }
    // Toss ignores paging on an OPEN listing.
    if (!open) {
      if (query.cursor_) {
        target += "&cursor=" + broker_detail::query_encode(*query.cursor_);
      }
      if (query.limit_) {
        target += "&limit=" + std::to_string(*query.limit_);
      }
    }

    network::HttpRequest request;
    request.group_ = network::RateLimitGroup::ACCOUNT;
    request.method_ = http::verb::get;
    request.target_ = std::move(target);
    request.headers_ = {
      {"Authorization", "Bearer " + std::string(access_token)},
      {"X-Tossinvest-Account", std::to_string(query.account_sequence_)},
    };
    return request;
  }

  /** @brief Builds a Toss request for one order by broker identifier. */
  static network::HttpRequest make_order_request(
    std::int64_t account_sequence, std::string_view access_token, std::string_view order_id
  ) {
    network::HttpRequest request;
    request.group_ = network::RateLimitGroup::ACCOUNT;
    request.method_ = http::verb::get;
    request.target_ = "/api/v1/orders/" + broker_detail::query_encode(order_id);
    request.headers_ = {
      {"Authorization", "Bearer " + std::string(access_token)},
      {"X-Tossinvest-Account", std::to_string(account_sequence)},
    };
    return request;
  }

  /** @brief Validates and starts one Toss order submission. */
  void start_place_order(std::int64_t account_sequence, OrderRequest order, OrderAckHandler completion) {
    auto invalid = validate_account_sequence(account_sequence);
    if (!invalid) {
      invalid = validate_order(order);
    }
    if (invalid) {
      complete_order_ack(std::move(completion), Result<OrderAck>(std::move(*invalid)));
      return;
    }

    ensure_token(TokenHandler(
      [self = shared_from_this(), account_sequence, order = std::move(order),
        completion = std::move(completion)](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->complete_order_ack(std::move(completion), Result<OrderAck>(std::move(*token_error)));
          return;
        }
        auto request = make_place_order_request(account_sequence, self->token_.access_token_, order);
        self->request_order_ack(std::move(request), OrderOperation::PLACE, std::move(completion));
      }
    ));
  }

  /** @brief Validates and starts one Toss order modification. */
  void start_replace_order(std::int64_t account_sequence, TossAmendment amendment, OrderAckHandler completion) {
    auto invalid = validate_account_sequence(account_sequence);
    if (!invalid) {
      invalid = validate_order_id(amendment.order_id_);
    }
    if (!invalid && amendment.quantity_) {
      invalid = validate_quantity(*amendment.quantity_);
    }
    if (!invalid) {
      invalid = validate_amendment_shape(amendment.type_);
    }
    if (!invalid) {
      invalid = validate_price(amendment.type_, amendment.price_);
    }
    if (invalid) {
      complete_order_ack(std::move(completion), Result<OrderAck>(std::move(*invalid)));
      return;
    }

    ensure_token(TokenHandler(
      [self = shared_from_this(), account_sequence, amendment = std::move(amendment),
        completion = std::move(completion)](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->complete_order_ack(std::move(completion), Result<OrderAck>(std::move(*token_error)));
          return;
        }
        auto request = make_replace_order_request(account_sequence, self->token_.access_token_, amendment);
        self->request_order_ack(std::move(request), OrderOperation::REPLACE, std::move(completion));
      }
    ));
  }

  /** @brief Validates and starts one Toss order cancellation. */
  void start_cancel_order(std::int64_t account_sequence, std::string order_id, OrderAckHandler completion) {
    auto invalid = validate_account_sequence(account_sequence);
    if (!invalid) {
      invalid = validate_order_id(order_id);
    }
    if (invalid) {
      complete_order_ack(std::move(completion), Result<OrderAck>(std::move(*invalid)));
      return;
    }

    ensure_token(TokenHandler(
      [self = shared_from_this(), account_sequence, order_id = std::move(order_id),
        completion = std::move(completion)](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->complete_order_ack(std::move(completion), Result<OrderAck>(std::move(*token_error)));
          return;
        }
        auto request = make_cancel_order_request(account_sequence, self->token_.access_token_, order_id);
        self->request_order_ack(std::move(request), OrderOperation::CANCEL, std::move(completion));
      }
    ));
  }

  /** @brief Sends an order-writing request and dispatches its parsed acknowledgement. */
  void request_order_ack(network::HttpRequest request, OrderOperation operation, OrderAckHandler completion) {
    send(
      std::move(request),
      [self = shared_from_this(), operation,
        completion = std::move(completion)](Result<network::HttpResponse> result) mutable {
        net::post(
          self->strand_, [self, operation, completion = std::move(completion), result = std::move(result)]() mutable {
            self->complete_order_ack(std::move(completion), parse_order_ack(std::move(result), operation));
          }
        );
      }
    );
  }

  /** @brief Validates and starts one filtered Toss order listing. */
  void start_orders(TossOrderQuery query, OrderPageHandler completion) {
    if (auto invalid = validate_account_sequence(query.account_sequence_)) {
      complete_order_page(std::move(completion), Result<OrderPage>(std::move(*invalid)));
      return;
    }
    if (query.symbol_ && !broker_detail::valid_symbol(*query.symbol_)) {
      auto error =
        adapter::local_refusal("invalid_instrument", "Toss order filter symbol contains unsupported characters");
      complete_order_page(std::move(completion), Result<OrderPage>(std::move(error)));
      return;
    }
    if (query.limit_ && (*query.limit_ < 1 || *query.limit_ > 100)) {
      auto error = adapter::local_refusal("invalid_limit", "Toss order listing accepts a page size between 1 and 100");
      complete_order_page(std::move(completion), Result<OrderPage>(std::move(error)));
      return;
    }
    if (
      (query.from_ && !is_valid_date(*query.from_)) || (query.to_ && !is_valid_date(*query.to_)) ||
      (query.from_ && query.to_ && *query.to_ < *query.from_)
    ) {
      auto error =
        adapter::local_refusal("invalid_date_range", "Toss order listing requires valid inclusive calendar bounds");
      complete_order_page(std::move(completion), Result<OrderPage>(std::move(error)));
      return;
    }

    ensure_token(TokenHandler(
      [self = shared_from_this(), query = std::move(query),
        completion = std::move(completion)](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->complete_order_page(std::move(completion), Result<OrderPage>(std::move(*token_error)));
          return;
        }
        auto request = make_orders_request(self->token_.access_token_, query);
        self->send(
          std::move(request), [self, completion = std::move(completion)](Result<network::HttpResponse> result) mutable {
            net::post(self->strand_, [self, completion = std::move(completion), result = std::move(result)]() mutable {
              self->complete_order_page(std::move(completion), parse_orders(std::move(result)));
            });
          }
        );
      }
    ));
  }

  /** @brief Validates and starts an inquiry for one Toss order. */
  void start_order(std::int64_t account_sequence, std::string order_id, OrderHandler completion) {
    auto invalid = validate_account_sequence(account_sequence);
    if (!invalid) {
      invalid = validate_order_id(order_id);
    }
    if (invalid) {
      complete_order(std::move(completion), Result<OrderSnapshot>(std::move(*invalid)));
      return;
    }

    ensure_token(TokenHandler(
      [self = shared_from_this(), account_sequence, order_id = std::move(order_id),
        completion = std::move(completion)](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->complete_order(std::move(completion), Result<OrderSnapshot>(std::move(*token_error)));
          return;
        }
        auto request = make_order_request(account_sequence, self->token_.access_token_, order_id);
        self->send(
          std::move(request), [self, completion = std::move(completion)](Result<network::HttpResponse> result) mutable {
            net::post(self->strand_, [self, completion = std::move(completion), result = std::move(result)]() mutable {
              self->complete_order(std::move(completion), parse_order(std::move(result)));
            });
          }
        );
      }
    ));
  }

  /**
   * @brief Parses a Toss order-instruction response into an acknowledgement.
   *
   * On a placement or an amendment, `409` `opposite-pending-order-exists` sets `opposing_order_pending_`.
   * It and a placement's two `422` outside-regular-hours codes are `INVALID_ARGUMENT`; any other `409` is not, since
   * after `request-in-progress` the order may still be placed.
   */
  static Result<OrderAck> parse_order_ack(
    Result<network::HttpResponse> result, OrderOperation operation = OrderOperation::UNCLASSIFIED
  ) {
    if (!result) {
      return Result<OrderAck>(std::move(result.error()));
    }
    BrokerError parse_error;
    auto document = broker_detail::parse_object(result.value(), parse_error);
    if (!document) {
      return Result<OrderAck>(std::move(parse_error));
    }
    if (result.value().result_int() < 200 || result.value().result_int() >= 300) {
      auto error = toss_error(result.value(), *document);
      if (
        (operation == OrderOperation::PLACE || operation == OrderOperation::REPLACE) && error.http_status_ == 409 &&
        error.broker_code_ == std::string_view("opposite-pending-order-exists")
      ) {
        error.category_ = ErrorCategory::INVALID_ARGUMENT;
        error.opposing_order_pending_ = true;
      }
      if (
        operation == OrderOperation::PLACE && error.http_status_ == 422 &&
        (error.broker_code_ == std::string_view("amount-order-outside-regular-hours") ||
          error.broker_code_ == std::string_view("fractional-quantity-outside-regular-hours"))
      ) {
        error.category_ = ErrorCategory::INVALID_ARGUMENT;
      }
      return Result<OrderAck>(std::move(error));
    }
    try {
      const auto payload = document->if_contains("result");
      if (!payload || !payload->is_object()) {
        throw std::runtime_error("missing object field: result");
      }
      const auto& fields = payload->as_object();

      OrderAck ack;
      ack.order_id_ = broker_detail::json_string(fields, "orderId");
      if (const auto value = fields.if_contains("clientOrderId"); value && value->is_string()) {
        ack.client_order_id_ = std::string(value->as_string());
      }
      ack.accepted_at_ = std::chrono::system_clock::now();
      return Result<OrderAck>(std::move(ack));
    } catch (const std::exception& exception) {
      BrokerError error;
      error.category_ = ErrorCategory::PROTOCOL;
      error.broker_code_ = "invalid_order_response";
      error.message_ = exception.what();
      return Result<OrderAck>(std::move(error));
    }
  }

  /** @brief Parses one Toss order-list response and its continuation cursor. */
  static Result<OrderPage> parse_orders(Result<network::HttpResponse> result) {
    if (!result) {
      return Result<OrderPage>(std::move(result.error()));
    }
    BrokerError parse_error;
    auto document = broker_detail::parse_object(result.value(), parse_error);
    if (!document) {
      return Result<OrderPage>(std::move(parse_error));
    }
    if (result.value().result_int() < 200 || result.value().result_int() >= 300) {
      auto error = toss_error(result.value(), *document);
      return Result<OrderPage>(std::move(error));
    }
    try {
      const auto payload = document->if_contains("result");
      if (!payload || !payload->is_object()) {
        throw std::runtime_error("missing object field: result");
      }
      const auto& output = payload->as_object();
      const auto orders = output.if_contains("orders");
      if (!orders || !orders->is_array()) {
        throw std::runtime_error("missing array field: orders");
      }

      OrderPage page;
      page.orders_.reserve(orders->as_array().size());
      for (const auto& value : orders->as_array()) {
        if (!value.is_object()) {
          throw std::runtime_error("order item is not an object");
        }
        page.orders_.push_back(parse_order_object(value.as_object()));
      }
      if (const auto cursor = output.if_contains("nextCursor"); cursor && cursor->is_string()) {
        page.next_cursor_ = std::string(cursor->as_string());
      }
      page.received_at_ = std::chrono::system_clock::now();
      return Result<OrderPage>(std::move(page));
    } catch (const std::exception& exception) {
      BrokerError error;
      error.category_ = ErrorCategory::PROTOCOL;
      error.broker_code_ = "invalid_orders_response";
      error.message_ = exception.what();
      return Result<OrderPage>(std::move(error));
    }
  }

  /** @brief Parses a Toss single-order response into a normalized snapshot. */
  static Result<OrderSnapshot> parse_order(Result<network::HttpResponse> result) {
    if (!result) {
      return Result<OrderSnapshot>(std::move(result.error()));
    }
    BrokerError parse_error;
    auto document = broker_detail::parse_object(result.value(), parse_error);
    if (!document) {
      return Result<OrderSnapshot>(std::move(parse_error));
    }
    if (result.value().result_int() < 200 || result.value().result_int() >= 300) {
      auto error = toss_error(result.value(), *document);
      return Result<OrderSnapshot>(std::move(error));
    }
    try {
      const auto payload = document->if_contains("result");
      if (!payload || !payload->is_object()) {
        throw std::runtime_error("missing object field: result");
      }
      return Result<OrderSnapshot>(parse_order_object(payload->as_object()));
    } catch (const std::exception& exception) {
      BrokerError error;
      error.category_ = ErrorCategory::PROTOCOL;
      error.broker_code_ = "invalid_order_response";
      error.message_ = exception.what();
      return Result<OrderSnapshot>(std::move(error));
    }
  }

  /**
   * @brief Normalizes one Toss order object; its country follows from its currency.
   *
   * An unfamiliar order type, validity or status becomes `UNKNOWN`.
   */
  static OrderSnapshot parse_order_object(const json::object& row) {
    const auto currency = Currency(broker_detail::json_string(row, "currency"));

    Country country;
    if (currency == Currency::krw()) {
      country = Country::KR;
    } else if (currency == Currency::usd()) {
      country = Country::US;
    } else {
      throw std::runtime_error("unsupported Toss order currency: " + currency.str());
    }

    OrderSnapshot order;
    order.order_id_ = broker_detail::json_string(row, "orderId");
    // The venue its holding carries, so that both are one `InstrumentId`.
    order.instrument_ = InstrumentId{
      country,
      instrument_venue(country),
      broker_detail::json_string(row, "symbol"),
    };
    order.side_ = normalized_order_side(broker_detail::json_string(row, "side"));
    order.type_ = normalized_order_type(broker_detail::json_string(row, "orderType"));
    const auto time_in_force = broker_detail::json_string(row, "timeInForce");
    order.session_ = normalized_session(time_in_force);
    order.time_in_force_ = read_time_in_force(order.session_);
    if (const auto code = Code<8>::try_make(time_in_force)) {
      order.shape_code_ = *code;
    }
    order.status_ = normalized_status(broker_detail::json_string(row, "status"));
    order.price_ = nullable_decimal(row, "price");
    order.quantity_ = Decimal64::parse(broker_detail::json_string(row, "quantity"));
    order.order_amount_ = nullable_rounded_decimal(row, "orderAmount");
    order.currency_ = currency;
    order.ordered_at_ = optional_timestamp(row, "orderedAt");
    order.canceled_at_ = optional_timestamp(row, "canceledAt");

    const auto execution = row.if_contains("execution");
    if (!execution || !execution->is_object()) {
      throw std::runtime_error("missing object field: execution");
    }
    const auto& fills = execution->as_object();
    order.execution_.filled_quantity_ = Decimal64::parse(broker_detail::json_string(fills, "filledQuantity"));
    order.execution_.average_filled_price_ = optional_decimal(fills, "averageFilledPrice");
    order.execution_.filled_amount_ = optional_money(fills, "filledAmount", currency);
    order.execution_.commission_ = optional_money(fills, "commission", currency);
    order.execution_.tax_ = optional_money(fills, "tax", currency);
    order.execution_.filled_at_ = optional_timestamp(fills, "filledAt");
    order.execution_.settlement_date_ = optional_date(fills, "settlementDate");
    return order;
  }

  /** @brief Maps a Toss order-type code onto a normalized order type. */
  static OrderType normalized_order_type(std::string_view code) {
    if (code == "LIMIT") {
      return OrderType::LIMIT;
    }
    if (code == "MARKET") {
      return OrderType::MARKET;
    }
    return OrderType::UNKNOWN;
  }

  /** @brief Maps a Toss `timeInForce` code onto a normalized session. */
  static OrderSession normalized_session(std::string_view code) {
    if (code == "DAY") {
      return OrderSession::REGULAR;
    }
    if (code == "CLS") {
      return OrderSession::CLOSING_AUCTION;
    }
    if (code == "OPG") {
      return OrderSession::OPENING_AUCTION;
    }
    return OrderSession::UNKNOWN;
  }

  /** @brief Maps a Toss status code onto a normalized lifecycle state. */
  static OrderStatus normalized_status(std::string_view code) {
    if (code == "PENDING") {
      return OrderStatus::PENDING;
    }
    if (code == "PENDING_CANCEL") {
      return OrderStatus::PENDING_CANCEL;
    }
    if (code == "PENDING_REPLACE") {
      return OrderStatus::PENDING_REPLACE;
    }
    if (code == "PARTIAL_FILLED") {
      return OrderStatus::PARTIAL_FILLED;
    }
    if (code == "FILLED") {
      return OrderStatus::FILLED;
    }
    if (code == "CANCELED") {
      return OrderStatus::CANCELED;
    }
    if (code == "REJECTED") {
      return OrderStatus::REJECTED;
    }
    if (code == "CANCEL_REJECTED") {
      return OrderStatus::CANCEL_REJECTED;
    }
    if (code == "REPLACE_REJECTED") {
      return OrderStatus::REPLACE_REJECTED;
    }
    if (code == "REPLACED") {
      return OrderStatus::REPLACED;
    }
    return OrderStatus::UNKNOWN;
  }

  /** @brief Maps a Toss side code; throws on any other. */
  static OrderSide normalized_order_side(std::string_view code) {
    if (code == "BUY") {
      return OrderSide::BUY;
    }
    if (code == "SELL") {
      return OrderSide::SELL;
    }
    throw std::runtime_error("invalid Toss order side code");
  }

  /** @brief Reads a decimal string field that Toss may omit or send as `null`, such as an order's price. */
  static std::optional<Decimal64> nullable_decimal(const json::object& object, std::string_view key) {
    const auto value = object.if_contains(key);
    if (!value || value->is_null()) {
      return std::nullopt;
    }
    if (!value->is_string()) {
      throw std::runtime_error("invalid decimal field: " + std::string(key));
    }
    return Decimal64::parse(std::string_view(value->as_string()));
  }

  /**
   * @brief Reads a nullable decimal string field that Toss computes, rounding a fraction too long for `Decimal64`.
   *
   * Toss has sent `orderAmount` with twenty fractional digits (observed, undocumented).
   */
  static std::optional<Decimal64> nullable_rounded_decimal(const json::object& object, std::string_view key) {
    const auto value = object.if_contains(key);
    if (!value || value->is_null()) {
      return std::nullopt;
    }
    if (!value->is_string()) {
      throw std::runtime_error("invalid decimal field: " + std::string(key));
    }
    return rounded_decimal(std::string_view(value->as_string()));
  }

  /**
   * @brief Parses a decimal; a fraction too long to fit is rounded to 18 significant digits, ties to even.
   *
   * Throws if the integer part does not fit or 18 digits need too large a scale.
   */
  static Decimal64 rounded_decimal(std::string_view text) {
    try {
      return Decimal64::parse(text);
    } catch (const std::out_of_range&) {
      const auto sign = !text.empty() && (text.front() == '-' || text.front() == '+') ? 1U : 0U;
      const auto point = text.find('.');
      if (point == std::string_view::npos) {
        throw;
      }
      auto whole = text.substr(sign, point - sign);
      const auto fraction = text.substr(point + 1);
      for (const auto part : {whole, fraction}) {
        if (part.find_first_not_of("0123456789") != std::string_view::npos) {
          throw std::invalid_argument("decimal value contains an invalid character");
        }
      }
      const auto significant = whole.find_first_not_of('0');
      whole = significant == std::string_view::npos ? std::string_view() : whole.substr(significant);
      constexpr std::size_t digits = 18;
      if (whole.size() > digits) {
        throw;
      }
      std::size_t kept = 0;
      if (!whole.empty()) {
        kept = std::min(fraction.size(), digits - whole.size());
      } else {
        const auto leading = fraction.find_first_not_of('0');
        if (leading == std::string_view::npos) {
          return Decimal64();
        }
        kept = std::min(fraction.size(), leading + digits);
      }
      if (kept > std::numeric_limits<std::uint8_t>::max()) {
        throw std::out_of_range("decimal scale exceeds Decimal64 range");
      }
      std::uint64_t magnitude = 0;
      for (const auto ch : whole) {
        magnitude = magnitude * 10U + static_cast<std::uint64_t>(ch - '0');
      }
      for (const auto ch : fraction.substr(0, kept)) {
        magnitude = magnitude * 10U + static_cast<std::uint64_t>(ch - '0');
      }
      const auto dropped = fraction.substr(kept);
      if (!dropped.empty()) {
        const bool beyond_half = dropped.find_first_not_of('0', 1) != std::string_view::npos;
        if (dropped.front() > '5' || (dropped.front() == '5' && (beyond_half || magnitude % 2U == 1U))) {
          ++magnitude;
        }
      }
      const auto coefficient = static_cast<std::int64_t>(magnitude);
      const Decimal64 rounded(
        sign == 1U && text.front() == '-' ? -coefficient : coefficient, static_cast<std::uint8_t>(kept)
      );
      return Decimal64::parse(rounded.str());
    }
  }

  /** @brief Reads a nullable decimal string field as an amount in `currency`. */
  static std::optional<Money> optional_money(
    const json::object& object, std::string_view key, const Currency& currency
  ) {
    const auto amount = optional_decimal(object, key);
    if (!amount) {
      return std::nullopt;
    }
    return Money{*amount, currency};
  }

  /** @brief Reads a nullable ISO 8601 timestamp field. */
  static std::optional<std::chrono::system_clock::time_point> optional_timestamp(
    const json::object& object, std::string_view key
  ) {
    const auto value = object.if_contains(key);
    if (!value || value->is_null()) {
      return std::nullopt;
    }
    if (!value->is_string()) {
      throw std::runtime_error("invalid timestamp field: " + std::string(key));
    }
    auto parsed = parse_iso8601_timestamp(std::string_view(value->as_string()));
    if (!parsed) {
      throw std::runtime_error("invalid timestamp field: " + std::string(key));
    }
    return parsed;
  }

  /** @brief Reads a nullable `YYYY-MM-DD` calendar date field. */
  static std::optional<Date> optional_date(const json::object& object, std::string_view key) {
    const auto value = object.if_contains(key);
    if (!value || value->is_null()) {
      return std::nullopt;
    }
    if (!value->is_string()) {
      throw std::runtime_error("invalid date field: " + std::string(key));
    }
    const std::string_view text(value->as_string());
    int year = 0;
    unsigned month = 0;
    unsigned day = 0;
    if (
      text.size() != 10 || text[4] != '-' || text[7] != '-' ||
      std::sscanf(std::string(text).c_str(), "%4d-%2u-%2u", &year, &month, &day) != 3
    ) {
      throw std::runtime_error("invalid date field: " + std::string(key));
    }
    Date date{year, month, day};
    if (!is_valid_date(date)) {
      throw std::runtime_error("invalid date field: " + std::string(key));
    }
    return date;
  }

  /** @brief Formats a calendar date as Toss's `YYYY-MM-DD` filter bound. */
  static std::string iso_date(const Date& date) {
    char buffer[11];
    std::snprintf(buffer, sizeof(buffer), "%04d-%02u-%02u", date.year_, date.month_, date.day_);
    return std::string(buffer);
  }

  /**
   * @brief Sends a request with the access token, and forgets that token if Toss answers 401.
   *
   * The refused request is not sent again.
   */
  template <typename Handler>
  void send(network::HttpRequest request, Handler handler) {
    std::string authorization;
    for (const auto& [name, value] : request.headers_) {
      if (name == "Authorization") {
        authorization = value;
      }
    }
    http_->async_request(
      std::move(request),
      [self = shared_from_this(), authorization = std::move(authorization),
        handler = std::move(handler)](Result<network::HttpResponse> result) mutable {
        if (result && result.value().result_int() == 401) {
          // Queued before the handler runs, so the next operation, which starts with a post, finds the token gone.
          net::post(self->strand_, [self, authorization = std::move(authorization)] {
            self->forget_refused_token(authorization);
          });
        }
        std::move(handler)(std::move(result));
      }
    );
  }

  /** @brief Forgets the held token if it is the one a refused request carried (its `Authorization` value). */
  void forget_refused_token(const std::string& authorization) {
    if (!token_.access_token_.empty() && authorization == "Bearer " + token_.access_token_) {
      token_ = TossRest{};
    }
  }

  /** @brief Delivers `result` to `handler` on its executor, else the strand, exactly once, after `note_rate_limit`. */
  template <typename Handler, typename T>
  void deliver(Handler handler, Result<T> result) {
    if (!result) {
      note_rate_limit(result.error());
    }
    auto executor = net::get_associated_executor(handler, strand_);
    net::dispatch(executor, [handler = std::move(handler), result = std::move(result)]() mutable {
      std::move(handler)(std::move(result));
    });
  }

  /**
   * @brief Corrects this connection's pacing from a rate-limit refusal, by its `X-RateLimit-Limit` if it states one.
   */
  void note_rate_limit(const BrokerError& error) {
    adapter::apply_rate_limit_refusal(http_->rate_limits(), error);
  }

  void complete_order_ack(OrderAckHandler handler, Result<OrderAck> result) {
    deliver(std::move(handler), std::move(result));
  }

  /** @brief Dispatches an order-list result through its associated executor. */
  void complete_order_page(OrderPageHandler handler, Result<OrderPage> result) {
    deliver(std::move(handler), std::move(result));
  }

  /** @brief Dispatches a single-order result through its associated executor. */
  void complete_order(OrderHandler handler, Result<OrderSnapshot> result) {
    deliver(std::move(handler), std::move(result));
  }

  void complete(QuoteHandler handler, Result<QuoteSnapshot> result) {
    deliver(std::move(handler), std::move(result));
  }

  void complete_accounts(AccountsHandler handler, Result<std::vector<TossAccount>> result) {
    deliver(std::move(handler), std::move(result));
  }

  void complete_holdings(HoldingsHandler handler, Result<HoldingsSnapshot> result) {
    deliver(std::move(handler), std::move(result));
  }

  void complete_buying_power(BuyingPowerHandler handler, Result<BuyingPower> result) {
    deliver(std::move(handler), std::move(result));
  }

  void complete_sellable_quantity(SellableQuantityHandler handler, Result<Decimal64> result) {
    deliver(std::move(handler), std::move(result));
  }

  void complete_commissions(CommissionScheduleHandler handler, Result<CommissionSchedule> result) {
    deliver(std::move(handler), std::move(result));
  }
};

/**
 * @brief Blocking facade that drives `TossClient` on a private event loop.
 *
 * With a token store, clients on one key share one token, in this process or others
 * (`network::TokenStore`): issuing a token revokes the one issued before it with the same key. Every token
 * is then requested under the store's lock before a call, and none during it: a call whose token stops
 * being usable while it runs returns `token_unusable` (`AUTHENTICATION`, not sent), and the next call
 * prepares one. A request authorized just before another program replaced the token can still be refused
 * (Toss answers 401 `token-revoked`); it is not sent again. A program stopped after Toss issued a token and
 * before it was stored leaves the old one stored until Toss refuses it.
 */
class TossBlockingClient {
public:
  /**
   * @brief Constructs a blocking Toss Securities client.
   * @param context The TLS context; borrowed, and must outlive the client.
   * @param config The credentials.
   * @param options HTTP options.
   * @param store Where to share the access token (`network::TokenStore`), or null to keep it to this client.
   */
  TossBlockingClient(
    ssl::context& context, TossConfig config, network::HttpClientOptions options = {},
    std::shared_ptr<network::TokenStore> store = nullptr
  )
  : store_(std::move(store)),
    identity_(store_ ? config.token_identity() : std::string()),
    client_(std::make_shared<TossClient>(ioc_.get_executor(), context, std::move(config), options)) {
    client_->store_managed_ = store_ != nullptr;
  }

  /**
   * @brief Returns a quote for a Korean or US instrument.
   * @param instrument The instrument.
   * @return The result, or an error.
   */
  Result<QuoteSnapshot> quote(InstrumentId instrument) {
    return run<QuoteSnapshot>(
      [&](auto&& sink) {
        client_->async_quote(std::move(instrument), std::move(sink));
      },
      "quote"
    );
  }

  /**
   * @brief Discovers the brokerage accounts available to the current credentials.
   * @return The result, or an error.
   */
  Result<std::vector<TossAccount>> accounts() {
    return run<std::vector<TossAccount>>(
      [&](auto&& sink) {
        client_->async_accounts(std::move(sink));
      },
      "accounts"
    );
  }

  /**
   * @brief Returns static reference data for one instrument.
   * @param subject The instrument.
   * @return The result, or an error.
   */
  Result<Instrument> instrument(InstrumentId subject) {
    return run<Instrument>(
      [&](auto&& sink) {
        client_->async_instrument(std::move(subject), std::move(sink));
      },
      "instrument"
    );
  }

  /**
   * @brief Returns the trading calendar around `from` for one market.
   * @param country The market.
   * @param from The date (empty: Toss's today).
   * @return The result, or an error.
   */
  Result<TradingCalendar> calendar(Country country, std::optional<Date> from = std::nullopt) {
    return run<TradingCalendar>(
      [&](auto&& sink) {
        client_->async_calendar(country, from, std::move(sink));
      },
      "calendar"
    );
  }

  /**
   * @brief Returns today's upper and lower price bound.
   * @param instrument The instrument.
   * @return The result, or an error.
   */
  Result<PriceLimits> price_limits(InstrumentId instrument) {
    return run<PriceLimits>(
      [&](auto&& sink) {
        client_->async_price_limits(std::move(instrument), std::move(sink));
      },
      "price_limits"
    );
  }

  /**
   * @brief Returns recent executions for one instrument.
   * @param instrument The instrument.
   * @param count The most trades to return, clamped to 1-50 (today's trades only).
   * @return The result, or an error.
   */
  Result<std::vector<TradePrint>> trades(InstrumentId instrument, int count) {
    return run<std::vector<TradePrint>>(
      [&](auto&& sink) {
        client_->async_trades(std::move(instrument), count, std::move(sink));
      },
      "trades"
    );
  }

  /**
   * @brief Returns a quote for every instrument in one request.
   * @param instruments The instruments.
   * @return The result, or an error.
   */
  Result<std::vector<QuoteSnapshot>> prices(std::vector<InstrumentId> instruments) {
    return run<std::vector<QuoteSnapshot>>(
      [&](auto&& sink) {
        client_->async_prices(std::move(instruments), std::move(sink));
      },
      "prices"
    );
  }

  /**
   * @brief Returns the resting orders on both sides of the book.
   * @param instrument The instrument.
   * @return The result, or an error.
   */
  Result<DepthSnapshot> depth(InstrumentId instrument) {
    return run<DepthSnapshot>(
      [&](auto&& sink) {
        client_->async_depth(std::move(instrument), std::move(sink));
      },
      "depth"
    );
  }

  /**
   * @brief Returns up to `count_` bars; see `TossClient::async_bars`.
   * @param query The query.
   * @return The result, or an error.
   */
  Result<BarSeries> bars(BarQuery query) {
    return run<BarSeries>(
      [&](auto&& sink) {
        client_->async_bars(std::move(query), std::move(sink));
      },
      "bars"
    );
  }

  /**
   * @brief Returns normalized positions and per-currency totals for one account.
   * @param account_sequence The account (`TossAccount::sequence_`).
   * @return The result, or an error.
   */
  Result<HoldingsSnapshot> holdings(std::int64_t account_sequence) {
    return run<HoldingsSnapshot>(
      [&](auto&& sink) {
        client_->async_holdings(account_sequence, std::move(sink));
      },
      "holdings"
    );
  }

  /**
   * @brief Returns what the account may spend in `currency`.
   * @param currency The currency.
   * @param account_sequence The account (`TossAccount::sequence_`).
   * @return The result, or an error.
   */
  Result<BuyingPower> buying_power(Currency currency, std::int64_t account_sequence) {
    return run<BuyingPower>(
      [&](auto&& sink) {
        client_->async_buying_power(currency, account_sequence, std::move(sink));
      },
      "buying_power"
    );
  }

  /**
   * @brief Returns how much of `instrument` the account may sell.
   * @param instrument The instrument.
   * @param account_sequence The account (`TossAccount::sequence_`).
   * @return The result, or an error.
   */
  Result<Decimal64> sellable_quantity(InstrumentId instrument, std::int64_t account_sequence) {
    return run<Decimal64>(
      [&](auto&& sink) {
        client_->async_sellable_quantity(std::move(instrument), account_sequence, std::move(sink));
      },
      "sellable_quantity"
    );
  }

  /**
   * @brief Returns the commission rates in force for the account.
   * @param account_sequence The account (`TossAccount::sequence_`).
   * @return The result, or an error.
   */
  Result<CommissionSchedule> commissions(std::int64_t account_sequence) {
    return run<CommissionSchedule>(
      [&](auto&& sink) {
        client_->async_commissions(account_sequence, std::move(sink));
      },
      "commissions"
    );
  }

  /**
   * @brief Places an order; see `TossClient::async_place_order`.
   *
   * The outcome can be unknown after an error (see `TossClient::async_place_order`). With
   * `client_order_id_` set, sending the same order again within ten minutes is safe; without one,
   * read `orders()` before placing again.
   *
   * @param account_sequence The account (`TossAccount::sequence_`).
   * @param order The order.
   * @return The acknowledgement or an error.
   */
  Result<OrderAck> place_order(std::int64_t account_sequence, OrderRequest order) {
    return run<OrderAck>(
      [&](auto&& sink) {
        client_->async_place_order(account_sequence, std::move(order), std::move(sink));
      },
      "order placement"
    );
  }

  /**
   * @brief Amends an open order; the outcome can be unknown after an error. The
   *   acknowledgement carries a new id; see `TossClient::async_replace_order`.
   * @param account_sequence The account (`TossAccount::sequence_`).
   * @param amendment The amendment.
   * @return The result, or an error.
   */
  Result<OrderAck> replace_order(std::int64_t account_sequence, TossAmendment amendment) {
    return run<OrderAck>(
      [&](auto&& sink) {
        client_->async_replace_order(account_sequence, std::move(amendment), std::move(sink));
      },
      "order modification"
    );
  }

  /**
   * @brief Cancels an open order; the outcome can be unknown after an error. The
   *   acknowledgement carries a new id; see `TossClient::async_cancel_order`.
   * @param account_sequence The account (`TossAccount::sequence_`).
   * @param order_id Toss's order id.
   * @return The result, or an error.
   */
  Result<OrderAck> cancel_order(std::int64_t account_sequence, std::string order_id) {
    return run<OrderAck>(
      [&](auto&& sink) {
        client_->async_cancel_order(account_sequence, std::move(order_id), std::move(sink));
      },
      "order cancellation"
    );
  }

  /**
   * @brief Returns one page of orders; see `TossClient::async_orders` for which orders are listed.
   * @param query The query.
   * @return The result, or an error.
   */
  Result<OrderPage> orders(TossOrderQuery query) {
    return run<OrderPage>(
      [&](auto&& sink) {
        client_->async_orders(std::move(query), std::move(sink));
      },
      "order listing"
    );
  }

  /**
   * @brief Returns one order by id; see `TossClient::async_order` for which orders can be read.
   * @param account_sequence The account (`TossAccount::sequence_`).
   * @param order_id Toss's order id.
   * @return The result, or an error.
   */
  Result<OrderSnapshot> order(std::int64_t account_sequence, std::string order_id) {
    return run<OrderSnapshot>(
      [&](auto&& sink) {
        client_->async_order(account_sequence, std::move(order_id), std::move(sink));
      },
      "order inquiry"
    );
  }

  /**
   * @brief Returns the rate limiter's statistics (safe to read between calls).
   * @return The statistics, or null if the client has no rate-limit budget.
   */
  const network::RateLimitStats* rate_limit_stats() const {
    return client_->rate_limit_stats();
  }

  /**
   * @brief Returns the access token; see `TossClient::token`.
   * @return The token, empty until a request has obtained one.
   */
  TossRest token() const {
    return client_->token();
  }

  /**
   * @brief Uses a token issued earlier; see `TossClient::adopt_token`.
   * @param token The token.
   * @return `false` if the token is empty or expires within five minutes.
   */
  bool adopt_token(TossRest token) {
    return client_->adopt_token(std::move(token));
  }

private:
  friend struct TossClientTestAccess;

  /** @brief Runs one call: with a store, prepares the token first and discards one Toss refused during the call. */
  template <typename T, typename Start>
  Result<T> run(Start start, std::string_view operation) {
    return broker_detail::run_with_store<T>(ioc_, store_.get(), identity_, *client_, std::move(start), operation);
  }

  std::shared_ptr<network::TokenStore> store_;
  std::string identity_;
  net::io_context ioc_;
  std::shared_ptr<TossClient> client_;
};

} // namespace algotradelib::tossinvest
