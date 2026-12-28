#pragma once

#include "../../network/calendar_cache.hpp"
#include "../common/adapter.hpp"
#include "../common/krx.hpp"
#include "./config.hpp"

#include <boost/asio/any_completion_handler.hpp>
#include <boost/asio/associated_executor.hpp>
#include <boost/asio/async_result.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/strand.hpp>

#include <array>
#include <deque>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace algotradelib::kis {

/** @brief A KIS account: the account number and product code every account request names. */
struct KisAccount {
  /** @brief The eight-digit account number (KIS's `CANO`). */
  std::string account_number_;
  /** @brief The two-digit product code (KIS's `ACNT_PRDT_CD`); `"01"` for a cash equity account. */
  std::string product_code_;

  /**
   * @brief Loads the account from a credential file's `account_number` (eight digits) and
   *   `account_product_code` (two digits, `"01"` if absent), both strings.
   *
   * The same file `KisConfig::from_json` reads. Error messages name the file and field, never a
   * value.
   *
   * @param filename The file.
   * @throws std::runtime_error if the file cannot be read or parsed, `account_number` is missing, or
   *   a field is not a string of the right number of digits.
   */
  void from_json(const std::string& filename) {
    std::ifstream ifs(filename);
    if (!ifs.is_open()) {
      throw std::runtime_error("Cannot open KIS credential file: " + filename);
    }
    const std::string content(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>{});
    from_json_text(content, "file " + filename);
  }

  /**
   * @brief Loads the account from JSON text in the credential file's format, the same document
   *   `KisConfig::from_json_text` reads. Nothing changes if it throws.
   * @param text The JSON document.
   * @param origin What error messages call the source, after "KIS credential", such as
   *   `"stored login kis/demo"`; never put a secret in it. Messages name the field, never a value.
   * @throws std::runtime_error if the text cannot be parsed, `account_number` is missing, or a field is
   *   not a string of the right number of digits.
   */
  void from_json_text(std::string_view text, const std::string& origin) {
    boost::system::error_code ec;
    const auto document = boost::json::parse(text, ec);
    if (ec || !document.is_object()) {
      throw std::runtime_error("Failed to parse KIS credentials " + origin);
    }
    const auto field = [&](const char* name, std::size_t digits) -> std::optional<std::string> {
      const auto* value = document.as_object().if_contains(name);
      if (value == nullptr) {
        return std::nullopt;
      }
      if (!value->is_string() || !broker_detail::decimal_digits(value->get_string(), digits)) {
        throw std::runtime_error(
          "KIS credential " + origin + " has a " + name + " that is not " + std::to_string(digits) +
          " digits in a string"
        );
      }
      return std::string(value->get_string());
    };
    auto number = field("account_number", 8);
    if (!number) {
      throw std::runtime_error("KIS credential " + origin + " has no account_number");
    }
    const auto product = field("account_product_code", 2);
    account_number_ = std::move(*number);
    product_code_ = product ? *product : "01";
  }
};

/** @brief A KIS order's address: branch number and order number, both kept. */
struct KisOrderRef {
  /** @brief The branch that recorded the order (KIS's `KRX_FWDG_ORD_ORGNO`). */
  std::string branch_number_;
  /** @brief The order number within that branch (KIS's `ODNO`). */
  std::string order_number_;
};

/**
 * @brief An amendment or cancellation of a KIS order.
 *
 * KIS re-sends the whole order shape (one `ORD_DVSN` code composed from type, condition and session,
 * which differs by venue) on both, so state the order's type, condition, session and price as they
 * should be after the amendment, and the venue where it rests, **on a cancellation too**: the same
 * checks apply (a limit order needs a positive whole-won price; a market order must carry none).
 * Read the amendable quantity first from `async_open_orders` (`KisOpenOrder::amendable_quantity_`).
 * A demo account accepts only `Venue::KRX` (or `UNSPECIFIED`); others are refused before sending.
 */
struct KisAmendment {
  /** @brief The order to amend or cancel. */
  KisOrderRef order_;
  /** @brief The order type it should have. */
  OrderType type_{OrderType::LIMIT};
  /** @brief The execution condition it should have. */
  TimeInForce time_in_force_{TimeInForce::DAY};
  /** @brief The session it should be in. */
  OrderSession session_{OrderSession::REGULAR};
  /** @brief The venue where the order rests (the codes differ by venue). */
  Venue venue_{Venue::UNSPECIFIED};
  /** @brief The quantity affected; KIS requires a positive whole number even with `all_remaining_`. */
  Decimal64 quantity_;
  /** @brief The price the order should have: required for an order type that takes one, on a cancellation too. */
  std::optional<Decimal64> price_;
  /**
   * @brief The trigger price (KIS's `CNDT_PRIC`), for a `STOP_LIMIT` order.
   *
   * Required when amending a stop-limit order and refused for any other type. On a cancellation it
   * is sent if valid and otherwise left off, so a cancellation is never refused for the trigger
   * price (the other fields are still checked).
   */
  std::optional<Decimal64> trigger_price_;
  /** @brief Whether the whole remaining quantity is affected (KIS's `QTY_ALL_ORD_YN`), rather than `quantity_`. */
  bool all_remaining_{false};
};

/**
 * @brief KIS's acknowledgement of an accepted order, amendment or cancellation.
 *
 * Acceptance means KIS recorded the instruction, not that it executed; read the state back through an
 * order inquiry.
 */
struct KisOrderAck {
  /** @brief The acknowledgement; `accepted_at_` is when this machine received it. */
  OrderAck ack_;
  /** @brief The reference an amendment or cancellation must address. */
  KisOrderRef order_;
  /** @brief KIS's `ORD_TMD`, verbatim: an `HHMMSS` time with no date or zone (Korean time). */
  std::string broker_order_time_;
};

/** @brief A KIS order that can still be amended or cancelled. */
struct KisOpenOrder {
  /** @brief The order. */
  OrderSnapshot order_;
  /** @brief The reference an amendment or cancellation must address. */
  KisOrderRef order_ref_;
  /**
   * @brief The order this one superseded by amendment (KIS's `orgn_odno`); for no such order, all
   *   zeros on demo (do not test `.empty()`).
   */
  KisOrderRef original_order_;
  /** @brief The quantity KIS says may still be amended or cancelled. */
  Decimal64 amendable_quantity_;
  /**
   * @brief KIS's `stpm_efct_occr_yn` (whether a stop order has triggered), verbatim; empty if the row
   *   has none.
   *
   * KIS documents no values for it, nor what amending a triggered stop does; check it before
   * amending a stop.
   */
  std::string stop_released_;
};

/** @brief KIS's list of orders that can still be amended or cancelled. */
struct KisOpenOrderPage {
  /** @brief The orders. */
  std::vector<KisOpenOrder> orders_;
  /** @brief When the list arrived, on this machine's clock. */
  std::chrono::system_clock::time_point received_at_;
};

/** @brief The date range of a KIS order-history inquiry, both ends included (Korean dates). */
struct KisHistoryRange {
  /** @brief The first date. */
  Date from_;
  /** @brief The last date. */
  Date to_;
};

/**
 * @brief Returns today's date in Korea (UTC+9), the date KIS requests are made in.
 * @return The date.
 */
inline Date today_in_seoul() {
  const auto parts = utc_parts(std::chrono::system_clock::now() + std::chrono::hours(9));
  return Date{
    parts.tm_year + 1900,
    static_cast<unsigned>(parts.tm_mon + 1),
    static_cast<unsigned>(parts.tm_mday),
  };
}

/** @brief Which of KIS's two request-rate limits a refusal reports. */
enum class KisRateLimitLayer {
  /** @brief Not a rate-limit refusal. */
  NONE,
  /**
   * @brief An endpoint's own cap shared by all customers (`EGW00215`; 120 per second for holdings
   *   and ETF quotes). Your budget cannot avoid it; wait and retry.
   */
  LEDGER,
  /** @brief This app key's own per-second limit (`EGW00201`); lower the budget. */
  PERSONAL,
};

/**
 * @brief Classifies a KIS error code as a rate-limit refusal.
 *
 * `EGW00317` (an endpoint closed for a scheduled window) is not a rate limit.
 *
 * @param code KIS's message code.
 * @return `PERSONAL` for `EGW00201`, `LEDGER` for `EGW00215`, otherwise `NONE`.
 */
inline KisRateLimitLayer kis_rate_limit_layer(std::string_view code) {
  if (code == "EGW00201") {
    return KisRateLimitLayer::PERSONAL;
  }
  return code == "EGW00215" ? KisRateLimitLayer::LEDGER : KisRateLimitLayer::NONE;
}

/**
 * @brief Refuses an idempotency key, which KIS does not offer to individual customers.
 *
 * Without one, resending after a transport failure can place a second order, so an order carrying
 * `client_order_id_` is refused before sending rather than sent without it. `confirm_high_value_` is
 * accepted (and ignored).
 *
 * @param order The order.
 * @return An `INVALID_ARGUMENT` error (`idempotency_key_unsupported`, not sent) if the order has a
 *   client order id, otherwise `std::nullopt`.
 */
inline std::optional<BrokerError> unsupported_client_order_id(const OrderRequest& order) {
  if (!order.client_order_id_) {
    return std::nullopt;
  }
  return adapter::local_refusal(
    "idempotency_key_unsupported",
    "KIS offers no client-supplied idempotency key for individual customers; clear "
    "client_order_id_ and reconcile through an order inquiry after a transport failure"
  );
}

/** @brief The intervals KIS publishes a chart for; its minute chart is one minute only. */
inline constexpr BarInterval served_intervals[] = {
  {1, BarUnit::MINUTE},
  {1, BarUnit::DAY},
  {1, BarUnit::WEEK},
  {1, BarUnit::MONTH},
  {1, BarUnit::YEAR},
};

/**
 * @brief Refuses a bar interval KIS publishes no chart for (`served_intervals`).
 * @param interval The interval.
 * @return An `INVALID_ARGUMENT` error (not sent), or `std::nullopt`.
 */
inline std::optional<BrokerError> unsupported_bar_interval(BarInterval interval) {
  if (interval_served(served_intervals, interval)) {
    return std::nullopt;
  }
  return adapter::local_refusal(
    "unsupported_interval",
    std::string("KIS publishes no chart for ") + bar_interval_name(interval) +
      " bars; its minute chart is one minute only"
  );
}

namespace detail {

/**
 * @brief Splits an instant into the KST calendar date and the `HHMMSS` KIS asks for.
 * @param value The instant.
 * @param date Set to its date in Seoul.
 * @param time Set to its time of day in Seoul, `HHMMSS`.
 */
inline void korea_calendar(std::chrono::system_clock::time_point value, Date& date, std::string& time) {
  const auto parts = utc_parts(value + std::chrono::hours(9));
  date.year_ = parts.tm_year + 1900;
  date.month_ = static_cast<unsigned>(parts.tm_mon + 1);
  date.day_ = static_cast<unsigned>(parts.tm_mday);
  char buffer[7];
  std::snprintf(buffer, sizeof(buffer), "%02d%02d%02d", parts.tm_hour, parts.tm_min, parts.tm_sec);
  time.assign(buffer, 6);
}

/**
 * @brief Combines KIS's `YYYYMMDD` date and `HHMMSS` time, which KIS's domestic endpoints give in Korea Standard Time.
 * @param date The date.
 * @param time The time of day.
 * @return The instant, or nothing when either is not a valid date or time.
 */
inline std::optional<std::chrono::system_clock::time_point> korea_timestamp(
  std::string_view date, std::string_view time
) {
  if (date.size() != 8 || time.size() != 6) {
    return std::nullopt;
  }
  std::string iso;
  iso.reserve(25);
  iso.append(date.substr(0, 4))
    .append("-")
    .append(date.substr(4, 2))
    .append("-")
    .append(date.substr(6, 2))
    .append("T")
    .append(time.substr(0, 2))
    .append(":")
    .append(time.substr(2, 2))
    .append(":")
    .append(time.substr(4, 2))
    .append("+09:00");
  return parse_iso8601_timestamp(iso);
}

/**
 * @brief Returns whether a symbol has one of KIS's domestic product-number forms: six letters and digits, or seven
 *   for an ETN (KIS documents `PDNO` both ways).
 * @param symbol The symbol.
 * @return `true` for six or seven ASCII letters and digits.
 */
inline bool valid_domestic_symbol(std::string_view symbol) {
  if (symbol.size() != 6 && symbol.size() != 7) {
    return false;
  }
  for (const char ch : symbol) {
    const bool valid = (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
    if (!valid) {
      return false;
    }
  }
  return true;
}

/**
 * @brief Reads one KIS book level from its price and quantity text.
 * @param price The price.
 * @param quantity The quantity resting at it.
 * @return The level, or nothing when either is empty or the price is zero (no level rests there).
 * @throws std::invalid_argument or std::out_of_range when a non-empty field is not a decimal.
 */
inline std::optional<DepthLevel> depth_level(std::string_view price, std::string_view quantity) {
  if (price.empty() || quantity.empty()) {
    return std::nullopt;
  }
  const auto value = Decimal64::parse(price);
  if (value.coefficient() == 0) {
    return std::nullopt;
  }
  return DepthLevel{value, Decimal64::parse(quantity)};
}

} // namespace detail

class KisBlockingClient;

/**
 * @brief The asynchronous KIS REST client: market data, account inquiries and orders for domestic
 *   stocks.
 *
 * It requests an access token when first needed, and again after KIS refuses the one it holds; one
 * refresh is shared among concurrent requests, and a refused request is not sent again.
 * Sends `custtype P`. KIS's field reference reads `B : 법인 / P : 개인`, and its token guide
 * (접근토큰발급) groups 일반개인고객 and 일반법인고객 under the one-day client-credentials token, apart
 * from 제휴법인 (a three-month token by authorization code, and `personalseckey`, 제휴사 회원 관리를 위한
 * 고객식별키). The partner-corporation flow (`custtype B`) is not supported. Create it with `std::make_shared`. Each completion runs on
 * the handler's associated executor, or on the client's strand if it has none. A blocking wrapper is
 * `KisBlockingClient`.
 */
class KisClient : public std::enable_shared_from_this<KisClient> {
public:
  /** @brief The completion handler type of `async_quote`. */
  using QuoteHandler = net::any_completion_handler<void(Result<QuoteSnapshot>)>;

  /** @brief The completion handler type of `async_bars`. */
  using BarsHandler = net::any_completion_handler<void(Result<BarSeries>)>;

  /** @brief The completion handler type of `async_depth`. */
  using DepthHandler = net::any_completion_handler<void(Result<DepthSnapshot>)>;

  /** @brief The completion handler type of `async_price_limits`. */
  using PriceLimitsHandler = net::any_completion_handler<void(Result<PriceLimits>)>;

  /** @brief The completion handler type of `async_trades`. */
  using TradesHandler = net::any_completion_handler<void(Result<std::vector<TradePrint>>)>;

  /** @brief The completion handler type of `async_calendar`. */
  using CalendarHandler = net::any_completion_handler<void(Result<TradingCalendar>)>;

  /** @brief The completion handler type of `async_instrument`. */
  using InstrumentHandler = net::any_completion_handler<void(Result<Instrument>)>;

  /** @brief The completion handler type of `async_holdings`. */
  using HoldingsHandler = net::any_completion_handler<void(Result<HoldingsSnapshot>)>;
  /** @brief The completion handler type of `async_buying_power`. */
  using BuyingPowerHandler = net::any_completion_handler<void(Result<BuyingPower>)>;

  /** @brief The completion handler type of the order requests. */
  using OrderAckHandler = net::any_completion_handler<void(Result<KisOrderAck>)>;

  /** @brief The completion handler type of `async_open_orders`. */
  using OpenOrderHandler = net::any_completion_handler<void(Result<KisOpenOrderPage>)>;

  /** @brief The completion handler type of `async_order_history`. */
  using OrderPageHandler = net::any_completion_handler<void(Result<OrderPage>)>;

  /** @brief The completion handler type of a token refresh (internal). */
  using TokenHandler = net::any_completion_handler<void(std::optional<BrokerError>)>;

  /** @brief The completion handler type of `async_ensure_token`. */
  using TokenResultHandler = net::any_completion_handler<void(Result<KisRest>)>;

  /**
   * @brief Constructs a client; nothing is sent until the first request.
   * @param executor The executor its strand runs on.
   * @param context The TLS context; borrowed, and must outlive the client.
   * @param config The credentials and environment (real or demo).
   * @param options HTTP options (set `rate_limit_` to pace requests).
   *   An empty `fresh_connection_for_orders_` is taken as on for a demo configuration and off for a real one.
   */
  KisClient(
    net::any_io_executor executor, ssl::context& context, KisConfig config, network::HttpClientOptions options = {}
  )
  : strand_(net::make_strand(std::move(executor))),
    config_(std::move(config)),
    http_(
      std::make_shared<network::AsyncHttpClient>(
        strand_, context, config_.rest_host(), config_.rest_port(), transport_options(std::move(options), config_)
      )
    ) {}

  /**
   * @brief Requests bars, reading KIS pages until `count_` bars are collected.
   *
   * Every bar is stamped at its open: a minute bar at the start of its minute. Paging stops early after 50
   * pages, when a page returns no bars, or (for minutes) at the start of the trading day. A period page
   * asks for a date window of 100 bars' worth of calendar days, so an empty one means KIS has no older
   * bars or none in that window (a halt longer than the window). A series may therefore be shorter
   * than `count_` for any interval; then, unless it is empty, `next_cursor_` is set to continue from,
   * since an empty page does not prove the history exhausted.
   *
   * @tparam CompletionToken An Asio completion token.
   * @param query The query.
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
   * @brief Requests an instrument's reference data.
   * @tparam CompletionToken An Asio completion token.
   * @param instrument The instrument.
   * @param token The completion token, called with `Result<Instrument>`.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_instrument(InstrumentId instrument, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<Instrument>)>(
      [self = shared_from_this(), instrument = std::move(instrument)](auto&& handler) mutable {
        auto completion = InstrumentHandler(std::forward<decltype(handler)>(handler));
        net::post(
          self->strand_, [self, instrument = std::move(instrument), completion = std::move(completion)]() mutable {
            self->start_instrument(std::move(instrument), std::move(completion));
          }
        );
      },
      token
    );
  }

  /**
   * @brief Requests the trading calendar from a date on, and caches it for the client's life.
   *
   * KIS asks that its holiday endpoint be called at most once a day, so a request the cache covers
   * is answered without a request.
   *
   * @tparam CompletionToken An Asio completion token.
   * @param from The first date; an invalid date is refused (`invalid_date`) before sending.
   * @param refresh `true` to request again even if the cache covers `from`.
   * @param token The completion token, called with `Result<TradingCalendar>`.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_calendar(Date from, bool refresh, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<TradingCalendar>)>(
      [self = shared_from_this(), from, refresh](auto&& handler) mutable {
        auto completion = CalendarHandler(std::forward<decltype(handler)>(handler));
        net::post(self->strand_, [self, from, refresh, completion = std::move(completion)]() mutable {
          self->start_calendar(from, refresh, std::move(completion));
        });
      },
      token
    );
  }

  /**
   * @brief Requests an instrument's price band for today (from its current-price inquiry).
   * @tparam CompletionToken An Asio completion token.
   * @param instrument The instrument.
   * @param token The completion token, called with `Result<PriceLimits>`.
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
              std::move(instrument), "/uapi/domestic-stock/v1/quotations/inquire-price", "FHKST01010100",
              std::move(completion), parse_price_limits
            );
          }
        );
      },
      token
    );
  }

  /**
   * @brief Requests an instrument's recent trades.
   * @tparam CompletionToken An Asio completion token.
   * @param instrument The instrument.
   * @param count The most trades to return (KIS returns a fixed window, trimmed to this; zero or
   *   less returns the whole window).
   * @param token The completion token, called with `Result<std::vector<TradePrint>>`.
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
            self->start_market_read(
              std::move(instrument), "/uapi/domestic-stock/v1/quotations/inquire-ccnl", "FHKST01010300",
              std::move(completion), [count](InstrumentId subject, Result<network::HttpResponse> response) {
                return parse_trades(std::move(subject), std::move(response), count);
              }
            );
          }
        );
      },
      token
    );
  }

  /**
   * @brief Requests the order book (ten levels a side).
   * @tparam CompletionToken An Asio completion token.
   * @param instrument The instrument.
   * @param token The completion token, called with `Result<DepthSnapshot>`.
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
   * @brief Requests a quote.
   * @tparam CompletionToken An Asio completion token.
   * @param instrument The instrument.
   * @param token The completion token, called with `Result<QuoteSnapshot>`.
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
   * @brief Requests the account's buying power (the account-level amount, in won).
   * @tparam CompletionToken An Asio completion token.
   * @param currency The currency; anything but KRW is refused before sending.
   * @param account The account.
   * @param token The completion token, called with `Result<BuyingPower>`.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_buying_power(Currency currency, KisAccount account, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<BuyingPower>)>(
      [self = shared_from_this(), currency, account = std::move(account)](auto&& handler) mutable {
        auto completion = BuyingPowerHandler(std::forward<decltype(handler)>(handler));
        net::post(
          self->strand_, [self, currency, account = std::move(account), completion = std::move(completion)]() mutable {
            self->start_buying_power(currency, std::move(account), std::move(completion));
          }
        );
      },
      token
    );
  }

  /**
   * @brief Requests the account's holdings.
   * @tparam CompletionToken An Asio completion token.
   * @param account The account.
   * @param token The completion token, called with `Result<HoldingsSnapshot>`.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_holdings(KisAccount account, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<HoldingsSnapshot>)>(
      [self = shared_from_this(), account = std::move(account)](auto&& handler) mutable {
        auto completion = HoldingsHandler(std::forward<decltype(handler)>(handler));
        net::post(self->strand_, [self, account = std::move(account), completion = std::move(completion)]() mutable {
          self->start_holdings(std::move(account), std::move(completion));
        });
      },
      token
    );
  }

  /**
   * @brief Places a cash order.
   *
   * The request is never resent. After an error for which `runner::outcome_of` returns
   * `INDETERMINATE` (`BrokerError::reached_broker_` set and a category of `TRANSPORT`, `CANCELLED`
   * or `PROTOCOL`, or `HTTP` with a status of 500 or more), the outcome is unknown. That includes a
   * 200 reply KIS marks as failed (`rt_cd` not `0`, such as insufficient balance) and this client
   * does not recognize, which it reports as `PROTOCOL`; a rate-limit code there is `RATE_LIMIT`,
   * which `runner::Runner` keeps for a later pass. Read `async_open_orders` or
   * `async_order_history` before placing again, since KIS has no idempotency key.
   *
   * Some refusals are recognized as refusals, each from its own server only: the demo server's
   * `40240000` (nothing held to sell), `40570000` (the market has not opened) and `40580000` (the
   * market has closed), and the real server's `APBK3061` (during the after-market session, only
   * after-market order types are accepted). In an
   * HTTP 200 reply that carries no acknowledgement, each is `INVALID_ARGUMENT` with `reached_broker_`
   * set, which `runner::outcome_of` reads as `REJECTED`. A demo code from the real server, or the
   * real code from the demo server, stays `PROTOCOL`, as does every other refusal this client does not
   * classify further (a rate-limit code is `RATE_LIMIT`, as above).
   *
   * @tparam CompletionToken An Asio completion token.
   * @param account The account.
   * @param order The order (without `client_order_id_`; see `unsupported_client_order_id`).
   * @param token The completion token, called with `Result<KisOrderAck>`.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_place_order(KisAccount account, OrderRequest order, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<KisOrderAck>)>(
      [self = shared_from_this(), account = std::move(account), order = std::move(order)](auto&& handler) mutable {
        auto completion = OrderAckHandler(std::forward<decltype(handler)>(handler));
        net::post(
          self->strand_,
          [self, account = std::move(account), order = std::move(order), completion = std::move(completion)]() mutable {
            self->start_place_order(std::move(account), std::move(order), std::move(completion));
          }
        );
      },
      token
    );
  }

  /**
   * @brief Amends an order's price or quantity.
   *
   * After an error of unknown outcome (see `async_place_order`) the amendment may have been made.
   *
   * @tparam CompletionToken An Asio completion token.
   * @param account The account.
   * @param amendment The amendment.
   * @param token The completion token, called with `Result<KisOrderAck>`.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_replace_order(KisAccount account, KisAmendment amendment, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<KisOrderAck>)>(
      [self = shared_from_this(), account = std::move(account),
        amendment = std::move(amendment)](auto&& handler) mutable {
        auto completion = OrderAckHandler(std::forward<decltype(handler)>(handler));
        net::post(
          self->strand_,
          [self, account = std::move(account), amendment = std::move(amendment),
            completion = std::move(completion)]() mutable {
            self->start_amend_order(std::move(account), std::move(amendment), false, std::move(completion));
          }
        );
      },
      token
    );
  }

  /**
   * @brief Cancels an order (all or part of it, as `amendment` says).
   *
   * After an error of unknown outcome (see `async_place_order`) the order may still rest.
   *
   * One refusal is recognized as one, on a demo account only: the demo server's `40330000` (nothing
   * left to amend or cancel), in an HTTP 200 reply that carries no new acknowledgement, is
   * `INVALID_ARGUMENT` with `reached_broker_` set. It says the cancellation did nothing, not what
   * became of the order: it may have filled. The same reply from the real server stays `PROTOCOL`, as
   * does every other refusal of a cancellation this client does not classify further (a rate-limit
   * code is `RATE_LIMIT`).
   *
   * @tparam CompletionToken An Asio completion token.
   * @param account The account.
   * @param amendment The order and quantity.
   * @param token The completion token, called with `Result<KisOrderAck>`.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_cancel_order(KisAccount account, KisAmendment amendment, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<KisOrderAck>)>(
      [self = shared_from_this(), account = std::move(account),
        amendment = std::move(amendment)](auto&& handler) mutable {
        auto completion = OrderAckHandler(std::forward<decltype(handler)>(handler));
        net::post(
          self->strand_,
          [self, account = std::move(account), amendment = std::move(amendment),
            completion = std::move(completion)]() mutable {
            self->start_amend_order(std::move(account), std::move(amendment), true, std::move(completion));
          }
        );
      },
      token
    );
  }

  /**
   * @brief Requests every order that can still be amended or cancelled.
   *
   * Demo accounts lack this inquiry, so on demo it is answered from today's unfilled orders in the
   * daily order inquiry: each with a remaining quantity is listed with that as its amendable
   * quantity. It then lags as that history lags, `stop_released_` stays empty, and it may list an
   * order that can no longer be cancelled.
   *
   * @tparam CompletionToken An Asio completion token.
   * @param account The account.
   * @param token The completion token, called with `Result<KisOpenOrderPage>`.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_open_orders(KisAccount account, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<KisOpenOrderPage>)>(
      [self = shared_from_this(), account = std::move(account)](auto&& handler) mutable {
        auto completion = OpenOrderHandler(std::forward<decltype(handler)>(handler));
        net::post(self->strand_, [self, account = std::move(account), completion = std::move(completion)]() mutable {
          self->start_open_orders(std::move(account), std::move(completion));
        });
      },
      token
    );
  }

  /**
   * @brief Requests the orders placed over a date range, with their fills.
   *
   * KIS reports no status here; each order's status is derived from its quantity, filled,
   * remaining, rejected and cancelled figures.
   *
   * @tparam CompletionToken An Asio completion token.
   * @param account The account.
   * @param range The dates (an invalid range, or `to_` before `from_`, is refused before sending).
   * @param token The completion token, called with `Result<OrderPage>`.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_order_history(KisAccount account, KisHistoryRange range, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<OrderPage>)>(
      [self = shared_from_this(), account = std::move(account), range](auto&& handler) mutable {
        auto completion = OrderPageHandler(std::forward<decltype(handler)>(handler));
        net::post(
          self->strand_, [self, account = std::move(account), range, completion = std::move(completion)]() mutable {
            self->start_order_history(std::move(account), range, std::move(completion));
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
   * @brief Returns the access token the client holds, to reuse in a later process (`adopt_token`).
   *
   * KIS issues one token per app key per minute (`EGW00133`), so a program that runs once per action
   * can act only once a minute unless it keeps the token. **The token is a bearer credential**: store
   * it as carefully as the key and secret.
   *
   * Read it on the client's strand or before any request; on the blocking client, between calls.
   *
   * @return The token, empty until a request has obtained one.
   */
  KisRest token() const {
    return token_;
  }

  /**
   * @brief Uses a token issued earlier for the same app key and environment instead of requesting
   *   one.
   *
   * When KIS refuses the token a request carried (`EGW00121` invalid, `EGW00123` expired), that
   * request fails with KIS's code and is not sent again, and the client drops the token: the next
   * request asks for a new one, which `token()` then returns. The token does not identify its key, so
   * key stored tokens by environment and app key, and discard one KIS refused. **The token is a bearer
   * credential**: store it as carefully as the key and secret.
   *
   * Call it on the client's strand or before any request; on the blocking client, between calls. A blocking client given a
   * `network::TokenStore` shares its token with other clients and programs without this call.
   *
   * @param token The token.
   * @return `false` (nothing adopted) if the token is empty or expires within five minutes.
   */
  bool adopt_token(KisRest token) {
    if (!token.valid()) {
      return false;
    }
    token_ = std::move(token);
    return true;
  }

  /**
   * @brief Uses a calendar obtained earlier, such as from a `network::CalendarCache`, instead of requesting one while it covers the date asked (`async_calendar`).
   *
   * Call it on the client's strand or before any request, with no calendar request in progress; on the blocking client, between calls.
   *
   * @param calendar The calendar; its `received_at_` is kept as it is.
   * @return `false` (nothing adopted, the held calendar kept) if its country is not KR, it has no days, or a day's date is invalid.
   */
  bool adopt_calendar(TradingCalendar calendar) {
    if (calendar.country_ != Country::KR || calendar.days_.empty()) {
      return false;
    }
    for (const auto& day : calendar.days_) {
      if (!is_valid_date(day.date_)) {
        return false;
      }
    }
    calendar_ = std::move(calendar);
    return true;
  }

  /**
   * @brief Requests an access token unless the held one stays valid for five more minutes, as any request
   *   does first, and reports the token held afterwards.
   * @tparam CompletionToken An Asio completion token.
   * @param token The completion token, called with `Result<KisRest>`: a bearer credential, never to be logged.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_ensure_token(CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<KisRest>)>(
      [self = shared_from_this()](auto&& handler) mutable {
        auto completion = TokenResultHandler(std::forward<decltype(handler)>(handler));
        net::post(self->strand_, [self, completion = std::move(completion)]() mutable {
          self->request_token(
            TokenHandler([self, completion = std::move(completion)](std::optional<BrokerError> error) mutable {
              self->deliver(
                std::move(completion), error ? Result<KisRest>(std::move(*error)) : Result<KisRest>(self->token_)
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
    token_ = KisRest{};
  }

  /**
   * @brief Closes the client for good: pending requests, and later ones that would send, complete
   *   with `CANCELLED`. A request already being sent has `reached_broker_` set and an unknown outcome.
   *   A later calendar request the cache covers is still answered, and a request refused before
   *   sending is still refused.
   */
  void close() {
    http_->close();
  }

private:
  friend struct KisClientTestAccess;
  friend class KisBlockingClient;

  /**
   * @brief The transport's options; demo gets `fresh_connection_for_orders_` unless the caller set it, since KIS's demo
   *   server closes a connection that carried an order, unannounced, within a second.
   */
  static network::HttpClientOptions transport_options(network::HttpClientOptions options, const KisConfig& config) {
    if (!options.fresh_connection_for_orders_.has_value()) {
      options.fresh_connection_for_orders_ = config.is_demo_;
    }
    return options;
  }

  net::strand<net::any_io_executor> strand_;
  KisConfig config_;
  std::shared_ptr<network::AsyncHttpClient> http_;
  KisRest token_;
  TradingCalendar calendar_;
  bool refreshing_{false};
  std::deque<TokenHandler> token_waiters_;
  /** @brief Whether a blocking client with a token store prepares every token. */
  bool store_managed_{false};

  struct HoldingsOperation {
    KisAccount account_;
    HoldingsSnapshot snapshot_;
    std::string foreign_cursor_;
    std::string domestic_cursor_;
    std::size_t page_count_{0};
    HoldingsHandler completion_;

    HoldingsOperation(KisAccount selected_account, HoldingsHandler selected_completion)
    : account_(std::move(selected_account)), completion_(std::move(selected_completion)) {}
  };

  /** @brief One bar request, over as many KIS pages as it needs. */
  struct BarOperation {
    BarQuery query_;
    std::vector<Bar> descending_;
    /** @brief The KST date of the next page's upper bound. */
    Date date_{};
    /** @brief The KST time of the next page's upper bound. */
    std::string time_;
    int pages_{0};
    bool minutes_{false};
    BarsHandler completion_;

    BarOperation(BarQuery query, BarsHandler completion)
    : query_(std::move(query)), completion_(std::move(completion)) {}
  };

  /** @brief Most bars KIS returns in a page of daily or longer bars. */
  static constexpr int period_page_limit_ = 100;
  /** @brief Most bars KIS returns in a page of today's minute bars. */
  static constexpr int today_minute_page_limit_ = 30;
  /** @brief Most bars KIS returns in a page of an earlier day's minute bars. */
  static constexpr int daily_minute_page_limit_ = 120;

  /** @brief Most pages one bar request may read. */
  static constexpr int bar_page_budget_ = 50;

  /** @brief Validates a bar request and asks for its first page. */
  void start_bars(BarQuery query, BarsHandler completion) {
    if (auto invalid = validate_bar_query(query)) {
      deliver(std::move(completion), Result<BarSeries>(std::move(*invalid)));
      return;
    }

    auto operation = std::make_shared<BarOperation>(std::move(query), std::move(completion));
    operation->minutes_ = operation->query_.interval_ == BarInterval{1, BarUnit::MINUTE};
    const auto bound = operation->query_.before_ ? *operation->query_.before_ : std::chrono::system_clock::now();
    detail::korea_calendar(bound, operation->date_, operation->time_);

    ensure_token(TokenHandler([self = shared_from_this(), operation](std::optional<BrokerError> token_error) mutable {
      if (token_error) {
        self->deliver(std::move(operation->completion_), Result<BarSeries>(std::move(*token_error)));
        return;
      }
      self->request_bars(operation);
    }));
  }

  /** @brief Returns an error when KIS cannot answer a bar request. */
  static std::optional<BrokerError> validate_bar_query(const BarQuery& query) {
    if (query.instrument_.country_ != Country::KR) {
      return adapter::local_refusal("invalid_instrument", "KIS bars currently cover Korean equities only");
    }
    if (!detail::valid_domestic_symbol(query.instrument_.symbol_)) {
      return adapter::local_refusal(
        "invalid_instrument", "KIS bar symbol must contain six letters or digits, or seven for an ETN"
      );
    }
    if (query.count_ < 1) {
      return adapter::local_refusal("invalid_count", "bar request must ask for at least one bar");
    }
    return unsupported_bar_interval(query.interval_);
  }

  /** @brief KIS's `FID_PERIOD_DIV_CODE` for a day or longer. */
  static const char* period_code(BarUnit unit) {
    return unit == BarUnit::WEEK ? "W" : unit == BarUnit::MONTH ? "M" : unit == BarUnit::YEAR ? "Y" : "D";
  }

  /** @brief The fewest calendar days one bar of `interval` spans, so a date range holds at most one page of bars. */
  static constexpr int shortest_days_per_bar(BarInterval interval) {
    switch (interval.unit()) {
      case BarUnit::WEEK:
        return 7;
      case BarUnit::MONTH:
        return 28;
      case BarUnit::YEAR:
        return 365;
      case BarUnit::DAY:
      case BarUnit::SECOND:
      case BarUnit::MINUTE:
      case BarUnit::HOUR:
        break;
    }
    return 1;
  }

  /** @brief Returns the calendar day before `date`, trading day or not. */
  static Date previous_day(const Date& date) {
    Date earlier = date;
    if (earlier.day_ > 1) {
      --earlier.day_;
      return earlier;
    }
    if (earlier.month_ > 1) {
      --earlier.month_;
    } else {
      earlier.month_ = 12;
      --earlier.year_;
    }
    static constexpr unsigned days_per_month[] = {
      31,
      28,
      31,
      30,
      31,
      30,
      31,
      31,
      30,
      31,
      30,
      31,
    };
    unsigned days = days_per_month[earlier.month_ - 1];
    const bool leap = earlier.year_ % 4 == 0 && (earlier.year_ % 100 != 0 || earlier.year_ % 400 == 0);
    if (earlier.month_ == 2 && leap) {
      ++days;
    }
    earlier.day_ = days;
    return earlier;
  }

  /** @brief Requests the next page from the endpoint the interval and date need. */
  void request_bars(const std::shared_ptr<BarOperation>& operation) {
    network::HttpRequest request;
    request.group_ = network::RateLimitGroup::MARKET_DATA;
    request.method_ = http::verb::get;

    std::string transaction;
    if (!operation->minutes_) {
      Date from = operation->date_;
      const int span = period_page_limit_ * shortest_days_per_bar(operation->query_.interval_);
      for (int step = 0; step < span && from.year_ > 1; ++step) {
        from = previous_day(from);
      }
      request.target_ = "/uapi/domestic-stock/v1/quotations/inquire-daily-itemchartprice" +
        market_query(config_, operation->query_.instrument_.symbol_) + "&FID_INPUT_DATE_1=" + compact_date(from) +
        "&FID_INPUT_DATE_2=" + compact_date(operation->date_) +
        "&FID_PERIOD_DIV_CODE=" + period_code(operation->query_.interval_.unit()) +
        // `0` asks for adjusted prices, `1` for raw ones.
        "&FID_ORG_ADJ_PRC=" + std::string(operation->query_.adjusted_ ? "0" : "1");
      transaction = "FHKST03010100";
    } else if (today_in_korea(operation->date_)) {
      request.target_ = "/uapi/domestic-stock/v1/quotations/inquire-time-itemchartprice" +
        market_query(config_, operation->query_.instrument_.symbol_) + "&FID_INPUT_HOUR_1=" + operation->time_ +
        "&FID_PW_DATA_INCU_YN=Y&FID_ETC_CLS_CODE=";
      transaction = "FHKST03010200";
    } else {
      request.target_ = "/uapi/domestic-stock/v1/quotations/inquire-time-dailychartprice" +
        market_query(config_, operation->query_.instrument_.symbol_) +
        "&FID_INPUT_DATE_1=" + compact_date(operation->date_) + "&FID_INPUT_HOUR_1=" + operation->time_ +
        "&FID_PW_DATA_INCU_YN=Y&FID_FAKE_TICK_INCU_YN=N";
      transaction = "FHKST03010230";
    }

    request.headers_ = {
      {"authorization", "Bearer " + token_.access_token_},
      {"appkey", config_.key()},
      {"appsecret", config_.secret()},
      {"tr_id", transaction},
      {"custtype", "P"},
      {"content-type", "application/json; charset=utf-8"},
    };

    ++operation->pages_;
    send(std::move(request), [self = shared_from_this(), operation](Result<network::HttpResponse> result) mutable {
      self->handle_bars_page(operation, std::move(result));
    });
  }

  /** @brief Returns whether `date` is today in Seoul. */
  static bool today_in_korea(const Date& date) {
    Date today{};
    std::string ignored;
    detail::korea_calendar(std::chrono::system_clock::now(), today, ignored);
    return today == date;
  }

  /** @brief Adds one page of bars, then asks for the next or finishes. */
  void handle_bars_page(const std::shared_ptr<BarOperation>& operation, Result<network::HttpResponse> result) {
    const auto before = operation->descending_.size();
    if (
      auto failure = parse_bars_page(std::move(result), operation->query_, operation->minutes_, operation->descending_)
    ) {
      deliver(std::move(operation->completion_), Result<BarSeries>(std::move(*failure)));
      return;
    }

    const bool empty_page = operation->descending_.size() == before;
    const int collected = static_cast<int>(operation->descending_.size());
    const bool satisfied = collected >= operation->query_.count_;
    const bool spent = operation->pages_ >= bar_page_budget_;
    if (satisfied || empty_page || spent) {
      finish_bars(operation);
      return;
    }

    // A minute request stops at midnight: the previous trading day is not known here.
    const auto& oldest = operation->descending_.back();
    Date date{};
    std::string time;
    detail::korea_calendar(oldest.timestamp_ - std::chrono::seconds(1), date, time);
    if (operation->minutes_ && !(date == operation->date_)) {
      finish_bars(operation);
      return;
    }
    operation->date_ = date;
    operation->time_ = time;
    request_bars(operation);
  }

  /**
   * @brief Appends one page's bars to `into`, newest first, or returns the error; a bar not older than the last one is
   *   skipped, as KIS's minute pages sometimes repeat the bar where they join.
   */
  static std::optional<BrokerError> parse_bars_page(
    Result<network::HttpResponse> result, const BarQuery& query, bool minutes, std::vector<Bar>& into
  ) {
    if (!result) {
      return std::move(result.error());
    }
    if (result.value().result_int() < 200 || result.value().result_int() >= 300) {
      return kis_http_error(result.value());
    }
    BrokerError parse_error;
    auto document = broker_detail::parse_object(result.value(), parse_error);
    if (!document) {
      return parse_error;
    }
    try {
      if (auto declared = kis_declared_error(*document)) {
        return declared;
      }
      const auto rows = document->if_contains("output2");
      if (!rows || !rows->is_array()) {
        throw std::runtime_error("missing array field: output2");
      }
      for (const auto& value : rows->as_array()) {
        if (!value.is_object()) {
          throw std::runtime_error("bar entry is not an object");
        }
        const auto& row = value.as_object();
        // KIS pads a page with blank rows rather than shortening it.
        if (broker_detail::json_string(row, "stck_bsop_date").empty()) {
          continue;
        }
        auto bar = parse_bar(row, query, minutes);
        if (!into.empty() && !(bar.timestamp_ < into.back().timestamp_)) {
          continue;
        }
        into.push_back(std::move(bar));
      }
      return std::nullopt;
    } catch (const std::exception& exception) {
      BrokerError error;
      error.category_ = ErrorCategory::PROTOCOL;
      error.broker_code_ = "invalid_bar_response";
      error.message_ = exception.what();
      return error;
    }
  }

  /**
   * @brief Reads one bar, stamped at its period's start: a minute row's `stck_cntg_hour` is the start of its minute,
   *   and the last one of a day's continuous trading is 15:19. A day without a trade (`mod_yn` `Y`) has no open price.
   */
  static Bar parse_bar(const json::object& row, const BarQuery& query, bool minutes) {
    static_cast<void>(query);
    Bar bar;
    const auto date = broker_detail::json_string(row, "stck_bsop_date");
    const auto time = minutes ? broker_detail::json_string(row, "stck_cntg_hour") : "000000";
    const auto timestamp = detail::korea_timestamp(date, time);
    if (!timestamp) {
      throw std::runtime_error("invalid bar timestamp");
    }
    bar.timestamp_ = *timestamp;
    bar.high_ = Decimal64::parse(broker_detail::json_string(row, "stck_hgpr"));
    bar.low_ = Decimal64::parse(broker_detail::json_string(row, "stck_lwpr"));
    bar.close_ = Decimal64::parse(broker_detail::json_string(row, minutes ? "stck_prpr" : "stck_clpr"));
    bar.volume_ = Decimal64::parse(broker_detail::json_string(row, minutes ? "cntg_vol" : "acml_vol"));
    if (const auto value = row.if_contains("acml_tr_pbmn"); value && value->is_string()) {
      const std::string traded(value->as_string());
      if (!traded.empty()) {
        bar.traded_value_ = Decimal64::parse(traded);
      }
    }
    const auto unchanged = row.if_contains("mod_yn");
    const bool no_trade = unchanged && unchanged->is_string() && std::string_view(unchanged->as_string()) == "Y";
    if (!no_trade) {
      bar.open_ = Decimal64::parse(broker_detail::json_string(row, "stck_oprc"));
    }
    return bar;
  }

  /** @brief Delivers the bars read. */
  void finish_bars(const std::shared_ptr<BarOperation>& operation) {
    auto series = compose_bars(*operation);
    deliver(std::move(operation->completion_), Result<BarSeries>(std::move(series)));
  }

  /** @brief The bars read, oldest first and at most the count asked for. */
  static BarSeries compose_bars(BarOperation& operation) {
    BarSeries series;
    series.instrument_ = operation.query_.instrument_;
    series.interval_ = operation.query_.interval_;
    series.stamp_ = BarStamp::OPEN;
    series.currency_ = Currency::krw();
    series.adjusted_ = operation.query_.adjusted_;
    series.received_at_ = std::chrono::system_clock::now();

    auto& bars = operation.descending_;
    if (static_cast<int>(bars.size()) > operation.query_.count_) {
      bars.resize(static_cast<std::size_t>(operation.query_.count_));
    }
    series.bars_.assign(bars.rbegin(), bars.rend());
    if (!series.bars_.empty() && static_cast<int>(series.bars_.size()) < operation.query_.count_) {
      series.next_cursor_ = format_iso8601_utc(series.bars_.front().timestamp_);
    }
    return series;
  }

  /** @brief Validates and starts a reference-data read (`search-stock-info`). */
  void start_instrument(InstrumentId instrument, InstrumentHandler completion) {
    if (instrument.country_ != Country::KR || !detail::valid_domestic_symbol(instrument.symbol_)) {
      auto error = adapter::local_refusal(
        "invalid_instrument", "KIS reference data covers Korean equities addressed by product number"
      );
      deliver(std::move(completion), Result<Instrument>(std::move(error)));
      return;
    }

    ensure_token(TokenHandler(
      [self = shared_from_this(), instrument = std::move(instrument),
        completion = std::move(completion)](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->deliver(std::move(completion), Result<Instrument>(std::move(*token_error)));
          return;
        }
        network::HttpRequest request;
        request.group_ = network::RateLimitGroup::REFERENCE;
        request.method_ = http::verb::get;
        // 300 covers 주식, ETF, ETN and ELW.
        request.target_ = "/uapi/domestic-stock/v1/quotations/search-stock-info?PRDT_TYPE_CD=300&PDNO=" +
          broker_detail::query_encode(instrument.symbol_);
        request.headers_ = {
          {"authorization", "Bearer " + self->token_.access_token_},
          {"appkey", self->config_.key()},
          {"appsecret", self->config_.secret()},
          {"tr_id", "CTPF1002R"},
          {"custtype", "P"},
          {"content-type", "application/json; charset=utf-8"},
        };
        self->send(
          std::move(request),
          [self, instrument = std::move(instrument),
            completion = std::move(completion)](Result<network::HttpResponse> result) mutable {
            self->deliver(std::move(completion), parse_instrument(std::move(instrument), std::move(result)));
          }
        );
      }
    ));
  }

  /**
   * @brief Reads an instrument's reference data under the id `requested`: KIS pads and prefixes `pdno`
   *   (`00000A000660`). The listing dates are its own market's, and `status_` stays `UNKNOWN`, as KIS states none.
   */
  static Result<Instrument> parse_instrument(InstrumentId requested, Result<network::HttpResponse> result) {
    auto document = market_document(std::move(result));
    if (!document) {
      return Result<Instrument>(std::move(document.error()));
    }
    try {
      const auto output = document.value().if_contains("output");
      if (!output || !output->is_object()) {
        throw std::runtime_error("missing object field: output");
      }
      const auto& row = output->as_object();

      Instrument instrument;
      instrument.id_ = std::move(requested);
      instrument.name_ = broker_detail::json_string(row, "prdt_name");
      instrument.english_name_ = broker_detail::json_string(row, "prdt_eng_name");
      // The ISIN, going by its twelve characters: KIS does not say so.
      instrument.isin_ = broker_detail::json_string(row, "std_pdno");
      const auto market = broker_detail::json_string(row, "mket_id_cd");
      instrument.segment_ = kis_market_segment(market);
      instrument.type_ = kis_security_type(broker_detail::json_string(row, "scty_grp_id_cd"));
      instrument.currency_ = Currency::krw();
      instrument.shares_outstanding_ = positive_decimal(row, "lstg_stqt");
      instrument.listed_on_ = compact_date_field(row, listing_date_field(market));
      instrument.delisted_on_ = compact_date_field(row, delisting_date_field(market));
      instrument.price_rule_ = krx::price_rule_for(instrument.type_);
      return Result<Instrument>(std::move(instrument));
    } catch (const std::exception& exception) {
      BrokerError error;
      error.category_ = ErrorCategory::PROTOCOL;
      error.broker_code_ = "invalid_reference_response";
      error.message_ = exception.what();
      return Result<Instrument>(std::move(error));
    }
  }

  /** @brief Maps KIS's market identifier; an unknown one is kept as it is. */
  static MarketSegment kis_market_segment(std::string_view code) {
    if (code == "STK") {
      return market_segment("KOSPI");
    }
    if (code == "KSQ") {
      return market_segment("KOSDAQ");
    }
    return market_segment(code);
  }

  /** @brief Maps KIS's security group to a type; one without a counterpart, such as an ELW, is `UNKNOWN`. */
  static SecurityType kis_security_type(std::string_view group) {
    if (group == "ST" || group == "KN") {
      return SecurityType::STOCK;
    }
    if (group == "FS") {
      return SecurityType::FOREIGN_STOCK;
    }
    if (group == "DR") {
      return SecurityType::DEPOSITARY_RECEIPT;
    }
    if (group == "IF") {
      return SecurityType::INFRASTRUCTURE_FUND;
    }
    if (group == "RT") {
      return SecurityType::REIT;
    }
    if (group == "EF") {
      return SecurityType::ETF;
    }
    if (group == "FE") {
      return SecurityType::FOREIGN_ETF;
    }
    if (group == "EN") {
      return SecurityType::ETN;
    }
    if (group == "SW" || group == "SR") {
      return SecurityType::STOCK_WARRANT;
    }
    return SecurityType::UNKNOWN;
  }

  /** @brief The listing-date field of `market`. */
  static const char* listing_date_field(std::string_view market) {
    if (market == "KSQ") {
      return "kosdaq_mket_lstg_dt";
    }
    if (market == "STK") {
      return "scts_mket_lstg_dt";
    }
    return "frbd_mket_lstg_dt";
  }

  /** @brief The delisting-date field of `market`. */
  static const char* delisting_date_field(std::string_view market) {
    if (market == "KSQ") {
      return "kosdaq_mket_lstg_abol_dt";
    }
    if (market == "STK") {
      return "scts_mket_lstg_abol_dt";
    }
    return "frbd_mket_lstg_abol_dt";
  }

  /**
   * @brief Reads a `YYYYMMDD` field: absent, null, empty or `00000000` is not stated, another non-date unreadable. KIS
   *   documents `00000000` as no date in other sheets only.
   */
  static StatedDate compact_date_field(const json::object& row, std::string_view key) {
    const auto value = row.if_contains(key);
    if (!value || value->is_null()) {
      return StatedDate{};
    }
    if (!value->is_string()) {
      return StatedDate::unreadable();
    }
    const std::string_view text(value->as_string());
    if (text.empty() || text == "00000000") {
      return StatedDate{};
    }
    const auto date = broker_detail::compact_date(text);
    return date ? StatedDate::stated(*date) : StatedDate::unreadable();
  }

  /** @brief One calendar request, over as many pages as it needs. */
  struct CalendarOperation {
    Date from_{};
    TradingCalendar calendar_;
    std::string search_cursor_;
    std::string next_cursor_;
    int pages_{0};
    CalendarHandler completion_;

    CalendarOperation(Date from, CalendarHandler completion) : from_(from), completion_(std::move(completion)) {}
  };

  /** @brief Most pages one calendar request may read. */
  static constexpr int calendar_page_budget_ = 20;

  /**
   * @brief Answers from the cache when it covers `from` and `refresh` is not set, else reads the calendar, which KIS
   *   asks to be read once a day.
   */
  void start_calendar(Date from, bool refresh, CalendarHandler completion) {
    if (!is_valid_date(from)) {
      auto error = adapter::local_refusal("invalid_date", "calendar request requires a valid Gregorian date");
      deliver(std::move(completion), Result<TradingCalendar>(std::move(error)));
      return;
    }
    if (!refresh && calendar_covers(calendar_, from)) {
      deliver(std::move(completion), Result<TradingCalendar>(calendar_));
      return;
    }

    auto operation = std::make_shared<CalendarOperation>(from, std::move(completion));
    operation->calendar_.country_ = Country::KR;
    ensure_token(TokenHandler([self = shared_from_this(), operation](std::optional<BrokerError> token_error) mutable {
      if (token_error) {
        self->deliver(std::move(operation->completion_), Result<TradingCalendar>(std::move(*token_error)));
        return;
      }
      self->request_calendar(operation);
    }));
  }

  /** @brief Returns whether the cached calendar has a row for `from`. */
  static bool calendar_covers(const TradingCalendar& calendar, const Date& from) {
    const auto covered = calendar.covered();
    // KIS lists every calendar day, weekends too: a missing row was unreadable, and must be asked for again.
    return covered && !(from < covered->first) && !(covered->second < from) &&
      calendar.is_trading_day(from).has_value();
  }

  /** @brief The calendar rows read so far, unreadable ones included. */
  static std::size_t calendar_rows_consumed(const TradingCalendar& calendar) {
    return calendar.days_.size() + calendar.unreadable_days_;
  }

  /** @brief Requests the next calendar page. */
  void request_calendar(const std::shared_ptr<CalendarOperation>& operation) {
    network::HttpRequest request;
    request.group_ = network::RateLimitGroup::REFERENCE;
    request.method_ = http::verb::get;
    request.target_ = "/uapi/domestic-stock/v1/quotations/chk-holiday?BASS_DT=" + compact_date(operation->from_) +
      "&CTX_AREA_NK=" + broker_detail::query_encode(operation->next_cursor_) +
      "&CTX_AREA_FK=" + broker_detail::query_encode(operation->search_cursor_);
    request.headers_ = {
      {"authorization", "Bearer " + token_.access_token_},
      {"appkey", config_.key()},
      {"appsecret", config_.secret()},
      {"tr_id", "CTCA0903R"},
      {"tr_cont", operation->pages_ == 0 ? "" : "N"},
      {"custtype", "P"},
      {"content-type", "application/json; charset=utf-8"},
    };

    ++operation->pages_;
    send(std::move(request), [self = shared_from_this(), operation](Result<network::HttpResponse> result) mutable {
      self->handle_calendar_page(operation, std::move(result));
    });
  }

  /** @brief Adds one calendar page, then asks for the next or finishes and caches. */
  void handle_calendar_page(const std::shared_ptr<CalendarOperation>& operation, Result<network::HttpResponse> result) {
    // Rows read, not days kept: a page of unreadable rows is not the end of the listing.
    const auto before = calendar_rows_consumed(operation->calendar_);
    const bool more = result && continuation_pending(result.value());
    std::string search = operation->search_cursor_;
    std::string next = operation->next_cursor_;

    if (auto failure = parse_calendar_page(std::move(result), operation->calendar_, search, next)) {
      deliver(std::move(operation->completion_), Result<TradingCalendar>(std::move(*failure)));
      return;
    }

    const bool empty_page = calendar_rows_consumed(operation->calendar_) == before;
    const bool repeated = next == operation->next_cursor_ && search == operation->search_cursor_;
    if (!more || empty_page || repeated || operation->pages_ >= calendar_page_budget_) {
      operation->calendar_.received_at_ = std::chrono::system_clock::now();
      calendar_ = operation->calendar_;
      deliver(std::move(operation->completion_), Result<TradingCalendar>(calendar_));
      return;
    }

    operation->search_cursor_ = std::move(search);
    operation->next_cursor_ = std::move(next);
    request_calendar(operation);
  }

  /**
   * @brief Appends one page's days, open when `opnd_yn` is `Y`, and counts the rows whose `bass_dt` is unreadable; on
   *   an error `calendar` is unchanged.
   */
  static std::optional<BrokerError> parse_calendar_page(
    Result<network::HttpResponse> result, TradingCalendar& calendar, std::string& search_cursor,
    std::string& next_cursor
  ) {
    auto document = market_document(std::move(result));
    if (!document) {
      return std::move(document.error());
    }
    try {
      const auto rows = document.value().if_contains("output");
      if (!rows || !rows->is_array()) {
        throw std::runtime_error("missing array field: output");
      }
      std::vector<TradingDay> staged;
      std::size_t unreadable = 0;
      for (const auto& value : rows->as_array()) {
        if (!value.is_object()) {
          throw std::runtime_error("calendar entry is not an object");
        }
        const auto& row = value.as_object();
        const auto stated = row.if_contains("bass_dt");
        const auto date =
          stated && stated->is_string() ? broker_detail::compact_date(stated->as_string()) : std::nullopt;
        if (!date) {
          ++unreadable;
          continue;
        }
        TradingDay day;
        day.date_ = *date;
        day.open_ = broker_detail::json_string(row, "opnd_yn") == "Y";
        staged.push_back(day);
      }
      read_calendar_cursors(document.value(), search_cursor, next_cursor);
      calendar.days_.insert(calendar.days_.end(), staged.begin(), staged.end());
      calendar.unreadable_days_ += unreadable;
      return std::nullopt;
    } catch (const std::exception& exception) {
      BrokerError error;
      error.category_ = ErrorCategory::PROTOCOL;
      error.broker_code_ = "invalid_calendar_response";
      error.message_ = exception.what();
      return error;
    }
  }

  /** @brief Reads the calendar's continuation cursors, `ctx_area_fk` and `ctx_area_nk`. */
  static void read_calendar_cursors(
    const json::object& document, std::string& search_cursor, std::string& next_cursor
  ) {
    if (const auto value = document.if_contains("ctx_area_fk"); value && value->is_string()) {
      search_cursor = std::string(value->as_string());
    }
    if (const auto value = document.if_contains("ctx_area_nk"); value && value->is_string()) {
      next_cursor = std::string(value->as_string());
    }
  }

  /** @brief Validates and sends one market-data GET for an instrument, and delivers what `parse` reads. */
  template <typename Handler, typename Parse>
  void start_market_read(
    InstrumentId instrument, std::string path, std::string transaction, Handler completion, Parse parse
  ) {
    using ResultType = decltype(parse(InstrumentId{}, Result<network::HttpResponse>(BrokerError{})));
    if (instrument.country_ != Country::KR || !detail::valid_domestic_symbol(instrument.symbol_)) {
      auto error = adapter::local_refusal(
        "invalid_instrument", "KIS market data covers Korean equities addressed by product number"
      );
      deliver(std::move(completion), ResultType(std::move(error)));
      return;
    }

    ensure_token(TokenHandler(
      [self = shared_from_this(), instrument = std::move(instrument), path = std::move(path),
        transaction = std::move(transaction), completion = std::move(completion),
        parse](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->deliver(std::move(completion), ResultType(std::move(*token_error)));
          return;
        }
        network::HttpRequest request;
        request.group_ = network::RateLimitGroup::MARKET_DATA;
        request.method_ = http::verb::get;
        request.target_ = path + market_query(self->config_, instrument.symbol_);
        request.headers_ = {
          {"authorization", "Bearer " + self->token_.access_token_},
          {"appkey", self->config_.key()},
          {"appsecret", self->config_.secret()},
          {"tr_id", transaction},
          {"custtype", "P"},
          {"content-type", "application/json; charset=utf-8"},
        };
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

  /** @brief A market-data reply's JSON, or the error of its status, its body or its `rt_cd`. */
  static Result<json::object> market_document(Result<network::HttpResponse> response) {
    if (!response) {
      return Result<json::object>(std::move(response.error()));
    }
    if (response.value().result_int() < 200 || response.value().result_int() >= 300) {
      return Result<json::object>(kis_http_error(response.value()));
    }
    BrokerError parse_error;
    auto document = broker_detail::parse_object(response.value(), parse_error);
    if (!document) {
      return Result<json::object>(std::move(parse_error));
    }
    try {
      if (auto declared = kis_declared_error(*document)) {
        return Result<json::object>(std::move(*declared));
      }
    } catch (const std::exception& exception) {
      BrokerError error;
      error.category_ = ErrorCategory::PROTOCOL;
      error.broker_code_ = "invalid_market_response";
      error.message_ = exception.what();
      return Result<json::object>(std::move(error));
    }
    return Result<json::object>(std::move(*document));
  }

  /** @brief Reads the day's price limits; a blank or zero one is absent. */
  static Result<PriceLimits> parse_price_limits(InstrumentId instrument, Result<network::HttpResponse> result) {
    static_cast<void>(instrument);
    auto document = market_document(std::move(result));
    if (!document) {
      return Result<PriceLimits>(std::move(document.error()));
    }
    try {
      const auto output = document.value().if_contains("output");
      if (!output || !output->is_object()) {
        throw std::runtime_error("missing object field: output");
      }
      const auto& row = output->as_object();
      PriceLimits limits;
      limits.currency_ = Currency::krw();
      limits.upper_ = positive_decimal(row, "stck_mxpr");
      limits.lower_ = positive_decimal(row, "stck_llam");
      return Result<PriceLimits>(std::move(limits));
    } catch (const std::exception& exception) {
      BrokerError error;
      error.category_ = ErrorCategory::PROTOCOL;
      error.broker_code_ = "invalid_price_limit_response";
      error.message_ = exception.what();
      return Result<PriceLimits>(std::move(error));
    }
  }

  /** @brief Reads a decimal that KIS leaves blank or zero when it has no value. */
  static std::optional<Decimal64> positive_decimal(const json::object& row, std::string_view key) {
    const auto value = row.if_contains(key);
    if (!value || !value->is_string()) {
      return std::nullopt;
    }
    const std::string text(value->as_string());
    if (text.empty()) {
      return std::nullopt;
    }
    const auto parsed = Decimal64::parse(text);
    if (parsed.coefficient() == 0) {
      return std::nullopt;
    }
    return parsed;
  }

  /** @brief Reads recent trades, newest first; KIS sends only their time, so each is dated today in Korea. */
  static Result<std::vector<TradePrint>> parse_trades(
    InstrumentId instrument, Result<network::HttpResponse> result, int count
  ) {
    static_cast<void>(instrument);
    auto document = market_document(std::move(result));
    if (!document) {
      return Result<std::vector<TradePrint>>(std::move(document.error()));
    }
    try {
      const auto rows = document.value().if_contains("output");
      if (!rows || !rows->is_array()) {
        throw std::runtime_error("missing array field: output");
      }
      Date today{};
      std::string ignored;
      detail::korea_calendar(std::chrono::system_clock::now(), today, ignored);
      const auto date = compact_date(today);

      std::vector<TradePrint> prints;
      prints.reserve(rows->as_array().size());
      for (const auto& value : rows->as_array()) {
        if (!value.is_object()) {
          throw std::runtime_error("execution entry is not an object");
        }
        const auto& row = value.as_object();
        const auto time = broker_detail::json_string(row, "stck_cntg_hour");
        // KIS pads a short window with blank rows rather than shortening it.
        if (time.empty()) {
          continue;
        }
        TradePrint print;
        print.price_ = Decimal64::parse(broker_detail::json_string(row, "stck_prpr"));
        print.quantity_ = Decimal64::parse(broker_detail::json_string(row, "cntg_vol"));
        print.currency_ = Currency::krw();
        print.exchange_time_ = detail::korea_timestamp(date, time);
        if (!print.exchange_time_) {
          throw std::runtime_error("invalid execution time");
        }
        prints.push_back(std::move(print));
        if (count > 0 && static_cast<int>(prints.size()) >= count) {
          break;
        }
      }
      return Result<std::vector<TradePrint>>(std::move(prints));
    } catch (const std::exception& exception) {
      BrokerError error;
      error.category_ = ErrorCategory::PROTOCOL;
      error.broker_code_ = "invalid_execution_response";
      error.message_ = exception.what();
      return Result<std::vector<TradePrint>>(std::move(error));
    }
  }

  /** @brief Validates the instrument and requests its book. */
  void start_depth(InstrumentId instrument, DepthHandler completion) {
    if (instrument.country_ != Country::KR || !detail::valid_domestic_symbol(instrument.symbol_)) {
      auto error = adapter::local_refusal(
        "invalid_instrument", "KIS order book covers Korean equities addressed by product number"
      );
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
        request.target_ = "/uapi/domestic-stock/v1/quotations/inquire-asking-price-exp-ccn" +
          market_query(self->config_, instrument.symbol_);
        request.headers_ = {
          {"authorization", "Bearer " + self->token_.access_token_},
          {"appkey", self->config_.key()},
          {"appsecret", self->config_.secret()},
          {"tr_id", "FHKST01010200"},
          {"custtype", "P"},
          {"content-type", "application/json; charset=utf-8"},
        };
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

  /**
   * @brief Reads an order book from KIS's numbered fields (`askp1`, `askp_rsqn1` and so on); a level that is not
   *   resting is skipped.
   */
  static Result<DepthSnapshot> parse_depth(InstrumentId instrument, Result<network::HttpResponse> result) {
    if (!result) {
      return Result<DepthSnapshot>(std::move(result.error()));
    }
    if (result.value().result_int() < 200 || result.value().result_int() >= 300) {
      return Result<DepthSnapshot>(kis_http_error(result.value()));
    }
    BrokerError parse_error;
    auto document = broker_detail::parse_object(result.value(), parse_error);
    if (!document) {
      return Result<DepthSnapshot>(std::move(parse_error));
    }
    try {
      if (auto declared = kis_declared_error(*document)) {
        return Result<DepthSnapshot>(std::move(*declared));
      }
      const auto output = document->if_contains("output1");
      if (!output || !output->is_object()) {
        throw std::runtime_error("missing object field: output1");
      }
      const auto& row = output->as_object();

      DepthSnapshot book;
      book.instrument_ = std::move(instrument);
      book.currency_ = Currency::krw();
      for (int level = 1; level <= depth_levels_; ++level) {
        append_level(row, "askp", "askp_rsqn", level, book.asks_);
        append_level(row, "bidp", "bidp_rsqn", level, book.bids_);
      }
      order_depth(book);
      if (const auto hour = row.if_contains("aspr_acpt_hour"); hour && hour->is_string()) {
        const std::string time(hour->as_string());
        Date today{};
        std::string ignored;
        detail::korea_calendar(std::chrono::system_clock::now(), today, ignored);
        book.exchange_time_ = detail::korea_timestamp(compact_date(today), time);
      }
      book.received_at_ = std::chrono::system_clock::now();
      return Result<DepthSnapshot>(std::move(book));
    } catch (const std::exception& exception) {
      BrokerError error;
      error.category_ = ErrorCategory::PROTOCOL;
      error.broker_code_ = "invalid_orderbook_response";
      error.message_ = exception.what();
      return Result<DepthSnapshot>(std::move(error));
    }
  }

  /** @brief How many levels KIS publishes on each side. */
  static constexpr int depth_levels_ = 10;

  /** @brief Appends one numbered level, unless it is not resting. */
  static void append_level(
    const json::object& row, std::string_view price_prefix, std::string_view quantity_prefix, int level,
    std::vector<DepthLevel>& levels
  ) {
    const auto suffix = std::to_string(level);
    const auto price = row.if_contains(std::string(price_prefix) + suffix);
    const auto quantity = row.if_contains(std::string(quantity_prefix) + suffix);
    if (!price || !price->is_string() || !quantity || !quantity->is_string()) {
      return;
    }
    if (const auto read = detail::depth_level(price->as_string(), quantity->as_string())) {
      levels.push_back(*read);
    }
  }

  void start_quote(InstrumentId instrument, QuoteHandler completion) {
    if (instrument.country_ != Country::KR || !broker_detail::valid_symbol(instrument.symbol_)) {
      auto error =
        adapter::local_refusal("invalid_instrument", "KIS quote currently supports Korean equity symbols only");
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

  void start_buying_power(Currency currency, KisAccount account, BuyingPowerHandler completion) {
    auto invalid = validate_account(account);
    if (!invalid && !(currency == Currency::krw())) {
      invalid = adapter::local_refusal(
        "unsupported_currency", "the KIS domestic buying-power inquiry answers in KRW only, not " + currency.str()
      );
    }
    if (invalid) {
      complete_buying_power(std::move(completion), Result<BuyingPower>(std::move(*invalid)));
      return;
    }
    ensure_token(TokenHandler(
      [self = shared_from_this(), account = std::move(account),
        completion = std::move(completion)](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->complete_buying_power(std::move(completion), Result<BuyingPower>(std::move(*token_error)));
          return;
        }
        self->request_buying_power(std::move(account), std::move(completion));
      }
    ));
  }

  void request_buying_power(KisAccount account, BuyingPowerHandler completion) {
    send(
      buying_power_request(config_, token_.access_token_, account),
      [self = shared_from_this(), completion = std::move(completion)](Result<network::HttpResponse> result) mutable {
        net::post(self->strand_, [self, completion = std::move(completion), result = std::move(result)]() mutable {
          self->complete_buying_power(std::move(completion), parse_buying_power(std::move(result)));
        });
      }
    );
  }

  /**
   * @brief Builds the buying-power request: `PDNO` and `ORD_UNPR` are sent empty, which asks KIS for the amount alone,
   *   and CMA and overseas balances are left out.
   */
  static network::HttpRequest buying_power_request(
    const KisConfig& config, std::string_view access_token, const KisAccount& account
  ) {
    network::HttpRequest request;
    request.group_ = network::RateLimitGroup::ACCOUNT;
    request.method_ = http::verb::get;
    request.target_ =
      "/uapi/domestic-stock/v1/trading/inquire-psbl-order"
      "?CANO=" +
      account.account_number_ + "&ACNT_PRDT_CD=" + account.product_code_ +
      "&PDNO=&ORD_UNPR=&ORD_DVSN=01&CMA_EVLU_AMT_ICLD_YN=N&OVRS_ICLD_YN=N";
    request.headers_ = {
      {"authorization", "Bearer " + std::string(access_token)},
      {"appkey", config.key()},
      {"appsecret", config.secret()},
      {"tr_id", config.is_demo_ ? "VTTC8908R" : "TTTC8908R"},
      {"custtype", "P"},
      {"content-type", "application/json; charset=utf-8"},
    };
    return request;
  }

  /** @brief Reads the buying power from `nrcvb_buy_amt`, the amount without credit; `max_buy_amt` includes 미수. */
  static Result<BuyingPower> parse_buying_power(Result<network::HttpResponse> response) {
    auto document = market_document(std::move(response));
    if (!document) {
      return Result<BuyingPower>(std::move(document.error()));
    }
    try {
      const auto output = document.value().if_contains("output");
      if (!output || !output->is_object()) {
        throw std::runtime_error("missing object field: output");
      }
      BuyingPower power;
      power.cash_ = Money{
        Decimal64::parse(broker_detail::json_string(output->as_object(), "nrcvb_buy_amt")),
        Currency::krw(),
      };
      // KIS states no time for the figure.
      power.received_at_ = std::chrono::system_clock::now();
      return Result<BuyingPower>(std::move(power));
    } catch (const std::exception& exception) {
      BrokerError error;
      error.category_ = ErrorCategory::PROTOCOL;
      error.broker_code_ = "invalid_buying_power_response";
      error.message_ = exception.what();
      return Result<BuyingPower>(std::move(error));
    }
  }

  void complete_buying_power(BuyingPowerHandler handler, Result<BuyingPower> result) {
    deliver(std::move(handler), std::move(result));
  }

  void start_holdings(KisAccount account, HoldingsHandler completion) {
    if (auto invalid = validate_account(account)) {
      complete_holdings(std::move(completion), Result<HoldingsSnapshot>(std::move(*invalid)));
      return;
    }

    auto operation = std::make_shared<HoldingsOperation>(std::move(account), std::move(completion));
    ensure_token(TokenHandler([self = shared_from_this(), operation](std::optional<BrokerError> token_error) mutable {
      if (token_error) {
        self->finish_holdings(operation, Result<HoldingsSnapshot>(std::move(*token_error)));
        return;
      }
      self->request_holdings(operation);
    }));
  }

  /**
   * @brief Calls `handler` once the token is valid, requesting one if needed. With a token store an invalid token is an
   *   error: one requested here would bypass the store's lock.
   */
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
    request.target_ = "/oauth2/tokenP";
    request.body_ = config_.to_jsonbody();
    request.headers_.emplace_back("content-type", "application/json");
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
    } else if (result.value().result_int() < 200 || result.value().result_int() >= 300) {
      failure = kis_http_error(result.value());
      failure->category_ = ErrorCategory::AUTHENTICATION;
    } else {
      BrokerError parse_error;
      auto document = broker_detail::parse_object(result.value(), parse_error);
      if (!document) {
        failure = std::move(parse_error);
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
      // The waiters' own requests were never sent.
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

  /** @brief The query naming the market tape and the symbol, for every domestic market-data request. */
  static std::string market_query(const KisConfig& config, const std::string& symbol) {
    return "?FID_COND_MRKT_DIV_CODE=" + std::string(market_division_code(config.market_tape_)) +
      "&FID_INPUT_ISCD=" + broker_detail::query_encode(symbol);
  }

  void request_quote(InstrumentId instrument, QuoteHandler completion) {
    network::HttpRequest request;
    request.group_ = network::RateLimitGroup::MARKET_DATA;
    request.method_ = http::verb::get;
    request.target_ = "/uapi/domestic-stock/v1/quotations/inquire-price" + market_query(config_, instrument.symbol_);
    request.headers_ = {
      {"authorization", "Bearer " + token_.access_token_},
      {"appkey", config_.key()},
      {"appsecret", config_.secret()},
      {"tr_id", "FHKST01010100"},
      {"custtype", "P"},
      {"content-type", "application/json; charset=utf-8"},
    };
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

  void request_holdings(const std::shared_ptr<HoldingsOperation>& operation) {
    auto request = make_holdings_request(
      operation->account_, config_, token_.access_token_, operation->foreign_cursor_, operation->domestic_cursor_,
      operation->page_count_ > 0
    );
    send(std::move(request), [self = shared_from_this(), operation](Result<network::HttpResponse> result) mutable {
      net::post(self->strand_, [self, operation, result = std::move(result)]() mutable {
        self->handle_holdings_page(operation, std::move(result));
      });
    });
  }

  static network::HttpRequest make_holdings_request(
    const KisAccount& account, const KisConfig& config, std::string_view access_token, std::string_view foreign_cursor,
    std::string_view domestic_cursor, bool continuation
  ) {
    network::HttpRequest request;
    request.group_ = network::RateLimitGroup::ACCOUNT;
    request.method_ = http::verb::get;
    request.target_ =
      "/uapi/domestic-stock/v1/trading/inquire-balance"
      "?CANO=" +
      account.account_number_ + "&ACNT_PRDT_CD=" + account.product_code_ +
      "&AFHR_FLPR_YN=Y&OFL_YN=&INQR_DVSN=01&UNPR_DVSN=01&FUND_STTL_ICLD_YN=N"
      "&FNCG_AMT_AUTO_RDPT_YN=N&PRCS_DVSN=00&CTX_AREA_FK100=" +
      broker_detail::query_encode(foreign_cursor) + "&CTX_AREA_NK100=" + broker_detail::query_encode(domestic_cursor);
    request.headers_ = {
      {"authorization", "Bearer " + std::string(access_token)},
      {"appkey", config.key()},
      {"appsecret", config.secret()},
      {"tr_id", config.is_demo_ ? "VTTC8434R" : "TTTC8434R"},
      {"tr_cont", continuation ? "N" : ""},
      {"custtype", "P"},
      {"content-type", "application/json; charset=utf-8"},
    };
    return request;
  }

  static std::optional<BrokerError> append_holdings_page(
    HoldingsSnapshot& snapshot, std::size_t& page_count, std::string& foreign_cursor, std::string& domestic_cursor,
    HoldingsSnapshot page, std::string next_foreign_cursor, std::string next_domestic_cursor, bool has_next
  ) {
    if (has_next) {
      const bool cursor_did_not_advance =
        next_foreign_cursor == foreign_cursor && next_domestic_cursor == domestic_cursor;
      if (
        page_count + 1 >= 100 || (next_foreign_cursor.empty() && next_domestic_cursor.empty()) || cursor_did_not_advance
      ) {
        BrokerError error;
        error.category_ = ErrorCategory::PROTOCOL;
        error.broker_code_ = "invalid_pagination";
        error.message_ = "KIS holdings continuation did not advance";
        return error;
      }
    }

    snapshot.positions_.insert(
      snapshot.positions_.end(), std::make_move_iterator(page.positions_.begin()),
      std::make_move_iterator(page.positions_.end())
    );
    if (!page.totals_.empty()) {
      snapshot.totals_ = std::move(page.totals_);
    }
    ++page_count;
    if (has_next) {
      foreign_cursor = std::move(next_foreign_cursor);
      domestic_cursor = std::move(next_domestic_cursor);
    }
    return std::nullopt;
  }

  void handle_holdings_page(const std::shared_ptr<HoldingsOperation>& operation, Result<network::HttpResponse> result) {
    if (!result) {
      finish_holdings(operation, Result<HoldingsSnapshot>(std::move(result.error())));
      return;
    }

    const auto continuation = result.value().base().find("tr_cont");
    const bool has_next =
      continuation != result.value().base().end() && (continuation->value() == "M" || continuation->value() == "F");
    std::string foreign_cursor;
    std::string domestic_cursor;
    auto page = parse_holdings_page(std::move(result), foreign_cursor, domestic_cursor);
    if (!page) {
      finish_holdings(operation, Result<HoldingsSnapshot>(std::move(page.error())));
      return;
    }

    auto pagination_error = append_holdings_page(
      operation->snapshot_, operation->page_count_, operation->foreign_cursor_, operation->domestic_cursor_,
      std::move(page.value()), std::move(foreign_cursor), std::move(domestic_cursor), has_next
    );
    if (pagination_error) {
      finish_holdings(operation, Result<HoldingsSnapshot>(std::move(*pagination_error)));
      return;
    }

    if (has_next) {
      request_holdings(operation);
      return;
    }

    operation->snapshot_.received_at_ = std::chrono::system_clock::now();
    // KIS does not say whether `ord_psbl_qty` already leaves out resting sells; deducting is the safe side.
    operation->snapshot_.sellable_basis_ = SellableBasis{
      SellableBasis::Coverage::WHOLE_HOLDING,
      SellableBasis::RestingTreatment::DEDUCT,
      false,
    };
    finish_holdings(operation, Result<HoldingsSnapshot>(std::move(operation->snapshot_)));
  }

  static Result<QuoteSnapshot> parse_quote(InstrumentId instrument, Result<network::HttpResponse> result) {
    if (!result) {
      return Result<QuoteSnapshot>(std::move(result.error()));
    }
    if (result.value().result_int() < 200 || result.value().result_int() >= 300) {
      return Result<QuoteSnapshot>(kis_http_error(result.value()));
    }
    BrokerError parse_error;
    auto document = broker_detail::parse_object(result.value(), parse_error);
    if (!document) {
      return Result<QuoteSnapshot>(std::move(parse_error));
    }
    try {
      const auto result_code = broker_detail::json_string(*document, "rt_cd");
      if (result_code != "0") {
        BrokerError error;
        error.category_ = ErrorCategory::PROTOCOL;
        if (const auto code = document->if_contains("msg_cd"); code && code->is_string()) {
          error.broker_code_ = code->as_string().c_str();
        }
        if (const auto message = document->if_contains("msg1"); message && message->is_string()) {
          error.message_ = message->as_string().c_str();
        }
        return Result<QuoteSnapshot>(std::move(error));
      }
      const auto output = document->if_contains("output");
      if (!output || !output->is_object()) {
        throw std::runtime_error("missing object field: output");
      }
      if (
        const auto symbol = output->as_object().if_contains("stck_shrn_iscd");
        symbol && symbol->is_string() && symbol->as_string() != instrument.symbol_
      ) {
        throw std::runtime_error("quote response symbol does not match request");
      }
      QuoteSnapshot quote;
      quote.instrument_ = std::move(instrument);
      quote.last_price_ = Decimal64::parse(broker_detail::json_string(output->as_object(), "stck_prpr"));
      quote.currency_ = Currency::krw();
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

  static Result<HoldingsSnapshot> parse_holdings(Result<network::HttpResponse> result) {
    std::string foreign_cursor;
    std::string domestic_cursor;
    return parse_holdings_page(std::move(result), foreign_cursor, domestic_cursor);
  }

  static Result<HoldingsSnapshot> parse_holdings_page(
    Result<network::HttpResponse> result, std::string& foreign_cursor, std::string& domestic_cursor
  ) {
    if (!result) {
      return Result<HoldingsSnapshot>(std::move(result.error()));
    }
    if (result.value().result_int() < 200 || result.value().result_int() >= 300) {
      return Result<HoldingsSnapshot>(kis_http_error(result.value()));
    }
    BrokerError parse_error;
    auto document = broker_detail::parse_object(result.value(), parse_error);
    if (!document) {
      return Result<HoldingsSnapshot>(std::move(parse_error));
    }
    try {
      const auto result_code = broker_detail::json_string(*document, "rt_cd");
      if (result_code != "0") {
        BrokerError error;
        error.category_ = ErrorCategory::PROTOCOL;
        if (const auto code = document->if_contains("msg_cd"); code && code->is_string()) {
          error.broker_code_ = code->as_string().c_str();
        }
        if (const auto message = document->if_contains("msg1"); message && message->is_string()) {
          error.message_ = message->as_string().c_str();
        }
        return Result<HoldingsSnapshot>(std::move(error));
      }

      const auto positions = document->if_contains("output1");
      const auto summaries = document->if_contains("output2");
      if (!positions || !positions->is_array()) {
        throw std::runtime_error("missing array field: output1");
      }
      if (!summaries || !summaries->is_array()) {
        throw std::runtime_error("missing array field: output2");
      }

      HoldingsSnapshot snapshot;
      for (const auto& value : positions->as_array()) {
        if (!value.is_object()) {
          throw std::runtime_error("output1 item is not an object");
        }
        const auto& output = value.as_object();
        HoldingPosition position;
        position.instrument_ = InstrumentId{
          Country::KR,
          instrument_venue(),
          broker_detail::json_string(output, "pdno"),
        };
        position.name_ = broker_detail::json_string(output, "prdt_name");
        position.quantity_ = Decimal64::parse(broker_detail::json_string(output, "hldg_qty"));
        position.sellable_quantity_ = Decimal64::parse(broker_detail::json_string(output, "ord_psbl_qty"));
        position.average_purchase_price_ = Decimal64::parse(broker_detail::json_string(output, "pchs_avg_pric"));
        position.last_price_ = Decimal64::parse(broker_detail::json_string(output, "prpr"));
        position.purchase_value_ =
          Money{Decimal64::parse(broker_detail::json_string(output, "pchs_amt")), Currency::krw()};
        position.market_value_ =
          Money{Decimal64::parse(broker_detail::json_string(output, "evlu_amt")), Currency::krw()};
        position.unrealized_profit_loss_ =
          Money{Decimal64::parse(broker_detail::json_string(output, "evlu_pfls_amt")), Currency::krw()};
        position.unrealized_return_ =
          broker_detail::percent_to_ratio(broker_detail::json_string(output, "evlu_pfls_rt"));
        snapshot.positions_.push_back(std::move(position));
      }

      if (!summaries->as_array().empty()) {
        const auto& value = summaries->as_array().front();
        if (!value.is_object()) {
          throw std::runtime_error("output2 item is not an object");
        }
        const auto& output = value.as_object();
        snapshot.totals_.push_back(
          HoldingsTotals{
            Currency::krw(),
            Decimal64::parse(broker_detail::json_string(output, "pchs_amt_smtl_amt")),
            Decimal64::parse(broker_detail::json_string(output, "evlu_amt_smtl_amt")),
            Decimal64::parse(broker_detail::json_string(output, "evlu_pfls_smtl_amt")),
          }
        );
      }

      if (const auto value = document->if_contains("ctx_area_fk100"); value && value->is_string()) {
        foreign_cursor = value->as_string().c_str();
      }
      if (const auto value = document->if_contains("ctx_area_nk100"); value && value->is_string()) {
        domestic_cursor = value->as_string().c_str();
      }
      return Result<HoldingsSnapshot>(std::move(snapshot));
    } catch (const std::exception& exception) {
      BrokerError error;
      error.category_ = ErrorCategory::PROTOCOL;
      error.broker_code_ = "invalid_holdings_response";
      error.message_ = exception.what();
      return Result<HoldingsSnapshot>(std::move(error));
    }
  }

  /** @brief One open-order inquiry, over as many pages as it needs. */
  struct OpenOrderOperation {
    KisAccount account_;
    KisOpenOrderPage page_;
    std::string foreign_cursor_;
    std::string domestic_cursor_;
    std::size_t page_count_{0};
    OpenOrderHandler completion_;

    /** @brief Keeps the account and the completion handler. */
    OpenOrderOperation(KisAccount selected_account, OpenOrderHandler selected_completion)
    : account_(std::move(selected_account)), completion_(std::move(selected_completion)) {}
  };

  /** @brief One order-history inquiry, over as many pages as it needs. */
  struct OrderHistoryOperation {
    KisAccount account_;
    KisHistoryRange range_;
    OrderPage page_;
    std::string foreign_cursor_;
    std::string domestic_cursor_;
    std::size_t page_count_{0};
    OrderPageHandler completion_;

    /** @brief Keeps the inquiry's inputs and the completion handler. */
    OrderHistoryOperation(
      KisAccount selected_account, KisHistoryRange selected_range, OrderPageHandler selected_completion
    )
    : account_(std::move(selected_account)), range_(selected_range), completion_(std::move(selected_completion)) {}
  };

  /** @brief Returns an error when the account selector cannot name a KIS account. */
  static std::optional<BrokerError> validate_account(const KisAccount& account) {
    if (
      broker_detail::decimal_digits(account.account_number_, 8) &&
      broker_detail::decimal_digits(account.product_code_, 2)
    ) {
      return std::nullopt;
    }
    return adapter::local_refusal(
      "invalid_account", "KIS account number must contain eight digits and product code two digits"
    );
  }

  /** @brief Returns an error when a quantity is not a positive whole number of shares. */
  static std::optional<BrokerError> validate_quantity(const Decimal64& quantity) {
    if (quantity.coefficient() > 0 && quantity.scale() == 0) {
      return std::nullopt;
    }
    return adapter::local_refusal("invalid_quantity", "KIS order quantity must be a positive whole number of shares");
  }

  /** @brief Returns an error when an order type that needs a price has no usable one, or another type states one. */
  static std::optional<BrokerError> validate_price(OrderType type, const std::optional<Decimal64>& price) {
    // Not `== LIMIT`: 조건부지정가 (`02`) needs a price too.
    if (carries_caller_price(type)) {
      if (!price) {
        return adapter::local_refusal("invalid_price", "KIS order of this price basis requires a price");
      }
      if (price->coefficient() <= 0) {
        return adapter::local_refusal("invalid_price", "KIS order price must be positive");
      }
      if (price->scale() != 0) {
        return adapter::local_refusal("invalid_price", "KIS domestic order price must be a whole number of won");
      }
      return std::nullopt;
    }
    if (price) {
      return adapter::local_refusal(
        "invalid_price",
        "KIS takes no price for this basis; a market, best-limit, primary-limit, "
        "mid-price or closing-price order is priced by the book"
      );
    }
    return std::nullopt;
  }

  /** @brief Returns whether KIS's `CNDT_PRIC` can carry `trigger`: positive, whole won. */
  static bool valid_trigger_value(const Decimal64& trigger) {
    return trigger.coefficient() > 0 && trigger.scale() == 0;
  }

  /**
   * @brief Returns an error when a stop-limit order (`22`) has no usable trigger price, or another type states one. KIS
   *   states no rule for the trigger's direction, so none is checked.
   */
  static std::optional<BrokerError> validate_trigger(OrderType type, const std::optional<Decimal64>& trigger) {
    if (carries_trigger_price(type)) {
      if (!trigger) {
        return adapter::local_refusal(
          "invalid_trigger_price", "a KIS stop-limit order (22) requires a trigger price in CNDT_PRIC"
        );
      }
      if (!valid_trigger_value(*trigger)) {
        return adapter::local_refusal(
          "invalid_trigger_price", "a KIS trigger price must be a positive whole number of won"
        );
      }
      return std::nullopt;
    }
    if (trigger) {
      return adapter::local_refusal(
        "invalid_trigger_price",
        "KIS takes a trigger price only on a stop-limit order (22); on this basis it would be "
        "dropped"
      );
    }
    return std::nullopt;
  }

  /** @brief One `ORD_DVSN` code, the order shape it means, and the venues that offer it, as bits. */
  struct OrderShapeRow {
    const char* code_;
    OrderType type_;
    TimeInForce time_in_force_;
    OrderSession session_;
    unsigned venues_;
    /** @brief Whether the code may be sent; `false` for one only an inquiry reports. */
    bool requestable_;
  };

  static constexpr unsigned kKrx = 1u << 0;
  static constexpr unsigned kNxt = 1u << 1;
  static constexpr unsigned kSor = 1u << 2;

  /**
   * @brief KIS's `ORD_DVSN` codes (API workbook 20260916): those of the order sheet, `주식주문(현금)`, and `07`, which
   *   only the inquiry `주식정정취소가능주문조회` lists.
   */
  static constexpr std::array<OrderShapeRow, 28> kOrderShapes{{
    // Each row: code, type, condition, session, venues, requestable.
    {"00", OrderType::LIMIT, TimeInForce::DAY, OrderSession::REGULAR, kKrx | kNxt | kSor, true},
    {"01", OrderType::MARKET, TimeInForce::DAY, OrderSession::REGULAR, kKrx | kSor, true},
    {"02", OrderType::CONDITIONAL_LIMIT, TimeInForce::DAY, OrderSession::REGULAR, kKrx, true},
    {"03", OrderType::BEST_LIMIT, TimeInForce::DAY, OrderSession::REGULAR, kKrx | kNxt | kSor, true},
    {"04", OrderType::PRIMARY_LIMIT, TimeInForce::DAY, OrderSession::REGULAR, kKrx | kNxt | kSor, true},
    {"05", OrderType::CLOSING_PRICE, TimeInForce::DAY, OrderSession::PRE_MARKET, kKrx, true},
    {"06", OrderType::CLOSING_PRICE, TimeInForce::DAY, OrderSession::AFTER_HOURS, kKrx, true},
    // KIS gives no price rule for 시간외 단일가; a limit order is this library's reading.
    {"07", OrderType::LIMIT, TimeInForce::DAY, OrderSession::AFTER_HOURS_AUCTION, kKrx, false},
    {"11", OrderType::LIMIT, TimeInForce::IMMEDIATE_OR_CANCEL, OrderSession::REGULAR, kKrx | kNxt | kSor, true},
    {"12", OrderType::LIMIT, TimeInForce::FILL_OR_KILL, OrderSession::REGULAR, kKrx | kNxt | kSor, true},
    {"13", OrderType::MARKET, TimeInForce::IMMEDIATE_OR_CANCEL, OrderSession::REGULAR, kKrx | kNxt | kSor, true},
    {"14", OrderType::MARKET, TimeInForce::FILL_OR_KILL, OrderSession::REGULAR, kKrx | kNxt | kSor, true},
    {"15", OrderType::BEST_LIMIT, TimeInForce::IMMEDIATE_OR_CANCEL, OrderSession::REGULAR, kKrx | kNxt | kSor, true},
    {"16", OrderType::BEST_LIMIT, TimeInForce::FILL_OR_KILL, OrderSession::REGULAR, kKrx | kNxt | kSor, true},
    {"21", OrderType::MID_PRICE, TimeInForce::DAY, OrderSession::REGULAR, kKrx | kNxt, true},
    {"22", OrderType::STOP_LIMIT, TimeInForce::DAY, OrderSession::REGULAR, kKrx | kNxt, true},
    {"23", OrderType::MID_PRICE, TimeInForce::IMMEDIATE_OR_CANCEL, OrderSession::REGULAR, kKrx | kNxt, true},
    {"24", OrderType::MID_PRICE, TimeInForce::FILL_OR_KILL, OrderSession::REGULAR, kKrx | kNxt, true},
    {"27", OrderType::LIMIT, TimeInForce::DAY, OrderSession::GTP, kNxt, true},
    {"28", OrderType::BEST_LIMIT, TimeInForce::DAY, OrderSession::GTP, kNxt, true},
    {"29", OrderType::PRIMARY_LIMIT, TimeInForce::DAY, OrderSession::GTP, kNxt, true},
    {"41", OrderType::LIMIT, TimeInForce::DAY, OrderSession::AFTER_MARKET, kKrx, true},
    {"42", OrderType::LIMIT, TimeInForce::IMMEDIATE_OR_CANCEL, OrderSession::AFTER_MARKET, kKrx, true},
    {"43", OrderType::LIMIT, TimeInForce::FILL_OR_KILL, OrderSession::AFTER_MARKET, kKrx, true},
    {"44", OrderType::BEST_LIMIT, TimeInForce::DAY, OrderSession::AFTER_MARKET, kKrx, true},
    {"45", OrderType::BEST_LIMIT, TimeInForce::IMMEDIATE_OR_CANCEL, OrderSession::AFTER_MARKET, kKrx, true},
    {"46", OrderType::BEST_LIMIT, TimeInForce::FILL_OR_KILL, OrderSession::AFTER_MARKET, kKrx, true},
    {"47", OrderType::PRIMARY_LIMIT, TimeInForce::DAY, OrderSession::AFTER_MARKET, kKrx, true},
  }};

  /** @brief The bit of the venue whose codes an order to `venue` takes. */
  static constexpr unsigned venue_bit(Venue venue) {
    switch (venue) {
      case Venue::KRX:
        return kKrx;
      case Venue::NXT:
        return kNxt;
      case Venue::COMBINED:
        return kSor;
      // KIS takes an omitted `EXCG_ID_DVSN_CD` as KRX.
      case Venue::UNSPECIFIED:
        return kKrx;
    }
    return kKrx;
  }

  /** @brief Sets `division` to an order shape's `ORD_DVSN` code at a venue, or returns an error if there is none. */
  static std::optional<BrokerError> order_division(
    OrderType type, TimeInForce time_in_force, OrderSession session, Venue venue, std::string& division
  ) {
    BrokerError error;
    error.category_ = ErrorCategory::INVALID_ARGUMENT;
    error.reached_broker_ = false;
    error.broker_code_ = "unsupported_order";

    const auto* matched = static_cast<const OrderShapeRow*>(nullptr);
    for (const auto& row : kOrderShapes) {
      if (row.type_ == type && row.time_in_force_ == time_in_force && row.session_ == session) {
        matched = &row;
        break;
      }
    }
    if (matched == nullptr) {
      error.message_ = std::string("KIS publishes no order code for this combination of price basis, ") +
        "validity condition and session";
      return error;
    }
    if (!matched->requestable_) {
      error.message_ = std::string("KIS reports order code ") + matched->code_ +
        " on an inquiry but does not publish it as a placeable order";
      return error;
    }
    if ((matched->venues_ & venue_bit(venue)) == 0) {
      error.message_ = std::string("KIS order code ") + matched->code_ + " is not offered at " + exchange_code(venue) +
        "; the venue publishes its own set of order codes";
      return error;
    }
    division = matched->code_;
    return std::nullopt;
  }

  /** @brief Returns whether `order` can name an order to amend: ten digits, and a branch of five digits or none. */
  static bool valid_order_reference(const KisOrderRef& order) {
    if (!broker_detail::decimal_digits(order.order_number_, 10)) {
      return false;
    }
    return order.branch_number_.empty() || broker_detail::decimal_digits(order.branch_number_, 5);
  }

  /** @brief Returns an error when KIS cannot take the order; otherwise sets `division` to its `ORD_DVSN` code. */
  static std::optional<BrokerError> validate_order(
    const KisConfig& config, const OrderRequest& order, std::string& division
  ) {
    if (auto error = unsupported_client_order_id(order)) {
      return error;
    }
    if (auto error = broker_detail::unsupported_order_amount(order)) {
      return error;
    }
    if (order.instrument_.country_ != Country::KR) {
      return adapter::local_refusal("invalid_instrument", "KIS cash orders currently support Korean equities only");
    }
    if (order.instrument_.venue_ != instrument_venue()) {
      return adapter::local_refusal(
        "invalid_instrument",
        "KIS identifies a Korean instrument by its combined venue; set OrderRequest::venue_ to "
        "route the order to a particular exchange instead of naming one on the instrument"
      );
    }
    if (!detail::valid_domestic_symbol(order.instrument_.symbol_)) {
      return adapter::local_refusal(
        "invalid_instrument", "KIS domestic order symbol must contain six letters or digits, or seven for an ETN"
      );
    }
    if (auto error = validate_quantity(order.quantity_)) {
      return error;
    }
    if (auto error = validate_price(order.type_, order.price_)) {
      return error;
    }
    if (auto error = validate_trigger(order.type_, order.trigger_price_)) {
      return error;
    }
    if (auto error = validate_venue(config, order.venue_)) {
      return error;
    }
    return order_division(order.type_, order.time_in_force_, order.session_, order.venue_, division);
  }

  /** @brief Returns an error when KIS cannot take the amendment; otherwise sets `division` to its `ORD_DVSN` code. */
  static std::optional<BrokerError> validate_amendment(
    const KisConfig& config, const KisAmendment& amendment, std::string& division, bool cancel = false
  ) {
    if (auto error = validate_quantity(amendment.quantity_)) {
      return error;
    }
    if (auto error = validate_price(amendment.type_, amendment.price_)) {
      return error;
    }
    // A cancellation passes without a usable trigger, which KIS may not have reported back.
    if (!cancel) {
      if (auto error = validate_trigger(amendment.type_, amendment.trigger_price_)) {
        return error;
      }
    }
    if (auto error = validate_venue(config, amendment.venue_)) {
      return error;
    }
    return order_division(amendment.type_, amendment.time_in_force_, amendment.session_, amendment.venue_, division);
  }

  /** @brief Returns an error when a demo account names a venue other than KRX (`모의투자는 KRX만 가능`). */
  static std::optional<BrokerError> validate_venue(const KisConfig& config, Venue venue) {
    if (!config.is_demo_ || venue == Venue::UNSPECIFIED || venue == Venue::KRX) {
      return std::nullopt;
    }
    return adapter::local_refusal(
      "venue_unavailable",
      "KIS demo accounts trade on KRX only; the requested venue is unavailable on this "
      "configuration"
    );
  }

  /** @brief The `EXCG_ID_DVSN_CD` value to send; empty on a demo account, where the field is omitted. */
  static const char* transmitted_exchange(const KisConfig& config, Venue venue) {
    return config.is_demo_ ? "" : exchange_code(venue);
  }

  /**
   * @brief KIS's `EXCG_ID_DVSN_CD` for a venue: `SOR` for `COMBINED`, and empty for `UNSPECIFIED`, to omit the field,
   *   which KIS reads as KRX.
   */
  static const char* exchange_code(Venue venue) {
    switch (venue) {
      case Venue::KRX:
        return "KRX";
      case Venue::NXT:
        return "NXT";
      case Venue::COMBINED:
        return "SOR";
      case Venue::UNSPECIFIED:
        return "";
    }
    return "";
  }

  /** @brief Builds a cash-order request. */
  static network::HttpRequest make_place_order_request(
    const KisAccount& account, const KisConfig& config, std::string_view access_token, const OrderRequest& order,
    std::string_view division
  ) {
    json::object body{
      {"CANO", account.account_number_},
      {"ACNT_PRDT_CD", account.product_code_},
      {"PDNO", order.instrument_.symbol_},
      {"ORD_DVSN", std::string(division)},
      {"ORD_QTY", order.quantity_.str()},
      {"ORD_UNPR", order.price_ ? order.price_->str() : std::string("0")},
    };
    if (order.trigger_price_) {
      body.emplace("CNDT_PRIC", order.trigger_price_->str());
    }
    if (const auto* exchange = transmitted_exchange(config, order.venue_); *exchange != '\0') {
      body.emplace("EXCG_ID_DVSN_CD", exchange);
    }

    const bool buy = order.side_ == OrderSide::BUY;
    network::HttpRequest request;
    request.group_ = network::RateLimitGroup::TRADING;
    request.method_ = http::verb::post;
    request.target_ = "/uapi/domestic-stock/v1/trading/order-cash";
    request.body_ = json::serialize(body);
    request.headers_ = {
      {"authorization", "Bearer " + std::string(access_token)},
      {"appkey", config.key()},
      {"appsecret", config.secret()},
      {"tr_id", buy ? (config.is_demo_ ? "VTTC0012U" : "TTTC0012U") : (config.is_demo_ ? "VTTC0011U" : "TTTC0011U")},
      {"custtype", "P"},
      {"content-type", "application/json; charset=utf-8"},
    };
    return request;
  }

  /** @brief Builds a modification or cancellation request. */
  static network::HttpRequest make_amend_order_request(
    const KisAccount& account, const KisConfig& config, std::string_view access_token, const KisAmendment& amendment,
    bool cancel, std::string_view division
  ) {
    json::object body{
      {"CANO", account.account_number_},
      {"ACNT_PRDT_CD", account.product_code_},
      {"KRX_FWDG_ORD_ORGNO", amendment.order_.branch_number_},
      {"ORGN_ODNO", amendment.order_.order_number_},
      {"ORD_DVSN", std::string(division)},
      {"RVSE_CNCL_DVSN_CD", cancel ? "02" : "01"},
      {"ORD_QTY", amendment.quantity_.str()},
      {"ORD_UNPR", amendment.price_ ? amendment.price_->str() : std::string("0")},
      {"QTY_ALL_ORD_YN", amendment.all_remaining_ ? "Y" : "N"},
    };
    // On a cancellation the trigger was not checked before; an unusable one is left out.
    if (
      amendment.trigger_price_ && carries_trigger_price(amendment.type_) &&
      valid_trigger_value(*amendment.trigger_price_)
    ) {
      body.emplace("CNDT_PRIC", amendment.trigger_price_->str());
    }
    if (const auto* exchange = transmitted_exchange(config, amendment.venue_); *exchange != '\0') {
      body.emplace("EXCG_ID_DVSN_CD", exchange);
    }

    network::HttpRequest request;
    request.group_ = network::RateLimitGroup::TRADING;
    request.method_ = http::verb::post;
    request.target_ = "/uapi/domestic-stock/v1/trading/order-rvsecncl";
    request.body_ = json::serialize(body);
    request.headers_ = {
      {"authorization", "Bearer " + std::string(access_token)},
      {"appkey", config.key()},
      {"appsecret", config.secret()},
      {"tr_id", config.is_demo_ ? "VTTC0013U" : "TTTC0013U"},
      {"custtype", "P"},
      {"content-type", "application/json; charset=utf-8"},
    };
    return request;
  }

  /**
   * @brief The error of a reply with a failure status, with KIS's own code from its body: KIS answers its per-second
   *   limit (`EGW00201`) with HTTP 500. `classify_rate` marks such a code `RATE_LIMIT`; it is `false` for an order,
   *   which KIS may have processed.
   */
  static BrokerError kis_http_error(const network::HttpResponse& response, bool classify_rate = true) {
    auto error = broker_detail::http_error(response);
    boost::system::error_code ec;
    const auto document = json::parse(response.body(), ec);
    if (ec || !document.is_object()) {
      return error;
    }
    for (const char* field : {"msg_cd", "error_code"}) {
      if (const auto* code = document.as_object().if_contains(field); code && code->is_string()) {
        error.broker_code_ = code->as_string().c_str();
        break;
      }
    }
    if (classify_rate && kis_rate_limit_layer(error.broker_code_) != KisRateLimitLayer::NONE) {
      error.category_ = ErrorCategory::RATE_LIMIT;
    }
    return error;
  }

  /** @brief The failure KIS states in a reply whose `rt_cd` is not `0`, or nothing. */
  static std::optional<BrokerError> kis_declared_error(const json::object& document) {
    if (broker_detail::json_string(document, "rt_cd") == "0") {
      return std::nullopt;
    }
    BrokerError error;
    error.category_ = ErrorCategory::PROTOCOL;
    if (const auto code = document.if_contains("msg_cd"); code && code->is_string()) {
      error.broker_code_ = code->as_string().c_str();
    }
    if (const auto message = document.if_contains("msg1"); message && message->is_string()) {
      error.message_ = message->as_string().c_str();
    }

    // KIS states a rate limit in the body, not as HTTP 429 with `Retry-After`.
    if (kis_rate_limit_layer(error.broker_code_) != KisRateLimitLayer::NONE) {
      error.category_ = ErrorCategory::RATE_LIMIT;
    }
    return error;
  }

  /**
   * @brief Sends a request that carries the access token, and forgets that token if KIS refuses it; the request is not
   *   sent again.
   */
  template <typename Handler>
  void send(network::HttpRequest request, Handler handler) {
    std::string authorization;
    for (const auto& [name, value] : request.headers_) {
      if (name == "authorization") {
        authorization = value;
      }
    }
    http_->async_request(
      std::move(request),
      [self = shared_from_this(), authorization = std::move(authorization),
        handler = std::move(handler)](Result<network::HttpResponse> result) mutable {
        if (result && refuses_token(result.value())) {
          // Queued before the handler runs: the next operation starts with a post, so it finds the token gone.
          net::post(self->strand_, [self, authorization = std::move(authorization)] {
            self->forget_refused_token(authorization);
          });
        }
        std::move(handler)(std::move(result));
      }
    );
  }

  /** @brief Returns whether a reply states `EGW00121` (invalid token) or `EGW00123` (expired token). */
  static bool refuses_token(const network::HttpResponse& response) {
    const auto& body = response.body();
    if (body.find("EGW0012") == std::string::npos && body.find('\\') == std::string::npos) {
      return false;
    }
    boost::system::error_code ec;
    const auto document = json::parse(body, ec);
    if (ec || !document.is_object()) {
      return false;
    }
    for (const char* field : {"msg_cd", "error_code"}) {
      if (const auto* code = document.as_object().if_contains(field); code && code->is_string()) {
        return code->as_string() == "EGW00121" || code->as_string() == "EGW00123";
      }
    }
    return false;
  }

  /** @brief Forgets the held token if `authorization`, a refused request's header, carries it; a newer one is kept. */
  void forget_refused_token(const std::string& authorization) {
    if (!token_.access_token_.empty() && authorization == "Bearer " + token_.access_token_) {
      token_ = KisRest{};
    }
  }

  /** @brief The order instruction a reply answers. */
  enum class OrderOperation { UNCLASSIFIED, PLACE, AMEND, CANCEL };

  /** @brief Returns whether a field is absent or an empty string. */
  static bool absent_or_empty(const json::object& object, std::string_view key) {
    const auto value = object.if_contains(key);
    return !value || (value->is_string() && value->as_string().empty());
  }

  /**
   * @brief The `rt_cd` seen with a refusal code, or nothing for one not seen from that server. Demo: `40240000` nothing
   *   held to sell, `40570000` market not open, `40580000` market closed, `40330000` nothing left to cancel. Real:
   *   `APBK3061` after-market order types only.
   */
  static std::optional<std::string_view> recognized_refusal_status(
    OrderOperation operation, std::string_view code, bool demo
  ) {
    if (!demo) {
      if (operation == OrderOperation::PLACE && code == "APBK3061") {
        return std::string_view("7");
      }
      return std::nullopt;
    }
    if (operation == OrderOperation::PLACE && (code == "40240000" || code == "40570000" || code == "40580000")) {
      return std::string_view("1");
    }
    if (operation == OrderOperation::CANCEL && code == "40330000") {
      return std::string_view("1");
    }
    return std::nullopt;
  }

  /**
   * @brief The refusal a cash-order reply states, `INVALID_ARGUMENT` with `reached_broker_` set; nothing unless its
   *   code is a recognized one and it carries no acknowledgement field.
   */
  static std::optional<BrokerError> kis_recognized_refusal(
    int http_status, const json::object& document, OrderOperation operation, bool demo
  ) {
    if (http_status != 200) {
      return std::nullopt;
    }
    const auto status = document.if_contains("rt_cd");
    const auto code = document.if_contains("msg_cd");
    const auto message = document.if_contains("msg1");
    if (!code || !code->is_string()) {
      return std::nullopt;
    }
    const auto expected = recognized_refusal_status(operation, std::string_view(code->as_string()), demo);
    if (
      !expected || !status || !status->is_string() || std::string_view(status->as_string()) != *expected || !message ||
      !message->is_string() || message->as_string().empty()
    ) {
      return std::nullopt;
    }
    const std::string stated(code->as_string());
    const char* name = operation == OrderOperation::PLACE ? "placement" : "cancellation";
    if (const auto output = document.if_contains("output")) {
      if (!output->is_object()) {
        return std::nullopt;
      }
      for (const char* field : {"ODNO", "KRX_FWDG_ORD_ORGNO", "ORD_TMD"}) {
        if (!absent_or_empty(output->as_object(), field)) {
          return std::nullopt;
        }
      }
    }
    BrokerError error;
    error.category_ = ErrorCategory::INVALID_ARGUMENT;
    error.reached_broker_ = true;
    error.http_status_ = http_status;
    error.broker_code_ = stated;
    error.message_ = std::string(message->as_string()) + " (recognized refusal: KIS " + (demo ? "demo" : "real") +
      ", cash " + name + ", " + stated + ")";
    return error;
  }

  /** @brief Reads an order reply's acknowledgement; no refusal is recognized without `operation`. */
  static Result<KisOrderAck> parse_order_ack(
    Result<network::HttpResponse> result, OrderOperation operation = OrderOperation::UNCLASSIFIED, bool demo = false
  ) {
    if (!result) {
      return Result<KisOrderAck>(std::move(result.error()));
    }
    if (result.value().result_int() < 200 || result.value().result_int() >= 300) {
      return Result<KisOrderAck>(kis_http_error(result.value(), /*classify_rate=*/false));
    }
    BrokerError parse_error;
    auto document = broker_detail::parse_object(result.value(), parse_error);
    if (!document) {
      return Result<KisOrderAck>(std::move(parse_error));
    }
    try {
      if (auto refused = kis_recognized_refusal(result.value().result_int(), *document, operation, demo)) {
        return Result<KisOrderAck>(std::move(*refused));
      }
      if (auto declared = kis_declared_error(*document)) {
        return Result<KisOrderAck>(std::move(*declared));
      }
      const auto output = document->if_contains("output");
      if (!output || !output->is_object()) {
        throw std::runtime_error("missing object field: output");
      }
      const auto& fields = output->as_object();

      KisOrderAck ack;
      ack.order_.branch_number_ = broker_detail::json_string(fields, "KRX_FWDG_ORD_ORGNO");
      ack.order_.order_number_ = broker_detail::json_string(fields, "ODNO");
      ack.broker_order_time_ = broker_detail::json_string(fields, "ORD_TMD");
      ack.ack_.order_id_ = ack.order_.order_number_;
      ack.ack_.accepted_at_ = std::chrono::system_clock::now();
      return Result<KisOrderAck>(std::move(ack));
    } catch (const std::exception& exception) {
      BrokerError error;
      error.category_ = ErrorCategory::PROTOCOL;
      error.broker_code_ = "invalid_order_response";
      error.message_ = exception.what();
      return Result<KisOrderAck>(std::move(error));
    }
  }

  /** @brief Validates and starts a cash order. */
  void start_place_order(KisAccount account, OrderRequest order, OrderAckHandler completion) {
    std::string division;
    auto invalid = validate_account(account);
    if (!invalid) {
      invalid = validate_order(config_, order, division);
    }
    if (invalid) {
      complete_order_ack(std::move(completion), Result<KisOrderAck>(std::move(*invalid)));
      return;
    }

    ensure_token(TokenHandler(
      [self = shared_from_this(), account = std::move(account), order = std::move(order),
        division = std::move(division),
        completion = std::move(completion)](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->complete_order_ack(std::move(completion), Result<KisOrderAck>(std::move(*token_error)));
          return;
        }
        auto request = make_place_order_request(account, self->config_, self->token_.access_token_, order, division);
        self->request_order_ack(std::move(request), OrderOperation::PLACE, std::move(completion));
      }
    ));
  }

  /** @brief Validates and starts a modification or cancellation. */
  void start_amend_order(KisAccount account, KisAmendment amendment, bool cancel, OrderAckHandler completion) {
    std::string division;
    auto invalid = validate_account(account);
    if (!invalid && !valid_order_reference(amendment.order_)) {
      invalid = adapter::local_refusal(
        "invalid_order_reference",
        "KIS amendment requires a ten-digit order number and an empty or "
        "five-digit branch number"
      );
    }
    if (!invalid) {
      invalid = validate_amendment(config_, amendment, division, cancel);
    }
    if (invalid) {
      complete_order_ack(std::move(completion), Result<KisOrderAck>(std::move(*invalid)));
      return;
    }

    ensure_token(TokenHandler(
      [self = shared_from_this(), account = std::move(account), amendment = std::move(amendment), cancel,
        division = std::move(division),
        completion = std::move(completion)](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->complete_order_ack(std::move(completion), Result<KisOrderAck>(std::move(*token_error)));
          return;
        }
        auto request =
          make_amend_order_request(account, self->config_, self->token_.access_token_, amendment, cancel, division);
        self->request_order_ack(
          std::move(request), cancel ? OrderOperation::CANCEL : OrderOperation::AMEND, std::move(completion)
        );
      }
    ));
  }

  /** @brief Sends an order request and delivers its acknowledgement. */
  void request_order_ack(network::HttpRequest request, OrderOperation operation, OrderAckHandler completion) {
    send(
      std::move(request),
      [self = shared_from_this(), operation, demo = config_.is_demo_,
        completion = std::move(completion)](Result<network::HttpResponse> result) mutable {
        net::post(
          self->strand_,
          [self, operation, demo, completion = std::move(completion), result = std::move(result)]() mutable {
            self->complete_order_ack(std::move(completion), parse_order_ack(std::move(result), operation, demo));
          }
        );
      }
    );
  }

  /** @brief Validates and starts an open-order inquiry. */
  void start_open_orders(KisAccount account, OpenOrderHandler completion) {
    auto invalid = validate_account(account);
    if (invalid) {
      complete_open_orders(std::move(completion), Result<KisOpenOrderPage>(std::move(*invalid)));
      return;
    }

    auto operation = std::make_shared<OpenOrderOperation>(std::move(account), std::move(completion));
    ensure_token(TokenHandler([self = shared_from_this(), operation](std::optional<BrokerError> token_error) mutable {
      if (token_error) {
        self->complete_open_orders(
          std::move(operation->completion_), Result<KisOpenOrderPage>(std::move(*token_error))
        );
        return;
      }
      self->request_open_orders(operation);
    }));
  }

  /** @brief Builds the request for one page of open orders. */
  static network::HttpRequest make_open_orders_request(
    const KisAccount& account, const KisConfig& config, std::string_view access_token, std::string_view foreign_cursor,
    std::string_view domestic_cursor, bool continuation
  ) {
    if (config.is_demo_) {
      // Demo has no `TTTC0084R`: today's unfilled orders (`CCLD_DVSN=02`) from the daily inquiry.
      const auto today = today_in_seoul();
      return make_order_history_request(
        account, config, access_token, KisHistoryRange{today, today}, foreign_cursor, domestic_cursor, continuation,
        "02"
      );
    }
    network::HttpRequest request;
    request.group_ = network::RateLimitGroup::ACCOUNT;
    request.method_ = http::verb::get;
    request.target_ =
      "/uapi/domestic-stock/v1/trading/inquire-psbl-rvsecncl"
      "?CANO=" +
      account.account_number_ + "&ACNT_PRDT_CD=" + account.product_code_ +
      "&INQR_DVSN_1=0&INQR_DVSN_2=0&CTX_AREA_FK100=" + broker_detail::query_encode(foreign_cursor) +
      "&CTX_AREA_NK100=" + broker_detail::query_encode(domestic_cursor);
    request.headers_ = {
      {"authorization", "Bearer " + std::string(access_token)},
      {"appkey", config.key()},
      {"appsecret", config.secret()},
      {"tr_id", "TTTC0084R"},
      {"tr_cont", continuation ? "N" : ""},
      {"custtype", "P"},
      {"content-type", "application/json; charset=utf-8"},
    };
    return request;
  }

  /** @brief Requests the next page of open orders. */
  void request_open_orders(const std::shared_ptr<OpenOrderOperation>& operation) {
    auto request = make_open_orders_request(
      operation->account_, config_, token_.access_token_, operation->foreign_cursor_, operation->domestic_cursor_,
      operation->page_count_ > 0
    );
    send(std::move(request), [self = shared_from_this(), operation](Result<network::HttpResponse> result) mutable {
      net::post(self->strand_, [self, operation, result = std::move(result)]() mutable {
        self->handle_open_orders_page(operation, std::move(result));
      });
    });
  }

  /** @brief Adds one page of open orders, then asks for the next or finishes. */
  void handle_open_orders_page(
    const std::shared_ptr<OpenOrderOperation>& operation, Result<network::HttpResponse> result
  ) {
    if (!result) {
      complete_open_orders(std::move(operation->completion_), Result<KisOpenOrderPage>(std::move(result.error())));
      return;
    }

    const bool has_next = continuation_pending(result.value());
    std::string foreign_cursor;
    std::string domestic_cursor;
    auto page = parse_open_orders_page(std::move(result), foreign_cursor, domestic_cursor, config_.is_demo_);
    if (!page) {
      complete_open_orders(std::move(operation->completion_), Result<KisOpenOrderPage>(std::move(page.error())));
      return;
    }

    auto pagination_error = advance_cursors(
      operation->page_count_, operation->foreign_cursor_, operation->domestic_cursor_, std::move(foreign_cursor),
      std::move(domestic_cursor), has_next, "KIS modifiable-order continuation did not advance"
    );
    if (pagination_error) {
      complete_open_orders(std::move(operation->completion_), Result<KisOpenOrderPage>(std::move(*pagination_error)));
      return;
    }

    operation->page_.orders_.insert(
      operation->page_.orders_.end(), std::make_move_iterator(page.value().orders_.begin()),
      std::make_move_iterator(page.value().orders_.end())
    );
    if (has_next) {
      request_open_orders(operation);
      return;
    }

    operation->page_.received_at_ = std::chrono::system_clock::now();
    complete_open_orders(std::move(operation->completion_), Result<KisOpenOrderPage>(std::move(operation->page_)));
  }

  /** @brief Reads one page of open orders and its cursors; on demo, from a daily order inquiry's reply. */
  static Result<KisOpenOrderPage> parse_open_orders_page(
    Result<network::HttpResponse> result, std::string& foreign_cursor, std::string& domestic_cursor, bool demo = false
  ) {
    if (!result) {
      return Result<KisOpenOrderPage>(std::move(result.error()));
    }
    if (result.value().result_int() < 200 || result.value().result_int() >= 300) {
      return Result<KisOpenOrderPage>(kis_http_error(result.value()));
    }
    BrokerError parse_error;
    auto document = broker_detail::parse_object(result.value(), parse_error);
    if (!document) {
      return Result<KisOpenOrderPage>(std::move(parse_error));
    }
    try {
      if (auto declared = kis_declared_error(*document)) {
        return Result<KisOpenOrderPage>(std::move(*declared));
      }
      if (demo) {
        auto page = open_orders_from_history(*document);
        read_cursors(*document, foreign_cursor, domestic_cursor);
        return Result<KisOpenOrderPage>(std::move(page));
      }
      const auto rows = document->if_contains("output");
      if (!rows || !rows->is_array()) {
        throw std::runtime_error("missing array field: output");
      }

      KisOpenOrderPage page;
      for (const auto& value : rows->as_array()) {
        if (!value.is_object()) {
          throw std::runtime_error("output item is not an object");
        }
        const auto& row = value.as_object();

        KisOpenOrder open_order;
        open_order.order_ref_.branch_number_ = broker_detail::json_string(row, "ord_gno_brno");
        open_order.order_ref_.order_number_ = broker_detail::json_string(row, "odno");
        open_order.original_order_.branch_number_ = open_order.order_ref_.branch_number_;
        open_order.original_order_.order_number_ = broker_detail::json_string(row, "orgn_odno");
        open_order.amendable_quantity_ = Decimal64::parse(broker_detail::json_string(row, "psbl_qty"));
        if (const auto* released = row.if_contains("stpm_efct_occr_yn"); released != nullptr && released->is_string()) {
          open_order.stop_released_ = std::string(released->get_string());
        }

        auto& order = open_order.order_;
        order.order_id_ = open_order.order_ref_.order_number_;
        order.instrument_ = InstrumentId{
          Country::KR,
          instrument_venue(),
          broker_detail::json_string(row, "pdno"),
        };
        order.venue_ = reported_venue(row);
        order.name_ = broker_detail::json_string(row, "prdt_name");
        order.side_ = normalized_order_side(broker_detail::json_string(row, "sll_buy_dvsn_cd"));
        apply_order_shape(broker_detail::json_string(row, "ord_dvsn_cd"), order);
        order.quantity_ = Decimal64::parse(broker_detail::json_string(row, "ord_qty"));
        if (carries_caller_price(order.type_)) {
          order.price_ = Decimal64::parse(broker_detail::json_string(row, "ord_unpr"));
        }
        order.trigger_price_ = reported_trigger(row);
        order.currency_ = Currency::krw();
        order.execution_.filled_quantity_ = Decimal64::parse(broker_detail::json_string(row, "tot_ccld_qty"));
        order.execution_.filled_amount_ =
          Money{Decimal64::parse(broker_detail::json_string(row, "tot_ccld_amt")), Currency::krw()};
        order.status_ =
          order.execution_.filled_quantity_.coefficient() > 0 ? OrderStatus::PARTIAL_FILLED : OrderStatus::PENDING;
        page.orders_.push_back(std::move(open_order));
      }

      read_cursors(*document, foreign_cursor, domestic_cursor);
      return Result<KisOpenOrderPage>(std::move(page));
    } catch (const std::exception& exception) {
      BrokerError error;
      error.category_ = ErrorCategory::PROTOCOL;
      error.broker_code_ = "invalid_open_order_response";
      error.message_ = exception.what();
      return Result<KisOpenOrderPage>(std::move(error));
    }
  }

  /** @brief Validates and starts an order-history inquiry. */
  void start_order_history(KisAccount account, KisHistoryRange range, OrderPageHandler completion) {
    auto invalid = validate_account(account);
    if (!invalid && (!is_valid_date(range.from_) || !is_valid_date(range.to_) || range.to_ < range.from_)) {
      invalid =
        adapter::local_refusal("invalid_date_range", "KIS order history requires a valid inclusive calendar range");
    }
    if (invalid) {
      complete_order_page(std::move(completion), Result<OrderPage>(std::move(*invalid)));
      return;
    }

    auto operation = std::make_shared<OrderHistoryOperation>(std::move(account), range, std::move(completion));
    ensure_token(TokenHandler([self = shared_from_this(), operation](std::optional<BrokerError> token_error) mutable {
      if (token_error) {
        self->complete_order_page(std::move(operation->completion_), Result<OrderPage>(std::move(*token_error)));
        return;
      }
      self->request_order_history(operation);
    }));
  }

  /** @brief Builds the request for one page of order history. */
  static network::HttpRequest make_order_history_request(
    const KisAccount& account, const KisConfig& config, std::string_view access_token, const KisHistoryRange& range,
    std::string_view foreign_cursor, std::string_view domestic_cursor, bool continuation,
    std::string_view executions = "00"
  ) {
    network::HttpRequest request;
    request.group_ = network::RateLimitGroup::ACCOUNT;
    request.method_ = http::verb::get;
    request.target_ =
      "/uapi/domestic-stock/v1/trading/inquire-daily-ccld"
      "?CANO=" +
      account.account_number_ + "&ACNT_PRDT_CD=" + account.product_code_ +
      "&INQR_STRT_DT=" + compact_date(range.from_) + "&INQR_END_DT=" + compact_date(range.to_) +
      "&SLL_BUY_DVSN_CD=00&PDNO=&ORD_GNO_BRNO=&ODNO=&CCLD_DVSN=" + std::string(executions) +
      "&INQR_DVSN=00"
      "&INQR_DVSN_1=&INQR_DVSN_3=00&EXCG_ID_DVSN_CD=" +
      (config.is_demo_ ? "KRX" : "ALL") + "&CTX_AREA_FK100=" + broker_detail::query_encode(foreign_cursor) +
      "&CTX_AREA_NK100=" + broker_detail::query_encode(domestic_cursor);
    request.headers_ = {
      {"authorization", "Bearer " + std::string(access_token)},
      {"appkey", config.key()},
      {"appsecret", config.secret()},
      {"tr_id", config.is_demo_ ? "VTTC0081R" : "TTTC0081R"},
      {"tr_cont", continuation ? "N" : ""},
      {"custtype", "P"},
      {"content-type", "application/json; charset=utf-8"},
    };
    return request;
  }

  /** @brief Requests the next page of order history. */
  void request_order_history(const std::shared_ptr<OrderHistoryOperation>& operation) {
    auto request = make_order_history_request(
      operation->account_, config_, token_.access_token_, operation->range_, operation->foreign_cursor_,
      operation->domestic_cursor_, operation->page_count_ > 0
    );
    send(std::move(request), [self = shared_from_this(), operation](Result<network::HttpResponse> result) mutable {
      net::post(self->strand_, [self, operation, result = std::move(result)]() mutable {
        self->handle_order_history_page(operation, std::move(result));
      });
    });
  }

  /** @brief Adds one page of order history, then asks for the next or finishes. */
  void handle_order_history_page(
    const std::shared_ptr<OrderHistoryOperation>& operation, Result<network::HttpResponse> result
  ) {
    if (!result) {
      complete_order_page(std::move(operation->completion_), Result<OrderPage>(std::move(result.error())));
      return;
    }

    const bool has_next = continuation_pending(result.value());
    std::string foreign_cursor;
    std::string domestic_cursor;
    auto page = parse_order_history_page(std::move(result), foreign_cursor, domestic_cursor);
    if (!page) {
      complete_order_page(std::move(operation->completion_), Result<OrderPage>(std::move(page.error())));
      return;
    }

    auto pagination_error = advance_cursors(
      operation->page_count_, operation->foreign_cursor_, operation->domestic_cursor_, std::move(foreign_cursor),
      std::move(domestic_cursor), has_next, "KIS order-history continuation did not advance"
    );
    if (pagination_error) {
      complete_order_page(std::move(operation->completion_), Result<OrderPage>(std::move(*pagination_error)));
      return;
    }

    operation->page_.orders_.insert(
      operation->page_.orders_.end(), std::make_move_iterator(page.value().orders_.begin()),
      std::make_move_iterator(page.value().orders_.end())
    );
    if (has_next) {
      request_order_history(operation);
      return;
    }

    operation->page_.received_at_ = std::chrono::system_clock::now();
    complete_order_page(std::move(operation->completion_), Result<OrderPage>(std::move(operation->page_)));
  }

  /** @brief The order one row of the daily order inquiry describes. */
  static OrderSnapshot history_row_snapshot(const json::object& row) {
    OrderSnapshot order;
    order.order_id_ = broker_detail::json_string(row, "odno");
    order.instrument_ = InstrumentId{
      Country::KR,
      instrument_venue(),
      broker_detail::json_string(row, "pdno"),
    };
    order.venue_ = reported_venue(row);
    order.name_ = broker_detail::json_string(row, "prdt_name");
    order.side_ = normalized_order_side(broker_detail::json_string(row, "sll_buy_dvsn_cd"));
    apply_order_shape(broker_detail::json_string(row, "ord_dvsn_cd"), order);
    order.quantity_ = Decimal64::parse(broker_detail::json_string(row, "ord_qty"));
    if (carries_caller_price(order.type_)) {
      order.price_ = Decimal64::parse(broker_detail::json_string(row, "ord_unpr"));
    }
    order.trigger_price_ = reported_trigger(row);
    order.currency_ = Currency::krw();
    order.ordered_at_ =
      detail::korea_timestamp(broker_detail::json_string(row, "ord_dt"), broker_detail::json_string(row, "ord_tmd"));

    const auto filled = Decimal64::parse(broker_detail::json_string(row, "tot_ccld_qty"));
    const auto remaining = Decimal64::parse(broker_detail::json_string(row, "rmn_qty"));
    const auto rejected = Decimal64::parse(broker_detail::json_string(row, "rjct_qty"));
    const bool canceled = broker_detail::json_string(row, "cncl_yn") == "Y";

    order.execution_.filled_quantity_ = filled;
    order.execution_.filled_amount_ =
      Money{Decimal64::parse(broker_detail::json_string(row, "tot_ccld_amt")), Currency::krw()};
    if (const auto average = Decimal64::parse(broker_detail::json_string(row, "avg_prvs")); average.coefficient() > 0) {
      order.execution_.average_filled_price_ = average;
    }
    order.status_ = derive_order_status(order.quantity_, filled, remaining, rejected, canceled);
    return order;
  }

  /** @brief Reads each daily-inquiry row with a remaining quantity as an open order, for demo. */
  static KisOpenOrderPage open_orders_from_history(const json::object& document) {
    const auto rows = document.if_contains("output1");
    if (!rows || !rows->is_array()) {
      throw std::runtime_error("missing array field: output1");
    }
    KisOpenOrderPage page;
    for (const auto& value : rows->as_array()) {
      if (!value.is_object()) {
        throw std::runtime_error("output1 item is not an object");
      }
      const auto& row = value.as_object();
      // Not `cncl_yn`: on demo an ended order keeps `N`, and `Y` marks the cancel request's own row.
      const auto remaining = Decimal64::parse(broker_detail::json_string(row, "rmn_qty"));
      if (remaining.coefficient() <= 0) {
        continue;
      }
      KisOpenOrder open_order;
      open_order.order_ref_.branch_number_ = broker_detail::json_string(row, "ord_gno_brno");
      open_order.order_ref_.order_number_ = broker_detail::json_string(row, "odno");
      open_order.original_order_.branch_number_ = open_order.order_ref_.branch_number_;
      // All zeros (`0000000000`) for an order that amends nothing, not empty (observed on demo).
      open_order.original_order_.order_number_ = broker_detail::json_string(row, "orgn_odno");
      open_order.amendable_quantity_ = remaining;
      open_order.order_ = history_row_snapshot(row);
      open_order.order_.status_ = open_order.order_.execution_.filled_quantity_.coefficient() > 0 ?
        OrderStatus::PARTIAL_FILLED :
        OrderStatus::PENDING;
      page.orders_.push_back(std::move(open_order));
    }
    return page;
  }

  /** @brief Reads one page of order history and its cursors. */
  static Result<OrderPage> parse_order_history_page(
    Result<network::HttpResponse> result, std::string& foreign_cursor, std::string& domestic_cursor
  ) {
    if (!result) {
      return Result<OrderPage>(std::move(result.error()));
    }
    if (result.value().result_int() < 200 || result.value().result_int() >= 300) {
      return Result<OrderPage>(kis_http_error(result.value()));
    }
    BrokerError parse_error;
    auto document = broker_detail::parse_object(result.value(), parse_error);
    if (!document) {
      return Result<OrderPage>(std::move(parse_error));
    }
    try {
      if (auto declared = kis_declared_error(*document)) {
        return Result<OrderPage>(std::move(*declared));
      }
      const auto rows = document->if_contains("output1");
      if (!rows || !rows->is_array()) {
        throw std::runtime_error("missing array field: output1");
      }

      OrderPage page;
      for (const auto& value : rows->as_array()) {
        if (!value.is_object()) {
          throw std::runtime_error("output1 item is not an object");
        }
        page.orders_.push_back(history_row_snapshot(value.as_object()));
      }

      read_cursors(*document, foreign_cursor, domestic_cursor);
      return Result<OrderPage>(std::move(page));
    } catch (const std::exception& exception) {
      BrokerError error;
      error.category_ = ErrorCategory::PROTOCOL;
      error.broker_code_ = "invalid_order_history_response";
      error.message_ = exception.what();
      return Result<OrderPage>(std::move(error));
    }
  }

  /** @brief Derives an order's status from its quantities and cancellation flag: KIS's daily inquiry has none. */
  static OrderStatus derive_order_status(
    const Decimal64& ordered, const Decimal64& filled, const Decimal64& remaining, const Decimal64& rejected,
    bool canceled
  ) {
    if (rejected.coefficient() > 0 && filled.coefficient() == 0) {
      return OrderStatus::REJECTED;
    }
    if (canceled) {
      return OrderStatus::CANCELED;
    }
    // On demo a cancelled order and an amended original drop to `rmn_qty` 0 and keep `cncl_yn` `N`.
    if (remaining.coefficient() == 0 && !(filled == ordered)) {
      return OrderStatus::CANCELED;
    }
    if (filled.coefficient() == 0) {
      return OrderStatus::PENDING;
    }
    return filled == ordered ? OrderStatus::FILLED : OrderStatus::PARTIAL_FILLED;
  }

  /**
   * @brief Sets an order's type, condition and session from its `ORD_DVSN` code, and keeps the code; an unknown code
   *   leaves all three `UNKNOWN`.
   */
  static void apply_order_shape(std::string_view division, OrderSnapshot& order) {
    if (const auto code = Code<8>::try_make(division)) {
      order.shape_code_ = *code;
    }
    for (const auto& row : kOrderShapes) {
      if (division == row.code_) {
        order.type_ = row.type_;
        order.time_in_force_ = row.time_in_force_;
        order.session_ = row.session_;
        return;
      }
    }
    order.type_ = OrderType::UNKNOWN;
    order.time_in_force_ = TimeInForce::UNKNOWN;
    order.session_ = OrderSession::UNKNOWN;
  }

  /** @brief The venue of every KIS instrument, the same for holdings and orders so that they match. */
  static constexpr Venue instrument_venue() {
    return Venue::COMBINED;
  }

  /** @brief A row's trigger price (`stpm_cndt_pric`), whatever its type; nothing if missing, zero or unreadable. */
  static std::optional<Decimal64> reported_trigger(const json::object& row) {
    const auto* value = row.if_contains("stpm_cndt_pric");
    if (value == nullptr || !value->is_string()) {
      return std::nullopt;
    }
    try {
      const auto trigger = Decimal64::parse(value->get_string());
      if (trigger.coefficient() > 0) {
        return trigger;
      }
    } catch (const std::exception&) {
      // Unreadable: not reported.
    }
    return std::nullopt;
  }

  /** @brief The venue an order was routed to, or `UNSPECIFIED` when the row states none. */
  static Venue reported_venue(const json::object& row) {
    // The workbook spells it `excg_id_dvsn_Cd` for 주식일별주문체결조회 only, perhaps a typo, so both are read.
    for (const auto* key : {"excg_id_dvsn_cd", "excg_id_dvsn_Cd"}) {
      const auto* value = row.if_contains(key);
      if (value != nullptr && value->is_string()) {
        return normalized_venue(value->get_string());
      }
    }
    return Venue::UNSPECIFIED;
  }

  /** @brief Maps KIS's `excg_id_dvsn_cd` to a venue; an unknown one is `UNSPECIFIED`. */
  static Venue normalized_venue(std::string_view code) {
    if (code == "KRX") {
      return Venue::KRX;
    }
    if (code == "NXT") {
      return Venue::NXT;
    }
    if (code == "SOR") {
      return Venue::COMBINED;
    }
    return Venue::UNSPECIFIED;
  }

  /** @brief Maps KIS's side code; throws on an unknown one. */
  static OrderSide normalized_order_side(std::string_view code) {
    if (code == "01") {
      return OrderSide::SELL;
    }
    if (code == "02") {
      return OrderSide::BUY;
    }
    throw std::runtime_error("invalid KIS order side code");
  }

  /** @brief Returns whether the reply's `tr_cont` header announces another page. */
  static bool continuation_pending(const network::HttpResponse& response) {
    const auto continuation = response.base().find("tr_cont");
    return continuation != response.base().end() && (continuation->value() == "M" || continuation->value() == "F");
  }

  /** @brief Copies KIS's continuation cursors out of a reply. */
  static void read_cursors(const json::object& document, std::string& foreign_cursor, std::string& domestic_cursor) {
    if (const auto value = document.if_contains("ctx_area_fk100"); value && value->is_string()) {
      foreign_cursor = value->as_string().c_str();
    }
    if (const auto value = document.if_contains("ctx_area_nk100"); value && value->is_string()) {
      domestic_cursor = value->as_string().c_str();
    }
  }

  /** @brief Moves to the next page's cursors; empty or unchanged ones, or too many pages, are a `PROTOCOL` error. */
  static std::optional<BrokerError> advance_cursors(
    std::size_t& page_count, std::string& foreign_cursor, std::string& domestic_cursor, std::string next_foreign_cursor,
    std::string next_domestic_cursor, bool has_next, std::string_view message
  ) {
    if (has_next) {
      const bool cursor_did_not_advance =
        next_foreign_cursor == foreign_cursor && next_domestic_cursor == domestic_cursor;
      if (
        page_count + 1 >= 100 || (next_foreign_cursor.empty() && next_domestic_cursor.empty()) || cursor_did_not_advance
      ) {
        BrokerError error;
        error.category_ = ErrorCategory::PROTOCOL;
        error.broker_code_ = "invalid_pagination";
        error.message_ = std::string(message);
        return error;
      }
    }
    ++page_count;
    if (has_next) {
      foreign_cursor = std::move(next_foreign_cursor);
      domestic_cursor = std::move(next_domestic_cursor);
    }
    return std::nullopt;
  }

  /** @brief Formats a date as KIS's `YYYYMMDD`. */
  static std::string compact_date(const Date& date) {
    char buffer[9];
    std::snprintf(buffer, sizeof(buffer), "%04d%02u%02u", date.year_, date.month_, date.day_);
    return std::string(buffer);
  }

  /** @brief Passes a result to its handler on the handler's executor, noting a rate-limit refusal first. */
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

  /** @brief Holds this connection's requests after a KIS rate-limit refusal. */
  void note_rate_limit(const BrokerError& error) {
    adapter::apply_rate_limit_refusal(http_->rate_limits(), error);
  }

  /** @brief Delivers an order acknowledgement. */
  void complete_order_ack(OrderAckHandler handler, Result<KisOrderAck> result) {
    deliver(std::move(handler), std::move(result));
  }

  /** @brief Delivers the open orders. */
  void complete_open_orders(OpenOrderHandler handler, Result<KisOpenOrderPage> result) {
    deliver(std::move(handler), std::move(result));
  }

  /** @brief Delivers the order history. */
  void complete_order_page(OrderPageHandler handler, Result<OrderPage> result) {
    deliver(std::move(handler), std::move(result));
  }

  void complete(QuoteHandler handler, Result<QuoteSnapshot> result) {
    deliver(std::move(handler), std::move(result));
  }

  void finish_holdings(const std::shared_ptr<HoldingsOperation>& operation, Result<HoldingsSnapshot> result) {
    complete_holdings(std::move(operation->completion_), std::move(result));
  }

  void complete_holdings(HoldingsHandler handler, Result<HoldingsSnapshot> result) {
    deliver(std::move(handler), std::move(result));
  }
};

/**
 * @brief A blocking KIS client: each call runs a `KisClient` request on a private event loop and
 *   returns its result. Not thread-safe.
 *
 * A call whose loop stops before the request completes returns a `TRANSPORT` error
 * (`event_loop_stopped`).
 *
 * With a token store, clients on one app key and environment share one token, in this process or others
 * (`network::TokenStore`): KIS issues one token per key per minute (`EGW00133`). Every token is then
 * requested under the store's lock before a call, and none during it: a call whose token stops being usable
 * while it runs returns `token_unusable` (`AUTHENTICATION`, not sent), and the next call prepares one. A
 * request authorized just before another program replaced the token can still be refused; it is not sent
 * again. A program stopped after KIS issued a token and before it was stored leaves the old one stored
 * until KIS refuses it.
 *
 * With a calendar cache, clients share KIS's trading calendar for the day, in this process or others (`network::CalendarCache`, see `calendar`): KIS asks that its holiday inquiry be made at most once a day.
 */
class KisBlockingClient {
public:
  /**
   * @brief Constructs a client.
   * @param context The TLS context; borrowed, and must outlive the client.
   * @param config The credentials and environment.
   * @param options HTTP options.
   * @param store Where to share the access token (`network::TokenStore`), or null to keep it to this client.
   * @param calendars Where to share the trading calendar (`network::CalendarCache`), or null to keep it to this client.
   */
  KisBlockingClient(
    ssl::context& context, KisConfig config, network::HttpClientOptions options = {},
    std::shared_ptr<network::TokenStore> store = nullptr, std::shared_ptr<network::CalendarCache> calendars = nullptr
  )
  : store_(std::move(store)),
    identity_(store_ ? config.token_identity() : std::string()),
    calendars_(std::move(calendars)),
    client_(std::make_shared<KisClient>(ioc_.get_executor(), context, std::move(config), options)) {
    client_->store_managed_ = store_ != nullptr;
  }

  /**
   * @brief Returns a quote; see `KisClient::async_quote`.
   * @param instrument The instrument.
   * @return The quote or an error.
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
   * @brief Returns an instrument's reference data.
   * @param subject The instrument.
   * @return The data or an error.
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
   * @brief Returns the trading calendar from a date on; see `KisClient::async_calendar` (cached).
   *
   * With a calendar cache, unless `refresh`, a calendar the client holds that covers `from` is returned first, and then one the cache holds under `kis-kr` that is for KR, was received on today's date in Seoul and covers `from`; neither needs a token.
   * Otherwise KIS is asked, and its calendar is stored in the cache if it was received on the date in Seoul the request started on.
   * A cache that cannot be read or written changes nothing else: KIS is asked, or its calendar returned.
   * KIS's own error is returned as it is, never a stored calendar.
   * Clients that start together can each ask KIS; a correction KIS makes during the day is seen only with `refresh`.
   *
   * @param from The first date; an invalid date is refused (`invalid_date`) before sending.
   * @param refresh `true` to request again even if the cache covers `from`.
   * @return The calendar or an error.
   */
  Result<TradingCalendar> calendar(Date from, bool refresh = false) {
    const auto request = [&](auto&& sink) {
      client_->async_calendar(from, refresh, std::move(sink));
    };
    if (!calendars_) {
      return run<TradingCalendar>(request, "calendar");
    }
    if (!is_valid_date(from)) {
      return drive<TradingCalendar>(request, "calendar");
    }
    if (!refresh) {
      if (KisClient::calendar_covers(client_->calendar_, from)) {
        return client_->calendar_;
      }
      auto loaded = calendars_->load("kis-kr");
      const auto received = loaded && loaded.value() ? seoul_date(loaded.value()->received_at_) : Date{};
      if (
        is_valid_date(received) && received == seoul_date(now_()) && loaded.value()->country_ == Country::KR &&
        KisClient::calendar_covers(*loaded.value(), from) && client_->adopt_calendar(std::move(*loaded.value()))
      ) {
        return client_->calendar_;
      }
    }
    const auto started = seoul_date(now_());
    auto result = run<TradingCalendar>(request, "calendar");
    if (result && is_valid_date(started) && seoul_date(result.value().received_at_) == started) {
      calendars_->publish("kis-kr", result.value());
    }
    return result;
  }

  /**
   * @brief Returns an instrument's price band for today.
   * @param instrument The instrument.
   * @return The band or an error.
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
   * @brief Returns an instrument's recent trades.
   * @param instrument The instrument.
   * @param count The most trades to return (zero or less: the whole window).
   * @return The trades or an error.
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
   * @brief Returns the order book (ten levels a side).
   * @param instrument The instrument.
   * @return The book or an error.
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
   * @brief Returns bars; see `KisClient::async_bars`.
   * @param query The query.
   * @return The bars or an error.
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
   * @brief Returns the account's holdings.
   * @param account The account.
   * @return The holdings or an error.
   */
  Result<HoldingsSnapshot> holdings(KisAccount account) {
    return run<HoldingsSnapshot>(
      [&](auto&& sink) {
        client_->async_holdings(std::move(account), std::move(sink));
      },
      "holdings"
    );
  }

  /**
   * @brief Returns the account's buying power, in won.
   * @param currency The currency; anything but KRW is refused before sending.
   * @param account The account.
   * @return The buying power or an error.
   */
  Result<BuyingPower> buying_power(Currency currency, KisAccount account) {
    return run<BuyingPower>(
      [&](auto&& sink) {
        client_->async_buying_power(currency, std::move(account), std::move(sink));
      },
      "buying_power"
    );
  }

  /**
   * @brief Places a cash order; see `KisClient::async_place_order`.
   *
   * Never resent. After an error of unknown outcome (see `KisClient::async_place_order`), read
   * `open_orders()` or `order_history()` before placing again.
   *
   * @param account The account.
   * @param order The order.
   * @return The acknowledgement or an error.
   */
  Result<KisOrderAck> place_order(KisAccount account, OrderRequest order) {
    return run<KisOrderAck>(
      [&](auto&& sink) {
        client_->async_place_order(std::move(account), std::move(order), std::move(sink));
      },
      "order placement"
    );
  }

  /**
   * @brief Amends an order's price or quantity; the outcome can be unknown after an error (see
   *   `KisClient::async_replace_order`).
   * @param account The account.
   * @param amendment The amendment.
   * @return The acknowledgement or an error.
   */
  Result<KisOrderAck> replace_order(KisAccount account, KisAmendment amendment) {
    return run<KisOrderAck>(
      [&](auto&& sink) {
        client_->async_replace_order(std::move(account), std::move(amendment), std::move(sink));
      },
      "order modification"
    );
  }

  /**
   * @brief Cancels an order; the outcome can be unknown after an error, and the order may still
   *   rest (see `KisClient::async_cancel_order`).
   * @param account The account.
   * @param amendment The order and quantity.
   * @return The acknowledgement or an error.
   */
  Result<KisOrderAck> cancel_order(KisAccount account, KisAmendment amendment) {
    return run<KisOrderAck>(
      [&](auto&& sink) {
        client_->async_cancel_order(std::move(account), std::move(amendment), std::move(sink));
      },
      "order cancellation"
    );
  }

  /**
   * @brief Returns the orders that can still be amended or cancelled; see
   *   `KisClient::async_open_orders` (including how demo accounts are answered).
   * @param account The account.
   * @return The orders or an error.
   */
  Result<KisOpenOrderPage> open_orders(KisAccount account) {
    return run<KisOpenOrderPage>(
      [&](auto&& sink) {
        client_->async_open_orders(std::move(account), std::move(sink));
      },
      "modifiable-order inquiry"
    );
  }

  /**
   * @brief Returns the orders placed over a date range, with their fills.
   * @param account The account.
   * @param range The dates (an invalid range, or `to_` before `from_`, is refused before sending).
   * @return The orders or an error.
   */
  Result<OrderPage> order_history(KisAccount account, KisHistoryRange range) {
    return run<OrderPage>(
      [&](auto&& sink) {
        client_->async_order_history(std::move(account), range, std::move(sink));
      },
      "order-history inquiry"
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
   * @brief Returns the credentials and environment the client was built with.
   * @return The config; it holds the app secret, so do not log it.
   */
  const KisConfig& config() const noexcept {
    return client_->config_;
  }

  /**
   * @brief Returns the access token; see `KisClient::token`.
   * @return The token, empty until a request has obtained one.
   */
  KisRest token() const {
    return client_->token();
  }

  /**
   * @brief Uses a token issued earlier; see `KisClient::adopt_token`.
   * @param token The token.
   * @return `false` if the token is empty or expires within five minutes.
   */
  bool adopt_token(KisRest token) {
    return client_->adopt_token(std::move(token));
  }

private:
  friend struct KisClientTestAccess;

  /** @brief Runs one call; with a store, prepares the token first and discards one KIS refused during the call. */
  template <typename T, typename Start>
  Result<T> run(Start start, std::string_view operation) {
    return broker_detail::run_with_store<T>(ioc_, store_.get(), identity_, *client_, std::move(start), operation);
  }

  /** @brief Runs one asynchronous operation to completion on the private loop. */
  template <typename T, typename Start>
  Result<T> drive(Start start, std::string_view operation) {
    return broker_detail::run_until_complete<T>(ioc_, std::move(start), [operation] {
      return broker_detail::stopped_before(operation);
    });
  }

  /** @brief Returns an instant's date in Seoul, or no valid date for one within a day of the clock's limits. */
  static Date seoul_date(std::chrono::system_clock::time_point value) {
    using TimePoint = std::chrono::system_clock::time_point;
    Date date;
    if (value < TimePoint::min() + std::chrono::hours(24) || TimePoint::max() - std::chrono::hours(24) < value) {
      return date;
    }
    std::string ignored;
    detail::korea_calendar(value, date, ignored);
    return date;
  }

  std::shared_ptr<network::TokenStore> store_;
  std::string identity_;
  std::shared_ptr<network::CalendarCache> calendars_;
  /** @brief The clock a calendar's date is checked against. */
  std::chrono::system_clock::time_point (*now_)() = [] {
    return std::chrono::system_clock::now();
  };
  net::io_context ioc_;
  std::shared_ptr<KisClient> client_;
};

} // namespace algotradelib::kis
