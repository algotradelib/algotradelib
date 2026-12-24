#pragma once

#include "./types.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace algotradelib {

/** @brief The unit a `BarInterval` counts. */
enum class BarUnit {
  SECOND,
  MINUTE,
  HOUR,
  /** @brief A trading day, which is not 24 hours. */
  DAY,
  WEEK,
  MONTH,
  YEAR,
};

/**
 * @brief The period one bar covers: a number and a unit, such as `BarInterval{5, BarUnit::MINUTE}`.
 *
 * Which ones exist is each broker's: one it does not publish is refused, not built by aggregating shorter bars.
 * `60 MINUTE` and `1 HOUR` are different intervals of the same length.
 */
class BarInterval {
public:
  /**
   * @brief Makes an interval.
   * @param count How many units.
   * @param unit The unit.
   * @throws std::invalid_argument for a count below 1 or above 999999; in a `constexpr` it does not compile.
   */
  constexpr BarInterval(int count, BarUnit unit) : count_(count), unit_(unit) {
    // Any longer, and a bar's end could pass the clock's.
    if (count < 1 || count > 999999) {
      throw std::invalid_argument("a bar interval counts 1 to 999999 units");
    }
  }

  /** @brief Returns the number of units. @return 1 to 999999. */
  constexpr int count() const noexcept {
    return count_;
  }

  /** @brief Returns the unit. @return What the number counts. */
  constexpr BarUnit unit() const noexcept {
    return unit_;
  }

  /** @brief Whether two intervals have the same number and unit. */
  friend constexpr bool operator==(BarInterval lhs, BarInterval rhs) noexcept {
    return lhs.count_ == rhs.count_ && lhs.unit_ == rhs.unit_;
  }

  /** @brief Whether two intervals differ in number or unit. */
  friend constexpr bool operator!=(BarInterval lhs, BarInterval rhs) noexcept {
    return !(lhs == rhs);
  }

private:
  int count_;
  BarUnit unit_;
};

/** @brief The units' names, in `BarUnit` order. */
inline constexpr std::string_view bar_unit_names[] = {"s", "m", "h", "d", "w", "mo", "y"};

/**
 * @brief Returns an interval's name, such as `"45m"`, `"1d"` or `"1mo"`.
 * @param interval The interval.
 * @return The number, then the unit's name.
 */
inline std::string bar_interval_name(BarInterval interval) {
  return std::to_string(interval.count()).append(bar_unit_names[static_cast<std::size_t>(interval.unit())]);
}

/**
 * @brief Reads an interval's name, the inverse of `bar_interval_name`.
 * @param text The name.
 * @return The interval; `std::nullopt` for other text, a number that starts with 0, or one of more than six digits.
 */
inline constexpr std::optional<BarInterval> bar_interval_named(std::string_view text) {
  std::size_t digits = 0;
  int count = 0;
  while (digits < text.size() && digits < 6 && text[digits] >= '0' && text[digits] <= '9') {
    count = count * 10 + (text[digits++] - '0');
  }
  if (count == 0 || text[0] == '0') {
    return std::nullopt;
  }
  for (std::size_t n = 0; n < std::size(bar_unit_names); ++n) {
    if (text.substr(digits) == bar_unit_names[n]) {
      return BarInterval(count, static_cast<BarUnit>(n));
    }
  }
  return std::nullopt;
}

/**
 * @brief Returns an interval's fixed length: of seconds, minutes and hours.
 * @param interval The interval.
 * @return Its length; `std::nullopt` for days and longer units, which have no fixed trading length (a trading day is
 *   not 24 hours, and a month has no fixed length).
 */
inline constexpr std::optional<std::chrono::seconds> bar_interval_length(BarInterval interval) noexcept {
  switch (interval.unit()) {
    case BarUnit::SECOND:
      return std::chrono::seconds(interval.count());
    case BarUnit::MINUTE:
      return std::chrono::minutes(interval.count());
    case BarUnit::HOUR:
      return std::chrono::hours(interval.count());
    case BarUnit::DAY:
    case BarUnit::WEEK:
    case BarUnit::MONTH:
    case BarUnit::YEAR:
      break;
  }
  return std::nullopt;
}

/**
 * @brief Whether a bar of an interval covers one trading day or less.
 * @param interval The interval.
 * @return `true` for one day, and for up to 24 hours of a shorter unit.
 */
inline constexpr bool within_a_day(BarInterval interval) noexcept {
  const auto length = bar_interval_length(interval);
  return length ? *length <= std::chrono::hours(24) : interval == BarInterval{1, BarUnit::DAY};
}

/**
 * @brief Whether a broker's list of the intervals it serves holds one.
 * @tparam N The list's length.
 * @param served The list.
 * @param interval The interval.
 * @return Whether it is listed.
 */
template <std::size_t N>
constexpr bool interval_served(const BarInterval (&served)[N], BarInterval interval) noexcept {
  for (const auto one : served) {
    if (one == interval) {
      return true;
    }
  }
  return false;
}

/**
 * @brief Which edge of its period a bar's timestamp marks.
 *
 * Brokers differ: Toss stamps a minute bar at its close (covering `[t - 1m, t)`) and a daily bar
 * at local midnight, its open; KIS and Kiwoom stamp a minute bar at the start of its minute and a
 * daily bar by its trading date, both opens. Reading an open-stamped bar as close-stamped looks
 * ahead by one bar.
 */
enum class BarStamp {
  /** @brief The timestamp is the first instant of the period. */
  OPEN,
  /** @brief The timestamp is the instant the period ended. */
  CLOSE,
};

/**
 * @brief One bar: the prices and volume of one period, as exact decimals.
 *
 * The interval, stamp convention and currency are on the `BarSeries`.
 */
struct Bar {
  /** @brief The instant marking the period; `BarSeries::stamp_` says which edge. */
  std::chrono::system_clock::time_point timestamp_;
  /** @brief The first trade's price; empty if nothing traded in the period (never zero or the previous close). */
  std::optional<Decimal64> open_;
  /** @brief The highest trade price. */
  Decimal64 high_;
  /** @brief The lowest trade price. */
  Decimal64 low_;
  /** @brief The last trade price. */
  Decimal64 close_;
  /** @brief The shares traded. */
  Decimal64 volume_;
  /** @brief The value traded, if the broker publishes it. */
  std::optional<Decimal64> traded_value_;
};

/**
 * @brief Computes the instant a bar's period ended.
 *
 * @param bar The bar.
 * @param interval The period length the bar covers.
 * @param stamp Whether `bar.timestamp_` marks the period's open or close.
 * @return `bar.timestamp_` for a `CLOSE`-stamped bar; for an `OPEN`-stamped bar, the timestamp
 *   plus one interval. A month counts as 31 days and a year as 366, so for those intervals the
 *   result is an upper bound, not the exact end. So is an intraday bar cut short by the session's
 *   close (KRX's 15:00 hourly bar ends at 15:30, not 16:00): late, never early.
 * @throws std::invalid_argument for an `OPEN`-stamped bar of several days, weeks, months or years: only its source
 *   knows when it ended (three trading days can span a weekend).
 */
inline std::chrono::system_clock::time_point bar_period_end(const Bar& bar, BarInterval interval, BarStamp stamp) {
  if (stamp == BarStamp::CLOSE) {
    return bar.timestamp_;
  }
  if (const auto length = bar_interval_length(interval)) {
    return bar.timestamp_ + *length;
  }
  if (interval.count() > 1) {
    throw std::invalid_argument(
      "bars of several days or longer are stamped at their close: " + bar_interval_name(interval)
    );
  }
  constexpr int days[] = {1, 7, 31, 366};
  return bar.timestamp_ +
    std::chrono::hours(24 * days[static_cast<int>(interval.unit()) - static_cast<int>(BarUnit::DAY)]);
}

/**
 * @brief The bars of one instrument and interval, oldest first.
 *
 * Adapters reverse the brokers' newest-first order, so bars are ascending in time.
 */
struct BarSeries {
  /** @brief The instrument. */
  InstrumentId instrument_;
  /** @brief The period each bar covers. */
  BarInterval interval_{1, BarUnit::DAY};
  /** @brief Which edge of its period each bar's timestamp marks. */
  BarStamp stamp_{BarStamp::CLOSE};
  /** @brief The currency of the prices. */
  Currency currency_;
  /** @brief Whether the prices are adjusted for corporate actions. */
  bool adjusted_{true};
  /**
   * @brief The bars, oldest first.
   *
   * There can be fewer than `BarQuery::count_`: when and how an adapter pages, and whether a short answer is a
   * success, depend on the adapter and on `BarQuery::page_through_`. Use the size.
   */
  std::vector<Bar> bars_;
  /**
   * @brief A cursor to continue from, if the broker has more.
   *
   * A short series may still carry one; an empty or exhausted one carries none.
   */
  std::optional<std::string> next_cursor_;
  /** @brief When the series was received, on this machine's clock. */
  std::chrono::system_clock::time_point received_at_;

  /**
   * @brief Tests whether the bars are strictly ascending in time.
   * @return `true` if each timestamp is later than the one before.
   */
  bool ascending() const {
    for (std::size_t index = 1; index < bars_.size(); ++index) {
      if (!(bars_[index - 1].timestamp_ < bars_[index].timestamp_)) {
        return false;
      }
    }
    return true;
  }
};

/** @brief One price level of an order book. */
struct DepthLevel {
  /** @brief The price. */
  Decimal64 price_;
  /** @brief The quantity resting at it. */
  Decimal64 quantity_;
};

/**
 * @brief An instrument's order book: resting bids and offers.
 *
 * Index zero is the best level on each side (bids descending, asks ascending); adapters sort the
 * levels themselves. A side may be empty.
 */
struct DepthSnapshot {
  /**
   * @brief The instrument.
   *
   * A book read by `session.depth` carries the instrument asked for; a streamed book carries the venue served, which
   * may differ from the instrument subscribed (`COMBINED` subscribed, `KRX` served).
   */
  InstrumentId instrument_;
  /** @brief The bids, descending by price. */
  std::vector<DepthLevel> bids_;
  /** @brief The offers, ascending by price. */
  std::vector<DepthLevel> asks_;
  /** @brief The currency of the prices. */
  Currency currency_;
  /** @brief When the exchange says the book was true, if the broker gave a time. */
  std::optional<std::chrono::system_clock::time_point> exchange_time_;
  /** @brief When the book was received, on this machine's clock. */
  std::chrono::system_clock::time_point received_at_;
  /** @brief The stream's count of books for the instrument, from 1; 0 for a book not from a stream. */
  std::uint64_t sequence_{0};
  /** @brief `true` when the feed marked the book an auction's expected book; `false` is unmarked. */
  bool indicative_{false};
  /**
   * @brief When the book stops describing the market, set by the adapter that knows the exchange's schedule (the next
   *   auction window's start); empty for no expiry.
   *
   * A bar whose `period_end_` is at or after it takes no top from this book (`strategy::BarEvent::top_of_book_`).
   */
  std::optional<std::chrono::system_clock::time_point> valid_until_{};

  /**
   * @brief Returns the best bid.
   * @return The highest bid level, or `std::nullopt` if no bid rests.
   */
  std::optional<DepthLevel> best_bid() const {
    return bids_.empty() ? std::nullopt : std::optional<DepthLevel>(bids_.front());
  }

  /**
   * @brief Returns the best offer.
   * @return The lowest offer level, or `std::nullopt` if no offer rests.
   */
  std::optional<DepthLevel> best_ask() const {
    return asks_.empty() ? std::nullopt : std::optional<DepthLevel>(asks_.front());
  }

  /**
   * @brief Returns the top of the book: the best bid and offer with their sizes.
   * @return The top, with an empty side's price and quantity left empty; `std::nullopt` if neither side has a level.
   */
  std::optional<TopOfBook> top_of_book() const {
    if (bids_.empty() && asks_.empty()) {
      return std::nullopt;
    }
    TopOfBook top;
    if (!bids_.empty()) {
      top.bid_price_ = bids_.front().price_;
      top.bid_quantity_ = bids_.front().quantity_;
    }
    if (!asks_.empty()) {
      top.ask_price_ = asks_.front().price_;
      top.ask_quantity_ = asks_.front().quantity_;
    }
    return top;
  }

  /**
   * @brief Returns the spread, best offer minus best bid, exactly.
   * @return The spread, or `std::nullopt` if a side is empty or the arithmetic does not fit.
   */
  std::optional<Decimal64> spread() const {
    const auto bid = best_bid();
    const auto ask = best_ask();
    if (!bid || !ask) {
      return std::nullopt;
    }
    return decimal_subtract(ask->price_, bid->price_);
  }

  /**
   * @brief Returns the midpoint of the best bid and offer, exactly (one more decimal place if needed).
   *
   * Not rounded to the tick grid; round it yourself before using it as an order price.
   *
   * @return The midpoint, or `std::nullopt` if a side is empty or the arithmetic does not fit.
   */
  std::optional<Decimal64> mid() const {
    const auto bid = best_bid();
    const auto ask = best_ask();
    if (!bid || !ask) {
      return std::nullopt;
    }
    const auto sum = decimal_add(bid->price_, ask->price_);
    if (!sum) {
      return std::nullopt;
    }
    return decimal_halve(*sum);
  }
};

/**
 * @brief Sorts a book's levels best first: bids descending, asks ascending.
 * @param book The book to sort in place.
 */
inline void order_depth(DepthSnapshot& book) {
  const auto by_price = [](const DepthLevel& lhs, const DepthLevel& rhs) {
    return decimal_less(lhs.price_, rhs.price_);
  };
  std::sort(book.asks_.begin(), book.asks_.end(), by_price);
  std::sort(book.bids_.begin(), book.bids_.end(), [&by_price](const auto& l, const auto& r) {
    return by_price(r, l);
  });
}

/**
 * @brief One executed trade, as a broker's trade inquiry reported it.
 *
 * No broker's inquiry publishes which side was the aggressor, so there is no such field; a trade stream's sides are
 * in `TradeRow`.
 */
struct TradePrint {
  /** @brief The trade price. */
  Decimal64 price_;
  /** @brief The quantity traded. */
  Decimal64 quantity_;
  /** @brief The currency of `price_`. */
  Currency currency_;
  /** @brief When the exchange says it executed, if the broker gave a time. */
  std::optional<std::chrono::system_clock::time_point> exchange_time_;
};

/** @brief The highest and lowest price an instrument may trade at today. */
struct PriceLimits {
  /**
   * @brief The highest price allowed today.
   *
   * Empty does not mean unlimited: it is empty for a market with no limit (US equities), but also
   * when KIS sent a blank or zero figure for a KRX stock, which always has a limit. Never a bound
   * of zero.
   */
  std::optional<Decimal64> upper_;
  /** @brief The lowest price allowed today; empty means the same as for `upper_`. */
  std::optional<Decimal64> lower_;
  /** @brief The currency of the bounds. */
  Currency currency_;
  /** @brief When the exchange set the bounds, if the broker gave a time. */
  std::optional<std::chrono::system_clock::time_point> exchange_time_;
};

/**
 * @brief What bars to fetch.
 *
 * Whether the client pages, its page sizes and its paging limits depend on the adapter: some always page until
 * `count_` bars within their own limits, others send one request unless `page_through_` is set.
 */
struct BarQuery {
  /** @brief The instrument. */
  InstrumentId instrument_;
  /** @brief The period of each bar; an interval the broker does not publish is refused. */
  BarInterval interval_{1, BarUnit::DAY};
  /**
   * @brief The most bars to return: with `page_through_` all of them that exist, within the adapter's paging limits;
   *   otherwise as many as the adapter's own paging gives (one request for an adapter that does not page by default).
   */
  int count_{100};
  /** @brief The newest bar time to return, inclusive; pass the oldest timestamp seen to page backwards. */
  std::optional<std::chrono::system_clock::time_point> before_;
  /** @brief Whether to ask for prices adjusted for corporate actions. */
  bool adjusted_{true};
  /**
   * @brief Whether to follow the broker's pages until `count_` bars or the start of its history: a historical read,
   *   which may take many paced requests.
   *
   * `false` lets an adapter answer from one request, which can return fewer than `count_`; a live poll leaves it so.
   * An adapter that always pages does so either way, and one whose broker answers in one page ignores it.
   */
  bool page_through_{false};
};

} // namespace algotradelib
