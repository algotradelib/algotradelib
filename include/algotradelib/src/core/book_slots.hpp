#pragma once

#include "./market_data.hpp"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace algotradelib {

/**
 * @brief The latest book of each instrument a stream carries, one lane per instrument, replaced whole by each frame.
 *
 * The stream's thread calls `put`, `acknowledged` and `give_up`; the loop's thread calls `latest`. Every call is
 * thread-safe.
 */
class BookSlots {
public:
  /**
   * @brief Sizes the lanes and clears everything; call before the stream starts.
   * @param lanes How many lanes (instruments) the stream carries.
   */
  void set_lanes(std::size_t lanes) {
    std::lock_guard<std::mutex> lock(mutex_);
    lanes_.assign(lanes, Lane{});
    given_up_ = false;
    reason_ = nullptr;
  }

  /**
   * @brief Replaces a lane's book and stamps its `sequence_` with the lane's count of books; a lane out of range or a
   *   book after `give_up` is ignored.
   * @param lane The lane.
   * @param book The whole book, levels sorted (`order_depth`).
   */
  void put(std::size_t lane, DepthSnapshot book) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (given_up_ || lane >= lanes_.size()) {
      return;
    }
    Lane& slot = lanes_[lane];
    book.sequence_ = ++slot.count_;
    slot.book_ = std::move(book);
  }

  /**
   * @brief Records that a lane's subscription was acknowledged; it stays so for the run.
   * @param lane The lane; out of range is ignored.
   */
  void acknowledged(std::size_t lane) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (lane < lanes_.size()) {
      lanes_[lane].acknowledged_ = true;
    }
  }

  /**
   * @brief Records that the books stopped for the run; every later `latest` answers nothing.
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
   * @brief Returns whether the books gave up for the run.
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

private:
  struct Lane {
    std::optional<DepthSnapshot> book_;
    std::uint64_t count_{0};
    bool acknowledged_{false};
  };

  mutable std::mutex mutex_;
  std::vector<Lane> lanes_;
  bool given_up_{false};
  const char* reason_{nullptr};
};

} // namespace algotradelib
