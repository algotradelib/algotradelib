#pragma once

#include "../analytics/conversion.hpp"
#include "../brokers/common/markets.hpp"
#include "../brokers/common/us.hpp"
#include "../core/instrument.hpp"
#include "../core/market_data.hpp"
#include "../core/types.hpp"
#include "../strategy/event.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace algotradelib {
namespace bindings {

/** @brief An instant, as the library's bars hold it. */
using TimePoint = std::chrono::system_clock::time_point;

/** @brief One instrument's bars in time order, converted to the library's types when built, with their period ends. */
struct Series {
  /** @brief The symbol. */
  std::string symbol_;
  /** @brief The bars' interval. */
  BarInterval interval_{1, BarUnit::DAY};
  /** @brief Whether a bar's time is its period's start or its end. */
  BarStamp stamp_{BarStamp::OPEN};
  /** @brief The bars. */
  std::vector<algotradelib::Bar> bars_;
  /** @brief `bar_period_end` of each bar, increasing. */
  std::vector<TimePoint> ends_;
};

/** @brief The market, costs and starting cash of a run, with amounts and rates as decimal text (exact). */
struct Settings {
  /** @brief The market of every symbol, a word of `<algotradelib/markets>`. */
  std::string market_{"us"};
  /** @brief `us-equity` puts `us` on its regulated price grid; none: the market's own rule. */
  std::optional<std::string> price_rule_;
  /** @brief The starting cash; none: the market's default. */
  std::optional<std::string> cash_;
  /** @brief The commission rate on every fill. */
  std::string commission_{"0"};
  /** @brief The least commission of a fill. */
  std::string min_commission_{"0"};
  /** @brief The tax rate on sales. */
  std::string sell_tax_{"0"};
  /** @brief Price ticks against the order on each fill; nothing where the price rule has no tick. */
  int slippage_ticks_{0};
  /** @brief Whether a sale may sell shares not held. */
  bool shorts_{false};
  /** @brief The price of a market order, as `parse_fill` reads it. */
  std::string fill_{"next-open"};
  /** @brief The periods in a year; none: counted from the equity curve. */
  std::optional<double> periods_per_year_;
};

/**
 * @brief Finds the market of a run.
 * @param settings The settings.
 * @return The market, with its defaults.
 * @throws std::invalid_argument for an unknown word.
 */
inline const markets::Market& market_of(const Settings& settings) {
  if (const auto* found = markets::find(settings.market_)) {
    return *found;
  }
  throw std::invalid_argument("unknown market '" + settings.market_ + "' (kr, us, crypto, crypto-usdt)");
}

/**
 * @brief Returns the currency of a run.
 * @param settings The settings.
 * @return The currency.
 * @throws std::invalid_argument for an unknown market.
 */
inline Currency currency_of(const Settings& settings) {
  return Currency{market_of(settings).market_.currency_};
}

/**
 * @brief Returns the starting cash of a run.
 * @param settings The settings.
 * @return The cash, in the market's currency.
 * @throws std::invalid_argument for an unknown market or a cash that is no decimal.
 */
inline Decimal64 cash_of(const Settings& settings) {
  return settings.cash_ ? Decimal64::parse(*settings.cash_) : Decimal64(market_of(settings).cash_, 0);
}

/**
 * @brief Returns the regular session of a run's market, at a fixed offset from UTC.
 * @param settings The settings.
 * @return The window.
 * @throws std::invalid_argument for an unknown market.
 */
inline strategy::SessionWindow session_of(const Settings& settings) {
  const auto& market = market_of(settings).market_;
  return {market.open_, market.close_, market.utc_offset_, "the regular session of market " + settings.market_};
}

/**
 * @brief Makes the reference data of a symbol.
 * @param settings The settings: the market and its price rule.
 * @param symbol The symbol.
 * @return The instrument.
 * @throws std::invalid_argument for an unknown market or price rule.
 */
inline Instrument instrument_of(const Settings& settings, const std::string& symbol) {
  auto instrument = market_of(settings).instrument(symbol);
  if (settings.price_rule_) {
    if (*settings.price_rule_ != "us-equity" || settings.market_ != "us") {
      throw std::invalid_argument("price_rule is 'us-equity', for market 'us'");
    }
    instrument.price_rule_ = us::equity_price_rule();
  }
  return instrument;
}

/**
 * @brief Maps each symbol to its instrument's id.
 * @param market The market.
 * @param symbols The symbols.
 * @return The ids.
 */
inline std::unordered_map<std::string, InstrumentId> ids_of(
  const BrokerMarket& market, const std::vector<std::string>& symbols
) {
  std::unordered_map<std::string, InstrumentId> ids;
  for (const auto& symbol : symbols) {
    ids.emplace(symbol, InstrumentId{market.country_, market.venue_, symbol});
  }
  return ids;
}

/**
 * @brief Maps each symbol of a replay to its instrument's id.
 * @param settings The settings.
 * @param symbols The symbols.
 * @return The ids.
 * @throws std::invalid_argument for an unknown market.
 */
inline std::unordered_map<std::string, InstrumentId> ids_of(
  const Settings& settings, const std::vector<std::string>& symbols
) {
  return ids_of(market_of(settings).market_, symbols);
}

/**
 * @brief Reads an interval.
 * @param text A count and a unit, such as `5m` or `1d`.
 * @return The interval.
 * @throws std::invalid_argument for any other text.
 */
inline BarInterval parse_interval(const std::string& text) {
  if (const auto interval = bar_interval_named(text)) {
    return *interval;
  }
  throw std::invalid_argument("unknown interval '" + text + "': a count and a unit, such as 1m, 5m, 1h or 1d");
}

/**
 * @brief Reads what a bar's time is.
 * @param text `open` or `close`.
 * @return The stamp.
 * @throws std::invalid_argument for any other text.
 */
inline BarStamp parse_stamp(const std::string& text) {
  if (text == "open") {
    return BarStamp::OPEN;
  }
  if (text == "close") {
    return BarStamp::CLOSE;
  }
  throw std::invalid_argument("stamp is 'open' (the time is the period's start) or 'close' (its end)");
}

/** @brief Converts ns since the epoch. @param ns The ns. @return The instant. */
inline TimePoint from_ns(std::int64_t ns) {
  return TimePoint{std::chrono::duration_cast<TimePoint::duration>(std::chrono::nanoseconds(ns))};
}

/**
 * @brief Converts one value of a row to an exact decimal.
 * @param value The value.
 * @param scale The decimal places kept.
 * @param field The column, for the message.
 * @param row The row's number, for the message.
 * @return The decimal.
 * @throws std::invalid_argument for a value no decimal of that scale holds.
 */
inline Decimal64 exact(double value, std::uint8_t scale, const char* field, std::size_t row) {
  const auto decimal = analytics::to_decimal(value, scale);
  if (!decimal) {
    throw std::invalid_argument(
      std::string(field) + " at row " + std::to_string(row) + " is not a representable decimal"
    );
  }
  return *decimal;
}

/**
 * @brief Checks a number of decimal places.
 * @param scale The number.
 * @return The number.
 * @throws std::invalid_argument outside 0 to 18.
 */
inline std::uint8_t checked_scale(int scale) {
  if (scale < 0 || scale > 18) {
    throw std::invalid_argument("scale is 0 to 18");
  }
  return static_cast<std::uint8_t>(scale);
}

/**
 * @brief Makes a bar of one row.
 * @param time The bar's time, ns since the epoch (UTC).
 * @param open The open; NaN where the source has none.
 * @param high The high.
 * @param low The low.
 * @param close The close.
 * @param volume The volume.
 * @param scale The decimal places kept.
 * @param row The row's number, for a message.
 * @return The bar.
 * @throws std::invalid_argument as `exact`.
 */
inline algotradelib::Bar bar_of(
  std::int64_t time, double open, double high, double low, double close, double volume, std::uint8_t scale,
  std::size_t row
) {
  algotradelib::Bar bar;
  bar.timestamp_ = from_ns(time);
  if (!std::isnan(open)) {
    bar.open_ = exact(open, scale, "open", row);
  }
  bar.high_ = exact(high, scale, "high", row);
  bar.low_ = exact(low, scale, "low", row);
  bar.close_ = exact(close, scale, "close", row);
  bar.volume_ = exact(volume, scale, "volume", row);
  return bar;
}

/**
 * @brief Puts a series in time order and fills its period ends.
 * @param series The series; rows out of order are sorted stably.
 * @param first_row The number of the first row, for a message: 0 or 1.
 * @throws std::invalid_argument for two rows of the same period, naming both as they were given.
 */
inline void order_series(Series& series, std::size_t first_row) {
  const auto n = series.bars_.size();
  std::vector<std::size_t> rows(n);
  std::iota(rows.begin(), rows.end(), std::size_t{0});
  const auto earlier = [&series](std::size_t a, std::size_t b) {
    return series.bars_[a].timestamp_ < series.bars_[b].timestamp_;
  };
  if (!std::is_sorted(rows.begin(), rows.end(), earlier)) {
    std::stable_sort(rows.begin(), rows.end(), earlier);
    std::vector<algotradelib::Bar> sorted;
    sorted.reserve(n);
    for (const auto row : rows) {
      sorted.push_back(series.bars_[row]);
    }
    series.bars_ = std::move(sorted);
  }
  series.ends_.clear();
  series.ends_.reserve(n);
  for (std::size_t i = 0; i < n; ++i) {
    series.ends_.push_back(bar_period_end(series.bars_[i], series.interval_, series.stamp_));
    if (i > 0 && !(series.ends_[i - 1] < series.ends_[i])) {
      throw std::invalid_argument(
        series.symbol_ + ": rows " + std::to_string(rows[i - 1] + first_row) + " and " +
        std::to_string(rows[i] + first_row) + " are bars for the same period"
      );
    }
  }
}

} // namespace bindings
} // namespace algotradelib
