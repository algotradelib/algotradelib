#pragma once

#include "./types.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace algotradelib {

/**
 * @brief The period one bar covers.
 *
 * Only periods a broker publishes; an interval a broker does not publish is refused, not built by
 * aggregating shorter bars.
 */
enum class BarInterval {
  ONE_MINUTE,
  ONE_DAY,
  ONE_WEEK,
  ONE_MONTH,
  ONE_YEAR,
  /** @brief Five minutes. */
  FIVE_MINUTES,
  /** @brief Fifteen minutes. */
  FIFTEEN_MINUTES,
  /** @brief Thirty minutes. */
  THIRTY_MINUTES,
  /** @brief Sixty minutes. */
  ONE_HOUR,
  /** @brief Three minutes. */
  THREE_MINUTES,
  /** @brief Ten minutes. */
  TEN_MINUTES,
  /** @brief Four hours. */
  FOUR_HOURS,
};

/** @brief Every `BarInterval`, in declaration order. */
inline constexpr std::array<BarInterval, 12> all_bar_intervals{
  BarInterval::ONE_MINUTE,
  BarInterval::ONE_DAY,
  BarInterval::ONE_WEEK,
  BarInterval::ONE_MONTH,
  BarInterval::ONE_YEAR,
  BarInterval::FIVE_MINUTES,
  BarInterval::FIFTEEN_MINUTES,
  BarInterval::THIRTY_MINUTES,
  BarInterval::ONE_HOUR,
  BarInterval::THREE_MINUTES,
  BarInterval::TEN_MINUTES,
  BarInterval::FOUR_HOURS,
};

/**
 * @brief Returns a short name for an interval, such as `"1m"`, `"5m"`, `"1h"` or `"1d"`.
 * @param interval The interval.
 * @return The name; empty for a value that is not a `BarInterval`.
 */
inline constexpr std::string_view bar_interval_name(BarInterval interval) noexcept {
  switch (interval) {
    case BarInterval::ONE_MINUTE:
      return "1m";
    case BarInterval::ONE_DAY:
      return "1d";
    case BarInterval::ONE_WEEK:
      return "1w";
    case BarInterval::ONE_MONTH:
      return "1mo";
    case BarInterval::ONE_YEAR:
      return "1y";
    case BarInterval::FIVE_MINUTES:
      return "5m";
    case BarInterval::FIFTEEN_MINUTES:
      return "15m";
    case BarInterval::THIRTY_MINUTES:
      return "30m";
    case BarInterval::ONE_HOUR:
      return "1h";
    case BarInterval::THREE_MINUTES:
      return "3m";
    case BarInterval::TEN_MINUTES:
      return "10m";
    case BarInterval::FOUR_HOURS:
      return "4h";
  }
  return "";
}

/**
 * @brief Returns an interval's fixed length, for an intraday interval.
 * @param interval The interval.
 * @return 60, 180, 300, 600, 900, 1800, 3600 or 14400 seconds; `std::nullopt` for a day or longer, which has no fixed
 *   trading length (a trading day is not 24 hours, and a month has no fixed length).
 */
inline constexpr std::optional<std::chrono::seconds> bar_interval_length(BarInterval interval) noexcept {
  switch (interval) {
    case BarInterval::ONE_MINUTE:
      return std::chrono::seconds(60);
    case BarInterval::FIVE_MINUTES:
      return std::chrono::seconds(300);
    case BarInterval::FIFTEEN_MINUTES:
      return std::chrono::seconds(900);
    case BarInterval::THIRTY_MINUTES:
      return std::chrono::seconds(1800);
    case BarInterval::ONE_HOUR:
      return std::chrono::seconds(3600);
    case BarInterval::THREE_MINUTES:
      return std::chrono::seconds(180);
    case BarInterval::TEN_MINUTES:
      return std::chrono::seconds(600);
    case BarInterval::FOUR_HOURS:
      return std::chrono::seconds(14400);
    case BarInterval::ONE_DAY:
    case BarInterval::ONE_WEEK:
    case BarInterval::ONE_MONTH:
    case BarInterval::ONE_YEAR:
      return std::nullopt;
  }
  return std::nullopt;
}

static_assert(
  lists_every_value(
    all_bar_intervals,
    [](BarInterval interval) {
      return !bar_interval_name(interval).empty();
    }
  ),
  "all_bar_intervals must list every BarInterval"
);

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
 * @brief The bars of one instrument and interval, oldest first.
 *
 * Adapters reverse the brokers' newest-first order, so bars are ascending in time.
 */
struct BarSeries {
  /** @brief The instrument. */
  InstrumentId instrument_;
  /** @brief The period each bar covers. */
  BarInterval interval_{BarInterval::ONE_DAY};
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
  BarInterval interval_{BarInterval::ONE_DAY};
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
