#include <algotradelib/analytics>
#include <algotradelib/krx>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <limits>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace algotradelib;
namespace math = algotradelib::math;
using analytics::bar_field_index;
using analytics::missing;
using analytics::observed;
using analytics::round_scalar_to_tick;
using analytics::Scalar;
using analytics::to_decimal;
using analytics::to_scalar;

TEST_CASE("a value too large for an exact decimal is refused, not wrapped") {
  const Scalar huge = 1e30;
  REQUIRE_FALSE(to_decimal(huge, 0).has_value());
  REQUIRE_FALSE(to_decimal(-huge, 0).has_value());

  // Scaling is what overflows first for a large value at a fine scale.
  REQUIRE_FALSE(to_decimal(1e18, 4).has_value());
  REQUIRE(to_decimal(1e15, 0).has_value());

  // 2^63 is the double `INT64_MAX` converts to, and does not fit.
  REQUIRE_FALSE(to_decimal(9223372036854775808.0, 0).has_value());
  REQUIRE(to_decimal(-9223372036854775808.0, 0).has_value());
}

TEST_CASE("a scalar rounds half away from zero without rounding the addition first") {
  CHECK(to_decimal(2.5, 0)->coefficient() == 3);
  CHECK(to_decimal(-2.5, 0)->coefficient() == -3);
  // The largest double below one half: adding 0.5 rounds the sum up to exactly 1.
  CHECK(to_decimal(0.49999999999999994, 0)->coefficient() == 0);
  CHECK(to_decimal(-0.49999999999999994, 0)->coefficient() == 0);
  // An odd integer between 2^52 and 2^53 is exact; adding 0.5 would move it to the next even one.
  CHECK(to_decimal(4503599627370497.0, 0)->coefficient() == 4503599627370497LL);
}

TEST_CASE("a decimal converts to the nearest double, as its text parses") {
  // 16896.7559 is a split-adjusted close that four successive divisions put an ulp low.
  for (
    const char* text :
    {"0.07", "0.29", "185.71", "16896.7559", "98765.43219", "1234567.891234", "-0.1", "70000.5", "70000", "0.000001",
      "9007199254740.991"}
  ) {
    REQUIRE(to_scalar(Decimal64::parse(text)) == std::strtod(text, nullptr));
  }
  // The edges of the promise: 53 bits of coefficient, either sign, and 22 places.
  const std::int64_t widest = (std::int64_t{1} << 53) - 1;
  for (
    const auto& value :
    {Decimal64(1, 22), Decimal64(-1, 22), Decimal64(widest, 22), Decimal64(-widest, 22),
      Decimal64(7612685828371001, 15), Decimal64(widest, 0), Decimal64(std::numeric_limits<std::int64_t>::min(), 0)}
  ) {
    REQUIRE(to_scalar(value) == std::strtod(value.str().c_str(), nullptr));
  }
}

TEST_CASE("the route from a computed value to an order price is narrow") {
  const auto rule = krx::equity_price_rule();

  REQUIRE(round_scalar_to_tick(70123.7, rule, OrderSide::BUY)->str() == "70100");
  REQUIRE(round_scalar_to_tick(70123.7, rule, OrderSide::SELL)->str() == "70200");

  REQUIRE(round_scalar_to_tick(70100.0, rule, OrderSide::BUY)->str() == "70100");

  REQUIRE_FALSE(round_scalar_to_tick(missing(), rule, OrderSide::BUY).has_value());

  // A KRX warrant: the library carries no ladder for it.
  const auto warrant = krx::price_rule_for(SecurityType::STOCK_WARRANT);
  REQUIRE_FALSE(round_scalar_to_tick(34567.8, warrant, OrderSide::BUY).has_value());

  // A market quoting in free decimals rounds to the requested scale, in the order's favour.
  const auto free = PriceRule::unconstrained();
  REQUIRE(round_scalar_to_tick(185.7049, free, OrderSide::BUY, 2)->str() == "185.70");
  REQUIRE(round_scalar_to_tick(185.7051, free, OrderSide::BUY, 2)->str() == "185.70");
  REQUIRE(round_scalar_to_tick(185.7049, free, OrderSide::SELL, 2)->str() == "185.71");
}

TEST_CASE("a computed price never crosses its value on the way to the grid") {
  const auto rule = krx::equity_price_rule();
  // Rounding to the nearest won first would give 2000: above the buy, below the sell.
  REQUIRE(round_scalar_to_tick(1999.8, rule, OrderSide::BUY)->str() == "1999");
  REQUIRE(round_scalar_to_tick(2000.2, rule, OrderSide::SELL)->str() == "2005");

  const auto free = PriceRule::unconstrained();
  for (const char* text : {"185.71", "0.29", "70100", "1234.57", "98765.43219", "1234567.891234"}) {
    const auto decimal = Decimal64::parse(text);
    const auto scalar = analytics::to_scalar(decimal);
    for (const auto side : {OrderSide::BUY, OrderSide::SELL}) {
      const auto price = round_scalar_to_tick(scalar, free, side, decimal.scale());
      REQUIRE(price);
      REQUIRE_FALSE(decimal_less(*price, decimal));
      REQUIRE_FALSE(decimal_less(decimal, *price));
    }
  }
}

namespace {

using analytics::Alignment;
using analytics::BarField;
using analytics::Panel;
using analytics::SeriesFrame;
using analytics::TimeIndex;

/** Returns an instant `day` days after a fixed origin, so tests read by number. */
TimeIndex::Instant day_of(int day) {
  return std::chrono::system_clock::time_point{} + std::chrono::hours(24 * day);
}

/** Returns a one-day bar closing at `close`, stamped on `day`. */
Bar day_bar(int day, const char* close) {
  Bar bar;
  bar.timestamp_ = day_of(day);
  bar.open_ = Decimal64::parse(close);
  bar.high_ = Decimal64::parse(close);
  bar.low_ = Decimal64::parse(close);
  bar.close_ = Decimal64::parse(close);
  bar.volume_ = Decimal64::parse("1000");
  return bar;
}

/** Returns a series for `symbol` whose bars fall on the listed days. */
BarSeries series_for(const char* symbol, std::vector<std::pair<int, const char*>> closes) {
  BarSeries series;
  series.instrument_ = InstrumentId{Country::KR, Venue::KRX, symbol};
  series.interval_ = BarInterval{1, BarUnit::DAY};
  series.stamp_ = BarStamp::OPEN;
  series.currency_ = Currency::krw();
  for (const auto& entry : closes) {
    series.bars_.push_back(day_bar(entry.first, entry.second));
  }
  return series;
}

} // namespace

TEST_CASE("an as-of lookup never reaches forward") {
  const TimeIndex index(std::vector<TimeIndex::Instant>{day_of(1), day_of(3), day_of(7)});

  REQUIRE(index.asof(day_of(1)) == 0);
  REQUIRE(index.asof(day_of(2)) == 0);
  REQUIRE(index.asof(day_of(3)) == 1);
  REQUIRE(index.asof(day_of(100)) == 2);

  REQUIRE_FALSE(index.asof(day_of(0)).has_value());

  REQUIRE(index.find(day_of(3)) == 1);
  REQUIRE_FALSE(index.find(day_of(2)).has_value());
}

TEST_CASE("bars become a frame once, and an absent value stays unobserved") {
  auto series = series_for("005930", {{1, "70000"}, {2, "71000"}, {3, "72000"}});
  // A day on which nothing traded has no open.
  series.bars_[1].open_.reset();

  const auto frame = analytics::from_bars(series);
  REQUIRE(frame.rows() == 3);
  REQUIRE(frame.columns() == analytics::bar_field_count);
  REQUIRE(frame.instrument().symbol_ == "005930");

  REQUIRE(frame.close()[0] == 70000.0);
  REQUIRE(frame.close()[2] == 72000.0);
  REQUIRE(observed(frame.open()[0]));
  REQUIRE_FALSE(observed(frame.open()[1]));

  REQUIRE_FALSE(observed(frame.at(0, BarField::TRADED_VALUE)));

  REQUIRE(frame.time().at(1) == day_of(2));
  REQUIRE(frame.time().asof(day_of(2)) == 1);
}

TEST_CASE("an out-of-order series is refused rather than indexed") {
  BarSeries backwards;
  backwards.instrument_ = InstrumentId{Country::KR, Venue::KRX, "005930"};
  backwards.bars_.push_back(day_bar(3, "72000"));
  backwards.bars_.push_back(day_bar(1, "70000"));
  REQUIRE_FALSE(backwards.ascending());
  REQUIRE_THROWS_AS(analytics::from_bars(backwards), std::invalid_argument);
}

TEST_CASE("panel alignment must be stated, and each choice answers differently") {
  // The second instrument did not trade on day 2, the first not on day 4.
  const std::vector<BarSeries> universe = {
    series_for("005930", {{1, "100"}, {2, "110"}, {3, "120"}}),
    series_for("000660", {{1, "200"}, {3, "220"}, {4, "230"}}),
  };

  SECTION("the union leaves gaps unobserved and invents nothing") {
    const auto panel = Panel::from_bars(universe, BarField::CLOSE, Alignment::UNION_UNOBSERVED);
    REQUIRE(panel.rows() == 4);
    REQUIRE(panel.columns() == 2);
    REQUIRE(panel.alignment() == Alignment::UNION_UNOBSERVED);

    REQUIRE(panel.at(1, 0) == 110.0);
    REQUIRE_FALSE(observed(panel.at(1, 1))); // second instrument did not trade
    REQUIRE_FALSE(observed(panel.at(3, 0))); // first instrument did not trade
    REQUIRE(panel.at(3, 1) == 230.0);
  }

  SECTION("the intersection keeps only complete rows") {
    const auto panel = Panel::from_bars(universe, BarField::CLOSE, Alignment::INTERSECTION);
    REQUIRE(panel.rows() == 2);
    REQUIRE(panel.time().at(0) == day_of(1));
    REQUIRE(panel.time().at(1) == day_of(3));

    for (std::size_t row = 0; row < panel.rows(); ++row) {
      for (std::size_t column = 0; column < panel.columns(); ++column) {
        REQUIRE(observed(panel.at(row, column)));
      }
    }
  }

  SECTION("a forward fill carries the last observation and never fills before the first") {
    const auto panel = Panel::from_bars(universe, BarField::CLOSE, Alignment::FORWARD_FILL);
    REQUIRE(panel.rows() == 4);

    // Day 2 carries the second instrument's day-1 price.
    REQUIRE(panel.at(1, 1) == 200.0);

    // Day 4 carries the first instrument's day-3 price.
    REQUIRE(panel.at(3, 0) == 120.0);
  }

  SECTION("a filled gap makes a return read as zero and then jump") {
    // Nothing traded on day 2, so its return is zero and the whole move lands on day 3.
    const auto panel = Panel::from_bars(universe, BarField::CLOSE, Alignment::FORWARD_FILL);
    const auto second = panel.column(1);
    REQUIRE((second[1] - second[0]) == 0.0);
    REQUIRE((second[2] - second[1]) == 20.0);
  }

  SECTION("a forward fill leaves an instrument's pre-history unobserved") {
    const std::vector<BarSeries> staggered = {
      series_for("005930", {{1, "100"}, {2, "110"}}),
      series_for("000660", {{2, "200"}}),
    };
    const auto panel = Panel::from_bars(staggered, BarField::CLOSE, Alignment::FORWARD_FILL);
    REQUIRE(panel.rows() == 2);

    REQUIRE_FALSE(observed(panel.at(0, 1)));
    REQUIRE(panel.at(1, 1) == 200.0);
  }
}

TEST_CASE("a panel locates an instrument by identity and reports its own shape") {
  const std::vector<BarSeries> universe = {
    series_for("005930", {{1, "100"}}),
    series_for("000660", {{1, "200"}}),
  };
  const auto panel = Panel::from_bars(universe, BarField::VOLUME, Alignment::INTERSECTION);

  REQUIRE(panel.field() == BarField::VOLUME);
  REQUIRE(panel.find(InstrumentId{Country::KR, Venue::KRX, "000660"}) == 1);

  REQUIRE_FALSE(panel.find(InstrumentId{Country::KR, Venue::COMBINED, "000660"}).has_value());

  REQUIRE(Panel::from_bars({}, BarField::CLOSE, Alignment::INTERSECTION).rows() == 0);
  REQUIRE(analytics::alignment_name(Alignment::FORWARD_FILL) == "forward_fill");
  REQUIRE(analytics::bar_field_name(BarField::CLOSE) == "close");
}

TEST_CASE("aligning a panel walks both indices and stops at their edges") {
  const std::vector<BarSeries> staggered = {
    series_for("005930", {{1, "100"}, {2, "110"}, {3, "120"}, {4, "130"}}),
    series_for("000660", {{2, "200"}, {3, "210"}}),
  };

  SECTION("an exact alignment matches only where both reported") {
    const auto panel = Panel::from_bars(staggered, BarField::CLOSE, Alignment::UNION_UNOBSERVED);
    REQUIRE(panel.rows() == 4);

    // Before the second instrument's history, and after it.
    REQUIRE_FALSE(observed(panel.at(0, 1)));
    REQUIRE(panel.at(1, 1) == 200.0);
    REQUIRE(panel.at(2, 1) == 210.0);
    REQUIRE_FALSE(observed(panel.at(3, 1)));

    for (std::size_t row = 0; row < panel.rows(); ++row) {
      REQUIRE(observed(panel.at(row, 0)));
    }
  }

  SECTION("a carried alignment stops before the first and holds after the last") {
    const auto panel = Panel::from_bars(staggered, BarField::CLOSE, Alignment::FORWARD_FILL);

    REQUIRE_FALSE(observed(panel.at(0, 1)));

    REQUIRE(panel.at(3, 1) == 210.0);
  }

  SECTION("a source entirely outside the target contributes nothing") {
    const std::vector<BarSeries> disjoint = {
      series_for("005930", {{1, "100"}, {2, "110"}}),
      series_for("000660", {{50, "900"}}),
    };
    const auto panel = Panel::from_bars(disjoint, BarField::CLOSE, Alignment::INTERSECTION);
    REQUIRE(panel.rows() == 0);
    REQUIRE(panel.columns() == 2);
  }
}

TEST_CASE("a series buffer keeps the last observations in one contiguous run") {
  analytics::SeriesBuffer buffer(4, 1);
  REQUIRE(buffer.capacity() == 4);
  REQUIRE(buffer.fields() == 1);
  REQUIRE(buffer.empty());
  REQUIRE_FALSE(buffer.full());

  for (int value = 1; value <= 4; ++value) {
    buffer.push(day_of(value), std::vector<math::Scalar>{double(value)});
  }
  REQUIRE(buffer.size() == 4);
  REQUIRE(buffer.full());

  const auto series = buffer.column(std::size_t{0});
  REQUIRE(series.size() == 4);
  REQUIRE(series[0] == 1.0);
  REQUIRE(series[3] == 4.0);

  // Oldest first.
  REQUIRE(buffer.instant(0) == day_of(1));
  REQUIRE(buffer.newest_instant() == day_of(4));

  buffer.push(day_of(5), std::vector<math::Scalar>{5.0});
  REQUIRE(buffer.size() == 4);
  REQUIRE(buffer.column(std::size_t{0})[0] == 2.0);
  REQUIRE(buffer.column(std::size_t{0})[3] == 5.0);
  REQUIRE(buffer.instant(0) == day_of(2));
}

TEST_CASE("a series buffer compacts at its amortized bound and never allocates for it") {
  constexpr std::size_t capacity = 8;
  analytics::SeriesBuffer buffer(capacity, 2);

  // Storage holds twice the capacity, so a compaction can happen only once per capacity pushes.
  constexpr std::size_t pushes = 800;
  for (std::size_t step = 0; step < pushes; ++step) {
    buffer.push(day_of(static_cast<int>(step)), std::vector<math::Scalar>{double(step), 0.0});
  }

  REQUIRE(buffer.size() == capacity);
  REQUIRE(buffer.compactions() <= pushes / capacity + 1);
  REQUIRE(buffer.compactions() >= pushes / (capacity * 2));

  const auto series = buffer.column(std::size_t{0});
  REQUIRE(series.size() == static_cast<math::Index>(capacity));
  for (std::size_t position = 0; position < capacity; ++position) {
    REQUIRE(series[static_cast<math::Index>(position)] == double(pushes - capacity + position));
  }

  REQUIRE(buffer.at(0, 0) == double(pushes - capacity));
  REQUIRE(buffer.newest_instant() == day_of(static_cast<int>(pushes - 1)));
}

TEST_CASE("a series buffer refuses an observation that would break its ordering") {
  analytics::SeriesBuffer buffer(3, 1);
  buffer.push(day_of(5), std::vector<math::Scalar>{1.0});

  REQUIRE_THROWS_AS(buffer.push(day_of(4), std::vector<math::Scalar>{2.0}), std::invalid_argument);
  REQUIRE_THROWS_AS(buffer.push(day_of(5), std::vector<math::Scalar>{2.0}), std::invalid_argument);
  REQUIRE_NOTHROW(buffer.push(day_of(6), std::vector<math::Scalar>{2.0}));

  REQUIRE_THROWS_AS(buffer.push(day_of(7), std::vector<math::Scalar>{1.0, 2.0}), std::invalid_argument);

  REQUIRE_THROWS_AS(analytics::SeriesBuffer(0, 1), std::invalid_argument);
  REQUIRE_THROWS_AS(analytics::SeriesBuffer(4, 0), std::invalid_argument);
  REQUIRE_THROWS_AS(analytics::SeriesBuffer(SIZE_MAX / 2 + 2, 1), std::length_error);
}

TEST_CASE("a series buffer takes a bar the way a live loop receives one") {
  analytics::SeriesBuffer buffer(2);
  REQUIRE(buffer.fields() == analytics::bar_field_count);

  auto first = day_bar(1, "70000");
  auto second = day_bar(2, "71000");
  // A trading day on which nothing traded has no open, and that stays unobserved here too.
  second.open_.reset();

  buffer.push(first);
  buffer.push(second);

  REQUIRE(buffer.size() == 2);
  REQUIRE(buffer.column(BarField::CLOSE)[0] == 70000.0);
  REQUIRE(buffer.column(BarField::CLOSE)[1] == 71000.0);
  REQUIRE(observed(buffer.column(BarField::OPEN)[0]));
  REQUIRE_FALSE(observed(buffer.column(BarField::OPEN)[1]));

  REQUIRE_FALSE(observed(buffer.column(BarField::TRADED_VALUE)[0]));

  buffer.clear();
  REQUIRE(buffer.empty());
  REQUIRE(buffer.capacity() == 2);
}

namespace {

/** Builds a series from a literal list, so a fixture reads as the numbers it is. */
math::Vector series(std::initializer_list<Scalar> values) {
  math::Vector result(static_cast<math::Index>(values.size()));
  math::Index row = 0;
  for (const Scalar value : values) {
    result[row++] = value;
  }
  return result;
}

} // namespace

TEST_CASE("a drawdown over nothing observable reports nothing rather than zero") {
  const math::Vector levels = math::unobserved(2);
  REQUIRE(levels.size() == 2);
  REQUIRE_FALSE(observed(levels[0]));
  REQUIRE_FALSE(observed(levels[1]));
  const auto worst = analytics::max_drawdown(levels);

  REQUIRE_FALSE(observed(worst.magnitude_));
  REQUIRE(worst.peak_row_ == -1);
  REQUIRE(worst.trough_row_ == -1);
}

TEST_CASE("a statistic that cannot exist says so, distinctly from having no data") {
  // Returns that never varied have no risk-adjusted return; too few returns have no answer yet.
  REQUIRE(math::is_undefined(analytics::sharpe(series({0.01, 0.01, 0.01}))));
  REQUIRE_FALSE(math::is_undefined(analytics::sharpe(series({0.01}))));

  // Nothing fell short of the target, so there is no downside risk to divide by.
  REQUIRE(math::is_undefined(analytics::sortino(series({0.01, 0.02, 0.03}))));

  // An equity curve at zero has not declined by a percentage; it is gone.
  REQUIRE(math::is_undefined(analytics::max_drawdown(series({0.0, 0.0})).magnitude_));
}

TEST_CASE("equal values that are not binary fractions are still a constant window") {
  // The computed mean of {0.1, 0.1, 0.1} is an ulp away from 0.1, so the deviation is not zero.
  const math::Vector tenth = series({0.1, 0.1, 0.1});
  REQUIRE((0.1 + 0.1 + 0.1) / 3.0 != 0.1); // the premise
  CHECK(math::is_undefined(analytics::sharpe(tenth)));

  // The gap's row is zero-filled for the sums; read as a value it would make the 12.34s look dispersed.
  const math::Vector level = series({12.34, missing(), 12.34, 12.34});
  REQUIRE((12.34 + 0.0 + 12.34 + 12.34) / 3.0 != 12.34); // the premise: a nonzero deviation
  CHECK(math::is_undefined(analytics::sharpe(level)));
}

TEST_CASE("a window of values one ulp apart keeps its dispersion") {
  const Scalar one = 1.0;
  const Scalar next = std::nextafter(one, 2.0);
  const math::Vector close = series({one, next, one});
  CHECK(observed(analytics::sharpe(close)));
}

TEST_CASE("bootstrap indices are the same on every standard library for a seed and a path") {
  using analytics::BlockScheme;
  // The standard's own reference value for the engine, and the draws below 2499 of seed 42, path 7.
  std::mt19937_64 engine;
  engine.discard(9999);
  CHECK(engine() == 9981545732273789042ULL);
  auto plain = analytics::bootstrap_indices(2499, BlockScheme::CIRCULAR, 1, 42, 7);
  plain.resize(5);
  CHECK(plain == std::vector<std::size_t>{2013, 135, 1036, 61, 302});
  CHECK(
    analytics::bootstrap_indices(12, BlockScheme::MOVING, 4, 42, 7) ==
    std::vector<std::size_t>{6, 7, 8, 9, 3, 4, 5, 6, 7, 8, 9, 10}
  );
  CHECK(
    analytics::bootstrap_indices(12, BlockScheme::CIRCULAR, 4, 42, 7) ==
    std::vector<std::size_t>{0, 1, 2, 3, 9, 10, 11, 0, 10, 11, 0, 1}
  );
  CHECK(
    analytics::bootstrap_indices(12, BlockScheme::STATIONARY, 4, 42, 7) ==
    std::vector<std::size_t>{0, 1, 2, 3, 11, 6, 0, 1, 9, 5, 6, 5}
  );
  CHECK(analytics::bootstrap_indices(3, BlockScheme::STATIONARY, 9, 1, 0).size() == 3);
  CHECK_THROWS_AS(analytics::bootstrap_indices(0, BlockScheme::STATIONARY, 1, 1, 0), std::invalid_argument);
  CHECK_THROWS_AS(analytics::bootstrap_indices(5, BlockScheme::STATIONARY, 0, 1, 0), std::invalid_argument);
  CHECK_THROWS_AS(analytics::bootstrap_indices(5, BlockScheme::MOVING, 6, 1, 0), std::invalid_argument);
}
