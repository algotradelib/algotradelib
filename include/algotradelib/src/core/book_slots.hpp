#pragma once

#include "./market_data.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace algotradelib {

/**
 * @brief The latest book of each instrument a stream carries, one lane per instrument, replaced whole by each frame,
 *   and the top of the book each lane stood at for a bar's end.
 *
 * The stream's thread calls `put`, `acknowledged`, `lost`, `dropped` and `give_up`; the loop's thread calls
 * `latest`, `top_at` and `readiness`. Every call is thread-safe.
 *
 * A lane is eligible from each `acknowledged` until the next `lost`; a book put while it is not still reaches
 * `latest`, but no bar's top. `top_at` answers with the state a lane stood at when a bar ended: the top of the last
 * book published to the store strictly before that instant, or none after a loss, a drop, or a book without a top.
 * Every call that reads the clock stamps it on one monotone clock; a clock read behind it, or a book received after
 * it, means the clock stepped back, and the store gives up for the run ("the clock stepped back").
 */
class BookSlots {
public:
  /** @brief How many minutes of each lane's states `top_at` can look back over, counted from the lane's last event. */
  static constexpr std::size_t ring_minutes = 16;

  /** @brief Whether the books can serve a top now (`readiness`). */
  enum class Readiness {
    /** @brief A lane is not acknowledged, or its current book gives no top now. */
    WAITING,
    /** @brief Every lane is acknowledged and its current book gives a top now. */
    READY,
    /** @brief The books gave up for the run. */
    GIVEN_UP
  };

  /**
   * @brief Sizes the lanes and clears everything; call before the stream starts.
   * @param lanes How many lanes (instruments) the stream carries.
   */
  void set_lanes(std::size_t lanes) {
    std::lock_guard<std::mutex> lock(mutex_);
    lanes_.assign(lanes, Lane{});
    given_up_ = false;
    reason_ = nullptr;
    mark_ = std::chrono::system_clock::time_point{};
  }

  /**
   * @brief Replaces a lane's book and stamps its `sequence_` with the lane's count of books; a lane out of range or a
   *   book after `give_up` is ignored.
   *
   * The book is published now: a bar ending after this instant may take its top, if the lane is eligible, the book
   * is not `indicative_` and it has a level on either side.
   *
   * @param lane The lane.
   * @param book The whole book, levels sorted (`order_depth`).
   */
  void put(std::size_t lane, DepthSnapshot book) {
    put_at(lane, std::move(book), std::nullopt);
  }

  /**
   * @brief Like `put(std::size_t, DepthSnapshot)`, at a given instant in place of the clock's (for tests).
   * @param lane The lane.
   * @param book The whole book, levels sorted.
   * @param now The instant read as the clock's.
   */
  void put(std::size_t lane, DepthSnapshot book, std::chrono::system_clock::time_point now) {
    put_at(lane, std::move(book), now);
  }

  /**
   * @brief Records that a lane's subscription was acknowledged: it is eligible until the next `lost`, and
   *   `all_acknowledged` counts it for the run. A second one on an eligible lane changes nothing.
   * @param lane The lane; out of range is ignored.
   */
  void acknowledged(std::size_t lane) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (lane < lanes_.size()) {
      lanes_[lane].acknowledged_ = true;
      lanes_[lane].eligible_ = true;
    }
  }

  /**
   * @brief Records that the connection ended: every lane has no top, and is not eligible, until its next
   *   acknowledgement and book. Call it before anything is read from the next connection.
   */
  void lost() {
    lost_at(std::nullopt);
  }

  /**
   * @brief Like `lost()`, at a given instant in place of the clock's (for tests).
   * @param now The instant read as the clock's.
   */
  void lost(std::chrono::system_clock::time_point now) {
    lost_at(now);
  }

  /**
   * @brief Records a malformed or dropped frame naming a lane: the lane has no top until its next book, and stays
   *   eligible.
   * @param lane The lane; out of range is ignored.
   */
  void dropped(std::size_t lane) {
    dropped_at(lane, std::nullopt);
  }

  /**
   * @brief Like `dropped(std::size_t)`, at a given instant in place of the clock's (for tests).
   * @param lane The lane; out of range is ignored.
   * @param now The instant read as the clock's.
   */
  void dropped(std::size_t lane, std::chrono::system_clock::time_point now) {
    dropped_at(lane, now);
  }

  /**
   * @brief Records a malformed or dropped frame that may have carried any lane: every lane has no top until its next
   *   book, and stays eligible.
   */
  void dropped() {
    dropped_all_at(std::nullopt);
  }

  /**
   * @brief Like `dropped()`, at a given instant in place of the clock's (for tests).
   * @param now The instant read as the clock's.
   */
  void dropped(std::chrono::system_clock::time_point now) {
    dropped_all_at(now);
  }

  /**
   * @brief Records that the books stopped for the run; every later `latest` and `top_at` answers nothing.
   * @param reason Why, a string literal (never a frame or a secret); the first one is kept.
   */
  void give_up(const char* reason) {
    std::lock_guard<std::mutex> lock(mutex_);
    stop(reason);
  }

  /**
   * @brief Returns a lane's book if it is newer than the one last taken.
   * @param lane The lane.
   * @param after The `sequence_` of the book last taken from the lane, 0 for none.
   * @return The book, if its `sequence_` is greater than `after` and the books have not given up.
   */
  std::optional<DepthSnapshot> latest(std::size_t lane, std::uint64_t after) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (given_up_ || lane >= lanes_.size() || !lanes_[lane].book_ || lanes_[lane].book_->sequence_ <= after) {
      return std::nullopt;
    }
    return lanes_[lane].book_;
  }

  /**
   * @brief Returns the top of the book a lane stood at when a bar ended.
   *
   * The top of the last book published strictly before `end`, while the lane was eligible, with no loss or drop
   * after it; none when that book is `indicative_`, has no level, was published before `not_before`, or has a
   * `valid_until_` at or before `end`. Also none until the clock has reached `end`, for an `end` not on a minute,
   * after `give_up`, and for an `end` whose minute has left the lane's ring (`ring_minutes` from its last event; a
   * lane with no event since `end` answers at any age). An answer once given can later become none, never another
   * top.
   *
   * @param lane The lane.
   * @param end The bar's period end.
   * @param not_before The session's open on the bar's date; a book published earlier gives none.
   * @return The top, or `std::nullopt`.
   */
  std::optional<TopOfBook> top_at(
    std::size_t lane, std::chrono::system_clock::time_point end, std::chrono::system_clock::time_point not_before
  ) const {
    return top_at_time(lane, end, not_before, std::nullopt);
  }

  /**
   * @brief Like `top_at(std::size_t, time_point, time_point)`, at a given instant in place of the clock's (for tests).
   * @param lane The lane.
   * @param end The bar's period end.
   * @param not_before The session's open on the bar's date.
   * @param now The instant read as the clock's.
   * @return The top, or `std::nullopt`.
   */
  std::optional<TopOfBook> top_at(
    std::size_t lane, std::chrono::system_clock::time_point end, std::chrono::system_clock::time_point not_before,
    std::chrono::system_clock::time_point now
  ) const {
    return top_at_time(lane, end, not_before, now);
  }

  /**
   * @brief Returns whether the books can serve a top now: a gate on the current feed, not a promise about a bar.
   * @return `GIVEN_UP` once the books gave up; `READY` when there are lanes and every one is eligible with a current
   *   book, put since its acknowledgement and not dropped since, that gives a top now (not `indicative_`, a level on
   *   either side, `valid_until_` after now); otherwise `WAITING`.
   */
  Readiness readiness() const {
    return readiness_at(std::nullopt);
  }

  /**
   * @brief Like `readiness()`, at a given instant in place of the clock's (for tests).
   * @param now The instant read as the clock's.
   * @return The readiness.
   */
  Readiness readiness(std::chrono::system_clock::time_point now) const {
    return readiness_at(now);
  }

  /**
   * @brief Returns whether every lane's subscription has been acknowledged.
   * @return `true` when there are lanes and each was acknowledged at least once in the run.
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
   * @brief Returns whether the books gave up for the run.
   * @return `true` once `give_up` was called, or the clock stepped back.
   */
  bool given_up() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return given_up_;
  }

  /**
   * @brief Returns the first reason the books gave up.
   * @return The reason, or `nullptr`.
   */
  const char* reason() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return reason_;
  }

private:
  /**
   * @brief Stores a book and its state; `at` replaces the clock.
   *
   * The clock is read under the lock, so that threads stamp in lock order and none looks like a clock stepped back.
   */
  void put_at(std::size_t lane, DepthSnapshot book, std::optional<std::chrono::system_clock::time_point> at) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = at ? *at : std::chrono::system_clock::now();
    if (given_up_ || lane >= lanes_.size() || !stamp(now, book.received_at_)) {
      return;
    }
    Lane& slot = lanes_[lane];
    book.sequence_ = ++slot.count_;
    State state;
    if (slot.eligible_ && !book.indicative_) {
      state.top_ = book.top_of_book();
    }
    state.published_ = now;
    state.valid_until_ = book.valid_until_;
    record(slot, now, state);
    slot.book_ = std::move(book);
  }

  /** @brief Records a loss on every lane, none of which is then eligible. */
  void lost_at(std::optional<std::chrono::system_clock::time_point> at) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = at ? *at : std::chrono::system_clock::now();
    if (given_up_ || !stamp(now)) {
      return;
    }
    for (auto& slot : lanes_) {
      record(slot, now, State{});
      slot.eligible_ = false;
    }
  }

  /** @brief Records a dropped book on a lane. */
  void dropped_at(std::size_t lane, std::optional<std::chrono::system_clock::time_point> at) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = at ? *at : std::chrono::system_clock::now();
    if (given_up_ || !stamp(now) || lane >= lanes_.size()) {
      return;
    }
    record(lanes_[lane], now, State{});
  }

  /** @brief Records a dropped book on every lane. */
  void dropped_all_at(std::optional<std::chrono::system_clock::time_point> at) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = at ? *at : std::chrono::system_clock::now();
    if (given_up_ || !stamp(now)) {
      return;
    }
    for (auto& slot : lanes_) {
      record(slot, now, State{});
    }
  }

  /** @brief The top a bar ending at `end` takes, or none. */
  std::optional<TopOfBook> top_at_time(
    std::size_t lane, std::chrono::system_clock::time_point end, std::chrono::system_clock::time_point not_before,
    std::optional<std::chrono::system_clock::time_point> at
  ) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = at ? *at : std::chrono::system_clock::now();
    if (given_up_ || !stamp(now) || lane >= lanes_.size() || now < end || !on_minute(end)) {
      return std::nullopt;
    }
    const Lane& slot = lanes_[lane];
    const auto minute = minute_of(end);
    const State* state = nullptr;
    if (slot.head_ == none) {
      return std::nullopt;
    }
    if (slot.head_ < minute) {
      state = &slot.current_;
    } else if (minute - 1 > slot.head_ - ring) {
      const Cell& cell = slot.ring_[index(minute - 1)];
      if (cell.minute_ == minute - 1) {
        state = &cell.state_;
      }
    }
    if (state == nullptr || !serves(*state, end, not_before)) {
      return std::nullopt;
    }
    return state->top_;
  }

  /** @brief `READY` when every lane has a top now, `GIVEN_UP` once the books are given up, else `WAITING`. */
  Readiness readiness_at(std::optional<std::chrono::system_clock::time_point> at) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = at ? *at : std::chrono::system_clock::now();
    if (given_up_ || !stamp(now)) {
      return Readiness::GIVEN_UP;
    }
    if (lanes_.empty()) {
      return Readiness::WAITING;
    }
    for (const auto& slot : lanes_) {
      const auto& state = slot.current_;
      if (!slot.eligible_ || !state.top_ || (state.valid_until_ && !(now < *state.valid_until_))) {
        return Readiness::WAITING;
      }
    }
    return Readiness::READY;
  }
  static constexpr std::int64_t none = std::numeric_limits<std::int64_t>::min();
  static constexpr auto ring = static_cast<std::int64_t>(ring_minutes);

  /** @brief A lane's state after an event. */
  struct State {
    /** @brief The top a bar ending then takes, or none. */
    std::optional<TopOfBook> top_;
    /** @brief When its book was published. */
    std::chrono::system_clock::time_point published_{};
    std::optional<std::chrono::system_clock::time_point> valid_until_;
  };

  /** @brief The state at the end of a minute. */
  struct Cell {
    std::int64_t minute_{none};
    State state_;
  };

  struct Lane {
    std::optional<DepthSnapshot> book_;
    std::uint64_t count_{0};
    bool acknowledged_{false};
    bool eligible_{false};
    /** @brief The state after the last event. */
    State current_;
    /** @brief The minute of the last event, the ring's newest; the ring holds the `ring_minutes` ending with it. */
    std::int64_t head_{none};
    std::array<Cell, ring_minutes> ring_{};
  };

  static std::int64_t minute_of(std::chrono::system_clock::time_point at) {
    return std::chrono::floor<std::chrono::minutes>(at.time_since_epoch()).count();
  }

  static bool on_minute(std::chrono::system_clock::time_point at) {
    return at.time_since_epoch() % std::chrono::minutes(1) == std::chrono::system_clock::duration::zero();
  }

  static std::size_t index(std::int64_t minute) {
    return static_cast<std::size_t>(((minute % ring) + ring) % ring);
  }

  static bool serves(
    const State& state, std::chrono::system_clock::time_point end, std::chrono::system_clock::time_point not_before
  ) {
    return state.top_ && !(state.published_ < not_before) && state.published_ < end &&
      (!state.valid_until_ || end < *state.valid_until_);
  }

  /** @brief Moves a lane's ring to the event's minute, carrying its state forward, then sets the state. */
  static void record(Lane& lane, std::chrono::system_clock::time_point at, const State& state) {
    const auto minute = minute_of(at);
    if (lane.head_ == none || lane.head_ < minute) {
      const auto first = lane.head_ == none || minute - lane.head_ >= ring ? minute - ring + 1 : lane.head_ + 1;
      for (auto m = first; m < minute; ++m) {
        lane.ring_[index(m)] = Cell{m, lane.current_};
      }
      lane.head_ = minute;
    }
    lane.ring_[index(minute)] = Cell{minute, state};
    lane.current_ = state;
  }

  /** @brief Advances the latest instant to `now`; a clock that stepped back gives the books up and returns `false`. */
  bool stamp(
    std::chrono::system_clock::time_point now,
    std::optional<std::chrono::system_clock::time_point> received = std::nullopt
  ) const {
    if (now < mark_ || (received && now < *received)) {
      stop("the clock stepped back");
      return false;
    }
    mark_ = now;
    return true;
  }

  /** @brief Gives the books up; the first reason is kept. The caller holds the lock. */
  void stop(const char* reason) const {
    if (!given_up_) {
      given_up_ = true;
      reason_ = reason;
    }
  }

  mutable std::mutex mutex_;
  std::vector<Lane> lanes_;
  /** @brief Whether the books are given up; a read that finds the clock stepped back sets it too. */
  mutable bool given_up_{false};
  mutable const char* reason_{nullptr};
  /** @brief The latest instant any call read. */
  mutable std::chrono::system_clock::time_point mark_{};
};

} // namespace algotradelib
