#pragma once

#include "./live.hpp"
#include "./series.hpp"
#include "./steps.hpp"

#include <algotradelib/adapter>
#include <algotradelib/broker>
#include <algotradelib/live>
#include <algotradelib/network>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace algotradelib {
namespace bindings {

/** @brief The names a broker written in the package's language uses. */
namespace names {

/** @brief A table of names. */
template <class Enum, std::size_t N>
using Names = std::array<std::pair<std::string_view, Enum>, N>;

/** @brief The countries. */
inline constexpr Names<atl::Country, 2> countries{{{"KR", atl::Country::KR}, {"US", atl::Country::US}}};
/** @brief The sides. */
inline constexpr Names<atl::OrderSide, 2> sides{{{"buy", atl::OrderSide::BUY}, {"sell", atl::OrderSide::SELL}}};
/** @brief The order types. */
inline constexpr Names<atl::OrderType, 3> types{
  {{"limit", atl::OrderType::LIMIT}, {"market", atl::OrderType::MARKET}, {"unknown", atl::OrderType::UNKNOWN}}
};
/** @brief The times in force. */
inline constexpr Names<atl::TimeInForce, 5> times_in_force{{
  {"day", atl::TimeInForce::DAY},
  {"ioc", atl::TimeInForce::IMMEDIATE_OR_CANCEL},
  {"fok", atl::TimeInForce::FILL_OR_KILL},
  {"gtc", atl::TimeInForce::GOOD_TILL_CANCELLED},
  {"unknown", atl::TimeInForce::UNKNOWN},
}};
/** @brief The order sessions. */
inline constexpr Names<atl::OrderSession, 2> sessions{
  {{"regular", atl::OrderSession::REGULAR}, {"unknown", atl::OrderSession::UNKNOWN}}
};
/** @brief The order statuses. */
inline constexpr Names<atl::OrderStatus, 6> statuses{{
  {"open", atl::OrderStatus::PENDING},
  {"partially_filled", atl::OrderStatus::PARTIAL_FILLED},
  {"filled", atl::OrderStatus::FILLED},
  {"canceled", atl::OrderStatus::CANCELED},
  {"rejected", atl::OrderStatus::REJECTED},
  {"unknown", atl::OrderStatus::UNKNOWN},
}};

/** @brief Names a value. @param names The table. @param value The value. @return Its name, or "" if it has none. */
template <class Enum, std::size_t N>
std::string name_of(const Names<Enum, N>& names, Enum value) {
  for (const auto& [name, named] : names) {
    if (named == value) {
      return std::string(name);
    }
  }
  return "";
}

/**
 * @brief Reads a name.
 * @param names The table.
 * @param text The name.
 * @param field The field's name, for a message.
 * @return Its value.
 * @throws std::invalid_argument for a name not in the table.
 */
template <class Enum, std::size_t N>
Enum value_of(const Names<Enum, N>& names, const std::string& text, const char* field) {
  std::string listed;
  for (const auto& [name, value] : names) {
    if (name == text) {
      return value;
    }
    listed += (listed.empty() ? "'" : ", '") + std::string(name) + "'";
  }
  throw std::invalid_argument(std::string(field) + " is " + listed + ", not '" + text + "'");
}

/**
 * @brief Reads a time of day, or an offset from UTC.
 * @param text "HH:MM" from midnight, or for an offset "+HH:MM" or "-HH:MM".
 * @param offset Whether it is an offset.
 * @param field The field's name, for a message.
 * @return The minutes.
 * @throws std::invalid_argument for another form.
 */
inline std::chrono::minutes minutes_of(const std::string& text, bool offset, const char* field) {
  const std::size_t sign = offset && !text.empty() && (text[0] == '+' || text[0] == '-') ? 1 : 0;
  const auto digit = [&text, sign](std::size_t i) {
    return std::isdigit(static_cast<unsigned char>(text[sign + i])) != 0;
  };
  if (
    text.size() != sign + 5 || (offset && sign == 0) || text[sign + 2] != ':' || !digit(0) || !digit(1) || !digit(3) ||
    !digit(4)
  ) {
    throw std::invalid_argument(
      std::string(field) + " is " + (offset ? "\"+HH:MM\"" : "\"HH:MM\"") + ", not '" + text + "'"
    );
  }
  const int hours = std::stoi(text.substr(sign, 2)), minutes = std::stoi(text.substr(sign + 3, 2));
  if (minutes > 59 || hours * 60 + minutes > 24 * 60) {
    throw std::invalid_argument(std::string(field) + " is past 24:00: '" + text + "'");
  }
  return std::chrono::minutes((sign == 1 && text[0] == '-' ? -1 : 1) * (hours * 60 + minutes));
}

} // namespace names

/** @brief What a broker written in the package's language states of itself. */
struct OwnBroker {
  /**
   * @brief Checks what it states.
   * @param package The package's object.
   * @param stated_name Its name.
   * @param field Called with a name, returns that field of its market as text.
   * @param each_interval Called with a function, which it calls with each interval of its bars as text.
   * @param dated Whether it has a calendar; one without needs daily bars.
   * @throws std::invalid_argument for what a run cannot trade with.
   */
  template <class Package, class Field, class EachInterval>
  OwnBroker(const Package& package, std::string stated_name, Field field, EachInterval each_interval, bool dated)
  : name(std::move(stated_name)) {
    const auto plain = [](unsigned char letter) {
      return std::isalnum(letter) != 0 || letter == '-' || letter == '_';
    };
    if (name.empty() || !std::all_of(name.begin(), name.end(), plain)) {
      throw std::invalid_argument("the broker's name is letters, digits, '-' and '_', not '" + name + "'");
    }
    const std::string venue_text = field("venue");
    const auto venue = atl::value_named(atl::all_venues, atl::venue_name, venue_text);
    if (!venue) {
      throw std::invalid_argument(
        "market.venue is 'KRX', 'NXT', 'COMBINED' or 'unspecified', not '" + venue_text + "'"
      );
    }
    currency = atl::Currency(field("currency")).str();
    market = {
      names::value_of(names::countries, field("country"), "market.country"), *venue, atl::Venue::UNSPECIFIED, currency
    };
    market.open_ = names::minutes_of(field("open"), false, "market.open");
    market.close_ = names::minutes_of(field("close"), false, "market.close");
    market.utc_offset_ = names::minutes_of(field("utc_offset"), true, "market.utc_offset");
    if (market.close_ <= market.open_) {
      throw std::invalid_argument("market.open is before market.close");
    }
    each_interval([this](const std::string& interval) {
      intervals.push_back(parse_interval(interval));
    });
    if (!dated && !gives(atl::BarInterval{1, atl::BarUnit::DAY})) {
      throw std::invalid_argument(
        package.property(name, "intervals") + " has no '1d': the run proves the market day with the daily bar"
      );
    }
  }

  OwnBroker(const OwnBroker&) = delete;
  OwnBroker& operator=(const OwnBroker&) = delete;

  /** @brief Tells whether it gives bars of an interval. @param interval The interval. @return `true` if so. */
  bool gives(atl::BarInterval interval) const {
    return std::find(intervals.begin(), intervals.end(), interval) != intervals.end();
  }

  /** @brief Its name. */
  std::string name;
  /** @brief The currency, which `market` is a view of. */
  std::string currency;
  /** @brief The market it trades. */
  atl::BrokerMarket market{};
  /** @brief The intervals of its bars. */
  std::vector<atl::BarInterval> intervals;
  /** @brief Whether an order's reference never names another order. */
  bool unique_references{false};
};

/**
 * @brief Makes the error of a call to a broker written in the package's language.
 * @param category Its category.
 * @param reached Whether the call may have reached the broker.
 * @param message Its message.
 * @return The error.
 */
inline atl::BrokerError own_error(atl::ErrorCategory category, bool reached, std::string message) {
  atl::BrokerError error;
  error.category_ = category;
  error.reached_broker_ = reached;
  error.message_ = std::move(message);
  return error;
}

/**
 * @brief Makes the error of a refusal by a broker written in the package's language.
 * @param code The broker's code.
 * @param message Its message.
 * @param retry_after The seconds to wait before the call is tried again; none: no rate limit.
 * @return The error.
 */
inline atl::BrokerError own_refusal(std::string code, std::string message, std::optional<double> retry_after) {
  atl::BrokerError error;
  error.category_ = atl::ErrorCategory::INVALID_ARGUMENT;
  error.broker_code_ = std::move(code);
  error.message_ = std::move(message);
  if (retry_after) {
    error.category_ = atl::ErrorCategory::RATE_LIMIT;
    error.retry_after_ = std::chrono::seconds(static_cast<long long>(std::ceil(*retry_after)));
  }
  return error;
}

/**
 * @brief Makes the library's bars of a broker's.
 * @param series What the broker gave.
 * @param query What it was asked for; no more bars than that are kept, the newest.
 * @param currency The market's currency.
 * @return The bars, their numbers in the shortest form; the caller sets when they were received.
 */
inline atl::BarSeries own_bars(const Series& series, const atl::BarQuery& query, const atl::Currency& currency) {
  atl::BarSeries out;
  out.instrument_ = query.instrument_;
  out.interval_ = query.interval_;
  out.stamp_ = atl::BarStamp::OPEN;
  out.currency_ = currency;
  const auto count = static_cast<std::size_t>(std::max(query.count_, 0));
  out.bars_.assign(series.bars.end() - std::min(count, series.bars.size()), series.bars.end());
  for (auto& bar : out.bars_) {
    if (bar.open_) {
      bar.open_ = atl::decimal_normalized(*bar.open_);
    }
    for (auto* value : {&bar.high_, &bar.low_, &bar.close_, &bar.volume_}) {
      *value = atl::decimal_normalized(*value);
    }
  }
  return out;
}

/**
 * @brief Checks a row of a broker's calendar; an open day without hours takes the market's.
 * @param day The row.
 * @param midnight When its date begins in the market.
 * @param window The market's hours.
 * @throws std::invalid_argument for hours out of order, or outside the date.
 */
inline void check_day(atl::TradingDay& day, TimePoint midnight, const atl::strategy::SessionWindow& window) {
  if (day.open_ && !day.regular_) {
    day.regular_ = atl::SessionHours{window.opens_at(midnight), window.closes_at(midnight)};
  }
  const auto& regular = day.regular_;
  const auto& extended = day.extended_;
  if (regular && !(regular->opens_at_ < regular->closes_at_)) {
    throw std::invalid_argument("regular opens before it closes");
  }
  if (
    regular && extended && !(extended->opens_at_ <= regular->opens_at_ && regular->closes_at_ <= extended->closes_at_)
  ) {
    throw std::invalid_argument("extended contains regular");
  }
  for (const auto* hours : {&regular, &extended}) {
    if (*hours && ((*hours)->opens_at_ < midnight || midnight + std::chrono::hours(24) < (*hours)->closes_at_)) {
      throw std::invalid_argument("regular and extended fall within the date in market.utc_offset");
    }
  }
}

/**
 * @brief Adds a checked row to a broker's calendar.
 * @param calendar The calendar.
 * @param day The row.
 * @throws std::invalid_argument unless its date is after the last one's.
 */
inline void add_day(atl::TradingCalendar& calendar, atl::TradingDay day) {
  if (!calendar.days_.empty() && !(calendar.days_.back().date_ < day.date_)) {
    throw std::invalid_argument("date is after the row before's");
  }
  calendar.days_.push_back(std::move(day));
}

/** @brief Says why a calendar read failed. @param error The read's error. @return The text. */
inline std::string calendar_failure(const atl::BrokerError& error) {
  std::string kind = "failed";
  if (error.category_ == atl::ErrorCategory::RATE_LIMIT) {
    kind = "was rate-limited";
  } else if (error.category_ == atl::ErrorCategory::INVALID_ARGUMENT) {
    kind = "was refused";
  }
  return "a calendar read " + kind + ": " + (error.broker_code_.empty() ? "" : error.broker_code_ + ": ") +
    error.message_;
}

/**
 * @brief Trades at a broker written in the package's language until a stop. **This places orders.**
 * @tparam Operations `adapter::BasicBroker`'s operations, with `connect(env)`, which returns the account's number,
 *   `keep_interrupts_in(package)`, and where it has a calendar `failed()`, whether a read of it failed.
 * @param strategy The strategy.
 * @param package The package's object.
 * @param client The client made of the operations.
 * @param broker What the broker states.
 * @param asked What the run is asked for.
 * @param time The run's time.
 * @return The result.
 * @throws Before `connect`, for an unknown `env` or a bad setting; what `connect` raises; then as `run_steps`.
 */
template <class Operations, class Strategy, class Package>
TradeResult trade_at_own(
  Strategy strategy, Package& package, const std::shared_ptr<atl::adapter::BasicBroker<Operations>>& client,
  const OwnBroker& broker, const BrokerRun& asked, const RunTime& time
) {
  using Client = atl::adapter::BasicBroker<Operations>;
  using Session = atl::BlockingSession<Client>;
  constexpr bool dated = atl::BrokerTraits<Client>::has_calendar;
  const auto env = asked.env.value_or("demo");
  if (env != "demo" && env != "real") {
    throw std::invalid_argument("env is 'demo' or 'real', not '" + env + "'");
  }
  using MarketData = std::conditional_t<dated, Session, atl::live::TradedToday<Session>>;
  const auto run = broker_settings<MarketData>(
    asked, broker.name, broker.market, Operations::has_buying_power, [&broker](atl::BarInterval interval) {
      return broker.gives(interval);
    }
  );

  package.before_login();
  const RunLock lock(lock_folder_of(asked, Package::lock_folder), broker.name + "-" + env, Package::lock_holders);
  const auto account = client->operations().connect(env);
  const auto scope = atl::network::token_identity(broker.name, env, account);
  if (scope.empty()) {
    throw std::runtime_error("OpenSSL could not compute the journal's digest");
  }
  Session session(client, atl::adapter::BasicAccount{});
  package.print("trading at " + broker.name + " (" + env + "), journal " + atl::path_text(asked.journal));
  client->operations().keep_interrupts_in(package);
  atl::live::StartBudget budget;
  const auto steps = [&](auto& market_data, const std::function<bool()>& phase_note) {
    return run_steps(
      std::move(strategy), package, session, market_data, asked.journal, scope, run, asked.warmup,
      RunFacts{broker.unique_references, broker.market.utc_offset_}, broker_clock(package, time), budget, budget,
      phase_note
    );
  };
  if constexpr (dated) {
    return steps(session, [&client] {
      return !client->operations().failed();
    });
  } else {
    MarketData market_data(session, broker.market.country_, run.window_, run.universe_, time.now);
    return steps(market_data, [] {
      return true;
    });
  }
}

} // namespace bindings
} // namespace algotradelib
