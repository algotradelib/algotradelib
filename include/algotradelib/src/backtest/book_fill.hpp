#pragma once

#include "./fill.hpp"

#include "../strategy/event.hpp"

#include <algotradelib/core>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace algotradelib {
namespace backtest {

/**
 * @file
 * @brief A fill model for replays given recorded books and trades: takers walk the levels shown, resting limits wait
 *   in one queue per price behind the size shown, and each trade is spent once.
 *
 * `Backtester<Strategy, CapsType, BookFillModel>` uses it; `NextBarFillModel` and every bar replay are unchanged.
 */

/**
 * @brief One recorded book, with the importer's statement of whether it belongs to continuous trading.
 *
 * Fed with `Backtester::feed(const RecordedBook&, std::optional<bool>)` under a `BookFillModel` only. Only a book marked `continuous_` can fill
 * anything; the replay applies no exchange windows, so whoever imports a recording sets it only for intervals it can
 * qualify, and writes a book with no levels, or one not marked continuous, at every break it knows of (a disconnect, a
 * detected drop, an auction window's opening), stamped at the break.
 *
 * A book is refused unless every level has a positive price and a size the replay holds (`book_quantity_scale`), the
 * asks rise and the bids fall strictly from the best, and, unless it is indicative, the best bid is below the best ask.
 */
struct RecordedBook {
  /** @brief The book, keyed by the instrument subscribed; the book's own venue is the tape it came from. */
  strategy::DepthEvent event_;
  /** @brief Whether the importer qualified the book as continuous trading; `false` makes it a gap. */
  bool continuous_{false};
};

/**
 * @brief One recorded trade from one venue's tape, with the importer's statement of whether it belongs to continuous
 *   trading.
 *
 * Fed with `Backtester::feed(const RecordedTrade&, std::optional<bool>)` under a `BookFillModel` only. Take trades from
 * one lane of one tape: a merged lane can repeat a venue's trades (Kiwoom's merged lane repeats NXT's), so a tape built
 * from two lanes counts trades twice. A continuous trade is refused unless its price is positive and its quantity one
 * the replay holds (`book_quantity_scale`).
 */
struct RecordedTrade {
  /** @brief The instrument subscribed, the key of its books and of the orders the trade can fill. */
  InstrumentId instrument_;
  /** @brief The feed's tape, as a book's `instrument_.venue_` is; not the venue the trade executed on. */
  Venue tape_{Venue::UNSPECIFIED};
  /** @brief The trade price. */
  Decimal64 price_;
  /** @brief The quantity traded. */
  Decimal64 quantity_;
  /** @brief The aggressor, as the feed stated it; `UNKNOWN` spends nothing. */
  TradeSide side_{TradeSide::UNKNOWN};
  /** @brief Whether the importer qualified the trade as continuous trading; `false` makes it a gap. */
  bool continuous_{false};
  /** @brief When the trade was received, on the recording machine's clock; the replay orders events by it. */
  std::chrono::system_clock::time_point received_at_{};
  /** @brief When the exchange says it executed, if the feed gave a time. */
  std::optional<std::chrono::system_clock::time_point> exchange_time_;
};

/**
 * @brief The most fractional digits a quantity has under a `BookFillModel`: recorded sizes, trade quantities and order
 *   quantities.
 *
 * A quantity the replay holds is positive, has at most this many fractional digits as stored (`Decimal64::scale`), and
 * is below 10^`book_quantity_digits`. Its coefficient at this scale is then below 10^18, and the sum or difference of
 * two such quantities below 2 x 10^18, inside `Decimal64`'s 64-bit coefficient (about 9.2 x 10^18): every walk, queue,
 * fill and remainder the model computes is exact. Eight places reach the finest unit in common use (10^-8, a bitcoin's
 * satoshi); a finer quantity is refused where it enters, not halted on mid-replay.
 */
inline constexpr std::uint8_t book_quantity_scale = 8;

/** @brief The most integer digits a quantity has under a `BookFillModel`; see `book_quantity_scale`. */
inline constexpr int book_quantity_digits = 10;

/**
 * @brief Whether a quantity is one a `BookFillModel` holds: positive, at most `book_quantity_scale` fractional digits,
 *   and below 10^`book_quantity_digits`.
 * @param quantity The quantity.
 * @return Whether it is held.
 */
inline bool book_quantity_held(const Decimal64& quantity) noexcept {
  if (quantity.coefficient() <= 0 || quantity.scale() > book_quantity_scale) {
    return false;
  }
  std::int64_t limit = 1;
  for (int digit = 0; digit < book_quantity_digits + quantity.scale(); ++digit) {
    limit *= 10;
  }
  return quantity.coefficient() < limit;
}

/**
 * @brief The book fill model: an order arrives a stated latency after its decision, takes from the levels of the first
 *   matchable book after that, and rests behind the size shown at its price, filled by later trades from the other
 *   side.
 *
 * It holds a `NextBarFillModel` for costs only: commission, institution fee and sale tax are charged per execution
 * (`NextBarFillModel::execute`). The book sets the price, so slippage and a market-price rule are refused.
 */
class BookFillModel {
public:
  /**
   * @brief Constructs a model.
   * @param costs The costs, charged per execution; its limit-price choice is not read (resting fills trade at the
   *   limit, takers at each level's price).
   * @param latency How long after its decision an order arrives; zero is allowed, and an order still never meets the
   *   book it was decided on.
   * @param route The run's route, standing for the live binding's default route: an order naming no venue is given
   *   it, and one naming another venue is refused at placement.
   * @throws std::invalid_argument if the latency is negative, or `costs` has slippage or a market-price rule.
   */
  BookFillModel(NextBarFillModel costs, std::chrono::system_clock::duration latency, Venue route = Venue::UNSPECIFIED)
  : costs_(std::move(costs)), latency_(latency), route_(route) {
    if (latency_ < std::chrono::system_clock::duration::zero()) {
      throw std::invalid_argument("a book fill model's latency must not be negative");
    }
    if (costs_.slippage().basis_points_.coefficient() != 0 || costs_.slippage().ticks_ != 0) {
      throw std::invalid_argument("a book fill model takes no slippage: the book sets the price");
    }
    if (costs_.has_market_price_rule()) {
      throw std::invalid_argument("a book fill model takes no market-price rule: the book sets the price");
    }
  }

  /**
   * @brief Returns the cost model.
   * @return The costs charged per execution.
   */
  const NextBarFillModel& costs() const noexcept {
    return costs_;
  }

  /**
   * @brief Returns the order latency.
   * @return How long after its decision an order arrives.
   */
  std::chrono::system_clock::duration latency() const noexcept {
    return latency_;
  }

  /**
   * @brief Returns the run's route.
   * @return The venue an order naming none is given.
   */
  Venue route() const noexcept {
    return route_;
  }

private:
  NextBarFillModel costs_;
  std::chrono::system_clock::duration latency_;
  Venue route_;
};

/**
 * @brief Tells a book fill model from the bar model.
 * @tparam T The fill model type.
 */
template <typename T>
struct is_book_fill_model : std::false_type {};

/** @brief `BookFillModel` is a book fill model. */
template <>
struct is_book_fill_model<BookFillModel> : std::true_type {};

/** @brief `is_book_fill_model<T>::value`. */
template <typename T>
inline constexpr bool is_book_fill_model_v = is_book_fill_model<T>::value;

/// \cond ATL_BOOK_FILL_DETAIL
namespace book_detail {

// What a book or trade on a tape means for the run's route: used, used and counted as approximate, or refused.
enum class TapeCell {
  USED,
  COUNTED,
  REFUSED,
};

// The route's cell for a tape: a venue route takes only its own venue's tape; SOR takes any tape but an unspecified one,
// counted; an unrouted run takes any named tape, a merged one counted.
inline TapeCell tape_cell(Venue route, Venue tape) noexcept {
  if (tape == Venue::UNSPECIFIED) {
    return TapeCell::REFUSED;
  }
  switch (route) {
    case Venue::KRX:
    case Venue::NXT:
    case Venue::UPBIT:
      return tape == route ? TapeCell::USED : TapeCell::REFUSED;
    case Venue::COMBINED:
      return TapeCell::COUNTED;
    case Venue::UNSPECIFIED:
      return tape == Venue::COMBINED ? TapeCell::COUNTED : TapeCell::USED;
  }
  return TapeCell::REFUSED;
}

// The arrival `latency` after `at`, or the latest representable instant when the sum does not fit: an order arriving
// then meets no book.
inline std::chrono::system_clock::time_point arrival_after(
  std::chrono::system_clock::time_point at, std::chrono::system_clock::duration latency
) noexcept {
  const auto latest = std::chrono::system_clock::time_point::max();
  // `latency` is never negative, so `latest - latency` fits.
  return latest - latency < at ? latest : at + latency;
}

// Whether two prices are the same number, whatever their scale.
inline bool same_price(const Decimal64& lhs, const Decimal64& rhs) {
  return !decimal_less(lhs, rhs) && !decimal_less(rhs, lhs);
}

// Whether `price` is better than `other` for a resting order on `side`: higher for a buy, lower for a sell.
inline bool better(OrderSide side, const Decimal64& price, const Decimal64& other) {
  return side == OrderSide::BUY ? decimal_less(other, price) : decimal_less(price, other);
}

// The levels an order on `side` rests on (bids for a buy) and the ones it takes from.
inline const std::vector<DepthLevel>& own_side(const DepthSnapshot& book, OrderSide side) noexcept {
  return side == OrderSide::BUY ? book.bids_ : book.asks_;
}

inline const std::vector<DepthLevel>& opposite_side(const DepthSnapshot& book, OrderSide side) noexcept {
  return side == OrderSide::BUY ? book.asks_ : book.bids_;
}

// The size a side shows at a price, or nothing when it shows no level there.
inline std::optional<Decimal64> shown_at(const std::vector<DepthLevel>& levels, const Decimal64& price) {
  for (const auto& level : levels) {
    if (same_price(level.price_, price)) {
      return level.quantity_;
    }
  }
  return std::nullopt;
}

// The size ahead of the first of our orders joining at `price` on `side`: the size shown there; zero inside the spread
// or between two levels shown; unknown beyond the deepest level shown, or when the side shows none.
inline std::optional<Decimal64> ahead_on_join(const DepthSnapshot& book, OrderSide side, const Decimal64& price) {
  const auto& levels = own_side(book, side);
  if (levels.empty()) {
    return std::nullopt;
  }
  if (const auto shown = shown_at(levels, price)) {
    return shown;
  }
  if (better(side, levels.back().price_, price)) {
    return std::nullopt;
  }
  return Decimal64::parse("0");
}

// Caps a known size ahead at the size a new book shows at the price, and sets an unknown one; a price the book does not
// show keeps its value, so newly shown size never moves an order back.
inline void cap_ahead(std::optional<Decimal64>& ahead, const std::vector<DepthLevel>& levels, const Decimal64& price) {
  const auto shown = shown_at(levels, price);
  if (!shown) {
    return;
  }
  if (!ahead || decimal_less(*shown, *ahead)) {
    ahead = shown;
  }
}

// Whether an order takes at a book: a market order, or a limit at or through the opposite best.
inline bool marketable(const strategy::PlannedOrder& order, const DepthSnapshot& book) {
  if (order.type_ == OrderType::MARKET) {
    return true;
  }
  const auto& levels = opposite_side(book, order.side_);
  if (levels.empty() || !order.price_) {
    return false;
  }
  return !better(order.side_, levels.front().price_, *order.price_);
}

// What a taker took from one level: its price and quantity.
struct Leg {
  Decimal64 price_;
  Decimal64 quantity_;
};

// The size taken at `price`, from what this replay's takers already took from the current book.
inline Decimal64 taken_at(const std::vector<std::pair<Decimal64, Decimal64>>& taken, const Decimal64& price) {
  for (const auto& entry : taken) {
    if (same_price(entry.first, price)) {
      return entry.second;
    }
  }
  return Decimal64::parse("0");
}

// The value of a sum or difference of held quantities (`book_quantity_held`), which is always exact; an empty one means
// a quantity entered without the boundary checks, a defect in the library.
inline Decimal64 exact(const std::optional<Decimal64>& value) {
  if (!value) {
    throw std::logic_error("a book fill quantity outside book_quantity_scale reached the replay's arithmetic");
  }
  return *value;
}

// Walks the opposite side from its best level, at each level's price, up to `limit` (none for a market order), never
// past the deepest level shown, each level's size less what was already taken from it; one leg per level.
inline std::vector<Leg> walk(
  const DepthSnapshot& book, OrderSide side, const std::optional<Decimal64>& limit, const Decimal64& quantity,
  const std::vector<std::pair<Decimal64, Decimal64>>& taken
) {
  const auto zero = Decimal64::parse("0");
  std::vector<Leg> legs;
  auto left = quantity;
  for (const auto& level : opposite_side(book, side)) {
    if (!decimal_less(zero, left)) {
      break;
    }
    if (limit && better(side, level.price_, *limit)) {
      break;
    }
    const auto available = exact(decimal_subtract(level.quantity_, taken_at(taken, level.price_)));
    if (!decimal_less(zero, available)) {
      continue;
    }
    const auto take = decimal_less(available, left) ? available : left;
    legs.push_back(Leg{level.price_, take});
    left = exact(decimal_subtract(left, take));
  }
  return legs;
}

// Refuses a recorded book whose levels are not best-first with positive prices and held sizes, or that is crossed
// without being indicative.
inline void check_recorded_book(const DepthSnapshot& book) {
  const auto check_side = [](const std::vector<DepthLevel>& levels, bool rising) {
    for (std::size_t at = 0; at < levels.size(); ++at) {
      const auto& level = levels[at];
      if (!decimal_less(Decimal64::parse("0"), level.price_) || !book_quantity_held(level.quantity_)) {
        throw std::invalid_argument(
          "a recorded book level with a price not above zero, or a size not positive or finer than the replay holds "
          "(book_quantity_scale)"
        );
      }
      if (
        at > 0 &&
        !(
          rising ? decimal_less(levels[at - 1].price_, level.price_) : decimal_less(level.price_, levels[at - 1].price_)
        )
      ) {
        throw std::invalid_argument("a recorded book side not strictly best-first: asks rise, bids fall");
      }
    }
  };
  check_side(book.asks_, true);
  check_side(book.bids_, false);
  if (
    !book.indicative_ && !book.asks_.empty() && !book.bids_.empty() &&
    !decimal_less(book.bids_.front().price_, book.asks_.front().price_)
  ) {
    throw std::invalid_argument("a recorded book crossed or locked without being indicative");
  }
}

// Refuses a continuous recorded trade without a positive price or a held quantity; a gap trade signals only the gap.
inline void check_recorded_trade(const Decimal64& price, const Decimal64& quantity) {
  if (!decimal_less(Decimal64::parse("0"), price) || !book_quantity_held(quantity)) {
    throw std::invalid_argument(
      "a continuous recorded trade with a price not above zero, or a quantity not positive or finer than the replay "
      "holds (book_quantity_scale)"
    );
  }
}

// Whether a book can fill: marked continuous, a level on at least one side, not an auction's expected book, and the
// phase at its arrival `OPEN`. A book that is not matchable is a gap for its key.
inline bool book_matchable(const DepthSnapshot& book, bool continuous, strategy::MarketPhase phase) {
  return continuous && (!book.bids_.empty() || !book.asks_.empty()) && !book.indicative_ &&
    phase == strategy::MarketPhase::OPEN;
}

} // namespace book_detail
/// \endcond

} // namespace backtest
} // namespace algotradelib
