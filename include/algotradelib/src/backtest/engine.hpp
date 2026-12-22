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
  // Each instrument's outstanding orders by serial, oldest first.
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

  // One accepted order and its serial (the number its reference states), in placement order; `live_` turns
  // false when it fills or is withdrawn, until `compact` drops it.
  struct Slot {
    QueuedOrder<BrokerTag> entry_;
    std::uint64_t serial_{0};
    bool live_{true};
    // Whether `stamp_decision_prices` has seen it.
    bool priced_{false};
    // Whether `stamp_arrivals` or `anchor_arrivals` has set its arrival.
    bool arrival_seen_{false};
  };

  // Where the order with `serial` is in `slots_`. Serials rise in placement order, which compaction keeps.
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

  // Where the outstanding order `ref` names is, by the serial its primary part states: a reference this
  // executor did not issue, or one already filled or withdrawn, is found nowhere, as by a scan comparing whole
  // references.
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

  // The orders of one instrument with their serials, oldest first. The replay addresses an order by its serial, which
  // spares reading the number back from the reference.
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

  // The outstanding order of a serial, or null.
  const QueuedOrder<BrokerTag>* queued_at(std::uint64_t serial) const noexcept {
    const auto at = slot_of(serial);
    return at && slots_[*at].live_ ? &slots_[*at].entry_ : nullptr;
  }

  // `assign_session` and `release` for an outstanding order, by its serial.
  void assign_serial_session(std::uint64_t serial, const Date& session) noexcept {
    slots_[*slot_of(serial)].entry_.session_ = session;
  }

  void release_serial(std::uint64_t serial) noexcept {
    slots_[*slot_of(serial)].entry_.released_ = true;
  }

  bool withdraw_serial(std::uint64_t serial) {
    const auto at = slot_of(serial);
    return at && slots_[*at].live_ && withdraw_at(*at);
  }

  bool withdraw_at(std::size_t at) {
    // **Marked removed where it is, not erased.** Erasing moved every later order (each with three strings)
    // one place down, for every fill; the storage is compacted instead once removed orders outnumber the
    // rest, which keeps placement order and costs each removal a constant on average. Finding the order in
    // its instrument's list is linear in that instrument's outstanding orders, usually one.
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

  // Leaves a moved-from executor with nothing queued, its count of changes moved on.
  void forget_queue() noexcept {
    slots_.clear();
    by_instrument_.clear();
    live_ = 0;
    last_ref_.reset();
    ++changes_;
  }

  // Drops the removed orders, keeping the rest in placement order. Moves orders; allocates nothing.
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

  // First, so that a move whose map throws has moved nothing else.
  ByInstrument by_instrument_;
  std::vector<Slot> slots_;
  std::size_t live_{0};
  std::optional<OrderRef<BrokerTag>> last_ref_;
  std::uint64_t issued_{0};
  std::uint64_t bar_{0};
  std::uint64_t changes_{0};
  std::optional<std::chrono::system_clock::time_point> deciding_at_;
  bool decision_is_exact_{true};
  // The run's route under book rules; empty under the bar model.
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

// The type itself, in a context template argument deduction does not look at: a constructor argument converts to the
// fill model the class names, as it did before the model was a parameter.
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
 *   replay.feed(strategy::make_bar_event(id, BarInterval::ONE_DAY, BarStamp::CLOSE, bar));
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
  // Whether the replay fills against recorded books and trades.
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
    // So a report can compare an execution's currency with the curve's.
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
    // **A halted replay consumes nothing further.** `feed` keeps returning `void` so no caller has to
    // change, and a caller that ignores `ReplayResult` sees a run that ends early rather than one
    // that carries on costing nothing: no bar counted, no fill, no mark, no equity point, and no
    // callback into the strategy. That is API compatibility, which is not the same as invisibility,
    // and it is why the halt is stated on the result and first in the report.
    if (result_.halted_) {
      pending_.clear();
      return;
    }
    throw_if_latched();
    // A bar ending at or before a book already fed would be decided on with that book in view. Refused before
    // anything changes.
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
      // A bar that ended before a record already fed would be decided on with that record in view: data from
      // after the bar. Refused before anything changes, rather than replayed with a look-ahead.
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
    // **The replay owns the top**: fed books are its one source, so a caller's own is replaced, on a copy.
    if (books_fed_ || event.top_of_book_) {
      strategy::BarEvent with_top = event;
      with_top.top_of_book_ = history ? std::nullopt : replayed_top(event);
      replay_bar(with_top, history, trading_day);
      return;
    }
    replay_bar(event, history, trading_day);
  }

private:
  // The rest of `feed(const BarEvent&)`, after its checks.
  void replay_bar(const strategy::BarEvent& event, bool history, std::optional<bool> trading_day) {
    // **One lookup of the instrument per bar**: its slot says where its lot, its last price and its series are,
    // and whether it already has a bar in the period being collected.
    auto& slot = slot_for(event.instrument_);
    if constexpr (Runner::takes_bar_slices) {
      // **Checked before anything is counted, settled, marked or cached**, so a refused bar leaves the
      // replay as it was. The pending period is delivered here, before this bar's settlement, exactly
      // where `on_bar` would have run for that period's last bar.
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
    // Before anything this bar changes, so an order `on_start` places is queued ahead of the first
    // `open_bar`: eligible on this bar, undated, decided before anything was seen.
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
      // A gap is counted rather than interpolated across: nothing happened in it that a strategy
      // should be told about, and inventing a bar would be inventing data.
      ++result_.gaps_;
    }

    // Opened before anything fills against this bar, so that an order placed during it carries a
    // later stamp than the ones already resting and cannot fill against the bar it was decided on.
    runner_.executor().open_bar();
    // And dated, for the half of that rule a counter cannot express -- see `QueuedOrder::decided_at_`.
    // A bar's decisions are all made at its period end, whichever handler makes them: `on_fill`
    // during settlement, `on_phase`, `on_bar`, and a handler answering an order update afterwards.
    //
    // **Whether that instant is exact depends on the stamp**, and getting this wrong deferred real
    // fills by a month. A close-stamped bar's period end is its own timestamp, stated by the broker.
    // An open-stamped one is `bar_period_end`'s arithmetic, which is exact for an intraday bar (late
    // only for a session's last bar cut short by the close) and deliberately **nominal** for a day, a
    // week, a month and a year -- and every shipped adapter stamps every daily and longer bar `OPEN`.
    // February's nominal end is five days into March, so an order decided on February's bar looked as
    // though it had been decided inside March's period and was deferred to April.
    runner_.executor().deciding_at(event.period_end_, period_end_is_exact(event));

    // A period's point is recorded once its last bar is in, which is when a bar of another period arrives:
    // before that bar fills anything, so the point is the equity the period ended with. Any other period end,
    // later or (bars of mixed intervals) earlier, ends the run, so no period is lost.
    if (period_point_ && *period_point_ != event.period_end_) {
      record_point(*period_point_);
    }
    settle_queued_against(event, slot);
    // **The halt stops this bar too, not merely the next one.** Returning only from settlement left
    // `feed` to mark the book, record an equity point, advance the clock and call `on_phase` and
    // `on_bar` on the very bar whose fill could not be costed -- so the strategy decided once more
    // on a portfolio missing that trade, and could queue orders that then survived in the executor
    // because every later `feed` is a no-op and `finish` returns early. Nothing runs after the
    // refusal.
    if (result_.halted_) {
      return;
    }
    // **A mark that will not fit halts the replay**, like a fill it cannot cost or record. The lot
    // stays at its previous price, while `Runner::feed` is about to hand the strategy this bar's
    // close as the last price -- so `on_bar` would decide, and `Runner::settle` would size and check
    // an order, against a position valued one bar ago beside a price from this one. An order placed
    // from that view fills on a later bar and changes every figure after it. This used to skip only
    // the equity point and carry on, which reported nothing and let that order through.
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

    // **The price moves with the portfolio, not after it.** `Runner::settle` values a market order
    // at `context_.last_price`, so a view whose positions are marked to this bar while the price is
    // still the previous bar's is not a fresher picture -- it is an incoherent one, and it is worse
    // than a uniformly stale picture because it looks current. After a close moves from 10 to 100, a
    // market buy from `on_phase` would be checked against buying power and exposure at 10 while the
    // positions beside it say 100, which can admit an order those limits exist to refuse.
    set_price(slot, event);

    if (clock_.advance(event, phase_answer(event.period_end_, trading_day))) {
      runner_.context().set_phase(clock_.phase());
      // **The clock moves with the price and the portfolio, for the same reason.**
      // `Runner::feed(MarketPhase)` does not advance the context's time -- only `feed(BarEvent)`
      // does, and that runs later -- so `on_phase` would decide with this bar's marks and close
      // beside the *previous* bar's instant. `RiskGuard` records a send at `GuardInputs::now_` and
      // counts sends within `rate_window_` of it, so across a gap longer than that window a phase
      // order is filed under the old instant and the bar order that follows does not see it: two
      // orders through a one-order window at what the replay calls the same moment.
      runner_.context().set_now(event.period_end_);
      // **Installed before the phase change is acted on, not after.** A strategy placing an order
      // from `on_phase` used to decide on a portfolio predating this bar's fills and this bar's
      // mark, while the engine already held a fresher answer and had simply not installed it yet.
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
    // **After the dispatch, not before it**, so an order this bar's `on_bar` or `on_phase` placed is
    // reported. Before it would report only what settlement had already changed.
    publish_order_updates();
    previous_ = std::make_pair(event.interval_, event.period_end_);
  }

  // The top a traded bar takes: from the instrument's last book, or its seed where none was fed, received before the
  // bar's end (the feed order makes it so) and not before the session opened on the bar's date, not `indicative_`,
  // not expired at the bar's end; none for a bar without a fixed length or an end off the minute.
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
    // The same rule `feed(const BarEvent&)` opens with: a halted replay consumes nothing further,
    // because a strategy told about anything after the halt decides on a run that has stopped being
    // able to cost what it asks for.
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
      // A quote at or after the pending period comes after it: the period is delivered while its own
      // price, clock and phase are still installed, before this quote changes any of them.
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
    // Dated before anything can place an order, so a decision made here is not credited a price from
    // earlier in the bar it will fill against. See `QueuedOrder::decided_at_`.
    runner_.executor().deciding_at(event.quote_.received_at_);
    // After the dating, unlike the bar path: an order `on_start` places here carries the quote's
    // instant, so a bar whose period began before it cannot fill it.
    start_strategy();
    note_traded(event.quote_.received_at_, trading_day);
    if constexpr (fills_books) {
      assign_and_expire(event.quote_.received_at_, false);
    }

    // **The phase is re-derived at the quote's own instant, before the handler runs.** Without this
    // a quote at 10:30 was shown the phase as it stood at the previous close, and the default
    // `RiskLimits::permitted_phases_` refuses an opening order in every phase but `OPEN` -- so a
    // strategy that lives correctly refused in a replay. `PollingLoop` installs the phase before
    // each due poll, this is the same rule, and a change is announced first for the reason
    // `feed(const BarEvent&)` announces it first: a handler placing an order from `on_phase` must
    // decide against the phase this instant established, not the one before it.
    const bool phase_changed =
      clock_.advance_to(event.quote_.received_at_, phase_answer(event.quote_.received_at_, trading_day));
    runner_.context().set_phase(clock_.phase());
    if (phase_changed) {
      // **The price and the clock move first, then the change is announced.** `Runner::feed` sets
      // both from the quote, but it runs *after* this, so announcing first left `on_phase` deciding
      // on the previous bar's close and stamping its send at the previous instant -- a market order
      // sized and guarded at the wrong value. This is the order
      // `feed(const BarEvent&)` already uses: mark, price, clock, announce, dispatch.
      runner_.context().set_last_price(event.quote_.instrument_, event.quote_.last_price_);
      runner_.context().set_now(event.quote_.received_at_);
      install_portfolio();
      drain_reports(runner_.feed(clock_.phase()));
    }

    // Installed before the dispatch for the reason every other dispatch site here installs: a
    // handler reads `ctx.portfolio()`, and the engine holds a fresher answer than the last one it
    // pushed -- an order placed by the *previous* quote has had no settlement pass behind it.
    install_portfolio();
    drain_reports(runner_.feed(event));
    // **After the dispatch, exactly as the bar path does.** An earlier version left
    // it out, arguing that live a quote poll publishes no order update -- which is true of that one
    // call and false of the loop it sits in: an order placed from `on_quote` can be listed by a later
    // working-order poll and announced. Publishing here is the closer parity, and it also
    // announces an order that would otherwise fill and be gone before any later observation point.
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
  // The path of both book overloads of `feed`; `continuous` is the importer's statement, `false` for a plain book.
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
      // A book model fills on every book it is fed: it takes none as history.
      if (seed) {
        throw std::invalid_argument("a book before trade_from_: a book replay feeds no book as history");
      }
    }
    // Every check before anything changes: a book earlier than anything already fed would be seen out of order.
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
    // Records come in time order, with each other and with the bars: one earlier than either was fed out of
    // order, and is refused before anything changes.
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
      // Only a period that ended before the record: one ending at its instant is delivered after it, so that
      // period's slice sees what was known by its end.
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
      // **The strategy is not stopped normally, and that is deliberate.** `Runner::stop` calls
      // `on_stop`, which may place or flatten -- and an order placed into a replay that has already
      // stopped being able to cost one would either fill uncosted or be silently dropped. Neither is
      // a shutdown a reader could interpret, so nothing runs: the queue was cleared at the halt and
      // `aborted_` says how much was in it. The report states that the strategy never saw a stop.
      pending_.clear();
      if constexpr (fills_books) {
        // The curve still ends where the books stand: a fill or a mark committed after the last point is recorded,
        // at the latest of them, with no return.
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
      // The last period has no later bar to deliver it: it goes before `on_stop` and before `unfilled_`
      // is counted, so both see what it placed.
      if (!pending_.empty()) {
        deliver_pending();
        if (result_.halted_) {
          return;
        }
      }
    }
    // The last period's point: nothing has filled since its last bar.
    if (period_point_) {
      record_point(*period_point_);
    }
    if constexpr (fills_books) {
      // A fill after the last point: a terminal point at its instant, with no return, so closing equity includes it.
      if (book_.fill_after_point_ && book_.last_fill_at_ && config_.equity_curve_ != EquityCurve::NONE) {
        equity_gap_ = true;
        record_point(*book_.last_fill_at_);
      }
    }
    install_portfolio();
    drain_reports(runner_.stop());
    // The only boundary that can observe what `on_stop` placed or withdrew. Before `unfilled_` is
    // counted, so the count describes the queue the run actually ended with.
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
      BarInterval interval_{BarInterval::ONE_DAY};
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

  // Under a book model, one price's queue of our resting orders on one side: the size ahead of the first of them, unknown
  // until a book shows the price, and their references, oldest first. A withdrawn order leaves at the next lookup.
  struct LevelQueue {
    Decimal64 price_;
    std::optional<Decimal64> ahead_;
    std::vector<OrderRef<Tag>> orders_;
  };

  // Under a book model, what the replay keeps of one key (the instrument subscribed): its tape, its latest book while
  // matchable, what this replay's takers took from that book at each price, and its level queues, best price first.
  struct KeyBook {
    std::optional<Venue> tape_;
    std::optional<DepthSnapshot> book_;
    std::vector<std::pair<Decimal64, Decimal64>> taken_bids_;
    std::vector<std::pair<Decimal64, Decimal64>> taken_asks_;
    std::vector<LevelQueue> buys_;
    std::vector<LevelQueue> sells_;
  };

  // Under a book model: each key's book, each date's kept answer, the session clock (the latest traded event), whether
  // orders placed before trading started were given their arrival, how many orders met a matchable book, and the
  // instant the clock moves to once during a book or trade.
  struct BookState {
    std::unordered_map<InstrumentId, KeyBook, id_detail::InstrumentIdHash> keys_;
    std::map<Date, bool> answers_;
    std::optional<std::chrono::system_clock::time_point> session_clock_;
    bool anchored_{false};
    std::uint64_t met_{0};
    std::optional<std::chrono::system_clock::time_point> moving_to_;
    bool moved_{false};
    // When the last trade fed was received; checked with `latest_book_at_`.
    std::optional<std::chrono::system_clock::time_point> latest_trade_at_;
    // Set from a batch's commit to its last fill notification: still set, a notification threw.
    bool latched_{false};
    // Whether a book or trade filled since the last equity point, and the instant of the last such fill.
    bool fill_after_point_{false};
    std::optional<std::chrono::system_clock::time_point> last_fill_at_;
    // Whether a fill or a successful mark came since the last equity point, and the latest instant of either.
    bool progress_after_point_{false};
    std::optional<std::chrono::system_clock::time_point> progress_at_;
  };

  // Under the bar model, nothing.
  struct NoBookState {};

  // How a book execution was made, for the report's counts.
  enum class FillKind {
    TAKER,
    QUEUE,
    THROUGH,
  };

  // One execution a batch plans: the order, its quantity and price, and how it was made.
  struct PlannedLeg {
    OrderRef<Tag> ref_;
    Decimal64 quantity_;
    Decimal64 price_;
    FillKind kind_{FillKind::TAKER};
  };

  // Caches a bar in its series (or its newest bar time) through the slot. The caller moves the context's time after.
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

  // Caches a bar for `on_bars` and holds it with the rest of its period; it is priced already, so not again.
  void collect_for_slice(const strategy::BarEvent& event, InstrumentSlot& slot) {
    auto& by_interval = record_bar(event, slot);
    runner_.context().set_now(event.period_end_);
    pending_.add_checked(event);
    by_interval.pending_ = event.period_end_;
  }

  // Records that a book or a seed was fed: bars then take their top from the books, and the runner takes them.
  void books_fed() {
    if (!books_fed_) {
      books_fed_ = true;
      runner_.expect_books();
    }
  }

  // Whether an event at `at` is history (`ReplayConfig::trade_from_`); refuses one once history has ended.
  bool is_history(std::chrono::system_clock::time_point at) const {
    if (!config_.trade_from_ || !(at < *config_.trade_from_)) {
      return false;
    }
    if (history_over_) {
      throw std::invalid_argument("an event before trade_from_ after history ended: feed history first");
    }
    return true;
  }

  // Refuses a bar a strategy declaring `on_bars` cannot be shown consistently: one for a period already
  // delivered (it would start a second slice for that period, and could meet an order decided on the
  // first), one earlier than the pending period, or a second bar of one instrument and interval in a
  // period. Throws before anything changes.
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

  // Delivers the pending period to `on_bars`, one slice per interval in the order each was first fed.
  //
  // Each slice is decided at the period end, exact if any of its bars states its end and nominal only
  // if all of them derive it (see `period_end_is_exact`): a nominal bar fed last must not weaken an
  // exact one. The portfolio is installed before each slice, because an `on_order_update` published
  // after the last bar, or an earlier slice, may have changed the queue.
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

  // Clears every order still queued after a halt, counting them.
  //
  // They are withdrawn rather than left outstanding so that nothing downstream reads a terminal
  // replay as one with live working orders, and counted in `aborted_` rather than `unfilled_`
  // because "the data ran out with this resting" and "the replay stopped while this was resting"
  // are different facts about a run.
  void abort_queue() {
    // A period still being collected is never delivered after a halt.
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

  // Returns whether `event`'s period end is enforced as the decision instant (`true`), or treated as a
  // nominal upper bound whose fills are allowed and counted as unchecked (`false`).
  //
  // A close-stamped bar carries its period end as its timestamp, so the broker stated it. An
  // open-stamped bar's end is derived by adding the interval's nominal length, which is right for an
  // intraday interval save a session's last bar when the session is not a whole number of them: KRX's
  // 15:00 hourly bar is given 16:00 for its 15:30 close. That end is late, not exact, and it is still
  // enforced strictly, because a late bound only defers a fill (to the next session's bars) and never
  // credits a price from before the decision; treating it as nominal would let such fills through
  // unchecked. For every calendar interval the end is an approximation -- 24 hours is not a trading day, 31 days
  // is not a month, and 366 is not a year. The approximation always runs **long**, which is what
  // makes it usable: an upper bound on the decision instant still proves causality whenever a bar's
  // start is at or after it.
  static bool period_end_is_exact(const strategy::BarEvent& event) noexcept {
    return event.stamp_ == BarStamp::CLOSE || bar_interval_length(event.interval_).has_value();
  }

  // Returns when `event`'s period began, where that is answerable **from the event itself**.
  //
  // Three cases, in the order they are decided; the order matters:
  //
  // 1. **An open-stamped bar states it.** `BarStamp::OPEN` means `bar_.timestamp_` *is* the first
  //    instant of the period, for every interval. Nothing has to be derived.
  // 2. **An intraday interval has a fixed length**, so a close-stamped one began that long before it
  //    ended. A session's last bar cut short by the close began later than that (KRX's hourly bar ending
  //    15:30 began at 15:00, not 14:30): the derived start is early, which refuses fills the check could
  //    have allowed and never allows one it should refuse.
  // 3. **A close-stamped daily bar** began at the session open on its own local date, which is the
  //    date its period end falls on and where its open price comes from. **That assumes the stamp
  //    falls on the session's own date**, which is true of a bar stamped at the close and false of
  //    one stamped at the following local midnight; such a series gets a start a day late.
  //
  // **Everything else is unanswerable and says so.** A close-stamped weekly bar ends on Friday and
  // began on Monday; taking the session open on the *period end's* date would have called Friday
  // 09:00 its start, which is four days too late -- so a Tuesday quote would have passed the check
  // and filled at Monday's open, a price from two days before the decision. An earlier version of
  // this function did exactly that and called it conservative; it was the opposite. The same was
  // true of an open-stamped daily bar, whose period end is 24 hours after its start.
  //
  // What an empty answer means to the caller is in `may_fill`: not "no constraint", and not a bound
  // to be inferred from somewhere else either, but "this check cannot run -- allow the fill and
  // record that it was not checked".
  std::optional<std::chrono::system_clock::time_point> period_start_of(const strategy::BarEvent& event) const {
    return strategy::bar_period_start(event, clock_.session());
  }

  // Calls `on_start` once, before the replay's first event, with the opening portfolio installed, and
  // publishes what it placed. What it sees: no last price, the context's clock not yet set, phase
  // `UNKNOWN` (so the default risk limits refuse an order that opens exposure).
  void start_strategy() {
    if (runner_.started()) {
      return;
    }
    install_portfolio();
    drain_reports(runner_.start());
    publish_order_updates();
  }

  // Returns whether `entry` may fill against `event`, and records where the question *could this be
  // credited a price from before it was decided* could not be answered at all.
  //
  // Three answers:
  //
  // 1. **An undated order is eligible.** That is an order `on_start` placed before a replay's first
  //    bar (decided before anything was seen, so no bar's open can be from after the decision), and
  //    every order placed by a caller driving `QueueingExecutor` directly. This rule exists to defer
  //    fills rather than to invent them. Every other dispatch that can place is dated first.
  // 2. **Where `period_start_of` answers, the comparison is made**: the bar's period must have begun
  //    **at or after** the decision. A period that began before it contains the decision, and its
  //    open price -- which is what `NextBarFillModel` credits a market order with -- is from before
  //    the strategy decided anything. This is every bar shape this library produces: intraday,
  //    open-stamped, and close-stamped daily. A derived start can be early (a close-stamped intraday
  //    bar cut short by the close), which defers a fill and never credits an earlier price.
  // 3. **Where either side of that comparison is a calendar boundary this engine cannot establish,
  //    it makes no inference at all.** Two ways in, and the second was found last: the bar's start is
  //    underivable (a close-stamped weekly, monthly or yearly bar), or the decision instant is only
  //    an upper bound (an open-stamped bar of any calendar interval, which is what every shipped
  //    adapter produces) and the bar's start falls before it. Either way the fill is allowed, on the
  //    bar-counter rule that governed every fill before this check existed, and **counted** in
  //    `ReplayResult::unchecked_fill_causality_` so the report can say the check did not happen.
  //
  // **Three successive versions of this function tried to infer that period instead, and all three
  // were wrong.** The previous bar of the instrument: wrong, because two intervals of one
  // instrument overlap. The previous bar of the same instrument *and* interval: wrong, because
  // nothing in `feed`'s contract requires one stamp convention or anchor for a series, so two
  // same-interval weekly bars can overlap too. Each inference rested on an invariant that is usually
  // true and is not guaranteed -- and the repository's own rule covers exactly this: *a conservative
  // refusal beats a narrow test you cannot justify.* There is no refusal available here either,
  // because deferring an unprovable fill would stop a close-stamped weekly replay filling **anything**
  // -- every order in one is decided at a boundary this engine equally cannot place. That is a
  // statement about the shape rather than about every interval in it: a sound lower bound of *period
  // end minus seven days* does exist for a week and would let a full-week series fill on time, but it
  // defers a week after every holiday-shortened one, and the 31-day and 366-day bounds defer nearly
  // every monthly and yearly order. So the honest third answer is to check nothing, claim nothing,
  // and report the gap.
  bool may_fill(const QueuedOrder<Tag>& entry, const strategy::BarEvent& event) {
    if (!entry.decided_at_) {
      return true;
    }
    if (const auto start = period_start_of(event)) {
      if (!(*start < *entry.decided_at_)) {
        // Proven: the period began at or after the decision. A *nominal* decision instant is an
        // upper bound on the true one, so this proves it for those too.
        return true;
      }
      if (entry.decision_is_exact_) {
        return false;
      }
      // The start is known and the decision is only bounded, so this is the unprovable case again
      // from the other side: the order may have been decided before this period after all. Allowed
      // and counted, on the same terms as an underivable start.
      ++result_.unchecked_fill_causality_;
      return true;
    }
    ++result_.unchecked_fill_causality_;
    return true;
  }

  // Fills orders resting from an earlier bar against `event`, and tells a strategy that declares `on_fill`.
  //
  // **Walked by reference rather than by iterator or index.** Applying a fill calls `on_fill` when the
  // strategy declares it, which may place or withdraw orders, so any position into the queue is invalid the moment the strategy
  // is told anything. The eligible references are collected first and each is looked up again when
  // its turn comes; one the callback withdrew is simply no longer there.
  //
  // The queue is never emptied, so an order this loop has not reached yet is outstanding, visible in
  // every portfolio installed along the way, and addressable by a cancellation from any callback.
  void settle_queued_against(const strategy::BarEvent& event, InstrumentSlot& slot) {
    if constexpr (fills_books) {
      // Bars fill nothing under a book model: they assign sessions and expire, and an order with no book waits.
      // The bar's publication after its mark and clock reports what this changed.
      static_cast<void>(slot);
      assign_and_expire(event.period_end_, false);
    } else {
      // With nothing queued nothing can expire, fill or be assigned a session; only the publication at the end
      // has work left (it releases deferred targets).
      if (runner_.executor().queued().empty()) {
        publish_order_updates();
        return;
      }
      const auto bar_date = clock_.session().local_date(event.bar_.timestamp_);
      // A session the replay had no closing bar for -- a missing last minute -- still ended: an order
      // of an earlier date is withdrawn before this bar can fill it.
      expire_day_orders(event, bar_date, false);
      std::vector<std::uint64_t> eligible;
      // Only this instrument's orders, oldest first: a different instrument's order waits for that
      // instrument's next bar, which is what makes an interleaved multi-instrument replay behave. An order
      // accepted during this bar waits for the next one, which is the no-lookahead rule.
      runner_.executor().each_serial_in(event.instrument_, [&](std::uint64_t serial, const QueuedOrder<Tag>& entry) {
        if (entry.accepted_on_ >= runner_.executor().bar()) {
          return;
        }
        // **And, where the event says enough to check it, it cannot fill against a bar whose period
        // had already begun when it was decided.** The counter above is enough while only bars place
        // orders and no two periods overlap; a quote arrives inside a period without opening one, so
        // without this an order decided at 10:30 fills at that day's 09:00 open -- a price from before
        // the decision. Where the event does *not* say enough, `may_fill` allows the fill and records
        // that nothing was checked. See it for all three answers.
        if (!may_fill(entry, event)) {
          return;
        }
        eligible.push_back(serial);
      });
      // **Which session a DAY order lives in**, fixed at the first bar it is eligible against: that bar's session is
      // the one the order trades in. A decision the bar cannot fill without looking ahead -- a quote at 10:00 against
      // the day's bar, or the day's close -- trades in the next session, as a market order decided there fills at the
      // next open: one session, shifted, never the several a resting order had before.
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
        const auto& rule = rule_for(order.instrument_);
        // An `OPEN`-stamped bar states its start, so a fill at its open has a known day; the period
        // end's day is nominal there -- a day late for a daily bar, days into the next month for a
        // monthly one. See `NextBarFillModel::decide`'s `open_date`.
        const auto open_date = event.stamp_ == BarStamp::OPEN ? std::optional<Date>(bar_date) : std::nullopt;
        auto decision = fills_.decide(
          order, event, rule, clock_.session().local_date(event.period_end_), open_date, entry->released_,
          entry->decision_price_, entry->decision_price_at_, entry->decided_at_
        );
        if (decision.released_) {
          // Recorded before anything below can withdraw the order, and whether or not it filled: a stop
          // that released and still rests is a limit from the next bar on.
          runner_.executor().release_serial(serial);
          ++result_.stop_releases_;
        }
        if (decision.costing_error_) {
          // **Checked before the generic no-execution branch**, because that branch would leave a
          // resting day limit queued to be retried on the next bar, and a refusal is not a bar that
          // failed to reach a price. The order goes whatever its type, exactly once.
          runner_.executor().withdraw_serial(serial);
          result_.halted_ = std::move(*decision.costing_error_);
          // **The halt governs the engine, not just this order.** Returning here stops the other
          // orders eligible on this same bar from filling behind a cost the model could not compute,
          // and `feed` stops consuming bars from its next call onward.
          abort_queue();
          return;
        }
        if (!decision.execution_) {
          if (!decision.still_working_) {
            // A market order the bar could not price, or a limit whose arithmetic did not fit. It does
            // not rest and it did not trade, so it stops being outstanding.
            runner_.executor().withdraw_serial(serial);
          }
          continue;
        }
        // Removed before the ledger moves and before anything is shown a portfolio, so no view ever
        // carries a filled order as still working.
        runner_.executor().withdraw_serial(serial);
        // Stamped from the same reference data the ledger is given, so the two can never disagree
        // about what currency one fill was in.
        const auto currency = currency_for(order.instrument_);
        decision.execution_->currency_ = currency;
        // Not from `entry`: the withdrawal above can move another order into its slot.
        decision.execution_->fill_.order_id_ = order_id;
        if (!ledger_.apply(*decision.execution_, currency)) {
          // **A modelled fill the ledger cannot record halts the replay**, for the same reason a cost
          // it cannot compute does. `apply` is atomic, so nothing is half-written -- but the fill
          // happened in the model and did not happen in the books, and continuing would carry on from
          // a portfolio missing a trade the strategy was never told about. This used to `continue`,
          // which recreated at the ledger boundary exactly the silently-missing-trade path the
          // costing refusal above exists to remove.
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
        // **Where the lot is, learnt as soon as it exists.** A fill can only open a lot in this bar's own
        // instrument, and it is recorded here, before anything below (recording, `on_fill`) can throw, so a
        // handler's exception caught by the caller cannot leave a held lot that is never marked again.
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
        // Moved, not copied: the result is the only record of a replay's executions. Nothing below adds to
        // `result_.executions_` before `on_fill` returns, so the reference stays valid.
        result_.executions_.push_back(std::move(*decision.execution_));
        // **A budgeted run books what the replay filled**, at the replay's own costs, before `on_fill` can place
        // against it; one it cannot book halts the replay, as a fill the ledger cannot record does.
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
          // **No handler, nothing to show.** For a strategy without `on_fill` the install would be overwritten
          // unread (every later dispatch, and `settle_deferred`, installs first) and the pass would settle an
          // empty instruction list. Skipped at compile time: per fill, the install alone costs a row per queued
          // order and a copy of every position.
          install_portfolio();
          drain_reports(runner_.feed(recorded.fill_));
        }
      }
      expire_day_orders(event, bar_date, true);
      // Closes the settlement batch: every withdrawal this bar made is now done, and so is anything
      // an `on_fill` handler placed or cancelled in response to one.
      publish_order_updates();
    }
  }

  // Books an execution in the runner's run: its amount, and its commission, institution fee and tax as fee.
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

  // Keeps the lowest cash an execution left in the replay's currency, when it is below zero.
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

  // Withdraws every DAY order of `event`'s instrument whose session has ended: before the bar's
  // fills (`after_fills` false), those of an earlier date; after them, also those of the bar's own
  // date when the bar ends the session.
  //
  // A KRX DAY order expires at the close. Kept queued, a replay's DAY limit or stop was
  // good-till-cancelled on daily bars -- a limit below the market waited for weeks, and a stop placed
  // at an entry still rested months later -- where live it was gone that evening. A bar ends a
  // session when its interval is a day or longer, or when it is an intraday bar ending at or after the
  // session's close; a bar of a later date ends it in any case. Withdrawn inside the settlement batch,
  // before order updates are published and before the strategy is shown the bar, so nothing reads an
  // expired order as working. Counted in `ReplayResult::expired_day_orders_`.
  void expire_day_orders(const strategy::BarEvent& event, const Date& bar_date, bool after_fills) {
    if (after_fills) {
      // No fixed duration is what a day or longer has (`interval_duration`); an intraday interval has one.
      const bool daily_or_longer = !interval_duration(event.interval_);
      const auto closes =
        clock_.session().opens_at(event.bar_.timestamp_) - clock_.session().open_ + clock_.session().close_;
      // Those of an earlier date went before the fills.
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

  // Counts this bar's overdrawn and unvalued state, and records its point or keeps its period's for later.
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
      // Every lot was marked, and the total of cash and lots still does not fit an exact decimal.
      // No point is recorded -- a point at an approximate total would be a figure nobody computed
      // -- and the omission is counted, because a gap in the curve has other causes too.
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

  // Records the point of the period ending `at`, at the equity now: the period's last bar is the last one marked.
  void record_point(std::chrono::system_clock::time_point at) {
    period_point_.reset();
    if (const auto equity = ledger_.equity()) {
      record_point(at, *equity);
    } else {
      equity_gap_ = true;
    }
  }

  // Records a point, and the return since the previous point.
  void record_point(std::chrono::system_clock::time_point at, const Decimal64& equity) {
    if constexpr (fills_books) {
      book_.fill_after_point_ = false;
      book_.progress_after_point_ = false;
    }
    EquityPoint point;
    point.at_ = at;
    point.equity_ = equity;
    point.period_return_ = math::missing();
    // **No return across an omitted point.** The one below would measure two or more periods and be
    // handed to the Sharpe ratio and the annualization as one period's return, so the first point
    // after a gap carries none -- as the first point of the run does.
    const bool after_gap = equity_gap_;
    equity_gap_ = false;
    if (!result_.equity_.empty() && !after_gap) {
      const auto& previous = result_.equity_.back().equity_;
      // Only from positive equity. From a negative total the ratio's sign is reversed: a further loss
      // reads as a gain, and a run that lost more than its capital reported a positive Sharpe ratio.
      if (previous.coefficient() > 0) {
        const auto moved = decimal_subtract(equity, previous);
        if (moved) {
          const auto ratio = decimal_divide(*moved, previous, 8);
          if (ratio) {
            point.period_return_ = analytics_to_scalar(*ratio);
          }
        }
      }
    }
    result_.equity_.push_back(point);
  }

  // Converts an exact ratio to the scalar the metrics compute in.
  //
  // The one crossing of the decimal boundary in this engine, and it goes outward: a return is an input
  // to `sharpe` and the rest, which are defined on `Scalar`. Nothing converts back, because no figure
  // a report produces is ever sent to a broker. The same conversion as `analytics::to_scalar` (one
  // division by an exact power of ten, so the nearest double within its bounds), written out because
  // this header does not include the analytics layer; keep the two alike.
  static math::Scalar analytics_to_scalar(const Decimal64& value) {
    math::Scalar divisor{1};
    for (std::uint8_t at = 0; at < value.scale(); ++at) {
      divisor *= math::Scalar{10};
    }
    return static_cast<math::Scalar>(value.coefficient()) / divisor;
  }

  // Returns the grid for `instrument`, unknown when no reference data was supplied.
  // Returns the currency `instrument` trades in, from the reference data the replay was given.
  //
  // **Every fill used to be booked in `config_.currency_`**, which is documented as the currency the
  // *starting cash* is in. A replay of a dollar-quoted instrument therefore banked dollars as won at
  // a rate of one -- an implicit currency conversion, which this library never makes silently.
  //
  // The fallback is defensive rather than a policy: `reconcile` refuses an instrument with no
  // reference data before a `PlannedOrder` exists (`strategy/reconcile.hpp`), so nothing can reach
  // the fill model unregistered. It is written the conservative way round anyway -- an unregistered
  // instrument books in the currency the ledger was opened in, which is the behaviour every existing
  // replay already had.
  // Installs the portfolio a strategy and its guards decide on.
  //
  // The single place the replay answers "what does this account look like", so that every callback
  // boundary is answered the same way.
  //
  // **It has to be a complete answer, because it overwrites one.**
  // `Runner::persist_reservation` writes an accepted order into the context portfolio and relies on
  // a wholesale replacement carrying what the reservation was standing in for
  // (`Runner::persist_reservation`'s comment). Live that replacement is a broker's listing. Here it is this
  // function, and a partial answer is therefore not a smaller improvement -- it is a *loss*, because
  // the reservation it erased was carrying the part it left out.
  //
  // The reservation carried two things, so this carries both: the outstanding orders themselves,
  // and the money an outstanding buy has committed.
  // Reports every queued order whose state has changed since the last observation.
  //
  // ## Where this is called from, and why not simply beside `install_portfolio`
  //
  // At the three points where a *batch* of changes to the queue has finished: the end of
  // settlement, the end of `feed`, and the end of `finish`. The queue changes in exactly three
  // ways -- `place` and `cancel` from a strategy dispatch, and `withdraw` from settlement -- and
  // each of those three boundaries closes one batch of them.
  //
  // The obvious alternative, publishing from `install_portfolio`, is wrong and quietly so: the
  // last install of a bar runs *before* `feed(BarEvent)` dispatches `on_bar`, so an order placed
  // there enters the queue after it, and the next bar's settlement withdraws the order before that
  // bar's first install. An order placed on one bar and filled on the next -- which is every market
  // order -- would be present at no install at all and would be reported nowhere.
  //
  // ## The portfolio is installed before each dispatch, not once for the batch
  //
  // A handler told about an order has to be able to find it. With every optional limit disabled
  // `Runner::persist_reservation` writes no working row, so nothing else would put the order in
  // the view, and a strategy would be told about an order it could neither see nor withdraw.
  // Installing once for the batch is not enough either, because a handler answering the first
  // update may place or cancel, which invalidates the picture the second one reads.
  //
  // ## What a handler's own order does
  //
  // It enters the queue behind this observation and is reported at the *next* boundary, never
  // within this one, so a strategy cannot drive itself round a loop here. An order placed by
  // `on_order_update` during `finish` has no later boundary and is not reported at all.
  void publish_order_updates() {
    if (result_.halted_) {
      // Nothing runs after a refusal, for the reason `feed` documents: a handler called here would
      // decide on a replay that has stopped being able to cost what it asks for.
      return;
    }
    if constexpr (!strategy::strategy_detail::declares_on_order_update<Strategy>) {
      // **No handler, no updates.** An update would reach no code: dispatching it is a no-op and the
      // settlement after it has no instruction to settle. The rows, the comparison and the installs
      // around it are skipped; the release of deferred targets is not, because it answers the passes
      // before this point, not the updates.
      settle_deferred();
      return;
    } else {
      publish_to_handler();
    }
  }

  // The part of `publish_order_updates` a strategy declaring `on_order_update` needs.
  void publish_to_handler() {
    // Nothing queued and nothing tracked: no order can have changed.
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
      // **Re-checked against the queue immediately before it is dispatched, not only when the batch
      // was observed.** A handler answering the first update of a batch can cancel a *different*
      // order in the same batch, and the event captured for that order is then a statement about an
      // order that no longer exists -- the portfolio installed below would correctly omit it while
      // the event announced it, which is exactly the contradiction the install exists to prevent.
      //
      // Checked on the state as well as the reference, because a handler can also replace an order
      // with another carrying the same one.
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
    // **Once, after the whole batch.** Every pass that can withdraw a stop -- the bar's, the phase's,
    // the fills' and these updates' -- ends here, so the strategy has answered every update before a
    // fallback is released; releasing after each pass let a later update's instruction arrive after
    // the fallback had already been queued. The live path waits for a whole listing the same way.
    settle_deferred();
  }

  // Returns the queued order `update` describes, if it is still outstanding in that same state.
  //
  // Matched on the reference and then on the observable state, so an order withdrawn or amended
  // since the batch was observed is not announced as it stood.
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

  // Drops every slot's pointers into the context if it was replaced since they were taken. Called right before
  // they are used, since any handler (`on_bars`, `on_phase`, `on_fill`, ...) can move another context into it.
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

  // Sets the bar's close as its instrument's last price, through the slot once the context's entry is known.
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

  void install_portfolio() {
    // The value a weight is sized against: the ledger's equity in the replay's currency at the
    // latest marks, which is what the equity curve records. Cleared when that total does not fit,
    // so a weight is refused on such a bar rather than sized against the previous one.
    if (const auto equity = ledger_.equity()) {
      runner_.set_portfolio_value(Money{*equity, config_.currency_});
    } else {
      runner_.clear_portfolio_value();
    }
    using Access = runner::context_detail::PortfolioAccess;
    auto& context = runner_.context();
    const auto& queued = runner_.executor().queued();
    // **Built whole once, then kept up to date in place**, so a callback costs what changed rather than a
    // copy of every position. Afterwards the portfolio is what a fresh snapshot with a row per queued order
    // would be. Built whole on the first install and after anything replaced the portfolio outright
    // (`Context::set_portfolio`); otherwise the ledger rewrites the lots it changed and the cash, and the
    // working rows are brought up to date when the queue gained or lost an order or a runner edited them in
    // place (`Runner::persist_reservation`), and rebuilt when reference data (a row's currency) changed. What was
    // seen is acknowledged only once everything is in, so the next install finishes what one that threw left
    // undone.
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
      // A runner's reservation follows an order the queue accepted, so today the queue's count moves with it;
      // the runner's own count is checked too, so a reservation written without a new order is not kept.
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
      // `update` set the buying power back to the cash, so every open buy is taken out again; a market
      // buy is valued at the last price, which moves.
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
    // A test build's check (the tests define the macro as their comparison): the portfolio as kept against
    // the one the replay used to build from scratch, and the running equity against the full sum.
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

  // Brings the working rows up to date with the queue, in place, at the cost of what changed.
  //
  // The queue keeps its order and takes a new order only at its end; the rows this replay built lead the list in
  // that order, and a runner's reservations (`reserved_`) follow them. So a row whose order is still queued is
  // kept, the others and the reservations are dropped, and rows are built only for the orders queued since. An
  // install that threw partway left a prefix of this, which the next one completes the same way.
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

  // Returns the working-order row for an outstanding replay order.
  //
  // `reserved_` stays false, unlike a runner's own reservation. The flag distinguishes this
  // library's arithmetic from what a broker reported, and in a replay the engine *is* the broker:
  // this row is the listing. The one consequence worth stating is that
  // `strategy::SellableConventionProbe`, which reads unreserved rows as evidence about a broker's
  // convention, will read these -- and a replay's sellable figure is a model that never moves, so
  // the probe reports what the simulator does rather than what a broker does.
  WorkingOrder<Tag> working_row(const QueuedOrder<Tag>& entry) const {
    WorkingOrder<Tag> row;
    row.ref_ = entry.ref_;
    // **The replay is this order's broker, so it is the thing that issued the number.** A row left
    // with an empty `order_id_` is an order a reader cannot name, which a live row never is; the
    // reference's primary part is the only identifier a replay has, and it is already monotone and
    // stable for as long as the order is outstanding. Nothing in the library matched a replay
    // working row on this field while it was empty, so filling it changes no existing decision.
    row.order_.order_id_ = entry.ref_.primary_;
    row.order_.instrument_ = entry.order_.instrument_;
    row.order_.side_ = entry.order_.side_;
    row.order_.type_ = entry.order_.type_;
    row.order_.time_in_force_ = entry.order_.time_in_force_;
    row.order_.session_ = entry.order_.session_;
    row.order_.venue_ = entry.order_.venue_;
    row.order_.price_ = entry.order_.price_;
    // A stop's trigger, as a live listing reports it -- released or not, since neither broker's
    // listing says which.
    row.order_.trigger_price_ = entry.order_.trigger_price_;
    row.order_.quantity_ = entry.order_.quantity_;
    row.order_.currency_ = currency_for(entry.order_.instrument_);
    // Open, and nothing filled: the bar model fills an order whole or not at all, so a row that exists
    // has traded nothing. A book model fills in part; the row then shows the filled quantity, and the remainder
    // can be amended.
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

  // Takes what an outstanding buy has committed out of the buying power the replay models.
  //
  // **Rows alone do not fix `enforce_buying_power_`**, which reads the scalar and not the orders.
  // `ReplayLedger::snapshot` builds buying power from ledger cash, and that cash has not paid for
  // anything still resting -- so with a hundred of cash, a resting buy costing a hundred, and a
  // second buy costing a hundred in another instrument, the second passes and both can still fill.
  //
  // Valued at the order's own price, else the last close, which is the same estimate the guard
  // checked the order against — and it is an **estimate**, not a bound. A limit buy cannot fill
  // above its limit, so for those the commitment is at least the eventual spend before costs. A
  // market order has no stated price at all: it fills where the next bar opens, and slippage and
  // commission are both outside this figure, so the real spend can exceed what was committed. An
  // order that can be valued by neither route is left uncommitted rather than guessed at.
  //
  // **Scoped to the limit, exactly as `Runner::reserve` is.**
  // `buying_power_in()` is a public figure a strategy is free to size its next order from, so
  // lowering it for a caller who never enabled the check would change how their strategy sizes --
  // a behaviour change well past enforcing a ceiling, and the reason the runner passes `spends`
  // rather than always debiting. It also keeps `ReportCaveats::buying_power_is_ledger_cash` true
  // for every replay that does not ask for the check.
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

  // Both read the reference data in place; use the result at once (`Context::find_instrument`).
  const Currency& currency_for(const InstrumentId& instrument) const {
    const auto* reference = runner_.context().find_instrument(instrument);
    return reference != nullptr ? reference->currency_ : config_.currency_;
  }

  const PriceRule& rule_for(const InstrumentId& instrument) const {
    const auto* reference = runner_.context().find_instrument(instrument);
    return reference != nullptr ? reference->price_rule_ : unknown_rule_;
  }

  // Collects what a runner pass reported, so a replay ends with the whole picture.
  template <typename Report>
  void drain_reports(const Report& report) {
    // Every pass that can place ends here, so each new order is stamped with its instrument's price as it was
    // decided; only a market-price rule reads it.
    if constexpr (fills_books) {
      // And with its arrival, under a book model.
      runner_.executor().stamp_arrivals(fills_.latency());
    } else if (fills_.has_market_price_rule()) {
      runner_.executor().stamp_decision_prices([this](const InstrumentId& id) {
        return std::make_pair(runner_.context().last_price(id), slot_for(id).priced_at_);
      });
    }
    collect(report);
  }

  // Adds a pass's refusals to the result.
  template <typename Report>
  void collect(const Report& report) {
    for (const auto& rejection : report.rejected_) {
      result_.rejected_.push_back(rejection);
    }
    for (const auto& refusal : report.refused_) {
      result_.refused_.push_back(refusal);
    }
  }

  // Settles a target the runner deferred behind a stop, once this replay has withdrawn the stop and
  // the strategy has answered every update of the batch. Called only from `publish_order_updates`.
  //
  // **A replay's withdrawal is synchronous**: `QueueingExecutor::cancel` removes the stop from the
  // queue before the pass that asked for it returns. Waiting for the next bar's portfolio to show that
  // would place the flatten a bar late and fill it two bars late -- a delay the live path, whose
  // cancellation can be confirmed between bars, does not have. So after every pass the replay shows
  // the runner its book as it now stands and lets it release from that one snapshot: this ledger is the
  // broker, so the stop's absence and the holding after it are known together. See
  // `Runner::retry_deferred_on_one_snapshot`. An order placed here waits for the next bar like any
  // other, which is the lookahead rule.
  void settle_deferred() {
    if (runner_.deferred_targets().empty()) {
      return;
    }
    install_portfolio();
    collect(runner_.retry_deferred_on_one_snapshot());
  }

  // What is left of an order to fill: its quantity less what filled (the quantity itself while nothing has), or
  // nothing if the arithmetic does not fit.
  static std::optional<Decimal64> remaining_of(const QueuedOrder<Tag>& entry) {
    if (entry.filled_.coefficient() == 0) {
      return entry.order_.quantity_;
    }
    return decimal_subtract(entry.order_.quantity_, entry.filled_);
  }

  // The later of the last book's and the last trade's instants: a bar or a record at or before it, and a quote or a
  // book earlier than it, are refused.
  std::optional<std::chrono::system_clock::time_point> latest_book_or_trade() const {
    if constexpr (fills_books) {
      if (book_.latest_trade_at_ && (!latest_book_at_ || *latest_book_at_ < *book_.latest_trade_at_)) {
        return book_.latest_trade_at_;
      }
    }
    return latest_book_at_;
  }

  // Refuses every event after a fill notification threw: the strategy was not told of a fill the books hold.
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

  // Under a book model, the answer the phase at `at` is derived from: its date's resolved answer, never the event's own
  // argument. Under the bar model, the event's own.
  std::optional<bool> phase_answer(std::chrono::system_clock::time_point at, std::optional<bool> trading_day) {
    if constexpr (fills_books) {
      static_cast<void>(trading_day);
      return resolved_answer(clock_.session().local_date(at), false);
    } else {
      static_cast<void>(at);
      return trading_day;
    }
  }

  // A date's resolved answer: the answer kept for it, else the calendar where it covers the date, else none. With
  // `keep`, for an order decision, a calendar answer is kept from then on, so a later explicit answer contradicting it is
  // refused.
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

  // Under a book model, refuses before anything changes a traded event earlier than the latest one fed (one session
  // clock), or one whose answer contradicts the answer kept for its date.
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

  // Under a book model, records a traded event once its checks passed: its date's answer, the session clock, and the
  // arrival of orders placed since (those placed before trading started arrive the latency after this first event).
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

  // Refuses a book or trade on a tape the route cannot use, or on another tape than its key's first.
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

  // Moves the clock, `Context::now()`, the decision instant and the phase to the book or trade being fed, once, before
  // the first thing it changes (calling `on_phase` on a change).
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

  // At a traded event at `at`: gives every order that has arrived and has no session its session, the first date from
  // its arrival answered as trading (one answered by nothing withdraws it), and withdraws every order whose session has
  // ended. With `move_clock`, the clock then moves to the event, after every change.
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

  // A book's steps under a book model, after the event boundary: sessions and expiry, the key's book replaced, the
  // orders that arrived before it matched, then the store or `on_depth`.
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

  // A gap on a key: nothing matches and no trade spends until a fresh matchable book; what its takers took is cleared
  // and its queues are kept as they were.
  static void drop_book(KeyBook& key) noexcept {
    key.book_.reset();
    key.taken_bids_.clear();
    key.taken_asks_.clear();
  }

  // Drops the references of orders no longer queued from a level.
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

  // At a new matchable book: drops emptied levels and caps the size ahead at each remaining level at what the book shows.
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

  // The place of the level an order on `side` at `price` joins, created if new; when no order of ours is left there, its
  // size ahead is what `book` shows at the price. Room is reserved for one more reference, so the join cannot fail.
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

  // The order's state at its first matchable book, when it ends there: met, and withdrawn.
  template <bool Books = fills_books, std::enable_if_t<Books, int> = 0>
  void withdraw_met(const OrderRef<Tag>& ref) {
    runner_.executor().meet_book(ref);
    ++book_.met_;
    runner_.executor().withdraw(ref);
  }

  // Matches every order on the key that arrived before the book at `at`, of the book's session, and has met no
  // matchable book, in arrival then placement order.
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

  // One order at its first matchable book: a marketable one walks the levels, a non-marketable `DAY` limit joins its
  // level's queue, and any other is withdrawn.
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
    // Nothing left to take (a one-sided book, or levels earlier takers emptied): a `DAY` limit joins, any other order
    // is withdrawn; no batch is committed.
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

  // Spends a continuous trade's quantity once on the resting orders of the side it could have traded with: first those
  // strictly through its price, best price first, then the size ahead at its price, then ours there, oldest first.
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
      // The clock moves before the first fill or queue advance; `on_phase` may have withdrawn an order, so the plan is
      // made again.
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

  // A replay halt for arithmetic that does not fit.
  static BrokerError not_representable(std::string message) {
    BrokerError error;
    error.category_ = ErrorCategory::INVALID_ARGUMENT;
    error.reached_broker_ = false;
    error.broker_code_ = "execution_not_representable";
    error.message_ = std::move(message);
    return error;
  }

  // Halts the replay, clearing the queue.
  void halt(BrokerError error) {
    result_.halted_ = std::move(error);
    abort_queue();
  }

  // Books an execution in a copy of the run's ledger, as `book_run` books it in the run.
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

  // Commits one batch of executions on `instrument` at `at`, one leg or many, then notifies.
  //
  // Every leg is costed and applied to a copy of the replay's ledger and, with a run budget, of the run's; a refusal
  // halts the replay with nothing booked and no fill notification. Then, with nothing left that can throw, the copies
  // move in, the executions are appended, and `finalize` sets the orders' state. Only then does `on_fill` run, per leg.
  // A throw from the commit to the last notification latches the replay: every later `feed` and `finish` throws. The
  // latch stays set after the batch, through the order updates and the handler of the book or trade that filled; the
  // feed clears it once they returned.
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
    ReplayLedger ledger(ledger_);
    auto run = runner::runner_detail::ReplayAccess::run_copy(runner_);
    std::vector<Execution> executions;
    executions.reserve(legs.size());
    std::vector<bool> partial;
    partial.reserve(legs.size());
    // What each order has filled so far in the batch, for the partial count.
    std::vector<std::pair<const OrderRef<Tag>*, Decimal64>> filled;
    // The lowest cash any leg left, in the report's currency, published only if the batch commits.
    std::optional<Decimal64> low;
    for (const auto& leg : legs) {
      const auto* entry = executor.find(leg.ref_);
      auto decision = fills_.costs().execute(entry->order_, leg.quantity_, leg.price_, at, charge_date);
      if (decision.costing_error_) {
        halt(std::move(*decision.costing_error_));
        return;
      }
      auto& execution = *decision.execution_;
      execution.currency_ = currency_for(instrument);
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
    // The points before the fill: a pending period's, else an opening point when the curve has none.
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

  // Under `EquityCurve::PER_PERIOD`, the pending period's point, before a book or trade fills: a period's point never
  // includes a later fill.
  template <bool Books = fills_books, std::enable_if_t<Books, int> = 0>
  void flush_period_point() {
    if (period_point_) {
      record_point(*period_point_);
    }
  }

  // When the curve has no point yet at a book or trade's first fill, an opening point at the starting equity at that
  // instant, before the fill; the point after it carries no return.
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

  // Orders the replay accepted that never met a matchable book.
  template <bool Books = fills_books, std::enable_if_t<Books, int> = 0>
  void count_orders_without_book() {
    result_.orders_without_book_ = static_cast<std::size_t>(runner_.executor().issued() - book_.met_);
  }

  ReplayConfig config_;
  Fills fills_;
  ReplayLedger ledger_;
  ReplayClock clock_;
  Runner runner_;
  // Turns this replay's own working listing into `on_order_update` events; unused for a strategy without one.
  runner::OrderUpdateWatch<Tag> updates_;
  ReplayResult result_;
  // Whether a bar since the last equity point went unvalued, so the next point carries no return.
  bool equity_gap_{false};
  // Each instrument's slot (`InstrumentSlot`), and the context's replacement count its pointers belong to.
  std::unordered_map<InstrumentId, InstrumentSlot, id_detail::InstrumentIdHash> slots_;
  std::uint64_t slots_context_{0};
  // Under `EquityCurve::PER_PERIOD`, the period end of the last bar marked, whose point is recorded when a bar of
  // a different period end arrives or the replay finishes.
  std::optional<std::chrono::system_clock::time_point> period_point_;
  // The rule for an instrument without reference data, kept so `rule_for` can return it by reference.
  PriceRule unknown_rule_{PriceRule::unknown("no reference data supplied to the replay")};
  // What `install_portfolio` last saw: whether it installed at all, the context's counts of replacements,
  // runner edits and reference-data changes, and the queue's count of changes.
  bool installed_{false};
  std::uint64_t replacements_seen_{0};
  std::uint64_t edits_seen_{0};
  std::uint64_t references_seen_{0};
  std::uint64_t queue_seen_{0};
  // The interval and period end of the previous bar, which is all `ReplayClock::contiguous` reads of it.
  std::optional<std::pair<BarInterval, std::chrono::system_clock::time_point>> previous_;
  // For a strategy declaring `on_bars`: the bars of the period not yet delivered, and the period end of
  // the last one delivered. A later bar may not join a delivered period, so nothing is decided twice.
  strategy::slice_detail::Bucket pending_;
  std::optional<std::chrono::system_clock::time_point> delivered_through_;
  // When the last record fed became known; a bar that ended before it is refused.
  std::optional<std::chrono::system_clock::time_point> latest_record_at_;
  // When the last book fed was received; a bar ending at or before it, a record known at or before it and a quote
  // earlier than it are refused.
  std::optional<std::chrono::system_clock::time_point> latest_book_at_;
  // The greatest quote time and bar period end accepted (history included), which a book may not be earlier than;
  // `previous_` is the last bar's, in feed order, for the gap count.
  std::optional<std::chrono::system_clock::time_point> latest_quote_at_;
  std::optional<std::chrono::system_clock::time_point> max_bar_end_;
  // Whether history ended (`finish_history`, or a traded event), after which an event before `trade_from_` is refused.
  bool history_over_{false};
  // Under a book model, its state; under the bar model, an empty member.
  std::conditional_t<fills_books, BookState, NoBookState> book_;
  // Whether a book or a seed was fed, and each instrument's seed (a book before `trade_from_`) until a book for it is.
  bool books_fed_{false};
  std::unordered_map<InstrumentId, DepthSnapshot, id_detail::InstrumentIdHash> seeds_;
};

} // namespace backtest
} // namespace algotradelib
