#pragma once

#include "./types.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <vector>

namespace algotradelib {

/** @brief The side of one trade, as the broker states it; never inferred. */
enum class TradeSide {
  /** @brief The broker stated no side (an auction print, or a field it left empty). */
  UNKNOWN,
  /** @brief A trade the buyer initiated. */
  BUY,
  /** @brief A trade the seller initiated. */
  SELL,
};

/**
 * @brief One row of a broker's trade stream, as its parser reads it.
 *
 * The totals are the trading day's running totals after the row, on the lane's tape, so the row covers the day volume
 * range `[cumulative_ - volume_, cumulative_)`.
 */
struct TradeRow {
  /** @brief The lane: the symbol's position in the universe given to the stream's `set_trades`. */
  std::size_t lane_{0};
  /** @brief The exchange's stamp of the row (of its last trade, when it holds several). */
  std::chrono::system_clock::time_point stamp_{};
  /** @brief The trading day, as `strategy::SessionWindow::local_date` dates the stamp. */
  Date day_;
  /** @brief The row's volume. */
  Decimal64 volume_;
  /** @brief The day's volume after the row. */
  Decimal64 cumulative_;
  /** @brief The day's buyer-initiated volume after the row. */
  Decimal64 buy_total_;
  /** @brief The day's seller-initiated volume after the row. */
  Decimal64 sell_total_;
  /** @brief The row's side. */
  TradeSide side_{TradeSide::UNKNOWN};
  /** @brief The row may merge several exchange trades under the last one's stamp. */
  bool may_hold_several_{false};
  /** @brief The row is a single-price auction print (an opening or closing match). */
  bool auction_{false};
};

/** @brief One minute's traded volume by side. */
struct TradeFlow {
  /** @brief Buyer-initiated volume. */
  Decimal64 buy_;
  /** @brief Seller-initiated volume. */
  Decimal64 sell_;
  /** @brief Volume without a stated side. */
  Decimal64 unknown_;
};

/** @brief Why a minute has no flow; `NONE` when it has one. */
enum class FlowGap {
  /** @brief The minute has flow. */
  NONE,
  /** @brief The lane's subscription was never acknowledged (or the lane is not one of the stream's). */
  NOT_ACKNOWLEDGED,
  /** @brief The trades gave up for the run. */
  GIVEN_UP,
  /** @brief The minute is older than the lane's ring, or of an earlier day. */
  EVICTED,
  /** @brief No trade after the minute has arrived on an unbroken chain. */
  NOT_CLOSED,
  /** @brief The minute holds an auction row. */
  AUCTION,
  /** @brief A chain trade's stamp went back a minute today, so the broker's ordering does not hold on this lane. */
  DISQUALIFIED,
  /** @brief A row that may merge several trades could have members in the minute. */
  AMBIGUOUS,
  /** @brief The chain broke over the minute: a hole, an overlap, a side total that did not advance, or a loss. */
  BROKEN,
  /** @brief The chain's volume in the minute differs from the REST bar's. */
  VOLUME_MISMATCH,
};

/** @brief What a lab qualified about a feed's rows that may merge several exchange trades. */
enum class MergeQualification {
  /** @brief Nothing: the feed must supply single executions, and a merged row disqualifies the lane for the day. */
  NONE,
  /**
   * @brief Constituent executions obey cumulative ordering across rows: a merged row withholds every minute from its
   *   previous row's through its own, and nothing when both are in one minute.
   */
  CONSTITUENTS_ORDERED,
  /** @brief As `CONSTITUENTS_ORDERED`, and a row merges across at most one minute boundary. */
  ONE_BOUNDARY,
};

/** @brief How many `FlowGap` values there are. */
inline constexpr std::size_t flow_gap_count = 10;

/**
 * @brief Tests whether a flow's buy, sell and unknown volume sum to a bar's volume.
 * @param flow The flow.
 * @param volume The bar's volume.
 * @return `true` when the sum is exact and equal.
 */
inline bool trade_flow_matches(const TradeFlow& flow, const Decimal64& volume) {
  const auto both = decimal_add(flow.buy_, flow.sell_);
  const auto total = both ? decimal_add(*both, flow.unknown_) : std::nullopt;
  return total && !decimal_less(*total, volume) && !decimal_less(volume, *total);
}

/** @brief A minute's flow, or why it has none. */
struct FlowVerdict {
  /** @brief The chain's flow in the minute; meaningful only when `gap_` is `NONE`. */
  TradeFlow flow_;
  /** @brief Why there is none, or `NONE`. */
  FlowGap gap_{FlowGap::NOT_CLOSED};
};

/**
 * @brief Sums each lane's trades into one-minute flow, and answers a minute only when the trades prove it complete.
 *
 * A row with a positive volume extends a lane's chain when its range starts exactly at the chain's end and its side's
 * total advances by its volume (the other by zero). Any other row (a hole, an overlap, a duplicate), a row without a
 * positive volume, or a loss breaks the chain and withholds every minute of the lane whose flow `flow` has not given
 * yet, closed or not; a new chain starts at that row. A minute is closed when a later-stamped non-auction row of its
 * chain arrives and the chain holds a non-auction row stamped before it (or started at day volume zero): an auction row
 * never bounds a minute, and marks its own minute even when closed. Every row, auctions included, is ordered: one that
 * contradicts, by its end and minute, the furthest last execution seen today or the previous row (a smaller end needs
 * an earlier or equal minute, an equal end the same minute, a larger end a later or equal minute) disqualifies the lane
 * for the day. A row that may merge trades disqualifies an unqualified lane for the day; on a qualified one
 * (`MergeQualification`) it makes the minutes its members may lie in ambiguous. Consistency with older rows, and every
 * field and flag a row carries, are the broker's qualification, not checked here.
 *
 * The stream's thread calls `add`, `lost`, `acknowledged` and `give_up`; the loop's thread calls `flow`. Every call
 * takes one lock, and memory is fixed by `set_lanes`: a ring of `ring_minutes` minutes per lane.
 */
class FlowBuckets {
public:
  /** @brief How many minutes each lane keeps, ending with the newest stamped. */
  static constexpr std::size_t ring_minutes = 16;

  /**
   * @brief Sizes the lanes and clears everything; call before the stream starts.
   * @param lanes How many lanes (symbols) the stream carries.
   * @param merges What the lab qualified about the feed's merged rows, for every lane (see `qualify`).
   */
  void set_lanes(std::size_t lanes, MergeQualification merges = MergeQualification::NONE) {
    std::lock_guard<std::mutex> lock(mutex_);
    Lane lane;
    lane.merges_ = merges;
    lanes_.assign(lanes, lane);
    given_up_ = false;
    reason_ = nullptr;
    counts_.fill(0);
  }

  /**
   * @brief Adds one row in the broker's order; a lane out of range or a row after `give_up` is ignored.
   * @param row The row.
   */
  void add(const TradeRow& row) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (given_up_ || row.lane_ >= lanes_.size()) {
      return;
    }
    Lane& lane = lanes_[row.lane_];
    const Decimal64 zero;
    if (!decimal_less(zero, row.volume_) || (lane.seen_ && row.day_ < lane.day_)) {
      lose(lane);
      return;
    }
    if (!lane.seen_ || lane.day_ < row.day_) {
      Lane fresh;
      fresh.acknowledged_ = lane.acknowledged_;
      fresh.merges_ = lane.merges_;
      fresh.day_ = row.day_;
      lane = fresh;
    }
    const auto minute = minute_of(row.stamp_);
    const auto& buy_move = row.side_ == TradeSide::BUY ? row.volume_ : zero;
    const auto& sell_move = row.side_ == TradeSide::SELL ? row.volume_ : zero;
    const auto start = decimal_subtract(row.cumulative_, row.volume_);
    const auto buy_before = decimal_subtract(row.buy_total_, buy_move);
    const auto sell_before = decimal_subtract(row.sell_total_, sell_move);
    const bool readable = start && buy_before && sell_before;
    const bool extends = lane.seen_ && !lane.lost_ && readable && same(*start, lane.cumulative_) &&
      same(*buy_before, lane.buy_) && same(*sell_before, lane.sell_);
    advance(lane, minute);
    // Ordering, auctions included, against the two retained rows (the furthest last execution today and the previous
    // row): a smaller end needs an earlier or equal minute, an equal end the same minute, a larger end a later or equal
    // minute. On an unqualified lane a merged row cannot be bounded at all. Either disqualifies the lane for the day.
    const auto contradicts = [&](const Decimal64& end, std::int64_t at) {
      if (decimal_less(row.cumulative_, end)) {
        return at < minute;
      }
      return decimal_less(end, row.cumulative_) ? minute < at : minute != at;
    };
    if (
      (lane.seen_ && (contradicts(lane.front_end_, lane.front_) || contradicts(lane.cumulative_, lane.last_))) ||
      (row.may_hold_several_ && lane.merges_ == MergeQualification::NONE)
    ) {
      lane.disqualified_ = true;
    }
    if (!lane.seen_ || decimal_less(lane.front_end_, row.cumulative_)) {
      lane.front_ = minute;
      lane.front_end_ = row.cumulative_;
    }
    if (extends) {
      // A qualified merged row's members lie between the previous row's stamp and its own.
      if (row.may_hold_several_ && lane.last_ < minute) {
        const auto from = lane.merges_ == MergeQualification::ONE_BOUNDARY ? minute - 1 : lane.last_;
        for_each(lane, from, minute, [](Cell& cell) {
          cell.ambiguous_ = true;
        });
      }
      if (!row.auction_ && lane.bounded_) {
        for_each(lane, lane.open_from_, minute - 1, [](Cell& cell) {
          cell.closed_ = !cell.broken_;
        });
        lane.open_from_ = minute;
      } else if (!row.auction_) {
        // The chain's first non-auction row bounds the minutes after it, never its own.
        lane.bounded_ = true;
        lane.open_from_ = minute;
        for_each(lane, minute, minute, [](Cell& cell) {
          cell.broken_ = true;
        });
      }
    } else {
      // A row that does not extend the chain may contradict what closed any minute not yet decided: withhold them all
      // and start a new chain, bounded only by a non-auction row or a start at day volume zero.
      const bool anchored = !lane.seen_ && readable && same(*start, zero) && same(*buy_before, zero) &&
        same(*sell_before, zero) && !row.may_hold_several_ && !row.auction_;
      if (!anchored) {
        withhold(lane);
      }
      lane.bounded_ = !row.auction_;
      lane.open_from_ = anchored ? none : minute;
    }
    lane.seen_ = true;
    lane.lost_ = false;
    lane.last_ = minute;
    lane.cumulative_ = row.cumulative_;
    lane.buy_ = row.buy_total_;
    lane.sell_ = row.sell_total_;
    Cell* cell = at(lane, minute);
    if (cell != nullptr) {
      cell->auction_ = cell->auction_ || row.auction_;
    }
    if (cell != nullptr && !cell->closed_) {
      auto& total = row.side_ == TradeSide::BUY ?
        cell->flow_.buy_ :
        (row.side_ == TradeSide::SELL ? cell->flow_.sell_ : cell->flow_.unknown_);
      if (const auto sum = decimal_add(total, row.volume_)) {
        total = *sum;
      } else {
        cell->broken_ = true;
      }
    }
  }

  /**
   * @brief Sets one lane's merged-row qualification (a tape qualified apart from the others).
   * @param lane The lane; out of range is ignored.
   * @param merges The qualification.
   */
  void qualify(std::size_t lane, MergeQualification merges) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (lane < lanes_.size()) {
      lanes_[lane].merges_ = merges;
    }
  }

  /** @brief Records a loss on every lane (a disconnect, a resubscription, a frame that names no lane). */
  void lost() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& lane : lanes_) {
      lose(lane);
    }
  }

  /**
   * @brief Records a loss on one lane (a malformed row that names it).
   * @param lane The lane; out of range is ignored.
   */
  void lost(std::size_t lane) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (lane < lanes_.size()) {
      lose(lanes_[lane]);
    }
  }

  /**
   * @brief Records that a lane's subscription was acknowledged; it stays so for the run (a loss does not undo it).
   * @param lane The lane; out of range is ignored.
   */
  void acknowledged(std::size_t lane) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (lane < lanes_.size()) {
      lanes_[lane].acknowledged_ = true;
    }
  }

  /**
   * @brief Records that the trades stopped for the run; every later `flow` answers `GIVEN_UP`.
   * @param reason Why, a string literal (never a frame or a secret); the first one is kept.
   */
  void give_up(const char* reason) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!given_up_) {
      given_up_ = true;
      reason_ = reason;
    }
  }

  /**
   * @brief Answers a minute's flow for the REST bar just read and counts the answer; a flow given is taken, so a later
   *   break no longer withholds it, and a refusal shields nothing.
   * @param lane The lane.
   * @param day The minute's trading day.
   * @param minute The minute's start.
   * @param rest_volume The REST bar's volume.
   * @return The flow, when the minute is covered and its volume equals `rest_volume`; otherwise why not.
   */
  FlowVerdict flow(
    std::size_t lane, const Date& day, std::chrono::system_clock::time_point minute, const Decimal64& rest_volume
  ) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto verdict = cover(lane, day, minute);
    if (verdict.gap_ == FlowGap::NONE && !trade_flow_matches(verdict.flow_, rest_volume)) {
      verdict = FlowVerdict{TradeFlow{}, FlowGap::VOLUME_MISMATCH};
    }
    if (verdict.gap_ == FlowGap::NONE) {
      // Taken: a later break no longer withholds it.
      at(lanes_[lane], minute_of(minute))->asked_ = true;
    }
    ++counts_[static_cast<std::size_t>(verdict.gap_)];
    return verdict;
  }

  /**
   * @brief Returns whether every lane's subscription has been acknowledged.
   * @return `true` when there are lanes and each was acknowledged.
   */
  bool all_acknowledged() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (lanes_.empty()) {
      return false;
    }
    for (const auto& lane : lanes_) {
      if (!lane.acknowledged_) {
        return false;
      }
    }
    return true;
  }

  /**
   * @brief Returns whether the trades gave up for the run.
   * @return `true` once `give_up` was called.
   */
  bool given_up() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return given_up_;
  }

  /**
   * @brief Returns the first reason given to `give_up`.
   * @return The reason, or `nullptr`.
   */
  const char* reason() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return reason_;
  }

  /**
   * @brief Returns how many `flow` answers gave a reason: lookup results at each symbol's cutoff, not bars delivered with
   *   flow (a source rechecks a kept verdict against a retried REST row without asking again).
   * @param gap The reason; `NONE` counts the minutes that got flow.
   * @return The count since `set_lanes`.
   */
  std::size_t count(FlowGap gap) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return counts_[static_cast<std::size_t>(gap)];
  }

private:
  static constexpr std::int64_t none = std::numeric_limits<std::int64_t>::min();
  static constexpr auto ring = static_cast<std::int64_t>(ring_minutes);

  struct Cell {
    std::int64_t minute_{none};
    TradeFlow flow_;
    bool closed_{false};
    bool broken_{false};
    bool ambiguous_{false};
    bool auction_{false};
    bool asked_{false};
  };

  struct Lane {
    std::array<Cell, ring_minutes> ring_{};
    // The newest minute stamped today; the ring holds the `ring_minutes` ending with it.
    std::int64_t head_{none};
    Date day_;
    bool seen_{false};
    bool lost_{false};
    bool disqualified_{false};
    bool acknowledged_{false};
    Decimal64 cumulative_;
    Decimal64 buy_;
    Decimal64 sell_;
    // The previous row's minute, and the first minute not closed.
    std::int64_t last_{none};
    std::int64_t open_from_{none};
    // The furthest last execution seen today: its cumulative volume and its minute.
    std::int64_t front_{none};
    Decimal64 front_end_;
    MergeQualification merges_{MergeQualification::NONE};
    // The chain holds a non-auction row (or started at day volume zero), so its later minutes can close.
    bool bounded_{false};
  };

  static bool same(const Decimal64& a, const Decimal64& b) {
    return !decimal_less(a, b) && !decimal_less(b, a);
  }

  static std::int64_t minute_of(std::chrono::system_clock::time_point at) {
    return std::chrono::floor<std::chrono::minutes>(at.time_since_epoch()).count();
  }

  static std::size_t slot(std::int64_t minute) {
    return static_cast<std::size_t>(((minute % ring) + ring) % ring);
  }

  // The cell of `minute`, or `nullptr` outside the ring; `L` is `Lane` or `const Lane`.
  template <typename L>
  static auto at(L& lane, std::int64_t minute) -> decltype(&lane.ring_[0]) {
    if (lane.head_ == none || minute > lane.head_ || minute <= lane.head_ - ring) {
      return nullptr;
    }
    auto& cell = lane.ring_[slot(minute)];
    return cell.minute_ == minute ? &cell : nullptr;
  }

  // Moves the ring forward to `minute`, the minutes passed over starting empty.
  static void advance(Lane& lane, std::int64_t minute) {
    if (lane.head_ != none && minute <= lane.head_) {
      return;
    }
    const auto first = lane.head_ == none || minute - lane.head_ >= ring ? minute - ring + 1 : lane.head_ + 1;
    for (auto m = first; m <= minute; ++m) {
      lane.ring_[slot(m)] = Cell{};
      lane.ring_[slot(m)].minute_ = m;
    }
    lane.head_ = minute;
  }

  // Applies `apply` to the ring's cells from `from` through `to`.
  template <typename Apply>
  static void for_each(Lane& lane, std::int64_t from, std::int64_t to, Apply apply) {
    if (lane.head_ == none) {
      return;
    }
    const auto low = std::max(from, lane.head_ - ring + 1);
    const auto high = std::min(to, lane.head_);
    for (auto m = low; m <= high; ++m) {
      if (Cell* cell = at(lane, m)) {
        apply(*cell);
      }
    }
  }

  // Breaks every minute of the ring whose verdict has not been taken, closed or not.
  static void withhold(Lane& lane) {
    for (auto& cell : lane.ring_) {
      cell.broken_ = cell.broken_ || !cell.asked_;
    }
  }

  static void lose(Lane& lane) {
    if (!lane.seen_) {
      return;
    }
    withhold(lane);
    lane.lost_ = true;
  }

  FlowVerdict cover(std::size_t index, const Date& day, std::chrono::system_clock::time_point at_minute) const {
    FlowVerdict verdict;
    if (index >= lanes_.size()) {
      verdict.gap_ = FlowGap::NOT_ACKNOWLEDGED;
      return verdict;
    }
    if (given_up_) {
      verdict.gap_ = FlowGap::GIVEN_UP;
      return verdict;
    }
    const Lane& lane = lanes_[index];
    if (!lane.acknowledged_) {
      verdict.gap_ = FlowGap::NOT_ACKNOWLEDGED;
      return verdict;
    }
    if (lane.seen_ && day < lane.day_) {
      verdict.gap_ = FlowGap::EVICTED;
      return verdict;
    }
    const auto minute = minute_of(at_minute);
    if (!lane.seen_ || lane.day_ < day || minute > lane.head_) {
      verdict.gap_ = lane.seen_ && lane.lost_ && lane.day_ == day ? FlowGap::BROKEN : FlowGap::NOT_CLOSED;
      return verdict;
    }
    const Cell* cell = at(lane, minute);
    if (cell == nullptr) {
      verdict.gap_ = FlowGap::EVICTED;
      return verdict;
    }
    if (cell->auction_) {
      verdict.gap_ = FlowGap::AUCTION;
    } else if (lane.disqualified_) {
      verdict.gap_ = FlowGap::DISQUALIFIED;
    } else if (cell->ambiguous_) {
      verdict.gap_ = FlowGap::AMBIGUOUS;
    } else if (cell->broken_ || (lane.lost_ && minute > lane.last_)) {
      verdict.gap_ = FlowGap::BROKEN;
    } else if (!cell->closed_) {
      verdict.gap_ = FlowGap::NOT_CLOSED;
    } else {
      verdict.gap_ = FlowGap::NONE;
      verdict.flow_ = cell->flow_;
    }
    return verdict;
  }

  mutable std::mutex mutex_;
  std::vector<Lane> lanes_;
  bool given_up_{false};
  const char* reason_{nullptr};
  std::array<std::size_t, flow_gap_count> counts_{};
};

} // namespace algotradelib
