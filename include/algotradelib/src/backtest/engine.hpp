#pragma once

#include "./book_fill.hpp"
#include "./clock.hpp"
#include "./fill.hpp"
#include "./ledger.hpp"

#include "../runner/order_updates.hpp"
#include "../runner/runner.hpp"

#include <algotradelib/core>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace algotradelib {
namespace backtest {

/**
 * @file
 * @brief The backtest engine: `Backtester` replays bars (and quotes) through the same `Runner` a
 *   live session uses.
 *
 * An order decided on bar *n* is queued and filled against bar *n+1* or later, never the bar it
 * was decided on. Nothing assumes a bar is a day: the same engine replays intraday and daily bars.
 */

/**
 * @brief One order a replay accepted and has not yet filled or withdrawn.
 *
 * @tparam BrokerTag The order-reference tag.
 */
template <typename BrokerTag>
struct QueuedOrder {
  /** @brief The order as reconciliation planned it. */
  strategy::PlannedOrder order_;
  /** @brief The reference the replay issued for it. */
  OrderRef<BrokerTag> ref_;
  /** @brief The bar it was accepted during; it cannot fill against that bar. */
  std::uint64_t accepted_on_{0};
  /**
   * @brief When the strategy decided the order, if known.
   *
   * Where the engine knows when a bar's period began and this instant is exact, the order may fill
   * only against a bar whose period began at or after it (so a decision at 10:30 is not filled at
   * that day's 09:00 open). A nominal instant (`decision_is_exact_` false) is an upper bound: a
   * start at or after it still proves the order came first, while an earlier start is allowed and
   * counted in `ReplayResult::unchecked_fill_causality_`. Empty (an order placed by a caller driving
   * the executor directly) is always eligible.
   */
  std::optional<std::chrono::system_clock::time_point> decided_at_;
  /**
   * @brief Whether `decided_at_` is enforced strictly, or only a nominal upper bound (the period end of an
   *   open-stamped daily or longer bar).
   *
   * Strict for every intraday bar, including a session's last one cut short by the close, whose derived
   * end is late rather than exact: a late bound defers a fill and never credits an earlier price.
   */
  bool decision_is_exact_{true};
  /**
   * @brief Whether a stop-limit order has been released, so it now rests as its limit.
   *
   * The order itself (and the strategy's working row) still reads as a stop, as a live listing does.
   */
  bool released_{false};
  /**
   * @brief The order's instrument's last price when the strategy decided it, for a market-price rule
   *   (`NextBarFillModel::with_market_price`); stamped by `Backtester` after the pass that placed it. For an order
   *   placed in `on_fill` it is the close before the fill bar, which is priced only after settlement.
   */
  std::optional<Decimal64> decision_price_;
  /**
   * @brief When `decision_price_` was observed: the period end of the bar, or the time of the quote, it came from.
   *   Older than the decision when the instrument had no newer price, as after a halt.
   */
  std::optional<std::chrono::system_clock::time_point> decision_price_at_;
  /**
   * @brief The market-local date of the session a `DAY` order lives in, once known (the date of the
   *   first bar it could trade against); `Backtester` withdraws it when that session ends.
   */
  std::optional<Date> session_;
  /** @brief How much of the order has filled; under the bar model always zero, since it fills whole or not at all. */
  Decimal64 filled_{};
  /**
   * @brief Under a `BookFillModel`, when the order arrives: its decision plus the model's latency, or, for an order
   *   placed before trading started, the first traded event plus the latency. Empty under the bar model.
   */
  std::optional<std::chrono::system_clock::time_point> arrives_at_;
  /** @brief Under a `BookFillModel`, whether the order has met a matchable book (walked, joined or withdrawn there). */
  bool met_book_{false};
};

/**
 * @brief The replay's executor: accepts orders and holds them until they fill or are withdrawn.
 *
 * `queued()` is always the complete set of outstanding orders; the engine shows them to the strategy
 * as working orders.
 *
 * @tparam BrokerTag The order-reference tag.
 */
template <typename BrokerTag>
class QueueingExecutor {
  struct Slot;
  /** @brief Each instrument's outstanding orders by serial, oldest first. */
  using ByInstrument = std::unordered_map<InstrumentId, std::vector<std::uint64_t>, id_detail::InstrumentIdHash>;

public:
  /** @brief An executor with nothing queued. */
  QueueingExecutor() = default;

  /**
   * @brief Copies an executor and its queue.
   * @param other The executor to copy.
   */
  QueueingExecutor(const QueueingExecutor& other) = default;

  /**
   * @brief Moves an executor; the source is left with nothing queued.
   *
   * `noexcept` exactly when the standard library moves an `std::unordered_map` without throwing (libc++ and
   * libstdc++ do; Microsoft's allocates).
   *
   * @param other The executor to move from.
   * @throws std::bad_alloc If the map cannot be moved; the source is then unchanged.
   */
  QueueingExecutor(QueueingExecutor&& other) noexcept(std::is_nothrow_move_constructible<ByInstrument>::value)
  : by_instrument_(std::move(other.by_instrument_)),
    slots_(std::move(other.slots_)),
    live_(other.live_),
    last_ref_(std::move(other.last_ref_)),
    issued_(other.issued_),
    bar_(other.bar_),
    changes_(other.changes_ + 1),
    deciding_at_(other.deciding_at_),
    decision_is_exact_(other.decision_is_exact_),
    book_route_(other.book_route_) {
    other.forget_queue();
  }

  /**
   * @brief Replaces this executor with a move of another, which is left with nothing queued.
   * @param other The executor to move from.
   * @return This executor.
   */
  QueueingExecutor& operator=(QueueingExecutor&& other) noexcept {
    if (this != &other) {
      slots_ = std::move(other.slots_);
      live_ = other.live_;
      by_instrument_ = std::move(other.by_instrument_);
      last_ref_ = std::move(other.last_ref_);
      issued_ = other.issued_;
      bar_ = other.bar_;
      // The queue changed, whatever its count was: a replay comparing the count must see it move.
      changes_ = (changes_ > other.changes_ ? changes_ : other.changes_) + 1;
      deciding_at_ = other.deciding_at_;
      decision_is_exact_ = other.decision_is_exact_;
      book_route_ = other.book_route_;
      other.forget_queue();
    }
    return *this;
  }

  /**
   * @brief Replaces this executor with a copy of another, entirely or not at all.
   * @param other The executor to copy.
   * @return This executor.
   * @throws std::bad_alloc If the copy cannot be made; this executor is then unchanged.
   */
  QueueingExecutor& operator=(const QueueingExecutor& other) {
    if (this != &other) {
      QueueingExecutor copy(other);
      *this = std::move(copy);
    }
    return *this;
  }

  /** @brief `false`: a replay reaches no broker. */
  static constexpr bool reaches_a_broker = false;
  /**
   * @brief Accepts and queues an order, issuing it a reference.
   *
   * A replay invents no transport failure.
   *
   * @param order The order.
   * @return `ACCEPTED`, or `REFUSED_LOCALLY` for an order the replay cannot price from bars (see
   *   `can_model`), or, under book rules (`set_book_rules`), a stop-limit order, one naming a venue other than the
   *   route, or one whose quantity a book fill model does not hold (`book_quantity_scale`); a refused order is reported as a `BINDING_REFUSED` rejection
   *   (`ReplayResult::rejected_`, the pass's `Report::rejected_`), as a live binding's refusal is; the
   *   strategy is not told.
   */
  runner::SendOutcome place(const strategy::PlannedOrder& order) {
    if (!can_model(order)) {
      return runner::SendOutcome::REFUSED_LOCALLY;
    }
    if (
      book_route_ &&
      (order.type_ == OrderType::STOP_LIMIT || (order.venue_ != Venue::UNSPECIFIED && order.venue_ != *book_route_) ||
        !book_quantity_held(order.quantity_))
    ) {
      return runner::SendOutcome::REFUSED_LOCALLY;
    }
    // Room in the instrument's list first, so that once the order is stored nothing below can fail.
    auto& serials = by_instrument_[order.instrument_];
    if (serials.size() == serials.capacity()) {
      serials.reserve(std::max<std::size_t>(4, 2 * serials.capacity()));
    }
    Slot slot;
    slot.entry_.order_ = order;
    slot.entry_.order_.venue_ = requested_route(order.venue_);
    slot.serial_ = issued_ + 1;
    slot.entry_.ref_.primary_ = std::to_string(slot.serial_);
    slot.entry_.accepted_on_ = bar_;
    slot.entry_.decided_at_ = deciding_at_;
    slot.entry_.decision_is_exact_ = decision_is_exact_;
    auto last = slot.entry_.ref_;
    slots_.push_back(std::move(slot));
    serials.push_back(slots_.back().serial_);
    ++issued_;
    ++live_;
    last_ref_ = std::move(last);
    ++changes_;
    return runner::SendOutcome::ACCEPTED;
  }

  /**
   * @brief Tests whether a replay can price an order from bars.
   *
   * Only regular-session limit and market orders without a trigger, and `DAY` stop-limit orders
   * with both a trigger and a limit price. Best-limit, primary-limit, mid-price,
   * conditional-limit and closing-price orders need a book or a session close that bars do not
   * carry.
   *
   * @param order The order.
   * @return `true` if the replay can model it.
   */
  static bool can_model(const strategy::PlannedOrder& order) noexcept {
    if (order.session_ != OrderSession::REGULAR) {
      return false;
    }
    switch (order.type_) {
      case OrderType::STOP_LIMIT:
        // A stop the model can release: both prices, and a day order (the only stop KIS and Kiwoom offer).
        return order.trigger_price_.has_value() && order.price_.has_value() && order.time_in_force_ == TimeInForce::DAY;
      case OrderType::LIMIT:
      case OrderType::MARKET:
        // A trigger on a limit or market order would be ignored; refuse it.
        return models_time_in_force(order.time_in_force_) && !order.trigger_price_;
      case OrderType::UNKNOWN:
      case OrderType::CONDITIONAL_LIMIT:
      case OrderType::BEST_LIMIT:
      case OrderType::PRIMARY_LIMIT:
      case OrderType::MID_PRICE:
      case OrderType::CLOSING_PRICE:
        return false;
    }
    return false;
  }

  /**
   * @brief Tests whether the replay models a limit or market order's time in force.
   *
   * A day order rests on later bars until the session ends; every other condition is filled or not on
   * the next bar and not kept after it (`NextBarFillModel::rests_unfilled`), which is how an `UNKNOWN`
   * one is replayed too.
   *
   * @param condition The condition.
   * @return `true` for every condition but `GOOD_TILL_CANCELLED`.
   */
  static constexpr bool models_time_in_force(TimeInForce condition) noexcept {
    switch (condition) {
      case TimeInForce::UNKNOWN:
      case TimeInForce::DAY:
      case TimeInForce::IMMEDIATE_OR_CANCEL:
      case TimeInForce::FILL_OR_KILL:
        return true;
      case TimeInForce::GOOD_TILL_CANCELLED:
        return false;
    }
    return false;
  }

  /**
   * @brief Withdraws the order a working row names, matched by reference.
   * @param working The working row.
   * @return `ACCEPTED` if it was queued; `REJECTED` if nothing matches (it filled or was already
   *   withdrawn).
   */
  runner::SendOutcome cancel(const WorkingOrder<BrokerTag>& working) {
    return withdraw(working.ref_) ? runner::SendOutcome::ACCEPTED : runner::SendOutcome::REJECTED;
  }

  /**
   * @brief Returns the reference issued to the most recently accepted order.
   * @return The reference, or `std::nullopt` before any.
   */
  std::optional<OrderRef<BrokerTag>> last_ref() const {
    return last_ref_;
  }

  /**
   * @brief Every outstanding order, oldest first: a view over the queue, valid until the queue changes.
   *
   * Iterated, counted (`size`, `empty`) and read from the front (`front`); it holds no copy of any order.
   */
  class Queue {
  public:
    /** @brief Walks the outstanding orders, oldest first. */
    class const_iterator {
    public:
      /** @brief A forward iterator. */
      using iterator_category = std::forward_iterator_tag;
      /** @brief An outstanding order. */
      using value_type = QueuedOrder<BrokerTag>;
      /** @brief The distance between two positions. */
      using difference_type = std::ptrdiff_t;
      /** @brief A pointer to an order. */
      using pointer = const QueuedOrder<BrokerTag>*;
      /** @brief A reference to an order. */
      using reference = const QueuedOrder<BrokerTag>&;

      /** @brief An iterator past the end of an empty queue. */
      const_iterator() = default;
      /**
       * @brief Returns the order here.
       * @return The order.
       */
      reference operator*() const noexcept {
        return at_->entry_;
      }
      /**
       * @brief Points at the order here.
       * @return A pointer to it.
       */
      pointer operator->() const noexcept {
        return &at_->entry_;
      }
      /**
       * @brief Moves to the next outstanding order.
       * @return This iterator.
       */
      const_iterator& operator++() noexcept {
        ++at_;
        skip();
        return *this;
      }
      /**
       * @brief Moves to the next outstanding order.
       * @return The iterator as it was.
       */
      const_iterator operator++(int) noexcept {
        auto was = *this;
        ++*this;
        return was;
      }
      /**
       * @brief Compares two positions in one queue.
       * @param lhs The first.
       * @param rhs The second.
       * @return `true` if they are the same.
       */
      friend bool operator==(const const_iterator& lhs, const const_iterator& rhs) noexcept {
        return lhs.at_ == rhs.at_;
      }
      /**
       * @brief Compares two positions in one queue.
       * @param lhs The first.
       * @param rhs The second.
       * @return `true` if they differ.
       */
      friend bool operator!=(const const_iterator& lhs, const const_iterator& rhs) noexcept {
        return lhs.at_ != rhs.at_;
      }

    private:
      friend class Queue;
      const_iterator(const Slot* at, const Slot* end) noexcept : at_(at), end_(end) {
        skip();
      }
      void skip() noexcept {
        while (at_ != end_ && !at_->live_) {
          ++at_;
        }
      }
      const Slot* at_{nullptr};
      const Slot* end_{nullptr};
    };

    /**
     * @brief Returns the oldest outstanding order's position.
     * @return The iterator.
     */
    const_iterator begin() const noexcept {
      return const_iterator(first_, last_);
    }
    /**
     * @brief Returns the position past the newest.
     * @return The iterator.
     */
    const_iterator end() const noexcept {
      return const_iterator(last_, last_);
    }
    /**
     * @brief Returns how many orders are outstanding.
     * @return The count.
     */
    std::size_t size() const noexcept {
      return size_;
    }
    /**
     * @brief Returns whether no order is outstanding.
     * @return `true` if none is.
     */
    bool empty() const noexcept {
      return size_ == 0;
    }
    /**
     * @brief Returns the oldest outstanding order; the queue must not be empty.
     * @return The order.
     */
    const QueuedOrder<BrokerTag>& front() const noexcept {
      return *begin();
    }

  private:
    friend class QueueingExecutor;
    Queue(const Slot* first, const Slot* last, std::size_t size) noexcept : first_(first), last_(last), size_(size) {}
    const Slot* first_;
    const Slot* last_;
    std::size_t size_;
  };

  /**
   * @brief Returns every outstanding order, oldest first.
   * @return A view of the orders; valid until the queue changes.
   */
  Queue queued() const noexcept {
    return Queue(slots_.data(), slots_.data() + slots_.size(), live_);
  }

  /**
   * @brief Calls `each` with every outstanding order in one instrument, oldest first.
   *
   * Visits only that instrument's orders, however many others are queued. `each` must not change the queue.
   *
   * @param instrument The instrument.
   * @param each Called as `each(const QueuedOrder&)`.
   */
  template <typename Each>
  void for_each_queued_in(const InstrumentId& instrument, Each&& each) const {
    each_serial_in(instrument, [&](std::uint64_t, const QueuedOrder<BrokerTag>& entry) {
      each(entry);
    });
  }

  /**
   * @brief Finds an outstanding order.
   * @param ref The reference.
   * @return A pointer into the queue (valid until the queue changes), or `nullptr`.
   */
  const QueuedOrder<BrokerTag>* find(const OrderRef<BrokerTag>& ref) const {
    const auto at = live_slot_of(ref);
    return at ? &slots_[*at].entry_ : nullptr;
  }

  /**
   * @brief Records the session date of a queued order; see `QueuedOrder::session_`.
   * @param ref The order.
   * @param session The session's market-local date.
   */
  void assign_session(const OrderRef<BrokerTag>& ref, Date session) {
    if (const auto at = live_slot_of(ref)) {
      slots_[*at].entry_.session_ = session;
    }
  }

  /**
   * @brief Removes an order from the queue.
   * @param ref The order.
   * @return `true` if it was queued.
   */
  bool withdraw(const OrderRef<BrokerTag>& ref) {
    const auto at = live_slot_of(ref);
    return at && withdraw_at(*at);
  }

  /**
   * @brief Marks a queued stop-limit order as released.
   * @param ref The order.
   * @return `true` if it was queued.
   */
  bool release(const OrderRef<BrokerTag>& ref) {
    const auto at = live_slot_of(ref);
    if (!at) {
      return false;
    }
    slots_[*at].entry_.released_ = true;
    return true;
  }

  /**
   * @brief Records an execution of part of a queued order, adding to its `QueuedOrder::filled_`; counted in
   *   `changes()`, since its working row changes.
   * @param ref The order.
   * @param quantity The quantity executed.
   * @return `true` if the order was queued and the sum fits.
   */
  bool record_fill(const OrderRef<BrokerTag>& ref, const Decimal64& quantity) {
    const auto at = live_slot_of(ref);
    if (!at) {
      return false;
    }
    auto& entry = slots_[*at].entry_;
    const auto filled = decimal_add(entry.filled_, quantity);
    if (!filled) {
      return false;
    }
    entry.filled_ = *filled;
    ++changes_;
    return true;
  }

  /**
   * @brief Records that a queued order met a matchable book; see `QueuedOrder::met_book_`.
   * @param ref The order.
   */
  void meet_book(const OrderRef<BrokerTag>& ref) noexcept {
    if (const auto at = live_slot_of(ref)) {
      slots_[*at].entry_.met_book_ = true;
    }
  }

  /**
   * @brief Sets the arrival of the orders accepted since the last call that carry a decision instant: that instant
   *   plus `latency`; see `QueuedOrder::arrives_at_`.
   * @param latency The order latency.
   */
  void stamp_arrivals(std::chrono::system_clock::duration latency) noexcept {
    for (auto slot = slots_.rbegin(); slot != slots_.rend() && !slot->arrival_seen_; ++slot) {
      if (slot->entry_.decided_at_) {
        slot->entry_.arrives_at_ = book_detail::arrival_after(*slot->entry_.decided_at_, latency);
        slot->arrival_seen_ = true;
      }
    }
  }

  /**
   * @brief Sets the arrival of every queued order with neither an arrival nor a decision instant (placed before trading
   *   started) to `at`.
   * @param at The first traded event plus the latency.
   */
  void anchor_arrivals(std::chrono::system_clock::time_point at) noexcept {
    for (auto& slot : slots_) {
      if (!slot.entry_.arrives_at_ && !slot.entry_.decided_at_) {
        slot.entry_.arrives_at_ = at;
        slot.arrival_seen_ = true;
      }
    }
  }

  /**
   * @brief Applies a book fill model's placement rules: an order naming no venue is given `route`, and a stop-limit
   *   order or one naming another venue is refused.
   * @param route The run's route (`BookFillModel::route`).
   */
  void set_book_rules(Venue route) noexcept {
    book_route_ = route;
  }

  /**
   * @brief Returns the venue an order asking for `venue` is placed at.
   * @param venue The venue the order names.
   * @return Under book rules, the route for an order naming none; otherwise `venue`.
   */
  Venue requested_route(Venue venue) const noexcept {
    return book_route_ && venue == Venue::UNSPECIFIED ? *book_route_ : venue;
  }

  /**
   * @brief Returns how many orders the executor accepted.
   * @return The count since construction, filled and withdrawn ones included.
   */
  std::uint64_t issued() const noexcept {
    return issued_;
  }

  /**
   * @brief Starts the next bar; orders accepted from now on cannot fill against it.
   */
  void open_bar() noexcept {
    ++bar_;
  }

  /**
   * @brief Returns the bar being replayed.
   * @return The bar number, counting from one.
   */
  std::uint64_t bar() const noexcept {
    return bar_;
  }

  /**
   * @brief Returns how many times the queue gained or lost an order (`place`, `cancel`, `withdraw`), or an order
   *   filled in part (`record_fill`).
   *
   * Releasing a stop and dating an order's session change neither its working row nor the count.
   *
   * @return The count since construction.
   */
  std::uint64_t changes() const noexcept {
    return changes_;
  }

  /**
   * @brief Stamps the orders accepted since the last call with their instrument's price now, and when it was observed.
   * @tparam PriceOf A callable from an `InstrumentId` to a pair of an optional price and an optional instant.
   * @param price_of The price lookup.
   */
  template <typename PriceOf>
  void stamp_decision_prices(PriceOf&& price_of) {
    for (auto slot = slots_.rbegin(); slot != slots_.rend() && !slot->priced_; ++slot) {
      slot->priced_ = true;
      auto [price, at] = price_of(slot->entry_.order_.instrument_);
      slot->entry_.decision_price_ = std::move(price);
      slot->entry_.decision_price_at_ = at;
    }
  }

  /**
   * @brief Sets the decision instant stamped on orders accepted from now on.
   * @param at The instant.
   * @param exact Whether `at` is exact or only an upper bound; see `QueuedOrder::decision_is_exact_`.
   */
  void deciding_at(std::chrono::system_clock::time_point at, bool exact = true) {
    deciding_at_ = at;
    decision_is_exact_ = exact;
  }

private:
  template <typename Strategy, typename CapsType, typename Fills>
  friend class Backtester;

  /** @brief One accepted order. */
  struct Slot {
    QueuedOrder<BrokerTag> entry_;
    /** @brief The number its reference states. */
    std::uint64_t serial_{0};
    /** @brief Turns false when it fills or is withdrawn, until `compact` drops it. */
    bool live_{true};
    /** @brief Whether `stamp_decision_prices` has seen it. */
    bool priced_{false};
    /** @brief Whether `stamp_arrivals` or `anchor_arrivals` has set its arrival. */
    bool arrival_seen_{false};
  };

  /** @brief Where the order with `serial` is in `slots_`, which stays sorted by serial. */
  std::optional<std::size_t> slot_of(std::uint64_t serial) const noexcept {
    const auto found =
      std::lower_bound(slots_.begin(), slots_.end(), serial, [](const Slot& slot, std::uint64_t wanted) {
        return slot.serial_ < wanted;
      });
    if (found == slots_.end() || found->serial_ != serial) {
      return std::nullopt;
    }
    return static_cast<std::size_t>(found - slots_.begin());
  }

  /**
   * @brief Where the outstanding order `ref` names is, or nothing if it was not issued here, is filled or is withdrawn.
   */
  std::optional<std::size_t> live_slot_of(const OrderRef<BrokerTag>& ref) const noexcept {
    const auto& text = ref.primary_;
    std::uint64_t serial = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), serial);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) {
      return std::nullopt;
    }
    const auto at = slot_of(serial);
    if (!at || !slots_[*at].live_ || !(slots_[*at].entry_.ref_ == ref)) {
      return std::nullopt;
    }
    return at;
  }

  /** @brief Calls `each` with the serial and the order of each outstanding order of one instrument, oldest first. */
  template <typename Each>
  void each_serial_in(const InstrumentId& instrument, Each&& each) const {
    const auto found = by_instrument_.find(instrument);
    if (found == by_instrument_.end()) {
      return;
    }
    for (const auto serial : found->second) {
      each(serial, slots_[*slot_of(serial)].entry_);
    }
  }

  /** @brief The outstanding order of a serial, or null. */
  const QueuedOrder<BrokerTag>* queued_at(std::uint64_t serial) const noexcept {
    const auto at = slot_of(serial);
    return at && slots_[*at].live_ ? &slots_[*at].entry_ : nullptr;
  }

  /** @brief Assigns the session of the outstanding order of a serial, which must be queued. */
  void assign_serial_session(std::uint64_t serial, const Date& session) noexcept {
    slots_[*slot_of(serial)].entry_.session_ = session;
  }

  /** @brief Marks the outstanding order of a serial, which must be queued, as released. */
  void release_serial(std::uint64_t serial) noexcept {
    slots_[*slot_of(serial)].entry_.released_ = true;
  }

  bool withdraw_serial(std::uint64_t serial) {
    const auto at = slot_of(serial);
    return at && slots_[*at].live_ && withdraw_at(*at);
  }

  bool withdraw_at(std::size_t at) {
    // Marked, not erased: compacted once removed orders outnumber the rest.
    auto& slot = slots_[at];
    slot.live_ = false;
    --live_;
    auto& serials = by_instrument_.find(slot.entry_.order_.instrument_)->second;
    serials.erase(std::find(serials.begin(), serials.end(), slot.serial_));
    ++changes_;
    if (slots_.size() - live_ > live_) {
      compact();
    }
    return true;
  }

  /** @brief Leaves a moved-from executor with nothing queued. */
  void forget_queue() noexcept {
    slots_.clear();
    by_instrument_.clear();
    live_ = 0;
    last_ref_.reset();
    ++changes_;
  }

  /** @brief Drops the removed orders, keeping the rest in placement order. */
  void compact() noexcept {
    slots_.erase(
      std::remove_if(
        slots_.begin(), slots_.end(),
        [](const Slot& slot) {
          return !slot.live_;
        }
      ),
      slots_.end()
    );
  }

  /** @brief Declared first: its move may throw, and then nothing else has moved. */
  ByInstrument by_instrument_;
  std::vector<Slot> slots_;
  std::size_t live_{0};
  std::optional<OrderRef<BrokerTag>> last_ref_;
  std::uint64_t issued_{0};
  std::uint64_t bar_{0};
  std::uint64_t changes_{0};
  std::optional<std::chrono::system_clock::time_point> deciding_at_;
  bool decision_is_exact_{true};
  /** @brief The run's route under book rules; empty under the bar model. */
  std::optional<Venue> book_route_;
};

/**
 * @brief Which points a replay records on its equity curve (`ReplayResult::equity_`); see
 *   `ReplayConfig::equity_curve_`.
 */
enum class EquityCurve {
  /**
   * @brief One point per period end, after the last bar of that period: one a day for daily bars, however
   *   many instruments trade. A ratio over the curve (`summarize`) is then per period.
   *
   * Precisely, one point for each run of consecutive bars sharing a period end, after the run's last bar: a
   * replay fed in period-end order (every `on_bars` replay, and an `on_bar` replay of one interval and one stamp
   * convention) gets one per period; bars whose period ends interleave (mixed intervals, or open- and
   * close-stamped bars) get a point at each change, so none is lost. The last period's point is recorded by
   * `finish`.
   */
  PER_PERIOD,
  /**
   * @brief One point per bar fed. A replay of many instruments records one per instrument per period, all at
   *   the same instant, and a ratio over them is per bar, not per period.
   */
  PER_BAR,
  /** @brief No points, for a run that does not read the curve; `summarize` then reports no ratio. */
  NONE,
};

/** @brief One point on a replay's equity curve: per period end, or per bar (`EquityCurve`). */
struct EquityPoint {
  /** @brief The period end of the bar it was recorded after. */
  std::chrono::system_clock::time_point at_{};
  /** @brief Cash plus positions marked at the latest closes, in the replay's currency. */
  Decimal64 equity_;
  /**
   * @brief The return since the previous point; `missing()` on the first point, after an unvalued bar,
   *   and after a point whose equity was zero or negative (a return on no capital is not defined).
   *
   * A statistic over these returns skips the missing ones. `summarize` refuses its ratios for a run
   * that reached non-positive equity before its last point; reducing a slice yourself, apply the same
   * check to the equity each return is measured from.
   */
  math::Scalar period_return_{0};
};

/** @brief Everything a replay produced; `summarize` turns it into a `Report`. */
struct ReplayResult {
  /**
   * @brief The equity curve, in order: one point per period end, or per bar, or none
   *   (`ReplayConfig::equity_curve_`), each where the equity could be valued.
   */
  std::vector<EquityPoint> equity_;
  /** @brief Every execution, in order. */
  std::vector<Execution> executions_;
  /**
   * @brief Instructions not placed: reconciliation could not build them, or the replay cannot model
   *   them (`BINDING_REFUSED`; see `QueueingExecutor::can_model`).
   */
  std::vector<strategy::Rejection> rejected_;
  /** @brief Instructions a risk guard refused. */
  std::vector<strategy::GuardRejection> refused_;
  /** @brief Bars that did not follow their predecessor; gaps are not interpolated. */
  std::size_t gaps_{0};
  /** @brief The bars replayed; bars fed as history (`ReplayConfig::trade_from_`) are in `history_bars_`. */
  std::size_t bars_{0};
  /** @brief Orders still queued when `finish` ran. */
  std::size_t unfilled_{0};
  /** @brief The currency of the equity curve (the replay's accounting currency). */
  Currency currency_{Currency{"KRW"}};
  /**
   * @brief Why the replay stopped early, if it did.
   *
   * Set when an execution could not be costed (no rate for the date or venue, or a market whose
   * trading day the replay cannot compute), the ledger could not record one, or a position could not
   * be marked at a bar's close (`mark_not_representable`). Every figure then covers the bars up to
   * the halt; the halting bar is counted in `bars_`, but nothing after the refusal ran on it.
   */
  std::optional<BrokerError> halted_;
  /** @brief Orders still working when the replay halted, cleared from the queue (unlike `unfilled_`). */
  std::size_t aborted_{0};
  /** @brief The quotes fed; see `ReportCaveats::quotes_` for what quote-driven orders mean in a replay. */
  std::size_t quotes_{0};
  /** @brief The records fed to `on_data`. */
  std::size_t records_{0};
  /**
   * @brief How many fill decisions could not be checked for causality; see
   *   `ReportCaveats::unchecked_fill_causality_`.
   *
   * Besides quotes, an order decided on one interval's bar and filled against another interval's
   * bar of the same instrument (a Tuesday daily bar against that week's weekly bar) can be one.
   * Separately, the nominal period end of an open-stamped monthly or yearly bar also dates its fills
   * and equity points, so a February fill can be dated in March.
   */
  std::size_t unchecked_fill_causality_{0};
  /**
   * @brief Bars whose equity total did not fit an exact decimal, so they have no curve point.
   *
   * The next point carries no return. The replay and its callbacks continue, with per-lot and
   * per-currency figures available, but the missing total also means no portfolio value for
   * weight sizing, so a weight-sized intent on such a bar is rejected (`NO_PORTFOLIO_VALUE`).
   */
  std::size_t unvalued_bars_{0};
  /** @brief The period end of the first unvalued bar, if any. */
  std::optional<std::chrono::system_clock::time_point> first_unvalued_;
  /** @brief Stop-limit orders a bar released; see `ReportCaveats::stop_releases_`. */
  std::size_t stop_releases_{0};
  /** @brief Fills of stops released inside a bar; see `ReportCaveats::stop_fills_intrabar_`. */
  std::size_t stop_fills_intrabar_{0};
  /** @brief Limit-type fills moved to stay in range; see `ReportCaveats::limit_fills_bounded_`. */
  std::size_t limit_fills_bounded_{0};
  /** @brief The fill model's market-price rule, or empty; see `ReportCaveats::market_price_rule_`. */
  std::string market_price_rule_;
  /** @brief Fills priced by the fill model's market-price rule; see `ReportCaveats::market_fills_by_rule_`. */
  std::size_t market_fills_by_rule_{0};
  /**
   * @brief Bars that closed with cash below zero in `currency_` (counted per bar fed, so two
   *   instruments count both).
   *
   * Under the default limits a replay borrows without limit: nothing refuses an unaffordable buy
   * unless `RiskLimits::enforce_buying_power_` is on, and even then a market buy is checked at the
   * reference price without commission and can overdraw on a gap. Short proceeds count as cash.
   * With negative starting cash every bar counts, while `lowest_cash_` (set by executions) may stay
   * empty.
   */
  std::size_t overdrawn_bars_{0};
  /** @brief The first bar end at which cash was below zero, if any. */
  std::optional<std::chrono::system_clock::time_point> first_overdrawn_;
  /** @brief The lowest cash any execution left in `currency_`, if below zero (checked at every fill). */
  std::optional<Money> lowest_cash_;
  /** @brief When `lowest_cash_` was reached (that execution's `Fill::at_`). */
  std::optional<std::chrono::system_clock::time_point> lowest_cash_at_;
  /** @brief `DAY` orders withdrawn unfilled when their session ended, as a broker does at the close. */
  std::size_t expired_day_orders_{0};
  /** @brief The bars fed as history, before `ReplayConfig::trade_from_`. */
  std::size_t history_bars_{0};
  /** @brief The books fed; see `ReportCaveats::books_` for what book-driven orders mean in a replay. */
  std::size_t books_{0};
  /** @brief Under a `BookFillModel`, its order latency; empty under the bar model. */
  std::optional<std::chrono::system_clock::duration> book_latency_;
  /** @brief Under a `BookFillModel`, its route; empty under the bar model. */
  std::optional<Venue> book_route_;
  /** @brief Executions of orders taking from a book's levels. */
  std::size_t taker_fills_{0};
  /** @brief Executions of resting orders by a trade at their price, after the size ahead of them. */
  std::size_t queue_fills_{0};
  /** @brief Executions of resting orders by a trade strictly through their price. */
  std::size_t through_fills_{0};
  /** @brief Executions that left part of their order unfilled. */
  std::size_t partial_fills_{0};
  /**
   * @brief Books not matchable when fed (not marked continuous, indicative, empty, or outside `OPEN`), counted at the
   *   feed only; each is a gap for its key.
   */
  std::size_t unmatchable_books_{0};
  /**
   * @brief Under a `BookFillModel`, orders that ended or were left at `finish` without ever meeting a matchable book;
   *   it says nothing of a gap while an order was working.
   */
  std::size_t orders_without_book_{0};
  /** @brief Executions against a merged tape, or under a smart route, which approximate where the order could trade. */
  std::size_t approximate_tape_fills_{0};
};

/// \cond ATL_REPLAY_DETAIL
namespace replay_detail {

/** @brief The type itself, in a context template argument deduction does not look at. */
template <typename T>
struct Given {
  using type = T;
};

} // namespace replay_detail
/// \endcond

/** @brief A replay's settings, besides the strategy and the bars. */
struct ReplayConfig {
  /** @brief The starting cash, in `currency_`. */
  Decimal64 cash_{Decimal64::parse("10000000")};
  /** @brief The accounting currency; the equity curve is in this currency only. */
  Currency currency_{Currency{"KRW"}};
  /** @brief Reference data for every instrument replayed; orders on an instrument without it are refused. */
  std::vector<Instrument> instruments_;
  /** @brief The risk limits, applied as they are live. */
  strategy::RiskLimits limits_;
  /**
   * @brief The session window phases are derived from and `DAY` orders expire at; one for the whole
   *   replay.
   *
   * Set it to the replayed market's session: US bars under the KRX default would expire orders at
   * the KRX close.
   */
  strategy::SessionWindow session_{strategy::SessionWindow::krx()};
  /**
   * @brief How many trailing bars the context caches per series, for indicators; must be positive.
   *   Unused for a strategy declaring `reads_bar_history = false`, which keeps none.
   */
  std::size_t series_capacity_{512};
  /**
   * @brief Which points the equity curve records: one per period end (the default), one per bar, or none.
   *
   * The bar counts (`overdrawn_bars_`, `unvalued_bars_`) are counted per bar whichever is chosen.
   */
  EquityCurve equity_curve_{EquityCurve::PER_PERIOD};
  /**
   * @brief The calendar `ctx.calendar()` returns, for a strategy asking about dates it has no bar
   *   for (such as whether tomorrow trades).
   *
   * Empty by default. It does not change the phase of a fed bar, which comes from `feed`'s
   * `trading_day` argument.
   */
  TradingCalendar calendar_;
  /**
   * @brief Where trading starts: an event earlier than it is history; empty, none is.
   *
   * A bar is history when its period end is earlier, a record when it became known earlier. History runs the
   * strategy's handlers, so its series and state warm up, and discards what they ask for, as a live warm-up does
   * (`Runner::feed_warmup`): nothing fills, no equity point is recorded, the clock and `on_phase` do not move,
   * and nothing is counted as rejected or refused. `on_start` still runs at the first event, and an order it
   * places rests through history and may fill on the first traded bar. A strategy keeping its own record of
   * having traded can start trading believing it holds a position the book does not.
   *
   * Set it to the smallest period end among the first traded date's bars, not to a bar's timestamp: an
   * open-stamped daily bar ends at the next one's timestamp. A quote before it is refused; a book before it is a
   * seed, which serves only as the top of that instrument's traded bars (`Backtester::feed(const DepthEvent&)`), and
   * is refused under a `BookFillModel`.
   */
  std::optional<std::chrono::system_clock::time_point> trade_from_;
  /**
   * @brief Whether a strategy declaring `reads_top_of_book` may replay with no book fed: its bars then take no top
   *   until a book comes. Without it such a replay is refused at its first traded bar with no book fed or seeded.
   */
  bool undefined_book_{false};
};

/**
 * @brief Replays bars (and quotes) through one strategy, with a ledger and a fill model.
 *
 * Feed bars with `feed`, in timestamp order across instruments, then call `finish` and `summarize`
 * the `result()`.
 *
 * @code
 * backtest::Backtester<MyStrategy> replay(MyStrategy{}, config);
 * for (const auto& bar : bars) {
 *   replay.feed(strategy::make_bar_event(id, BarInterval{1, BarUnit::DAY}, BarStamp::CLOSE, bar));
 * }
 * replay.finish();
 * const auto report = backtest::summarize(replay.result(), replay.fills());
 * @endcode
 *
 * Two replays, each with its own strategy, configuration and fill model, may run at once on two threads: a replay
 * writes only to its own objects. What they share (bars, records, instruments, price rules) must not change
 * meanwhile, and code of yours they call (a market-price rule, the strategy's own) must be safe on two threads.
 *
 * With `Fills = BookFillModel` the replay fills against recorded books and trades instead
 * (`feed(const RecordedBook&, std::optional<bool>)`, `feed(const RecordedTrade&, std::optional<bool>)`), and bars fill
 * nothing; see the vignette "Reading a backtest".
 *
 * @tparam Strategy The strategy type.
 * @tparam CapsType The broker capabilities the strategy sees as `Ctx::caps`.
 * @tparam Fills The fill model: `NextBarFillModel` (bars) or `BookFillModel` (recorded books and trades).
 */
template <typename Strategy, typename CapsType = strategy::NoCaps, typename Fills = NextBarFillModel>
class Backtester {
  static_assert(
    std::is_same_v<Fills, NextBarFillModel> || is_book_fill_model_v<Fills>,
    "a Backtester fills with NextBarFillModel or BookFillModel"
  );
  /** @brief Whether the replay fills against recorded books and trades. */
  static constexpr bool fills_books = is_book_fill_model_v<Fills>;

public:
  /** @brief The order-reference tag. */
  using Tag = BacktestTag;
  /** @brief The executor type. */
  using Executor = QueueingExecutor<Tag>;
  /** @brief The `runner::Runner` the replay drives, the same type a live session uses. */
  using Runner = runner::Runner<Strategy, CapsType, Tag, Executor>;

  /**
   * @brief Constructs a replay.
   * @param strategy The strategy.
   * @param config The settings.
   * @param fills The fill model (commission, slippage, limit pricing, sale tax; or a `BookFillModel`).
   */
  Backtester(
    Strategy strategy = {}, ReplayConfig config = {}, typename replay_detail::Given<Fills>::type fills = Fills{}
  )
  : config_(std::move(config)),
    fills_(std::move(fills)),
    ledger_(config_.cash_, config_.currency_, ExecutionHistory::NONE),
    clock_(config_.session_),
    runner_(std::move(strategy), config_.limits_, config_.series_capacity_) {
    for (const auto& reference : config_.instruments_) {
      runner_.context().set_instrument(reference);
    }
    runner_.context().set_calendar(config_.calendar_);
    runner_.context().set_session(config_.session_);
    // Its queue rows are the run's open orders, installed before every pass.
    runner::runner_detail::ReplayAccess::rows_listed(runner_);
    runner::runner_detail::ReplayAccess::omit_send_lists(runner_);
    result_.currency_ = config_.currency_;
    if constexpr (fills_books) {
      runner_.executor().set_book_rules(fills_.route());
      result_.book_latency_ = fills_.latency();
      result_.book_route_ = fills_.route();
    } else {
      result_.market_price_rule_ = fills_.market_price_rule();
    }
    if (config_.undefined_book_) {
      runner_.allow_undefined_book();
    }
  }

  /**
   * @brief Returns the strategy, to read the state it kept.
   * @return The strategy.
   */
  const Strategy& strategy() const noexcept {
    return runner_.strategy();
  }

  /**
   * @brief Returns the ledger: positions, cash and realized profit.
   *
   * It keeps no executions (`ExecutionHistory::NONE`): they are in `result().executions_`, once.
   *
   * @return The ledger.
   */
  const ReplayLedger& ledger() const noexcept {
    return ledger_;
  }

  /**
   * @brief Returns the fill model, for `summarize`.
   * @return The fill model.
   */
  const Fills& fills() const noexcept {
    return fills_;
  }

  /**
   * @brief Returns what the replay has produced so far.
   * @return The result.
   */
  const ReplayResult& result() const noexcept {
    return result_;
  }

  /**
   * @brief Returns the run's cash, with `RiskLimits::run_budget_` set (`runner::Runner::run_cash`).
   * @return The budget less what the replay's fills spent, plus what they returned, less their costs; or
   *   `std::nullopt` without a budget.
   */
  std::optional<Money> run_cash() const {
    return runner_.run_cash();
  }

  /**
   * @brief Returns the run's own shares of an instrument, with `RiskLimits::run_budget_` set.
   * @param instrument The instrument.
   * @return The shares, or `std::nullopt` without a budget.
   */
  std::optional<Decimal64> run_holding(const InstrumentId& instrument) const {
    return runner_.run_holding(instrument);
  }

  /**
   * @brief Replays one bar.
   *
   * In order: on the replay's first event, call `on_start` (`Runner::start`; its orders are eligible on
   * this bar), record the previous period's equity point if this bar begins another period
   * (`EquityCurve::PER_PERIOD`), fill orders resting from earlier bars against this bar (and call `on_fill`),
   * mark positions at the close (recording this bar's point under `EquityCurve::PER_BAR`), advance the clock
   * to the bar's period end
   * (calling `on_phase` on a change), then call `on_bar`, whose orders wait for a later bar. After a
   * halt it does nothing.
   *
   * For a strategy declaring `on_bars`, the bar is cached instead and held with the rest of its period;
   * the period goes to `on_bars` (one call per interval) when the first later bar arrives, before that
   * bar settles, or at a quote or a book at or after it, or at `finish`. Its orders wait for a later period's
   * bar, as `on_bar`'s do. Such a strategy is fed every bar of a period before anything later.
   *
   * A bar before `ReplayConfig::trade_from_` is history: it is priced and goes to `on_bar` (or its period to
   * `on_bars`), whose orders are discarded, and none of the other steps runs.
   *
   * Once a book has been fed or seeded, or for a bar carrying one, the bar goes on with `top_of_book_` set by the
   * replay from the instrument's last book (or its seed), received before the bar's end and after the session opened
   * on its date, not `indicative_` and not expired; a history or daily bar takes none, and a caller's own is cleared.
   *
   * @param event The bar; feed bars in timestamp order across instruments. Within one instrument
   *   and interval each bar's timestamp must be later than the last.
   * @param trading_day Whether the bar's date trades, for the phase; empty gives `UNKNOWN`.
   * @throws std::invalid_argument if `series_capacity_` is zero, or the bar is not later than the previous
   *   bar of its instrument and interval.
   *   The exception propagates after the bar was counted and settled; it does not set `ReplayResult::halted_`.
   * @throws std::invalid_argument (for a strategy declaring `on_bars`) if the bar's period was already
   *   delivered, it is earlier than bars already fed, or its instrument and interval already have a bar for
   *   that period; thrown before anything changes.
   * @throws std::invalid_argument if the bar is history and history has ended (`finish_history`, or a traded
   *   event), or it ends at or before a book already fed, before anything changes.
   * @throws std::logic_error for a strategy declaring `reads_top_of_book`, at a traded bar with no book fed or seeded,
   *   unless `ReplayConfig::undefined_book_` is set, before anything changes.
   */
  void feed(const strategy::BarEvent& event, std::optional<bool> trading_day = true) {
    if (result_.halted_) {
      pending_.clear();
      return;
    }
    throw_if_latched();
    // A bar ending at or before a book already fed would be decided with that book in view.
    if (const auto book_at = latest_book_or_trade(); book_at && !(*book_at < event.period_end_)) {
      throw std::invalid_argument(
        "a bar ending at or before a book or a trade already fed: feed books, trades and bars in time order, the bars "
        "of an instant before its books and trades"
      );
    }
    const bool history = is_history(event.period_end_);
    if (!history) {
      check_traded(event.period_end_, trading_day);
    }
    if constexpr (Runner::takes_records) {
      // A bar that ended before a record already fed would be decided with that record in view.
      if (latest_record_at_ && event.period_end_ < *latest_record_at_) {
        throw std::invalid_argument(
          "a bar that ended before a record already fed: feed records and bars in time order, a record before "
          "the bars of its instant"
        );
      }
    }
    if constexpr (Runner::reads_top_of_book) {
      if (!history && !books_fed_ && !config_.undefined_book_) {
        throw std::logic_error(
          "this strategy reads the top of the book (reads_top_of_book), and no book was fed: feed the recorded books, "
          "or set ReplayConfig::undefined_book_ to replay with the top undefined"
        );
      }
    }
    // Fed books are the one source of the top, so a caller's own is replaced.
    if (books_fed_ || event.top_of_book_) {
      strategy::BarEvent with_top = event;
      with_top.top_of_book_ = history ? std::nullopt : replayed_top(event);
      replay_bar(with_top, history, trading_day);
      return;
    }
    replay_bar(event, history, trading_day);
  }

private:
  /** @brief The rest of `feed(const BarEvent&)`, after its checks. */
  void replay_bar(const strategy::BarEvent& event, bool history, std::optional<bool> trading_day) {
    auto& slot = slot_for(event.instrument_);
    if constexpr (Runner::takes_bar_slices) {
      // Before anything changes, so that a refused bar leaves the replay as it was.
      check_slice_order(event, slot);
      if (!pending_.empty() && pending_.period_end() < event.period_end_) {
        deliver_pending();
        if (result_.halted_) {
          return;
        }
      }
    }
    if (!max_bar_end_ || *max_bar_end_ < event.period_end_) {
      max_bar_end_ = event.period_end_;
    }
    // Before `open_bar`, so that an order `on_start` places is eligible on this bar.
    start_strategy();
    if (history) {
      ++result_.history_bars_;
      set_price(slot, event);
      if constexpr (Runner::takes_bar_slices) {
        collect_for_slice(event, slot);
      } else {
        install_portfolio();
        runner_.feed_warmup(event);
      }
      previous_ = std::make_pair(event.interval_, event.period_end_);
      return;
    }
    history_over_ = true;
    note_traded(event.period_end_, trading_day);
    ++result_.bars_;
    if (previous_ && !ReplayClock::contiguous(previous_->first, previous_->second, event)) {
      ++result_.gaps_;
    }

    // Before anything fills, so that an order placed during this bar cannot fill against it.
    runner_.executor().open_bar();
    // Every decision of a bar is dated at its period end, only nominal for an open-stamped day or longer.
    runner_.executor().deciding_at(event.period_end_, period_end_is_exact(event));

    // Before this bar fills anything, so that the point is the equity its period ended with.
    if (period_point_ && *period_point_ != event.period_end_) {
      record_point(*period_point_);
    }
    settle_queued_against(event, slot);
    // The halt stops this bar too: nothing runs after the refusal.
    if (result_.halted_) {
      return;
    }
    // A mark that does not fit halts: `on_bar` would see the old value beside this bar's price.
    if (slot.lot_ && !ledger_.mark_lot(*slot.lot_, event.bar_.close_)) {
      BrokerError error;
      error.category_ = ErrorCategory::INVALID_ARGUMENT;
      error.reached_broker_ = false;
      error.broker_code_ = "mark_not_representable";
      error.message_ = "a position in " + event.instrument_.symbol_ +
        " could not be valued at the "
        "bar's close without leaving an exact decimal, so the replay stopped rather than let a "
        "strategy decide on a position one bar behind its price";
      result_.halted_ = std::move(error);
      abort_queue();
      return;
    }
    count_bar(event);

    // With the marks: `Runner::settle` values a market order at the last price.
    set_price(slot, event);

    if (clock_.advance(event, phase_answer(event.period_end_, trading_day))) {
      runner_.context().set_phase(clock_.phase());
      // With the price: `Runner::feed(MarketPhase)` does not set the time, by which the guard counts recent sends.
      runner_.context().set_now(event.period_end_);
      // Before the phase change, so that `on_phase` decides on this bar's fills and marks.
      install_portfolio();
      drain_reports(runner_.feed(clock_.phase()));
    } else {
      runner_.context().set_phase(clock_.phase());
    }

    if constexpr (Runner::takes_bar_slices) {
      collect_for_slice(event, slot);
    } else {
      install_portfolio();
      record_bar(event, slot);
      // Again, for a context a handler of the phase change moved in.
      set_price(slot, event);
      runner_.context().set_now(event.period_end_);
      drain_reports(runner::runner_detail::ReplayAccess::feed_recorded(runner_, event));
    }
    // After the dispatch, so that the orders it placed are reported.
    publish_order_updates();
    previous_ = std::make_pair(event.interval_, event.period_end_);
  }

  /**
   * @brief The top of book a traded bar takes, from the instrument's last book or its seed.
   *
   * None from a book that is indicative, expired or older than the session's open.
   * None for a bar without a fixed length or ending off the minute.
   */
  std::optional<TopOfBook> replayed_top(const strategy::BarEvent& event) const {
    const auto length = bar_interval_length(event.interval_);
    if (
      !length ||
      event.period_end_.time_since_epoch() % std::chrono::minutes(1) != std::chrono::system_clock::duration::zero()
    ) {
      return std::nullopt;
    }
    const DepthSnapshot* book = runner_.context().depth(event.instrument_);
    if (book == nullptr) {
      const auto seed = seeds_.find(event.instrument_);
      if (seed == seeds_.end()) {
        return std::nullopt;
      }
      book = &seed->second;
    }
    const auto opens = clock_.session().opens_at(event.period_end_ - *length);
    if (
      book->indicative_ || book->received_at_ < opens || !(book->received_at_ < event.period_end_) ||
      (book->valid_until_ && !(event.period_end_ < *book->valid_until_))
    ) {
      return std::nullopt;
    }
    return book->top_of_book();
  }

public:
  /**
   * @brief Ends history now (`ReplayConfig::trade_from_`): delivers a pending history period to `on_bars`, after
   *   which every history handler has run and no traded one has. An event before `trade_from_` is refused
   *   afterwards. Optional, and idempotent: without it the first traded event delivers that period.
   */
  void finish_history() {
    if (history_over_ || result_.halted_) {
      return;
    }
    if constexpr (Runner::takes_bar_slices) {
      if (!pending_.empty() && is_history(pending_.period_end())) {
        deliver_pending();
      }
    }
    history_over_ = true;
  }

  /**
   * @brief Replays one quote: moves the price and the clock to it, re-derives the phase (calling
   *   `on_phase` on a change), calls `on_quote`, and publishes order updates.
   *
   * On the replay's first event, `on_start` is called first, after the quote's instant is taken as
   * the decision instant: its orders cannot fill against a bar whose period began before the quote.
   *
   * A quote does not mark the ledger, record an equity point or fill anything. An order placed from
   * `on_quote` fills against a later bar, not the quote (see `ReportCaveats::quotes_`). Compared
   * with a live loop, `on_phase` fires before `on_quote` here (live, after the iteration's polls),
   * and order updates are published here after every quote (live, only when the working-order poll
   * runs) to a strategy that declares `on_order_update`.
   * A quote before the first bar is fine; its orders wait for a bar.
   *
   * @param event The quote; feed it in timestamp order with the bars, since the clock follows
   *   whatever instant it is given, even backwards.
   * @param trading_day Whether the quote's date trades; empty gives `UNKNOWN`.
   * @throws std::invalid_argument for a strategy declaring `on_bars`, if the quote is earlier than bars
   *   already fed; a quote at or after a pending period first delivers that period to `on_bars`.
   * @throws std::invalid_argument if the quote is before `ReplayConfig::trade_from_`, or earlier than a book already
   *   fed.
   */
  void feed(const strategy::QuoteEvent& event, std::optional<bool> trading_day = true) {
    if (result_.halted_) {
      pending_.clear();
      return;
    }
    throw_if_latched();
    if (config_.trade_from_ && event.quote_.received_at_ < *config_.trade_from_) {
      throw std::invalid_argument("a quote before trade_from_: a replay feeds no quote as history");
    }
    if (const auto book_at = latest_book_or_trade(); book_at && event.quote_.received_at_ < *book_at) {
      throw std::invalid_argument(
        "a quote earlier than a book or a trade already fed: feed quotes, books and trades in time order"
      );
    }
    check_traded(event.quote_.received_at_, trading_day);
    if constexpr (Runner::takes_bar_slices) {
      // The pending period is delivered while its own price, clock and phase are still installed.
      const auto at = event.quote_.received_at_;
      if (!pending_.empty() && at < pending_.period_end()) {
        throw std::invalid_argument(
          "a quote earlier than bars already fed: with on_bars, feed quotes and bars in time order"
        );
      }
      if (pending_.empty() && delivered_through_ && at < *delivered_through_) {
        throw std::invalid_argument(
          "a quote earlier than a period already delivered: with on_bars, feed quotes and bars in time order"
        );
      }
      if (!pending_.empty()) {
        deliver_pending();
        if (result_.halted_) {
          return;
        }
      }
    }
    history_over_ = true;
    ++result_.quotes_;
    if (!latest_quote_at_ || *latest_quote_at_ < event.quote_.received_at_) {
      latest_quote_at_ = event.quote_.received_at_;
    }
    // The runner prices the instrument at this quote before any handler runs on it.
    slot_for(event.quote_.instrument_).priced_at_ = event.quote_.received_at_;
    // Dated before anything can place an order (`QueuedOrder::decided_at_`).
    runner_.executor().deciding_at(event.quote_.received_at_);
    // After the dating, unlike the bar path: a bar that began before the quote cannot fill an `on_start` order.
    start_strategy();
    note_traded(event.quote_.received_at_, trading_day);
    if constexpr (fills_books) {
      assign_and_expire(event.quote_.received_at_, false);
    }

    // The phase at the quote's own instant: the default limits refuse an opening order outside `OPEN`.
    const bool phase_changed =
      clock_.advance_to(event.quote_.received_at_, phase_answer(event.quote_.received_at_, trading_day));
    runner_.context().set_phase(clock_.phase());
    if (phase_changed) {
      // Price and time before the phase change, as on the bar path: `on_phase` sizes and stamps by them.
      runner_.context().set_last_price(event.quote_.instrument_, event.quote_.last_price_);
      runner_.context().set_now(event.quote_.received_at_);
      install_portfolio();
      drain_reports(runner_.feed(clock_.phase()));
    }

    install_portfolio();
    drain_reports(runner_.feed(event));
    // After the dispatch, as on the bar path.
    publish_order_updates();
  }

  /**
   * @brief Replays one book: stores it for `ctx.depth` under the instrument subscribed; for a strategy declaring
   *   `on_depth`, moves the clock to it, re-derives the phase (calling `on_phase` on a change), calls `on_depth`, and
   *   publishes order updates.
   *
   * A book prices nothing, marks nothing and fills nothing. An order placed from `on_depth` is dated at the book's
   * `received_at_` and fills against a later bar (see `ReportCaveats::books_`). On the replay's first event,
   * `on_start` is called first, before the book is stored, and its orders are undated, as on a bar.
   *
   * Under a `BookFillModel` such a book, without the importer's statement (`RecordedBook`), is never matchable: it is
   * stored and dispatched as above, counted in `ReplayResult::unmatchable_books_`, and is a gap for its key.
   *
   * Feed books in time order with the other events. A bar or a record at a book's instant must be fed before the book,
   * and is refused after it; a quote at its instant may come on either side. With `on_bars`, a buffered period that
   * ends at or before the book is delivered first, so its slice does not see the book.
   *
   * Under the bar model, a book before `ReplayConfig::trade_from_` is a seed: staged for that instrument's traded bars
   * only (`strategy::BarEvent::top_of_book_`) until a book for it is fed; it starts nothing, is not counted in
   * `books_`, and never reaches `on_start`, `on_depth`, `ctx.depth` or the clock. A `BookFillModel` replay refuses it.
   *
   * @param event The book, and the instrument subscribed, whose country and symbol must be the book's (the venue may
   *   differ).
   * @param trading_day Whether the book's date trades; empty gives `UNKNOWN`.
   * @throws std::invalid_argument before anything changes if the instruments differ, the book is a seed after history
   *   ended (`finish_history`, or a traded event), or under a `BookFillModel` is before `ReplayConfig::trade_from_`, or
   *   it is earlier than a bar period end, a quote, a record or a book already fed; under a `BookFillModel` also as
   *   `feed(const RecordedBook&, std::optional<bool>)` says.
   */
  void feed(const strategy::DepthEvent& event, std::optional<bool> trading_day = true) {
    feed_book(event, trading_day, false);
  }

  /**
   * @brief Replays one recorded book with the importer's statement of continuity: under a `BookFillModel` it fills
   *   orders that arrived before it, then is stored or dispatched as `feed(const strategy::DepthEvent&,
   *   std::optional<bool>)` does.
   *
   * In order: sessions are assigned and ended orders withdrawn; the book replaces its key's book (what this replay's
   * takers took is reset, and the size ahead of resting orders capped at what it shows); every order that arrived before
   * it and has met no matchable book walks the levels, joins its level's queue or is withdrawn, each fill committed
   * before `on_fill`; then the book is stored or goes to `on_depth`. The clock, `Context::now()` and the phase move to
   * the book before the first of those changes, and not at all for a book that changes nothing.
   *
   * A book is matchable when `continuous_` is set, it has a level, it is not indicative, and the phase at its
   * `received_at_` is `OPEN`, from its date's answer (a `trading_day` given on that date, else
   * `ReplayConfig::calendar_`). Anything else is a gap: nothing fills on the key until a fresh matchable book. A bar
   * replay has no such overload: it takes books as `strategy::DepthEvent`.
   *
   * @tparam Recorded `RecordedBook`; the overload exists only under a `BookFillModel`.
   * @param recorded The book and the importer's statement.
   * @param trading_day Whether the book's date trades; empty gives no answer.
   * @throws std::invalid_argument before anything changes as `feed(const strategy::DepthEvent&, std::optional<bool>)`
   *   does, and under a `BookFillModel` if the book is earlier than a traded event already fed, its `trading_day`
   *   contradicts the answer kept for its date, or its tape is one the route cannot use or another than its key's; and
   *   if a level has a price not above zero or a size not held (`book_quantity_scale`), a side is not strictly
   *   best-first, or the book is crossed without being indicative.
   * @throws std::logic_error if an earlier fill notification threw.
   */
  template <typename Recorded, std::enable_if_t<fills_books && std::is_same_v<Recorded, RecordedBook>, int> = 0>
  void feed(const Recorded& recorded, std::optional<bool> trading_day = true) {
    if (!result_.halted_) {
      throw_if_latched();
      book_detail::check_recorded_book(recorded.event_.book_);
    }
    feed_book(recorded.event_, trading_day, recorded.continuous_);
  }

  /**
   * @brief Replays one recorded trade under a `BookFillModel`: it fills resting orders on the other side of its
   *   aggressor, at their limits.
   *
   * In order: sessions are assigned and ended orders withdrawn; then, when the trade is marked continuous, the phase at
   * it is `OPEN` and its key has a matchable book, its quantity is spent once: first on resting orders strictly through
   * its price (best price first, oldest first), then on the size ahead at its price, then on resting orders at its
   * price, oldest first. A seller-initiated trade fills only buys, a buyer-initiated one only sells, and an unknown
   * side nothing. A trade not marked continuous is a gap for its key. The fills are committed before `on_fill`, and
   * order updates are published when the queue changed.
   *
   * Feed trades in time order with every other event; a book and a trade at one instant go in feed order. After a trade,
   * a bar ending at or before it and a record known at or before it are refused, and so is a quote or a book earlier
   * than it.
   *
   * @tparam Trade `RecordedTrade`; the overload exists only under a `BookFillModel`.
   * @param trade The trade.
   * @param trading_day Whether the trade's date trades; empty gives no answer.
   * @throws std::invalid_argument before anything changes if the trade is before `ReplayConfig::trade_from_`, earlier
   *   than a bar period end, a quote, a record, a book or a trade already fed, its `trading_day` contradicts the answer
   *   kept for its date, or its tape is one the route cannot use or another than its key's; and a continuous trade
   *   whose price is not above zero or whose quantity is not held (`book_quantity_scale`).
   * @throws std::logic_error if an earlier fill notification threw.
   */
  template <typename Trade, std::enable_if_t<fills_books && std::is_same_v<Trade, RecordedTrade>, int> = 0>
  void feed(const Trade& trade, std::optional<bool> trading_day = true) {
    if (result_.halted_) {
      pending_.clear();
      return;
    }
    throw_if_latched();
    if (trade.continuous_) {
      book_detail::check_recorded_trade(trade.price_, trade.quantity_);
    }
    const auto at = trade.received_at_;
    if (config_.trade_from_ && at < *config_.trade_from_) {
      throw std::invalid_argument("a trade before trade_from_: a replay feeds no trade as history");
    }
    const auto book_at = latest_book_or_trade();
    if (
      (max_bar_end_ && at < *max_bar_end_) || (latest_quote_at_ && at < *latest_quote_at_) ||
      (latest_record_at_ && at < *latest_record_at_) || (book_at && at < *book_at)
    ) {
      throw std::invalid_argument(
        "a trade earlier than a bar, a quote, a record, a book or a trade already fed: feed trades in time order with "
        "the rest"
      );
    }
    check_traded(at, trading_day);
    check_tape(trade.instrument_, trade.tape_);
    if constexpr (Runner::takes_bar_slices) {
      if (!pending_.empty()) {
        deliver_pending();
        if (result_.halted_) {
          return;
        }
      }
    }
    start_strategy();
    history_over_ = true;
    book_.latest_trade_at_ = at;
    note_traded(at, trading_day);
    auto& key = book_.keys_[trade.instrument_];
    if (!key.tape_) {
      key.tape_ = trade.tape_;
    }
    book_.moving_to_ = at;
    book_.moved_ = false;
    const auto changes = runner_.executor().changes();
    assign_and_expire(at, true);
    if (!trade.continuous_) {
      drop_book(key);
    } else if (key.book_) {
      // Not kept here: an order the trade can fill rests in today's session, whose answer its assignment kept.
      const auto phase = clock_.session().phase(at, resolved_answer(clock_.session().local_date(at), false));
      if (phase == strategy::MarketPhase::OPEN) {
        match_trade(key, trade);
      }
    }
    book_.moving_to_.reset();
    if (!result_.halted_ && runner_.executor().changes() != changes) {
      publish_order_updates();
    }
    book_.latched_ = false;
  }

private:
  /** @brief Feeds a book for both overloads of `feed`; `continuous` is `false` for a plain book. */
  void feed_book(const strategy::DepthEvent& event, std::optional<bool> trading_day, bool continuous) {
    if (result_.halted_) {
      pending_.clear();
      return;
    }
    throw_if_latched();
    const auto at = event.book_.received_at_;
    if (
      event.instrument_.country_ != event.book_.instrument_.country_ ||
      event.instrument_.symbol_ != event.book_.instrument_.symbol_
    ) {
      throw std::invalid_argument(
        "a book keyed by another instrument: the instrument subscribed must have the book's country and symbol"
      );
    }
    const bool seed = is_history(at);
    if constexpr (fills_books) {
      if (seed) {
        throw std::invalid_argument("a book before trade_from_: a book replay feeds no book as history");
      }
    }
    // Every check before anything changes.
    const auto book_at = latest_book_or_trade();
    if (
      (max_bar_end_ && at < *max_bar_end_) || (latest_quote_at_ && at < *latest_quote_at_) ||
      (latest_record_at_ && at < *latest_record_at_) || (book_at && at < *book_at)
    ) {
      throw std::invalid_argument(
        "a book earlier than a bar, a quote, a record, a book or a trade already fed: feed books in time order with "
        "the rest"
      );
    }
    if (seed) {
      // Staged, never in the context: nothing starts, nothing is counted, and history goes on.
      seeds_[event.instrument_] = event.book_;
      latest_book_at_ = at;
      books_fed();
      return;
    }
    if constexpr (fills_books) {
      check_traded(at, trading_day);
      check_tape(event.instrument_, event.book_.instrument_.venue_);
    } else {
      static_cast<void>(continuous);
    }
    if constexpr (Runner::takes_bar_slices) {
      // A buffered period ends at or before the book (checked above), so it is delivered first, without the book.
      if (!pending_.empty()) {
        deliver_pending();
        if (result_.halted_) {
          return;
        }
      }
    }
    // Before the book is stored, so `on_start` does not see it; undated, as on the bar path.
    start_strategy();
    history_over_ = true;
    ++result_.books_;
    latest_book_at_ = at;
    seeds_.erase(event.instrument_);
    books_fed();
    if constexpr (fills_books) {
      book_steps(event, trading_day, continuous);
    } else if constexpr (!strategy::strategy_detail::declares_on_depth<Strategy>) {
      static_cast<void>(trading_day);
      static_cast<void>(runner_.feed(event));
    } else {
      // Dated before anything can place an order, as on the quote path, without the quote's price.
      runner_.executor().deciding_at(at);
      const bool phase_changed = clock_.advance_to(at, trading_day);
      runner_.context().set_phase(clock_.phase());
      if (phase_changed) {
        runner_.context().set_now(at);
        install_portfolio();
        drain_reports(runner_.feed(clock_.phase()));
      }
      install_portfolio();
      drain_reports(runner_.feed(event));
      publish_order_updates();
    }
  }

public:
  /**
   * @brief Replays one record: moves the clock to when it became known, re-derives the phase (calling
   *   `on_phase` on a change), calls `on_data`, and publishes order updates.
   *
   * Only for a strategy declaring `on_data`, with a record of its `data_type`. Feed records in time order with
   * the bars, and a record before the bars of its instant, so that a bar's handler sees what was known by the
   * bar's end. With `on_bars`, a buffered period that ended before the record is delivered first; one that ends
   * at the record's instant stays buffered, so its slice sees the record.
   *
   * An order placed from `on_data` is dated at `known_at_`: it fills against a bar whose period began at or
   * after the record, never at an earlier bar's open. Where a bar's start is not derivable (a close-stamped
   * weekly, monthly or yearly bar) the fill is allowed and counted in `ReplayResult::unchecked_fill_causality_`,
   * as for a quote. A record does not price an instrument, mark the ledger, record an equity point or fill
   * anything. On the replay's first event, `on_start` is called first, dated at the record.
   *
   * A record before `ReplayConfig::trade_from_` is history: it goes to `on_data`, whose orders are discarded,
   * without moving the clock; `on_start`'s orders are then undated.
   *
   * @tparam T The record type.
   * @param event The record.
   * @param trading_day Whether the record's date trades; empty gives `UNKNOWN`.
   * @throws std::invalid_argument if the record is earlier than a record or a bar already fed, or, for a strategy
   *   declaring `on_bars`, than a period already delivered, or is history after history ended, or is known at or
   *   before a book already fed.
   */
  template <typename T>
  void feed(const strategy::DataEvent<T>& event, std::optional<bool> trading_day = true) {
    static_assert(
      strategy::strategy_detail::declares_on_data<Strategy>,
      "a record fed to a strategy that declares no on_data would vanish: declare on_data, or feed no records"
    );
    static_assert(std::is_same_v<T, typename Runner::DataRecord>, "a record must be of the strategy's data_type");
    if (result_.halted_) {
      pending_.clear();
      return;
    }
    throw_if_latched();
    const auto at = event.known_at_;
    const bool history = is_history(at);
    if (latest_record_at_ && at < *latest_record_at_) {
      throw std::invalid_argument("a record earlier than a record already fed: feed records in time order");
    }
    if (const auto book_at = latest_book_or_trade(); book_at && !(*book_at < at)) {
      throw std::invalid_argument(
        "a record known at or before a book or a trade already fed: feed records, books and trades in time order, the "
        "records of an instant before its books and trades"
      );
    }
    if (!history) {
      check_traded(at, trading_day);
    }
    if (previous_ && at < previous_->second) {
      throw std::invalid_argument(
        "a record earlier than a bar already fed: feed records and bars in time order, a record before the bars "
        "of its instant"
      );
    }
    if constexpr (Runner::takes_bar_slices) {
      if (!pending_.empty() && at < pending_.period_end()) {
        throw std::invalid_argument(
          "a record earlier than bars already fed: with on_bars, feed records and bars in time order"
        );
      }
      if (pending_.empty() && delivered_through_ && at < *delivered_through_) {
        throw std::invalid_argument(
          "a record earlier than a period already delivered: with on_bars, feed records and bars in time order"
        );
      }
      // A period ending at the record's instant is delivered after it: its slice sees what was known by its end.
      if (!pending_.empty() && pending_.period_end() < at) {
        deliver_pending();
        if (result_.halted_) {
          return;
        }
      }
    }
    ++result_.records_;
    latest_record_at_ = at;
    if (history) {
      // Undated, so an order `on_start` places here rests through history as one placed at a history bar does.
      start_strategy();
      install_portfolio();
      runner_.feed_warmup(event);
      return;
    }
    history_over_ = true;
    runner_.executor().deciding_at(at);
    start_strategy();
    note_traded(at, trading_day);
    if constexpr (fills_books) {
      assign_and_expire(at, false);
    }
    const bool phase_changed = clock_.advance_to(at, phase_answer(at, trading_day));
    runner_.context().set_phase(clock_.phase());
    if (phase_changed) {
      runner_.context().set_now(at);
      install_portfolio();
      drain_reports(runner_.feed(clock_.phase()));
    }
    install_portfolio();
    drain_reports(runner_.feed(event));
    publish_order_updates();
  }

  /**
   * @brief Ends the replay: calls `on_stop` (with the current portfolio, including orders from the
   *   last bar), settles what it asked for, and counts the orders still queued.
   *
   * For a strategy declaring `on_bars`, the last period's bars are delivered first. A replay given no
   * event calls `on_start` before `on_stop`.
   *
   * After a halt it does nothing; `on_stop` is not called.
   */
  void finish() {
    throw_if_latched();
    if (result_.halted_) {
      // Without `Runner::stop`: `on_stop` could place an order into a replay that can no longer cost one.
      pending_.clear();
      if constexpr (fills_books) {
        // A fill or mark after the last point is still recorded, with no return.
        if (book_.progress_after_point_ && book_.progress_at_ && config_.equity_curve_ != EquityCurve::NONE) {
          equity_gap_ = true;
          record_point(*book_.progress_at_);
        }
        count_orders_without_book();
      }
      return;
    }
    // A replay given no event still starts the strategy before stopping it.
    start_strategy();
    if constexpr (Runner::takes_bar_slices) {
      // Before `on_stop` and the `unfilled_` count, so that both see what the last period placed.
      if (!pending_.empty()) {
        deliver_pending();
        if (result_.halted_) {
          return;
        }
      }
    }
    if (period_point_) {
      record_point(*period_point_);
    }
    if constexpr (fills_books) {
      // A terminal point, with no return, so that closing equity includes a fill after the last point.
      if (book_.fill_after_point_ && book_.last_fill_at_ && config_.equity_curve_ != EquityCurve::NONE) {
        equity_gap_ = true;
        record_point(*book_.last_fill_at_);
      }
    }
    install_portfolio();
    drain_reports(runner_.stop());
    // After `on_stop` and before the `unfilled_` count, so that the count describes the final queue.
    publish_order_updates();
    result_.unfilled_ = runner_.executor().queued().size();
    if constexpr (fills_books) {
      count_orders_without_book();
    }
  }

private:
  /**
   * @brief What the replay keeps of one instrument, so that a bar finds it with one lookup.
   *
   * Where its lot is in the ledger (once a fill opened one; lots never move), where the context keeps its last
   * price and, per interval, its series (or its newest bar time), and the period end of its latest bar collected for `on_bars`. The
   * pointers are into the context; they are dropped whenever the context was replaced
   * (`forget_pointers_if_replaced`), since a move brings in other storage.
   */
  struct InstrumentSlot {
    /** @brief What is kept per interval of the instrument. */
    struct ByInterval {
      /** @brief The interval. */
      BarInterval interval_{1, BarUnit::DAY};
      /** @brief The period end of its bar in the period being collected, if it has one there. */
      std::optional<std::chrono::system_clock::time_point> pending_;
      /** @brief The context's series of it, once found. */
      analytics::SeriesBuffer* series_{nullptr};
      /** @brief With no bar history kept, the context's newest bar time of it instead, once found. */
      std::optional<std::chrono::system_clock::time_point>* bar_time_{nullptr};
    };
    /** @brief The lot's place in the ledger, once a fill opened one. */
    std::optional<std::size_t> lot_;
    /** @brief The context's last-price entry, once set. */
    Decimal64* price_{nullptr};
    /** @brief When the context's last price of it was observed (a bar's period end, a quote's time). */
    std::optional<std::chrono::system_clock::time_point> priced_at_;
    /** @brief One entry per interval seen. */
    std::vector<ByInterval> intervals_;

    /**
     * @brief Returns the entry of an interval, made if it is the first bar of it.
     * @param interval The interval.
     * @return The entry.
     */
    ByInterval& interval(BarInterval interval) {
      for (auto& entry : intervals_) {
        if (entry.interval_ == interval) {
          return entry;
        }
      }
      ByInterval added;
      added.interval_ = interval;
      intervals_.push_back(added);
      return intervals_.back();
    }
  };

  /** @brief One price's queue of our resting orders on one side, under a book model. */
  struct LevelQueue {
    Decimal64 price_;
    /** @brief The size ahead of the first of them; unknown until a book shows the price. */
    std::optional<Decimal64> ahead_;
    /** @brief Oldest first; a withdrawn order leaves at the next lookup. */
    std::vector<OrderRef<Tag>> orders_;
  };

  /** @brief What the replay keeps of one subscribed instrument under a book model. */
  struct KeyBook {
    std::optional<Venue> tape_;
    /** @brief The latest book, while it is matchable. */
    std::optional<DepthSnapshot> book_;
    /** @brief What this replay's takers took from `book_` at each price. */
    std::vector<std::pair<Decimal64, Decimal64>> taken_bids_;
    std::vector<std::pair<Decimal64, Decimal64>> taken_asks_;
    /** @brief The level queues, best price first. */
    std::vector<LevelQueue> buys_;
    std::vector<LevelQueue> sells_;
  };

  /** @brief What the replay keeps under a book model. */
  struct BookState {
    std::unordered_map<InstrumentId, KeyBook, id_detail::InstrumentIdHash> keys_;
    /** @brief Each date's kept answer. */
    std::map<Date, bool> answers_;
    /** @brief The latest traded event. */
    std::optional<std::chrono::system_clock::time_point> session_clock_;
    /** @brief Whether orders placed before trading started were given their arrival. */
    bool anchored_{false};
    /** @brief How many orders met a matchable book. */
    std::uint64_t met_{0};
    /** @brief The instant the clock moves to, once, during a book or trade. */
    std::optional<std::chrono::system_clock::time_point> moving_to_;
    bool moved_{false};
    /** @brief When the last trade fed was received. */
    std::optional<std::chrono::system_clock::time_point> latest_trade_at_;
    /** @brief Set from a batch's commit until its notifications returned; still set after that, one threw. */
    bool latched_{false};
    /** @brief Whether a book or trade filled since the last equity point. */
    bool fill_after_point_{false};
    /** @brief The instant of the last such fill. */
    std::optional<std::chrono::system_clock::time_point> last_fill_at_;
    /** @brief Whether a fill or a successful mark came since the last equity point. */
    bool progress_after_point_{false};
    /** @brief The latest instant of either. */
    std::optional<std::chrono::system_clock::time_point> progress_at_;
  };

  /** @brief The empty state under the bar model. */
  struct NoBookState {};

  /** @brief How a book execution was made, for the report's counts. */
  enum class FillKind {
    TAKER,
    QUEUE,
    THROUGH,
  };

  /** @brief One execution a batch plans. */
  struct PlannedLeg {
    OrderRef<Tag> ref_;
    Decimal64 quantity_;
    Decimal64 price_;
    FillKind kind_{FillKind::TAKER};
  };

  /**
   * @brief Caches a bar in its series, or as its newest bar time, through the slot.
   *
   * The caller moves the context's time afterwards.
   */
  typename InstrumentSlot::ByInterval& record_bar(const strategy::BarEvent& event, InstrumentSlot& slot) {
    auto& by_interval = slot.interval(event.interval_);
    using Access = runner::context_detail::PortfolioAccess;
    forget_pointers_if_replaced();
    if constexpr (Runner::records_bar_history) {
      if (by_interval.series_ == nullptr) {
        by_interval.series_ = &Access::series_for(runner_.context(), event);
      }
      by_interval.series_->push(event.bar_);
    } else {
      if (by_interval.bar_time_ == nullptr) {
        by_interval.bar_time_ = &Access::bar_time_for(runner_.context(), event);
      }
      Access::advance_bar_time(*by_interval.bar_time_, event);
    }
    return by_interval;
  }

  /** @brief Caches a bar for `on_bars` and holds it with the rest of its period. */
  void collect_for_slice(const strategy::BarEvent& event, InstrumentSlot& slot) {
    auto& by_interval = record_bar(event, slot);
    runner_.context().set_now(event.period_end_);
    pending_.add_checked(event);
    by_interval.pending_ = event.period_end_;
  }

  /** @brief Records that a book or a seed was fed, so bars take their top from the books. */
  void books_fed() {
    if (!books_fed_) {
      books_fed_ = true;
      runner_.expect_books();
    }
  }

  /** @brief Whether an event at `at` is history (`ReplayConfig::trade_from_`); refuses one once history has ended. */
  bool is_history(std::chrono::system_clock::time_point at) const {
    if (!config_.trade_from_ || !(at < *config_.trade_from_)) {
      return false;
    }
    if (history_over_) {
      throw std::invalid_argument("an event before trade_from_ after history ended: feed history first");
    }
    return true;
  }

  /**
   * @brief Refuses a bar earlier than the pending period or of a delivered one, or an instrument's second in a period.
   *
   * Throws before anything changes.
   */
  void check_slice_order(const strategy::BarEvent& event, InstrumentSlot& slot) {
    if (delivered_through_ && !(*delivered_through_ < event.period_end_)) {
      throw std::invalid_argument(
        "a bar for a period already delivered to on_bars: feed every bar of a period before anything "
        "later (a bar of the next period, a quote at or after it, or finish)"
      );
    }
    if (pending_.empty()) {
      return;
    }
    if (event.period_end_ < pending_.period_end()) {
      throw std::invalid_argument(
        "a bar earlier than bars already fed: with on_bars, feed bars in period-end order across "
        "instruments"
      );
    }
    if (event.period_end_ == pending_.period_end() && slot.interval(event.interval_).pending_ == event.period_end_) {
      throw std::invalid_argument(
        "a second bar of one instrument and interval for the same period end: on_bars receives one bar "
        "per instrument"
      );
    }
  }

  /** @brief Delivers the pending period to `on_bars`, one slice per interval in the order each was first fed. */
  void deliver_pending() {
    const auto end = pending_.period_end();
    auto slices = pending_.take();
    delivered_through_ = end;
    const bool history = config_.trade_from_ && end < *config_.trade_from_;
    for (const auto& slice : slices) {
      if (result_.halted_) {
        return;
      }
      if (history) {
        install_portfolio();
        runner_.feed_warmup(slice);
        continue;
      }
      bool exact = false;
      for (const auto& bar : slice.bars_) {
        exact = exact || period_end_is_exact(bar);
      }
      runner_.executor().deciding_at(end, exact);
      install_portfolio();
      drain_reports(runner_.feed(slice));
      publish_order_updates();
    }
  }

  /** @brief Withdraws every order still queued after a halt, counting them in `aborted_`. */
  void abort_queue() {
    pending_.clear();
    std::vector<OrderRef<Tag>> remaining;
    remaining.reserve(runner_.executor().queued().size());
    for (const auto& entry : runner_.executor().queued()) {
      remaining.push_back(entry.ref_);
    }
    for (const auto& ref : remaining) {
      runner_.executor().withdraw(ref);
    }
    result_.aborted_ = remaining.size();
  }

  /**
   * @brief Whether `event`'s period end is the decision instant; a calendar interval's derived end is only a bound.
   *
   * An open-stamped bar cut short by the close ends late (KRX's 15:00 hourly bar at 16:00), which only defers a fill.
   */
  static bool period_end_is_exact(const strategy::BarEvent& event) noexcept {
    return event.stamp_ == BarStamp::CLOSE || bar_interval_length(event.interval_).has_value();
  }

  /**
   * @brief Returns when `event`'s period began, or nothing where the event does not say.
   *
   * A close-stamped daily bar stamped at the next local midnight, not at its close, gets a start a day late.
   * Never infer a start from the previous bar: bars of one instrument can overlap.
   */
  std::optional<std::chrono::system_clock::time_point> period_start_of(const strategy::BarEvent& event) const {
    return strategy::bar_period_start(event, clock_.session());
  }

  /**
   * @brief Calls `on_start` once, before the first event, with the opening portfolio, and publishes what it placed.
   *
   * It sees no last price, no time and the phase `UNKNOWN`, in which the default limits refuse an opening order.
   */
  void start_strategy() {
    if (runner_.started()) {
      return;
    }
    install_portfolio();
    drain_reports(runner_.start());
    publish_order_updates();
  }

  /**
   * @brief Whether `entry` may fill against `event`, whose period must not have begun before the order was decided.
   *
   * An undated order may. Where the instants cannot settle it, the fill is allowed and counted in
   * `ReplayResult::unchecked_fill_causality_`.
   */
  bool may_fill(const QueuedOrder<Tag>& entry, const strategy::BarEvent& event) {
    if (!entry.decided_at_) {
      return true;
    }
    if (const auto start = period_start_of(event)) {
      if (!(*start < *entry.decided_at_)) {
        // A nominal decision instant is an upper bound, so this proves it for those too.
        return true;
      }
      if (entry.decision_is_exact_) {
        return false;
      }
      // The decision instant is only an upper bound, so the order may still precede the period.
      ++result_.unchecked_fill_causality_;
      return true;
    }
    ++result_.unchecked_fill_causality_;
    return true;
  }

  /**
   * @brief Fills orders resting from an earlier bar against `event`, and tells a strategy that declares `on_fill`.
   *
   * A callback may place or withdraw orders, so each order is looked up again by its reference.
   */
  void settle_queued_against(const strategy::BarEvent& event, InstrumentSlot& slot) {
    if constexpr (fills_books) {
      // Bars fill nothing under a book model; `feed` publishes what this changed.
      static_cast<void>(slot);
      assign_and_expire(event.period_end_, false);
    } else {
      // Only the publication has work left: it releases deferred targets.
      if (runner_.executor().queued().empty()) {
        publish_order_updates();
        return;
      }
      const auto bar_date = clock_.session().local_date(event.bar_.timestamp_);
      // An order of an earlier date goes before this bar can fill it, even if that session had no closing bar.
      expire_day_orders(event, bar_date, false);
      std::vector<std::uint64_t> eligible;
      // An order accepted during this bar waits for the next one.
      runner_.executor().each_serial_in(event.instrument_, [&](std::uint64_t serial, const QueuedOrder<Tag>& entry) {
        if (entry.accepted_on_ >= runner_.executor().bar()) {
          return;
        }
        // Nor one decided after this bar's period began, as at a quote: the open is from before the decision.
        if (!may_fill(entry, event)) {
          return;
        }
        eligible.push_back(serial);
      });
      // A DAY order trades in the session of the first bar it is eligible against.
      for (const auto serial : eligible) {
        const auto* entry = runner_.executor().queued_at(serial);
        if (!entry->session_ && time_in_force_expires_at_close(entry->order_.time_in_force_)) {
          runner_.executor().assign_serial_session(serial, bar_date);
        }
      }

      for (const auto serial : eligible) {
        const auto* entry = runner_.executor().queued_at(serial);
        if (entry == nullptr) {
          // Withdrawn by a callback earlier in this loop. Nothing to fill.
          continue;
        }
        const auto order = entry->order_;
        const auto order_id = entry->ref_.primary_;
        const auto* reference = runner_.context().find_instrument(order.instrument_);
        const auto& rule = reference != nullptr ? reference->price_rule_ : unknown_rule_;
        const auto currency = reference != nullptr ? reference->currency_ : config_.currency_;
        // An open-stamped bar states its start's day; the day of its period end is nominal.
        const auto open_date = event.stamp_ == BarStamp::OPEN ? std::optional<Date>(bar_date) : std::nullopt;
        auto decision = fills_.decide(
          order, event, rule, clock_.session().local_date(event.period_end_), currency, open_date, entry->released_,
          entry->decision_price_, entry->decision_price_at_, entry->decided_at_
        );
        if (decision.released_) {
          // Before the order can be withdrawn: a released stop that rests is a limit from the next bar on.
          runner_.executor().release_serial(serial);
          ++result_.stop_releases_;
        }
        if (decision.costing_error_) {
          // Before the branch below, which would leave a resting DAY limit queued.
          runner_.executor().withdraw_serial(serial);
          result_.halted_ = std::move(*decision.costing_error_);
          // No other order fills behind a cost the model could not compute.
          abort_queue();
          return;
        }
        if (!decision.execution_) {
          if (!decision.still_working_) {
            runner_.executor().withdraw_serial(serial);
          }
          continue;
        }
        // Before the ledger moves, so that no view shows a filled order as working.
        runner_.executor().withdraw_serial(serial);
        // Not from `entry`: the withdrawal above can move another order into its slot.
        decision.execution_->fill_.order_id_ = order_id;
        if (!ledger_.apply(*decision.execution_, currency)) {
          // The fill happened in the model and not in the books, so the replay halts.
          BrokerError error;
          error.category_ = ErrorCategory::INVALID_ARGUMENT;
          error.reached_broker_ = false;
          error.broker_code_ = "execution_not_representable";
          error.message_ =
            "an execution's cash arithmetic does not fit an exact decimal, so the "
            "ledger could not record a fill the model produced";
          result_.halted_ = std::move(error);
          abort_queue();
          return;
        }
        // Before anything below can throw, or a caught exception could leave a held lot that is never marked.
        if (!slot.lot_) {
          slot.lot_ = ledger_.lot_of(order.instrument_);
        }
        note_overdraft(*decision.execution_);
        if (decision.intrabar_release_fill_) {
          ++result_.stop_fills_intrabar_;
        }
        if (decision.bounded_) {
          ++result_.limit_fills_bounded_;
        }
        if (decision.priced_by_rule_) {
          ++result_.market_fills_by_rule_;
        }
        // Nothing below adds to `executions_` before `on_fill` returns, so the reference stays valid.
        result_.executions_.push_back(std::move(*decision.execution_));
        // Booked before `on_fill` can place against it.
        if (runner::runner_detail::ReplayAccess::has_run(runner_) && !book_run(result_.executions_.back())) {
          BrokerError error;
          error.category_ = ErrorCategory::INVALID_ARGUMENT;
          error.reached_broker_ = false;
          error.broker_code_ = "execution_not_representable";
          error.message_ = "the run budget's ledger could not book an execution the model produced";
          result_.halted_ = std::move(error);
          abort_queue();
          return;
        }
        if constexpr (strategy::strategy_detail::declares_on_fill<Strategy>) {
          const auto& recorded = result_.executions_.back();
          install_portfolio();
          drain_reports(runner_.feed(recorded.fill_));
        }
      }
      expire_day_orders(event, bar_date, true);
      // Also reports what an `on_fill` handler placed or cancelled.
      publish_order_updates();
    }
  }

  /** @brief Books an execution in the runner's run, with its commission, institution fee and tax as the fee. */
  bool book_run(const Execution& execution) {
    const auto& fill = execution.fill_;
    const auto amount = decimal_multiply(fill.quantity_, fill.price_);
    auto fee = decimal_add(execution.commission_, execution.tax_);
    if (fee && execution.institution_fee_) {
      fee = decimal_add(*fee, *execution.institution_fee_);
    }
    if (!amount || !fee) {
      return false;
    }
    return runner::runner_detail::ReplayAccess::book(
      runner_, fill.instrument_, fill.side_, fill.quantity_, Money{*amount, execution.currency_}, *fee
    );
  }

  /** @brief Keeps the lowest cash an execution left in the replay's currency, when it is below zero. */
  void note_overdraft(const Execution& execution) {
    if (!(execution.currency_ == result_.currency_)) {
      return;
    }
    const auto cash = ledger_.cash_in(execution.currency_);
    if (!cash || !decimal_less(*cash, Decimal64::parse("0"))) {
      return;
    }
    if (!result_.lowest_cash_ || decimal_less(*cash, result_.lowest_cash_->amount_)) {
      result_.lowest_cash_ = Money{*cash, execution.currency_};
      result_.lowest_cash_at_ = execution.fill_.at_;
    }
  }

  /**
   * @brief Withdraws `event`'s instrument's DAY orders whose session has ended, counting them.
   *
   * Before the bar's fills, those of an earlier date; after them, those of `bar_date` too if the bar ends the session.
   */
  void expire_day_orders(const strategy::BarEvent& event, const Date& bar_date, bool after_fills) {
    if (after_fills) {
      // No fixed duration is what a day or longer has (`interval_duration`); an intraday interval has one.
      const bool daily_or_longer = !interval_duration(event.interval_);
      const auto closes =
        clock_.session().opens_at(event.bar_.timestamp_) - clock_.session().open_ + clock_.session().close_;
      if (!daily_or_longer && event.period_end_ < closes) {
        return;
      }
    }
    std::vector<OrderRef<Tag>> expired;
    runner_.executor().for_each_queued_in(event.instrument_, [&](const QueuedOrder<Tag>& entry) {
      if (!entry.session_ || !time_in_force_expires_at_close(entry.order_.time_in_force_)) {
        return;
      }
      if (*entry.session_ < bar_date || (after_fills && *entry.session_ == bar_date)) {
        expired.push_back(entry.ref_);
      }
    });
    for (const auto& ref : expired) {
      runner_.executor().withdraw(ref);
      ++result_.expired_day_orders_;
    }
  }

  /** @brief Counts this bar's overdrawn and unvalued state, and records its point or keeps its period's for later. */
  void count_bar(const strategy::BarEvent& event) {
    if constexpr (fills_books) {
      // A successful mark, which a book model's halted curve ends at.
      book_.progress_after_point_ = true;
      if (!book_.progress_at_ || *book_.progress_at_ < event.period_end_) {
        book_.progress_at_ = event.period_end_;
      }
    }
    if (const auto cash = ledger_.cash_in(config_.currency_); cash && cash->coefficient() < 0) {
      ++result_.overdrawn_bars_;
      if (!result_.first_overdrawn_) {
        result_.first_overdrawn_ = event.period_end_;
      }
    }
    const auto equity = ledger_.equity();
#if defined(ATL_REPLAY_CHECK_EQUITY)
    ATL_REPLAY_CHECK_EQUITY(equity, ledger_.equity_in(config_.currency_));
#endif
    if (!equity) {
      // The total does not fit an exact decimal: the point is omitted and counted.
      ++result_.unvalued_bars_;
      if (!result_.first_unvalued_) {
        result_.first_unvalued_ = event.period_end_;
      }
      equity_gap_ = true;
    }
    switch (config_.equity_curve_) {
      case EquityCurve::PER_BAR:
        if (equity) {
          record_point(event.period_end_, *equity);
        }
        break;
      case EquityCurve::PER_PERIOD:
        period_point_ = event.period_end_;
        break;
      case EquityCurve::NONE:
        break;
    }
  }

  /** @brief Records the point of the period ending `at`, at the equity now. */
  void record_point(std::chrono::system_clock::time_point at) {
    period_point_.reset();
    if (const auto equity = ledger_.equity()) {
      record_point(at, *equity);
    } else {
      equity_gap_ = true;
    }
  }

  /** @brief Records a point, and the return since the previous point. */
  void record_point(std::chrono::system_clock::time_point at, const Decimal64& equity) {
    if constexpr (fills_books) {
      book_.fill_after_point_ = false;
      book_.progress_after_point_ = false;
    }
    EquityPoint point;
    point.at_ = at;
    point.equity_ = equity;
    point.period_return_ = math::missing();
    // No return across an omitted point: it would span two or more periods.
    const bool after_gap = equity_gap_;
    equity_gap_ = false;
    if (!result_.equity_.empty() && !after_gap) {
      const auto& previous = result_.equity_.back().equity_;
      // Only from positive equity: from a negative one the ratio's sign is reversed.
      if (previous.coefficient() > 0) {
        const auto moved = decimal_subtract(equity, previous);
        if (moved) {
          const auto ratio = decimal_divide(*moved, previous, 8);
          if (ratio) {
            point.period_return_ = analytics::to_scalar(*ratio);
          }
        }
      }
    }
    result_.equity_.push_back(point);
  }

  /**
   * @brief Reports every queued order whose state changed since the last call, then settles deferred targets.
   *
   * Called where a batch of queue changes ends, not from `install_portfolio`, which on a bar last runs before `on_bar`.
   * An order a handler places here is reported at the next call, if there is one.
   */
  void publish_order_updates() {
    if (result_.halted_) {
      return;
    }
    if constexpr (!strategy::strategy_detail::declares_on_order_update<Strategy>) {
      // No handler to tell, but the passes before this point may have deferred targets.
      settle_deferred();
      return;
    } else {
      publish_to_handler();
    }
  }

  /** @brief The part of `publish_order_updates` a strategy declaring `on_order_update` needs. */
  void publish_to_handler() {
    if (runner_.executor().queued().empty() && updates_.tracked_orders() == 0) {
      settle_deferred();
      return;
    }
    std::vector<WorkingOrder<Tag>> rows;
    rows.reserve(runner_.executor().queued().size());
    for (const auto& entry : runner_.executor().queued()) {
      rows.push_back(working_row(entry));
    }
    for (const auto& update : updates_.changed(rows)) {
      // A handler answering an earlier update of the batch may have cancelled or replaced this order.
      const auto* still_queued = find_queued(update);
      if (still_queued == nullptr) {
        continue;
      }
      install_portfolio();
      drain_reports(runner_.feed(update));
      if (result_.halted_) {
        return;
      }
    }
    // Once, after the whole batch: a later update's instruction must come before a fallback is released.
    settle_deferred();
  }

  /** @brief Returns the queued order `update` describes, or null if it was withdrawn or its state changed since. */
  const QueuedOrder<Tag>* find_queued(const OrderSnapshot& update) const {
    for (const auto& entry : runner_.executor().queued()) {
      if (entry.ref_.primary_ != update.order_id_) {
        continue;
      }
      const auto row = working_row(entry);
      if (runner::order_update_detail::same_observable_state(row.order_, update)) {
        return &entry;
      }
    }
    return nullptr;
  }

  /**
   * @brief Drops every slot's pointers into the context if it was replaced since they were taken.
   *
   * Called right before they are used, since any handler can replace the context.
   */
  void forget_pointers_if_replaced() noexcept {
    const auto revision = runner::context_detail::PortfolioAccess::replacements(runner_.context());
    if (revision == slots_context_) {
      return;
    }
    for (auto& entry : slots_) {
      entry.second.price_ = nullptr;
      for (auto& by_interval : entry.second.intervals_) {
        by_interval.series_ = nullptr;
        by_interval.bar_time_ = nullptr;
      }
    }
    slots_context_ = revision;
  }

  InstrumentSlot& slot_for(const InstrumentId& instrument) {
    auto found = slots_.find(instrument);
    if (found == slots_.end()) {
      found = slots_.emplace(instrument, InstrumentSlot{}).first;
    }
    return found->second;
  }

  /** @brief Sets the bar's close as its instrument's last price. */
  void set_price(InstrumentSlot& slot, const strategy::BarEvent& event) {
    forget_pointers_if_replaced();
    slot.priced_at_ = event.period_end_;
    if (slot.price_ != nullptr) {
      *slot.price_ = event.bar_.close_;
    } else {
      slot.price_ =
        &runner::context_detail::PortfolioAccess::set_price(runner_.context(), event.instrument_, event.bar_.close_);
    }
  }

  /**
   * @brief Installs the portfolio a strategy and its guards decide on.
   *
   * It replaces what `Runner::persist_reservation` wrote, so it must carry the working orders and open buys' cash.
   */
  void install_portfolio() {
    // Cleared when the total does not fit, so that a weight is refused rather than sized against an old value.
    if (const auto equity = ledger_.equity()) {
      runner_.set_portfolio_value(Money{*equity, config_.currency_});
    } else {
      runner_.clear_portfolio_value();
    }
    using Access = runner::context_detail::PortfolioAccess;
    auto& context = runner_.context();
    const auto& queued = runner_.executor().queued();
    // Built whole once, then updated in place to equal a fresh snapshot with a row per queued order.
    // The counts are taken last, so that the next install finishes what one that threw left undone.
    if (!installed_ || Access::replacements(context) != replacements_seen_) {
      auto portfolio = ledger_.snapshot<Tag>(clock_.now());
      portfolio.working_.reserve(queued.size());
      for (const auto& entry : queued) {
        portfolio.working_.push_back(working_row(entry));
        commit_open_buy(portfolio, entry);
      }
      context.set_portfolio(std::move(portfolio));
      ledger_.clear_changed();
    } else {
      // The runner's count is checked too, for a reservation written without a new order.
      const bool rows_stale = runner_.executor().changes() != queue_seen_ ||
        Access::runner_edits(context) != edits_seen_ || Access::reference_changes(context) != references_seen_;
      auto& portfolio = Access::for_replay_sync(context);
      ledger_.update(portfolio, clock_.now());
      if (rows_stale && Access::reference_changes(context) != references_seen_) {
        portfolio.working_.clear();
        for (const auto& entry : queued) {
          portfolio.working_.push_back(working_row(entry));
        }
      } else if (rows_stale) {
        refresh_rows(portfolio.working_, queued);
      }
      // `update` set the buying power back to the cash, so every open buy is taken out again.
      if (config_.limits_.enforce_buying_power_) {
        for (const auto& entry : queued) {
          commit_open_buy(portfolio, entry);
        }
      }
    }
    installed_ = true;
    replacements_seen_ = Access::replacements(context);
    edits_seen_ = Access::runner_edits(context);
    references_seen_ = Access::reference_changes(context);
    queue_seen_ = runner_.executor().changes();
#if defined(ATL_REPLAY_CHECK_PORTFOLIO)
    // For a test build, which defines the macro as its comparison.
    {
      auto fresh = ledger_.snapshot<Tag>(clock_.now());
      for (const auto& entry : queued) {
        fresh.working_.push_back(working_row(entry));
        commit_open_buy(fresh, entry);
      }
      ATL_REPLAY_CHECK_PORTFOLIO(context.portfolio(), fresh, ledger_.equity(), ledger_.equity_in(config_.currency_));
    }
#endif
  }

  /**
   * @brief Brings the working rows up to date with the queue in place, dropping a runner's reservations.
   *
   * The replay's rows lead the list in queue order; the reservations (`reserved_`) follow them.
   */
  template <typename Queue>
  void refresh_rows(std::vector<WorkingOrder<Tag>>& rows, const Queue& queued) const {
    std::size_t built = 0;
    while (built < rows.size() && !rows[built].reserved_) {
      ++built;
    }
    std::size_t kept = 0;
    std::size_t next = 0;
    auto entry = queued.begin();
    for (; entry != queued.end(); ++entry) {
      while (next < built && !(rows[next].ref_ == entry->ref_)) {
        ++next;
      }
      if (next == built) {
        break; // this order has no row, so neither has any later one
      }
      bool rebuilt = false;
      if constexpr (fills_books) {
        if (!book_detail::same_price(rows[next].order_.execution_.filled_quantity_, entry->filled_)) {
          rows[kept] = working_row(*entry); // filled in part since: rebuilt, so the row shows the remainder
          rebuilt = true;
        }
      }
      if (!rebuilt && kept != next) {
        rows[kept] = std::move(rows[next]);
      }
      ++kept;
      ++next;
    }
    rows.erase(rows.begin() + static_cast<std::ptrdiff_t>(kept), rows.end());
    for (; entry != queued.end(); ++entry) {
      rows.push_back(working_row(*entry));
    }
  }

  /**
   * @brief Returns the working-order row for an outstanding order.
   *
   * `reserved_` stays false, so `strategy::SellableConventionProbe` reads the row as a broker's.
   */
  WorkingOrder<Tag> working_row(const QueuedOrder<Tag>& entry) const {
    WorkingOrder<Tag> row;
    row.ref_ = entry.ref_;
    // The replay is the order's broker, so its reference is the order number.
    row.order_.order_id_ = entry.ref_.primary_;
    row.order_.instrument_ = entry.order_.instrument_;
    row.order_.side_ = entry.order_.side_;
    row.order_.type_ = entry.order_.type_;
    row.order_.time_in_force_ = entry.order_.time_in_force_;
    row.order_.session_ = entry.order_.session_;
    row.order_.venue_ = entry.order_.venue_;
    row.order_.price_ = entry.order_.price_;
    // Released or not: a broker's listing does not say which.
    row.order_.trigger_price_ = entry.order_.trigger_price_;
    row.order_.quantity_ = entry.order_.quantity_;
    row.order_.currency_ = currency_for(entry.order_.instrument_);
    // The bar model fills an order whole or not at all; a book model can leave a remainder.
    if constexpr (fills_books) {
      const auto remainder = remaining_of(entry);
      if (entry.filled_.coefficient() != 0 && remainder) {
        row.order_.status_ = OrderStatus::PARTIAL_FILLED;
        row.order_.execution_.filled_quantity_ = entry.filled_;
        row.amendable_quantity_ = *remainder;
        return row;
      }
    }
    row.order_.status_ = OrderStatus::PENDING;
    row.order_.execution_.filled_quantity_ = Decimal64::parse("0");
    row.amendable_quantity_ = entry.order_.quantity_;
    return row;
  }

  /**
   * @brief Takes an outstanding buy's cost out of the buying power, only under `enforce_buying_power_`.
   *
   * An estimate at the order's price, else the last price, without costs; an order with neither is left out.
   */
  void commit_open_buy(strategy::Portfolio<Tag>& portfolio, const QueuedOrder<Tag>& entry) const {
    if (!config_.limits_.enforce_buying_power_ || entry.order_.side_ != OrderSide::BUY) {
      return;
    }
    const auto price =
      entry.order_.price_ ? entry.order_.price_ : runner_.context().last_price(entry.order_.instrument_);
    if (!price) {
      return;
    }
    std::optional<Decimal64> spent;
    if constexpr (fills_books) {
      const auto remainder = remaining_of(entry);
      spent = remainder ? decimal_multiply(*remainder, *price) : std::nullopt;
    } else {
      spent = decimal_multiply(entry.order_.quantity_, *price);
    }
    if (!spent) {
      return;
    }
    const auto currency = currency_for(entry.order_.instrument_);
    for (auto& reading : portfolio.buying_power_) {
      if (!(reading.cash_.currency_ == currency)) {
        continue;
      }
      if (const auto left = decimal_subtract(reading.cash_.amount_, *spent)) {
        reading.cash_.amount_ = *left;
      }
      return;
    }
  }

  /**
   * @brief The currency `instrument` trades in, or the replay's without reference data.
   *
   * Use the reference at once (`Context::find_instrument`).
   */
  const Currency& currency_for(const InstrumentId& instrument) const {
    const auto* reference = runner_.context().find_instrument(instrument);
    return reference != nullptr ? reference->currency_ : config_.currency_;
  }

  /** @brief Collects what a runner pass reported, and stamps the orders it placed. */
  template <typename Report>
  void drain_reports(const Report& report) {
    // Every pass that can place an order ends here, so each new one is stamped as it was decided.
    if constexpr (fills_books) {
      runner_.executor().stamp_arrivals(fills_.latency());
    } else if (fills_.has_market_price_rule()) {
      runner_.executor().stamp_decision_prices([this](const InstrumentId& id) {
        return std::make_pair(runner_.context().last_price(id), slot_for(id).priced_at_);
      });
    }
    collect(report);
  }

  /** @brief Adds a pass's refusals to the result. */
  template <typename Report>
  void collect(const Report& report) {
    for (const auto& rejection : report.rejected_) {
      result_.rejected_.push_back(rejection);
    }
    for (const auto& refusal : report.refused_) {
      result_.refused_.push_back(refusal);
    }
  }

  /**
   * @brief Settles targets the runner deferred behind a stop, against the portfolio as it now stands.
   *
   * Call it only once the strategy has answered every update of a batch.
   */
  void settle_deferred() {
    if (!runner::runner_detail::ReplayAccess::has_deferred(runner_)) {
      return;
    }
    install_portfolio();
    collect(runner_.retry_deferred_on_one_snapshot());
  }

  /** @brief What is left of an order to fill, or nothing if the arithmetic does not fit. */
  static std::optional<Decimal64> remaining_of(const QueuedOrder<Tag>& entry) {
    if (entry.filled_.coefficient() == 0) {
      return entry.order_.quantity_;
    }
    return decimal_subtract(entry.order_.quantity_, entry.filled_);
  }

  /** @brief The later of the last book's and the last trade's instants. */
  std::optional<std::chrono::system_clock::time_point> latest_book_or_trade() const {
    if constexpr (fills_books) {
      if (book_.latest_trade_at_ && (!latest_book_at_ || *latest_book_at_ < *book_.latest_trade_at_)) {
        return book_.latest_trade_at_;
      }
    }
    return latest_book_at_;
  }

  /**
   * @brief Refuses every event after a fill notification threw: the strategy was not told of a fill the ledger holds.
   */
  void throw_if_latched() const {
    if constexpr (fills_books) {
      if (book_.latched_) {
        throw std::logic_error(
          "a fill notification threw after its fill was booked, so the replay cannot continue: the strategy was not "
          "told of a fill the books hold"
        );
      }
    }
  }

  /** @brief The answer the phase at `at` follows: its date's resolved one under a book model, else `trading_day`. */
  std::optional<bool> phase_answer(std::chrono::system_clock::time_point at, std::optional<bool> trading_day) {
    if constexpr (fills_books) {
      static_cast<void>(trading_day);
      return resolved_answer(clock_.session().local_date(at), false);
    } else {
      static_cast<void>(at);
      return trading_day;
    }
  }

  /**
   * @brief A date's answer: the one kept for it, else the calendar's where it covers the date, else none.
   *
   * With `keep`, a calendar answer is kept, so a later event contradicting it is refused.
   */
  template <bool Books = fills_books, std::enable_if_t<Books, int> = 0>
  std::optional<bool> resolved_answer(const Date& date, bool keep) {
    const auto found = book_.answers_.find(date);
    if (found != book_.answers_.end()) {
      return found->second;
    }
    const auto answer = config_.calendar_.is_trading_day(date);
    if (answer && keep) {
      book_.answers_.emplace(date, *answer);
    }
    return answer;
  }

  /** @brief Under a book model, refuses a traded event before the latest one or contradicting its date's answer. */
  void check_traded(std::chrono::system_clock::time_point at, std::optional<bool> trading_day) const {
    if constexpr (fills_books) {
      if (book_.session_clock_ && at < *book_.session_clock_) {
        throw std::invalid_argument(
          "a traded event earlier than one already fed: under a book fill model, feed bars, quotes, records, books and "
          "trades in time order"
        );
      }
      if (trading_day) {
        const auto found = book_.answers_.find(clock_.session().local_date(at));
        if (found != book_.answers_.end() && found->second != *trading_day) {
          throw std::invalid_argument(
            "a trading_day contradicting the answer already given for that date, or relied on from the calendar"
          );
        }
      }
    } else {
      static_cast<void>(at);
      static_cast<void>(trading_day);
    }
  }

  /**
   * @brief Under a book model, records a checked traded event: its answer, the session clock and new orders' arrivals.
   */
  void note_traded(std::chrono::system_clock::time_point at, std::optional<bool> trading_day) {
    if constexpr (fills_books) {
      if (trading_day) {
        book_.answers_.emplace(clock_.session().local_date(at), *trading_day);
      }
      if (!book_.session_clock_ || *book_.session_clock_ < at) {
        book_.session_clock_ = at;
      }
      if (!book_.anchored_) {
        runner_.executor().anchor_arrivals(book_detail::arrival_after(at, fills_.latency()));
        book_.anchored_ = true;
      }
      runner_.executor().stamp_arrivals(fills_.latency());
    } else {
      static_cast<void>(at);
      static_cast<void>(trading_day);
    }
  }

  /** @brief Refuses a book or trade on a tape the route cannot use, or on another tape than its key's first. */
  template <bool Books = fills_books, std::enable_if_t<Books, int> = 0>
  void check_tape(const InstrumentId& key, Venue tape) const {
    if (book_detail::tape_cell(fills_.route(), tape) == book_detail::TapeCell::REFUSED) {
      throw std::invalid_argument(
        "a book or trade on a tape the route cannot use: a venue route takes only its venue's tape, and no route takes "
        "an unspecified one"
      );
    }
    const auto found = book_.keys_.find(key);
    if (found != book_.keys_.end() && found->second.tape_ && *found->second.tape_ != tape) {
      throw std::invalid_argument("a book or trade on another tape than its key's first: one tape per key");
    }
  }

  /** @brief Moves the clock, the decision instant and the phase to the book or trade being fed, at most once. */
  template <bool Books = fills_books, std::enable_if_t<Books, int> = 0>
  void move_clock_once() {
    if (!book_.moving_to_ || book_.moved_) {
      return;
    }
    book_.moved_ = true;
    const auto at = *book_.moving_to_;
    runner_.executor().deciding_at(at);
    runner_.context().set_now(at);
    const bool changed = clock_.advance_to(at, phase_answer(at, std::nullopt));
    runner_.context().set_phase(clock_.phase());
    if (changed) {
      install_portfolio();
      drain_reports(runner_.feed(clock_.phase()));
    }
  }

  /**
   * @brief Gives every arrived order its first trading date as its session, and withdraws those of ended sessions.
   *
   * An order with an unanswered date on the way is withdrawn. With `move_clock`, a change then moves the clock.
   */
  template <bool Books = fills_books, std::enable_if_t<Books, int> = 0>
  void assign_and_expire(std::chrono::system_clock::time_point at, bool move_clock) {
    auto& executor = runner_.executor();
    if (executor.queued().empty()) {
      return;
    }
    const auto& session = clock_.session();
    const auto today = session.local_date(at);
    std::vector<std::pair<OrderRef<Tag>, std::optional<Date>>> assigned;
    for (const auto& entry : executor.queued()) {
      if (entry.session_ || !entry.arrives_at_ || at < *entry.arrives_at_) {
        continue;
      }
      // From the arrival's own date when it is before that date's close, else the next date.
      const auto arrival = *entry.arrives_at_;
      auto day = arrival < session.closes_at(arrival) ? arrival : session.opens_at(arrival) + std::chrono::hours(24);
      for (;;) {
        const auto date = session.local_date(day);
        if (today < date) {
          break; // no trading date yet: it waits
        }
        const auto answer = resolved_answer(date, true);
        if (!answer) {
          assigned.emplace_back(entry.ref_, std::nullopt);
          break;
        }
        if (*answer) {
          assigned.emplace_back(entry.ref_, date);
          break;
        }
        day = session.opens_at(day) + std::chrono::hours(24);
      }
    }
    bool changed = false;
    for (const auto& [ref, date] : assigned) {
      if (executor.find(ref) == nullptr) {
        continue;
      }
      changed = true;
      if (date) {
        executor.assign_session(ref, *date);
      } else {
        // A date answered by nothing: a traded day without a capture and a holiday need opposite answers.
        executor.withdraw(ref);
      }
    }
    std::vector<std::pair<OrderRef<Tag>, bool>> expired;
    const auto closes = session.closes_at(at);
    for (const auto& entry : executor.queued()) {
      if (entry.session_ && (*entry.session_ < today || (*entry.session_ == today && !(at < closes)))) {
        expired.emplace_back(entry.ref_, time_in_force_expires_at_close(entry.order_.time_in_force_));
      }
    }
    for (const auto& [ref, day_order] : expired) {
      changed = true;
      if (executor.withdraw(ref) && day_order) {
        ++result_.expired_day_orders_;
      }
    }
    // Then the clock, so `on_phase` sees the event's sessions and expiries applied.
    if (move_clock && changed) {
      move_clock_once();
    }
  }

  /**
   * @brief Feeds a book under a book model: sessions, the key's book, its arrived orders, then the store or `on_depth`.
   */
  template <bool Books = fills_books, std::enable_if_t<Books, int> = 0>
  void book_steps(const strategy::DepthEvent& event, std::optional<bool> trading_day, bool continuous) {
    const auto at = event.book_.received_at_;
    note_traded(at, trading_day);
    auto& key = book_.keys_[event.instrument_];
    if (!key.tape_) {
      key.tape_ = event.book_.instrument_.venue_;
    }
    book_.moving_to_ = at;
    book_.moved_ = false;
    const auto changes = runner_.executor().changes();
    assign_and_expire(at, true);
    const auto& book = event.book_;
    // Not kept here: an order the book can match or rest belongs to today's session, whose answer its assignment kept.
    const auto phase = clock_.session().phase(at, resolved_answer(clock_.session().local_date(at), false));
    if (!book_detail::book_matchable(book, continuous, phase)) {
      ++result_.unmatchable_books_;
      drop_book(key);
    } else {
      key.book_ = book;
      key.taken_bids_.clear();
      key.taken_asks_.clear();
      cap_queues(key);
      match_arrivals(key, event.instrument_, at);
      if (result_.halted_) {
        book_.moving_to_.reset();
        book_.latched_ = false;
        return;
      }
    }
    if constexpr (!strategy::strategy_detail::declares_on_depth<Strategy>) {
      static_cast<void>(runner_.feed(event));
      book_.moving_to_.reset();
      if (runner_.executor().changes() != changes) {
        publish_order_updates();
      }
    } else {
      move_clock_once();
      book_.moving_to_.reset();
      install_portfolio();
      drain_reports(runner_.feed(event));
      publish_order_updates();
    }
    book_.latched_ = false;
  }

  /** @brief Records a gap on a key: nothing matches until the next matchable book, and its queues are kept. */
  static void drop_book(KeyBook& key) noexcept {
    key.book_.reset();
    key.taken_bids_.clear();
    key.taken_asks_.clear();
  }

  /** @brief Drops the references of orders no longer queued from a level. */
  template <bool Books = fills_books, std::enable_if_t<Books, int> = 0>
  void prune(LevelQueue& level) const {
    const auto& executor = runner_.executor();
    level.orders_.erase(
      std::remove_if(
        level.orders_.begin(), level.orders_.end(),
        [&executor](const OrderRef<Tag>& ref) {
          return executor.find(ref) == nullptr;
        }
      ),
      level.orders_.end()
    );
  }

  /**
   * @brief At a new matchable book, drops emptied levels and caps each other level's size ahead at what the book shows.
   */
  template <bool Books = fills_books, std::enable_if_t<Books, int> = 0>
  void cap_queues(KeyBook& key) const {
    const auto cap = [this](std::vector<LevelQueue>& levels, const std::vector<DepthLevel>& shown) {
      for (auto& level : levels) {
        prune(level);
      }
      levels.erase(
        std::remove_if(
          levels.begin(), levels.end(),
          [](const LevelQueue& level) {
            return level.orders_.empty();
          }
        ),
        levels.end()
      );
      for (auto& level : levels) {
        book_detail::cap_ahead(level.ahead_, shown, level.price_);
      }
    };
    cap(key.buys_, key.book_->bids_);
    cap(key.sells_, key.book_->asks_);
  }

  /**
   * @brief The place of the level an order joins, created if new, with room reserved for its reference.
   *
   * When no order of ours is left there, its size ahead is what `book` shows.
   */
  template <bool Books = fills_books, std::enable_if_t<Books, int> = 0>
  std::size_t level_for(
    std::vector<LevelQueue>& levels, OrderSide side, const Decimal64& price, const DepthSnapshot& book
  ) const {
    std::size_t at = 0;
    while (at < levels.size() && book_detail::better(side, levels[at].price_, price)) {
      ++at;
    }
    if (at == levels.size() || !book_detail::same_price(levels[at].price_, price)) {
      LevelQueue added;
      added.price_ = price;
      levels.insert(levels.begin() + static_cast<std::ptrdiff_t>(at), std::move(added));
    }
    auto& level = levels[at];
    prune(level);
    if (level.orders_.empty()) {
      level.ahead_ = book_detail::ahead_on_join(book, side, price);
    }
    level.orders_.reserve(level.orders_.size() + 1);
    return at;
  }

  /** @brief Withdraws an order at its first matchable book, counted as having met one. */
  template <bool Books = fills_books, std::enable_if_t<Books, int> = 0>
  void withdraw_met(const OrderRef<Tag>& ref) {
    runner_.executor().meet_book(ref);
    ++book_.met_;
    runner_.executor().withdraw(ref);
  }

  /**
   * @brief Matches the orders of the book's session that arrived before `at` and have met no book, in arrival order.
   */
  template <bool Books = fills_books, std::enable_if_t<Books, int> = 0>
  void match_arrivals(KeyBook& key, const InstrumentId& instrument, std::chrono::system_clock::time_point at) {
    auto& executor = runner_.executor();
    const auto today = clock_.session().local_date(at);
    std::vector<std::pair<std::chrono::system_clock::time_point, OrderRef<Tag>>> arrived;
    executor.for_each_queued_in(instrument, [&](const QueuedOrder<Tag>& entry) {
      if (
        !entry.met_book_ && entry.arrives_at_ && *entry.arrives_at_ < at && entry.session_ && *entry.session_ == today
      ) {
        arrived.emplace_back(*entry.arrives_at_, entry.ref_);
      }
    });
    std::stable_sort(arrived.begin(), arrived.end(), [](const auto& lhs, const auto& rhs) {
      return lhs.first < rhs.first;
    });
    for (const auto& candidate : arrived) {
      if (result_.halted_) {
        return;
      }
      // Looked up again: a callback of an earlier order's fill may have withdrawn it.
      move_clock_once();
      const auto* entry = executor.find(candidate.second);
      if (entry == nullptr || entry->met_book_) {
        continue;
      }
      take_first_book(key, instrument, candidate.second, at);
    }
  }

  /**
   * @brief Meets one order with its first matchable book.
   *
   * A marketable one walks the levels, a resting `DAY` limit joins its level's queue, and any other is withdrawn.
   */
  template <bool Books = fills_books, std::enable_if_t<Books, int> = 0>
  void take_first_book(
    KeyBook& key, const InstrumentId& instrument, const OrderRef<Tag>& ref, std::chrono::system_clock::time_point at
  ) {
    auto& executor = runner_.executor();
    const auto& book = *key.book_;
    const auto* entry = executor.find(ref);
    const auto order = entry->order_;
    const auto remaining = book_detail::exact(remaining_of(*entry));
    const bool day_limit = order.time_in_force_ == TimeInForce::DAY && order.type_ == OrderType::LIMIT && order.price_;
    const auto join = [&]() {
      auto& levels = order.side_ == OrderSide::BUY ? key.buys_ : key.sells_;
      const auto place = level_for(levels, order.side_, *order.price_, book);
      executor.meet_book(ref);
      ++book_.met_;
      levels[place].orders_.push_back(ref);
    };
    if (!book_detail::marketable(order, book)) {
      if (day_limit) {
        join();
      } else {
        withdraw_met(ref);
      }
      return;
    }
    const auto& taken = order.side_ == OrderSide::BUY ? key.taken_asks_ : key.taken_bids_;
    const auto limit = order.type_ == OrderType::LIMIT ? order.price_ : std::nullopt;
    const auto legs = book_detail::walk(book, order.side_, limit, remaining, taken);
    // Nothing left to take: a `DAY` limit joins its level, and any other order is withdrawn.
    if (legs.empty()) {
      if (day_limit) {
        join();
      } else {
        withdraw_met(ref);
      }
      return;
    }
    auto total = Decimal64::parse("0");
    auto consumed = taken;
    for (const auto& leg : legs) {
      total = book_detail::exact(decimal_add(total, leg.quantity_));
      const auto took = book_detail::exact(decimal_add(book_detail::taken_at(consumed, leg.price_), leg.quantity_));
      bool found = false;
      for (auto& entry_taken : consumed) {
        if (book_detail::same_price(entry_taken.first, leg.price_)) {
          entry_taken.second = took;
          found = true;
        }
      }
      if (!found) {
        consumed.emplace_back(leg.price_, took);
      }
    }
    const bool short_of_whole = decimal_less(total, remaining);
    if (order.time_in_force_ == TimeInForce::FILL_OR_KILL && short_of_whole) {
      withdraw_met(ref);
      return;
    }
    // A `DAY` limit's remainder rests, last in its level's queue; a market order never rests.
    const bool rests = short_of_whole && day_limit;
    std::optional<std::size_t> place;
    auto& levels = order.side_ == OrderSide::BUY ? key.buys_ : key.sells_;
    if (rests) {
      place = level_for(levels, order.side_, *order.price_, book);
    }
    std::vector<PlannedLeg> planned;
    planned.reserve(legs.size());
    for (const auto& leg : legs) {
      planned.push_back(PlannedLeg{ref, leg.quantity_, leg.price_, FillKind::TAKER});
    }
    // The resting remainder's reference, copied now: after the commit it is only moved into the reserved slot.
    std::optional<OrderRef<Tag>> resting;
    if (rests) {
      resting = ref;
    }
    auto& taken_side = order.side_ == OrderSide::BUY ? key.taken_asks_ : key.taken_bids_;
    commit_batch(instrument, key, planned, at, [&]() noexcept {
      taken_side.swap(consumed);
      executor.meet_book(ref);
      ++book_.met_;
      if (rests) {
        // A sum of held quantities, so this add cannot fail.
        executor.record_fill(ref, total);
        levels[*place].orders_.push_back(std::move(*resting));
      } else {
        executor.withdraw(ref);
      }
    });
  }

  /**
   * @brief Spends a continuous trade's quantity once on the resting orders it could have traded with.
   *
   * First those strictly through its price, best first, then the size ahead at its price, then ours there by age.
   */
  template <bool Books = fills_books, std::enable_if_t<Books, int> = 0>
  void match_trade(KeyBook& key, const RecordedTrade& trade) {
    if (trade.side_ == TradeSide::UNKNOWN) {
      return;
    }
    const auto resting = trade.side_ == TradeSide::SELL ? OrderSide::BUY : OrderSide::SELL;
    auto& levels = resting == OrderSide::BUY ? key.buys_ : key.sells_;
    auto& executor = runner_.executor();
    const auto zero = Decimal64::parse("0");
    std::vector<PlannedLeg> legs;
    std::vector<bool> completes;
    std::optional<std::pair<std::size_t, Decimal64>> ahead_after;
    const auto plan = [&]() {
      legs.clear();
      completes.clear();
      ahead_after.reset();
      auto budget = trade.quantity_;
      for (std::size_t at = 0; at < levels.size() && decimal_less(zero, budget); ++at) {
        auto& level = levels[at];
        prune(level);
        // A level whose orders all left (filled, cancelled, expired) is nothing of ours: the trade passes it.
        if (level.orders_.empty()) {
          continue;
        }
        const bool at_price = book_detail::same_price(level.price_, trade.price_);
        if (!at_price && !book_detail::better(resting, level.price_, trade.price_)) {
          break;
        }
        if (at_price) {
          // An unknown size ahead takes the whole trade until a book shows the price.
          if (!level.ahead_) {
            break;
          }
          const auto spent = decimal_less(budget, *level.ahead_) ? budget : *level.ahead_;
          if (decimal_less(zero, spent)) {
            ahead_after = std::make_pair(at, book_detail::exact(decimal_subtract(*level.ahead_, spent)));
          }
          budget = book_detail::exact(decimal_subtract(budget, spent));
        }
        for (const auto& ref : level.orders_) {
          if (!decimal_less(zero, budget)) {
            break;
          }
          const auto* entry = executor.find(ref);
          const auto remaining = book_detail::exact(remaining_of(*entry));
          const auto take = decimal_less(budget, remaining) ? budget : remaining;
          legs.push_back(PlannedLeg{ref, take, *entry->order_.price_, at_price ? FillKind::QUEUE : FillKind::THROUGH});
          completes.push_back(!decimal_less(take, remaining));
          budget = book_detail::exact(decimal_subtract(budget, take));
        }
      }
    };
    plan();
    if ((!legs.empty() || ahead_after) && !book_.moved_) {
      // `on_phase` may withdraw an order as the clock moves, so the plan is made again.
      move_clock_once();
      plan();
    }
    if (legs.empty()) {
      if (ahead_after) {
        levels[ahead_after->first].ahead_ = ahead_after->second;
      }
      return;
    }
    commit_batch(trade.instrument_, key, legs, trade.received_at_, [&]() noexcept {
      if (ahead_after) {
        levels[ahead_after->first].ahead_ = ahead_after->second;
      }
      for (std::size_t at = 0; at < legs.size(); ++at) {
        if (completes[at]) {
          executor.withdraw(legs[at].ref_);
        } else {
          executor.record_fill(legs[at].ref_, legs[at].quantity_);
        }
      }
    });
  }

  /** @brief The error that halts a replay whose arithmetic does not fit. */
  static BrokerError not_representable(std::string message) {
    BrokerError error;
    error.category_ = ErrorCategory::INVALID_ARGUMENT;
    error.reached_broker_ = false;
    error.broker_code_ = "execution_not_representable";
    error.message_ = std::move(message);
    return error;
  }

  /** @brief Halts the replay, clearing the queue. */
  void halt(BrokerError error) {
    result_.halted_ = std::move(error);
    abort_queue();
  }

  /** @brief Books an execution in a copy of the run's ledger, as `book_run` books it in the run. */
  static bool book_into(runner::RunLedger& run, const Execution& execution) {
    const auto& fill = execution.fill_;
    const auto amount = decimal_multiply(fill.quantity_, fill.price_);
    auto fee = decimal_add(execution.commission_, execution.tax_);
    if (fee && execution.institution_fee_) {
      fee = decimal_add(*fee, *execution.institution_fee_);
    }
    if (!amount || !fee) {
      return false;
    }
    return run.book(fill.instrument_, fill.side_, fill.quantity_, Money{*amount, execution.currency_}, *fee);
  }

  /**
   * @brief Commits one batch of executions, then calls `on_fill` for each; a refusal halts with nothing booked.
   *
   * A throw after the commit leaves the replay latched (`throw_if_latched`).
   * The caller clears the latch, once its order updates and the event's handler returned.
   */
  template <typename Finalize>
  void commit_batch(
    const InstrumentId& instrument, const KeyBook& key, const std::vector<PlannedLeg>& legs,
    std::chrono::system_clock::time_point at, Finalize&& finalize
  ) {
    static_assert(noexcept(finalize()), "a batch's finalize runs after the ledgers moved in, so it must not throw");
    if (legs.empty()) {
      return;
    }
    auto& executor = runner_.executor();
    const auto charge_date = clock_.session().local_date(at);
    const auto currency = currency_for(instrument);
    ReplayLedger ledger(ledger_);
    auto run = runner::runner_detail::ReplayAccess::run_copy(runner_);
    std::vector<Execution> executions;
    executions.reserve(legs.size());
    std::vector<bool> partial;
    partial.reserve(legs.size());
    std::vector<std::pair<const OrderRef<Tag>*, Decimal64>> filled;
    // The lowest cash any leg left, in the report's currency, published only if the batch commits.
    std::optional<Decimal64> low;
    for (const auto& leg : legs) {
      const auto* entry = executor.find(leg.ref_);
      auto decision = fills_.costs().execute(entry->order_, leg.quantity_, leg.price_, at, charge_date, currency);
      if (decision.costing_error_) {
        halt(std::move(*decision.costing_error_));
        return;
      }
      auto& execution = *decision.execution_;
      execution.fill_.order_id_ = leg.ref_.primary_;
      if (!ledger.apply(execution, execution.currency_)) {
        halt(not_representable(
          "an execution's cash arithmetic does not fit an exact decimal, so the ledger could not record a fill the "
          "model produced"
        ));
        return;
      }
      if (run && !book_into(*run, execution)) {
        halt(not_representable("the run budget's ledger could not book an execution the model produced"));
        return;
      }
      if (execution.currency_ == result_.currency_) {
        const auto cash = ledger.cash_in(execution.currency_);
        if (cash && decimal_less(*cash, Decimal64::parse("0")) && (!low || decimal_less(*cash, *low))) {
          low = *cash;
        }
      }
      auto so_far = entry->filled_;
      for (const auto& seen : filled) {
        if (*seen.first == leg.ref_) {
          so_far = seen.second;
        }
      }
      so_far = book_detail::exact(decimal_add(so_far, leg.quantity_));
      filled.emplace_back(&leg.ref_, so_far);
      partial.push_back(decimal_less(so_far, entry->order_.quantity_));
      executions.push_back(std::move(execution));
    }
    result_.executions_.reserve(result_.executions_.size() + executions.size());
    auto& slot = slot_for(instrument);
    const bool approximate =
      key.tape_ && book_detail::tape_cell(fills_.route(), *key.tape_) == book_detail::TapeCell::COUNTED;
    flush_period_point();
    opening_point(at);

    book_.latched_ = true;
    ledger_ = std::move(ledger);
    if (run) {
      runner::runner_detail::ReplayAccess::install_run(runner_, std::move(*run));
    }
    if (!slot.lot_) {
      slot.lot_ = ledger_.lot_of(instrument);
    }
    const auto first = result_.executions_.size();
    for (std::size_t at_leg = 0; at_leg < executions.size(); ++at_leg) {
      switch (legs[at_leg].kind_) {
        case FillKind::TAKER:
          ++result_.taker_fills_;
          break;
        case FillKind::QUEUE:
          ++result_.queue_fills_;
          break;
        case FillKind::THROUGH:
          ++result_.through_fills_;
          break;
      }
      if (partial[at_leg]) {
        ++result_.partial_fills_;
      }
      if (approximate) {
        ++result_.approximate_tape_fills_;
      }
      result_.executions_.push_back(std::move(executions[at_leg]));
    }
    if (low && (!result_.lowest_cash_ || decimal_less(*low, result_.lowest_cash_->amount_))) {
      result_.lowest_cash_ = Money{*low, result_.currency_};
      result_.lowest_cash_at_ = at;
    }
    finalize();
    book_.fill_after_point_ = true;
    book_.progress_after_point_ = true;
    book_.last_fill_at_ = at;
    if (!book_.progress_at_ || *book_.progress_at_ < at) {
      book_.progress_at_ = at;
    }
    if constexpr (strategy::strategy_detail::declares_on_fill<Strategy>) {
      for (auto at_leg = first; at_leg < result_.executions_.size(); ++at_leg) {
        install_portfolio();
        drain_reports(runner_.feed(result_.executions_[at_leg].fill_));
      }
    }
  }

  /** @brief Records the pending `EquityCurve::PER_PERIOD` point, before a book or trade fills. */
  template <bool Books = fills_books, std::enable_if_t<Books, int> = 0>
  void flush_period_point() {
    if (period_point_) {
      record_point(*period_point_);
    }
  }

  /** @brief Records the starting equity as the curve's first point, before a book or trade's first fill. */
  template <bool Books = fills_books, std::enable_if_t<Books, int> = 0>
  void opening_point(std::chrono::system_clock::time_point at) {
    if (config_.equity_curve_ == EquityCurve::NONE || !result_.equity_.empty()) {
      return;
    }
    if (const auto equity = ledger_.equity()) {
      record_point(at, *equity);
      equity_gap_ = true;
    }
  }

  /** @brief Counts the accepted orders that never met a matchable book. */
  template <bool Books = fills_books, std::enable_if_t<Books, int> = 0>
  void count_orders_without_book() {
    result_.orders_without_book_ = static_cast<std::size_t>(runner_.executor().issued() - book_.met_);
  }

  ReplayConfig config_;
  Fills fills_;
  ReplayLedger ledger_;
  ReplayClock clock_;
  Runner runner_;
  /**
   * @brief Turns the replay's working orders into `on_order_update` events; unused by a strategy without that handler.
   */
  runner::OrderUpdateWatch<Tag> updates_;
  ReplayResult result_;
  /** @brief Whether a bar since the last equity point went unvalued, so the next point carries no return. */
  bool equity_gap_{false};
  /** @brief Each instrument's slot. */
  std::unordered_map<InstrumentId, InstrumentSlot, id_detail::InstrumentIdHash> slots_;
  /** @brief The context's replacement count the slots' pointers belong to. */
  std::uint64_t slots_context_{0};
  /** @brief Under `EquityCurve::PER_PERIOD`, the period end of the last bar marked, whose point is not recorded yet. */
  std::optional<std::chrono::system_clock::time_point> period_point_;
  /** @brief The rule for an instrument without reference data. */
  PriceRule unknown_rule_{PriceRule::unknown("no reference data supplied to the replay")};
  /** @brief Whether `install_portfolio` has installed one. */
  bool installed_{false};
  /** @brief The context's replacements when `install_portfolio` last ran. */
  std::uint64_t replacements_seen_{0};
  /** @brief The runner's edits when `install_portfolio` last ran. */
  std::uint64_t edits_seen_{0};
  /** @brief The reference-data changes when `install_portfolio` last ran. */
  std::uint64_t references_seen_{0};
  /** @brief The queue's changes when `install_portfolio` last ran. */
  std::uint64_t queue_seen_{0};
  /** @brief The interval and period end of the previous bar. */
  std::optional<std::pair<BarInterval, std::chrono::system_clock::time_point>> previous_;
  /** @brief For `on_bars`, the bars of the period not yet delivered. */
  strategy::slice_detail::Bucket pending_;
  /** @brief For `on_bars`, the period end of the last period delivered; a later bar may not join it. */
  std::optional<std::chrono::system_clock::time_point> delivered_through_;
  /** @brief When the last record fed became known; a bar that ended before it is refused. */
  std::optional<std::chrono::system_clock::time_point> latest_record_at_;
  /** @brief When the last book fed was received; a bar or record at or before it, or an earlier quote, is refused. */
  std::optional<std::chrono::system_clock::time_point> latest_book_at_;
  /** @brief The greatest quote time accepted, history included; an earlier book is refused. */
  std::optional<std::chrono::system_clock::time_point> latest_quote_at_;
  /** @brief The greatest bar period end accepted, history included; an earlier book is refused. */
  std::optional<std::chrono::system_clock::time_point> max_bar_end_;
  /** @brief Whether history ended, after which an event before `trade_from_` is refused. */
  bool history_over_{false};
  /** @brief The book model's state; empty under the bar model. */
  std::conditional_t<fills_books, BookState, NoBookState> book_;
  /** @brief Whether a book or a seed was fed. */
  bool books_fed_{false};
  /** @brief Each instrument's seed (a book before `trade_from_`), until a book for it is fed. */
  std::unordered_map<InstrumentId, DepthSnapshot, id_detail::InstrumentIdHash> seeds_;
};

} // namespace backtest
} // namespace algotradelib
