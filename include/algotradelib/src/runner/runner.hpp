#pragma once

#include "./context.hpp"
#include "./dispatch.hpp"
#include "./execution.hpp"
#include "./journal.hpp"
#include "./run_ledger.hpp"

#include "../strategy/reconcile.hpp"
#include "../strategy/risk.hpp"
#include "../strategy/sellable_convention.hpp"

#include <algotradelib/core>

#include <algorithm>
#include <cstddef>
#include <exception>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace algotradelib {
namespace runner {

namespace runner_detail {

/** @brief Whether `Executor` can ask the broker what may be sold of an instrument (`sellable_quantity`). */
template <typename Executor, typename = void>
struct fills_sellable : std::false_type {};

template <typename Executor>
struct fills_sellable<
  Executor, std::void_t<decltype(std::declval<Executor&>().sellable_quantity(std::declval<const InstrumentId&>()))>
> : std::true_type {};

/** @brief Whether `Executor` states what its sellable answer is evidence of; one that does not establishes nothing. */
template <typename Executor, typename = void>
struct states_sellable_basis : std::false_type {};

template <typename Executor>
struct states_sellable_basis<Executor, std::void_t<decltype(Executor::sellable_inquiry_basis())>> : std::true_type {};

/** @brief What `Executor`'s sellable answer is evidence of, or an unestablished basis. */
template <typename Executor>
constexpr SellableBasis sellable_inquiry_basis_of() {
  if constexpr (states_sellable_basis<Executor>::value) {
    return Executor::sellable_inquiry_basis();
  } else {
    return SellableBasis{};
  }
}

/** @brief Whether `Executor` reports the reference of the order it just sent (`last_ref`). */
template <typename Executor, typename = void>
struct reports_last_ref : std::false_type {};

template <typename Executor>
struct reports_last_ref<Executor, std::void_t<decltype(std::declval<const Executor&>().last_ref())>> : std::true_type {
};

/** @brief Whether `Executor` decides the venue of an order that names none (`requested_route`). */
template <typename Executor, typename = void>
struct resolves_route : std::false_type {};

template <typename Executor>
struct resolves_route<
  Executor, std::void_t<decltype(std::declval<const Executor&>().requested_route(Venue::UNSPECIFIED))>
> : std::true_type {};

/**
 * @brief Whether `Executor` states why the last instruction failed (`last_error()`, a `std::optional<BrokerError>`).
 */
template <typename Executor, typename = void>
struct states_last_error : std::false_type {};

template <typename Executor>
struct states_last_error<
  Executor,
  std::enable_if_t<
    std::is_same_v<std::decay_t<decltype(std::declval<const Executor&>().last_error())>, std::optional<BrokerError>>
  >
> : std::true_type {};

/** @brief Whether `Executor` journals what it sends, as `JournalingExecutor` does. */
template <typename Executor, typename = void>
struct journals : std::false_type {};

template <typename Executor>
struct journals<Executor, std::void_t<decltype(std::declval<const Executor&>().journal_failures())>> : std::true_type {
};

/** @brief Whether `Executor` can serialize orders: it takes an order's baseline, and has `last_entry` and `record`. */
template <typename Executor, typename = void>
struct serializes : std::false_type {};

template <typename Executor>
struct serializes<
  Executor,
  std::void_t<
    decltype(std::declval<Executor&>().place(
      std::declval<const strategy::PlannedOrder&>(), std::optional<Decimal64>{}
    )),
    decltype(std::declval<const Executor&>().last_entry()),
    decltype(std::declval<Executor&>().record(std::declval<JournalEntry&>()))
  >
> : std::true_type {};

/** @brief Whether `Executor` can keep a run budget's records in its journal (`set_run`, `next_run_id`). */
template <typename Executor, typename = void>
struct can_journal_run : std::false_type {};

template <typename Executor>
struct can_journal_run<
  Executor,
  std::void_t<
    decltype(std::declval<Executor&>().set_run(std::string())), decltype(std::declval<Executor&>().next_run_id())
  >
> : std::true_type {};

/** @brief `Caps::has_base_fee`, or false where `Caps` does not declare it. */
template <typename Caps, typename = void>
struct takes_base_fee : std::false_type {};

template <typename Caps>
struct takes_base_fee<Caps, std::void_t<decltype(Caps::has_base_fee)>> : std::bool_constant<Caps::has_base_fee> {};

/** @brief Whether `Executor` takes an order's settlement with its closing line (`record`). */
template <typename Executor, typename = void>
struct records_settlement : std::false_type {};

template <typename Executor>
struct records_settlement<
  Executor,
  std::void_t<decltype(std::declval<Executor&>().record(
    std::declval<JournalEntry&>(), std::declval<const OrderSettlement&>()
  ))>
> : std::true_type {};

/** @brief Whether `Executor` sends a market buy by amount, with the baseline (`JournalingExecutor`). */
template <typename Executor, typename = void>
struct places_amounts : std::false_type {};

template <typename Executor>
struct places_amounts<
  Executor,
  std::void_t<decltype(std::declval<Executor&>().place(
    std::declval<const strategy::PlannedOrder&>(), std::optional<Decimal64>{},
    std::declval<const strategy::AmountIntent&>()
  ))>
> : std::true_type {};

/** @brief What an owed order keeps where a buy's fee can come out of what it bought; empty elsewhere. */
template <bool BaseFee>
struct BaseFeeState {
  struct Settled {
    /** @brief What the history row that settled the order said. */
    OrderSettlement row_;
    /** @brief What holdings must show of a buy whose fee was taken in the coin. */
    std::optional<Decimal64> net_;
  };
  /** @brief Set once a history row settles the order. */
  std::shared_ptr<const Settled> settled_by_;
  /** @brief Whether the history is asked for the order at once. */
  bool early_read_{false};
  /** @brief How often it was asked for early. */
  int early_reads_{0};

  /**
   * @brief Takes what an ended row said.
   *
   * Returns `false`, changing nothing, while a buy's fee is not stated, or, with `why` set, when it cannot be right.
   */
  bool settle(const OrderSnapshot& row, std::string_view base, std::string& why) {
    const auto& filled = row.execution_.filled_quantity_;
    const auto& fee = row.execution_.commission_;
    std::optional<Decimal64> net;
    if (row.side_ == OrderSide::BUY && filled.coefficient() != 0) {
      if (!fee) {
        return false;
      }
      if (fee->currency_.str() == base) {
        net = decimal_subtract(filled, fee->amount_);
        if (!net || net->coefficient() < 0 || fee->amount_.coefficient() < 0) {
          why = "its history row reports a fee of " + fee->amount_.str() + " " + fee->currency_.str() + " on " +
            filled.str() + " bought";
          return false;
        }
      }
    }
    settled_by_ =
      std::make_shared<const Settled>(Settled{OrderSettlement{filled, row.execution_.filled_amount_, fee}, net});
    return true;
  }
};

template <>
struct BaseFeeState<false> {};

/** @brief Whether an owed order was sent by amount, so that its quantity is an estimate. */
template <bool Amounts>
struct AmountState {
  bool sent_{false};
};

template <>
struct AmountState<false> {
  static constexpr bool sent_{false};
};

/** @brief Whether an order by amount still waits for its own ended row. */
template <typename Entry>
constexpr bool awaits_own_row(const Entry& entry) noexcept {
  return entry.by_amount_.sent_ && !entry.settled_;
}

using OrderOrAmount = std::variant<strategy::OrderIntent, strategy::AmountIntent>;
/** @brief The instrument of an intent kept for later. */
inline const InstrumentId& instrument_of(const strategy::OrderIntent& intent) {
  return intent.instrument();
}
inline const InstrumentId& instrument_of(const strategy::AmountIntent& intent) {
  return intent.instrument_;
}
inline const InstrumentId& instrument_of(const OrderOrAmount& kept) {
  const auto* order = std::get_if<strategy::OrderIntent>(&kept);
  return order != nullptr ? order->instrument() : std::get<strategy::AmountIntent>(kept).instrument_;
}

/** @brief The order intent kept, or null for an amount. */
inline const strategy::OrderIntent* order_of(const strategy::OrderIntent& intent) {
  return &intent;
}
inline const strategy::OrderIntent* order_of(const OrderOrAmount& kept) {
  return std::get_if<strategy::OrderIntent>(&kept);
}

/** @brief What holdings must show of an order: its expected fill, less a fee taken from it. */
template <typename Entry>
const Decimal64& expected_in_holdings(const Entry& entry) {
  if constexpr (std::is_base_of_v<BaseFeeState<true>, Entry>) {
    if (entry.settled_by_ && entry.settled_by_->net_) {
      return *entry.settled_by_->net_;
    }
  }
  return entry.expected_;
}

/** @brief How a replay books its executions in a budgeted runner's run. */
struct ReplayAccess;

} // namespace runner_detail

/**
 * @brief A cancellation a hold refused (nothing was sent), and which hold.
 * @tparam BrokerTag The broker tag.
 */
template <typename BrokerTag>
struct RefusedCancel {
  /** @brief The order that was to be cancelled. */
  OrderRef<BrokerTag> ref_;
  /** @brief The hold that stopped it. */
  strategy::HaltReason reason_{strategy::HaltReason::OPERATOR};
};

/**
 * @brief A cancellation that was refused, by the broker or before it was sent.
 * @tparam BrokerTag The broker tag.
 */
template <typename BrokerTag>
struct RejectedCancel {
  /** @brief The order that was to be cancelled. */
  OrderRef<BrokerTag> ref_;
  /**
   * @brief `true` if the broker refused it; `false` if it was refused before sending (by the binding,
   *   or by a serialized runner for a row whose reference the broker did not issue).
   */
  bool by_broker_{true};
};

/**
 * @brief What one runner pass decided and did, sorted by outcome (returned by `Runner::feed`).
 *
 * The buckets list outcomes of orders, cancellations and plans, not one entry per instruction: a
 * target already met adds nothing, and one target can produce several orders and cancellations.
 *
 * @tparam BrokerTag The broker tag.
 */
template <typename BrokerTag>
struct DryRunReport {
  /** @brief Orders that passed every check and were sent (in a dry run, would have been). */
  std::vector<strategy::PlannedOrder> would_place_;
  /**
   * @brief Cancellations the broker accepted.
   *
   * Accepted is not done: cancellation is asynchronous, so the order may still be working (or fill)
   * until a listing says otherwise. Every other cancellation outcome has its own bucket.
   */
  std::vector<OrderRef<BrokerTag>> would_cancel_;
  /**
   * @brief Instructions not placed: reconciliation could not build them, the broker refused them
   *   (`BROKER_REFUSED`), or the binding refused to send them (`BINDING_REFUSED`).
   *
   * In each case the order does not exist and nothing needs reconciling.
   */
  std::vector<strategy::Rejection> rejected_;
  /** @brief Instructions the risk guard refused (a limit or a hold). */
  std::vector<strategy::GuardRejection> refused_;
  /**
   * @brief Orders held back because an earlier order on the instrument has an unknown outcome
   *   (`RECONCILE_REQUIRED`) or, in a serialized runner, is not yet accounted for
   *   (`AWAITING_CONFIRMATION`); a serialized runner keeps the target and plans it again at a later
   *   holdings read.
   */
  std::vector<WithheldOrder> withheld_;
  /**
   * @brief Whole plans (cancellations and placements) held back before any part was sent; see
   *   `WithheldPlanReason`.
   */
  std::vector<WithheldPlan<BrokerTag>> withheld_plans_;
  /**
   * @brief Orders whose outcome is unknown (`SendOutcome::INDETERMINATE`, which at KIS, Toss and
   *   Kiwoom includes most of the broker's own refusals); the instrument now needs reconciling.
   */
  std::vector<strategy::PlannedOrder> indeterminate_;
  /**
   * @brief Cancellations that were refused, by the broker or the binding.
   *
   * The order may still be working, or may have just filled (a common reason to refuse).
   */
  std::vector<RejectedCancel<BrokerTag>> rejected_cancel_;
  /** @brief Cancellations with an unknown outcome; the order may or may not still rest. */
  std::vector<OrderRef<BrokerTag>> indeterminate_cancel_;
  /** @brief Cancellations naming an order the portfolio does not list; not sent. */
  std::vector<OrderRef<BrokerTag>> unresolved_cancel_;
  /**
   * @brief Orders not sent because local machinery was unavailable (`SendOutcome::UNAVAILABLE`, such
   *   as a failed journal write); the runner stops sending.
   */
  std::vector<WithheldOrder> unavailable_;
  /** @brief Cancellations not sent because local machinery was unavailable. */
  std::vector<OrderRef<BrokerTag>> unavailable_cancel_;
  /**
   * @brief Cancellations refused by a hold that blocks withdrawals (`OPERATOR`, `STOPPING`; see
   *   `strategy::halt_blocks`).
   *
   * A hold that only means data is missing (such as `PORTFOLIO_STALE`) does not refuse a named
   * cancellation; `LOCAL_FAILURE` puts it in `unavailable_cancel_` instead.
   */
  std::vector<RefusedCancel<BrokerTag>> refused_cancel_;
  /** @brief Lines the strategy logged during the pass. */
  std::vector<std::string> log_;

  /**
   * @brief Tests whether the pass did nothing at all.
   * @return `true` if every bucket except `log_` is empty.
   */
  bool quiet() const noexcept {
    return would_place_.empty() && would_cancel_.empty() && rejected_.empty() && refused_.empty() &&
      withheld_.empty() && withheld_plans_.empty() && indeterminate_.empty() && unresolved_cancel_.empty() &&
      unavailable_.empty() && unavailable_cancel_.empty() && refused_cancel_.empty() && indeterminate_cancel_.empty() &&
      rejected_cancel_.empty();
  }
};

/** @brief The broker tag of a dry run, whose order references reach no broker. */
struct DryTag {
  /** @brief The name an order reference prints: `"dryrun"`. */
  static constexpr std::string_view name = "dryrun";
};

/**
 * @brief Runs one strategy: feeds it events, reconciles what it asks for, checks the risk limits,
 *   and sends through an executor.
 *
 * The same class serves a dry run (the default `RecordingExecutor`, which sends nothing), a live
 * session (`live::SessionExecutor`) and a backtest (`backtest::QueueingExecutor`). Feed events with
 * `feed`; each call runs the matching handler and returns a `DryRunReport` of what it decided. A
 * live program usually drives it through `runner::PollingLoop`.
 *
 * A dry-run program contains no broker or network code: this header includes none.
 *
 * @tparam Strategy The strategy type, held by value (read its state with `strategy()`).
 * @tparam CapsType The broker capabilities the strategy sees.
 * @tparam BrokerTag The broker tag of order references.
 * @tparam Executor Where instructions are sent.
 */
template <
  typename Strategy, typename CapsType = strategy::NoCaps, typename BrokerTag = DryTag,
  typename Executor = RecordingExecutor<DryTag>
>
class Runner {
public:
  /** @brief The broker tag (`DryTag` for a dry run). */
  using Tag = BrokerTag;
  /** @brief The context type handed to the strategy's handlers. */
  using Context = runner::Context<
    BrokerTag, CapsType, caps_detail::takes_amounts<CapsType>::value && strategy::sends_amounts_v<Strategy>
  >;
  /** @brief What one `feed` returns. */
  using Report = DryRunReport<BrokerTag>;
  /** @brief One request the strategy queued. */
  using Queued = typename Context::Queued;

  ATL_ASSERT_STRATEGY(Strategy, Context);

  /** @brief The record type `on_data` takes (the strategy's `data_type`); a placeholder for a strategy without it. */
  using DataRecord = strategy::strategy_detail::data_record_t<Strategy>;

  /** @brief `true` when the strategy declares `on_data`, so records may be fed (`feed(const DataEvent&)`). */
  static constexpr bool takes_records = strategy::strategy_detail::declares_on_data<Strategy>;

  /**
   * @brief `true` when this runner sends to a broker and the strategy defines `on_fill`, which then
   *   never fires (no shipped live source produces fills).
   *
   * Nothing is refused; `PollingLoop` puts a note in its report. A program that feeds `Fill` events
   * itself does reach `on_fill`.
   */
  static constexpr bool on_fill_never_fires =
    runner_detail::sends_to_a_broker<Executor>::value && strategy::strategy_detail::declares_on_fill<Strategy>;

  /**
   * @brief `true` when the strategy declares `on_bars`: bars are then fed with `record` and delivered with
   *   `feed(const strategy::BarSlice&)` (or `feed_warmup` of one), and the single-bar `feed` and
   *   `feed_warmup` do not compile.
   */
  static constexpr bool takes_bar_slices = strategy::strategy_detail::declares_on_bars<Strategy>;

  /**
   * @brief `true` unless the strategy declares `static constexpr bool reads_bar_history = false;`. When
   *   `false` this runner keeps no bar history: `context().bars()` throws `std::logic_error`, and each bar
   *   fed is still refused unless later than its series' last.
   */
  static constexpr bool records_bar_history = strategy::strategy_detail::reads_bar_history<Strategy>;

  /**
   * @brief `true` when the strategy declares `static constexpr bool reads_top_of_book = true;`
   *   (`strategy::reads_top_of_book_v`). The live bar overloads of `feed` then throw `std::logic_error` until
   *   `expect_books` or `allow_undefined_book` is called.
   */
  static constexpr bool reads_top_of_book = strategy::reads_top_of_book_v<Strategy>;

  /**
   * @brief `true` when this runner keeps each order it sends in `Portfolio::working_` until a broker
   *   listing accounts for it: a live runner whose broker lists working orders (every shipped
   *   binding).
   *
   * `PollingLoop` then requires the working-order poll (see `PollSchedule::working_orders_`).
   */
  static constexpr bool keeps_sent_orders_until_listed =
    runner_detail::sends_to_a_broker<Executor>::value && CapsType::has_working_orders;

  /**
   * @brief `true` when this runner journals what it sends to a broker (a `JournalingExecutor`), which
   *   makes it serialized unless `allow_overlapping_orders` is called; see `serialized`.
   */
  static constexpr bool journals_to_a_broker =
    runner_detail::sends_to_a_broker<Executor>::value && runner_detail::journals<Executor>::value;

  /**
   * @brief `true` when a buy's fee can be taken from what it bought (`BrokerCaps::has_base_fee`; `false` for a
   *   capability set without it). A serialized runner then accounts for such a buy by what it filled less the fee
   *   its history row states; an overlapping one leaves it owed.
   */
  static constexpr bool has_base_fee = runner_detail::takes_base_fee<CapsType>::value;

  /**
   * @brief `true` when an `AmountIntent` can be sent as an amount: the strategy declares it
   *   (`strategy::sends_amounts_v`) and the broker takes one (`BrokerCaps::has_amount_order`).
   *
   * Only a serialized runner sends one to a broker; any other that reaches a broker refuses it
   * (`RejectReason::BINDING_REFUSED`), and one that reaches none places its estimated quantity.
   */
  static constexpr bool sends_amounts =
    caps_detail::takes_amounts<CapsType>::value && strategy::sends_amounts_v<Strategy>;

  /**
   * @brief Constructs a runner.
   * @param strategy The strategy.
   * @param limits The risk limits.
   * @param series_capacity How many trailing bars each cached series keeps; must be positive, or the first
   *   bar fed throws `std::invalid_argument`.
   *   Unused when `records_bar_history` is `false`.
   * @param executor Where instructions are sent.
   * @throws std::invalid_argument With `RiskLimits::run_budget_` set, if the budget is not positive,
   *   `RiskLimits::run_fees_` is absent or states a negative rate or minimum, or the executor sends to a broker
   *   and the runner cannot keep its run in a journal (a `JournalingExecutor` over a broker that lists working
   *   orders can). Such a runner opens its run in `runner::recover_runner`; any other opens it here.
   */
  explicit Runner(
    Strategy strategy = {}, strategy::RiskLimits limits = {}, std::size_t series_capacity = 512, Executor executor = {}
  )
  : strategy_(std::move(strategy)),
    guard_(std::move(limits)),
    context_(series_capacity),
    executor_(std::move(executor)) {
    if constexpr (!records_bar_history) {
      context_detail::PortfolioAccess::stop_bar_history(context_);
    }
    if (guard_.limits().run_budget_) {
      open_run();
    }
  }

  /**
   * @brief Returns the executor.
   * @return The executor.
   */
  const Executor& executor() const noexcept {
    return executor_;
  }
  /**
   * @brief Returns the executor.
   * @return The executor.
   */
  Executor& executor() noexcept {
    return executor_;
  }

  /**
   * @brief Returns the ledger of instruments withheld pending reconciliation or an operator: an order of
   *   unknown outcome, which a sweep of the broker's lists can resolve, or one that timed out unconfirmed
   *   or is held for an operator, which no listing clears (account for it with `release_obligations`, and
   *   clear the ledger entry yourself once the broker's state is read).
   * @return The ledger.
   */
  const IndeterminacyLedger& ledger() const noexcept {
    return ledger_;
  }
  /**
   * @brief Returns the ledger, so an operator who has read the broker's order list can clear an entry.
   * @return The ledger.
   */
  IndeterminacyLedger& ledger() noexcept {
    return ledger_;
  }

  /**
   * @brief Returns why local machinery stopped sending, if it did.
   *
   * The hold (`strategy::HaltReason::LOCAL_FAILURE`) stays until `resume_after_local_failure` (or a
   * direct `guard().resume`), even if the failure was transient. The detail is the first failure recorded through this runner.
   *
   * @return The detail, or `std::nullopt` while sending works.
   */
  std::optional<std::string> local_failure() const {
    if (!guard_.halted(strategy::HaltReason::LOCAL_FAILURE)) {
      return std::nullopt;
    }
    return guard_.hold_detail(strategy::HaltReason::LOCAL_FAILURE);
  }

  /**
   * @brief Clears the local-failure hold, after an operator has fixed the cause.
   *
   * It also acknowledges the journal failures seen so far, so the same failure does not halt again.
   * Other holds, such as an operator's halt, stay.
   */
  void resume_after_local_failure() {
    guard_.resume(strategy::HaltReason::LOCAL_FAILURE);
    acknowledged_journal_failures_ = executor_journal_failures();
  }

  /**
   * @brief Sets how old the holdings may be before a reconciliation plan computed from them is held
   *   back (`WithheldPlanReason::PORTFOLIO_STALE`).
   *
   * It applies to every plan that would cancel something, and to placement-only plans while
   * `require_known_portfolio` is on. It takes no hold on the guard. Age is that of the holdings,
   * measured against the later of `observed_at()` and `Context::now()`; under the intraday policy
   * (`set_intraday_live`), that of the older of the holdings and the working-order listing, measured
   * when the plan is made.
   *
   * @param age The maximum age, or `std::nullopt` for no limit.
   */
  void set_maximum_portfolio_age(std::optional<std::chrono::nanoseconds> age) {
    maximum_portfolio_age_ = age;
  }

  /**
   * @brief Sets the current wall-clock instant, used to measure the age of holdings and price bands.
   *
   * `PollingLoop` sets it each iteration. Without it, age is measured against `Context::now()`, which
   * for a daily bar is its period end and understates age. The epoch (`time_point{}`) is reserved for
   * "no reading": a clock of your own should not start there (`ManualClock{}` does; give it a start).
   *
   * @param at The instant.
   */
  void set_observed_at(std::chrono::system_clock::time_point at) {
    observed_at_ = at;
  }

  /**
   * @brief Returns the instant last set by `set_observed_at`.
   * @return The instant, or the epoch if never set.
   */
  std::chrono::system_clock::time_point observed_at() const noexcept {
    return observed_at_;
  }

  /**
   * @brief Turns on the policy for a strategy trading intraday bars; off by default.
   *
   * On:
   * - each placement and withdrawal is sent only if the market is still in the session its pass was
   *   decided in (`batch_session`), checked just before the executor is asked;
   * - kept targets and intents are dropped when the session changes, not carried into the next one;
   * - a plan is withheld while the holdings or the stamped working-order listing are older than
   *   `set_maximum_portfolio_age` at `set_wall_clock`'s reading.
   *
   * `PollingLoop` gives the clocks while it runs; a direct caller sets `set_session_clock` (without it
   * nothing is fenced) and, before each `SessionSource` poll, `set_observed_at` (without it a forming
   * bar is held back only by when the reply arrived). Not checked: a send already passed to the executor,
   * an old run's cleanup, a stop's closing pass and `on_stop`'s pass. A runner wrapping this one and
   * turning the policy on forwards `feed(event, began_in)`, `feed(phase, announced)`, `session_now`,
   * `set_wall_clock`, `set_session_clock` and `note_session`.
   *
   * @param on Whether to turn it on.
   */
  void set_intraday_live(bool on) noexcept {
    intraday_live_ = on;
    keep_for_phase_ = !on;
  }

  /**
   * @brief Tests whether the intraday policy is on (`set_intraday_live`).
   * @return Whether it is.
   */
  bool intraday_live() const noexcept {
    return intraday_live_;
  }

  /**
   * @brief Reports the market session the next callbacks act in; under the intraday policy a session
   *   other than the last one reported drops what was kept for a later phase.
   * @param session The session (`strategy::stated_market_session` or `strategy::window_market_session`).
   */
  void note_session(const strategy::MarketSession& session) {
    if (!keep_for_phase_ && session_ && *session_ != session) {
      retained_targets_.clear();
      kept_intents_.clear();
      deferred_targets_.clear();
    }
    session_ = session;
  }

  /**
   * @brief Sets the clock the intraday policy ages a plan's account against; unused with the policy off.
   *   `PollingLoop::run` sets it while it runs.
   * @param clock Returns the current wall-clock instant; empty for none.
   */
  void set_wall_clock(std::function<std::chrono::system_clock::time_point()> clock) {
    wall_clock_ = std::move(clock);
  }

  /**
   * @brief Sets the lookup of the market session now, read under the intraday policy;
   *   `PollingLoop::run` sets it while it runs.
   * @param clock Returns the session at this instant; empty for none.
   */
  void set_session_clock(std::function<strategy::MarketSession()> clock) {
    session_clock_ = std::move(clock);
  }

  /**
   * @brief Returns the market session now, under the intraday policy with a session clock set.
   * @return The session, or nothing.
   */
  std::optional<strategy::MarketSession> session_now() const {
    if (!intraday_live_ || !session_clock_) {
      return std::nullopt;
    }
    return session_clock_();
  }

  /**
   * @brief Returns the session the pass being settled was decided in, under the intraday policy; an
   *   executor can compare it with `session_now` after its own reads.
   * @return The session, or nothing outside a pass, with the policy off, and in `stop`'s pass; a
   *   closing pass or an old run's cleanup run from inside a callback sees the callback's.
   */
  const std::optional<strategy::MarketSession>& batch_session() const noexcept {
    return batch_session_;
  }

  /**
   * @brief Lets this runner place orders before holdings have ever been read.
   *
   * `PollingLoop::allow_absent_portfolio` calls it. A plan that would cancel something is still held
   * back until holdings are read.
   */
  void allow_absent_portfolio() {
    allow_absent_portfolio_ = true;
  }

  /**
   * @brief Sets whether placing requires holdings to have been read and fresh.
   *
   * On by default for an executor that can reach a broker, off for a dry run or a replay. Off, a
   * placement-only plan skips both the read and the age check. `PollingLoop` sets it each iteration.
   * A plan that would cancel something is held back unless holdings have been read and are fresh,
   * whatever this setting.
   *
   * @param required Whether placing requires read holdings.
   */
  void require_known_portfolio(bool required) {
    require_known_portfolio_ = required;
  }

  /**
   * @brief Stops this runner sending, with the `LOCAL_FAILURE` hold, until
   *   `resume_after_local_failure`.
   *
   * Used, for example, by recovery when a damaged journal shows something was in flight but not what.
   *
   * @param detail Why, for the operator.
   */
  void halt_locally(std::string detail) {
    note_local_failure(std::move(detail));
  }

  /**
   * @brief Returns how many placements may have left an order at the broker (accepted or of unknown outcome).
   * @return The count over the runner's life; compare it before and after to tell whether a listing is out of date.
   */
  std::size_t placements_at_broker() const noexcept {
    return placements_at_broker_;
  }

  /**
   * @brief Returns how many orders were sent in a market phase `RiskLimits::permitted_phases_` does
   *   not permit, because they close toward flat.
   *
   * Counts sends, including ones the broker then rejected (likely outside a session). Not by itself
   * a fault: it shows a flatten after the close, or a strategy restating a close every pass (limit
   * that with `RiskLimits::max_orders_per_window_`).
   *
   * @return The count over the runner's life.
   */
  std::size_t sends_outside_permitted_phase() const noexcept {
    return sends_outside_permitted_phase_;
  }

  /**
   * @brief Turns on the `strategy::SellableConventionProbe`, which infers whether the broker's
   *   sellable figure already excludes resting sells.
   *
   * Off by default. It only observes; it sends and requests nothing extra. Read the answer from
   * `sellable_convention()`.
   *
   * @param enabled Whether to probe.
   */
  void probe_sellable_convention(bool enabled = true) {
    probing_sellable_ = enabled;
  }

  /**
   * @brief Shows the current portfolio to the sellable-convention probe, if it is on.
   *
   * Called on every pass and by `PollingLoop` after it polls. Skipped while the working-order listing
   * is newer than the holdings.
   */
  void observe_sellable_convention() {
    // Skipped while the listing is newer: a sell that starts to rest between the reads looks like an unmoved figure.
    if (probing_sellable_ && !context_.portfolio().listing_newer_than_holdings()) {
      sellable_probe_.observe(context_.portfolio());
    }
  }

  /**
   * @brief Returns the sellable-convention probe.
   * @return What it has inferred, with its counts.
   */
  const strategy::SellableConventionProbe<Tag>& sellable_convention() const noexcept {
    return sellable_probe_;
  }

  /**
   * @brief Returns the strategy, to read the state it kept.
   * @return The strategy.
   */
  const Strategy& strategy() const noexcept {
    return strategy_;
  }
  /**
   * @brief Returns the strategy.
   * @return The strategy.
   */
  Strategy& strategy() noexcept {
    return strategy_;
  }

  /**
   * @brief Returns the context.
   * @return The context.
   */
  const Context& context() const noexcept {
    return context_;
  }
  /**
   * @brief Returns the context, to arrange its state (instruments, portfolio) before feeding events.
   * @return The context.
   */
  Context& context() noexcept {
    return context_;
  }

  /**
   * @brief Returns the risk guard.
   * @return The guard.
   */
  const strategy::RiskGuard& guard() const noexcept {
    return guard_;
  }
  /**
   * @brief Returns the risk guard, to halt or resume trading.
   * @return The guard.
   */
  strategy::RiskGuard& guard() noexcept {
    return guard_;
  }

  /**
   * @brief Records an instrument's price band for today, used to clamp order prices.
   *
   * The band is dated by the earlier of the exchange's timestamp, where the broker gave one (Toss,
   * Kiwoom), and the instant last set with `set_observed_at` (the only date of a KIS band); a future
   * exchange timestamp cannot make it fresher. A band recorded before any instant was set is dated at
   * the epoch, so any realistic age limit rejects it. Its age is measured against the later of
   * `observed_at()` and `Context::now()`; a band dated after that instant is never applied, whatever
   * the policy. Whether a band is applied depends on `set_maximum_price_limits_age`.
   *
   * @param id The instrument (bands are kept per full identity, venue included).
   * @param limits The band.
   */
  void set_price_limits(const InstrumentId& id, PriceLimits limits) {
    DatedBand dated;
    dated.received_at_ = observed_at_;
    dated.limits_ = std::move(limits);
    price_limits_.insert_or_assign(id, std::move(dated));
  }

  /**
   * @brief Sets how old a price band may be and still be applied to an order's price.
   *
   * With no policy stated (the default), **no band is applied**; call
   * `allow_unbounded_price_limits_age` to apply bands of any age.
   *
   * A band not applied leaves the strategy's own price on the order, as if no band were known. That
   * has costs: the exchange may reject a price outside today's real band that the clamp would have
   * fixed (an exit below today's floor, say), or a local check (notional, buying power, exposure)
   * may refuse a buy priced above the ceiling. `unclamped_orders_rejected` and
   * `unclamped_orders_refused` count those; an order accepted at the raw price that never filled is
   * not counted.
   *
   * @param age The maximum age. `std::nullopt` withdraws the policy (so no band is applied); it does
   *   not mean "any age".
   */
  void set_maximum_price_limits_age(std::optional<std::chrono::nanoseconds> age) {
    maximum_price_limits_age_ = age;
    allow_unbounded_price_limits_age_ = false;
  }

  /** @brief Applies price bands of any age (replacing a stated maximum). */
  void allow_unbounded_price_limits_age() {
    allow_unbounded_price_limits_age_ = true;
    maximum_price_limits_age_.reset();
  }

  /**
   * @brief Returns how many plans were built while a band was known for the instrument but not applied (counted per plan, not per order).
   * @return The count over the runner's life.
   */
  std::size_t price_bands_withheld() const noexcept {
    return price_bands_withheld_;
  }

  /**
   * @brief Tests whether a price-band age policy has been stated (a maximum, or any age).
   * @return `true` if one has.
   */
  bool price_limits_age_policy_stated() const noexcept {
    return maximum_price_limits_age_.has_value() || allow_unbounded_price_limits_age_;
  }

  /**
   * @brief Returns how many sent orders the broker refused while carrying a price a withheld band
   *   would have clamped.
   *
   * Co-occurrence, not proof that the band caused the refusal. Orders refused before sending are in
   * `unclamped_orders_refused`.
   *
   * @return The count over the runner's life.
   */
  std::size_t unclamped_orders_rejected() const noexcept {
    return unclamped_orders_rejected_;
  }

  /**
   * @brief Returns how many orders carrying a price a withheld band would have clamped were refused
   *   before sending (by the risk guard or the binding; not counting `UNAVAILABLE`).
   * @return The count over the runner's life.
   */
  std::size_t unclamped_orders_refused() const noexcept {
    return unclamped_orders_refused_;
  }

  /**
   * @brief Returns how many orders reconciliation could not build (any `strategy::RejectReason`
   *   before sending, including a quantity that rounded to zero).
   *
   * One of eight counters of what became of placements: `orders_unbuildable`,
   * `orders_reconcile_withheld`, `orders_awaiting_confirmation`, `orders_guard_refused`,
   * `orders_binding_refused`, `orders_broker_refused`, `orders_indeterminate` and
   * `instructions_unavailable` (which counts cancellations too). All count over the runner's life, so a loop
   * differences them; the per-instruction reasons are in each pass's `Report`. See also
   * `last_unbuildable`.
   *
   * @return The count.
   */
  std::size_t orders_unbuildable() const noexcept {
    return orders_unbuildable_;
  }
  /**
   * @brief Returns how many orders were held back because the instrument was in the ledger (an order of
   *   unknown outcome, timed out unconfirmed, or held for an operator); see `orders_unbuildable`.
   * @return The count.
   */
  std::size_t orders_reconcile_withheld() const noexcept {
    return orders_reconcile_withheld_;
  }
  /**
   * @brief Returns how many orders the risk guard refused, for a limit or a hold; see `orders_unbuildable`.
   * @return The count.
   */
  std::size_t orders_guard_refused() const noexcept {
    return orders_guard_refused_;
  }
  /**
   * @brief Returns the run's cash, with `RiskLimits::run_budget_` set.
   *
   * The budget, plus deposits, less withdrawals, less what the run's fills spent, plus what its sells returned,
   * less every fee; open orders do not lower it.
   *
   * @return The cash, or `std::nullopt` without a budget or while no run is open (a runner that keeps its run in
   *   a journal opens it in `runner::recover_runner`, a new one once the old run's orders are accounted for).
   */
  std::optional<Money> run_cash() const {
    return run_ && !run_closing_ ? std::optional<Money>(run_->cash()) : std::nullopt;
  }
  /**
   * @brief Returns the run's own shares of an instrument, with `RiskLimits::run_budget_` set.
   * @param instrument The instrument.
   * @return What the run's fills bought less what they sold (zero for an instrument it never traded), or
   *   `std::nullopt` without a budget or while no run is open. A placement on it held or released without a
   *   booking (`run_unsettled`) is not counted.
   */
  std::optional<Decimal64> run_holding(const InstrumentId& instrument) const {
    return run_ && !run_closing_ ? std::optional<Decimal64>(run_->holding(instrument)) : std::nullopt;
  }
  /**
   * @brief Lists the run's placements that leave its ledger unsettled: held for an operator, or released by
   *   one (`release_obligations`) or confirmed by a runner without a budget, with no booking.
   *
   * While one is listed, every buy of the run is refused, and so are sells of its instrument
   * (`strategy::GuardReason::RUN_LEDGER_UNSETTLED`); `book_run_fill` books a released one.
   *
   * @return The placements; empty without a run.
   */
  std::vector<RunPlacement> run_unsettled() const {
    return run_ ? run_->unsettled() : std::vector<RunPlacement>{};
  }
  /**
   * @brief Sets how `runner::recover_runner` opens a budgeted runner's run from its journal: a new run by default,
   *   closing the journal's earlier run first; resume only when stated, with deposits and withdrawals each
   *   applied once.
   *
   * Read only by a runner that keeps its run in a journal; any other opens a new run at construction.
   * See `RunOpening`.
   *
   * @param opening The opening.
   * @throws std::invalid_argument for transfers without `RunOpening::resume_`, an empty transfer id, two
   *   transfers with one id, or a transfer amount not above zero.
   * @throws std::logic_error without `RiskLimits::run_budget_`, or after `runner::recover_runner`.
   */
  void set_run_opening(RunOpening opening) {
    if (!guard_.limits().run_budget_ || recovered_) {
      throw std::logic_error("set_run_opening needs a run budget and must come before runner::recover_runner");
    }
    if (!opening.resume_ && !opening.transfers_.empty()) {
      throw std::invalid_argument("a new run takes its cash from run_budget_: transfers apply to a resumed run");
    }
    for (std::size_t at = 0; at < opening.transfers_.size(); ++at) {
      const auto& transfer = opening.transfers_[at];
      if (transfer.id_.empty() || !decimal_less(Decimal64::parse("0"), transfer.amount_.amount_)) {
        throw std::invalid_argument("a run's transfer needs an id and an amount above zero");
      }
      for (std::size_t other = 0; other < at; ++other) {
        if (opening.transfers_[other].id_ == transfer.id_) {
          throw std::invalid_argument("two of a run's transfers share the id " + transfer.id_);
        }
      }
    }
    run_opening_ = std::move(opening);
  }
  /**
   * @brief Returns how `runner::recover_runner` opened the run, or why it did not, or that a new run waits for
   *   the old run's open orders (`RunRecoverySummary::closing_`), and then how that went.
   * @return The summary, or `std::nullopt` for a runner that does not keep its run in a journal, without
   *   `RiskLimits::run_budget_`, or before recovery.
   */
  const std::optional<RunRecoverySummary>& run_recovery() const noexcept {
    return run_recovery_;
  }
  /**
   * @brief Tests whether a budgeted runner that keeps its run in a journal has stopped writing to it: its run is
   *   not open (not recovered, or refused other than `RunRefusal::NO_RUN`), or a write failed
   *   (`note_run_journal_write_failed`).
   *
   * While it holds, the runner writes no line, accounts for no order, sends no cancellation, and refuses the
   * run's buys and sells; `live::SessionSource` writes no reconciliation. A failed write stops it for the
   * process's life, since the line may be on disk whole, in part or not at all; the next process's recovery
   * reads what persisted.
   *
   * @return `false` for any other runner.
   */
  bool run_writes_closed() const noexcept {
    if constexpr (keeps_run_in_journal) {
      return guard_.limits().run_budget_.has_value() && ((!run_ && !run_absent_) || run_journal_latched_);
    } else {
      return false;
    }
  }
  /**
   * @brief Records that a write to a budgeted runner's journal failed, which stops its writes for the process's
   *   life (`run_writes_closed`); does nothing without `RiskLimits::run_budget_`.
   *
   * The runner calls it for its own writes and its executor's; `live::SessionSource` for its reconciliations.
   */
  void note_run_journal_write_failed() noexcept {
    run_journal_latched_ = run_journal_latched_ || guard_.limits().run_budget_.has_value();
  }
  /**
   * @brief Books, on an operator's word, what a placement of the run released without a booking filled.
   *
   * Read the broker's history for the fill first. The journal's `RunRecordKind::FILL` record is written before
   * the ledger changes; if it cannot be written the run's writes stop (`run_writes_closed`). While a new run waits
   * for the old run to close (`RunRecoverySummary::closing_`), it books the old run's order, and the new run opens
   * once the old run is settled.
   *
   * @param placement_id The placement's journal id, as `run_unsettled` lists it released (`UNBOOKED`).
   * @param filled The quantity filled, from zero to the placement's quantity; for a sell, at most the run's shares.
   * @param amount What it traded for, in the run's currency: above zero when something filled, zero otherwise.
   * @param fee Its commission and taxes together, zero or more.
   * @param reason Why, for the journal.
   * @return `true` if booked; `false`, writing nothing, for a placement not released unbooked or a fill that
   *   does not fit it or the run, while the run's writes are closed, or when the record could not be written.
   */
  bool book_run_fill(
    [[maybe_unused]] const std::string& placement_id, [[maybe_unused]] const Decimal64& filled,
    [[maybe_unused]] const Money& amount, [[maybe_unused]] const Decimal64& fee,
    [[maybe_unused]] const std::string& reason
  ) {
    if constexpr (keeps_run_in_journal) {
      const auto zero = Decimal64::parse("0");
      if (
        run_writes_closed() || !run_ || decimal_less(zero, filled) != decimal_less(zero, amount.amount_) ||
        !run_->can_book_released(placement_id, filled, amount, fee)
      ) {
        return false;
      }
      auto record = std::make_shared<RunRecord>();
      record->run_ = run_->id();
      record->kind_ = RunRecordKind::FILL;
      record->of_ = placement_id;
      record->amount_ = amount;
      record->filled_ = filled;
      record->fee_ = fee;
      auto line = ledger_line(std::move(record), "booked by an operator: " + reason);
      if (!run_record(line) || !run_->book_released(placement_id, filled, amount, fee)) {
        return false;
      }
      open_new_run_once_closed();
      return true;
    } else {
      return false;
    }
  }
  /**
   * @brief Returns how many orders the binding refused to send (no request made); see `orders_unbuildable`.
   * @return The count.
   */
  std::size_t orders_binding_refused() const noexcept {
    return orders_binding_refused_;
  }
  /**
   * @brief Returns how many orders the broker refused (`SendOutcome::REJECTED`; a request was spent);
   *   see `last_broker_refusal`. At KIS, Toss and Kiwoom most refusals count as unknown outcomes
   *   instead.
   * @return The count.
   */
  std::size_t orders_broker_refused() const noexcept {
    return orders_broker_refused_;
  }
  /**
   * @brief Returns how many orders had an unknown outcome (`SendOutcome::INDETERMINATE`, which at
   *   KIS, Toss and Kiwoom includes most of the broker's own refusals).
   * @return The count.
   */
  std::size_t orders_indeterminate() const noexcept {
    return orders_indeterminate_;
  }

  /**
   * @brief Returns how many whole reconciliation plans were held back (any `WithheldPlanReason`:
   *   holdings absent, stale or superseded, or a placement hold); the reasons are in each
   *   `Report::withheld_plans_`.
   * @return The count over the runner's life.
   */
  std::size_t plans_withheld() const noexcept {
    return plans_withheld_;
  }

  /**
   * @brief Returns the targets waiting for a stop on their instrument to be cancelled (at most one per
   *   instrument).
   *
   * A target that needs a trade while a stop rests cancels the stop and waits
   * (`strategy::RejectReason::STOP_ORDER_RESTING`); the runner keeps it so it is not lost when no
   * strategy callback follows. It is:
   * - replaced by any later target or order intent the strategy states for the instrument;
   * - released (and settled) by `retry_deferred` once each stop it waits on is no longer listed and
   *   its history row is terminal with nothing filled;
   * - dropped without sending if a stop shows any fill (counted in `deferred_dropped_after_fill`; a
   *   partial fill's remainder is left for the strategy to restate);
   * - kept while a stop is still listed or its history is missing or not terminal.
   *
   * Not journalled: a restart loses it.
   *
   * @return The waiting targets.
   */
  std::vector<strategy::TargetPosition> deferred_targets() const {
    std::vector<strategy::TargetPosition> targets;
    targets.reserve(deferred_targets_.size());
    for (const auto& deferred : deferred_targets_) {
      targets.push_back(deferred.target_);
    }
    return targets;
  }

  /**
   * @brief Returns how many targets have waited for a stop's cancellation; see `deferred_targets`.
   * @return The count over the runner's life.
   */
  std::size_t targets_deferred() const noexcept {
    return targets_deferred_;
  }

  /**
   * @brief Returns how many waiting targets were dropped because a stop they waited on had filled.
   * @return The count over the runner's life.
   */
  std::size_t deferred_dropped_after_fill() const noexcept {
    return deferred_dropped_after_fill_;
  }

  /**
   * @brief Returns from when the broker's order history must be read to decide waiting targets.
   * @return The earliest instant a target whose stops are all unlisted began waiting, or
   *   `std::nullopt` if none can be decided from history yet.
   */
  std::optional<std::chrono::system_clock::time_point> deferred_awaiting_evidence() const {
    std::optional<std::chrono::system_clock::time_point> earliest;
    for (const auto& deferred : deferred_targets_) {
      if (stop_listed(deferred.target_.instrument_)) {
        continue;
      }
      if (!earliest || deferred.deferred_at_ < *earliest) {
        earliest = deferred.deferred_at_;
      }
    }
    return earliest;
  }

  /**
   * @brief Decides each waiting target against the broker's order history, and settles what it
   *   released.
   *
   * `live::SessionSource` calls it after a working-order poll. It calls no handler.
   *
   * @param evidence History rows covering the instants `deferred_awaiting_evidence` asked for.
   * @return The report of the settlement.
   */
  Report retry_deferred(const std::vector<OrderSnapshot>& evidence) {
    return release_deferred(&evidence);
  }

  /**
   * @brief Returns how many sent orders are still counted as reserved until the broker accounts for
   *   them.
   *
   * A runner that keeps sent orders (`keeps_sent_orders_until_listed`) remembers each order the
   * broker accepted with a reference, and each order of unknown outcome if its executor reports
   * references (has `last_ref()`, as `live::SessionExecutor` does), provided holdings had been read
   * and the instrument's net holding was known when it was sent. Before each pass it rebuilds a
   * reserved working row from what neither holdings (moved in the order's direction since it was
   * sent) nor a listing yet explains. An entry ends when holdings show the whole quantity, or the
   * broker's history shows the order ended with less (`confirm_from_history`). This stops a target
   * from ordering again while a fill has not reached the holdings yet.
   *
   * An accepted order not tracked (no reference, or sent before holdings were read, as
   * `allow_absent_portfolio` permits) has no such protection: its reservation lasts only until the
   * next listing. An order of unknown outcome not tracked (an executor without `last_ref()`) gets no
   * reservation at all once the ledger entry is resolved. Only orders sent in this process are tracked,
   * and a restart starts with none, unless the runner is serialized (`serialized`).
   *
   * @return The number of such orders.
   */
  std::size_t unconfirmed_orders() const noexcept {
    return unconfirmed_.size();
  }

  /**
   * @brief Rebuilds the reserved working rows against the portfolio as it is now.
   *
   * Every pass does this first; call it before reading `working_` outside a pass.
   */
  void refresh_unconfirmed() {
    confirm_reservations();
  }

  /**
   * @brief Tells the runner what a reconciliation sweep found for an order of unknown outcome.
   *
   * With an order id (found in the broker's listing), the order is tracked like an accepted one;
   * without (it was never placed), it is forgotten with its reserved row. `live::SessionSource`
   * calls this for each recorded `MATCHED` or `NOT_PLACED` placement; a source of your own, or an
   * operator clearing the ledger by hand, should too, or the order's instrument is withheld again
   * after the confirmation timeout.
   *
   * A serialized runner names only the order whose journal line is `journal_id`, and forgets nothing
   * (`serialized`).
   *
   * @param instrument The instrument.
   * @param side The order's side.
   * @param order_id The broker's order id, or `std::nullopt` if the order was not placed.
   * @param journal_id The id of the order's journal line; without it a serialized runner does nothing,
   *   and any other runner names its newest unnamed order on the instrument and side.
   */
  void resolve_indeterminate_placement(
    [[maybe_unused]] const InstrumentId& instrument, [[maybe_unused]] OrderSide side,
    [[maybe_unused]] const std::optional<std::string>& order_id, [[maybe_unused]] const std::string& journal_id = {}
  ) {
    if constexpr (keeps_sent_orders_until_listed) {
      if (order_id && order_id->empty()) {
        return;
      }
      const auto found = serialized() ? unnamed_by_journal_id(journal_id) : newest_unnamed(instrument, side);
      // Serialized, a sweep only names: absence from a listing is not proof the order was never placed.
      if (found == unconfirmed_.end() || (serialized() && !order_id)) {
        return;
      }
      // Before the reference changes: the row is recognized by it.
      drop_reserved_row(*found);
      if (order_id) {
        // The primary part only: a listing supplies the rest of the reference.
        found->ref_.primary_ = *order_id;
        found->row_.ref_.primary_ = *order_id;
        found->history_missed_ = false;
        if (found->unexplained_since_) {
          found->unexplained_since_ = freshness_instant();
        }
      } else {
        unconfirmed_.erase(found);
      }
      confirm_reservations();
    }
  }

  /**
   * @brief Tests whether this runner is serialized: at most one order per instrument that holdings
   *   have not yet accounted for.
   *
   * On by default for a runner that journals what it sends to a broker (`journals_to_a_broker`:
   * `live::bind_journaled`, or a `JournalingExecutor` of your own). In this mode:
   * - a plan that would place on an instrument is withheld whole, its derived cancellations included
   *   (`WithheldPlanReason::AWAITING_CONFIRMATION`), while an order this runner placed there is not yet
   *   accounted for. So a protective stop cannot be placed beside an unconfirmed entry, a resting order
   *   holds its instrument until it has filled or been withdrawn and is accounted for, and a target cannot
   *   reprice its own order: cancel it with a `CancelIntent` and state the target again. A withheld target
   *   is kept and planned again after a newer holdings read; an order intent is reported, not kept. A
   *   target that would withdraw a resting stop and wait for it (`deferred_targets`) is withheld the same
   *   way while the stop is this runner's unaccounted order: withdraw the stop with a `CancelIntent`
   *   first;
   * - an order is accounted for when a holdings read shows exactly the holding it was decided against
   *   plus what it filled (all of it, or what its own dated, ended history row says), or that row shows it
   *   ended with nothing filled. The journal records it (`JournalOutcome::CONFIRMED`) before the
   *   instrument is free again. The read that accounted for it may size the next order, an older one may
   *   not; after a restart or an operator's release, only a read received later may;
   * - an order whose reply was lost is accounted for only once a sweep names it and a dated history row of
   *   its send confirms the name. A sweep that finds no order leaves it owed and unnamed, and
   *   `live::SessionSource` looks for its row again at every order-list read; only
   *   `release_obligations` ends one that is never found. Holdings that move past what an order can explain, or a history row of
   *   its own reporting more filled than it was for, hold it for an operator (`JournalOutcome::HELD`);
   *   see `release_obligations`. A buy sent by amount (`strategy::AmountIntent`) is accounted for only from its own
   *   ended row, which says what it filled, and one whose reply was lost is held for an operator at once,
   *   across a restart too. A holdings read older than the one an
   *   order was decided against says nothing about it. A timeout is counted (`orders_unconfirmed_timed_out`) but
   *   releases nothing, and the order still withholds its instrument until it is accounted for; only one never named marks the ledger;
   * - `runner::recover_runner` restores every order a previous process left unaccounted for, so a
   *   restart cannot send it again, and nothing is placed before it has run. Orders from an overlapping
   *   or older journal, or two on one instrument, are restored for an operator to release.
   *
   * It assumes this runner is the only one trading the account, that a holdings read received later
   * shows no older content, and that the journal's clock and the holdings' `as_of_` are one clock (as
   * they are live; a simulated market must journal on its own clock). Orders placed any other way are outside it, as is an executor that drives
   * this runner from inside its own `place`. A runner that journals to a broker but lacks what this
   * needs (a broker that lists working orders, and an executor with `last_entry`, `record` and
   * `place(order, baseline)`, as `JournalingExecutor` has) places nothing until `allow_overlapping_orders` is called.
   *
   * @return Whether serialized.
   */
  bool serialized() const noexcept {
    return journals_to_a_broker && !overlapping_;
  }

  /**
   * @brief Lets several orders on one instrument be outstanding at once, as an unjournaled runner does,
   *   with that runner's known limitations.
   *
   * After a restart, orders a previous process sent and holdings had not yet shown are forgotten, and a
   * target can place them again. A buy and a sell on one instrument whose fills have not reached holdings
   * can both be taken as accounted for, and a later order confirmed by another's fill. Choose it only for
   * a strategy that needs overlapping orders (an entry beside its protective stop) and accepts those.
   *
   * @throws std::logic_error once anything was placed, after `runner::recover_runner`, or with
   *   `RiskLimits::run_budget_` set.
   */
  void allow_overlapping_orders() {
    if (guard_.limits().run_budget_) {
      throw std::logic_error("a run budget books its orders one at a time, so allow_overlapping_orders is refused");
    }
    if (placements_at_broker_ != 0 || recovered_) {
      throw std::logic_error("allow_overlapping_orders must be chosen before recovery and before trading");
    }
    overlapping_ = true;
  }

  /**
   * @brief Returns what a serialized runner still owes on an instrument.
   * @param instrument The instrument.
   * @return The most restrictive state of its orders not yet accounted for: `OPERATOR` over `UNNAMED`
   *   over `NAMED`; `NONE` if there are none or the runner is not serialized.
   */
  ObligationState obligation_state(const InstrumentId& instrument) const {
    auto state = ObligationState::NONE;
    if (!serialized()) {
      return state;
    }
    for (const auto& entry : unconfirmed_) {
      if (!(entry.instrument_ == instrument)) {
        continue;
      }
      const auto owed = state_of(entry);
      if (obligation_weight(state) < obligation_weight(owed)) {
        state = owed;
      }
    }
    return state;
  }

  /**
   * @brief Lists the orders a serialized runner still owes on an instrument, for an operator.
   * @param instrument The instrument.
   * @return One entry per order, in the order sent; empty if none or the runner is not serialized.
   */
  std::vector<Obligation> obligations(const InstrumentId& instrument) const {
    auto owed = obligations();
    owed.erase(
      std::remove_if(
        owed.begin(), owed.end(),
        [&](const Obligation& one) {
          return !(one.instrument_ == instrument);
        }
      ),
      owed.end()
    );
    return owed;
  }

  /**
   * @brief Lists every order a serialized runner still owes, on any instrument.
   * @return One entry per order, in the order sent; empty if none or the runner is not serialized.
   */
  std::vector<Obligation> obligations() const {
    std::vector<Obligation> owed;
    if (!serialized()) {
      return owed;
    }
    for (const auto& entry : unconfirmed_) {
      Obligation obligation;
      obligation.instrument_ = entry.instrument_;
      obligation.journal_id_ = entry.journal_ ? entry.journal_->id_ : std::string();
      obligation.order_id_ = entry.ref_.primary_;
      obligation.side_ = entry.side_;
      obligation.quantity_ = entry.expected_;
      obligation.sent_at_ = entry.sent_at_;
      obligation.state_ = state_of(entry);
      owed.push_back(std::move(obligation));
    }
    return owed;
  }

  /**
   * @brief Accounts for every order a serialized runner still owes on an instrument, on an operator's
   *   word.
   *
   * For an order held for an operator, one whose reply was lost and no sweep named, one from an older
   * journal, or one whose holdings never arrived: read the broker's order list and holdings first. Each
   * order gets a `JournalOutcome::CONFIRMED` line naming `reason` and is then forgotten; the next order on
   * the instrument needs a holdings read received after this call. The indeterminacy ledger is left as it
   * is. An order of the run budget's run is released without a booking (`run_unsettled`, `book_run_fill`). If a
   * line cannot be written, that order is kept and the runner stops sending
   * (`HaltReason::LOCAL_FAILURE`).
   *
   * @param instrument The instrument.
   * @param reason Why, for the journal.
   * @return `false` if any line could not be written.
   */
  bool release_obligations(
    [[maybe_unused]] const InstrumentId& instrument, [[maybe_unused]] const std::string& reason
  ) {
    bool written = true;
    if constexpr (can_serialize) {
      if (run_writes_closed()) {
        return false;
      }
      for (auto at = unconfirmed_.begin(); at != unconfirmed_.end();) {
        if (!(at->instrument_ == instrument)) {
          ++at;
          continue;
        }
        auto line = closing_line(*at, JournalOutcome::CONFIRMED, std::nullopt, "released by an operator: " + reason);
        if (!run_record(line)) {
          written = false;
          ++at;
          continue;
        }
        set_boundary(instrument, line.recorded_at_, /*strict=*/true);
        drop_reserved_row(*at);
        // The run stays unsettled until `book_run_fill`.
        if (run_ && at->run_order_) {
          run_->release(run_placement_of(*at));
        }
        at = unconfirmed_.erase(at);
      }
      confirm_reservations();
    }
    return written;
  }

  /**
   * @brief Restores the orders a previous process left unaccounted for; `runner::recover_runner` calls
   *   it, and a serialized runner places nothing until it has run.
   *
   * Every placement with no `CONFIRMED` or `REJECTED` line comes back, named by an `ACCEPTED` or
   * `RESOLVED` line's order id or else unnamed, measured from the holding its lines recorded. One with
   * no recorded holding (an overlapping or older journal), lines that disagree or were damaged, a `HELD`
   * line, or another such order on its instrument, is held for an operator and marks the ledger. Each
   * instrument's latest `CONFIRMED` line means only a holdings read received after it sizes the next
   * order. Does nothing else for a runner that is not serialized.
   *
   * With `RiskLimits::run_budget_`, it then opens the run from the journal as `set_run_opening` says: only from
   * an intact journal, a new one once the old run's orders are accounted for, and it halts the runner (`LOCAL_FAILURE`)
   * whenever it does not open one, except a resume on a journal with no run (`RunRefusal::NO_RUN`; `run_recovery`).
   *
   * @param replay The journal's contents.
   */
  void restore_obligations([[maybe_unused]] const JournalReplay& replay) {
    recovered_ = true;
    if constexpr (can_serialize) {
      if (!serialized()) {
        return;
      }
      restore_from(replay);
      // Before anything can account for a restored order, so a run's order is booked.
      if constexpr (keeps_run_in_journal) {
        if (guard_.limits().run_budget_) {
          open_run_from(replay);
        }
      }
      confirm_reservations();
    }
  }

  /**
   * @brief Returns how many orders a serialized runner withheld because another order on the
   *   instrument was not yet accounted for, or the runner could not yet measure one; see `serialized`.
   *   Whole plans withheld for it are in `plans_withheld`.
   * @return The count over the runner's life.
   */
  std::size_t orders_awaiting_confirmation() const noexcept {
    return orders_awaiting_confirmation_;
  }

  /**
   * @brief Returns how many orders a serialized runner owes that nothing yet explains: no listing shows
   *   them resting and holdings do not show them, or only an operator may account for them.
   *
   * `PollingLoop` counts these as a closing pass begins and reports them, since the pass cannot see them.
   *
   * @return The count; zero for a runner that is not serialized.
   */
  std::size_t obligations_unexplained() const noexcept {
    if (!serialized()) {
      return 0;
    }
    return static_cast<std::size_t>(
      std::count_if(unconfirmed_.begin(), unconfirmed_.end(), [](const Unconfirmed& entry) {
        return entry.operator_only_ || entry.residual_.coefficient() != 0 || entry.awaiting_booking_ ||
          (runner_detail::awaits_own_row(entry) && !entry.listed_now_);
      })
    );
  }

  /**
   * @brief Sets how long a sent order's quantity may stay unexplained before it is counted as timed out
   *   (ten minutes by default).
   *
   * When it passes, the broker's history is read once more; if that does not settle it, or holdings
   * still do not show the filled quantity one more timeout later, the order is counted
   * (`orders_unconfirmed_timed_out`). A runner that is not serialized then forgets it and marks the
   * instrument in the indeterminacy ledger for an operator to clear, so too short a timeout costs trading on
   * that instrument, never a duplicate order. A serialized runner keeps it owed, so the instrument trades
   * again once evidence accounts for it; only an order never named marks the ledger, so an unattended run
   * watches its obligations (`obligations`), not only the ledger. It needs a source that advances
   * `Portfolio::as_of_` on each holdings read.
   *
   * @param timeout The timeout.
   */
  void set_confirmation_timeout(std::chrono::nanoseconds timeout) {
    confirmation_timeout_ = timeout;
  }

  /**
   * @brief Returns how many sent orders timed out unconfirmed; see `set_confirmation_timeout`.
   * @return The count over the runner's life.
   */
  std::size_t orders_unconfirmed_timed_out() const noexcept {
    return orders_unconfirmed_timed_out_;
  }

  /**
   * @brief Returns from when the broker's order history must be read to settle sent orders.
   *
   * An order needs it when part of it is unexplained and either it passed the confirmation timeout
   * (listed or not), or no listing carries it and it was listed before, its cancellation was accepted,
   * or it was restored at startup. In a serialized runner, an order a sweep named and no dated row has
   * confirmed always needs it, and with `has_base_fee`, when no other order does, a buy off the book
   * that holdings show in part, three times at most (`evidence_can_wait`). Excluded: an order the history
   * already settled; one whose history had no answer after the timeout (until a later listing or holdings
   * explain it again); an order held for an operator; in a serialized runner, an order with no name; and, overlapping, an order of
   * unknown outcome with no reference while its instrument is in the ledger.
   *
   * @return The earliest such order's send instant, or `std::nullopt` if none needs history.
   */
  std::optional<std::chrono::system_clock::time_point> unconfirmed_awaiting_evidence() {
    // A listing may have replaced the rows since the last pass.
    confirm_reservations();
    std::optional<std::chrono::system_clock::time_point> earliest;
    const auto now = freshness_instant();
    if constexpr (settles_base_fee) {
      for (auto& entry : unconfirmed_) {
        entry.early_read_ = false;
      }
    }
    for (const auto& entry : unconfirmed_) {
      if (!awaits_evidence(entry, now)) {
        continue;
      }
      if (!earliest || entry.sent_at_ < *earliest) {
        earliest = entry.sent_at_;
      }
    }
    if constexpr (settles_base_fee) {
      // A fee taken from the coin may be all that holdings lack.
      if (!earliest && serialized() && !run_writes_closed() && !deferred_awaiting_evidence()) {
        for (auto& entry : unconfirmed_) {
          if (
            entry.early_reads_ < 3 && entry.side_ == OrderSide::BUY && !entry.listed_now_ && !entry.operator_only_ &&
            !entry.ref_.primary_.empty() && !entry.settled_ && !entry.history_missed_ &&
            entry.residual_.coefficient() != 0 && decimal_less(entry.residual_, entry.expected_)
          ) {
            entry.early_read_ = true;
            ++entry.early_reads_;
            earliest = earliest ? std::min(*earliest, entry.sent_at_) : entry.sent_at_;
          }
        }
      }
    }
    return earliest;
  }

  /**
   * @brief Whether the history `unconfirmed_awaiting_evidence` just asked for can wait: only for buys that may lack
   *   nothing but their fee (`has_base_fee`). A read of it that fails is not a failed poll.
   * @return Whether it can.
   */
  bool evidence_can_wait() const noexcept {
    if constexpr (settles_base_fee) {
      return std::any_of(unconfirmed_.begin(), unconfirmed_.end(), [](const Unconfirmed& entry) {
        return entry.early_read_;
      });
    }
    return false;
  }

  /**
   * @brief Returns the instruments `deferred_awaiting_evidence` and `unconfirmed_awaiting_evidence` need
   *   the order history of; call it after the latter.
   * @return Each instrument once.
   */
  std::vector<InstrumentId> instruments_awaiting_evidence() const {
    std::vector<InstrumentId> instruments;
    const auto add = [&instruments](const InstrumentId& instrument) {
      if (std::find(instruments.begin(), instruments.end(), instrument) == instruments.end()) {
        instruments.push_back(instrument);
      }
    };
    for (const auto& deferred : deferred_targets_) {
      if (!stop_listed(deferred.target_.instrument_)) {
        add(deferred.target_.instrument_);
      }
    }
    const auto now = freshness_instant();
    for (const auto& entry : unconfirmed_) {
      if (awaits_evidence(entry, now)) {
        add(entry.instrument_);
      }
    }
    return instruments;
  }

  /**
   * @brief Settles reserved orders against the broker's order history; sends nothing.
   *
   * A terminal row for an order caps the quantity holdings must still show at its filled quantity;
   * an order that ended with nothing filled is forgotten at once. After the runner has seen the phase
   * `CLOSED` or `POST_CLOSE` since the order was sent, an open row of a `DAY` order counts as
   * terminal (its filled quantity is final); not for a serialized runner, whose rules are under
   * `serialized`. An order the history settled, or had no answer for
   * after the timeout, withholds its instrument (`orders_unconfirmed_timed_out`) if a holdings read
   * a timeout later still does not show it; see `set_confirmation_timeout`.
   *
   * @param evidence History rows covering the instants `unconfirmed_awaiting_evidence` asked for.
   */
  void confirm_from_history(const std::vector<OrderSnapshot>& evidence) {
    if (serialized()) {
      confirm_serialized_from_history(evidence);
      return;
    }
    confirm_reservations();
    const auto now = freshness_instant();
    for (auto& entry : unconfirmed_) {
      entry.consulted_ = awaits_evidence(entry, now);
      if (!entry.consulted_) {
        continue;
      }
      // A row whose number is missing would match an unnamed entry.
      if (entry.ref_.primary_.empty()) {
        continue;
      }
      const bool gtc = entry.row_.order_.time_in_force_ == TimeInForce::GOOD_TILL_CANCELLED;
      const auto* row = history_row_for(
        evidence, entry.ref_.primary_, entry.instrument_, entry.side_, entry.sent_at_ - order_time_tolerance_,
        entry.sent_at_ + order_time_tolerance_, gtc
      );
      if (row == nullptr) {
        continue;
      }
      const bool ended = gtc ? ends_the_order(row->status_) : !strategy::order_is_open(row->status_);
      if (entry.session_ended_ || ended) {
        if (decimal_less(row->execution_.filled_quantity_, entry.expected_)) {
          entry.expected_ = row->execution_.filled_quantity_;
        }
        entry.settled_ = true;
        entry.unexplained_since_ = now;
      }
    }
    // Judged at the next holdings read: each iteration reads the history before holdings.
    for (auto& entry : unconfirmed_) {
      if (entry.consulted_ && !entry.settled_ && timed_out(entry, now)) {
        entry.history_missed_ = true;
      }
    }
    confirm_reservations();
  }

  /**
   * @brief Re-submits retained targets and kept intents once they can be acted on, and settles them.
   *
   * The runner keeps (rather than drops):
   * - a target withheld as `PORTFOLIO_ABSENT`, `PORTFOLIO_STALE` or `PORTFOLIO_SUPERSEDED`, until
   *   holdings are usable (any runner, a dry run included);
   * - a target or order intent refused for the market phase (a daily strategy deciding while the
   *   market is shut), until `RiskLimits::permitted_phases_` admits the phase, unless
   *   `set_intraday_live(true)`;
   * - a target or order intent the broker could not be reached for, or refused for its rate limit,
   *   until a holdings read newer than the failure arrives;
   * - in a serialized runner, a target whose plan could only withdraw an order the runner still owes,
   *   until every order on its instrument is accounted for (the withdrawal is attempted once, and not
   *   again while the target waits);
   * - in a serialized runner, a target whose order was withheld as `RECONCILE_REQUIRED`, planned again
   *   at each later holdings read and withheld again while the instrument is unresolved.
   *
   * All but the first only in a runner that sends to a broker. A released target is planned under the
   * limits then in force, and one the guard refuses for anything but the phase is not kept again. Not kept: anything decided under the
   * `STOPPING`, `OPERATOR` or `LOCAL_FAILURE` hold; an intent with a client order id the broker
   * answered; an intent whose instrument's net holding is unknown. So a protective stop with a client
   * order id, refused out of hours, is not installed at the open by itself (one without an id is).
   *
   * At release, a kept intent is dropped (`kept_intents_dropped`) if the instrument's holding
   * changed since (except a `TARGET_WEIGHT` intent, which is planned again against the new holding),
   * or if it carries a trigger and a stop now rests on the instrument.
   *
   * Nothing is released while holdings were never read or predate the listing, or while any hold is
   * in force. If this method runs while `OPERATOR` or `LOCAL_FAILURE` holds, it discards every kept
   * intent and every target kept for the phase or the broker (targets kept for the account stay).
   * Halting and resuming without calling it in between discards nothing, so the kept work can still
   * go out after the resume; call `clear_retained_targets` to drop it. A later target or intent for
   * the instrument replaces a retained one, one still queued on the context when this is called included.
   * `PollingLoop` calls this once per iteration; a program driving a `Runner` itself must call it (or
   * `clear_retained_targets`).
   *
   * @return The report of the settlement, empty if nothing was released.
   */
  Report retry_retained_targets() {
    const auto batch = begin_batch();
    confirm_reservations();
    if (guard_.halted(strategy::HaltReason::OPERATOR) || guard_.halted(strategy::HaltReason::LOCAL_FAILURE)) {
      retained_targets_.erase(
        std::remove_if(
          retained_targets_.begin(), retained_targets_.end(),
          [](const RetainedTarget& kept) {
            return kept.for_phase_;
          }
        ),
        retained_targets_.end()
      );
      kept_intents_.clear();
    }
    // What is still queued is newer, and a release would be appended behind it.
    for (const auto& queued : context_.queued()) {
      forget_retained(instruction_instrument(queued));
    }
    if (
      (retained_targets_.empty() && kept_intents_.empty()) ||
      context_.portfolio().as_of_ == std::chrono::system_clock::time_point{} ||
      context_.portfolio().listing_newer_than_holdings() || guard_.blocking_reason() ||
      (intraday_live_ && account_too_old())
    ) {
      return Report{};
    }
    const bool phase_permits = guard_.permits_phase(context_.phase());
    std::vector<RetainedTarget> kept;
    bool released = false;
    const auto as_of = context_.portfolio().as_of_;
    const auto awaiting_broker = [&](const auto& entry) {
      return entry.after_ && !(*entry.after_ < as_of);
    };
    for (auto& entry : retained_targets_) {
      if (
        (entry.for_phase_ && !phase_permits) || awaiting_broker(entry) ||
        (entry.until_accounted_ && owes(entry.target_.instrument_))
      ) {
        kept.push_back(std::move(entry));
        continue;
      }
      context_.submit(std::move(entry.target_));
      released = true;
    }
    retained_targets_ = std::move(kept);
    std::vector<KeptIntent> released_intents;
    if (phase_permits && !kept_intents_.empty()) {
      auto intents = std::move(kept_intents_);
      kept_intents_.clear();
      for (auto& entry : intents) {
        if (awaiting_broker(entry)) {
          kept_intents_.push_back(std::move(entry));
          continue;
        }
        const auto* intent = runner_detail::order_of(entry.intent_);
        const auto held = context_.portfolio().net_quantity_of(runner_detail::instrument_of(entry.intent_));
        const auto gap = held ? decimal_subtract(*held, entry.held_) : std::nullopt;
        // A weight is planned again against the holding at release, so a changed holding does not stop it.
        const bool weight = intent != nullptr && strategy::size_kind_is_target(intent->size().kind());
        const bool same_book = weight || (gap && gap->coefficient() == 0);
        const bool stop_now_rests = intent != nullptr && intent->trigger() && stop_listed(intent->instrument());
        if (!same_book || stop_now_rests) {
          ++kept_intents_dropped_;
          continue;
        }
        if (intraday_live_) {
          released_intents.push_back(entry);
        }
        if constexpr (sends_amounts) {
          std::visit(
            [this](auto& stated) {
              context_.submit(std::move(stated));
            },
            entry.intent_
          );
        } else {
          context_.submit(std::move(entry.intent_));
        }
        released = true;
      }
    }
    if (!released) {
      return Report{};
    }
    // Last in the queue, where `keep_withheld_intent` looks for them.
    releasing_intents_ = std::move(released_intents);
    struct ForgetReleased {
      std::vector<KeptIntent>* releasing_;
      ~ForgetReleased() {
        releasing_->clear();
      }
    } forget_released{&releasing_intents_};
    return settle();
  }

  /**
   * @brief Returns how many order intents are kept for the market phase, an unreachable broker or a
   *   rate limit; see `retry_retained_targets`.
   * @return The number kept now.
   */
  std::size_t intents_kept_for_phase() const noexcept {
    return kept_intents_.size();
  }

  /**
   * @brief Returns how many kept intents were dropped at release, because the holding they were
   *   decided against had changed or a stop now rests.
   * @return The count over the runner's life.
   */
  std::size_t kept_intents_dropped() const noexcept {
    return kept_intents_dropped_;
  }

  /**
   * @brief Returns how many targets are retained, for any reason; see `retry_retained_targets`.
   * @return The number retained now.
   */
  std::size_t targets_retained() const noexcept {
    return retained_targets_.size();
  }

  /**
   * @brief Returns how many retained targets wait for the market phase, an unreachable broker or a
   *   rate limit.
   * @return The number retained now.
   */
  std::size_t targets_retained_for_phase() const noexcept {
    return static_cast<std::size_t>(
      std::count_if(retained_targets_.begin(), retained_targets_.end(), [](const RetainedTarget& kept) {
        return kept.for_phase_;
      })
    );
  }

  /** @brief Discards every retained target and kept intent (`PollingLoop` does this when stopping). */
  void clear_retained_targets() noexcept {
    retained_targets_.clear();
    kept_intents_.clear();
  }

  /**
   * @brief Discards every target waiting on a resting stop (`deferred_targets`). The orders this runner
   *   owes are not touched. `PollingLoop` does this when stopping: nothing a strategy stated before a stop
   *   is to be released after it.
   */
  void clear_deferred_targets() noexcept {
    deferred_targets_.clear();
  }

  /**
   * @brief Returns how many orders a serialized runner owes that a later read could account for without
   *   anything more being sent: not held for an operator, and either no longer listed (filled or gone,
   *   awaiting holdings or history) or withdrawn with the withdrawal accepted.
   *
   * An order that is simply resting is not counted: only a withdrawal changes that. `PollingLoop` reads
   * this to decide whether a stop that closes should read again before its pass.
   *
   * @return The count; zero for a runner that is not serialized.
   */
  std::size_t obligations_awaiting_account() const noexcept {
    if (!serialized()) {
      return 0;
    }
    return static_cast<std::size_t>(
      std::count_if(unconfirmed_.begin(), unconfirmed_.end(), [](const Unconfirmed& entry) {
        return !entry.operator_only_ && (!entry.listed_now_ || entry.withdrawn_);
      })
    );
  }

  /**
   * @brief Tests whether `working` is a row of an order this runner sent whose withdrawal the broker has
   *   already accepted. Such an order is not withdrawn again: a second withdrawal is refused.
   *
   * Acceptance is of the request, not of its result: the order may still fill. The row has to be dated
   * within an hour of the order's send: brokers reuse order numbers from day to day, and an undated row,
   * or one of another day, is not known to be that order.
   *
   * @param working A row of the portfolio's working orders.
   * @return `true` if this runner's accepted withdrawal of that order is on record.
   */
  bool withdrawal_accepted_for(const WorkingOrder<Tag>& working) const {
    if constexpr (keeps_sent_orders_until_listed) {
      for (const auto& entry : unconfirmed_) {
        if (
          entry.withdrawn_ && !entry.ref_.primary_.empty() && working.ref_.primary_ == entry.ref_.primary_ &&
          working.order_.order_id_ == entry.ref_.primary_ && own_row(working.order_, entry)
        ) {
          return true;
        }
      }
    }
    return false;
  }

  /**
   * @brief Releases and settles every waiting target whose stops are no longer listed, without
   *   reading history.
   *
   * Only for a replay, whose ledger is the broker: a stop it withdrew cannot have filled. A live
   * caller uses `retry_deferred`.
   *
   * @return The report of the settlement.
   */
  Report retry_deferred_on_one_snapshot() {
    return release_deferred(nullptr);
  }

  /**
   * @brief Returns how many instructions (placements and cancellations) were not sent because local machinery was unavailable; each leaves the `LOCAL_FAILURE` hold.
   * @return The count over the runner's life.
   */
  std::size_t instructions_unavailable() const noexcept {
    return instructions_unavailable_;
  }

  /**
   * @brief Returns how many cancellations were refused, by the broker or the binding (`RejectedCancel::by_broker_` tells which).
   * @return The count over the runner's life.
   */
  std::size_t cancels_rejected() const noexcept {
    return cancels_rejected_;
  }
  /**
   * @brief Returns how many cancellations a hold refused before sending.
   * @return The count over the runner's life.
   */
  std::size_t cancels_refused() const noexcept {
    return cancels_refused_;
  }
  /**
   * @brief Returns how many cancellations named an order the portfolio does not list.
   * @return The count over the runner's life.
   */
  std::size_t cancels_unresolved() const noexcept {
    return cancels_unresolved_;
  }
  /**
   * @brief Returns how many cancellations had an unknown outcome (the order may or may not have been cancelled).
   * @return The count over the runner's life.
   */
  std::size_t cancels_indeterminate() const noexcept {
    return cancels_indeterminate_;
  }

  /**
   * @brief Returns the broker's code and message for the most recent order it refused
   *   (`SendOutcome::REJECTED`; at KIS, Toss and Kiwoom most refusals are `INDETERMINATE` and not
   *   recorded here).
   * @return The refusal, or `std::nullopt` if none (or the executor cannot report errors, as in a dry
   *   run or replay). A refusal with no detail clears it, so a nonzero `orders_broker_refused` can
   *   sit beside an empty value.
   */
  const std::optional<BrokerRefusal>& last_broker_refusal() const noexcept {
    return last_broker_refusal_;
  }

  /**
   * @brief Returns why reconciliation could not build the most recent instruction it refused.
   *
   * For example, a live weight-sized intent is refused `NO_PORTFOLIO_VALUE` on every pass unless
   * `set_portfolio_value` was called.
   *
   * @return The rejection, or `std::nullopt` if none.
   */
  const std::optional<strategy::Rejection>& last_unbuildable() const noexcept {
    return last_unbuildable_;
  }

  /**
   * @brief Sets how small a drift from a target is not worth an order; see `strategy::TradeTolerance`.
   * @param tolerance The floors; all unset (the default) trades every share.
   */
  void set_trade_tolerance(strategy::TradeTolerance tolerance) {
    tolerance_ = std::move(tolerance);
  }

  /**
   * @brief Sets only the share-count floor of the trade tolerance.
   *
   * Across instruments at different price levels, prefer a notional or fractional floor.
   *
   * @param quantity The smallest drift worth trading, in shares.
   */
  void set_minimum_trade(Decimal64 quantity) {
    tolerance_.minimum_quantity_ = std::move(quantity);
  }

  /**
   * @brief Sets the portfolio's total value, which a weight-sized intent needs live.
   *
   * Without it a weighted intent is refused (`NO_PORTFOLIO_VALUE`). The value is taken to be in each
   * instrument's own currency; use the `Money` overload to state it.
   *
   * @param value The total value.
   */
  void set_portfolio_value(Decimal64 value) {
    portfolio_value_ = std::move(value);
    portfolio_value_currency_.reset();
  }

  /**
   * @brief Sets the portfolio's total value and its currency.
   *
   * A weight on an instrument in another currency is then refused. The value is kept until replaced
   * or cleared with `clear_portfolio_value`.
   *
   * @param value The total value and currency.
   */
  void set_portfolio_value(Money value) {
    portfolio_value_ = std::move(value.amount_);
    portfolio_value_currency_ = std::move(value.currency_);
  }

  /** @brief Forgets the portfolio value, so weighted intents are refused again. */
  void clear_portfolio_value() noexcept {
    portfolio_value_.reset();
    portfolio_value_currency_.reset();
  }

  /**
   * @brief Calls `on_start` and settles what it asked for, the first time it is called.
   *
   * A runner starts once: a later call calls nothing and returns an empty report, and a copy of a
   * started runner is started. It is marked started before the handler runs, so a handler or a
   * settlement that throws is not run again. When `on_start` asks for nothing, nothing is settled.
   *
   * `backtest::Backtester` and `PollingLoop` call it before their first event. A caller driving a
   * runner directly calls it before the first `feed`, `feed_warmup` or `record`; otherwise the
   * strategy decides before it was set up.
   *
   * @return The pass's report.
   */
  Report start() {
    if (started_) {
      return Report{};
    }
    started_ = true;
    const auto batch = begin_batch();
    dispatch::start(strategy_, context_);
    // An empty pass would still observe and confirm.
    if (context_.queued().empty()) {
      return Report{};
    }
    return settle();
  }

  /**
   * @brief Tests whether `start` has been called.
   * @return `true` once `start` has run.
   */
  bool started() const noexcept {
    return started_;
  }

  /**
   * @brief Calls `on_stop` and settles what it asked for.
   *
   * For a caller driving a runner directly; `PollingLoop` uses `notify_stop` during a stop instead.
   * It calls `on_stop` whether or not `start` was called.
   *
   * @return The pass's report.
   */
  Report stop() {
    const auto suspended = suspend_batch();
    dispatch::stop(strategy_, context_);
    return settle();
  }

  /**
   * @brief Calls `on_stop` and settles what it asked for while `PollingLoop`'s `STOPPING` hold stands,
   *   so the strategy's parting orders are refused rather than sent beside the operator's closing
   *   orders.
   * @return The pass's report.
   */
  Report notify_stop() {
    const auto suspended = suspend_batch();
    dispatch::stop(strategy_, context_);
    return settle();
  }

  /**
   * @brief Settles instructions already queued on the context, without calling a handler.
   *
   * `PollingLoop` queues its closing orders and settles them with this.
   *
   * @return The pass's report.
   */
  Report settle_closing() {
    closing_pass_ = true;
    struct EndClosing {
      bool& closing_;
      ~EndClosing() {
        closing_ = false;
      }
    } end_closing{closing_pass_};
    return settle();
  }

  /**
   * @brief Feeds one bar: caches it, sets the last price and the clock to the bar's period end, calls
   *   `on_bar`, and settles what the strategy asked for.
   *
   * Does not compile for a strategy declaring `on_bars` (`takes_bar_slices`): use `record` and
   * `feed(const strategy::BarSlice&)`. Call `start` before the first feed.
   *
   * @param event The bar.
   * @return The pass's report.
   * @throws std::invalid_argument if the bar is not later than the cached series' newest bar.
   */
  Report feed(const strategy::BarEvent& event) {
    refuse_bar_without_books();
    const auto batch = begin_batch();
    return feed_bar(event);
  }

  /**
   * @brief Feeds one bar with the session it began in: under the intraday policy with a session clock,
   *   nothing the pass decides is passed to the executor once that session has ended (a send already
   *   passed to it can still reach the broker after).
   * @param event The bar.
   * @param began_in The session the bar began in.
   * @return The pass's report.
   */
  Report feed(const strategy::BarEvent& event, const strategy::MarketSession& began_in) {
    refuse_bar_without_books();
    const auto batch = begin_batch(&began_in);
    return feed_bar(event);
  }

  /**
   * @brief Feeds one period's bars with the session they began in; see the `strategy::BarEvent` overload.
   * @param slice The period's bars.
   * @param began_in The session they began in.
   * @return The pass's report.
   */
  Report feed(const strategy::BarSlice& slice, const strategy::MarketSession& began_in) {
    refuse_bar_without_books();
    const auto batch = begin_batch(&began_in);
    confirm_reservations();
    dispatch::bars(strategy_, context_, slice);
    return settle();
  }

  /**
   * @brief Says that a source attaches tops to the bars it feeds (`live::SessionSource` with a depth stream, a replay
   *   given books), which lets a strategy declaring `reads_top_of_book` take live bars.
   */
  void expect_books() noexcept {
    books_stated_ = true;
  }

  /**
   * @brief Says that the caller accepts `strategy::BarEvent::top_of_book_` undefined on every bar it feeds, which
   *   lets a strategy declaring `reads_top_of_book` take live bars without books.
   */
  void allow_undefined_book() noexcept {
    books_stated_ = true;
  }

private:
  /** @brief Throws `std::logic_error` if the strategy reads the top of the book and nothing said whether books come. */
  void refuse_bar_without_books() const {
    if constexpr (reads_top_of_book) {
      if (!books_stated_) {
        throw std::logic_error(
          "this strategy reads the top of the book (reads_top_of_book), and nothing said whether books come: feed bars "
          "through a source with a depth stream, call expect_books() where your source attaches tops, or "
          "allow_undefined_book() to run with the top undefined"
        );
      }
    }
  }

  Report feed_bar(const strategy::BarEvent& event) {
    record_bar(event);
    context_.set_last_price(event.instrument_, event.bar_.close_);
    context_.set_now(event.period_end_);
    return handle_bar(event);
  }

  /** @brief The rest of `feed_bar`, once the context holds the bar. */
  Report handle_bar(const strategy::BarEvent& event) {
    confirm_reservations();
    dispatch::bar(strategy_, context_, event);
    return settle();
  }

public:
  /**
   * @brief Feeds one bar as history: like `feed`, but whatever the strategy asks for is discarded
   *   (counted in `warmup_instructions_discarded`).
   *
   * Use it for every bar older than the newest one, so a restart or a backlog does not act on an old
   * signal at today's price. A source of your own should feed a read's new bars in period-end order
   * across instruments, and feed live (with `feed`) only each instrument's newest closed bar, and
   * only if its period ended strictly after every bar fed as history from the same read, across
   * instruments. A newest bar that ties or trails one (a suspended name, or one a bar behind) is
   * history too, or an order could be decided on a stale cross-section at today's price.
   *
   * Does not compile for a strategy declaring `on_bars`: use `record` and `feed_warmup(const
   * strategy::BarSlice&)`. Call `start` before the first feed.
   *
   * @param event The bar.
   * @throws std::invalid_argument if the bar is not later than the cached series' newest bar.
   */
  void feed_warmup(const strategy::BarEvent& event) {
    record_bar(event);
    context_.set_last_price(event.instrument_, event.bar_.close_);
    context_.set_now(event.period_end_);
    const DepthHidden hidden(context_);
    dispatch::bar(strategy_, context_, event);
    warmup_instructions_discarded_ += context_.drain().size();
  }

  /**
   * @brief Prepares one bar for a slice: caches it and sets the last price and the clock to the bar's period
   *   end, without calling a handler or settling.
   *
   * For a strategy declaring `on_bars`, a source records every bar of a period, then delivers the period
   * with `feed(const strategy::BarSlice&)`. Call `start` before the first `record`.
   *
   * @param event The bar.
   * @throws std::invalid_argument if the bar is not later than the cached series' newest bar.
   */
  void record(const strategy::BarEvent& event) {
    record_bar(event);
    context_.set_last_price(event.instrument_, event.bar_.close_);
    context_.set_now(event.period_end_);
  }

  /**
   * @brief Caches one bar without moving the last price or the clock, and without calling a handler.
   *
   * For a bar that arrives after its period was already delivered: its own series stays complete, while
   * a newer price or a later clock is not overwritten by an older bar.
   * With no bar history kept (`records_bar_history`), only checks the bar's order.
   *
   * @param event The bar.
   * @throws std::invalid_argument if the bar is not later than the cached series' newest bar.
   */
  void record_history_only(const strategy::BarEvent& event) {
    record_bar(event);
  }

  /**
   * @brief Delivers one period's bars to `on_bars` and settles what the strategy asked for.
   *
   * Every bar in the slice must have been passed to `record` first; nothing here caches, prices or
   * clocks.
   * With bar history kept, `on_bars` then sees `ctx.bars(id, slice.interval_)` end at the slice's period
   * for every instrument in it.
   *
   * @param slice The period's bars.
   * @return The pass's report.
   */
  Report feed(const strategy::BarSlice& slice) {
    refuse_bar_without_books();
    const auto batch = begin_batch();
    confirm_reservations();
    dispatch::bars(strategy_, context_, slice);
    return settle();
  }

  /**
   * @brief Delivers one period's bars as history: like `feed(const strategy::BarSlice&)`, but whatever
   *   the strategy asks for is discarded (counted in `warmup_instructions_discarded`).
   *
   * Every bar in the slice must have been passed to `record` first. See `feed_warmup(const
   * strategy::BarEvent&)` for which bars are history.
   *
   * @param slice The period's bars.
   */
  void feed_warmup(const strategy::BarSlice& slice) {
    const DepthHidden hidden(context_);
    dispatch::bars(strategy_, context_, slice);
    warmup_instructions_discarded_ += context_.drain().size();
  }

  /**
   * @brief Feeds one record as history: like `feed(const strategy::DataEvent<T>&)`, but whatever the strategy asks
   *   for is discarded (counted in `warmup_instructions_discarded`).
   *
   * @tparam T The record type.
   * @param event The record.
   */
  template <typename T>
  void feed_warmup(const strategy::DataEvent<T>& event) {
    static_assert(
      strategy::strategy_detail::declares_on_data<Strategy>,
      "a record fed to a strategy that declares no on_data would vanish: declare on_data, or feed no records"
    );
    static_assert(std::is_same_v<T, DataRecord>, "a record must be of the strategy's data_type");
    context_.set_now(event.known_at_);
    const DepthHidden hidden(context_);
    dispatch::data(strategy_, context_, event);
    warmup_instructions_discarded_ += context_.drain().size();
  }

  /**
   * @brief Returns how many instructions `feed_warmup` discarded.
   * @return The count over the runner's life.
   */
  std::size_t warmup_instructions_discarded() const noexcept {
    return warmup_instructions_discarded_;
  }

  /**
   * @brief Feeds one quote: sets the last price and the clock, calls `on_quote`, and settles.
   * @param event The quote.
   * @return The pass's report.
   */
  Report feed(const strategy::QuoteEvent& event) {
    const auto batch = begin_batch();
    context_.set_last_price(event.quote_.instrument_, event.quote_.last_price_);
    context_.set_now(event.quote_.received_at_);
    confirm_reservations();
    dispatch::quote(strategy_, context_, event);
    return settle();
  }

  /**
   * @brief Feeds one book: stores it for `ctx.depth` under the instrument subscribed; for a strategy declaring
   *   `on_depth`, then sets the clock to when it was received, calls `on_depth`, and settles.
   *
   * It sets no last price.
   *
   * @param event The book and the instrument subscribed.
   * @return The pass's report; empty for a strategy that does not declare `on_depth`.
   */
  Report feed(const strategy::DepthEvent& event) {
    context_.set_depth(event.instrument_, event.book_);
    if constexpr (!strategy::strategy_detail::declares_on_depth<Strategy>) {
      return Report{};
    } else {
      const auto batch = begin_batch();
      context_.set_now(event.book_.received_at_);
      confirm_reservations();
      dispatch::depth(strategy_, context_, event);
      return settle();
    }
  }

  /**
   * @brief Feeds one record: sets the clock to when it became known, calls `on_data`, and settles.
   *
   * Only for a strategy declaring `on_data`, with a record of its `data_type`: a record fed to any other does
   * not compile, rather than vanish.
   *
   * @tparam T The record type.
   * @param event The record.
   * @return The pass's report.
   */
  template <typename T>
  Report feed(const strategy::DataEvent<T>& event) {
    const auto batch = begin_batch();
    static_assert(
      strategy::strategy_detail::declares_on_data<Strategy>,
      "a record fed to a strategy that declares no on_data would vanish: declare on_data, or feed no records"
    );
    static_assert(std::is_same_v<T, DataRecord>, "a record must be of the strategy's data_type");
    context_.set_now(event.known_at_);
    confirm_reservations();
    dispatch::data(strategy_, context_, event);
    return settle();
  }

  /**
   * @brief Feeds one execution: calls `on_fill` and settles.
   * @param event The fill.
   * @return The pass's report.
   */
  Report feed(const strategy::Fill& event) {
    const auto batch = begin_batch();
    confirm_reservations();
    dispatch::fill(strategy_, context_, event);
    return settle();
  }

  /**
   * @brief Feeds one order update: calls `on_order_update` and settles.
   * @param event The order's new state.
   * @return The pass's report.
   */
  Report feed(const OrderSnapshot& event) {
    const auto batch = begin_batch();
    confirm_reservations();
    dispatch::order_update(strategy_, context_, event);
    return settle();
  }

  /**
   * @brief Feeds a market phase change: sets it on the context, calls `on_phase`, and settles.
   * @param phase The new phase.
   * @return The pass's report.
   */
  Report feed(strategy::MarketPhase phase) {
    return feed_phase(phase, nullptr);
  }

  /**
   * @brief Feeds a market phase change with the session it was announced in: under the intraday
   *   policy with a session clock, nothing `on_phase` asks for is passed to the executor once that
   *   session has ended (a send already passed to it can still reach the broker after).
   * @param phase The new phase.
   * @param announced The session the phase was sampled in.
   * @return The pass's report.
   */
  Report feed(strategy::MarketPhase phase, const strategy::MarketSession& announced) {
    return feed_phase(phase, &announced);
  }

private:
  Report feed_phase(strategy::MarketPhase phase, const strategy::MarketSession* announced) {
    context_.set_phase(phase);
    const auto batch = begin_batch(announced);
    if (batch_session_) {
      batch_session_->phase_ = phase;
    }
    // KIS leaves an expired DAY order's remainder on its row (`rmn_qty`), so its fill is final once the session closed.
    if (strategy::market_phase_session_ended(phase)) {
      for (auto& entry : unconfirmed_) {
        if (time_in_force_expires_at_close(entry.row_.order_.time_in_force_)) {
          entry.session_ended_ = true;
        }
      }
    }
    confirm_reservations();
    dispatch::phase(strategy_, context_, phase);
    return settle();
  }

  /** @brief Records a bar in its series; with no bar history kept, refuses one not later than the series' last. */
  void record_bar(const strategy::BarEvent& event) {
    if constexpr (records_bar_history) {
      context_.record_bar(event);
    } else {
      using Access = context_detail::PortfolioAccess;
      Access::advance_bar_time(Access::bar_time_for(context_, event), event);
    }
  }

  /**
   * @brief Plans and sends what the strategy queued, and returns the report.
   *
   * All cancellations are sent before any order; a guard refusal drops only its own instruction.
   */
  Report settle() {
    // First: the probe must read the broker's report, not the rows `confirm_reservations` puts back.
    observe_sellable_convention();
    confirm_reservations();

    Report report;
    cancel_closing_run_orders(report);
    if (context_.queued().empty() && !batch_session_) {
      kept_this_pass_.clear();
      report.log_ = context_.log().take();
      return report;
    }
    // Built before the instructions are taken, so a failed allocation leaves them queued.
    std::optional<strategy::PortfolioRows> rows;
    if (context_.queued().size() > id_detail::scan_limit) {
      rows.emplace(context_.portfolio());
      rows_replacements_ = context_detail::PortfolioAccess::replacements(context_);
      rows_edits_ = context_detail::PortfolioAccess::runner_edits(context_);
    }
    struct ForgetRows {
      const strategy::PortfolioRows*& rows_;
      ~ForgetRows() {
        rows_ = nullptr;
      }
    } forget_rows{pass_rows_};
    pass_rows_ = rows ? &*rows : nullptr;
    auto instructions = context_.drain();
    kept_this_pass_.clear();
    if (batch_crossed()) {
      instructions.clear();
    }
    drop_superseded_deferred(instructions);
    std::vector<strategy::PlannedOrder> pending;
    // The instruction behind each pending order, aligned with `pending`.
    std::vector<const Queued*> origin;
    const auto restated_later = [&instructions](const Queued& source) {
      const auto instrument = instruction_instrument(source);
      const auto* const end = instructions.data() + instructions.size();
      for (const auto* later = &source + 1; later < end; ++later) {
        if (instruction_instrument(*later) == instrument) {
          return true;
        }
      }
      return false;
    };

    // One withdrawal per order per pass: a broker refuses the second.
    // The row stays in the view: an accepted withdrawal is only a request, and the order may still fill.
    std::vector<OrderRef<Tag>> attempted;
    const auto attempt_cancel = [this, &attempted, &report](const OrderRef<Tag>& ref) {
      // Two empty references compare equal but are two cancellations.
      if (!ref.primary_.empty() || !ref.secondary_.empty()) {
        for (const auto& seen : attempted) {
          if (seen == ref) {
            return;
          }
        }
        attempted.push_back(ref);
      }
      send_cancel(ref, report, /*fenced=*/true);
    };
    std::vector<InstrumentId> claimed;
    std::vector<KeptIntent> kept_after_pass;

    for (const auto& instruction : instructions) {
      if (batch_crossed()) {
        break;
      }
      forget_retained(instruction_instrument(instruction));
      if (const auto* cancel = std::get_if<strategy::CancelIntent<Tag>>(&instruction)) {
        attempt_cancel(cancel->ref_);
        continue;
      }

      const auto planned = plan_for(instruction);
      // Before any cancellation goes out, or a reprice could become a bare withdrawal.
      const bool would_cancel = !planned.cancel_.empty();
      if (const auto reason = plan_withhold_reason(would_cancel)) {
        // A held plan that only places is left to the guard, which reports the hold per order.
        const bool data_is_missing = *reason != WithheldPlanReason::PLACEMENT_HELD;
        if (data_is_missing || would_cancel) {
          ++plans_withheld_;
          std::string detail = withhold_detail(*reason);
          if (data_is_missing) {
            if (retain_withheld(instruction)) {
              detail = "retained for the next holdings read";
            } else if (keep_withheld_intent(instruction, instructions, *reason, kept_after_pass)) {
              detail = "kept for the next fresh holdings read";
            } else if (
              *reason == WithheldPlanReason::PORTFOLIO_SUPERSEDED &&
              std::holds_alternative<strategy::OrderIntent>(instruction)
            ) {
              detail = "dropped: an order intent states a size against the mis-ordered picture";
            }
          }
          report.withheld_plans_.push_back(
            WithheldPlan<Tag>{
              *reason,
              instruction_instrument(instruction),
              instruction_tag(instruction),
              planned.cancel_,
              planned.place_.size(),
              std::move(detail),
            }
          );
          continue;
        }
      }
      // Decided before any withdrawal goes, or a stop could go with nothing to follow it.
      const bool defers = !planned.cancel_.empty() &&
        std::any_of(planned.rejected_.begin(), planned.rejected_.end(), [](const strategy::Rejection& rejection) {
          return rejection.reason_ == strategy::RejectReason::STOP_ORDER_RESTING;
        });
      if (serialized() && (!planned.place_.empty() || defers)) {
        std::optional<std::string> hold;
        for (const auto& order : planned.place_) {
          hold = serial_hold(order.instrument_, claimed);
          if (hold) {
            break;
          }
        }
        if (!hold && defers) {
          hold = serial_hold(instruction_instrument(instruction), claimed);
        }
        if (hold) {
          ++plans_withheld_;
          if (retain_withheld(instruction, /*for_phase=*/false, context_.portfolio().as_of_)) {
            *hold += "; retained for a later holdings read";
          }
          report.withheld_plans_.push_back(
            WithheldPlan<Tag>{
              WithheldPlanReason::AWAITING_CONFIRMATION,
              instruction_instrument(instruction),
              instruction_tag(instruction),
              planned.cancel_,
              planned.place_.size(),
              std::move(*hold),
            }
          );
          continue;
        }
        for (const auto& order : planned.place_) {
          claimed.push_back(order.instrument_);
        }
        if (defers) {
          claimed.push_back(instruction_instrument(instruction));
        }
      }
      // The withdrawals still go out, so nothing is reported as withheld.
      if (serialized() && planned.place_.empty() && !defers && withdraws_owed(instruction, planned.cancel_)) {
        retain_withheld(instruction, /*for_phase=*/false, context_.portfolio().as_of_, /*until_accounted=*/true);
      }
      for (const auto& ref : planned.cancel_) {
        attempt_cancel(ref);
      }
      defer_if_waiting_on_stop(instruction, planned);
      for (const auto& rejection : planned.rejected_) {
        ++orders_unbuildable_;
        last_unbuildable_ = rejection;
        report.rejected_.push_back(rejection);
      }
      for (const auto& order : planned.place_) {
        pending.push_back(order);
        origin.push_back(&instruction);
      }
    }
    kept_intents_.insert(
      kept_intents_.end(), std::make_move_iterator(kept_after_pass.begin()),
      std::make_move_iterator(kept_after_pass.end())
    );
    // Placements change the portfolio, so the index ends here.
    pass_rows_ = nullptr;

    strategy::GuardInputs inputs;
    // The send's instant, not the bar's: a kept target goes out between bars.
    inputs.now_ = send_instant();
    inputs.phase_ = context_.phase();

    // The context's portfolio plus what this pass sent; copied only before the first call that can change it.
    std::optional<strategy::Portfolio<Tag>> reserved_view;
    const auto view = [&]() -> const strategy::Portfolio<Tag>& {
      return reserved_view ? *reserved_view : context_.portfolio();
    };
    const auto reserve_for_later =
      [&](
        std::size_t at, const strategy::PlannedOrder& order, const std::optional<OrderRef<Tag>>& ref,
        const auto*... amount
      ) {
        if (!reserved_view || at + 1 == pending.size()) {
          return;
        }
        reserve(
          *reserved_view, order, inputs.reference_price_, inputs.order_currency_, ref,
          guard_.limits().enforce_buying_power_, amount...
        );
      };
    if (!pending.empty() && guard_.limits().max_gross_exposure_) {
      inputs.exposure_basis_ = exposure_basis_for(view(), pending);
    }
    if (run_ && !pending.empty()) {
      run_pass_inputs(view(), inputs);
    }
    for (std::size_t at = 0; at < pending.size(); ++at) {
      auto& order = pending[at];
      const auto& source_instruction = *origin[at];
      if (guard_.halted(strategy::HaltReason::LOCAL_FAILURE)) {
        ++instructions_unavailable_;
        report.unavailable_.push_back(
          WithheldOrder{
            WithheldReason::LOCAL_FAILURE,
            order,
            guard_.hold_detail(strategy::HaltReason::LOCAL_FAILURE),
          }
        );
        continue;
      }
      if (ledger_.requires_reconcile(order.instrument_)) {
        ++orders_reconcile_withheld_;
        std::string detail(ledger_.detail(order.instrument_));
        if (
          serialized() && !restated_later(source_instruction) &&
          retain_withheld(source_instruction, /*for_phase=*/false, context_.portfolio().as_of_)
        ) {
          detail += "; retained for a later holdings read";
        }
        report.withheld_.push_back(WithheldOrder{WithheldReason::RECONCILE_REQUIRED, order, std::move(detail)});
        continue;
      }

      // Again at the send: an earlier order in this pass may hold the instrument.
      std::optional<Decimal64> baseline;
      if (serialized()) {
        if (auto hold = serial_hold(order.instrument_, {})) {
          ++orders_awaiting_confirmation_;
          if (retain_withheld(source_instruction, /*for_phase=*/false, context_.portfolio().as_of_)) {
            *hold += "; retained for a later holdings read";
          }
          report.withheld_.push_back(WithheldOrder{WithheldReason::AWAITING_CONFIRMATION, order, std::move(*hold)});
          continue;
        }
        baseline = context_.portfolio().net_quantity_of(order.instrument_);
      }

      fill_sellable_if_needed(reserved_view, pending.size() - at, order);

      inputs.reference_price_ = context_.last_price(order.instrument_);
      const auto* reference = context_.find_instrument(order.instrument_);
      inputs.order_currency_ = reference ? std::optional<Currency>(reference->currency_) : std::nullopt;
      if (run_) {
        inputs.run_holding_ =
          order.side_ == OrderSide::SELL ? run_holding_for(view(), order.instrument_) : std::nullopt;
      }
      // `evaluate`, not `check`, which drops `admitted_outside_phase_`.
      auto decision = with_amount(source_instruction, [&](const auto*... amount) {
        return guard_.evaluate(order, view(), inputs, amount...);
      });
      if (decision.rejection_) {
        if (order.price_would_have_been_clamped_) {
          ++unclamped_orders_refused_;
        }
        ++orders_guard_refused_;
        if (decision.rejection_->reason_ == strategy::GuardReason::PHASE_NOT_PERMITTED && keep_for_phase_) {
          retain_for_phase(source_instruction);
        }
        report.refused_.push_back(std::move(*decision.rejection_));
        continue;
      }

      // Before the send, so the copy cannot fail after it.
      if (!reserved_view && at + 1 < pending.size()) {
        reserved_view = context_.portfolio();
        reserved_view->working_.reserve(reserved_view->working_.size() + pending.size() - at);
      }

      // Resolved here, so the journal, the reserved row and the report name the venue the broker is asked for.
      order.venue_ = requested_route(order.venue_);
      if (batch_crossed()) {
        break;
      }
      const auto outcome = with_amount(source_instruction, [&](const auto*... amount) {
        return place_order(order, baseline, amount...);
      });
      if (decision.admitted_outside_phase_ && send_outcome_reached_broker(outcome)) {
        ++sends_outside_permitted_phase_;
      }
      if (order.price_would_have_been_clamped_) {
        if (outcome == SendOutcome::REJECTED) {
          ++unclamped_orders_rejected_;
        } else if (outcome == SendOutcome::REFUSED_LOCALLY) {
          ++unclamped_orders_refused_;
        }
      }
      // After every outcome: a journal write can fail after the broker answered.
      note_executor_failure(send_outcome_is_local_failure(outcome));
      switch (outcome) {
        case SendOutcome::ACCEPTED:
          guard_.note_sent(inputs.now_);
          ++placements_at_broker_;
          spend_run_cash(order, inputs);
          with_amount(source_instruction, [&](const auto*... amount) {
            reserve_for_later(at, order, last_ref(), amount...);
            persist_reservation(order, inputs.reference_price_, inputs.order_currency_, last_ref(), amount...);
            track_unconfirmed(order, last_ref(), /*indeterminate=*/false, baseline, amount...);
          });
          if (lists_sends_) {
            report.would_place_.push_back(std::move(order));
          }
          break;
        case SendOutcome::REJECTED:
          // The broker counts a refused request too.
          guard_.note_sent(inputs.now_);
          ++orders_broker_refused_;
          // Not one refused for an opposite order: the session opening says nothing about that order.
          if (decision.admitted_outside_phase_) {
            if (keep_for_phase_ && !last_error_is(broker_refused_for_opposing_order)) {
              retain_for_phase(source_instruction, /*broker_answered=*/true);
            }
          } else if (last_error_is(broker_rate_limited)) {
            // A rate-limited request (KIS `EGW00201`) was not processed, so a retry cannot double it.
            retain_for_phase(source_instruction, /*broker_answered=*/true, context_.portfolio().as_of_);
          }
          note_broker_refusal(order);
          report.rejected_.push_back(
            strategy::Rejection{strategy::RejectReason::BROKER_REFUSED, order.instrument_, order.tag_}
          );
          break;
        case SendOutcome::INDETERMINATE:
          guard_.note_sent(inputs.now_);
          // The order may exist, and no listing read before now can show it.
          ++placements_at_broker_;
          ledger_.mark(order.instrument_, "an order request has an unknown outcome");
          ++orders_indeterminate_;
          note_run_unknown(order, inputs);
          // No reference: `last_ref()` still names the previous accepted order.
          if constexpr (keeps_sent_orders_until_listed) {
            if (serialized() || runner_detail::reports_last_ref<Executor>::value) {
              with_amount(source_instruction, [&](const auto*... amount) {
                reserve_for_later(at, order, std::nullopt, amount...);
                persist_reservation(order, inputs.reference_price_, inputs.order_currency_, std::nullopt, amount...);
                track_unconfirmed(order, std::nullopt, /*indeterminate=*/true, baseline, amount...);
              });
            }
          }
          report.indeterminate_.push_back(std::move(order));
          break;
        case SendOutcome::REFUSED_LOCALLY:
          // Nothing was sent, so no `note_sent`: the broker counted nothing.
          ++orders_binding_refused_;
          if (decision.admitted_outside_phase_) {
            if (keep_for_phase_) {
              retain_for_phase(source_instruction);
            }
          } else if (last_error_is(broker_unreachable)) {
            // Offered again only after newer holdings: each retry into a dead connection waits out a timeout.
            retain_for_phase(source_instruction, /*broker_answered=*/false, context_.portfolio().as_of_);
          }
          report.rejected_.push_back(
            strategy::Rejection{strategy::RejectReason::BINDING_REFUSED, order.instrument_, order.tag_}
          );
          break;
        case SendOutcome::UNAVAILABLE:
          // Nothing was sent: no `note_sent`, and no ledger mark.
          ++instructions_unavailable_;
          report.unavailable_.push_back(
            WithheldOrder{
              WithheldReason::LOCAL_FAILURE,
              order,
              guard_.halted(strategy::HaltReason::LOCAL_FAILURE) ?
                guard_.hold_detail(strategy::HaltReason::LOCAL_FAILURE) :
                std::string("local machinery refused to send"),
            }
          );
          break;
      }
    }

    // These point into the pass's instructions.
    kept_this_pass_.clear();
    report.log_ = context_.log().take();
    return report;
  }

  /** @brief Asks the broker what a sell may sell, when that limit is enforced and the portfolio lacks the figure. */
  void fill_sellable_if_needed(
    std::optional<strategy::Portfolio<Tag>>& reserved_view, std::size_t orders_left, const strategy::PlannedOrder& order
  ) {
    if constexpr (runner_detail::fills_sellable<Executor>::value) {
      if (!guard_.limits().enforce_sellable_quantity_ || order.side_ != OrderSide::SELL) {
        return;
      }
      if ((reserved_view ? *reserved_view : context_.portfolio()).sellable_quantity_of(order.instrument_)) {
        return;
      }
      // The view is fixed before the executor is asked: it may replace the context's portfolio meanwhile.
      if (!reserved_view) {
        reserved_view = context_.portfolio();
        reserved_view->working_.reserve(reserved_view->working_.size() + orders_left);
      }
      const auto answered = executor_.sellable_quantity(order.instrument_);
      if (!answered) {
        // Left absent, not zero, so the guard refuses.
        return;
      }
      write_sellable(*reserved_view, order.instrument_, *answered);
      auto persisted = context_.portfolio();
      write_sellable(persisted, order.instrument_, *answered);
      context_.set_portfolio(std::move(persisted));
    } else {
      static_cast<void>(reserved_view);
      static_cast<void>(orders_left);
      static_cast<void>(order);
    }
  }

  /** @brief Sends one order, with its baseline when serialized. */
  template <typename... Amount>
  SendOutcome place_order(
    const strategy::PlannedOrder& order, [[maybe_unused]] const std::optional<Decimal64>& baseline,
    [[maybe_unused]] const Amount*... amount
  ) {
    if constexpr (can_serialize) {
      if (serialized()) {
        if constexpr (sizeof...(Amount) > 0 && runner_detail::places_amounts<Executor>::value) {
          if ((amount && ...)) {
            return executor_.place(order, baseline, *amount...);
          }
        }
        return executor_.place(order, baseline);
      }
    }
    return executor_.place(order);
  }

  /** @brief Calls `call` with the amount `instruction` spends, or null. */
  template <typename Call>
  static auto with_amount([[maybe_unused]] const Queued& instruction, Call&& call) {
    if constexpr (sends_amounts) {
      return call(std::get_if<strategy::AmountIntent>(&instruction));
    } else {
      return call();
    }
  }

  /** @brief The venue the executor sends an order asking for `asked` to; `asked` where it does not route. */
  Venue requested_route(Venue asked) const {
    if constexpr (runner_detail::resolves_route<Executor>::value) {
      return executor_.requested_route(asked);
    } else {
      return asked;
    }
  }

  /** @brief The broker's reference for the order just accepted, if the executor reports one. */
  std::optional<OrderRef<Tag>> last_ref() const {
    if constexpr (runner_detail::reports_last_ref<Executor>::value) {
      return executor_.last_ref();
    } else {
      return std::nullopt;
    }
  }

  /** @brief What a run's order filled and cost, from its own dated history row. */
  struct RunBooking {
    /** @brief The quantity booked, equal to the order's `expected_` when taken. */
    Decimal64 filled_;
    /** @brief The row's filled amount, else its average price times `filled_`. */
    Money amount_;
    /** @brief The commission, if the row states it. */
    std::optional<Money> commission_;
    /** @brief The tax, if the row states it. */
    std::optional<Money> tax_;
  };

  /** @brief A run order's booking for its `CONFIRMED` line, with a note when its fees exceed the estimate. */
  struct RunBooked {
    std::shared_ptr<const RunRecord> record_;
    std::string note_;
  };

  /** @brief Whether the runner settles a buy's fee taken from what it bought. */
  static constexpr bool settles_base_fee =
    has_base_fee && keeps_sent_orders_until_listed && runner_detail::serializes<Executor>::value;

  static constexpr bool settles_amounts =
    sends_amounts && keeps_sent_orders_until_listed && runner_detail::serializes<Executor>::value;

  /** @brief A sent order that holdings do not show in full yet; see `unconfirmed_orders`. */
  struct Unconfirmed : runner_detail::BaseFeeState<settles_base_fee> {
    /** @brief Empty while the order's outcome is unknown. */
    OrderRef<Tag> ref_;
    InstrumentId instrument_;
    OrderSide side_{OrderSide::BUY};
    /** @brief What it should fill: its quantity, or less once its history says so. */
    Decimal64 expected_;
    /** @brief The instrument's net holding when it was sent. */
    Decimal64 baseline_;
    /** @brief The reserved row `reserve` wrote for it. */
    WorkingOrder<Tag> row_;
    std::chrono::system_clock::time_point sent_at_{};
    /** @brief Whether any listing has carried it. */
    bool listed_{false};
    /** @brief Whether the latest listing carries it. */
    bool listed_now_{false};
    /** @brief Whether the broker accepted this runner's withdrawal of it. */
    bool withdrawn_{false};
    /** @brief Whether an ended history row has capped `expected_`. */
    bool settled_{false};
    /** @brief Whether it is a DAY order whose session has closed since. */
    bool session_ended_{false};
    /** @brief Whether the current `confirm_from_history` looked for it. */
    bool consulted_{false};
    /** @brief Whether the history, read past the timeout, had no ended row for it. */
    bool history_missed_{false};
    /** @brief The quantity nothing explains, as of the last rebuild. */
    Decimal64 residual_;
    /** @brief Since when some quantity has been unexplained. */
    std::optional<std::chrono::system_clock::time_point> unexplained_since_;
    /** @brief The order's journal line, in serialized mode. */
    std::optional<JournalEntry> journal_;
    /** @brief Whether `ref_` is the broker's own from acceptance, so a cancellation can be built from it. */
    bool broker_ref_{false};
    /** @brief Whether it was restored from the journal, so its history is read once even if no listing carried it. */
    bool restored_{false};
    /** @brief Whether only an operator may account for it (`release_obligations`). */
    bool operator_only_{false};
    /** @brief Whether its timeout was counted. */
    bool noticed_{false};
    /** @brief Whether acceptance or a dated history row confirmed its name; a listed one may be another day's order. */
    bool identified_{false};
    runner_detail::AmountState<settles_amounts> by_amount_;
    /** @brief When the holdings it was decided against were read. */
    std::chrono::system_clock::time_point baseline_at_{};
    /** @brief Why it is held for an operator, until its `HELD` line is written. */
    std::string unwritten_hold_;
    /** @brief Whether it is a run budget's order, booked in the run's ledger. */
    bool run_order_{false};
    /** @brief Whether holdings show its fill but no history row has booked it yet. */
    bool awaiting_booking_{false};
    /** @brief What it filled and cost; cleared whenever `expected_` changes. */
    std::optional<RunBooking> booking_;
  };

  /** @brief `track_unconfirmed` for a serialized runner: every order, named or not, with its baseline. */
  void track_serialized(
    const strategy::PlannedOrder& order, const std::optional<OrderRef<Tag>>& ref, bool indeterminate,
    const Decimal64& baseline
  ) {
    const auto& portfolio = context_.portfolio();
    Unconfirmed entry;
    if (ref && !indeterminate) {
      entry.ref_ = *ref;
      entry.broker_ref_ = !ref->primary_.empty();
      entry.identified_ = entry.broker_ref_;
    }
    entry.baseline_at_ = portfolio.as_of_;
    entry.instrument_ = order.instrument_;
    entry.side_ = order.side_;
    entry.expected_ = order.quantity_;
    entry.baseline_ = baseline;
    entry.row_ = portfolio.working_.back();
    entry.sent_at_ = freshness_instant();
    entry.residual_ = order.quantity_;
    entry.journal_ = executor_.last_entry();
    entry.run_order_ = run_.has_value();
    if (entry.sent_at_ != std::chrono::system_clock::time_point{}) {
      entry.unexplained_since_ = entry.sent_at_;
    }
    unconfirmed_.push_back(std::move(entry));
  }

  /** @brief Whether a reserved row carries the reference the broker gave at acceptance. */
  bool cancellable_reservation(const WorkingOrder<Tag>& working) const {
    if (working.ref_.primary_.empty()) {
      return false;
    }
    for (const auto& entry : unconfirmed_) {
      if (is_reserved_row_of(working, entry)) {
        return entry.broker_ref_;
      }
    }
    return true;
  }

  /**
   * @brief Accounts for each serialized order holdings or history explain, and rebuilds the reserved row of the rest.
   *
   * Holdings or a listing that show more than an order can explain hold it for an operator; a timeout releases nothing.
   */
  void confirm_serialized(strategy::Portfolio<Tag>& portfolio, std::chrono::system_clock::time_point now) {
    const auto zero = Decimal64::parse("0");
    const auto epoch = std::chrono::system_clock::time_point{};
    const auto equal = [](const Decimal64& a, const Decimal64& b) {
      return !decimal_less(a, b) && !decimal_less(b, a);
    };
    for (auto at = unconfirmed_.begin(); at != unconfirmed_.end();) {
      auto& entry = *at;
      persist_hold(entry);
      entry.awaiting_booking_ = false;
      // A read older than the one the order was decided against says nothing.
      const bool read = portfolio.as_of_ != epoch && !(portfolio.as_of_ < entry.baseline_at_);
      // What is still listed cannot have reached holdings.
      Decimal64 listed = zero;
      entry.listed_now_ = false;
      std::optional<Decimal64> listed_filled;
      if (const auto* working = broker_row_for(portfolio, entry)) {
        entry.listed_ = true;
        entry.listed_now_ = true;
        listed =
          decimal_subtract(working->order_.quantity_, working->order_.execution_.filled_quantity_).value_or(zero);
        listed_filled = working->order_.execution_.filled_quantity_;
      }
      // Held at once: the next listing may no longer show the contradiction.
      if (
        listed_filled && !entry.operator_only_ &&
        ((!entry.by_amount_.sent_ && decimal_less(entry.row_.order_.quantity_, *listed_filled)) ||
          (entry.settled_ && decimal_less(entry.expected_, *listed_filled)))
      ) {
        hold_for_operator(
          entry,
          "an order this runner sent" + named(entry) + " is listed with " + listed_filled->str() +
            " filled, more than " +
            (entry.settled_ ? "its history said it ended with (" + entry.expected_.str() + ")" : "it was for")
        );
      }
      std::optional<Decimal64> held;
      std::optional<Decimal64> moved;
      if (read) {
        held = portfolio.net_quantity_of(entry.instrument_);
        if (held) {
          moved = entry.side_ == OrderSide::BUY ?
            decimal_subtract(*held, entry.baseline_) :
            decimal_subtract(entry.baseline_, *held);
        }
      }
      const bool is_named = !entry.ref_.primary_.empty();
      if (
        !entry.operator_only_ && is_named && entry.identified_ && !entry.listed_now_ &&
        !runner_detail::awaits_own_row(entry)
      ) {
        const bool ending =
          entry.expected_.coefficient() == 0 || (moved && equal(*moved, runner_detail::expected_in_holdings(entry)));
        const auto booked = ending && run_ && entry.run_order_ ? run_booking_of(entry) : std::nullopt;
        if (entry.expected_.coefficient() == 0) {
          if (discharge(entry, std::nullopt, "its own history row shows it ended with nothing filled", booked)) {
            at = unconfirmed_.erase(at);
            continue;
          }
        } else if (moved && equal(*moved, runner_detail::expected_in_holdings(entry))) {
          if (run_ && entry.run_order_ && !booked) {
            entry.awaiting_booking_ = true;
          } else if (
            discharge(
              entry, held,
              "holdings show " + held->str() + ": its baseline " + entry.baseline_.str() + " and the " +
                entry.expected_.str() + " it filled",
              booked
            )
          ) {
            set_boundary(entry.instrument_, portfolio.as_of_, /*strict=*/false);
            at = unconfirmed_.erase(at);
            continue;
          }
        } else if (moved && decimal_less(runner_detail::expected_in_holdings(entry), *moved)) {
          hold_for_operator(
            entry,
            "holdings moved " + moved->str() + " from the baseline " + entry.baseline_.str() + ", more than the " +
              runner_detail::expected_in_holdings(entry).str() + " an order this runner sent" + named(entry) +
              " can explain"
          );
        }
      }

      Decimal64 covered = zero;
      const auto fillable = decimal_subtract(runner_detail::expected_in_holdings(entry), listed).value_or(zero);
      if (!entry.operator_only_ && moved && decimal_less(zero, *moved) && decimal_less(zero, fillable)) {
        covered = decimal_less(*moved, fillable) ? *moved : fillable;
      }
      auto residual = decimal_subtract(fillable, covered).value_or(runner_detail::expected_in_holdings(entry));
      const bool explained = !decimal_less(zero, residual);
      if (explained && !entry.awaiting_booking_ && !runner_detail::awaits_own_row(entry)) {
        mark_explained(entry);
        ++at;
        continue;
      }
      entry.residual_ = explained ? zero : residual;
      // A restored order's clock starts with the first real instant, not the epoch.
      if (!entry.unexplained_since_ && now != epoch) {
        entry.unexplained_since_ = now;
      }
      if constexpr (settles_base_fee) {
        // The gap may be the fee of what it filled so far, which the history states once it ends.
        if (entry.side_ == OrderSide::BUY && entry.listed_now_) {
          entry.unexplained_since_.reset();
          entry.history_missed_ = false;
        }
      }
      if constexpr (settles_amounts) {
        // Its row is read once it leaves the open listing, with a full timeout from there.
        if (runner_detail::awaits_own_row(entry) && entry.listed_now_) {
          entry.unexplained_since_.reset();
          entry.history_missed_ = false;
        }
      }
      if (
        !entry.noticed_ && !entry.operator_only_ && (entry.settled_ || entry.history_missed_ || !is_named) &&
        (!entry.awaiting_booking_ || entry.history_missed_) && timed_out(entry, now) &&
        portfolio.as_of_ - *entry.unexplained_since_ > confirmation_timeout_
      ) {
        // A named one marks no ledger: the mark would outlive the holdings that account for it.
        entry.noticed_ = true;
        ++orders_unconfirmed_timed_out_;
        if (!is_named) {
          ledger_.mark(
            entry.instrument_,
            "an order this runner sent" + named(entry) +
              " was not accounted for by holdings within the confirmation timeout; it still holds the instrument"
          );
        }
      }
      // Beside the broker's own row for the same order it would count twice.
      if (!is_named && ledger_.requires_reconcile(entry.instrument_)) {
        ++at;
        continue;
      }
      if (!explained) {
        rebuild_residual_row(portfolio, entry, residual);
      }
      ++at;
    }
  }

  /** @brief When an instrument's last order was accounted for; an older holdings read cannot size the next one. */
  struct Boundary {
    InstrumentId instrument_;
    std::chrono::system_clock::time_point at_{};
    /** @brief Whether the read must be later than `at_`, not equal to it. */
    bool strict_{false};
  };

  /** @brief Records `instrument`'s boundary, keeping the later one. */
  void set_boundary(const InstrumentId& instrument, std::chrono::system_clock::time_point at, bool strict) {
    for (auto& boundary : boundaries_) {
      if (boundary.instrument_ == instrument) {
        if (boundary.at_ < at || (!(at < boundary.at_) && strict)) {
          boundary.at_ = at;
          boundary.strict_ = strict;
        }
        return;
      }
    }
    boundaries_.push_back(Boundary{instrument, at, strict});
  }

  /** @brief Why the holdings in hand cannot be the baseline of an order on `instrument`, or nothing. */
  std::optional<std::string> baseline_missing(const InstrumentId& instrument) const {
    const auto& portfolio = context_.portfolio();
    if (portfolio.as_of_ == std::chrono::system_clock::time_point{}) {
      return std::string("holdings have not been read, so the order would have no baseline");
    }
    if (!portfolio.net_quantity_of(instrument)) {
      return std::string("the holding's rows do not add up, so the order would have no baseline");
    }
    for (const auto& boundary : boundaries_) {
      if (
        boundary.instrument_ == instrument &&
        (boundary.strict_ ? !(boundary.at_ < portfolio.as_of_) : portfolio.as_of_ < boundary.at_)
      ) {
        return std::string(
          "the holdings were read before the last order on this instrument was accounted for; waiting for a "
          "newer read"
        );
      }
    }
    return std::nullopt;
  }

  /**
   * @brief Why a serialized runner may not place on `instrument` now, or nothing.
   *
   * `claimed`: the instruments an earlier plan in this pass places on.
   */
  std::optional<std::string> serial_hold(
    const InstrumentId& instrument, const std::vector<InstrumentId>& claimed
  ) const {
    if (!can_serialize) {
      return std::string(
        "this runner journals to a broker but cannot serialize its orders (it needs a broker that lists working "
        "orders, and an executor with last_entry and record); see allow_overlapping_orders"
      );
    }
    if (!recovered_) {
      return std::string("nothing is placed before runner::recover_runner has run");
    }
    for (const auto& entry : unconfirmed_) {
      if (!(entry.instrument_ == instrument)) {
        continue;
      }
      switch (state_of(entry)) {
        case ObligationState::OPERATOR:
          return "an order on this instrument" + named(entry) + " is held for an operator (release_obligations)";
        case ObligationState::UNNAMED:
          return std::string("an order on this instrument has an unknown outcome and no sweep has named it");
        case ObligationState::NAMED:
        case ObligationState::NONE:
          break;
      }
      return "an order on this instrument" + named(entry) + " is not yet accounted for by holdings";
    }
    for (const auto& id : claimed) {
      if (id == instrument) {
        return std::string("an earlier instruction in this pass places on this instrument");
      }
    }
    return baseline_missing(instrument);
  }

  static std::string named(const Unconfirmed& entry) {
    return entry.ref_.primary_.empty() ? std::string() : " (" + entry.ref_.primary_ + ")";
  }

  /** @brief Whether a status ends the order itself; a replacement, or a refused change, does not. */
  static bool ends_the_order(OrderStatus status) noexcept {
    switch (status) {
      case OrderStatus::FILLED:
      case OrderStatus::CANCELED:
      case OrderStatus::REJECTED:
        return true;
      case OrderStatus::UNKNOWN:
      case OrderStatus::PENDING:
      case OrderStatus::PENDING_CANCEL:
      case OrderStatus::PENDING_REPLACE:
      case OrderStatus::PARTIAL_FILLED:
      case OrderStatus::CANCEL_REJECTED:
      case OrderStatus::REPLACE_REJECTED:
      case OrderStatus::REPLACED:
        return false;
    }
    return false;
  }

  /**
   * @brief Whether `row` is `entry`'s own order: same number, instrument and side, and dated near its send.
   *
   * An undated row is not: brokers reuse order numbers on other days.
   */
  bool own_row(const OrderSnapshot& row, const Unconfirmed& entry) const {
    return row.order_id_ == entry.ref_.primary_ && row.instrument_ == entry.instrument_ && row.side_ == entry.side_ &&
      row.ordered_at_ && !(*row.ordered_at_ < entry.sent_at_ - order_time_tolerance_) &&
      !(entry.sent_at_ + order_time_tolerance_ < *row.ordered_at_);
  }

  /**
   * @brief The history row that settles a serialized order, or null if any is undated, not ended or disagrees.
   *
   * `CANCEL_REJECTED` beside `CANCELED` leaves it unsettled: the history's pages can disagree on whether it ended.
   */
  const OrderSnapshot* ended_row_for(const std::vector<OrderSnapshot>& evidence, const Unconfirmed& entry) const {
    const OrderSnapshot* found = nullptr;
    for (const auto& row : evidence) {
      if (row.order_id_ != entry.ref_.primary_ || !(row.instrument_ == entry.instrument_) || row.side_ != entry.side_) {
        continue;
      }
      if (row.ordered_at_ && !own_row(row, entry)) {
        continue;
      }
      if (
        !row.ordered_at_ || !ends_the_order(row.status_) ||
        (!entry.by_amount_.sent_ && decimal_less(entry.row_.order_.quantity_, row.execution_.filled_quantity_)) ||
        (found != nullptr &&
          (decimal_less(found->execution_.filled_quantity_, row.execution_.filled_quantity_) ||
            decimal_less(row.execution_.filled_quantity_, found->execution_.filled_quantity_)))
      ) {
        return nullptr;
      }
      found = &row;
    }
    return found;
  }

  /** @brief What a serialized order owes: held for an operator, unnamed, or named and waiting. */
  static ObligationState state_of(const Unconfirmed& entry) noexcept {
    return entry.operator_only_ ?
      ObligationState::OPERATOR :
      entry.ref_.primary_.empty() ?
      ObligationState::UNNAMED :
      ObligationState::NAMED;
  }

  /**
   * @brief Takes in what history rows say of each named order: confirms its name and caps its fill once it ended.
   *
   * A row that contradicts what is known holds the order for an operator.
   */
  void examine_evidence(const std::vector<OrderSnapshot>& evidence) {
    if (run_writes_closed()) {
      return;
    }
    const auto now = freshness_instant();
    const auto differ = [](const Decimal64& a, const Decimal64& b) {
      return decimal_less(a, b) || decimal_less(b, a);
    };
    for (auto& entry : unconfirmed_) {
      if (entry.operator_only_ || entry.ref_.primary_.empty()) {
        continue;
      }
      std::optional<std::string> contradiction;
      for (const auto& row : evidence) {
        if (!own_row(row, entry)) {
          continue;
        }
        entry.identified_ = true;
        const auto& filled = row.execution_.filled_quantity_;
        if (!entry.by_amount_.sent_ && decimal_less(entry.row_.order_.quantity_, filled)) {
          contradiction = "its history row reports " + filled.str() + " filled, more than the " +
            entry.row_.order_.quantity_.str() + " it was for";
        } else if (
          entry.settled_ &&
          (decimal_less(entry.expected_, filled) || (ends_the_order(row.status_) && differ(entry.expected_, filled)))
        ) {
          contradiction = "its history rows report " + filled.str() + " filled after reporting it ended with " +
            entry.expected_.str();
        }
        if (contradiction) {
          break;
        }
      }
      if (contradiction) {
        hold_for_operator(entry, "an order this runner sent" + named(entry) + ": " + *contradiction);
        continue;
      }
      if (!entry.settled_ && broker_row_for(context_.portfolio(), entry) == nullptr) {
        const auto* row = ended_row_for(evidence, entry);
        if constexpr (settles_base_fee) {
          if (std::string why; row != nullptr && !entry.settle(*row, CapsType::base_currency(entry.instrument_), why)) {
            if (!why.empty()) {
              hold_for_operator(entry, "an order this runner sent" + named(entry) + ": " + why);
              continue;
            }
            row = nullptr;
          }
        }
        if (row != nullptr) {
          entry.expected_ = row->execution_.filled_quantity_;
          entry.settled_ = true;
          entry.booking_.reset();
          entry.unexplained_since_ = now;
        }
      }
      // After the cap: the booking is for the final quantity.
      if (run_ && entry.run_order_) {
        take_run_booking(evidence, entry);
      }
    }
  }

  /** @brief `confirm_from_history` for a serialized runner; notes an order read past the timeout with no answer. */
  void confirm_serialized_from_history(const std::vector<OrderSnapshot>& evidence) {
    if (run_writes_closed()) {
      return;
    }
    examine_evidence(evidence);
    confirm_reservations();
    const auto now = freshness_instant();
    for (auto& entry : unconfirmed_) {
      entry.consulted_ = awaits_evidence(entry, now);
      if (entry.consulted_ && (!entry.settled_ || entry.awaiting_booking_) && timed_out(entry, now)) {
        entry.history_missed_ = true;
      }
    }
    confirm_reservations();
  }

  /** @brief `awaits_evidence` for a serialized runner. */
  bool awaits_evidence_serialized(const Unconfirmed& entry, std::chrono::system_clock::time_point now) const {
    if (run_writes_closed()) {
      return false;
    }
    // History can neither match an unnamed order nor account for a held one.
    if (entry.operator_only_ || entry.ref_.primary_.empty()) {
      return false;
    }
    // A name a sweep gave needs a row of the order's own day, however much of it holdings show.
    if (!entry.identified_) {
      return true;
    }
    if constexpr (settles_amounts) {
      if (runner_detail::awaits_own_row(entry)) {
        return !entry.listed_now_ && !entry.history_missed_;
      }
    }
    if (entry.awaiting_booking_) {
      return !entry.history_missed_;
    }
    if (entry.residual_.coefficient() == 0 || entry.settled_ || entry.history_missed_) {
      return false;
    }
    if (timed_out(entry, now)) {
      return true;
    }
    if constexpr (settles_base_fee) {
      if (entry.early_read_) {
        return true;
      }
    }
    // A restored order may have left every listing while no process was running.
    return !entry.listed_now_ && (entry.listed_ || entry.withdrawn_ || entry.restored_);
  }

  /** @brief The journal line that accounts for an order, or holds it. */
  static JournalEntry closing_line(
    const Unconfirmed& entry, JournalOutcome outcome, std::optional<Decimal64> holding, std::string detail
  ) {
    JournalEntry line = entry.journal_ ? *entry.journal_ : JournalEntry{};
    line.outcome_ = outcome;
    line.order_id_ = entry.ref_.primary_;
    line.baseline_ = std::move(holding);
    line.detail_ = std::move(detail);
    line.requires_operator_ = journal_outcome_requires_operator(outcome);
    return line;
  }

  /**
   * @brief Writes one of this runner's own journal lines; a failure halts the runner and stops a budgeted run's writes.
   *
   * Refused while the run's writes are closed, except its `opening` lines.
   */
  bool run_record([[maybe_unused]] JournalEntry& line, [[maybe_unused]] bool opening = false) {
    if constexpr (can_serialize) {
      if (run_journal_latched_ || (!opening && run_writes_closed())) {
        return false;
      }
      if (executor_.record(line)) {
        return true;
      }
      note_run_journal_write_failed();
      note_executor_failure(false);
    }
    return false;
  }

  /** @brief The end of `discharge` with `has_base_fee`: writes the line with what the history row said. */
  template <typename Entry>
  bool discharge_settled(JournalEntry& line, const Entry& entry, const std::optional<RunBooked>& booked) {
    if (run_journal_latched_ || run_writes_closed()) {
      return false;
    }
    if (!(entry.settled_by_ ? executor_.record(line, entry.settled_by_->row_) : executor_.record(line))) {
      note_run_journal_write_failed();
      note_executor_failure(false);
      return false;
    }
    if (booked) {
      const auto& record = *booked->record_;
      run_->book_placement(run_placement_of(entry), *record.filled_, *record.amount_, *record.fee_);
    }
    return true;
  }

  /** @brief Writes the line accounting for `entry`; on failure the runner stops sending and `entry` stays owed. */
  bool discharge(
    [[maybe_unused]] const Unconfirmed& entry, [[maybe_unused]] std::optional<Decimal64> holding,
    [[maybe_unused]] std::string detail, [[maybe_unused]] const std::optional<RunBooked>& booked = std::nullopt
  ) {
    if constexpr (can_serialize) {
      // A run's order is never closed without its booking, which rides on this line.
      if (run_ && entry.run_order_ && !booked) {
        return false;
      }
      auto line = closing_line(entry, JournalOutcome::CONFIRMED, std::move(holding), std::move(detail));
      if constexpr (settles_base_fee) {
        if (entry.settled_by_ && entry.settled_by_->net_) {
          line.detail_ += ", less its fee of " + entry.settled_by_->row_.fee_->amount_.str();
        }
      }
      if (booked) {
        line.run_ = booked->record_;
        line.detail_ += booked->note_;
      }
      if constexpr (settles_base_fee && runner_detail::records_settlement<Executor>::value) {
        return discharge_settled(line, entry, booked);
      }
      if (run_record(line)) {
        if (booked) {
          run_->book_placement(
            run_placement_of(entry), *booked->record_->filled_, *booked->record_->amount_, *booked->record_->fee_
          );
        }
        return true;
      }
    }
    return false;
  }

  /** @brief Holds `entry` for an operator at once; the runner stops sending until its `HELD` line is written. */
  void hold_for_operator(Unconfirmed& entry, const std::string& detail) {
    entry.operator_only_ = true;
    entry.unwritten_hold_ = detail;
    ledger_.mark(entry.instrument_, detail + "; an operator must account for it (release_obligations)");
    persist_hold(entry);
  }

  /** @brief Writes a hold's `HELD` line if the journal lacks it; on failure the runner stops sending. */
  void persist_hold([[maybe_unused]] Unconfirmed& entry) {
    if constexpr (can_serialize) {
      if (entry.unwritten_hold_.empty()) {
        return;
      }
      auto line = closing_line(entry, JournalOutcome::HELD, std::nullopt, entry.unwritten_hold_);
      if (run_record(line)) {
        entry.unwritten_hold_.clear();
        if (run_ && entry.run_order_) {
          run_->hold(run_placement_of(entry));
        }
      }
    }
  }

  /** @brief The unnamed order whose journal line is `journal_id`, never one sent by amount, or the end. */
  typename std::vector<Unconfirmed>::iterator unnamed_by_journal_id(const std::string& journal_id) {
    return std::find_if(unconfirmed_.begin(), unconfirmed_.end(), [&](const Unconfirmed& entry) {
      return !journal_id.empty() && entry.journal_ && entry.journal_->id_ == journal_id &&
        entry.ref_.primary_.empty() && !entry.by_amount_.sent_;
    });
  }

  /** @brief Restores what a journal left unaccounted for; see `restore_obligations`. */
  void restore_from(const JournalReplay& replay) {
    const auto same = [](const std::optional<Decimal64>& a, const std::optional<Decimal64>& b) {
      return a.has_value() == b.has_value() && (!a || (!decimal_less(*a, *b) && !decimal_less(*b, *a)));
    };
    // The holding is not compared: a `CONFIRMED` or `HELD` line carries another one.
    const auto same_instruction = [&](const JournalEntry& a, const JournalEntry& b) {
      return a.instrument_ == b.instrument_ && a.side_ == b.side_ && a.type_ == b.type_ &&
        a.time_in_force_ == b.time_in_force_ && a.session_ == b.session_ && a.venue_ == b.venue_ &&
        same(a.quantity_, b.quantity_) && same(a.price_, b.price_) && same(a.trigger_price_, b.trigger_price_) &&
        same(a.baseline_, b.baseline_) && journal_run_of(a) == journal_run_of(b);
    };
    struct Fold {
      JournalEntry line_;
      std::chrono::system_clock::time_point sent_at_{};
      std::string name_;
      // Whether the broker's acceptance named it, not a sweep.
      bool accepted_{false};
      bool done_{false};
      bool operator_only_{false};
      std::string why_;
    };
    std::vector<Fold> folds;
    std::unordered_map<std::string, std::size_t> fold_of;
    for (const auto& line : replay.entries_) {
      if (line.action_ != JournalAction::PLACE || line.instrument_.symbol_.empty()) {
        continue;
      }
      const bool closing = journal_outcome_is_closing_account(line.outcome_);
      const auto known = fold_of.find(line.id_);
      auto fold = known == fold_of.end() ? folds.end() : folds.begin() + static_cast<std::ptrdiff_t>(known->second);
      if (fold == folds.end()) {
        fold_of.emplace(line.id_, folds.size());
        folds.push_back(Fold{line, line.recorded_at_, {}, false, false, false, {}});
        fold = std::prev(folds.end());
        if (closing) {
          fold->line_.baseline_.reset();
        }
      } else {
        if (!closing && !same_instruction(fold->line_, line)) {
          fold->operator_only_ = true;
          fold->why_ = "its journal lines disagree about the order";
        }
        if (line.recorded_at_ < fold->sent_at_) {
          fold->sent_at_ = line.recorded_at_;
        }
      }
      if (line.requires_operator_ && !journal_outcome_requires_operator(line.outcome_)) {
        fold->operator_only_ = true;
        fold->why_ = line.detail_.empty() ? std::string("a damaged journal line") : line.detail_;
      }
      switch (line.outcome_) {
        case JournalOutcome::ACCEPTED:
        case JournalOutcome::RESOLVED:
          if (!line.order_id_.empty()) {
            fold->name_ = line.order_id_;
            fold->accepted_ = journal_outcome_answers_send(line.outcome_);
          }
          break;
        case JournalOutcome::CONFIRMED:
          fold->done_ = true;
          set_boundary(line.instrument_, line.recorded_at_, /*strict=*/true);
          break;
        case JournalOutcome::REJECTED:
          fold->done_ = true;
          break;
        case JournalOutcome::HELD:
          fold->operator_only_ = true;
          fold->why_ = line.detail_;
          break;
        case JournalOutcome::PENDING:
        case JournalOutcome::INDETERMINATE:
        case JournalOutcome::RECORDED:
          break;
      }
    }

    std::vector<Unconfirmed> restored;
    // Why each is held for an operator, aligned with `restored`.
    std::vector<std::string> why;
    for (auto& fold : folds) {
      if (fold.done_) {
        continue;
      }
      Unconfirmed entry;
      entry.journal_ = fold.line_;
      entry.ref_.primary_ = fold.name_;
      entry.instrument_ = fold.line_.instrument_;
      entry.side_ = fold.line_.side_;
      entry.expected_ = fold.line_.quantity_;
      entry.baseline_ = fold.line_.baseline_.value_or(Decimal64::parse("0"));
      entry.sent_at_ = fold.sent_at_;
      // A holdings read older than the order's own line says nothing.
      entry.baseline_at_ = fold.sent_at_;
      entry.identified_ = fold.accepted_;
      entry.residual_ = fold.line_.quantity_;
      entry.restored_ = true;
      entry.operator_only_ = fold.operator_only_ || !fold.line_.baseline_;
      if (!fold.line_.baseline_ && fold.why_.empty()) {
        fold.why_ = "its journal line records no baseline (an overlapping or older runner wrote it)";
      }
      if constexpr (caps_detail::takes_amounts<CapsType>::value) {
        if (fold.line_.detail_.rfind(journal_detail::sent_by_amount, 0) == 0) {
          if constexpr (settles_amounts) {
            entry.by_amount_.sent_ = true;
          }
          if (!fold.accepted_) {
            entry.ref_.primary_.clear();
          }
          if (!entry.operator_only_ && !(settles_amounts && fold.accepted_)) {
            entry.operator_only_ = true;
            fold.why_ = settles_amounts ?
              "an order sent by amount has an unknown outcome" :
              "an earlier run sent it by amount, and this one sends none";
          }
        }
      }
      strategy::PlannedOrder order;
      order.instrument_ = fold.line_.instrument_;
      order.side_ = fold.line_.side_;
      order.type_ = fold.line_.type_;
      order.time_in_force_ = fold.line_.time_in_force_;
      order.session_ = fold.line_.session_;
      order.venue_ = fold.line_.venue_.value_or(Venue::UNSPECIFIED);
      order.quantity_ = fold.line_.quantity_;
      order.price_ = fold.line_.price_;
      order.trigger_price_ = fold.line_.trigger_price_;
      strategy::Portfolio<Tag> scratch;
      reserve(scratch, order, std::nullopt, std::nullopt, entry.ref_, /*spends=*/false);
      entry.row_ = scratch.working_.back();
      restored.push_back(std::move(entry));
      why.push_back(fold.why_);
    }
    for (std::size_t at = 0; at < restored.size(); ++at) {
      for (std::size_t other = 0; other < restored.size(); ++other) {
        if (other != at && restored[other].instrument_ == restored[at].instrument_) {
          restored[at].operator_only_ = true;
          if (why[at].empty()) {
            why[at] = "another order on its instrument is also unaccounted for";
          }
        }
      }
    }
    for (std::size_t at = 0; at < restored.size(); ++at) {
      if (restored[at].operator_only_) {
        ledger_.mark(
          restored[at].instrument_,
          "a previous process left an order" + named(restored[at]) + " only an operator may account for (" + why[at] +
            "); see release_obligations"
        );
      }
      unconfirmed_.push_back(std::move(restored[at]));
    }
  }
  /**
   * @brief Tracks the order `persist_reservation` just wrote, so a listing that lacks it cannot retire its reservation.
   *
   * A market order that filled at once is in no listing, and holdings can lag it.
   * `indeterminate`: its outcome is unknown and it has no reference yet; one sent by amount is held for an operator.
   */
  template <typename... Amount>
  void track_unconfirmed(
    [[maybe_unused]] const strategy::PlannedOrder& order, [[maybe_unused]] const std::optional<OrderRef<Tag>>& ref,
    [[maybe_unused]] bool indeterminate = false,
    [[maybe_unused]] const std::optional<Decimal64>& baseline = std::nullopt, [[maybe_unused]] const Amount*... amount
  ) {
    if constexpr (keeps_sent_orders_until_listed) {
      if constexpr (can_serialize) {
        if (serialized() && baseline && !context_.portfolio().working_.empty()) {
          track_serialized(order, ref, indeterminate, *baseline);
          if constexpr (sizeof...(Amount) > 0) {
            if ((amount && ...)) {
              auto& entry = unconfirmed_.back();
              entry.by_amount_.sent_ = true;
              if (indeterminate) {
                hold_for_operator(entry, "an order sent by amount has an unknown outcome");
              }
            }
          }
          return;
        }
      }
      track_overlapping(order, ref, indeterminate);
    }
  }

  /** @brief `track_unconfirmed` without serialization; needs holdings read, and a reference unless `indeterminate`. */
  void track_overlapping(
    const strategy::PlannedOrder& order, const std::optional<OrderRef<Tag>>& ref, bool indeterminate
  ) {
    const auto& portfolio = context_.portfolio();
    if (
      (!indeterminate && (!ref || ref->primary_.empty())) ||
      portfolio.as_of_ == std::chrono::system_clock::time_point{} || portfolio.working_.empty()
    ) {
      return;
    }
    const auto held = portfolio.net_quantity_of(order.instrument_);
    if (!held) {
      return;
    }
    Unconfirmed entry;
    if (ref) {
      entry.ref_ = *ref;
    }
    entry.instrument_ = order.instrument_;
    entry.side_ = order.side_;
    entry.expected_ = order.quantity_;
    entry.baseline_ = *held;
    entry.row_ = portfolio.working_.back();
    entry.sent_at_ = freshness_instant();
    entry.residual_ = order.quantity_;
    entry.unexplained_since_ = entry.sent_at_;
    unconfirmed_.push_back(std::move(entry));
  }

  /** @brief Records that the broker accepted the withdrawal of `ref`, if that order is still tracked. */
  void note_withdrawal_accepted(const OrderRef<Tag>& ref) {
    for (auto& entry : unconfirmed_) {
      // The primary part alone, as everywhere a broker's own row is matched.
      if (!entry.ref_.primary_.empty() && entry.ref_.primary_ == ref.primary_) {
        entry.withdrawn_ = true;
      }
    }
  }

  /** @brief Whether some of `entry`'s quantity has been unexplained for longer than the confirmation timeout. */
  bool timed_out(const Unconfirmed& entry, std::chrono::system_clock::time_point now) const {
    return entry.unexplained_since_ && now - *entry.unexplained_since_ > confirmation_timeout_;
  }

  /** @brief How far a broker's order time may stand from this runner's; order numbers repeat only across days. */
  static constexpr std::chrono::hours order_time_tolerance_{1};

  /**
   * @brief The history row with this number, instrument, side and time window, or null if there is none.
   *
   * Null too if two rows disagree on what filled or whether the order is open (with `ends_only`, whether it ended).
   * A dated read can return one undated row once per day, so rows that agree are one answer.
   */
  static const OrderSnapshot* history_row_for(
    const std::vector<OrderSnapshot>& evidence, const std::string& order_id, const InstrumentId& instrument,
    std::optional<OrderSide> side, std::optional<std::chrono::system_clock::time_point> earliest,
    std::optional<std::chrono::system_clock::time_point> latest, bool ends_only = false
  ) {
    const auto ended = [ends_only](OrderStatus status) {
      return ends_only ? ends_the_order(status) : !strategy::order_is_open(status);
    };
    const OrderSnapshot* found = nullptr;
    for (const auto& row : evidence) {
      if (row.order_id_ != order_id || !(row.instrument_ == instrument) || (side && row.side_ != *side)) {
        continue;
      }
      if (row.ordered_at_ && ((earliest && *row.ordered_at_ < *earliest) || (latest && *latest < *row.ordered_at_))) {
        continue;
      }
      if (found == nullptr) {
        found = &row;
      } else if (
        decimal_less(found->execution_.filled_quantity_, row.execution_.filled_quantity_) ||
        decimal_less(row.execution_.filled_quantity_, found->execution_.filled_quantity_) ||
        ended(found->status_) != ended(row.status_)
      ) {
        return nullptr;
      }
    }
    return found;
  }

  /** @brief Whether only the broker's history can settle `entry` now; see `unconfirmed_awaiting_evidence`. */
  bool awaits_evidence(const Unconfirmed& entry, std::chrono::system_clock::time_point now) const {
    return serialized() ? awaits_evidence_serialized(entry, now) : awaits_evidence_overlapping(entry, now);
  }

  bool awaits_evidence_overlapping(const Unconfirmed& entry, std::chrono::system_clock::time_point now) const {
    // An unnamed order does not time out while the ledger holds its instrument: a sweep names or forgets it.
    if (
      entry.residual_.coefficient() == 0 || entry.settled_ || entry.history_missed_ || entry.operator_only_ ||
      (entry.ref_.primary_.empty() && ledger_.requires_reconcile(entry.instrument_))
    ) {
      return false;
    }
    if (timed_out(entry, now)) {
      return true;
    }
    return !entry.listed_now_ && (entry.listed_ || entry.withdrawn_ || entry.restored_);
  }

  /** @brief Whether `working` is this runner's reserved row for `entry`. */
  static bool is_reserved_row_of(const WorkingOrder<Tag>& working, const Unconfirmed& entry) {
    return working.reserved_ && working.ref_.primary_ == entry.ref_.primary_ &&
      working.order_.instrument_ == entry.instrument_ && working.order_.side_ == entry.side_;
  }

  /** @brief The broker's own open row for `entry`'s order in `portfolio`, never a reservation, or null. */
  static const WorkingOrder<Tag>* broker_row_for(const strategy::Portfolio<Tag>& portfolio, const Unconfirmed& entry) {
    if (entry.ref_.primary_.empty()) {
      return nullptr;
    }
    for (const auto& working : portfolio.working_) {
      if (
        !working.reserved_ && working.ref_.primary_ == entry.ref_.primary_ &&
        working.order_.instrument_ == entry.instrument_ && working.order_.side_ == entry.side_ &&
        strategy::order_is_open(working.order_.status_)
      ) {
        return &working;
      }
    }
    return nullptr;
  }

  /** @brief Puts `entry`'s reserved row back into `portfolio` for the `residual` quantity. */
  static void rebuild_residual_row(
    strategy::Portfolio<Tag>& portfolio, const Unconfirmed& entry, const Decimal64& residual
  ) {
    auto row = entry.row_;
    row.order_.quantity_ = residual;
    row.amendable_quantity_ = residual;
    portfolio.working_.push_back(std::move(row));
  }

  /** @brief Marks `entry` fully explained; a later gap gets a fresh timeout and history read. */
  static void mark_explained(Unconfirmed& entry) {
    entry.residual_ = Decimal64::parse("0");
    entry.unexplained_since_.reset();
    entry.history_missed_ = false;
  }

  /** @brief The newest unnamed order on `instrument` and `side`, or the end. */
  typename std::vector<Unconfirmed>::iterator newest_unnamed(const InstrumentId& instrument, OrderSide side) {
    const auto newest = std::find_if(unconfirmed_.rbegin(), unconfirmed_.rend(), [&](const Unconfirmed& entry) {
      return entry.ref_.primary_.empty() && entry.instrument_ == instrument && entry.side_ == side;
    });
    return newest == unconfirmed_.rend() ? unconfirmed_.end() : std::prev(newest.base());
  }

  /** @brief Removes `entry`'s reserved row from the context's portfolio. */
  void drop_reserved_row(const Unconfirmed& entry) {
    auto portfolio = context_.portfolio();
    portfolio.working_.erase(
      std::remove_if(
        portfolio.working_.begin(), portfolio.working_.end(),
        [&](const WorkingOrder<Tag>& working) {
          return is_reserved_row_of(working, entry);
        }
      ),
      portfolio.working_.end()
    );
    context_.set_portfolio(std::move(portfolio));
  }

  /** @brief Rebuilds the reserved row of every order still owed and forgets the accounted for, before every pass. */
  void confirm_reservations() {
    if constexpr (keeps_sent_orders_until_listed) {
      open_new_run_once_closed();
      // The run's writes have stopped, so nothing can be accounted for.
      if (unconfirmed_.empty() || run_writes_closed()) {
        return;
      }
      const auto now = freshness_instant();
      auto portfolio = context_.portfolio();
      portfolio.working_.erase(
        std::remove_if(
          portfolio.working_.begin(), portfolio.working_.end(),
          [&](const WorkingOrder<Tag>& working) {
            for (const auto& entry : unconfirmed_) {
              if (is_reserved_row_of(working, entry)) {
                return true;
              }
            }
            return false;
          }
        ),
        portfolio.working_.end()
      );
      if (serialized()) {
        confirm_serialized(portfolio, now);
      } else {
        confirm_overlapping(portfolio, now);
      }
      context_.set_portfolio(std::move(portfolio));
    }
  }

  /**
   * @brief Credits holdings movement to each instrument's orders in the order sent, and retires those fully covered.
   *
   * Orders on both sides of an instrument are credited only when holdings show all of them.
   * The others keep a row for what neither holdings nor the listing explains.
   */
  void confirm_overlapping(strategy::Portfolio<Tag>& portfolio, std::chrono::system_clock::time_point now) {
    const auto zero = Decimal64::parse("0");
    std::vector<bool> retire(unconfirmed_.size(), false);
    // Still unexplained a full timeout after the history settled or missed it.
    std::vector<bool> expired(unconfirmed_.size(), false);
    std::vector<bool> done(unconfirmed_.size(), false);
    for (std::size_t first = 0; first < unconfirmed_.size(); ++first) {
      if (done[first]) {
        continue;
      }
      const auto& instrument = unconfirmed_[first].instrument_;
      const auto direction = unconfirmed_[first].side_;
      std::vector<std::size_t> group;
      bool mixed = false;
      for (std::size_t at = first; at < unconfirmed_.size(); ++at) {
        if (unconfirmed_[at].instrument_ == instrument) {
          group.push_back(at);
          done[at] = true;
          mixed = mixed || unconfirmed_[at].side_ != direction;
        }
      }
      // `quantity` signed in the group's direction.
      const auto signed_in = [&](const Unconfirmed& entry, const Decimal64& quantity) {
        return entry.side_ == direction ? quantity : decimal_subtract(zero, quantity).value_or(zero);
      };

      // What is still listed cannot have reached holdings.
      std::vector<Decimal64> listed(group.size(), zero);
      std::vector<Decimal64> fillable(group.size(), zero);
      for (std::size_t at = 0; at < group.size(); ++at) {
        auto& entry = unconfirmed_[group[at]];
        entry.listed_now_ = false;
        if (const auto* working = broker_row_for(portfolio, entry)) {
          entry.listed_ = true;
          entry.listed_now_ = true;
          listed[at] =
            decimal_subtract(working->order_.quantity_, working->order_.execution_.filled_quantity_).value_or(zero);
        }
        const auto left = decimal_subtract(entry.expected_, listed[at]).value_or(zero);
        fillable[at] = decimal_less(zero, left) ? left : zero;
      }

      // From the first entry's baseline, which a retirement below advances.
      std::optional<Decimal64> moved;
      if (const auto held = portfolio.net_quantity_of(instrument)) {
        moved = direction == OrderSide::BUY ?
          decimal_subtract(*held, unconfirmed_[first].baseline_) :
          decimal_subtract(unconfirmed_[first].baseline_, *held);
      }
      std::vector<Decimal64> covered(group.size(), zero);
      if (moved && !mixed) {
        auto left = *moved;
        for (std::size_t at = 0; at < group.size() && decimal_less(zero, left); ++at) {
          covered[at] = decimal_less(left, fillable[at]) ? left : fillable[at];
          left = decimal_subtract(left, covered[at]).value_or(zero);
        }
      } else if (moved) {
        // Either side may have moved holdings, so only the exact total of all orders counts.
        std::optional<Decimal64> total = zero;
        for (std::size_t at = 0; at < group.size() && total; ++at) {
          total = decimal_add(*total, signed_in(unconfirmed_[group[at]], fillable[at]));
        }
        // No movement is no evidence until every fill is known: two filled opposite orders look like two unfilled ones.
        bool all_settled = true;
        for (std::size_t at = 0; at < group.size(); ++at) {
          all_settled = all_settled && (unconfirmed_[group[at]].settled_ || fillable[at].coefficient() == 0);
        }
        if (
          total && (total->coefficient() != 0 || all_settled) && !decimal_less(*total, *moved) &&
          !decimal_less(*moved, *total)
        ) {
          covered = fillable;
        }
      }

      // Advanced, so a movement that confirmed one order is not counted again for the next.
      std::optional<Decimal64> advanced = unconfirmed_[first].baseline_;
      for (std::size_t at = 0; at < group.size(); ++at) {
        auto& entry = unconfirmed_[group[at]];
        if (!decimal_less(covered[at], entry.expected_)) {
          retire[group[at]] = true;
          if (advanced) {
            advanced = direction == OrderSide::BUY ?
              decimal_add(*advanced, signed_in(entry, entry.expected_)) :
              decimal_subtract(*advanced, signed_in(entry, entry.expected_));
          }
          continue;
        }
        auto residual = decimal_subtract(entry.expected_, covered[at]).value_or(zero);
        residual = decimal_subtract(residual, listed[at]).value_or(zero);
        if (!decimal_less(zero, residual)) {
          mark_explained(entry);
          continue;
        }
        entry.residual_ = residual;
        if (!entry.unexplained_since_) {
          entry.unexplained_since_ = now;
        }
        // Judged by the holdings read, not the clock: each iteration reads the history before holdings.
        if (
          (entry.settled_ || entry.history_missed_) && timed_out(entry, now) &&
          portfolio.as_of_ - *entry.unexplained_since_ > confirmation_timeout_
        ) {
          ++orders_unconfirmed_timed_out_;
          if (entry.settled_) {
            ledger_.mark(
              entry.instrument_,
              "an order this runner sent (" + entry.ref_.primary_ +
                ") filled by the order history, and holdings did not show it within the confirmation timeout"
            );
          } else {
            const auto named = entry.ref_.primary_.empty() ?
              std::string(" (its reply lost, never named by a sweep)") :
              " (" + entry.ref_.primary_ + ")";
            ledger_.mark(
              entry.instrument_,
              "an order this runner sent" + named +
                " was not confirmed by holdings, the order list or the order history in time"
            );
          }
          expired[group[at]] = true;
          // What holdings did show of it stays credited to it, not to the next order.
          if (advanced) {
            advanced = direction == OrderSide::BUY ?
              decimal_add(*advanced, signed_in(entry, covered[at])) :
              decimal_subtract(*advanced, signed_in(entry, covered[at]));
          }
          continue;
        }
        // Beside the broker's own row it would count twice, and a target would withdraw the real one.
        if (entry.ref_.primary_.empty() && ledger_.requires_reconcile(entry.instrument_)) {
          continue;
        }
        rebuild_residual_row(portfolio, entry, residual);
      }
      for (const auto at : group) {
        if (!retire[at] && advanced) {
          unconfirmed_[at].baseline_ = *advanced;
        }
      }
    }

    for (std::size_t at = unconfirmed_.size(); at-- > 0;) {
      if (retire[at] || expired[at]) {
        unconfirmed_.erase(unconfirmed_.begin() + static_cast<std::ptrdiff_t>(at));
      }
    }
  }

  /**
   * @brief Adds a sent order's reserved row to the context's portfolio, so later passes count it.
   *
   * Always where sent orders are kept until listed; elsewhere only for a stop or a limit that counts open orders.
   */
  template <typename... Amount>
  void persist_reservation(
    const strategy::PlannedOrder& order, const std::optional<Decimal64>& reference_price,
    const std::optional<Currency>& currency, const std::optional<OrderRef<Tag>>& ref, const Amount*... amount
  ) {
    const bool sells = guard_.limits().enforce_sellable_quantity_ && order.side_ == OrderSide::SELL;
    const bool buys = guard_.limits().enforce_buying_power_ && order.side_ == OrderSide::BUY;
    const bool capped = guard_.limits().max_position_quantity_.has_value();
    const bool exposed = guard_.limits().max_gross_exposure_.has_value();
    const bool budgeted = guard_.limits().run_budget_.has_value();
    // Reconciliation refuses a target while a stop rests, so the stop must show before a listing has it.
    const bool conditional = carries_trigger_price(order.type_);
    if (!keeps_sent_orders_until_listed && !sells && !buys && !capped && !exposed && !budgeted && !conditional) {
      return;
    }
    // In place: the append is the only step that can throw, and it leaves the rows whole.
    reserve(
      context_detail::PortfolioAccess::for_runner_edit(context_), order, reference_price, currency, ref,
      guard_.limits().enforce_buying_power_, amount...
    );
  }

  /**
   * @brief Opens a new run with the budget as its cash; a live run opens at recovery instead.
   *
   * Throws `std::invalid_argument` if the budget or its fees cannot be used.
   */
  void open_run() {
    const auto& limits = guard_.limits();
    const auto zero = Decimal64::parse("0");
    if (!decimal_less(zero, limits.run_budget_->amount_)) {
      throw std::invalid_argument("RiskLimits::run_budget_ must be positive");
    }
    if (!limits.run_fees_) {
      throw std::invalid_argument(
        "RiskLimits::run_budget_ needs RiskLimits::run_fees_: a budgeted run refuses to start"
      );
    }
    const auto& fees = *limits.run_fees_;
    if (
      decimal_less(fees.commission_rate_, zero) || decimal_less(fees.commission_minimum_, zero) ||
      (fees.institution_rate_ && decimal_less(*fees.institution_rate_, zero)) ||
      (fees.sell_tax_rate_ && decimal_less(*fees.sell_tax_rate_, zero))
    ) {
      throw std::invalid_argument("RiskLimits::run_fees_ must not state a negative rate or minimum");
    }
    if constexpr (runner_detail::sends_to_a_broker<Executor>::value) {
      if constexpr (!keeps_run_in_journal) {
        throw std::invalid_argument(
          "RiskLimits::run_budget_ over an executor that sends to a broker needs a serialized runner that keeps its "
          "run in the journal (a JournalingExecutor over a broker that lists working orders)"
        );
      } else {
        return;
      }
    }
    run_.emplace(*limits.run_budget_);
  }

  /**
   * @brief Sets the run's cash less what its open buys commit, for one pass.
   *
   * Left absent, which refuses every budgeted buy, while an outcome is unknown or a row cannot be valued.
   */
  void run_pass_inputs(const strategy::Portfolio<Tag>& view, strategy::GuardInputs& inputs) {
    if (serialized()) {
      // Only what the run sent, never the account's listing.
      const auto reserved = run_->settled() && !run_journal_latched_ && !run_closing_ ? run_reserved() : std::nullopt;
      const auto left = reserved ? decimal_subtract(run_->cash().amount_, *reserved) : std::nullopt;
      if (left) {
        inputs.run_cash_ = Money{*left, run_->currency()};
      }
      return;
    }
    run_unknown_.erase(
      std::remove_if(
        run_unknown_.begin(), run_unknown_.end(),
        [this](const InstrumentId& id) {
          return !ledger_.requires_reconcile(id);
        }
      ),
      run_unknown_.end()
    );
    if (!run_unknown_.empty() || !run_committed_) {
      return;
    }
    const auto& fees = *guard_.limits().run_fees_;
    const auto zero = Decimal64::parse("0");
    auto cash = run_->cash().amount_;
    if (!run_rows_listed_) {
      const auto left = decimal_subtract(cash, *run_committed_);
      if (!left) {
        return;
      }
      cash = *left;
    }
    for (const auto& working : view.working_) {
      if (working.order_.side_ != OrderSide::BUY || !strategy::order_is_open(working.order_.status_)) {
        continue;
      }
      if (!run_rows_listed_ && working.reserved_) {
        continue;
      }
      // Never the row's own currency: unset, it reads as KRW.
      const auto* reference = context_.find_instrument(working.order_.instrument_);
      if (!reference) {
        return;
      }
      if (!(reference->currency_ == run_->currency())) {
        continue;
      }
      const auto& price = working.order_.price_;
      if (!price || !decimal_less(zero, *price)) {
        return;
      }
      const auto remaining = decimal_subtract(working.order_.quantity_, working.order_.execution_.filled_quantity_);
      if (!remaining || decimal_less(*remaining, zero)) {
        return;
      }
      const auto cost = strategy::risk_detail::run_buy_cost(fees, *remaining, *price);
      const auto left = cost ? decimal_subtract(cash, *cost) : std::nullopt;
      if (!left) {
        return;
      }
      cash = *left;
    }
    inputs.run_cash_ = Money{cash, run_->currency()};
  }

  /** @brief The run's shares of an instrument less every open sell on it, or nothing if they cannot be computed. */
  std::optional<Decimal64> run_holding_for(const strategy::Portfolio<Tag>& view, const InstrumentId& instrument) const {
    if (serialized()) {
      return run_holding_serialized(instrument);
    }
    const auto zero = Decimal64::parse("0");
    std::optional<Decimal64> held = run_->holding(instrument);
    for (const auto& working : view.working_) {
      if (
        working.order_.side_ != OrderSide::SELL || !(working.order_.instrument_ == instrument) ||
        !strategy::order_is_open(working.order_.status_)
      ) {
        continue;
      }
      const auto remaining = decimal_subtract(working.order_.quantity_, working.order_.execution_.filled_quantity_);
      if (!remaining || decimal_less(*remaining, zero)) {
        return std::nullopt;
      }
      held = decimal_subtract(*held, *remaining);
      if (!held) {
        return std::nullopt;
      }
    }
    return held;
  }

  /** @brief A live run's shares of an instrument less its unbooked sells, or nothing while an order is uncertain. */
  std::optional<Decimal64> run_holding_serialized(const InstrumentId& instrument) const {
    if (run_journal_latched_ || run_closing_ || !run_->settled_on(instrument)) {
      return std::nullopt;
    }
    std::optional<Decimal64> held = run_->holding(instrument);
    for (const auto& entry : unconfirmed_) {
      if (!entry.run_order_ || entry.side_ != OrderSide::SELL || !(entry.instrument_ == instrument)) {
        continue;
      }
      if (state_of(entry) != ObligationState::NAMED) {
        return std::nullopt;
      }
      held = decimal_subtract(*held, entry.row_.order_.quantity_);
      if (!held) {
        return std::nullopt;
      }
    }
    return held;
  }

  /**
   * @brief What a live run's unbooked buys reserve, whole and with fees.
   *
   * Nothing while an order of the run is unnamed or held, or a buy cannot be valued.
   */
  std::optional<Decimal64> run_reserved() const {
    const auto& fees = *guard_.limits().run_fees_;
    const auto zero = Decimal64::parse("0");
    std::optional<Decimal64> total = zero;
    for (const auto& entry : unconfirmed_) {
      if (!entry.run_order_) {
        continue;
      }
      if (state_of(entry) != ObligationState::NAMED) {
        return std::nullopt;
      }
      if (entry.side_ != OrderSide::BUY) {
        continue;
      }
      const auto& price = entry.row_.order_.price_;
      if (!price || !decimal_less(zero, *price)) {
        return std::nullopt;
      }
      const auto cost = strategy::risk_detail::run_buy_cost(fees, entry.row_.order_.quantity_, *price);
      total = cost ? decimal_add(*total, *cost) : std::nullopt;
      if (!total) {
        return std::nullopt;
      }
    }
    return total;
  }

  /** @brief A run's order as its ledger records it. */
  static RunPlacement run_placement_of(const Unconfirmed& entry) {
    RunPlacement placement;
    placement.id_ = entry.journal_ ? entry.journal_->id_ : std::string();
    placement.instrument_ = entry.instrument_;
    placement.side_ = entry.side_;
    placement.quantity_ = entry.journal_ ? entry.journal_->quantity_ : entry.row_.order_.quantity_;
    return placement;
  }

  /**
   * @brief What a run order's history row says it filled and cost, or nothing if a figure cannot be used.
   *
   * KIS writes an amount of zero on an unfilled row.
   */
  std::optional<RunBooking> run_booking_from(const OrderSnapshot& row, const Decimal64& filled) const {
    const auto zero = Decimal64::parse("0");
    const auto& execution = row.execution_;
    const auto& currency = run_->currency();
    if (execution.average_filled_price_ && !decimal_less(zero, *execution.average_filled_price_)) {
      return std::nullopt;
    }
    std::optional<Money> amount = execution.filled_amount_;
    if (!amount && execution.average_filled_price_) {
      const auto value = decimal_multiply(*execution.average_filled_price_, filled);
      if (value) {
        amount = Money{*value, row.currency_};
      }
    }
    if (!amount || !(amount->currency_ == currency) || !decimal_less(zero, amount->amount_)) {
      return std::nullopt;
    }
    if constexpr (settles_base_fee) {
      // A fee outside the run's currency takes no cash: kept in the coin a buy bought, zero in any other.
      const auto& fee = execution.commission_;
      if (fee && !(fee->currency_ == currency) && !decimal_less(fee->amount_, zero) && !execution.tax_) {
        const bool in_base = fee->currency_.str() == CapsType::base_currency(row.instrument_);
        return RunBooking{filled, *amount, in_base ? *fee : Money{zero, currency}, std::nullopt};
      }
    }
    for (const auto* fee : {&execution.commission_, &execution.tax_}) {
      if (*fee && (!((*fee)->currency_ == currency) || decimal_less((*fee)->amount_, zero))) {
        return std::nullopt;
      }
    }
    return RunBooking{filled, *amount, execution.commission_, execution.tax_};
  }

  /** @brief Takes a run order's booking from its history rows that filled what it expects; a disagreement clears it. */
  void take_run_booking(const std::vector<OrderSnapshot>& evidence, Unconfirmed& entry) const {
    if (entry.expected_.coefficient() == 0) {
      return;
    }
    const auto differ = [](const Decimal64& a, const Decimal64& b) {
      return decimal_less(a, b) || decimal_less(b, a);
    };
    const auto differ_money = [&](const std::optional<Money>& a, const std::optional<Money>& b) {
      return a.has_value() != b.has_value() ||
        (a && (!(a->currency_ == b->currency_) || differ(a->amount_, b->amount_)));
    };
    for (const auto& row : evidence) {
      if (!own_row(row, entry) || differ(row.execution_.filled_quantity_, entry.expected_)) {
        continue;
      }
      const auto candidate = run_booking_from(row, entry.expected_);
      if (!candidate) {
        continue;
      }
      if (
        entry.booking_ &&
        (differ_money(entry.booking_->amount_, candidate->amount_) ||
          differ_money(entry.booking_->commission_, candidate->commission_) ||
          differ_money(entry.booking_->tax_, candidate->tax_))
      ) {
        entry.booking_.reset();
        return;
      }
      entry.booking_ = candidate;
    }
  }

  /**
   * @brief A run order's booking, or nothing while its fill has none or the run's ledger refuses it.
   *
   * A fee the row does not state is estimated from `run_fees_`.
   */
  std::optional<RunBooked> run_booking_of(const Unconfirmed& entry) const {
    const auto zero = Decimal64::parse("0");
    const auto& fees = *guard_.limits().run_fees_;
    auto record = std::make_shared<RunRecord>();
    record->run_ = run_->id();
    RunBooked booked;
    if (entry.expected_.coefficient() == 0) {
      record->filled_ = zero;
      record->amount_ = Money{zero, run_->currency()};
      record->fee_ = zero;
    } else {
      if (
        !entry.booking_ || decimal_less(entry.booking_->filled_, entry.expected_) ||
        decimal_less(entry.expected_, entry.booking_->filled_)
      ) {
        return std::nullopt;
      }
      const auto& booking = *entry.booking_;
      const auto& value = booking.amount_.amount_;
      const auto estimated_commission = fees.estimate_commission(value);
      const auto estimated_tax = fees.estimate_tax(value, entry.side_);
      const auto commission =
        booking.commission_ ? std::optional<Decimal64>(booking.commission_->amount_) : estimated_commission;
      const auto tax = booking.tax_ ? std::optional<Decimal64>(booking.tax_->amount_) : estimated_tax;
      auto fee = commission && tax ? decimal_add(*commission, *tax) : std::nullopt;
      if (!fee) {
        return std::nullopt;
      }
      record->filled_ = booking.filled_;
      if constexpr (settles_base_fee) {
        // A fee in the coin comes off the shares booked and takes no cash.
        if (booking.commission_ && !(booking.commission_->currency_ == run_->currency())) {
          record->filled_ = decimal_subtract(booking.filled_, *fee);
          fee = zero;
          if (entry.side_ != OrderSide::BUY || !record->filled_ || !decimal_less(zero, *record->filled_)) {
            return std::nullopt;
          }
        }
      }
      record->amount_ = booking.amount_;
      record->fee_ = *fee;
      // A buy bears no tax, so a missing one is not an estimate.
      record->fee_estimated_ = !booking.commission_ || (entry.side_ == OrderSide::SELL && !booking.tax_);
      const auto estimate =
        estimated_commission && estimated_tax ? decimal_add(*estimated_commission, *estimated_tax) : std::nullopt;
      if (estimate && decimal_less(*estimate, *fee)) {
        booked.note_ = "; its fees " + fee->str() + " are above the " + estimate->str() + " run_fees_ estimates";
      }
    }
    if (!run_->can_book_placement(run_placement_of(entry), *record->filled_, *record->amount_, *record->fee_)) {
      return std::nullopt;
    }
    booked.record_ = std::move(record);
    return booked;
  }

  /** @brief A ledger line id that no line of the journal carries. */
  std::string next_ledger_id() {
    std::string id;
    if constexpr (keeps_run_in_journal) {
      // A backward clock step, or two processes in one microsecond, can repeat a prefix.
      do {
        id = executor_.next_run_id();
      } while (!run_ids_.insert(id).second);
    }
    return id;
  }

  /** @brief A run budget's ledger line; an empty `id` is generated. */
  JournalEntry ledger_line(std::shared_ptr<RunRecord> record, std::string detail, std::string id = {}) {
    JournalEntry line;
    line.id_ = id.empty() ? next_ledger_id() : std::move(id);
    line.action_ = JournalAction::LEDGER;
    line.outcome_ = JournalOutcome::RECORDED;
    line.venue_.reset();
    line.detail_ = std::move(detail);
    if (record->kind_ == RunRecordKind::OPEN) {
      record->run_ = line.id_;
    }
    line.run_ = std::move(record);
    return line;
  }

  /** @brief Records why the run did not open, and halts. */
  void refuse_run(RunRecoverySummary& summary, RunRefusal refusal, const std::string& cause, const char* state) {
    for (auto& entry : unconfirmed_) {
      entry.run_order_ = false;
    }
    run_.reset();
    run_closing_ = false;
    run_absent_ = false;
    summary.closing_ = false;
    summary.refusal_ = refusal;
    summary.refused_ = cause + ": " + state;
    run_recovery_ = summary;
    halt_locally("the run budget's run did not open: " + summary.refused_);
  }

  /** @brief Marks the run open, and the executor's later placements as the run's. */
  void run_opened(RunRecoverySummary& summary) {
    executor_.set_run(run_->id());
    summary.opened_ = true;
    summary.id_ = run_->id();
    summary.cash_ = run_->cash();
    run_recovery_ = summary;
  }

  /**
   * @brief Opens a serialized runner's run from its journal, as `set_run_opening` said; see `restore_obligations`.
   *
   * If no run opens, its orders are refused and the runner halts, except for `RunRefusal::NO_RUN`.
   */
  void open_run_from([[maybe_unused]] const JournalReplay& replay) {
    if constexpr (keeps_run_in_journal) {
      RunRecoverySummary summary;
      const auto opening = run_opening_.value_or(RunOpening{});
      const char* reconcile = "reconcile the journal, or start on a new journal";
      // A line it could not read may be the run's opening: opening again would spend a budget twice.
      if (!replay.intact()) {
        return refuse_run(summary, RunRefusal::DAMAGED, "the order journal was not read whole", reconcile);
      }
      for (const auto& entry : replay.entries_) {
        if (
          (entry.requires_operator_ && !journal_outcome_requires_operator(entry.outcome_)) ||
          (entry.action_ != JournalAction::LEDGER && entry.instrument_.symbol_.empty())
        ) {
          return refuse_run(summary, RunRefusal::DAMAGED, "the order journal holds a damaged line", reconcile);
        }
        if (entry.id_.compare(0, 4, "run-") == 0) {
          run_ids_.insert(entry.id_);
        }
      }
      auto folded = RunLedger::fold(replay);
      if (!folded.failure_.empty()) {
        return refuse_run(summary, RunRefusal::LEDGER, folded.failure_, reconcile);
      }
      if (!folded.run_) {
        for (const auto& entry : replay.entries_) {
          if (entry.run_) {
            return refuse_run(summary, RunRefusal::LEDGER, "the run's lines have no opening", reconcile);
          }
        }
        if (opening.resume_) {
          run_absent_ = true;
          summary.refusal_ = RunRefusal::NO_RUN;
          summary.refused_ = "no run to resume in this journal: start without resume to open a new run";
          run_recovery_ = summary;
          return;
        }
        return open_new_run(summary);
      }
      auto run = std::move(*folded.run_);
      for (auto& entry : unconfirmed_) {
        entry.run_order_ = entry.journal_ && journal_run_of(*entry.journal_) == run.id();
      }
      if (!opening.resume_) {
        run_.emplace(std::move(run));
        run_closing_ = true;
        summary.closing_ = true;
        run_recovery_ = summary;
        open_new_run_once_closed();
        return;
      }
      const auto& budget = *guard_.limits().run_budget_;
      if (!(run.currency() == budget.currency_)) {
        return refuse_run(
          summary, RunRefusal::CURRENCY,
          "the run is in " + run.currency().str() + ", run_budget_ in " + budget.currency_.str(),
          "state run_budget_ in the run's currency"
        );
      }
      // The whole list is checked on a copy before any line is written.
      const auto reserved = run.settled() ? run_reserved() : std::nullopt;
      auto after = run;
      std::vector<RunTransfer> applied;
      for (const auto& transfer : opening.transfers_) {
        if (const auto* seen = after.transfer_of(transfer.id_)) {
          if (seen->withdrawal_ == transfer.withdrawal_ && seen->amount_ == transfer.amount_) {
            continue;
          }
          return refuse_run(
            summary, RunRefusal::TRANSFER, "transfer id " + transfer.id_ + " reused, other amount", "state a new id"
          );
        }
        const auto free = reserved ? decimal_subtract(after.cash().amount_, *reserved) : std::nullopt;
        if (
          transfer.withdrawal_ &&
          (!free || decimal_less(after.cash().amount_, Decimal64::parse("0")) ||
            decimal_less(*free, transfer.amount_.amount_))
        ) {
          return refuse_run(
            summary, RunRefusal::TRANSFER,
            "withdrawal " + transfer.id_ + " over cash " + after.cash().amount_.str() + " less open buys, or unsettled",
            "state less, or withdraw once the run is settled"
          );
        }
        if (!after.transfer(transfer)) {
          return refuse_run(
            summary, RunRefusal::TRANSFER, "the transfer " + transfer.id_ + " is in another currency, or does not fit",
            "state it in the run's currency"
          );
        }
        applied.push_back(transfer);
      }
      for (const auto& transfer : applied) {
        auto record = std::make_shared<RunRecord>();
        record->run_ = run.id();
        record->kind_ = transfer.withdrawal_ ? RunRecordKind::WITHDRAWAL : RunRecordKind::DEPOSIT;
        record->amount_ = transfer.amount_;
        record->given_ = transfer.id_;
        auto line = ledger_line(std::move(record), "a transfer the operator stated");
        if (!run_record(line, /*opening=*/true)) {
          return refuse_run(summary, RunRefusal::WRITE, "could not record the transfer " + transfer.id_, "restart");
        }
        ++summary.transfers_applied_;
      }
      run_.emplace(std::move(after));
      summary.resumed_ = true;
      run_opened(summary);
    }
  }

  /** @brief Writes a new run's opening line and opens it with `run_budget_`. */
  void open_new_run(RunRecoverySummary summary) {
    auto record = std::make_shared<RunRecord>();
    record->kind_ = RunRecordKind::OPEN;
    record->amount_ = *guard_.limits().run_budget_;
    auto line = ledger_line(std::move(record), "a new run opens with run_budget_");
    if (!run_record(line, /*opening=*/true)) {
      return refuse_run(summary, RunRefusal::WRITE, "the order journal could not record the run's opening", "restart");
    }
    run_.emplace(RunLedger(line.id_, *guard_.limits().run_budget_));
    run_closing_ = false;
    summary.closing_ = false;
    summary.budget_used_ = true;
    run_opened(summary);
  }

  /** @brief Opens the new run once the old one owes no order and its ledger is settled. */
  void open_new_run_once_closed() {
    if constexpr (keeps_run_in_journal) {
      if (
        !run_closing_ || run_journal_latched_ || guard_.halted(strategy::HaltReason::LOCAL_FAILURE) || !run_->settled()
      ) {
        return;
      }
      for (const auto& entry : unconfirmed_) {
        if (entry.run_order_) {
          return;
        }
      }
      open_new_run(*run_recovery_);
    }
  }

  /** @brief While the old run closes, cancels each of its listed orders once, unless told to wait for them. */
  void cancel_closing_run_orders([[maybe_unused]] Report& report) {
    if constexpr (keeps_run_in_journal) {
      // Each order gets one attempt, kept for when a cancellation can be sent.
      if (
        !run_closing_ || run_opening_.value_or(RunOpening{}).wait_for_open_orders_ ||
        guard_.halted(strategy::HaltReason::LOCAL_FAILURE) || run_writes_closed() ||
        guard_.blocking_reason_for(strategy::InstructionClass::WITHDRAWAL)
      ) {
        return;
      }
      // Collected first: a cancellation's outcome may change what is owed.
      // The listed row's whole reference: a number alone does not cancel at KIS (branch) or Kiwoom (symbol).
      std::vector<OrderRef<Tag>> refs;
      for (const auto& entry : unconfirmed_) {
        const auto* row = entry.run_order_ && entry.journal_ ? broker_row_for(context_.portfolio(), entry) : nullptr;
        if (row == nullptr) {
          continue;
        }
        const auto& id = entry.journal_->id_;
        if (std::find(run_cancels_sent_.begin(), run_cancels_sent_.end(), id) == run_cancels_sent_.end()) {
          run_cancels_sent_.push_back(id);
          refs.push_back(row->ref_);
        }
      }
      for (const auto& ref : refs) {
        send_cancel(ref, report);
      }
    }
  }

  /** @brief Takes a placed buy's cost out of the pass's run cash, and of later passes' where no listing keeps it. */
  void spend_run_cash(const strategy::PlannedOrder& order, strategy::GuardInputs& inputs) {
    if (!run_ || order.side_ != OrderSide::BUY) {
      return;
    }
    // The guard passed it, so the price is there and positive.
    const auto cost = strategy::risk_detail::run_buy_cost(*guard_.limits().run_fees_, order.quantity_, *order.price_);
    if (!run_rows_listed_ && !serialized() && run_committed_) {
      run_committed_ = cost ? decimal_add(*run_committed_, *cost) : std::nullopt;
    }
    const auto left = cost && inputs.run_cash_ ? decimal_subtract(inputs.run_cash_->amount_, *cost) : std::nullopt;
    if (!left) {
      inputs.run_cash_.reset();
      return;
    }
    inputs.run_cash_->amount_ = *left;
  }

  /** @brief Notes a run order of unknown outcome: every buy is refused until its instrument is reconciled. */
  void note_run_unknown(const strategy::PlannedOrder& order, strategy::GuardInputs& inputs) {
    if (!run_) {
      return;
    }
    spend_run_cash(order, inputs);
    if (!serialized()) {
      run_unknown_.push_back(order.instrument_);
    }
    inputs.run_cash_.reset();
  }

  /**
   * @brief The currency and price of every instrument the exposure ceiling must value.
   *
   * One without reference data or a positive price is left out, and the guard refuses with `VALUE_NOT_KNOWN`.
   * The position's own currency is not used: unset, it reads as KRW.
   */
  std::vector<strategy::InstrumentBasis> exposure_basis_for(
    const strategy::Portfolio<Tag>& view, const std::vector<strategy::PlannedOrder>& pending
  ) const {
    std::vector<InstrumentId> instruments;
    const auto note = [&instruments](const InstrumentId& id) {
      for (const auto& seen : instruments) {
        if (seen == id) {
          return;
        }
      }
      instruments.push_back(id);
    };
    for (const auto& position : view.positions_) {
      // A replay keeps a flat lot, which needs no mark.
      if (position.quantity_.coefficient() == 0) {
        continue;
      }
      note(position.instrument_);
    }
    for (const auto& working : view.working_) {
      if (strategy::order_is_open(working.order_.status_)) {
        note(working.order_.instrument_);
      }
    }
    for (const auto& order : pending) {
      note(order.instrument_);
    }

    std::vector<strategy::InstrumentBasis> basis;
    basis.reserve(instruments.size());
    for (const auto& id : instruments) {
      const HoldingPosition* position = nullptr;
      for (const auto& held : view.positions_) {
        if (held.instrument_ == id) {
          position = &held;
          break;
        }
      }

      const auto* reference = context_.find_instrument(id);
      if (!reference) {
        continue;
      }

      // `set_last_price` stores a price unchecked, and a negative mark would offset real holdings.
      const auto zero = Decimal64::parse("0");
      const auto quoted = context_.last_price(id);
      // Only an absent quote falls back to the position's older price, not an impossible one.
      if (quoted && !decimal_less(zero, *quoted)) {
        continue;
      }
      auto price = quoted;
      if (!price && position != nullptr && decimal_less(zero, position->last_price_)) {
        price = position->last_price_;
      }
      if (!price) {
        continue;
      }
      basis.push_back(strategy::InstrumentBasis{id, reference->currency_, *price});
    }
    return basis;
  }

  /** @brief Writes a sellable quantity onto `instrument`'s position, if there is one. */
  static void write_sellable(
    strategy::Portfolio<Tag>& portfolio, const InstrumentId& instrument, const Decimal64& quantity
  ) {
    for (auto& position : portfolio.positions_) {
      if (position.instrument_ == instrument) {
        position.sellable_quantity_ = quantity;
        // On this row only: the inquiry answered for no other instrument.
        position.sellable_basis_ = runner_detail::sellable_inquiry_basis_of<Executor>();
        return;
      }
    }
  }

  /**
   * @brief Adds a sent order to `view` as a working order, so the rest of the pass counts it.
   *
   * `spends`: a buy lowers the buying power too; a reading an order by `amount` cannot lower is removed.
   */
  template <typename... Amount>
  static void reserve(
    strategy::Portfolio<Tag>& view, const strategy::PlannedOrder& order,
    const std::optional<Decimal64>& reference_price, const std::optional<Currency>& currency,
    const std::optional<OrderRef<Tag>>& ref, bool spends, const Amount*... amount
  ) {
    WorkingOrder<Tag> working;
    working.order_.instrument_ = order.instrument_;
    working.order_.side_ = order.side_;
    working.order_.status_ = OrderStatus::PENDING;
    working.order_.type_ = order.type_;
    working.order_.session_ = order.session_;
    // The venue it was routed to, not the instrument's: a cancellation is sent there.
    working.order_.venue_ = order.venue_;
    working.order_.price_ = order.price_;
    working.order_.trigger_price_ = order.trigger_price_;
    working.order_.time_in_force_ = order.time_in_force_;
    working.order_.quantity_ = order.quantity_;
    working.order_.execution_.filled_quantity_ = Decimal64::parse("0");
    working.amendable_quantity_ = order.quantity_;
    if (ref) {
      working.ref_ = *ref;
    }
    working.reserved_ = true;
    view.working_.push_back(std::move(working));

    // An estimate: a market order may fill higher, and commission is not in it.
    if (!spends || order.side_ != OrderSide::BUY || !currency) {
      return;
    }
    const auto price = order.price_ ? order.price_ : reference_price;
    if (!price) {
      return;
    }
    const auto spent = strategy::risk_detail::order_value(order.quantity_, *price, amount...);
    if (!spent) {
      return;
    }
    for (auto& reading : view.buying_power_) {
      if (!(reading.cash_.currency_ == *currency)) {
        continue;
      }
      if (const auto left = decimal_subtract(reading.cash_.amount_, *spent)) {
        reading.cash_.amount_ = *left;
      } else if constexpr (sizeof...(Amount) > 0) {
        if ((amount && ...)) {
          view.buying_power_.erase(view.buying_power_.begin() + (&reading - view.buying_power_.data()));
        }
      }
      return;
    }
  }

  /** @brief Drops the deferred targets that `instructions` replace; see `deferred_targets`. */
  void drop_superseded_deferred(const std::vector<Queued>& instructions) {
    if (deferred_targets_.empty()) {
      return;
    }
    const auto drop = [this](const InstrumentId& instrument) {
      for (auto at = deferred_targets_.begin(); at != deferred_targets_.end(); ++at) {
        if (at->target_.instrument_ == instrument) {
          deferred_targets_.erase(at);
          return;
        }
      }
    };
    for (const auto& instruction : instructions) {
      if (const auto* target = std::get_if<strategy::TargetPosition>(&instruction)) {
        drop(target->instrument_);
      } else if (const auto* intent = std::get_if<strategy::OrderIntent>(&instruction)) {
        drop(intent->instrument());
      } else if constexpr (sends_amounts) {
        if (const auto* amount = std::get_if<strategy::AmountIntent>(&instruction)) {
          drop(amount->instrument_);
        }
      }
    }
  }

  /**
   * @brief Releases the deferred targets whose stops are done, and drops those whose stop filled.
   *
   * `evidence`: the broker's history, or null where the caller's own ledger decided every stop.
   */
  Report release_deferred(const std::vector<OrderSnapshot>* evidence) {
    const auto batch = begin_batch();
    bool released = false;
    for (auto at = deferred_targets_.begin(); at != deferred_targets_.end();) {
      // Serialized, a stop this runner placed is not done until it is accounted for.
      if (stop_listed(at->target_.instrument_) || obligation_state(at->target_.instrument_) != ObligationState::NONE) {
        ++at;
        continue;
      }
      if (evidence != nullptr) {
        bool decided = true;
        bool filled = false;
        for (const auto& stop : at->stops_) {
          // KIS lists no order time, so a row of another day under the same number may match.
          std::optional<std::chrono::system_clock::time_point> earliest;
          std::optional<std::chrono::system_clock::time_point> latest;
          if (stop.ordered_at_) {
            earliest = *stop.ordered_at_ - order_time_tolerance_;
            latest = *stop.ordered_at_ + order_time_tolerance_;
          }
          const bool gtc = stop.time_in_force_ == TimeInForce::GOOD_TILL_CANCELLED;
          const auto* row = history_row_for(
            *evidence, stop.ref_.primary_, at->target_.instrument_, std::nullopt, earliest, latest, gtc
          );
          if (row == nullptr) {
            decided = false;
            continue;
          }
          if (row->execution_.filled_quantity_.coefficient() != 0) {
            filled = true;
          } else if (gtc ? !ends_the_order(row->status_) : strategy::order_is_open(row->status_)) {
            decided = false;
          }
        }
        if (filled) {
          ++deferred_dropped_after_fill_;
          at = deferred_targets_.erase(at);
          continue;
        }
        if (!decided) {
          ++at;
          continue;
        }
      }
      context_.submit(at->target_);
      at = deferred_targets_.erase(at);
      released = true;
    }
    // A pass with nothing released would still observe and confirm.
    if (!released) {
      return Report{};
    }
    struct Exempt {
      bool& flag_;
      explicit Exempt(bool& flag) : flag_(flag) {
        flag_ = true;
      }
      ~Exempt() {
        flag_ = false;
      }
      Exempt(const Exempt&) = delete;
      Exempt& operator=(const Exempt&) = delete;
    } exempt(releasing_deferred_);
    return settle();
  }

  /** @brief Drops the retained target and every kept intent on `instrument`. */
  void forget_retained(const InstrumentId& instrument) {
    if (instrument.symbol_.empty()) {
      return;
    }
    retained_targets_.erase(
      std::remove_if(
        retained_targets_.begin(), retained_targets_.end(),
        [&](const RetainedTarget& kept) {
          return kept.target_.instrument_ == instrument;
        }
      ),
      retained_targets_.end()
    );
    kept_intents_.erase(
      std::remove_if(
        kept_intents_.begin(), kept_intents_.end(),
        [&](const KeptIntent& kept) {
          return runner_detail::instrument_of(kept.intent_) == instrument;
        }
      ),
      kept_intents_.end()
    );
  }

  /**
   * @brief Keeps a withheld target, the latest per instrument, to plan again later.
   *
   * Returns `false` for anything but a `TargetPosition`, and while a stop, an operator's halt or a local failure holds.
   * `until_accounted`: kept until the instrument owes no order.
   */
  bool retain_withheld(
    const Queued& instruction, bool for_phase = false,
    std::optional<std::chrono::system_clock::time_point> after = std::nullopt, bool until_accounted = false
  ) {
    const auto* target = std::get_if<strategy::TargetPosition>(&instruction);
    if (target == nullptr) {
      return false;
    }
    if (
      guard_.halted(strategy::HaltReason::STOPPING) || guard_.halted(strategy::HaltReason::OPERATOR) ||
      guard_.halted(strategy::HaltReason::LOCAL_FAILURE)
    ) {
      return false;
    }
    for (auto& kept : retained_targets_) {
      if (kept.target_.instrument_ == target->instrument_) {
        kept = RetainedTarget{*target, for_phase, after, until_accounted};
        return true;
      }
    }
    retained_targets_.push_back(RetainedTarget{*target, for_phase, after, until_accounted});
    return true;
  }

  /**
   * @brief Whether a target's plan cancels an order this runner still owes, so the target must wait for it.
   *
   * A second withdrawal of a finished order is refused, which can read as an unknown outcome.
   */
  bool withdraws_owed(const Queued& instruction, const std::vector<OrderRef<Tag>>& cancel) const {
    const auto* target = std::get_if<strategy::TargetPosition>(&instruction);
    if (target == nullptr || cancel.empty() || unconfirmed_.empty()) {
      return false;
    }
    for (const auto& working : context_.portfolio().working_) {
      if (
        !(working.order_.instrument_ == target->instrument_) ||
        std::find(cancel.begin(), cancel.end(), working.ref_) == cancel.end()
      ) {
        continue;
      }
      for (const auto& entry : unconfirmed_) {
        const bool listed_row_of = !working.reserved_ && !entry.ref_.primary_.empty() &&
          working.ref_.primary_ == entry.ref_.primary_ && working.order_.instrument_ == entry.instrument_ &&
          working.order_.side_ == entry.side_;
        if (listed_row_of || is_reserved_row_of(working, entry)) {
          return true;
        }
      }
    }
    return false;
  }

  /** @brief Whether this runner owes an order on `instrument` (sent, and not yet accounted for). */
  bool owes(const InstrumentId& instrument) const {
    return std::any_of(unconfirmed_.begin(), unconfirmed_.end(), [&](const Unconfirmed& entry) {
      return entry.instrument_ == instrument;
    });
  }

  /** @brief Keeps an instruction whose order the market phase stopped, for the first permitted phase. */
  void retain_for_phase(
    const Queued& instruction, bool broker_answered = false,
    std::optional<std::chrono::system_clock::time_point> after = std::nullopt
  ) {
    if constexpr (runner_detail::sends_to_a_broker<Executor>::value) {
      if (retain_withheld(instruction, /*for_phase=*/true, after)) {
        return;
      }
      keep_intent_for_phase(instruction, broker_answered, after);
    } else {
      (void)instruction;
      (void)broker_answered;
      (void)after;
    }
  }

  /** @brief Whether the last placement's error satisfies `predicate`; call it before the next send clears the error. */
  template <typename Predicate>
  bool last_error_is(Predicate predicate) const {
    if constexpr (runner_detail::states_last_error<Executor>::value) {
      const auto& error = executor_.last_error();
      return error && predicate(*error);
    } else {
      (void)predicate;
      return false;
    }
  }

  /**
   * @brief Keeps an order intent the market phase stopped, once per instruction, with the holding at this moment.
   *
   * Not while a stop, an operator's halt or a local failure holds, nor one with an idempotency key a broker answered.
   */
  template <typename Intent = strategy::OrderIntent>
  void keep_intent_for_phase(
    const Queued& instruction, bool broker_answered,
    std::optional<std::chrono::system_clock::time_point> after = std::nullopt
  ) {
    const auto* intent = std::get_if<Intent>(&instruction);
    if (intent == nullptr) {
      if constexpr (sends_amounts && std::is_same_v<Intent, strategy::OrderIntent>) {
        keep_intent_for_phase<strategy::AmountIntent>(instruction, broker_answered, after);
      }
      return;
    }
    if (
      guard_.halted(strategy::HaltReason::STOPPING) || guard_.halted(strategy::HaltReason::OPERATOR) ||
      guard_.halted(strategy::HaltReason::LOCAL_FAILURE)
    ) {
      return;
    }
    if constexpr (std::is_same_v<Intent, strategy::OrderIntent>) {
      if (broker_answered && intent->client_order_id()) {
        return;
      }
    }
    for (const auto* seen : kept_this_pass_) {
      if (seen == &instruction) {
        return;
      }
    }
    const auto held = context_.portfolio().net_quantity_of(runner_detail::instrument_of(*intent));
    if (!held) {
      return;
    }
    kept_this_pass_.push_back(&instruction);
    kept_intents_.push_back(KeptIntent{*intent, *held, after});
  }

  struct KeptIntent;
  /**
   * @brief Keeps an intent whose plan is withheld for the account, and returns whether it did.
   *
   * A fresh one is kept only when time alone made the account stale.
   */
  template <typename Intent = strategy::OrderIntent>
  bool keep_withheld_intent(
    const Queued& instruction, const std::vector<Queued>& instructions, WithheldPlanReason reason,
    std::vector<KeptIntent>& into
  ) const {
    const auto* intent = std::get_if<Intent>(&instruction);
    if constexpr (sends_amounts && std::is_same_v<Intent, strategy::OrderIntent>) {
      if (intent == nullptr) {
        return keep_withheld_intent<strategy::AmountIntent>(instruction, instructions, reason, into);
      }
    }
    if (
      !intraday_live_ || intent == nullptr || guard_.halted(strategy::HaltReason::STOPPING) ||
      guard_.halted(strategy::HaltReason::OPERATOR) || guard_.halted(strategy::HaltReason::LOCAL_FAILURE)
    ) {
      return false;
    }
    const auto* const begin = instructions.data();
    if (!releasing_intents_.empty() && instructions.size() >= releasing_intents_.size()) {
      const auto first = instructions.size() - releasing_intents_.size();
      if (!(&instruction < begin + first) && &instruction < begin + instructions.size()) {
        into.push_back(releasing_intents_[static_cast<std::size_t>(&instruction - begin) - first]);
        return true;
      }
    }
    if (reason != WithheldPlanReason::PORTFOLIO_STALE || account_too_old_at(freshness_instant())) {
      return false;
    }
    const auto held = context_.portfolio().net_quantity_of(runner_detail::instrument_of(*intent));
    if (!held) {
      return false;
    }
    into.push_back(KeptIntent{*intent, *held, std::nullopt});
    return true;
  }

  /** @brief Whether the portfolio lists an open stop order on `instrument`. */
  bool stop_listed(const InstrumentId& instrument) const {
    for (const auto& working : context_.portfolio().working_) {
      if (
        working.order_.instrument_ == instrument && strategy::order_is_open(working.order_.status_) &&
        strategy::is_stop_order(working.order_)
      ) {
        return true;
      }
    }
    return false;
  }

  /** @brief Keeps a target whose plan waits on a stop's withdrawal; see `deferred_targets`. */
  void defer_if_waiting_on_stop(const Queued& instruction, const strategy::Plan<Tag>& planned) {
    const auto* target = std::get_if<strategy::TargetPosition>(&instruction);
    if (target == nullptr) {
      return;
    }
    for (const auto& rejection : planned.rejected_) {
      if (rejection.reason_ != strategy::RejectReason::STOP_ORDER_RESTING) {
        continue;
      }
      // `PENDING_CANCEL` included: the stop's outcome is not known yet.
      DeferredTarget deferred;
      deferred.target_ = *target;
      deferred.deferred_at_ = context_.now();
      for (const auto& working : context_.portfolio().working_) {
        if (
          working.order_.instrument_ == target->instrument_ && strategy::order_is_open(working.order_.status_) &&
          strategy::is_stop_order(working.order_)
        ) {
          deferred.stops_.push_back({working.ref_, working.order_.ordered_at_, working.order_.time_in_force_});
        }
      }
      for (auto& kept : deferred_targets_) {
        if (kept.target_.instrument_ == target->instrument_) {
          kept = std::move(deferred);
          ++targets_deferred_;
          return;
        }
      }
      deferred_targets_.push_back(std::move(deferred));
      ++targets_deferred_;
      return;
    }
  }

  /**
   * @brief Why a plan made from the current portfolio must not be acted on, or nothing.
   *
   * Asked at every plan: a source's `read_order_list` can feed the runner before the loop checks the account's age.
   */
  std::optional<WithheldPlanReason> plan_withhold_reason(bool would_cancel) const {
    const auto& portfolio = context_.portfolio();
    // No opt-out reaches this: a fill between the two reads makes a position vanish.
    // A deferred release is exempt: its stop's history showed that nothing filled.
    if (!releasing_deferred_ && portfolio.listing_newer_than_holdings()) {
      return WithheldPlanReason::PORTFOLIO_SUPERSEDED;
    }
    // The epoch means never read.
    const bool never_read = portfolio.as_of_ == std::chrono::system_clock::time_point{};
    const bool too_old = !never_read && maximum_portfolio_age_ &&
      (intraday_live_ ? account_too_old() : freshness_instant() - portfolio.as_of_ > *maximum_portfolio_age_);

    if (never_read || too_old) {
      // No opt-out allows a withdrawal: an account that looks flat makes a protective order look opposed.
      if (would_cancel) {
        return never_read ? WithheldPlanReason::PORTFOLIO_ABSENT : WithheldPlanReason::PORTFOLIO_STALE;
      }
      if (require_known_portfolio_ && !(never_read && allow_absent_portfolio_)) {
        return never_read ? WithheldPlanReason::PORTFOLIO_ABSENT : WithheldPlanReason::PORTFOLIO_STALE;
      }
      // No early return: an opted-out placement still meets the hold below.
    }
    // Any hold that refuses the replacement: the withdrawal would already have gone.
    if (guard_.blocking_reason()) {
      return WithheldPlanReason::PLACEMENT_HELD;
    }
    return std::nullopt;
  }

  /** @brief The instant a snapshot's age is measured at: the later of the decision and the last clock reading. */
  std::chrono::system_clock::time_point freshness_instant() const {
    return observed_at_ > context_.now() ? observed_at_ : context_.now();
  }

  /** @brief Whether the account is older than the age allows at `planning_instant()`. */
  bool account_too_old() const {
    return account_too_old_at(planning_instant());
  }

  /** @brief Whether the account is too old at `at`; intraday, by the older of holdings and listing. */
  bool account_too_old_at(std::chrono::system_clock::time_point at) const {
    const auto& portfolio = context_.portfolio();
    const bool listing_older = intraday_live_ && portfolio.working_as_of_ != std::chrono::system_clock::time_point{} &&
      portfolio.working_as_of_ < portfolio.as_of_;
    const auto read_at = listing_older ? portfolio.working_as_of_ : portfolio.as_of_;
    return maximum_portfolio_age_ && at - read_at > *maximum_portfolio_age_;
  }

  /**
   * @brief Restores the enclosing batch's session and queue at the end of a batch.
   *
   * An exception drops what a nested batch queued.
   */
  struct BatchScope {
    std::optional<strategy::MarketSession>* slot_;
    std::optional<strategy::MarketSession> previous_;
    Context* context_{nullptr};
    decltype(std::declval<Context&>().drain()) held_{};
    /** @brief The uncaught exceptions when a queue was set aside. */
    int exceptions_{0};

    BatchScope(std::optional<strategy::MarketSession>* slot, std::optional<strategy::MarketSession> previous)
    : slot_(slot), previous_(std::move(previous)) {}
    BatchScope(const BatchScope&) = delete;
    BatchScope& operator=(const BatchScope&) = delete;
    BatchScope(BatchScope&& other) noexcept
    : slot_(other.slot_),
      previous_(std::move(other.previous_)),
      context_(other.context_),
      held_(std::move(other.held_)),
      exceptions_(other.exceptions_) {
      other.slot_ = nullptr;
      other.context_ = nullptr;
    }
    BatchScope& operator=(BatchScope&&) = delete;
    ~BatchScope() {
      if (slot_ != nullptr) {
        *slot_ = std::move(previous_);
      }
      if (context_ != nullptr) {
        const bool unwinding = std::uncaught_exceptions() > exceptions_;
        context_detail::PortfolioAccess::restore_queued(*context_, std::move(held_), /*keep_later=*/!unwinding);
      }
    }
  };

  /** @brief Hides `ctx.depth` for one history dispatch. */
  class DepthHidden {
  public:
    explicit DepthHidden(Context& context) noexcept
    : context_(context), was_(context_detail::PortfolioAccess::hide_depth(context, true)) {}
    DepthHidden(const DepthHidden&) = delete;
    DepthHidden& operator=(const DepthHidden&) = delete;
    ~DepthHidden() {
      context_detail::PortfolioAccess::hide_depth(context_, was_);
    }

  private:
    Context& context_;
    bool was_;
  };

  /**
   * @brief Under the intraday policy, opens a batch in the event's session, else the session now.
   *
   * A batch nested in another sets the enclosing queue aside until it ends.
   */
  [[nodiscard]] BatchScope begin_batch(const strategy::MarketSession* of_event = nullptr) {
    BatchScope scope(&batch_session_, batch_session_);
    if (batch_session_) {
      scope.exceptions_ = std::uncaught_exceptions();
      scope.context_ = &context_;
      scope.held_ = context_.drain();
    }
    batch_session_.reset();
    if (!intraday_live_ || !session_clock_) {
      return scope;
    }
    const auto now = session_clock_();
    note_session(now);
    batch_session_ = of_event != nullptr ? *of_event : now;
    context_.set_phase(now.phase_);
    return scope;
  }

  /** @brief Suspends the enclosing batch for `on_stop` and its pass; what a crossed batch queued is discarded. */
  [[nodiscard]] BatchScope suspend_batch() {
    if (batch_crossed()) {
      static_cast<void>(context_.drain());
    }
    BatchScope scope(&batch_session_, batch_session_);
    batch_session_.reset();
    return scope;
  }

  /** @brief Whether the session has changed since the current batch began; never in a closing pass. */
  bool batch_crossed() const {
    return !closing_pass_ && batch_session_ && session_clock_ && session_clock_() != *batch_session_;
  }

  /** @brief The instant a plan's account is aged at: the freshness instant, or, intraday, the wall clock when later. */
  std::chrono::system_clock::time_point planning_instant() const {
    const auto at = freshness_instant();
    if (!intraday_live_ || !wall_clock_) {
      return at;
    }
    const auto now = wall_clock_();
    return now > at ? now : at;
  }

  /** @brief The instant a send counts at in the order-rate window; the decision instant if no loop gave a reading. */
  std::chrono::system_clock::time_point send_instant() const {
    return observed_at_ == std::chrono::system_clock::time_point{} ? context_.now() : freshness_instant();
  }

  /** @brief The detail recorded with a withheld plan, naming the hold where there is one. */
  std::string withhold_detail(WithheldPlanReason reason) const {
    if (reason != WithheldPlanReason::PLACEMENT_HELD) {
      return {};
    }
    const auto holding = guard_.blocking_reason();
    return holding ? std::string(strategy::halt_reason_name(*holding)) : std::string{};
  }

  /** @brief The instrument an instruction is about. */
  static InstrumentId instruction_instrument(const Queued& instruction) {
    if (const auto* target = std::get_if<strategy::TargetPosition>(&instruction)) {
      return target->instrument_;
    }
    if (const auto* order = std::get_if<strategy::OrderIntent>(&instruction)) {
      return order->instrument();
    }
    if constexpr (sends_amounts) {
      if (const auto* amount = std::get_if<strategy::AmountIntent>(&instruction)) {
        return amount->instrument_;
      }
    }
    return InstrumentId{};
  }

  /** @brief The tag an instruction carries. */
  static std::string instruction_tag(const Queued& instruction) {
    if (const auto* target = std::get_if<strategy::TargetPosition>(&instruction)) {
      return target->tag_;
    }
    if (const auto* order = std::get_if<strategy::OrderIntent>(&instruction)) {
      return order->tag();
    }
    if constexpr (sends_amounts) {
      if (const auto* amount = std::get_if<strategy::AmountIntent>(&instruction)) {
        return amount->tag_;
      }
    }
    return {};
  }

  /**
   * @brief Sends one cancellation, and marks the instrument when its outcome is unknown.
   *
   * `fenced`: checked against the batch's session.
   */
  void send_cancel(const OrderRef<Tag>& ref, Report& report, bool fenced = false) {
    // A cancellation needs a journal that can record it, but the ledger never holds one.
    if (guard_.halted(strategy::HaltReason::LOCAL_FAILURE) || run_writes_closed()) {
      ++instructions_unavailable_;
      report.unavailable_cancel_.push_back(ref);
      return;
    }
    // Only holds about withdrawals: a failed holdings poll must not keep an order resting (`halt_blocks`).
    if (const auto holding = guard_.blocking_reason_for(strategy::InstructionClass::WITHDRAWAL)) {
      ++cancels_refused_;
      report.refused_cancel_.push_back(RefusedCancel<Tag>{ref, *holding});
      return;
    }
    // The broker's own row first, over this runner's reserved one.
    const WorkingOrder<Tag>* working = nullptr;
    for (const auto& row : context_.portfolio().working_) {
      if (row.ref_ == ref && (working == nullptr || (working->reserved_ && !row.reserved_))) {
        working = &row;
      }
    }
    if (working == nullptr) {
      ++cancels_unresolved_;
      report.unresolved_cancel_.push_back(ref);
      return;
    }
    // A restored or swept order carries its number alone, which some brokers cannot cancel by.
    if (working->reserved_ && serialized() && !cancellable_reservation(*working)) {
      ++cancels_rejected_;
      report.rejected_cancel_.push_back(RejectedCancel<Tag>{ref, /*by_broker=*/false});
      return;
    }
    if (fenced && batch_crossed()) {
      ++instructions_unavailable_;
      report.unavailable_cancel_.push_back(ref);
      return;
    }
    const auto outcome = executor_.cancel(*working);
    note_executor_failure(send_outcome_is_local_failure(outcome));
    // No default, so a new outcome fails to compile (`-Werror=switch`).
    switch (outcome) {
      case SendOutcome::ACCEPTED:
        // Accepted is only a request: a listing shows whether the order stopped.
        // Counted in the rate window, which itself never refuses a cancellation.
        guard_.note_sent(send_instant());
        note_withdrawal_accepted(ref);
        if (lists_sends_) {
          report.would_cancel_.push_back(ref);
        }
        return;
      case SendOutcome::REJECTED:
        // A fill is an ordinary reason for this refusal, so the order may no longer be working.
        guard_.note_sent(send_instant());
        ++cancels_rejected_;
        report.rejected_cancel_.push_back(RejectedCancel<Tag>{ref, /*by_broker=*/true});
        return;
      case SendOutcome::INDETERMINATE:
        ledger_.mark(working->order_.instrument_, "a cancellation request has an unknown outcome");
        guard_.note_sent(send_instant());
        ++cancels_indeterminate_;
        report.indeterminate_cancel_.push_back(ref);
        return;
      case SendOutcome::REFUSED_LOCALLY:
        // Nothing was sent, so no `note_sent`.
        ++cancels_rejected_;
        report.rejected_cancel_.push_back(RejectedCancel<Tag>{ref, /*by_broker=*/false});
        return;
      case SendOutcome::UNAVAILABLE:
        ++instructions_unavailable_;
        report.unavailable_cancel_.push_back(ref);
        return;
    }
  }

  /**
   * @brief Plans a weight-sized intent as the target it states.
   *
   * A resting stop refuses it, unless the holding already meets it.
   */
  strategy::Plan<Tag> plan_weight(const strategy::OrderIntent& intent, const strategy::ReconcileInputs& inputs) const {
    strategy::Plan<Tag> plan;
    const auto converted = strategy::weight_target(intent, inputs);
    if (!converted.target_) {
      plan.rejected_.push_back(
        strategy::Rejection{
          converted.refused_.value_or(strategy::RejectReason::NOT_REPRESENTABLE), intent.instrument(), intent.tag()
        }
      );
      return plan;
    }
    if (stop_listed(intent.instrument())) {
      // Already met: the stop protects the holding, and stays.
      const auto held = context_.portfolio().net_quantity_of(intent.instrument());
      const auto gap = held ? decimal_subtract(*held, converted.target_->target_quantity_) : std::nullopt;
      if (gap && gap->coefficient() == 0) {
        return plan;
      }
      plan.rejected_.push_back(
        strategy::Rejection{strategy::RejectReason::STOP_ORDER_RESTING, intent.instrument(), intent.tag()}
      );
      return plan;
    }
    return strategy::reconcile(*converted.target_, context_.portfolio(), inputs);
  }

  /** @brief Reconciles one queued instruction against the current portfolio. */
  strategy::Plan<Tag> plan_for(const Queued& instruction) {
    const auto id = instruction_instrument(instruction);
    const auto* reference = context_.find_instrument(id);
    const auto band = band_for(id);

    strategy::ReconcileInputs inputs;
    inputs.instrument_ = reference;
    inputs.reference_price_ = context_.last_price(id);
    inputs.limits_ = band.applied_;
    inputs.portfolio_value_ = portfolio_value_;
    inputs.portfolio_value_currency_ = portfolio_value_currency_;
    inputs.tolerance_ = tolerance_;
    inputs.reserved_rows_are_unconfirmed_ = keeps_sent_orders_until_listed;
    // The index no longer describes a portfolio replaced or edited since.
    if (
      pass_rows_ != nullptr &&
      (context_detail::PortfolioAccess::replacements(context_) != rows_replacements_ ||
        context_detail::PortfolioAccess::runner_edits(context_) != rows_edits_)
    ) {
      pass_rows_ = nullptr;
    }
    inputs.rows_ = pass_rows_;

    auto plan = [&] {
      if (const auto* target = std::get_if<strategy::TargetPosition>(&instruction)) {
        return strategy::reconcile(*target, context_.portfolio(), inputs);
      }
      if (const auto* intent = std::get_if<strategy::OrderIntent>(&instruction)) {
        // Reconciled as an order, a weight would buy the whole allocation at every rebalance.
        if (strategy::size_kind_is_target(intent->size().kind())) {
          return plan_weight(*intent, inputs);
        }
        return strategy::reconcile(*intent, context_.portfolio(), inputs);
      }
      if constexpr (sends_amounts) {
        if (const auto* amount = std::get_if<strategy::AmountIntent>(&instruction)) {
          if (
            runner_detail::sends_to_a_broker<Executor>::value &&
            !(runner_detail::places_amounts<Executor>::value && serialized())
          ) {
            strategy::Plan<Tag> refused;
            refused.rejected_.push_back(
              strategy::Rejection{strategy::RejectReason::BINDING_REFUSED, amount->instrument_, amount->tag_}
            );
            return refused;
          }
          return strategy::reconcile(*amount, context_.portfolio(), inputs);
        }
      }
      return strategy::Plan<Tag>{};
    }();

    // Counted even when the plan places nothing.
    if (band.withheld_) {
      ++price_bands_withheld_;
      mark_withheld_band(plan, *band.withheld_);
    }
    return plan;
  }

  /**
   * @brief Records what the broker said about `order`; call it at its `REJECTED`, before the next send clears the
   *   error.
   */
  void note_broker_refusal(const strategy::PlannedOrder& order) {
    if constexpr (runner_detail::states_last_error<Executor>::value) {
      const auto& error = executor_.last_error();
      if (!error) {
        // Cleared: an executor may refuse and state nothing, and an older refusal is not this one.
        last_broker_refusal_.reset();
        return;
      }
      BrokerRefusal refusal;
      refusal.code_ = error->broker_code_;
      refusal.message_ = error->message_;
      refusal.instrument_ = order.instrument_;
      refusal.tag_ = order.tag_;
      last_broker_refusal_ = std::move(refusal);
    } else {
      static_cast<void>(order);
    }
  }

  /** @brief A price band and when it was received; see `set_price_limits`. */
  struct DatedBand {
    /** @brief The band as the broker published it. */
    PriceLimits limits_;
    /** @brief When this runner was given the band. */
    std::chrono::system_clock::time_point received_at_{};
    /** @brief The instant the band's age is measured from: the exchange's stamp, but never later than the receipt. */
    std::chrono::system_clock::time_point as_of() const noexcept {
      if (!limits_.exchange_time_) {
        return received_at_;
      }
      return *limits_.exchange_time_ < received_at_ ? *limits_.exchange_time_ : received_at_;
    }
  };
  /** @brief The band a plan may use, or the one it was denied; see `band_for`. */
  struct BandDecision {
    /** @brief The band to clamp with, if any. */
    std::optional<PriceLimits> applied_;
    /** @brief The band held back, if any. */
    std::optional<PriceLimits> withheld_;
  };

  /** @brief The band to apply to `id`'s prices, or the one held back; neither when none is registered. */
  BandDecision band_for(const InstrumentId& id) const {
    BandDecision decision;
    const auto found = price_limits_.find(id);
    if (found == price_limits_.end()) {
      return decision;
    }
    if (!maximum_price_limits_age_ && !allow_unbounded_price_limits_age_) {
      decision.withheld_ = found->second.limits_;
      return decision;
    }
    // `set_observed_at` may have moved back, and a negative age would pass every maximum.
    if (found->second.as_of() > freshness_instant()) {
      decision.withheld_ = found->second.limits_;
      return decision;
    }
    if (maximum_price_limits_age_ && freshness_instant() - found->second.as_of() > *maximum_price_limits_age_) {
      decision.withheld_ = found->second.limits_;
      return decision;
    }
    decision.applied_ = found->second.limits_;
    return decision;
  }

  /** @brief Marks the orders in `plan` whose price the `withheld` band would have clamped. */
  static void mark_withheld_band(strategy::Plan<Tag>& plan, const PriceLimits& withheld) {
    for (auto& order : plan.place_) {
      if (!order.price_) {
        continue;
      }
      bool would_move = false;
      static_cast<void>(strategy::reconcile_detail::clamp_to_limits(
        *order.price_, order.side_, std::optional<PriceLimits>(withheld), would_move
      ));
      order.price_would_have_been_clamped_ = would_move;
    }
  }

  Strategy strategy_;
  strategy::RiskGuard guard_;
  /** @brief Placements that may have left an order at the broker. */
  std::size_t placements_at_broker_{0};
  /** @brief Orders sent in a phase the limits do not permit. */
  std::size_t sends_outside_permitted_phase_{0};
  /** @brief How old a snapshot may be before a plan made from it is withheld. */
  std::optional<std::chrono::nanoseconds> maximum_portfolio_age_;
  /** @brief The last clock reading a loop reported (`set_observed_at`). */
  std::chrono::system_clock::time_point observed_at_{};
  bool intraday_live_{false};
  std::function<strategy::MarketSession()> session_clock_;
  std::optional<strategy::MarketSession> batch_session_;
  bool closing_pass_{false};
  bool keep_for_phase_{true};
  /** @brief The session last reported (`note_session`). */
  std::optional<strategy::MarketSession> session_;
  std::function<std::chrono::system_clock::time_point()> wall_clock_;
  /** @brief Whether the runner may act with no snapshot at all. */
  bool allow_absent_portfolio_{false};
  /** @brief Whether a placement needs a portfolio that has been read; by default, if the executor sends to a broker. */
  bool require_known_portfolio_{runner_detail::sends_to_a_broker<Executor>::value};
  bool probing_sellable_{false};
  strategy::SellableConventionProbe<Tag> sellable_probe_;
  Context context_;
  /** @brief Halts for a local failure, keeping the first reason. */
  void note_local_failure(std::string detail) {
    if (!guard_.halted(strategy::HaltReason::LOCAL_FAILURE)) {
      guard_.halt(strategy::HaltReason::LOCAL_FAILURE, std::move(detail));
    }
  }

  /**
   * @brief Halts if the executor reports a new local failure, or `refused` to send without counting one.
   *
   * Call it after every send, whatever the outcome.
   */
  void note_executor_failure(bool refused) {
    const auto failures = executor_journal_failures();
    if (failures > acknowledged_journal_failures_) {
      // The line may be on disk whole, in part, or not at all.
      note_run_journal_write_failed();
      auto detail = executor_journal_error();
      note_local_failure(detail.empty() ? std::string("the order journal could not be written") : std::move(detail));
      return;
    }
    if (refused && failures == 0) {
      // An executor with no journal reports no count but can still refuse.
      note_local_failure("local machinery refused to send");
    }
  }

  /** @brief How many of the executor's journal writes have failed, or zero when it cannot say. */
  std::size_t executor_journal_failures() const {
    return executor_journal_failures_impl(0);
  }

  template <typename E = Executor>
  auto executor_journal_failures_impl(int) const -> decltype(std::declval<const E&>().journal_failures()) {
    return executor_.journal_failures();
  }

  std::size_t executor_journal_failures_impl(...) const {
    return 0;
  }

  /** @brief What the executor says went wrong with its journal, or empty. */
  std::string executor_journal_error() const {
    return executor_journal_error_impl(0);
  }

  template <typename E = Executor>
  auto executor_journal_error_impl(int) const
    -> decltype(std::declval<const E&>().last_journal_error(), std::string()) {
    return executor_.last_journal_error();
  }

  std::string executor_journal_error_impl(...) const {
    return {};
  }

  Executor executor_;
  IndeterminacyLedger ledger_;
  /** @brief The run's cash and own shares, only with `RiskLimits::run_budget_`. */
  std::optional<RunLedger> run_;
  /**
   * @brief What the run's accepted buys commit where no listing keeps them; empty, refusing buys, if it does not fit.
   */
  std::optional<Decimal64> run_committed_{Decimal64(0, 0)};
  /** @brief Whether a replay's queue rows carry the run's open orders. */
  bool run_rows_listed_{false};
  /** @brief Whether a report lists the orders and cancellations sent. */
  bool lists_sends_{true};
  /** @brief The instruments of the run's orders of unknown outcome, until reconciled. */
  std::vector<InstrumentId> run_unknown_;
  std::optional<RunOpening> run_opening_;
  std::optional<RunRecoverySummary> run_recovery_;
  /** @brief Whether a resume found an intact journal with no run; nothing is spent or sold. */
  bool run_absent_{false};
  /** @brief Whether `run_` is the old run, still closing: its orders are booked to it, and it spends nothing. */
  bool run_closing_{false};
  /** @brief The old run's orders whose cancellation was sent, by journal id, so each is sent once per process. */
  std::vector<std::string> run_cancels_sent_;
  /** @brief Whether a budgeted runner's journal write has failed; never cleared. */
  bool run_journal_latched_{false};
  /** @brief Every ledger id the journal holds, so a generated one never repeats it. */
  std::unordered_set<std::string> run_ids_;
  std::size_t acknowledged_journal_failures_{0};
  std::map<InstrumentId, DatedBand> price_limits_;
  /** @brief How old a band may be and still be applied. */
  std::optional<std::chrono::nanoseconds> maximum_price_limits_age_;
  /** @brief Whether a band of any age is applied. */
  bool allow_unbounded_price_limits_age_{false};
  /** @brief Plans built while a band was held back. */
  std::size_t price_bands_withheld_{0};
  /** @brief Orders the broker refused with a price a withheld band would have clamped. */
  std::size_t unclamped_orders_rejected_{0};
  /** @brief Orders refused before sending with a price a withheld band would have clamped. */
  std::size_t unclamped_orders_refused_{0};
  /** @brief Orders reconciliation could not build. */
  std::size_t orders_unbuildable_{0};
  /** @brief Orders held back because their instrument was in the ledger. */
  std::size_t orders_reconcile_withheld_{0};
  /** @brief Orders the risk guard refused. */
  std::size_t orders_guard_refused_{0};
  /** @brief Orders the binding refused to send. */
  std::size_t orders_binding_refused_{0};
  /** @brief Orders the broker refused. */
  std::size_t orders_broker_refused_{0};
  /** @brief Orders with an unknown outcome. */
  std::size_t orders_indeterminate_{0};
  /** @brief Cancellations the broker or the binding refused. */
  std::size_t cancels_rejected_{0};
  /** @brief Cancellations a hold refused. */
  std::size_t cancels_refused_{0};
  /** @brief Cancellations naming an order the portfolio does not list. */
  std::size_t cancels_unresolved_{0};
  /** @brief Cancellations with an unknown outcome. */
  std::size_t cancels_indeterminate_{0};
  /** @brief Plans held back whole. */
  std::size_t plans_withheld_{0};
  std::size_t warmup_instructions_discarded_{0};
  /** @brief Whether `expect_books` or `allow_undefined_book` was called. */
  bool books_stated_{false};
  /** @brief Whether `start` has run. */
  bool started_{false};
  /** @brief A stop a deferred target waits on, with the order time its listing showed, if any. */
  struct DeferredStop {
    OrderRef<Tag> ref_;
    std::optional<std::chrono::system_clock::time_point> ordered_at_;
    TimeInForce time_in_force_{TimeInForce::UNKNOWN};
  };
  /** @brief A target waiting for its stops' withdrawal. */
  struct DeferredTarget {
    strategy::TargetPosition target_;
    /** @brief The stops it waits on, whose own history rows decide its release. */
    std::vector<DeferredStop> stops_;
    /** @brief When it was deferred, which bounds the history read for those rows. */
    std::chrono::system_clock::time_point deferred_at_{};
  };
  /** @brief Targets waiting for a stop's withdrawal; see `deferred_targets`. */
  std::vector<DeferredTarget> deferred_targets_;

  std::vector<Unconfirmed> unconfirmed_;
  /** @brief Whether this runner can serialize its orders; see `serialized`. */
  static constexpr bool can_serialize = keeps_sent_orders_until_listed && runner_detail::serializes<Executor>::value;
  /** @brief Whether a run budget's run can live in this runner's journal. */
  static constexpr bool keeps_run_in_journal =
    journals_to_a_broker && can_serialize && runner_detail::can_journal_run<Executor>::value;
  bool overlapping_{false};
  bool recovered_{false};
  std::vector<Boundary> boundaries_;
  std::size_t orders_awaiting_confirmation_{0};
  std::chrono::nanoseconds confirmation_timeout_{std::chrono::minutes(10)};
  std::size_t orders_unconfirmed_timed_out_{0};
  /** @brief A retained target, and whether it waits for the market phase rather than for the account. */
  struct RetainedTarget {
    strategy::TargetPosition target_;
    bool for_phase_{false};
    /** @brief Planned again only after a holdings read later than this. */
    std::optional<std::chrono::system_clock::time_point> after_;
    /** @brief Whether it is planned again only once the instrument owes no order. */
    bool until_accounted_{false};
  };
  /** @brief Withheld targets, one per instrument; see `retry_retained_targets`. */
  std::vector<RetainedTarget> retained_targets_;
  /** @brief An order intent kept for later, and the instrument's net holding when it was kept. */
  struct KeptIntent {
    std::conditional_t<sends_amounts, runner_detail::OrderOrAmount, strategy::OrderIntent> intent_;
    Decimal64 held_;
    /** @brief As for `RetainedTarget::after_`. */
    std::optional<std::chrono::system_clock::time_point> after_;
  };
  std::vector<KeptIntent> kept_intents_;
  /** @brief The intents `retry_retained_targets` released into the pass in progress. */
  std::vector<KeptIntent> releasing_intents_;
  std::size_t kept_intents_dropped_{0};
  /** @brief The instructions kept for the phase in the current pass, so each is kept once. */
  std::vector<const Queued*> kept_this_pass_;
  /** @brief The index of the portfolio's rows while a pass plans, or null. */
  const strategy::PortfolioRows* pass_rows_{nullptr};
  /** @brief The context's count of portfolio replacements when `pass_rows_` was built. */
  std::uint64_t rows_replacements_{0};
  /** @brief The context's count of portfolio edits when `pass_rows_` was built. */
  std::uint64_t rows_edits_{0};
  /** @brief Whether a deferred target is being released, which `plan_withhold_reason` exempts. */
  bool releasing_deferred_{false};
  /** @brief How many targets were ever deferred. */
  std::size_t targets_deferred_{0};
  /** @brief How many deferred targets were dropped after a fill. */
  std::size_t deferred_dropped_after_fill_{0};
  /** @brief Instructions not sent because local machinery was unavailable. */
  std::size_t instructions_unavailable_{0};
  /** @brief What the broker said about the most recent order it refused. */
  std::optional<BrokerRefusal> last_broker_refusal_;
  std::optional<strategy::Rejection> last_unbuildable_;
  std::optional<Decimal64> portfolio_value_;
  std::optional<Currency> portfolio_value_currency_;
  strategy::TradeTolerance tolerance_;

  friend struct runner_detail::ReplayAccess;
};

namespace runner_detail {

/** @brief How a replay books its executions in a budgeted runner's run (`backtest::Backtester`). */
struct ReplayAccess {
  /** @brief Whether the runner keeps a run. */
  template <typename R>
  static bool has_run(const R& runner) noexcept {
    return runner.run_.has_value();
  }

  /** @brief Whether a target waits on a stop's cancellation. */
  template <typename R>
  static bool has_deferred(const R& runner) noexcept {
    return !runner.deferred_targets_.empty();
  }

  /** @brief Says the replay's queue rows carry the runner's open orders, so it keeps no commitment of its own. */
  template <typename R>
  static void rows_listed(R& runner) noexcept {
    runner.run_rows_listed_ = true;
  }

  /** @brief Feeds a bar whose series, price and time the replay has already put in the runner's context. */
  template <typename R>
  static typename R::Report feed_recorded(R& runner, const strategy::BarEvent& event) {
    runner.refuse_bar_without_books();
    const auto batch = runner.begin_batch();
    return runner.handle_bar(event);
  }

  /** @brief Leaves `would_place_` and `would_cancel_` out of the runner's reports. */
  template <typename R>
  static void omit_send_lists(R& runner) noexcept {
    runner.lists_sends_ = false;
  }

  /** @brief Books one execution in the runner's run, which must be open; `false` if `RunLedger::book` refuses it. */
  template <typename R>
  static bool book(
    R& runner, const InstrumentId& instrument, OrderSide side, const Decimal64& filled, const Money& amount,
    const Decimal64& fee
  ) {
    return runner.run_->book(instrument, side, filled, amount, fee);
  }

  /** @brief A copy of the runner's run, if it keeps one. */
  template <typename R>
  static std::optional<RunLedger> run_copy(const R& runner) {
    return runner.run_;
  }

  /** @brief Replaces the runner's run, which must be open, with a copy the replay booked into. */
  template <typename R>
  static void install_run(R& runner, RunLedger&& run) {
    *runner.run_ = std::move(run);
  }
};

} // namespace runner_detail

/**
 * @brief A runner that sends nothing: handlers fire and instructions are recorded by a
 *   `RecordingExecutor`.
 *
 * It runs the same pipeline as a live session. A dry-run program contains no broker or network code
 * (though the package's link line still carries the transport libraries).
 *
 * @code
 * runner::DryRunner<MyStrategy> dry(MyStrategy{}, limits);
 * dry.context().set_instrument(reference);
 * const auto report = dry.feed(strategy::make_bar_event(id, BarInterval{1, BarUnit::DAY}, BarStamp::CLOSE, bar));
 * // report.would_place_ holds what would have been sent
 * @endcode
 *
 * @tparam Strategy The strategy type.
 * @tparam CapsType The broker capabilities the strategy sees.
 */
template <typename Strategy, typename CapsType = strategy::NoCaps>
using DryRunner = Runner<Strategy, CapsType, DryTag, RecordingExecutor<DryTag>>;

} // namespace runner
} // namespace algotradelib
