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

// Whether an executor can ask the broker what may be sold of one instrument.
//
// Detected rather than required, for the same reason the strategy's handlers are: a dry runner, a
// replay's queueing executor and a test double have no broker to ask, and none of them should have
// to grow a method that returns nothing. An executor bound to a broker whose holdings already carry
// the figure declares it too and answers nothing, so the runner's own condition stays one test.
template <typename Executor, typename = void>
struct fills_sellable : std::false_type {};

template <typename Executor>
struct fills_sellable<
  Executor, std::void_t<decltype(std::declval<Executor&>().sellable_quantity(std::declval<const InstrumentId&>()))>
> : std::true_type {};

// Whether `Executor` states what its sellable *inquiry* answer is evidence of.
//
// Detected rather than required, and the default is what matters: an executor that answers a
// sellable quantity and says nothing about its basis is treated as having established nothing, so
// the guard refuses rather than measuring a sell against a figure nobody characterized. A consumer's
// own executor gets that default without being told it exists, which is the point -- the alternative
// default would silently enforce against whatever its author happened to return.
template <typename Executor, typename = void>
struct states_sellable_basis : std::false_type {};

template <typename Executor>
struct states_sellable_basis<Executor, std::void_t<decltype(Executor::sellable_inquiry_basis())>> : std::true_type {};

// Returns what `Executor`'s inquiry answer is evidence of, or an unestablished basis.
template <typename Executor>
constexpr SellableBasis sellable_inquiry_basis_of() {
  if constexpr (states_sellable_basis<Executor>::value) {
    return Executor::sellable_inquiry_basis();
  } else {
    return SellableBasis{};
  }
}

// Whether `Executor` can say which reference the broker issued for the order it just accepted.
//
// Detected rather than required, for the same reason as above: a dry runner and a replay's
// queueing executor have no broker to have been answered by. A reservation written without one is
// still worth writing -- a limit that ignored the order would be the worse failure -- but it cannot
// be cancelled by reference until a listing supplies one.
template <typename Executor, typename = void>
struct reports_last_ref : std::false_type {};

template <typename Executor>
struct reports_last_ref<Executor, std::void_t<decltype(std::declval<const Executor&>().last_ref())>> : std::true_type {
};

// Whether `Executor` decides which venue an order that names none is sent to.
//
// Detected rather than required: only a broker binding routes, and a dry runner, an observer and a
// replay's queueing executor send the planned venue as it stands. `live::SessionExecutor` answers
// with its `default_route()`, and a `JournalingExecutor` forwards its inner executor's answer.
template <typename Executor, typename = void>
struct resolves_route : std::false_type {};

template <typename Executor>
struct resolves_route<
  Executor, std::void_t<decltype(std::declval<const Executor&>().requested_route(Venue::UNSPECIFIED))>
> : std::true_type {};

// Whether `Executor` can say **why** the last instruction failed.
//
// Detected rather than required, on the same terms as the two above: a dry runner refuses nothing
// and a replay's queueing executor has no broker to be refused by, so neither should have to grow a
// method that answers nothing. An executor that binds a session declares
// `const std::optional<BrokerError>& last_error() const` and its refusals then reach
// `Runner::last_broker_refusal`, where a report can carry the broker's own code and message instead
// of a count with nothing to chase.
//
// **The *shape* is detected, not the name.** An earlier version asked only whether `last_error()`
// was a valid expression, which would have selected this branch for any executor that happened to
// have a method of that name -- one returning `std::optional<std::string>`, say -- and then failed
// to compile on `broker_code_`. A name is not a contract; the return type is.
template <typename Executor, typename = void>
struct states_last_error : std::false_type {};

template <typename Executor>
struct states_last_error<
  Executor,
  std::enable_if_t<
    std::is_same_v<std::decay_t<decltype(std::declval<const Executor&>().last_error())>, std::optional<BrokerError>>
  >
> : std::true_type {};

// Whether `Executor` journals what it sends (`JournalingExecutor`); a runner sending through one to a
// broker is serialized unless told otherwise (`Runner::allow_overlapping_orders`).
template <typename Executor, typename = void>
struct journals : std::false_type {};

template <typename Executor>
struct journals<Executor, std::void_t<decltype(std::declval<const Executor&>().journal_failures())>> : std::true_type {
};

// Whether `Executor` writes what serialization needs: the holding an order was decided against, the
// line it wrote for the order, and a line the runner builds (a discharge or a hold).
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

// Whether `Executor` can keep a run budget's records in its journal: it stamps a run's placements (`set_run`)
// and names a ledger line (`next_run_id`), as `JournalingExecutor` does. A live budgeted runner needs it.
template <typename Executor, typename = void>
struct can_journal_run : std::false_type {};

template <typename Executor>
struct can_journal_run<
  Executor,
  std::void_t<
    decltype(std::declval<Executor&>().set_run(std::string())), decltype(std::declval<Executor&>().next_run_id())
  >
> : std::true_type {};

// `Caps::has_base_fee` (`BrokerCaps`), false for a capability set that does not declare it.
template <typename Caps, typename = void>
struct takes_base_fee : std::false_type {};

template <typename Caps>
struct takes_base_fee<Caps, std::void_t<decltype(Caps::has_base_fee)>> : std::bool_constant<Caps::has_base_fee> {};

// Whether `Executor` takes an order's settlement with its closing line (`JournalingExecutor::record`).
template <typename Executor, typename = void>
struct records_settlement : std::false_type {};

template <typename Executor>
struct records_settlement<
  Executor,
  std::void_t<decltype(std::declval<Executor&>().record(
    std::declval<JournalEntry&>(), std::declval<const OrderSettlement&>()
  ))>
> : std::true_type {};

// Whether `Executor` sends a market buy by amount, stating the baseline as for any order (`JournalingExecutor`).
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

// What an owed order keeps where a buy's fee can come out of what it bought (`BrokerCaps::has_base_fee`); empty
// elsewhere, so an order is laid out as without it.
template <bool BaseFee>
struct BaseFeeState {
  struct Settled {
    // What the row that settled it said.
    OrderSettlement row_;
    // What holdings must show of a buy whose fee was in the coin.
    std::optional<Decimal64> net_;
  };
  // Made when a row settles the order, so an order in flight carries a pointer.
  std::shared_ptr<const Settled> settled_by_;
  // Whether the history is asked for it at once, and how often it was.
  bool early_read_{false};
  int early_reads_{0};

  // Takes what an ended row said. `false`, changing nothing, for a buy's fill whose fee is not stated yet or, with
  // `why` set, cannot be right.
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

// `State`, and where a buy can be sent by amount (`BrokerCaps::has_amount_order`), whether the order was.
template <bool Amounts, typename State>
struct AmountState : State {
  // Its quantity is an estimate then: only its own ended row says what it filled.
  bool by_amount_{false};
};

template <typename State>
struct AmountState<false, State> : State {};

// Whether an owed order was sent by amount.
template <typename State>
constexpr bool sent_by_amount(const AmountState<true, State>& entry) noexcept {
  return entry.by_amount_;
}
template <typename State>
constexpr bool sent_by_amount(const AmountState<false, State>&) noexcept {
  return false;
}

// Whether what an owed order filled is known only once its own ended row is read.
template <typename Entry>
constexpr bool awaits_own_row(const Entry& entry) noexcept {
  return sent_by_amount(entry) && !entry.settled_;
}

// The instrument of an intent kept for later, which is one of two where an amount can be sent.
using OrderOrAmount = std::variant<strategy::OrderIntent, strategy::AmountIntent>;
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

// The order intent kept, or null for an amount.
inline const strategy::OrderIntent* order_of(const strategy::OrderIntent& intent) {
  return &intent;
}
inline const strategy::OrderIntent* order_of(const OrderOrAmount& kept) {
  return std::get_if<strategy::OrderIntent>(&kept);
}

// What holdings must show of an order: what it is expected to fill, less a fee taken from it.
template <typename Entry>
const Decimal64& expected_in_holdings(const Entry& entry) {
  if constexpr (std::is_base_of_v<BaseFeeState<true>, Entry>) {
    if (entry.settled_by_ && entry.settled_by_->net_) {
      return *entry.settled_by_->net_;
    }
  }
  return entry.expected_;
}

// How a replay books its executions in a budgeted runner's run (`RunLedger`); defined after `Runner`.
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
    // Every outcome bucket belongs here; one left out would report as silence.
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
  using Context = runner::Context<BrokerTag, CapsType>;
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
   * @brief `true` when a strategy's `AmountIntent` can be sent as an amount (`BrokerCaps::has_amount_order`; `false`
   *   for a capability set without it).
   *
   * Only a serialized runner sends one to a broker; any other that reaches a broker refuses it
   * (`RejectReason::BINDING_REFUSED`), and one that reaches none places its estimated quantity.
   */
  static constexpr bool has_amount_order = caps_detail::takes_amounts<CapsType>::value;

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
    // Skipped, not forgotten, while the listing is newer than the holdings: the resting quantity
    // and the sellable figure would come from two moments, and a sell starting to rest between them
    // reads as a figure that did not move. The baseline stays the last paired reading.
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
    // This call is now the whole policy, so it also withdraws "any age".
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
      // The old run's last booking lets a new run waiting on it open.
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
      // The row first: it is recognized by the reference about to change, and left behind it would be
      // counted beside the rebuilt one.
      drop_reserved_row(*found);
      if (order_id) {
        // The primary part only: a broker's row is matched on it everywhere, and the listing that
        // carries the order supplies the rest of the reference.
        found->ref_.primary_ = *order_id;
        found->row_.ref_.primary_ = *order_id;
        // Named now, so a fresh start: a hand-cleared hold may have let it miss its history meanwhile.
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
   *   ended row, which says what it filled, and one whose reply was lost is held for an operator at once; a restored
   *   market buy on an instrument that takes an amount is treated the same. A holdings read older than the one an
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
        // Released with no booking: the run stays unsettled until `book_run_fill`, as its journal now reads.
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
      // The run opens before anything can account for a restored order, so a run's order is booked.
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
        return entry.operator_only_ || entry.residual_.coefficient() != 0 || entry.awaiting_booking_;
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
    // Against the portfolio as it stands: a listing just installed may carry, or no longer carry, an
    // order, and no pass has run since.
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
      // Buys off the book that holdings show in part: a fee taken from the coin may be all they lack.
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
      // An entry not yet named matches no row: a row whose number is missing would read as equal.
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
        // Holdings get a full timeout from here to show it (`confirm_reservations`).
        entry.unexplained_since_ = now;
      }
    }
    // Past the timeout and the history had no answer: noted, and judged by `confirm_reservations` against
    // the next holdings read, as a settled order is. Marking here, on the clock, marked a fill one
    // holdings read early on a loop polling slower than the timeout (the listing, and so this history,
    // is read before holdings in each iteration).
    for (auto& entry : unconfirmed_) {
      if (entry.consulted_ && !entry.settled_ && timed_out(entry, now)) {
        entry.history_missed_ = true;
      }
    }
    // Retires what the history just settled, and withholds what the holdings in hand already condemn.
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
    // Once per iteration, so the context shows what this iteration's holdings confirmed even when no
    // pass runs (`unconfirmed_orders`).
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
    // **A statement still queued is newer than anything retained.** Releasing retained work appends it to
    // the queue, behind what a caller driving the runner itself has queued, where it would be settled as
    // the latest word on its instrument. So what a queued target or order speaks about is forgotten first,
    // as `settle` would forget it (a `CancelIntent` names an order, not an instrument, and forgets nothing).
    for (const auto& queued : context_.queued()) {
      forget_retained(instruction_instrument(queued));
    }
    // Nor while the account is older than the age allows, so an intent the age withholds is not lost.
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
    // Kept because the broker could not be reached: not offered again until it has answered since.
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
    // Kept intents follow, in order, once the phase permits; each goes out only if the holding it was
    // decided against is unchanged (and, for a stop, no stop has come to rest meanwhile).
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
        // A weight is planned again as the position it states, against the holding at release, so
        // the book it was decided against does not bind it.
        const bool weight = intent != nullptr && strategy::size_kind_is_target(intent->size().kind());
        const bool same_book = weight || (gap && gap->coefficient() == 0);
        const bool stop_now_rests = intent != nullptr && intent->trigger() && stop_listed(intent->instrument());
        if (!same_book || stop_now_rests) {
          ++kept_intents_dropped_;
          continue;
        }
        // Under the intraday policy the intent is also kept, to go back as it was if the plan is withheld.
        if (intraday_live_) {
          released_intents.push_back(entry);
        }
        if constexpr (has_amount_order) {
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
    // Last in the pass, so a plan withheld for the account's age puts its intent back (`keep_withheld_intent`).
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
    // A pass only for what `on_start` asked for: a settlement with nothing to place still observes
    // and confirms, and moving that one step earlier would change a run whose `on_start` asks nothing.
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
  // A strategy reading the top takes no live bar until something said whether books come; compiled away otherwise.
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

  // The rest of `feed_bar`, once the context holds the bar.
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
    // A DAY order does not outlive its session, whatever its history row says afterwards: a broker may
    // leave an expired order's remainder on the row (KIS reads it from `rmn_qty`), so the row's filled
    // quantity is taken as final once the session has closed (`confirm_from_history`).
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

  // Caches a bar in its series, or with no bar history kept, refuses it unless later than its series' last.
  void record_bar(const strategy::BarEvent& event) {
    if constexpr (records_bar_history) {
      context_.record_bar(event);
    } else {
      using Access = context_detail::PortfolioAccess;
      Access::advance_bar_time(Access::bar_time_for(context_, event), event);
    }
  }

  // Drains the queue and turns it into a report.
  //
  // **Cancellations are collected before any order is placed**, across the whole queue, rather than
  // per instruction. That is the sequencing `Plan` documents as the caller's obligation, and here
  // is the caller: a replacement placed before its predecessor is withdrawn is briefly a double
  // position, while cancelling first leaves the instrument unrepresented for a moment instead.
  //
  // A guard refusal drops that instruction and nothing else. One instrument breaching a position
  // ceiling must not silence the rest of a cross-sectional rebalance.
  Report settle() {
    // Before anything is planned, because this pass has not yet added anything of its own: the
    // probe must not read this runner's intentions as the broker's report. The portfolio can still
    // carry a reservation an *earlier* pass persisted, which is why those rows are marked and why
    // the probe skips them rather than relying on when it is called.
    observe_sellable_convention();
    // After the probe, which must read the broker's report rather than this runner's rows, and before
    // anything is planned: whatever replaced `working_` since the last pass, each order this runner
    // sent is counted again at what nothing yet explains (`unconfirmed_orders`).
    confirm_reservations();

    Report report;
    cancel_closing_run_orders(report);
    // Nothing asked for: no plan, no check and no send, only the lines logged. An intraday batch still reads its clock.
    if (context_.queued().empty() && !batch_session_) {
      kept_this_pass_.clear();
      report.log_ = context_.log().take();
      return report;
    }
    // **One index of the portfolio's rows for a pass with many instructions**, so each target finds its own
    // rows instead of scanning all of them (`strategy::PortfolioRows`). It describes the portfolio as it is
    // now; `plan_for` uses it only while the context's portfolio has been neither replaced nor edited since
    // (an executor's cancellation can replace it), and scans otherwise. Built before the instructions are
    // taken, so a failed allocation leaves them queued; cleared on every way out of the pass.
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
    // A batch whose session has ended is discarded whole.
    if (batch_crossed()) {
      instructions.clear();
    }
    drop_superseded_deferred(instructions);
    std::vector<strategy::PlannedOrder> pending;
    // The instruction each pending order came from, aligned with `pending`, so a phase refusal can
    // keep the target that produced it (`retain_for_phase`). Points into `instructions`, which lives
    // for the whole pass.
    std::vector<const Queued*> origin;
    // Whether a later instruction of this pass speaks about `source`'s instrument (`source` is one of
    // `instructions`): the latest statement wins.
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

    // **One withdrawal per order per pass.** A strategy that clears what is resting and then states
    // a target asks twice for the same order: the explicit `CancelIntent` goes out, and then
    // `plan_for` reconciles the target against `context_.portfolio()` -- which does not carry the
    // cancellation just sent -- and plans a withdrawal for the same row. Two requests, and a broker
    // answering the second with "already cancelled" then reads as a rejected withdrawal in the
    // report.
    //
    // **Only the duplicate send is suppressed; the picture planning reads is untouched.** Removing
    // the row from that view is the tempting fix and it is unsafe: `SendOutcome::ACCEPTED` on a
    // withdrawal means the broker took the *request*, and `PENDING_CANCEL` counts as open in
    // `strategy::order_is_open`. Sizing a replacement against an emptied book would place a fresh
    // order of the full target while the original may still fill -- doubling a position to save a
    // request. Reconciliation keeps treating a possibly-working order as working, which is the
    // right answer until a listing says otherwise.
    //
    // Keyed on *attempted*, not on accepted: no outcome here means the order is gone, and a
    // withdrawal that was refused locally will be refused the same way a second time.
    std::vector<OrderRef<Tag>> attempted;
    const auto attempt_cancel = [this, &attempted, &report](const OrderRef<Tag>& ref) {
      // An unaddressed reference is exempt. Two of them compare equal, so deduping would collapse
      // two distinct unsendable withdrawals into one report entry and hide the second.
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
    // Serialized: the instruments a plan in this pass places on, so a second plan for one of them is
    // withheld before its withdrawals go out (`serial_hold`).
    std::vector<InstrumentId> claimed;
    // Intents withheld for the account, kept once planning is over.
    std::vector<KeptIntent> kept_after_pass;

    for (const auto& instruction : instructions) {
      if (batch_crossed()) {
        break;
      }
      // **A later target or order replaces a retained target**: the strategy has spoken again about this
      // instrument, and replaying what it said before would override it. A withheld target is retained
      // again below, as the latest. A `CancelIntent` names an order, not an instrument, and leaves it.
      forget_retained(instruction_instrument(instruction));
      if (const auto* cancel = std::get_if<strategy::CancelIntent<Tag>>(&instruction)) {
        attempt_cancel(cancel->ref_);
        continue;
      }

      const auto planned = plan_for(instruction);
      // **Checked before a single cancellation goes out, and on the plan rather than on its parts.**
      //
      // `plan_for` derives both halves from `context_.portfolio()`: which rows oppose the target, and
      // what remains to be placed. So a plan is only as good as the snapshot under it, and the
      // cancellations are sent below -- before the guard has seen the placements at all. Deciding the
      // halves separately is how a reprice becomes a bare withdrawal.
      //
      // Only a plan that would cancel something is stopped. One that only places is left to the guard
      // exactly as before, so a direct `OrderIntent` keeps reporting as a refusal rather than quietly
      // changing bucket.
      const bool would_cancel = !planned.cancel_.empty();
      if (const auto reason = plan_withhold_reason(would_cancel)) {
        // **A missing account stops the whole plan; a hold on placements stops only a plan that
        // would also withdraw something.**
        //
        // The difference is which of the two the *guard* can be relied on to catch. A held placement
        // is refused by `RiskGuard` a few lines below, with the hold named on its own report entry,
        // and that is the better result -- so a plan with nothing to cancel is left to it. What the
        // guard cannot catch is data: a snapshot nobody has read is not a hold, and the loop's hold
        // for it is not yet installed at every point an instruction can be settled. A source's
        // `read_order_list` runs before `PollingLoop` installs any hold and is handed a mutable
        // runner, so a target settled inside that call reaches here with the guard clear. Deciding
        // absence and staleness here, on the snapshot itself, is what makes the rule hold at every
        // send site rather than at most of them.
        // A missing-account reason is only ever returned when it should stop this plan, so it needs
        // no second test here. A hold on placements stops only a plan that would also withdraw
        // something: a placement-only plan is left to `RiskGuard` below, which refuses it with the
        // hold named on its own report entry, and that is the better result.
        const bool data_is_missing = *reason != WithheldPlanReason::PLACEMENT_HELD;
        if (data_is_missing || would_cancel) {
          // The whole plan, before any of its parts were counted separately. **Four reasons reach
          // here** and this counts them together: an account never read, one older than the stated
          // maximum, one read before the listing it would be reconciled with, and a hold refusing
          // placements for a plan that also wanted to withdraw something -- the last two on a perfectly
          // fresh portfolio. Counted at all because the loop's own gate
          // does not always describe it: with `allow_absent_portfolio` the gate can be open while this
          // fires.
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
      // **Serialized: decided on the plan, before any of its withdrawals go.** A plan whose placement will
      // be withheld must not withdraw first: a reprice would become a bare withdrawal, and a protective
      // order could be withdrawn with its replacement left waiting. A plan that only withdraws is not
      // held.
      // A target behind a resting stop places later: its plan withdraws the stop and waits
      // (`STOP_ORDER_RESTING`), so it is decided here too, or the stop could go with nothing to follow it.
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
      // **Serialized: a target that could only withdraw an order this runner still owes is kept**, and its
      // withdrawals go out all the same (`withdraws_owed`). Nothing is reported as withheld: nothing was.
      if (serialized() && planned.place_.empty() && !defers && withdraws_owed(instruction, planned.cancel_)) {
        retain_withheld(instruction, /*for_phase=*/false, context_.portfolio().as_of_, /*until_accounted=*/true);
      }
      for (const auto& ref : planned.cancel_) {
        attempt_cancel(ref);
      }
      defer_if_waiting_on_stop(instruction, planned);
      for (const auto& rejection : planned.rejected_) {
        // Reconciliation's own refusal: it could not build a valid instruction at all, which is a
        // different fact from a broker saying no. **Not a diagnosis**: the same bucket holds a
        // quantity that rounded away on the lot, which is a deliberate drop. The reason is on the
        // entry.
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
    // Placements below change the portfolio (`persist_reservation`), so the index ends with the planning.
    pass_rows_ = nullptr;

    strategy::GuardInputs inputs;
    // When the order actually goes out (`send_instant`): a target kept at a ledger mark, or one
    // released at a holdings read, is sent between bars, and a send recorded at the bar that decided it
    // would already look a window old to the next bar.
    inputs.now_ = send_instant();
    inputs.phase_ = context_.phase();

    // **Every order in this pass is checked against a view that already contains the orders this
    // pass has sent.** Without that, a limit is re-evaluated from the same starting point for every
    // order, and two orders that each fit can breach it together: with a hundred sellable and no
    // resting order, two sells of sixty both pass and twenty shares are sold that were not there.
    //
    // A copy per pass, mutated as orders are accepted, closes that within one `settle`.
    // `persist_reservation` closes the same hazard *across* passes: always for a runner that sends to
    // a broker listing working orders, and otherwise for the limits that read what is outstanding.
    // Nothing has to recognise its own order in a later listing: a working-order poll assigns
    // `working_` wholesale (a holdings poll keeps it), so the broker's own answer replaces the
    // reservation when it arrives. Between a placement and that poll, the context portfolio is
    // therefore the broker's last report **plus** what this runner has sent since -- which is what a
    // target and a limit have to size against, and why the rows are marked so that anything inferring
    // the broker's behaviour from the listing can tell them apart.
    //
    // **Copied only when it can differ from the context's.** Until this pass places an order or asks the
    // executor anything, the view is the context's portfolio as it stands, so orders are checked against the
    // portfolio itself. The copy is taken before the first call out to the executor that could change that:
    // a sellable inquiry (an executor may publish a new portfolio while answering), or a send with more
    // orders to check after it, taken before the send so it is followed by no more allocation than a
    // reservation. Each placed order is reserved in it. A pass with one order to place and no inquiry, or
    // none -- most passes -- copies nothing.
    std::optional<strategy::Portfolio<Tag>> reserved_view;
    const auto view = [&]() -> const strategy::Portfolio<Tag>& {
      return reserved_view ? *reserved_view : context_.portfolio();
    };
    const auto reserve_for_later =
      [&](
        std::size_t at, const strategy::PlannedOrder& order, const std::optional<OrderRef<Tag>>& ref,
        const auto&... amount
      ) {
        if (!reserved_view || at + 1 == pending.size()) {
          return;
        }
        reserve(
          *reserved_view, order, inputs.reference_price_, inputs.order_currency_, ref,
          guard_.limits().enforce_buying_power_, amount...
        );
      };
    // Reserves and tracks a buy sent by amount with the amount; whether `pending[at]` is one.
    const auto placed_by_amount = [&](std::size_t at, bool indeterminate, const std::optional<Decimal64>& baseline) {
      if constexpr (has_amount_order) {
        if (const auto* amount = std::get_if<strategy::AmountIntent>(origin[at])) {
          const auto ref = indeterminate ? std::nullopt : last_ref();
          reserve_for_later(at, pending[at], ref, *amount);
          persist_reservation(pending[at], inputs.reference_price_, inputs.order_currency_, ref, *amount);
          track_unconfirmed(pending[at], ref, indeterminate, baseline, *amount);
          return true;
        }
      }
      return false;
    };
    // Resolved once for the pass. The currencies and marks do not move as orders are accepted --
    // only quantities do, and the guard reads those from the view -- and resolving per order would
    // repeat a map lookup per instrument for every instrument. Built only when the ceiling is on, so
    // a caller who has not asked for it pays nothing.
    if (!pending.empty() && guard_.limits().max_gross_exposure_) {
      inputs.exposure_basis_ = exposure_basis_for(view(), pending);
    }
    if (run_ && !pending.empty()) {
      run_pass_inputs(view(), inputs);
    }
    for (std::size_t at = 0; at < pending.size(); ++at) {
      auto& order = pending[at];
      const auto& source_instruction = *origin[at];
      // Checked before the guards, because an unresolved instrument is a safety hold rather than a
      // limit breach: reporting a notional ceiling for an order that was never going to be sent
      // would point an operator at the wrong problem.
      // Checked before the ledger and before the guards, and checked *per order* rather than once
      // at the top. A journal that failed on the first order of a batch will fail on the second, so
      // a batch that carried on would produce one unexplained refusal per instrument. This is also
      // what makes the condition hold for a direct `feed()`, which never reaches `PollingLoop`'s
      // gate at all.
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
        // The indeterminacy ledger, not a guard: this instrument has an outcome nobody knows, so
        // nothing further goes out for it until a listing settles the question. Counted apart from
        // every other origin because the operator's response is to reconcile rather than to relax a
        // limit or fix a price.
        ++orders_reconcile_withheld_;
        std::string detail(ledger_.detail(order.instrument_));
        // **Serialized: the target is kept**, as at the gate below, and planned again at a later holdings
        // read: withheld again while the instrument is marked, sent once a listing has settled it. Not when
        // a later instruction of this pass spoke about the instrument: every instruction is planned before
        // any order is sent, so keeping this one here would undo the later one.
        if (
          serialized() && !restated_later(source_instruction) &&
          retain_withheld(source_instruction, /*for_phase=*/false, context_.portfolio().as_of_)
        ) {
          detail += "; retained for a later holdings read";
        }
        report.withheld_.push_back(WithheldOrder{WithheldReason::RECONCILE_REQUIRED, order, std::move(detail)});
        continue;
      }

      // **Serialized, again at the send**: an order placed earlier in this pass on the same instrument is
      // an order not yet accounted for. The baseline is taken here, once, and the same value goes to the
      // journal and to the order's record (`track_unconfirmed`).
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
      // The currency the order is priced in, which only the reference data knows. A buying-power
      // limit is per currency, and an unresolved instrument leaves it absent rather than defaulting
      // to one: guessing here would spend one currency's budget on another's order.
      const auto* reference = context_.find_instrument(order.instrument_);
      inputs.order_currency_ = reference ? std::optional<Currency>(reference->currency_) : std::nullopt;
      if (run_) {
        // Per order, every order: a figure left from the previous one would bound this one's sell.
        inputs.run_holding_ =
          order.side_ == OrderSide::SELL ? run_holding_for(view(), order.instrument_) : std::nullopt;
      }
      // `evaluate` rather than `check`, for one fact `check` drops: whether the phase limit admitted
      // this order only because it closes a position. Nothing downstream can recover that -- the
      // order, the portfolio and the report all look the same either way -- and it is the one thing
      // an operator needs to see, because it is this library sending into a session the operator's
      // own limits said not to trade in.
      auto decision = with_amount(source_instruction, [&](const auto&... amount) {
        return guard_.evaluate(order, view(), inputs, amount...);
      });
      if (decision.rejection_) {
        // **Counted here and not at the send site, because there is no send.** A buy left above a
        // withheld ceiling is the larger notional, so every limit that multiplies quantity by price
        // sees a bigger number than the clamped order would have shown it. (A sell left below a
        // withheld floor is the smaller notional; these limits are not what stops that one.)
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

      // The copy later orders are checked against, taken before this one is sent (see above).
      if (!reserved_view && at + 1 < pending.size()) {
        reserved_view = context_.portfolio();
        reserved_view->working_.reserve(reserved_view->working_.size() + pending.size() - at);
      }

      // **The route it is sent with, written into the order before anything records it.** A
      // strategy names no venue, and a binding may send one anyway (`SessionExecutor::default_route`).
      // Resolved here rather than only at the wire so the journal line, the row `reserve` keeps --
      // which `cancel_all` and every other instruction built from it restate -- and the report all
      // name the venue the broker was asked for, not the blank the strategy left.
      order.venue_ = requested_route(order.venue_);
      if (batch_crossed()) {
        break;
      }
      const auto outcome = with_amount(source_instruction, [&](const auto&... amount) {
        return place_order(order, baseline, amount...);
      });
      // **Counted where the outcome is known, not where the exception was granted.** An admitted
      // order can still be refused by the sellable check, a buying-power limit or either ceiling and
      // never leave the process, so counting at the guard would report a proxy for the harm rather
      // than the harm. `REJECTED` counts: the request went out and the broker answered it, which is
      // exactly the nightly-rejection case this exception was chosen knowing about, and a witness
      // that stayed at zero through every one of them would be silent in the case it exists for.
      // `REFUSED_LOCALLY` and `UNAVAILABLE` do not: nothing was sent. This is the same division
      // `note_sent` already makes, for the same reason.
      if (decision.admitted_outside_phase_ && send_outcome_reached_broker(outcome)) {
        ++sends_outside_permitted_phase_;
      }
      // **Split on whether a broker was asked, which is the division `send_outcome_reached_broker`
      // already makes.** `REJECTED` means the exchange saw this price and refused it.
      // `REFUSED_LOCALLY` means the binding did -- and that is a price-dependent refusal too: a
      // limit price no adapter will send is a limit price the withheld band might have moved into
      // range. The concrete case is a sell at zero that `Price::checked` admits
      // because zero sits on a stated grid. Counting only the first left that invisible.
      // `INDETERMINATE` is excluded because it is not a refusal at all -- the request may well be
      // resting -- and `UNAVAILABLE` because it is local machinery being unavailable, which no price
      // affects.
      if (order.price_would_have_been_clamped_) {
        if (outcome == SendOutcome::REJECTED) {
          ++unclamped_orders_rejected_;
        } else if (outcome == SendOutcome::REFUSED_LOCALLY) {
          ++unclamped_orders_refused_;
        }
      }
      // After every send, not only after a refusal. A terminal journal write that fails leaves the
      // broker's own outcome intact -- the send happened, and saying otherwise would be a lie -- but
      // it still means the journal is broken, and the runner must stop.
      note_executor_failure(send_outcome_is_local_failure(outcome));
      switch (outcome) {
        case SendOutcome::ACCEPTED:
          // Counted against the rate limit only once the instruction actually went, so an order a
          // guard refused or the ledger withheld does not spend budget.
          guard_.note_sent(inputs.now_);
          ++placements_at_broker_;
          // And it is working now, as far as anything later in this pass is concerned, and its
          // money is spent. An `INDETERMINATE` send is counted the same way below, with no reference.
          spend_run_cash(order, inputs);
          if (!placed_by_amount(at, /*indeterminate=*/false, baseline)) {
            reserve_for_later(at, order, last_ref());
            persist_reservation(order, inputs.reference_price_, inputs.order_currency_, last_ref());
            track_unconfirmed(order, last_ref(), /*indeterminate=*/false, baseline);
          }
          if (lists_sends_) {
            report.would_place_.push_back(std::move(order));
          }
          break;
        case SendOutcome::REJECTED:
          // A refusal is an answer: the order does not exist, so nothing needs reconciling. It
          // still consumed a request, which is what the broker will have counted.
          guard_.note_sent(inputs.now_);
          ++orders_broker_refused_;
          // An exit the phase limit let out of session, refused by a broker not taking orders then:
          // the target waits for the session instead of for its next bar, which may be a day away.
          // Not one refused for an opposite order on the instrument: the session opening says nothing
          // about that order, and the carried send could revive a superseded target or spend a request.
          if (decision.admitted_outside_phase_) {
            if (keep_for_phase_ && !last_error_is(broker_refused_for_opposing_order)) {
              retain_for_phase(source_instruction, /*broker_answered=*/true);
            }
          } else if (last_error_is(broker_rate_limited)) {
            // **Turned away for the broker's rate limit, which is about the moment.** Kept as an
            // unreachable send is, and offered again after a newer holdings read: dropped, a daily
            // strategy's opening order or protective stop refused once at a busy open waited a day
            // (in a simulated run, one `EGW00201` at 09:00 moved a buy to the next session and left a position
            // without its stop all day). The broker processed nothing, so a retry cannot double it.
            retain_for_phase(source_instruction, /*broker_answered=*/true, context_.portfolio().as_of_);
          }
          note_broker_refusal(order);
          report.rejected_.push_back(
            strategy::Rejection{strategy::RejectReason::BROKER_REFUSED, order.instrument_, order.tag_}
          );
          break;
        case SendOutcome::INDETERMINATE:
          guard_.note_sent(inputs.now_);
          // Counted like an acceptance for the purpose below: the order may exist, and a listing
          // read before this moment cannot show it either way.
          ++placements_at_broker_;
          ledger_.mark(order.instrument_, "an order request has an unknown outcome");
          ++orders_indeterminate_;
          note_run_unknown(order, inputs);
          // **Counted as if accepted, until the sweep says what became of it.** The ledger
          // withholds the instrument meanwhile; but once a sweep finds the order in the broker's
          // listing it clears the ledger, and a market order that filled is then in no listing while
          // holdings may not show it yet, so a target sent it again (twice the target, in one
          // process). Reserved and tracked here with the holding at send as the baseline, and handed
          // its reference by `resolve_indeterminate_placement`. **No reference** is passed on purpose:
          // `last_ref()` still names the previous accepted order, and a row carrying it could be
          // withdrawn in that order's place.
          // A serialized runner records it whatever its executor reports: it owns the instrument until
          // accounted for.
          if constexpr (keeps_sent_orders_until_listed) {
            if (serialized() || runner_detail::reports_last_ref<Executor>::value) {
              if (!placed_by_amount(at, /*indeterminate=*/true, baseline)) {
                reserve_for_later(at, order, std::nullopt);
                persist_reservation(order, inputs.reference_price_, inputs.order_currency_, std::nullopt);
                track_unconfirmed(order, std::nullopt, /*indeterminate=*/true, baseline);
              }
            }
          }
          report.indeterminate_.push_back(std::move(order));
          break;
        case SendOutcome::REFUSED_LOCALLY:
          // **No `note_sent`**: the binding refused it, so no request went out and the broker
          // counted nothing. Spending rate-limit budget here would refuse a later order that would
          // have been allowed, for a request nobody made. Reported as a rejection because that is
          // what it is from the order's point of view -- it does not exist, and nothing needs
          // reconciling -- and the runner keeps trading, because the next instruction may be
          // perfectly sendable. The reason is carried on the entry itself rather than left to
          // `last_error()`: a later accepted order in the same pass clears that, so a report can
          // outlive the only record of which refusal this was.
          ++orders_binding_refused_;
          if (decision.admitted_outside_phase_) {
            if (keep_for_phase_) {
              retain_for_phase(source_instruction);
            }
          } else if (last_error_is(broker_unreachable)) {
            // **The broker could not be reached, so the decision is kept rather than lost.** Dropped,
            // a daily strategy's target or protective stop released at the open into a dropped
            // connection waited for its next bar, a day away (in a simulated run, a 30-minute outage at 09:00 moved a
            // buy to the next session and left a position without its stop all day). Kept as a phase
            // refusal is -- discarded by a stop, an operator's halt or a local failure, replaced by a
            // later statement, an intent checked against the book -- and offered again only after a
            // holdings read newer than this one, which is the evidence the broker answers again: a
            // retry every tick into a dead connection would wait out a connect timeout per instrument
            // per iteration, and hold up a stop behind it.
            retain_for_phase(source_instruction, /*broker_answered=*/false, context_.portfolio().as_of_);
          }
          report.rejected_.push_back(
            strategy::Rejection{strategy::RejectReason::BINDING_REFUSED, order.instrument_, order.tag_}
          );
          break;
        case SendOutcome::UNAVAILABLE:
          // No `note_sent`: nothing went out, so the broker counted nothing and no rate-limit
          // budget was spent. The ledger is not marked either -- an instruction that was never
          // attempted leaves no doubt about the position, and withholding the instrument would be
          // withholding it for the wrong reason.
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

    // The pass's instructions die with it; so do the pointers kept to deduplicate them.
    kept_this_pass_.clear();
    report.log_ = context_.log().take();
    return report;
  }

  // Sends one cancellation, and marks the instrument when its outcome is unknown.
  //
  // A cancellation that fails in transit leaves the same question an order does -- the order may
  // now be withdrawn or may still be resting -- so it obliges the same reconciliation. A
  // cancellation is not gated by the ledger, because withdrawing an order is the one action that
  // cannot make an unresolved position worse.
  // Asks the broker what may be sold, but only when nothing else can answer.
  //
  // Four conditions, and every one of them is there to avoid a request:
  //
  // - the executor can ask at all -- a dry run and a replay cannot, and compile to nothing here;
  // - the caller enforces the limit, so nobody pays for a figure no check reads;
  // - the order is a sell, since the figure says nothing about buying;
  // - and the snapshot has not already answered, which at a `HOLDINGS` broker it always has.
  //
  // The answer is written to the context's portfolio as well as to this pass's copy, so a later
  // pass in the same holdings cycle reuses it rather than asking again. The next holdings poll
  // replaces the positions wholesale and the figure goes with them, which is the right lifetime: it
  // is exactly as fresh as the position it describes.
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
        // Left absent, so the guard refuses for the reason it already has. Reporting a failure to
        // establish the figure as a sellable quantity of zero would be a different claim.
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

  // Sends one order, stating the baseline to the journal in serialized mode; a buy by amount as its estimated
  // quantity where nothing reaches a broker (`plan_for` refuses it elsewhere).
  template <typename... Amount>
  SendOutcome place_order(
    const strategy::PlannedOrder& order, [[maybe_unused]] const std::optional<Decimal64>& baseline,
    [[maybe_unused]] const Amount&... amount
  ) {
    if constexpr (can_serialize && (sizeof...(Amount) == 0 || runner_detail::places_amounts<Executor>::value)) {
      if (serialized()) {
        return executor_.place(order, baseline, amount...);
      }
    }
    return executor_.place(order);
  }

  // Calls `call` with the amount `instruction` spends, or with nothing for any other instruction.
  template <typename Call>
  static auto with_amount([[maybe_unused]] const Queued& instruction, Call&& call) {
    if constexpr (has_amount_order) {
      if (const auto* amount = std::get_if<strategy::AmountIntent>(&instruction)) {
        return call(*amount);
      }
    }
    return call();
  }

  // Returns the venue the executor sends an order asking for `asked` to; `asked` where it does not route.
  Venue requested_route(Venue asked) const {
    if constexpr (runner_detail::resolves_route<Executor>::value) {
      return executor_.requested_route(asked);
    } else {
      return asked;
    }
  }

  // Returns the reference the broker issued for the order just accepted, where there is one.
  //
  // Nothing where the executor has no broker to have been answered by, which is every dry run and
  // every replay.
  std::optional<OrderRef<Tag>> last_ref() const {
    if constexpr (runner_detail::reports_last_ref<Executor>::value) {
      return executor_.last_ref();
    } else {
      return std::nullopt;
    }
  }

  // What a run's order filled, taken from a dated history row of its own (serialized mode, a run budget).
  struct RunBooking {
    // Equals `expected_` when taken, and checked again when the order is accounted for.
    Decimal64 filled_;
    // The row's `filled_amount_`, else its average price times `filled_`, in the run's currency.
    Money amount_;
    // As the row states them, if it does.
    std::optional<Money> commission_;
    std::optional<Money> tax_;
  };

  // A run order's booking as its `CONFIRMED` line writes it, and the note when its fees are above the estimate.
  struct RunBooked {
    std::shared_ptr<const RunRecord> record_;
    std::string note_;
  };

  // `has_base_fee` where the runner can account for one order at a time, the only one that settles such a fee.
  static constexpr bool settles_base_fee =
    has_base_fee && keeps_sent_orders_until_listed && runner_detail::serializes<Executor>::value;

  // The same for a buy sent by amount.
  static constexpr bool settles_amounts =
    has_amount_order && keeps_sent_orders_until_listed && runner_detail::serializes<Executor>::value;

  // An order the broker accepted, or one whose request failed in transit, that holdings have not yet
  // shown in full; see `unconfirmed_orders`.
  struct Unconfirmed : runner_detail::AmountState<settles_amounts, runner_detail::BaseFeeState<settles_base_fee>> {
    // Empty while the order's outcome is unknown; see `resolve_indeterminate_placement`.
    OrderRef<Tag> ref_;
    InstrumentId instrument_;
    OrderSide side_{OrderSide::BUY};
    // What it fills: the order's quantity, or less once its history says so (see `expected_in_holdings`).
    Decimal64 expected_;
    // The instrument's net holding when it was sent.
    Decimal64 baseline_;
    // The reserved row as `reserve` wrote it; rebuilt with the residual quantity.
    WorkingOrder<Tag> row_;
    std::chrono::system_clock::time_point sent_at_{};
    // Whether any listing has carried it, and whether the latest one does.
    bool listed_{false};
    bool listed_now_{false};
    // Whether this runner's withdrawal of it was accepted.
    bool withdrawn_{false};
    // Whether a terminal history row has capped `expected_`.
    bool settled_{false};
    // Whether it is a DAY order and the session it was sent in has closed since.
    bool session_ended_{false};
    // Whether the current `confirm_from_history` looked for it.
    bool consulted_{false};
    // Whether the history, read past the timeout, had no terminal row for it.
    bool history_missed_{false};
    // The quantity nothing explains, as of the last rebuild, and since when some has been.
    Decimal64 residual_;
    std::optional<std::chrono::system_clock::time_point> unexplained_since_;
    // Serialized mode (`serialized`). The order's journal line, whose id names it to a sweep and to the
    // line that accounts for it.
    std::optional<JournalEntry> journal_;
    // Whether `ref_` came from the broker's own acceptance, so a cancellation can be built from it; a
    // restored order or one a sweep named carries the order id alone.
    bool broker_ref_{false};
    // Restored from the journal at startup: its history is read once even though no listing carried it.
    bool restored_{false};
    // Only an operator may account for it (`release_obligations`).
    bool operator_only_{false};
    // Whether its timeout was counted, which happens once (and, for one not yet named, marked the ledger).
    bool noticed_{false};
    // Whether its name is the broker's own: given at acceptance, or confirmed by a dated history row of
    // its send. A name a sweep gave from a listing may belong to another day's order.
    bool identified_{false};
    // The holdings read it was decided against; an older one says nothing about it.
    std::chrono::system_clock::time_point baseline_at_{};
    // Why it is held for an operator, while that hold's `HELD` line is not yet written.
    std::string unwritten_hold_;
    // A run budget's order (serialized mode): its fill is booked in the run's ledger when it is accounted for.
    bool run_order_{false};
    // Holdings show what it filled but no history row has booked it yet, so it is not yet accounted for.
    bool awaiting_booking_{false};
    // What it filled and for how much, from its own history row; cleared whenever `expected_` changes.
    std::optional<RunBooking> booking_;
  };

  // ---------------------------------------------------------------------------------------------------
  // Serialized mode (`serialized`): one order per instrument until holdings or its own history account
  // for it. In file order: tracking (`track_serialized`), confirmation (`confirm_serialized`), the gate
  // (`serial_hold`), evidence (`examine_evidence`), the journal writes (`discharge`, `persist_hold`) and
  // restore (`restore_from`). Confirmation and the gate use these only when `serialized()`;
  // `release_obligations` uses some whenever `can_serialize`.
  // ---------------------------------------------------------------------------------------------------

  // `track_unconfirmed` for a serialized runner: every order, named or not, with the baseline the send
  // stated and the journal line it wrote. The gate guaranteed the holdings.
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
    // A serialized runner's run is open only from its journal, and its executor stamped this order's lines.
    entry.run_order_ = run_.has_value();
    if (entry.sent_at_ != std::chrono::system_clock::time_point{}) {
      entry.unexplained_since_ = entry.sent_at_;
    }
    unconfirmed_.push_back(std::move(entry));
  }

  // Whether a reserved row carries the reference the broker gave when it accepted the order.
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

  // The serialized half of `confirm_reservations`: one order per instrument, so no group arithmetic.
  //
  // Each order is accounted for, with a `CONFIRMED` line written first, when it is named, no listing
  // shows it open, and either its history capped what it filled at zero, or a holdings read shows
  // exactly its baseline plus what it filled. Holdings past that hold it for an operator. Anything else
  // rebuilds its reserved row from what nothing explains yet; a timeout is counted once and releases
  // nothing (only an order not yet named marks the ledger).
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
      // An actual read, and not one older than the read the order was decided against.
      const bool read = portfolio.as_of_ != epoch && !(portfolio.as_of_ < entry.baseline_at_);
      // What a listing still shows of it: that part cannot have reached holdings.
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
      // A listing of its own reporting more filled than it was for, or than its history said it ended with,
      // contradicts what is known: held for an operator before the listing can move on and the contradiction
      // be forgotten. (Holding is the safe direction, so an undated row may prove it.)
      if (
        listed_filled && !entry.operator_only_ &&
        ((!runner_detail::sent_by_amount(entry) && decimal_less(entry.row_.order_.quantity_, *listed_filled)) ||
          (entry.settled_ && decimal_less(entry.expected_, *listed_filled)))
      ) {
        hold_for_operator(
          entry,
          "an order this runner sent" + named(entry) + " is listed with " + listed_filled->str() +
            " filled, more than " +
            (entry.settled_ ? "its history said it ended with (" + entry.expected_.str() + ")" : "it was for")
        );
      }
      // The holding, and its movement in the order's direction since the baseline, from an actual read.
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
        // A run's order is accounted for only with what it cost, prepared here once: until a history row
        // books it, it stays owed.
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

      // What nothing explains yet: what it expects, less what holdings show of it, less what is listed.
      Decimal64 covered = zero;
      const auto fillable = decimal_subtract(runner_detail::expected_in_holdings(entry), listed).value_or(zero);
      if (!entry.operator_only_ && moved && decimal_less(zero, *moved) && decimal_less(zero, fillable)) {
        covered = decimal_less(*moved, fillable) ? *moved : fillable;
      }
      auto residual = decimal_subtract(fillable, covered).value_or(runner_detail::expected_in_holdings(entry));
      const bool explained = !decimal_less(zero, residual);
      // Waiting for its booking or its own row, it is not explained: its clock runs and its timeout is counted below.
      if (explained && !entry.awaiting_booking_ && !runner_detail::awaits_own_row(entry)) {
        mark_explained(entry);
        ++at;
        continue;
      }
      entry.residual_ = explained ? zero : residual;
      // Not from the epoch: a restored order's clock starts with the first real instant.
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
        // A notice, not a release: the order still holds its instrument, and later evidence can still
        // account for it. A named one marks no ledger: the gate already withholds the instrument while it
        // is owed, and a mark would outlive the holdings that account for it. An unnamed one is accounted
        // for only by an operator.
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
      // Not shown while the ledger holds an order not yet named; see the overlapping branch.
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

  // The instant after which a holdings read may size the next order on an instrument (serialized
  // mode): the read that accounted for its last order (that read itself qualifies), or the instant an
  // operator released it or a previous process confirmed it (only a later read qualifies).
  struct Boundary {
    InstrumentId instrument_;
    std::chrono::system_clock::time_point at_{};
    bool strict_{false};
  };

  // Records `instrument`'s boundary, replacing an earlier one.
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

  // Why the holdings in hand cannot be the baseline of an order on `instrument`, or nothing.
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

  // Why a serialized runner may not place on `instrument` now, or nothing; `claimed` lists the
  // instruments an earlier plan in this pass places on.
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

  // Whether a history row's status ends the original order, so its filled quantity is final.
  // `CANCEL_REJECTED` and `REPLACE_REJECTED` say a request about it failed, not that it ended.
  static bool ends_the_order(OrderStatus status) noexcept {
    switch (status) {
      case OrderStatus::FILLED:
      case OrderStatus::CANCELED:
      case OrderStatus::REJECTED:
        return true;
      // Not an end of this order: a replacement or a refused change leaves it, or its successor, to settle.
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

  // The rows that are `entry`'s own order: its number, instrument and side, dated within the tolerance of
  // its send. An undated row is nobody's in particular.
  bool own_row(const OrderSnapshot& row, const Unconfirmed& entry) const {
    return row.order_id_ == entry.ref_.primary_ && row.instrument_ == entry.instrument_ && row.side_ == entry.side_ &&
      row.ordered_at_ && !(*row.ordered_at_ < entry.sent_at_ - order_time_tolerance_) &&
      !(entry.sent_at_ + order_time_tolerance_ < *row.ordered_at_);
  }

  // The history row that settles a serialized order: every row with its number, instrument and side (and,
  // where dated, inside its window) is dated, ended it, and filled the same, no more than it was for.
  // Otherwise none: an undated row may be another day's order, and `CANCEL_REJECTED` beside `CANCELED`
  // means the pages disagree about whether it ended.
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
        (!runner_detail::sent_by_amount(entry) &&
          decimal_less(entry.row_.order_.quantity_, row.execution_.filled_quantity_)) ||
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

  // What a serialized order owes: held for an operator, unknown, or named and waiting.
  static ObligationState state_of(const Unconfirmed& entry) noexcept {
    return entry.operator_only_ ?
      ObligationState::OPERATOR :
      entry.ref_.primary_.empty() ?
      ObligationState::UNNAMED :
      ObligationState::NAMED;
  }

  // Takes in everything history rows say about each named order, before anything can account for it,
  // whether or not this read was scheduled for it:
  // - a row of its own confirms a name a sweep gave it;
  // - a row of its own reporting more filled than it was for, or, once its final quantity is known, a
  //   different final quantity or more filled than it, holds it for an operator;
  // - rows that all say it ended (`ended_row_for`) cap what holdings must show, unless a listing still
  //   shows it open.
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
        if (!runner_detail::sent_by_amount(entry) && decimal_less(entry.row_.order_.quantity_, filled)) {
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
          // Holdings get a full timeout from here to show it (`confirm_serialized`).
          entry.unexplained_since_ = now;
        }
      }
      // On every read, settled or not, after the cap: the booking is for the quantity it finally filled.
      if (run_ && entry.run_order_) {
        take_run_booking(evidence, entry);
      }
    }
  }

  // `confirm_from_history` for a serialized runner: what the rows say is taken in before anything can
  // account for an order (`examine_evidence`); then, as for an overlapping runner, an order consulted past
  // the timeout with no answer is noted for the next holdings read.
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

  // `awaits_evidence` for a serialized runner.
  bool awaits_evidence_serialized(const Unconfirmed& entry, std::chrono::system_clock::time_point now) const {
    if (run_writes_closed()) {
      return false;
    }
    // An unnamed order waits for a sweep or an operator, and a held one for the operator: no history row
    // can be matched to the first or account for the second.
    if (entry.operator_only_ || entry.ref_.primary_.empty()) {
      return false;
    }
    // A name a sweep gave needs a row of the order's own day, however much of it holdings already show.
    if (!entry.identified_) {
      return true;
    }
    if constexpr (settles_amounts) {
      if (runner_detail::awaits_own_row(entry)) {
        return !entry.listed_now_ && !entry.history_missed_;
      }
    }
    // Its booking comes only from its own history row, until the history has had no answer past the timeout.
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

  // The line that accounts for, or holds, an order (serialized mode).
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

  // Writes one of this runner's own lines (a closing line, a hold, a release, a run's record): refused while the
  // run's writes are closed, except a run's opening lines before the run is open, never after a failed write. A
  // failure halts and stops a budgeted run's writes.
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

  // The end of `discharge` with `has_base_fee`: hands a journal that takes it what the history row said too. A
  // template, so no other runner has the function.
  template <typename Entry>
  bool discharge_settled(JournalEntry& line, const Entry& entry, const std::optional<RunBooked>& booked) {
    // As `run_record`, which hands the line alone.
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

  // Writes the line accounting for `entry`, with a run order's booking as confirmation prepared it; on failure
  // the runner stops sending and `entry` stays.
  bool discharge(
    [[maybe_unused]] const Unconfirmed& entry, [[maybe_unused]] std::optional<Decimal64> holding,
    [[maybe_unused]] std::string detail, [[maybe_unused]] const std::optional<RunBooked>& booked = std::nullopt
  ) {
    if constexpr (can_serialize) {
      // A run's order is never accounted for without its booking, which rides on this line: one append.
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

  // Holds `entry` for an operator. In memory at once, whatever the journal does: a contradiction is never
  // forgotten. Durably as soon as the `HELD` line is written; until then the runner stops sending, and every
  // refresh writes it again (`persist_hold`).
  void hold_for_operator(Unconfirmed& entry, const std::string& detail) {
    entry.operator_only_ = true;
    entry.unwritten_hold_ = detail;
    ledger_.mark(entry.instrument_, detail + "; an operator must account for it (release_obligations)");
    persist_hold(entry);
  }

  // Writes the `HELD` line of a hold not yet in the journal; on failure the runner stops sending.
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

  // The unnamed order a serialized sweep answered: the one whose journal line is `journal_id`, or none. A
  // guess could name another order, and a late answer to one already accounted for finds nothing. Never one sent by
  // amount: a sweep matches the quantity, which is an estimate.
  typename std::vector<Unconfirmed>::iterator unnamed_by_journal_id(const std::string& journal_id) {
    return std::find_if(unconfirmed_.begin(), unconfirmed_.end(), [&](const Unconfirmed& entry) {
      return !journal_id.empty() && entry.journal_ && entry.journal_->id_ == journal_id &&
        entry.ref_.primary_.empty() && !runner_detail::sent_by_amount(entry);
    });
  }

  // Restores what a journal left unaccounted for; see `restore_obligations`.
  void restore_from(const JournalReplay& replay) {
    const auto same = [](const std::optional<Decimal64>& a, const std::optional<Decimal64>& b) {
      return a.has_value() == b.has_value() && (!a || (!decimal_less(*a, *b) && !decimal_less(*b, *a)));
    };
    // Every line repeats the instruction, and the run it belongs to; a `CONFIRMED` or `HELD` line carries
    // another holding.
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
      // Whether the name came with the broker's acceptance rather than from a sweep.
      bool accepted_{false};
      bool done_{false};
      bool operator_only_{false};
      std::string why_;
    };
    std::vector<Fold> folds;
    // Each id's fold, so a long journal is read in one pass.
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
            // The broker's reply named it (`ACCEPTED`), not a sweep (`RESOLVED`).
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
    // Why each restored order is held for an operator, aligned with `restored`.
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
      // On the shared clock (`serialized`): a holdings read older than the order's own line says nothing.
      entry.baseline_at_ = fold.sent_at_;
      entry.identified_ = fold.accepted_;
      entry.residual_ = fold.line_.quantity_;
      entry.restored_ = true;
      entry.operator_only_ = fold.operator_only_ || !fold.line_.baseline_;
      if (!fold.line_.baseline_ && fold.why_.empty()) {
        fold.why_ = "its journal line records no baseline (an overlapping or older runner wrote it)";
      }
      if constexpr (settles_amounts) {
        // The journal does not say whether a market buy was sent by amount, so each is taken as one; a sweep
        // that named it matched an estimate.
        entry.by_amount_ = entry.side_ == OrderSide::BUY && fold.line_.type_ == OrderType::MARKET &&
          caps_detail::takes_amount<CapsType>(entry.instrument_);
        if (entry.by_amount_ && !fold.accepted_) {
          entry.ref_.primary_.clear();
          if (!entry.operator_only_) {
            entry.operator_only_ = true;
            fold.why_ = "a market buy with an unknown outcome, which may have been sent by amount";
          }
        }
      }
      // The reserved row, rebuilt from the journal's record of the order.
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
  // Remembers an order the broker just accepted, so a listing that lacks it cannot retire its
  // reservation; see `unconfirmed_orders`. Called right after `persist_reservation` wrote its row.
  //
  // `indeterminate`: an order whose request failed in transit, tracked with no reference until a sweep
  // names it (`resolve_indeterminate_placement`); one sent by amount is held for an operator at once, since a
  // sweep matches the quantity.
  template <typename... Amount>
  void track_unconfirmed(
    [[maybe_unused]] const strategy::PlannedOrder& order, [[maybe_unused]] const std::optional<OrderRef<Tag>>& ref,
    [[maybe_unused]] bool indeterminate = false,
    [[maybe_unused]] const std::optional<Decimal64>& baseline = std::nullopt, const Amount&...
  ) {
    if constexpr (keeps_sent_orders_until_listed) {
      if constexpr (can_serialize) {
        if (serialized() && baseline && !context_.portfolio().working_.empty()) {
          track_serialized(order, ref, indeterminate, *baseline);
          if constexpr (sizeof...(Amount) > 0) {
            auto& entry = unconfirmed_.back();
            entry.by_amount_ = true;
            if (indeterminate) {
              hold_for_operator(entry, "an order sent by amount has an unknown outcome");
            }
          }
          return;
        }
      }
      track_overlapping(order, ref, indeterminate);
    }
  }

  // `track_unconfirmed` without serialization.
  //
  // Only an order with a broker reference and a portfolio that has been read: without a reference no
  // listing or history row can be matched to it, and without a read portfolio there is no baseline. Those
  // keep the old behaviour, where the next listing retires the row. An order of unknown outcome shows no
  // row while the indeterminacy ledger withholds its instrument (nothing can be placed there anyway, and a
  // resting order's own listed row would be counted twice) and does not time out; only holdings can cover it.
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

  // Records that the broker accepted this runner's withdrawal of `ref`, if it is a sent order still counted.
  void note_withdrawal_accepted(const OrderRef<Tag>& ref) {
    for (auto& entry : unconfirmed_) {
      // The primary part alone, as everywhere a broker's own row is matched to the order.
      if (!entry.ref_.primary_.empty() && entry.ref_.primary_ == ref.primary_) {
        entry.withdrawn_ = true;
      }
    }
  }

  // Whether some of `entry`'s quantity has been unexplained for longer than the confirmation timeout.
  bool timed_out(const Unconfirmed& entry, std::chrono::system_clock::time_point now) const {
    return entry.unexplained_since_ && now - *entry.unexplained_since_ > confirmation_timeout_;
  }

  // How far a broker's order time may stand from this runner's own record of the order. Order numbers
  // repeat only across days, so an hour tells two orders apart and
  // still allows for a clock that is off.
  static constexpr std::chrono::hours order_time_tolerance_{1};

  // The history row that answers for an order: a row with its number and instrument (and side, if
  // given) whose order time, where stated, is within `[earliest, latest]`. Null if there is none, or if
  // two such rows disagree on what filled or on whether the order is still open (with `ends_only`, on
  // whether it ended): a number reused on another day must not answer for this order, and when the rows
  // cannot tell which is which, neither does. Rows that agree are one answer (a dated read can return an
  // undated row once per day).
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

  // Whether only the broker's history can settle `entry` now; see `unconfirmed_awaiting_evidence`.
  bool awaits_evidence(const Unconfirmed& entry, std::chrono::system_clock::time_point now) const {
    return serialized() ? awaits_evidence_serialized(entry, now) : awaits_evidence_overlapping(entry, now);
  }

  bool awaits_evidence_overlapping(const Unconfirmed& entry, std::chrono::system_clock::time_point now) const {
    // A settled entry has had its answer: what it filled is known, and only holdings remain to show it.
    // One the history had no answer for past the timeout waits on holdings too, without a read per poll.
    // One with no reference yet never times out *while the ledger holds its instrument*: a sweep will
    // name the order or forget it (`resolve_indeterminate_placement`). Once something else lifted the
    // hold -- an operator clearing an `ambiguous` sweep by hand -- it is an ordinary entry again: its
    // history read finds no row, and a holdings read a timeout on withholds the instrument, counted,
    // rather than leaving an order that may never have existed reserved for the rest of the run.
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

  // Whether `working` is this runner's reserved row for `entry`.
  static bool is_reserved_row_of(const WorkingOrder<Tag>& working, const Unconfirmed& entry) {
    return working.reserved_ && working.ref_.primary_ == entry.ref_.primary_ &&
      working.order_.instrument_ == entry.instrument_ && working.order_.side_ == entry.side_;
  }

  // The broker's own open row for `entry`'s order in `portfolio` (never a reservation), or none.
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

  // Puts `entry`'s reserved row back into `portfolio` for the quantity nothing explains yet.
  static void rebuild_residual_row(
    strategy::Portfolio<Tag>& portfolio, const Unconfirmed& entry, const Decimal64& residual
  ) {
    auto row = entry.row_;
    row.order_.quantity_ = residual;
    row.amendable_quantity_ = residual;
    portfolio.working_.push_back(std::move(row));
  }

  // Marks `entry` fully explained by holdings and listing; a later gap starts over, with a fresh timeout and
  // a fresh history read.
  static void mark_explained(Unconfirmed& entry) {
    entry.residual_ = Decimal64::parse("0");
    entry.unexplained_since_.reset();
    entry.history_missed_ = false;
  }

  // The newest unnamed order on `instrument` and `side`: the sweep answers the order just sent, and an
  // older one still unnamed is left over from a hold cleared by hand without naming it.
  typename std::vector<Unconfirmed>::iterator newest_unnamed(const InstrumentId& instrument, OrderSide side) {
    const auto newest = std::find_if(unconfirmed_.rbegin(), unconfirmed_.rend(), [&](const Unconfirmed& entry) {
      return entry.ref_.primary_.empty() && entry.instrument_ == instrument && entry.side_ == side;
    });
    return newest == unconfirmed_.rend() ? unconfirmed_.end() : std::prev(newest.base());
  }

  // Removes `entry`'s reserved row from the context portfolio.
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

  // Rebuilds the reserved row of every sent order still counted, and forgets those holdings confirm.
  //
  // Run before every handler and every pass, so whatever replaced `working_` since -- a listing, or a
  // source of the caller's own -- the strategy and the guard see each order's unexplained quantity.
  // `confirm_serialized` and `confirm_overlapping` say when an order counts as confirmed.
  void confirm_reservations() {
    if constexpr (keeps_sent_orders_until_listed) {
      open_new_run_once_closed();
      // Closed, nothing is accounted for and no reserved row is stripped: the run's writes have stopped.
      if (unconfirmed_.empty() || run_writes_closed()) {
        return;
      }
      const auto now = freshness_instant();
      auto portfolio = context_.portfolio();
      // Every row this list owns comes out first, and the residual goes back in below.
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

  // The overlapping half of `confirm_reservations`: orders grouped per instrument, credited in the order
  // they were sent.
  //
  // - **covered**: holdings movement since the first unconfirmed order's baseline on the instrument, in
  //   the orders' direction, credited in the order they were sent, each up to what it expects. Orders
  //   on both sides of one instrument are credited only when holdings equal the baseline plus all of
  //   them, since a movement could be either side's;
  // - **listed**: what a listing still shows remaining for the same reference, instrument and side;
  // - the row is put back with `expected - covered - listed`, when that is positive, and **never
  //   spends buying power again** -- the pass that sent the order already did;
  // - the entry ends once `covered` reaches what it expects.
  void confirm_overlapping(strategy::Portfolio<Tag>& portfolio, std::chrono::system_clock::time_point now) {
    const auto zero = Decimal64::parse("0");
    std::vector<bool> retire(unconfirmed_.size(), false);
    // Settled by history, or past the timeout with no history answer, and still not in a holdings
    // read taken a full timeout later: withheld, with what holdings did show credited to it.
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
      // `a` signed in the group's direction: what a buy adds to a long holding, a sell takes away.
      const auto signed_in = [&](const Unconfirmed& entry, const Decimal64& quantity) {
        return entry.side_ == direction ? quantity : decimal_subtract(zero, quantity).value_or(zero);
      };

      // What a listing still shows of each order: that part cannot have reached holdings.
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

      // The holdings movement since the group's baseline -- the first entry's, which a retirement
      // below advances -- in the group's direction.
      std::optional<Decimal64> moved;
      if (const auto held = portfolio.net_quantity_of(instrument)) {
        moved = direction == OrderSide::BUY ?
          decimal_subtract(*held, unconfirmed_[first].baseline_) :
          decimal_subtract(unconfirmed_[first].baseline_, *held);
      }
      std::vector<Decimal64> covered(group.size(), zero);
      if (moved && !mixed) {
        // Credited in the order they were sent, each up to the part no listing still shows.
        auto left = *moved;
        for (std::size_t at = 0; at < group.size() && decimal_less(zero, left); ++at) {
          covered[at] = decimal_less(left, fillable[at]) ? left : fillable[at];
          left = decimal_subtract(left, covered[at]).value_or(zero);
        }
      } else if (moved) {
        // Both sides: a movement could be either side's, so it counts only when it is exactly what
        // all of them would make. A resting order a listing shows in full adds nothing, so a
        // protective stop does not hold up the buy beside it.
        std::optional<Decimal64> total = zero;
        for (std::size_t at = 0; at < group.size() && total; ++at) {
          total = decimal_add(*total, signed_in(unconfirmed_[group[at]], fillable[at]));
        }
        // A sum of zero is no evidence: two opposite orders that have not filled at all look like
        // two that both have. They wait for their history, and once it has said what each one
        // filled, holdings that did not move are evidence after all. That includes the resting order
        // above, which waits for no history (it once held them up until they timed out).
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

      // Retired entries advance the baseline the rest are measured from, so the movement that
      // confirmed one is never counted again for the next.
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
        // Judged by the holdings read, not the clock: the listing (and so the history) is polled
        // before holdings in each iteration, and on a loop polling slower than the timeout the
        // clock alone marked a fill one holdings read before it would have shown.
        if (
          (entry.settled_ || entry.history_missed_) && timed_out(entry, now) &&
          portfolio.as_of_ - *entry.unexplained_since_ > confirmation_timeout_
        ) {
          // A holdings answer read a whole timeout after the quantity became unexplained (or after the
          // history settled it) does not show it, and the history either said what it filled or had
          // nothing to say: an outside trade, a disagreement or an order nobody here can account for.
          // Withheld for the operator.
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
        // Not shown while the ledger holds an order not yet named: no placement on the instrument can
        // go out then, and beside the broker's own row for the same order a resting one would count
        // twice, so a target would withdraw the real one. The sweep that lifts the hold names it.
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

  // Carries this pass's reservation into the next one.
  //
  // **The in-pass view dies with the pass**, so without this a second pass before the next poll
  // starts from the broker's last word again and can re-spend what the first pass already
  // committed. The fix needs no matcher, because a working-order poll *replaces* what it
  // refreshes: `poll_working_orders` assigns `working_` wholesale, so an untracked reservation
  // written here is discarded the moment the broker's own listing arrives. (A holdings poll does not: it refreshes
  // positions and keeps `working_`.) Nothing has to recognise its own order in a listing -- which is
  // the half of reserve-and-match that carries a matcher's failure modes.
  //
  // **Always, for a runner that sends to a broker which lists working orders.** Target
  // reconciliation reads the same portfolio, and an order this runner just sent has to count as
  // working there, whatever the limits: a target restated on the next pass would otherwise be sent
  // again. It was once scoped to the limits below, and the cold start showed the cost --
  // `SessionSource` then fed a whole history read one pass per bar before the next listing, so a
  // target strategy under default limits sent one order per history bar (`tests/test-live.cpp`,
  // `[own-orders]`). It now feeds history through `feed_warmup`, which sends nothing; the reservation
  // still covers every other pass before a listing (a runner fed by hand, two names in one bar
  // poll, or bar polls that come faster than the listing's). A listing and holdings bound its life
  // (`unconfirmed_orders`), so the loop holds such a run while no listing will come -- the source
  // publishes none, no working-order cadence is set, or the last listing is older than the portfolio
  // age policy (`PollingLoop::gate_for`).
  //
  // **Scoped to the limits that read it everywhere else.** A dry run, `live::bind_observer` and a
  // custom executor that reaches no broker write a row with no broker reference: a later target
  // that opposes it would ask to withdraw an order identified by nothing, and a dry run has no
  // listing to replace the row at all. A broker that publishes no working-order inquiry never
  // replaces it either. For them the reservation persists only for the limits that size against
  // what is outstanding, as before. `max_position_quantity_` is one of those limits: its ceiling
  // counts same-side working orders, so an accepted order that stopped being visible at the end of a
  // pass would let the next bar place another of the same size.
  //
  // A custom executor that reaches a broker but reports no reference (`reports_last_ref`) is still
  // counted as keeping its orders: a duplicate order is the worse failure, and the listing the loop
  // insists on retires the unaddressable row.
  //
  // A listing replaces `working_` wholesale, and so used to retire the row whether or not it carried the
  // order -- a market order that filled at once is in no listing, and holdings lagging the fill did not
  // show it either. For a runner that keeps sent orders until listed, the row is now rebuilt
  // before every pass from what nothing explains yet (`track_unconfirmed`, `unconfirmed_orders`).
  template <typename... Amount>
  void persist_reservation(
    const strategy::PlannedOrder& order, const std::optional<Decimal64>& reference_price,
    const std::optional<Currency>& currency, const std::optional<OrderRef<Tag>>& ref, const Amount&... amount
  ) {
    const bool sells = guard_.limits().enforce_sellable_quantity_ && order.side_ == OrderSide::SELL;
    const bool buys = guard_.limits().enforce_buying_power_ && order.side_ == OrderSide::BUY;
    const bool capped = guard_.limits().max_position_quantity_.has_value();
    // The exposure ceiling reads what is outstanding for the same reason the position ceiling does,
    // so it needs the reservation for the same reason. Left out, a caller enabling only this limit
    // would get the within-pass fix and not the across-pass one: ten bought on each of two bars,
    // with no poll between, passes twice against a ceiling one of them should have reached. That is
    // precisely the omission `max_position_quantity_` once had.
    const bool exposed = guard_.limits().max_gross_exposure_.has_value();
    // A run budget reserves open buys and bounds sells by open sells, for the same reason: on every side, so
    // two bars cannot each pass what fits once.
    const bool budgeted = guard_.limits().run_budget_.has_value();
    // A stop is read by target reconciliation whatever the limits, which refuses a target while one
    // rests (`RejectReason::STOP_ORDER_RESTING`). Not persisted, a stop placed on this pass would be
    // invisible to a target on the next one until a working-order poll listed it -- and "flatten"
    // would then go out beside the stop, both of them sells.
    const bool conditional = carries_trigger_price(order.type_);
    // A broker that will list the order back, reached by this runner: the listing and holdings
    // account for the row (`track_unconfirmed`), so the reservation is always written. See above for
    // why every other runner keeps the scoping.
    if (!keeps_sent_orders_until_listed && !sells && !buys && !capped && !exposed && !budgeted && !conditional) {
      return;
    }
    // **In place, all or nothing.** `reserve` builds the row in a local first, so the append is its first
    // write to the portfolio, and the append either happens whole or leaves the rows as they were; what
    // follows it (lowering one buying power) is decimal arithmetic and assignment, which cannot throw.
    // Copying the whole portfolio to add one row cost a copy of every position per order placed.
    reserve(
      context_detail::PortfolioAccess::for_runner_edit(context_), order, reference_price, currency, ref,
      guard_.limits().enforce_buying_power_, amount...
    );
  }

  // Opens a new run with the budget as its cash, after checking what a budgeted runner needs.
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
      // A live run's cash lives in its journal, read at recovery (`open_run_from`); a runner that cannot keep it
      // there is refused rather than half-served.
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

  // The run's cash less what its open buys commit, for one pass; an order of unknown outcome, or a row that
  // cannot be valued, leaves `run_cash_` absent, and every budgeted buy in the pass is refused.
  //
  // In a replay the queue's rows are the run's open orders. Anywhere else no listing carries this runner's
  // orders (a dry run's rows are replaced by the next working-order poll), so what its accepted buys commit is
  // kept in `run_committed_`, its own reserved rows are skipped, and the broker's open buys still count. A live
  // run keeps its orders as obligations instead (`run_reserved`), restored from its journal after a restart, so
  // neither `run_committed_` nor `run_unknown_` is read for it.
  void run_pass_inputs(const strategy::Portfolio<Tag>& view, strategy::GuardInputs& inputs) {
    if (serialized()) {
      // A live run: its own orders, from what it sent, never the account's listing; nothing once its writes stop.
      const auto reserved = run_->settled() && !run_journal_latched_ && !run_closing_ ? run_reserved() : std::nullopt;
      const auto left = reserved ? decimal_subtract(run_->cash().amount_, *reserved) : std::nullopt;
      if (left) {
        inputs.run_cash_ = Money{*left, run_->currency()};
      }
      return;
    }
    // An unknown outcome holds every buy until the indeterminacy ledger no longer withholds its instrument.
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
      // From reference data, never the row's own currency, which may be a default-constructed KRW.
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

  // The run's shares of an instrument less every open sell of the view on it, or nothing if a row's remainder
  // is negative or the arithmetic does not fit.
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

  // A live run's shares of an instrument less every sell of the run on it not yet booked, whole; nothing while a
  // placement on it is held or released unbooked, or a sell of the run on it is unnamed or held.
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

  // What a live run's open buys reserve: each buy of the run not yet booked, whole, at its own limit price plus
  // both estimates (a partial fill is booked only when the order is accounted for, so its filled part stays
  // reserved). Nothing while an order of the run is unnamed or held, or a buy cannot be valued.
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

  // A run's order as its ledger records it: its journal id, instrument, side and the quantity it was sent for.
  static RunPlacement run_placement_of(const Unconfirmed& entry) {
    RunPlacement placement;
    placement.id_ = entry.journal_ ? entry.journal_->id_ : std::string();
    placement.instrument_ = entry.instrument_;
    placement.side_ = entry.side_;
    placement.quantity_ = entry.journal_ ? entry.journal_->quantity_ : entry.row_.order_.quantity_;
    return placement;
  }

  // What a dated history row of a run's own order says it filled and cost, or nothing: an amount not above zero
  // (KIS writes zero on an unfilled row), an average price not above zero, an amount or a fee in another
  // currency than the run's (see `has_base_fee`), or a fee below zero.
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
      // A fee outside the run's currency takes none of its cash: kept in the coin a buy bought, zero in any other.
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

  // Takes a run order's booking from its own dated history rows that filled exactly what it now expects; two
  // that disagree, or one that disagrees with the booking held, clear it.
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

  // The booking of a run's order, or nothing if it cannot be booked yet: an order that filled with no booking
  // held for exactly what it filled, a fee estimate that does not fit, or a fill the run's ledger refuses. A fee
  // the row states is booked as stated, each component on its own; a missing one is estimated from `run_fees_`.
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
      // Estimated where the schedule supplied a component this side bears: a buy bears no tax.
      record->fee_estimated_ = !booking.commission_ || (entry.side_ == OrderSide::SELL && !booking.tax_);
      // Booked exactly, never covered by a margin; the operator is told on the line.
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

  // A ledger line id no line of the journal carries.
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

  // A run budget's ledger line; an opening's id, generated at recovery, names its run.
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

  // Records why the run did not open, and halts: the run's buys and sells stay refused.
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

  // Marks the run open, and every later placement of the executor as the run's.
  void run_opened(RunRecoverySummary& summary) {
    executor_.set_run(run_->id());
    summary.opened_ = true;
    summary.id_ = run_->id();
    summary.cash_ = run_->cash();
    run_recovery_ = summary;
  }

  // Opens a budgeted serialized runner's run from its journal, as `set_run_opening` said; see
  // `restore_obligations`. Resumes the journal's run when stated; otherwise opens a new one, closing the old run
  // first (`open_new_run_once_closed`). Every line is written before the run changes in memory; whenever it does not
  // open a run the run's buys and sells are refused, and it halts the runner except for `RunRefusal::NO_RUN`.
  void open_run_from([[maybe_unused]] const JournalReplay& replay) {
    if constexpr (keeps_run_in_journal) {
      RunRecoverySummary summary;
      const auto opening = run_opening_.value_or(RunOpening{});
      const char* reconcile = "reconcile the journal, or start on a new journal";
      // **Nothing is folded, opened or written from a journal not read whole**: a line it could not read may be
      // the run's opening, a deposit or a booking, and opening again would spend a budget twice.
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
        // A run's lines with no opening: the opening was lost, not a journal without a run.
        for (const auto& entry : replay.entries_) {
          if (entry.run_) {
            return refuse_run(summary, RunRefusal::LEDGER, "the run's lines have no opening", reconcile);
          }
        }
        if (opening.resume_) {
          // **Not damage**: nothing to spend or sell (figures absent), and the journal writes as without a budget.
          run_absent_ = true;
          summary.refusal_ = RunRefusal::NO_RUN;
          summary.refused_ = "no run to resume in this journal: start without resume to open a new run";
          run_recovery_ = summary;
          return;
        }
        return open_new_run(summary);
      }
      auto run = std::move(*folded.run_);
      // The restored orders of the journal's run are its own, reserved and booked as it goes on, or as it closes.
      for (auto& entry : unconfirmed_) {
        entry.run_order_ = entry.journal_ && journal_run_of(*entry.journal_) == run.id();
      }
      if (!opening.resume_) {
        // **The old run closes first**: its orders are cancelled (or waited for) and booked to it as they end,
        // and the new run opens once none is owed. Until then it spends nothing.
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
      // **The whole list is checked before any line is written**, against a copy, in order.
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

  // Writes a new run's opening, labelled by the library, and opens it with `run_budget_`.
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

  // While the old run closes: opens the new run once none of the old run's orders is owed and its ledger is
  // settled (none held, or released and not yet booked by `book_run_fill`), never while locally halted or after a
  // failed write. Its remaining shares are the account's.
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

  // While the old run closes, cancels each of its orders a listing still shows, once, unless the opening said
  // to wait for them.
  void cancel_closing_run_orders([[maybe_unused]] Report& report) {
    if constexpr (keeps_run_in_journal) {
      // Not while a withdrawal could not be sent (`send_cancel`'s gates): the one attempt is kept for a cancellation
      // that reaches the broker, and is taken again once the hold lifts.
      if (
        !run_closing_ || run_opening_.value_or(RunOpening{}).wait_for_open_orders_ ||
        guard_.halted(strategy::HaltReason::LOCAL_FAILURE) || run_writes_closed() ||
        guard_.blocking_reason_for(strategy::InstructionClass::WITHDRAWAL)
      ) {
        return;
      }
      // Collected first: a cancellation's outcome may change what is owed. The broker row's own reference, whole:
      // a restored order knows only its number, and a broker may need more to cancel it (KIS's branch, Kiwoom's
      // symbol); the journal id only keeps each to one attempt.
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

  // Takes a placed buy's cost out of the pass's run cash, so a later buy in the pass cannot spend it again, and,
  // where no listing keeps the order, into `run_committed_` for later passes.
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

  // An order of the run whose outcome is unknown: a buy commits its cost, and every buy is refused, from the rest
  // of this pass on, until the indeterminacy ledger no longer withholds the instrument.
  void note_run_unknown(const strategy::PlannedOrder& order, strategy::GuardInputs& inputs) {
    if (!run_) {
      return;
    }
    spend_run_cash(order, inputs);
    // A live run's unnamed order holds every buy as an obligation, which its journal restores (`run_reserved`).
    if (!serialized()) {
      run_unknown_.push_back(order.instrument_);
    }
    inputs.run_cash_.reset();
  }

  // Resolves what every instrument the exposure ceiling must value is denominated in, and marked at.
  //
  // **This is the half `RiskGuard` cannot do**, which is why the guard takes it as an input rather
  // than deriving it. A position states its own currency and last price; a working order on an
  // instrument with no position states neither, and an opening buy is exactly that case. The runner
  // is where reference data and the quote cache live, so it is where the lookup belongs -- the same
  // reasoning that puts `order_currency_` here.
  //
  // **An instrument this cannot resolve is left out, and leaving it out is how the refusal
  // happens.** `projected_gross_exposure` returns nothing when the basis does not cover something
  // the portfolio holds or has working, and the guard turns that into `VALUE_NOT_KNOWN`. Inventing
  // a currency or a price here would be a silent pass, which this check exists to prevent.
  //
  // **Only fields somebody explicitly set are read**, which rules out the position's own
  // `market_value_.currency_` as a fallback however tempting it is. `Currency` default-constructs to
  // KRW and `HoldingPosition::last_price_` to zero, so an untouched position does not read as
  // unresolved -- it reads as Korean won marked at nothing, resolves, and contributes zero to the
  // sum. That is the silent omission this refusal exists to prevent, wearing the costume of an
  // answer. It is the same trap `backtest::ReplayLedger` was in.
  //
  // So: the currency comes from registered reference data, which is also where `order_currency_`
  // comes from, so the two cannot disagree about one instrument. The mark comes from the quote cache
  // or from a position's `last_price_` **when that price is not zero** -- a mark of zero is not a
  // valuation, and accepting one would value the position at nothing.
  //
  // The cost, and it is the intended direction: an account holding an instrument the caller never
  // registered refuses every order while the ceiling is on. Visible and diagnosable, rather than a
  // ceiling quietly measuring part of the portfolio.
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
      // Flat rows carry no exposure and are skipped for the reason `projected_gross_exposure` gives:
      // a replay keeps a lot after it returns to flat, and requiring a mark for one would let a
      // closed position refuse orders in an instrument it has nothing to do with.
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

      // **Positive, not merely non-zero.** `Context::set_last_price` stores whatever a bar or quote
      // carried, with no validation, so a malformed price reaches here from market data rather than
      // only from a caller mistake. A negative mark would make an instrument's exposure negative and
      // let it offset real holdings until the ceiling passed anything at all; zero values the
      // position at nothing, which is the silent omission this resolution exists to refuse. Either
      // leaves the instrument unresolved, and the guard turns that into `VALUE_NOT_KNOWN`.
      const auto zero = Decimal64::parse("0");
      const auto quoted = context_.last_price(id);
      // **A quote that is present and not a price leaves the instrument unresolved**, rather than
      // falling through to the position's older mark. Falling back would be the quiet outcome: the
      // ceiling would answer from a stale figure while the current quote said something impossible,
      // and nothing would report that the data was wrong. Absent is a different thing from invalid,
      // and only absent gets the fallback.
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

  // Writes a sellable quantity onto the position for `instrument`, when there is one.
  static void write_sellable(
    strategy::Portfolio<Tag>& portfolio, const InstrumentId& instrument, const Decimal64& quantity
  ) {
    for (auto& position : portfolio.positions_) {
      if (position.instrument_ == instrument) {
        position.sellable_quantity_ = quantity;
        // **The inquiry is its own reading, so it carries its own basis -- on this row only.** The
        // holdings poll that built this portfolio established nothing about a figure it never
        // reported, and the inquiry answered for *this* instrument and no other. Writing the basis to
        // the portfolio would let one instrument's declaration certify every other row's figure: a
        // populated but undeclared quantity on another instrument would become enforceable, and a
        // wrong-sized sell of it would reach the wire. An executor that declares nothing leaves this
        // unestablished, and the guard then refuses.
        position.sellable_basis_ = runner_detail::sellable_inquiry_basis_of<Executor>();
        return;
      }
    }
  }

  // Records an accepted order in `view` so the rest of the pass sizes against it.
  //
  // Written as a working order because that is what it now is, and because the alternative --
  // adjusting the position -- would be a lie: nothing has filled.
  //
  // **It carries the reference the broker just issued**, and that is not cosmetic. No guard reads a
  // reference, but reconciliation does: a row opposing the next target is put on the cancel list by
  // its `ref_`, and a synthetic row with an empty one would have the runner ask a broker to
  // withdraw an order identified by nothing. The shape and the amendable quantity are filled for
  // the same reason -- `cancel_all` builds the instruction from them, and a broker that requires a
  // quantity would be sent zero. An order just accepted and unfilled is amendable in full.
  //
  // Where the executor could not supply a reference -- a dry run, a replay, a custom executor
  // that does not report one, or an order whose reply was lost (passed no reference on purpose: the
  // executor's last one belongs to an earlier order) -- the row is still written, because a limit
  // that ignored the order would be the worse failure. Whether such a row can still be withdrawn is the executor's
  // question, not this one's: a replay's engine matches a cancellation on instrument and side and
  // needs no reference at all, while `live::SessionExecutor` refuses to send one to a broker.
  //
  // `spends` decides whether a buy also draws down the published buying-power reading, and it is
  // the caller's buying-power check rather than anything this function can see. The two were once
  // entangled: a caller who had enabled only the position ceiling watched
  // `portfolio().buying_power_in()` fall after a buy, which is a public figure a strategy is free
  // to size its next order from -- a behaviour change well past enforcing a ceiling.
  //
  // An order sent by `amount` spends the amount. A reading that cannot be lowered by it goes, so a later buy is
  // refused rather than checked against cash already spent.
  template <typename... Amount>
  static void reserve(
    strategy::Portfolio<Tag>& view, const strategy::PlannedOrder& order,
    const std::optional<Decimal64>& reference_price, const std::optional<Currency>& currency,
    const std::optional<OrderRef<Tag>>& ref, bool spends, const Amount&... amount
  ) {
    WorkingOrder<Tag> working;
    working.order_.instrument_ = order.instrument_;
    working.order_.side_ = order.side_;
    working.order_.status_ = OrderStatus::PENDING;
    working.order_.type_ = order.type_;
    working.order_.session_ = order.session_;
    // The venue this runner asked the order to be routed to, which is
    // `PlannedOrder::venue_` -- already resolved against the binding's default
    // route before the send -- and **not** the instrument's: the instrument's is
    // identity, and an order whose identity carried a route would stop matching
    // its own holding. A broker's own listing fills this field from what it
    // routed the order to; until one arrives, this row is what `cancel_all`
    // reads, and leaving it `UNSPECIFIED` would withdraw the order at the
    // broker's default venue rather than at the one it went to.
    working.order_.venue_ = order.venue_;
    working.order_.price_ = order.price_;
    // A stop's trigger, so the reserved row has the shape the broker's listing will report --
    // `cancel_all` restates it and `OrderUpdateWatch` compares it.
    working.order_.trigger_price_ = order.trigger_price_;
    working.order_.time_in_force_ = order.time_in_force_;
    working.order_.quantity_ = order.quantity_;
    working.order_.execution_.filled_quantity_ = Decimal64::parse("0");
    working.amendable_quantity_ = order.quantity_;
    if (ref) {
      working.ref_ = *ref;
    }
    // Marked as ours. A limit sizing against what is outstanding must count it; anything inferring
    // the broker's own behaviour from the listing must not, because this row is arithmetic rather
    // than something the broker said.
    working.reserved_ = true;
    view.working_.push_back(std::move(working));

    // A buy also spends money that the rest of the pass may not spend again. The estimate is the
    // same one the guard checked the order against -- its own price, or the last quote for a market
    // order -- and it is an *estimate*: a market order fills where it fills, and commission is not
    // in it. Under-reserving would be the dangerous direction, and neither of those makes the
    // reservation smaller than the order's stated cost.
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
        view.buying_power_.erase(view.buying_power_.begin() + (&reading - view.buying_power_.data()));
      }
      return;
    }
  }

  // Returns why a plan derived from the current portfolio must not be acted on, or nothing.
  //
  // **The policy is evaluated here, against the snapshot in hand, rather than being pushed in as a
  // verdict somebody else computed earlier.** A `bool` set by the loop would be a judgement about
  // whatever portfolio was current when the loop last looked, and the loop looks at points a source
  // callback can get between: `PollingLoop::gate_for` calls `read_order_list` -- which is handed a
  // mutable runner and can feed -- before it ever reaches its own age check. A plan settled inside
  // that call would be checked against a stale verdict. Asking the question at settlement time makes
  // the answer structurally current, and there is no invalidation protocol to get wrong.
  // Drops the deferred targets `instructions` supersede.
  //
  // Every pass, so a target or order the strategy states for an instrument -- in answer to an order
  // update, a bar, anything -- replaces the fallback before `retry_deferred` could release it. See
  // `deferred_targets` for the whole contract.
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
      } else if constexpr (has_amount_order) {
        if (const auto* amount = std::get_if<strategy::AmountIntent>(&instruction)) {
          drop(amount->instrument_);
        }
      }
    }
  }

  // The release loop behind `retry_deferred` and `retry_deferred_on_one_snapshot`. `evidence` is the
  // broker's history, or null for a caller whose own ledger decided every stop.
  Report release_deferred(const std::vector<OrderSnapshot>* evidence) {
    const auto batch = begin_batch();
    bool released = false;
    for (auto at = deferred_targets_.begin(); at != deferred_targets_.end();) {
      // Serialized, a stop this runner placed is not done until it is accounted for (`serialized`).
      if (stop_listed(at->target_.instrument_) || obligation_state(at->target_.instrument_) != ObligationState::NONE) {
        ++at;
        continue;
      }
      if (evidence != nullptr) {
        bool decided = true;
        bool filled = false;
        for (const auto& stop : at->stops_) {
          // Matched to the order time its listing showed, where it showed one. Without it (KIS lists no
          // time), a row of another day under the same number cannot be told apart unless two rows
          // disagree.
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
    // **Nothing released, nothing settled.** A pass has effects of its own -- it observes the
    // sellable convention from the portfolio -- and this runs on every working-order poll.
    if (!released) {
      return Report{};
    }
    // Exempt from `PORTFOLIO_SUPERSEDED` for this pass only; see `plan_withhold_reason`. Scoped, so a
    // settle that throws cannot leave the exemption on for every plan after it.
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

  // Drops the retained target on `instrument`, if there is one.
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
    // Every kept intent for the instrument, not the first: a later statement supersedes all of them.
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

  // Keeps a target withheld for want of a trustworthy account, to plan again once there is one.
  //
  // Withheld because the account was never read, is too old, or predates the listing: each is a fact
  // about the data, and the next holdings read can change it. One per instrument, the latest kept, as
  // for `deferred_targets_`. Returns false, retaining nothing:
  //
  // - for anything but a `TargetPosition`. An `OrderIntent` states a quantity against the picture that
  //   was wrong, and replaying it later would act on a decision nobody re-made. (An intent the market
  //   phase stopped is a different case -- the picture was right, the hour was not -- and is kept by
  //   `keep_intent_for_phase`, with its holding checked at release.)
  // - while a stop, an operator's halt or a local failure holds. What a strategy says then -- `on_stop`
  //   included -- must not be replayed once the hold lifts.
  //
  // `until_accounted` keeps it past later holdings reads too, until the instrument owes no order; see
  // `withdraws_owed`.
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
    // The latest statement wins, and so does its reason: a target retained for the account and then
    // restated and refused for the phase waits for the phase.
    for (auto& kept : retained_targets_) {
      if (kept.target_.instrument_ == target->instrument_) {
        kept = RetainedTarget{*target, for_phase, after, until_accounted};
        return true;
      }
    }
    retained_targets_.push_back(RetainedTarget{*target, for_phase, after, until_accounted});
    return true;
  }

  // Whether a serialized target's plan, which places nothing, withdraws an order this runner still owes on
  // the target's instrument: its reserved row, or the broker's own row for it.
  //
  // Such an order has often filled already, so the withdrawal is refused and the picture the plan was made
  // from is the stale one. The withdrawal is still sent (the order may be resting), and the target is kept
  // until every order on the instrument is accounted for, then planned again against holdings that show
  // what it did. Not planned again before that: a second withdrawal of a finished or already withdrawn
  // order is refused, and a broker's refusal can read as an unknown outcome that holds the instrument.
  //
  // Compared by the order's id, instrument and side, as `is_reserved_row_of` and `broker_row_for` do: a
  // restored order carries the id alone, while the row the broker lists carries its whole reference.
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

  // Whether this runner owes an order on `instrument` (sent, and not yet accounted for).
  bool owes(const InstrumentId& instrument) const {
    return std::any_of(unconfirmed_.begin(), unconfirmed_.end(), [&](const Unconfirmed& entry) {
      return entry.instrument_ == instrument;
    });
  }

  // Keeps a target whose order the market phase stopped, for the first permitted phase.
  //
  // Two routes reach it, both only for a runner that sends to a broker: the phase limit refused an
  // order that opens or grows a position, or it admitted one that reduces a position outside the
  // phase and the broker (or the binding) refused it -- which is what a broker not taking orders at
  // midnight does. See `retry_retained_targets`.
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

  // Whether the error behind the placement just refused satisfies `predicate` (`broker_unreachable`,
  // `broker_rate_limited`).
  //
  // Read immediately after the send, which is the only moment `last_error()` is this order's. An
  // executor that states no error has said nothing about why, so its refusals stay final.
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

  // Keeps an order intent whose order the market phase stopped, for the first permitted phase.
  //
  // The intent half of `retain_for_phase`: a daily strategy's protective stop, decided on the bar fed
  // at midnight and refused by a broker not taking orders then, would otherwise be restated at the
  // next midnight and refused again, and the position would never be protected live. Kept once per
  // instruction (one instruction can produce two refused orders), in the order stated, with the
  // instrument's holding at this moment, which `retry_retained_targets` checks before releasing it;
  // any intent carrying a trigger, a stop buy as much as a stop sell, is also dropped there when a stop
  // rests on the instrument. **Not** while a stop, an operator's halt or a local failure holds; **not** an intent carrying an
  // idempotency key that a broker answered, because a second order would reuse the key.
  template <typename Intent = strategy::OrderIntent>
  void keep_intent_for_phase(
    const Queued& instruction, bool broker_answered,
    std::optional<std::chrono::system_clock::time_point> after = std::nullopt
  ) {
    const auto* intent = std::get_if<Intent>(&instruction);
    if (intent == nullptr) {
      if constexpr (has_amount_order && std::is_same_v<Intent, strategy::OrderIntent>) {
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

  // Keeps an intent whose plan is withheld for the account: a released one as it was kept, a fresh one only when
  // time alone made the account stale; whether it did.
  struct KeptIntent;
  template <typename Intent = strategy::OrderIntent>
  bool keep_withheld_intent(
    const Queued& instruction, const std::vector<Queued>& instructions, WithheldPlanReason reason,
    std::vector<KeptIntent>& into
  ) const {
    const auto* intent = std::get_if<Intent>(&instruction);
    if constexpr (has_amount_order && std::is_same_v<Intent, strategy::OrderIntent>) {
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

  // Returns whether the portfolio lists an open stop order on `instrument`.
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

  // Keeps a target whose plan is waiting on a stop's withdrawal; see `deferred_targets`.
  void defer_if_waiting_on_stop(const Queued& instruction, const strategy::Plan<Tag>& planned) {
    const auto* target = std::get_if<strategy::TargetPosition>(&instruction);
    if (target == nullptr) {
      return;
    }
    for (const auto& rejection : planned.rejected_) {
      if (rejection.reason_ != strategy::RejectReason::STOP_ORDER_RESTING) {
        continue;
      }
      // The stops it waits on, as the listing shows them now -- `PENDING_CANCEL` included, since that
      // is exactly a stop whose outcome is not yet known.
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

  std::optional<WithheldPlanReason> plan_withhold_reason(bool would_cancel) const {
    const auto& portfolio = context_.portfolio();
    // **A picture the library can prove is mis-ordered, so no opt-out reaches it.** The opt-outs below
    // accept an account nobody read or one read too long ago; this one was read, recently, and before
    // the listing it would be reconciled with -- which is the order in which a fill between the two
    // reads makes a position vanish. Exempt only while a deferred target is being released: that
    // release fires on the stop's own history showing it ended unfilled, so the listing change behind
    // it is by construction not a fill.
    if (!releasing_deferred_ && portfolio.listing_newer_than_holdings()) {
      return WithheldPlanReason::PORTFOLIO_SUPERSEDED;
    }
    // A default-constructed `Portfolio` carries the epoch, and no broker reports a snapshot taken in
    // 1970. The same sentinel the loop uses; both writers of `as_of_` in this library stamp it.
    const bool never_read = portfolio.as_of_ == std::chrono::system_clock::time_point{};
    const bool too_old = !never_read && maximum_portfolio_age_ &&
      (intraday_live_ ? account_too_old() : freshness_instant() - portfolio.as_of_ > *maximum_portfolio_age_);

    if (never_read || too_old) {
      // **A plan that would withdraw something is stopped whatever was opted out of.** The opt-outs
      // say the operator accepts *sizing* against an account this library cannot vouch for. They do
      // not say it should withdraw orders it cannot account for, and the two are not the same
      // concession: an account that merely looks flat makes a resting protective order look opposed.
      if (would_cancel) {
        return never_read ? WithheldPlanReason::PORTFOLIO_ABSENT : WithheldPlanReason::PORTFOLIO_STALE;
      }
      // A placement is the half the opt-outs are about, and it is also the half a driving loop's
      // hold would otherwise catch -- so it is stopped here only for a run that asked for the
      // account to be known.
      if (require_known_portfolio_ && !(never_read && allow_absent_portfolio_)) {
        return never_read ? WithheldPlanReason::PORTFOLIO_ABSENT : WithheldPlanReason::PORTFOLIO_STALE;
      }
      // **Falls through rather than returning.** An opted-out placement still has to face the hold
      // check below: returning early here was a defect, because it let a plan out under an operator's
      // halt on the strength of an unrelated opt-out.
    }
    // Any placement hold, not an enumerated few: the harm is that the replacement will be refused
    // while the withdrawal has already gone, and every reason that refuses a placement does that.
    if (guard_.blocking_reason()) {
      return WithheldPlanReason::PLACEMENT_HELD;
    }
    return std::nullopt;
  }

  // Returns the instant a snapshot's age is measured against.
  //
  // The later of the decision instant and the last clock reading a loop supplied, so neither can be
  // used to make an old snapshot look fresh: a late bar cannot rewind the clock, and a loop that has
  // not spoken yet cannot erase the decision instant.
  std::chrono::system_clock::time_point freshness_instant() const {
    return observed_at_ > context_.now() ? observed_at_ : context_.now();
  }

  // Whether the account is older than the age allows at `planning_instant()`.
  bool account_too_old() const {
    return account_too_old_at(planning_instant());
  }

  // Whether the account is older than the age allows at `at`: under the intraday policy, by the older of the
  // holdings and the listing; otherwise by the holdings.
  bool account_too_old_at(std::chrono::system_clock::time_point at) const {
    const auto& portfolio = context_.portfolio();
    const bool listing_older = intraday_live_ && portfolio.working_as_of_ != std::chrono::system_clock::time_point{} &&
      portfolio.working_as_of_ < portfolio.as_of_;
    const auto read_at = listing_older ? portfolio.working_as_of_ : portfolio.as_of_;
    return maximum_portfolio_age_ && at - read_at > *maximum_portfolio_age_;
  }

  // Restores the enclosing batch's session and queue when a batch ends; a nested batch left by an exception drops
  // what it queued.
  struct BatchScope {
    std::optional<strategy::MarketSession>* slot_;
    std::optional<strategy::MarketSession> previous_;
    Context* context_{nullptr};
    decltype(std::declval<Context&>().drain()) held_{};
    // Counted when a queue is held, the only use of it.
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

  // Hides `ctx.depth` for one history dispatch, so no book-derived state forms on bars from before it arrived.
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

  // Under the intraday policy, opens a batch whose session is the event's, else the session now; a batch nested in
  // another sets the enclosing queue aside until it ends.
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

  // Suspends the enclosing batch for `on_stop` and its pass; what a crossed batch queued is discarded.
  [[nodiscard]] BatchScope suspend_batch() {
    if (batch_crossed()) {
      static_cast<void>(context_.drain());
    }
    BatchScope scope(&batch_session_, batch_session_);
    batch_session_.reset();
    return scope;
  }

  // Whether the session has changed since the current batch began; never in a closing pass.
  bool batch_crossed() const {
    return !closing_pass_ && batch_session_ && session_clock_ && session_clock_() != *batch_session_;
  }

  // The instant a plan's account is aged against: the freshness instant, or the wall clock when later.
  std::chrono::system_clock::time_point planning_instant() const {
    const auto at = freshness_instant();
    if (!intraday_live_ || !wall_clock_) {
      return at;
    }
    const auto now = wall_clock_();
    return now > at ? now : at;
  }

  // Returns the instant a send is counted at in the order-rate window: the later of the decision
  // instant and the loop's reading, or the decision instant alone where no loop has given a reading.
  // A replay never does, and its decisions may all lie before the epoch an unset reading equals.
  std::chrono::system_clock::time_point send_instant() const {
    return observed_at_ == std::chrono::system_clock::time_point{} ? context_.now() : freshness_instant();
  }

  // Returns the detail recorded with a withheld plan, naming the hold where there is one.
  std::string withhold_detail(WithheldPlanReason reason) const {
    if (reason != WithheldPlanReason::PLACEMENT_HELD) {
      return {};
    }
    const auto holding = guard_.blocking_reason();
    return holding ? std::string(strategy::halt_reason_name(*holding)) : std::string{};
  }

  // Returns the instrument an instruction is about, for reporting a plan that was not acted on.
  static InstrumentId instruction_instrument(const Queued& instruction) {
    if (const auto* target = std::get_if<strategy::TargetPosition>(&instruction)) {
      return target->instrument_;
    }
    if (const auto* order = std::get_if<strategy::OrderIntent>(&instruction)) {
      return order->instrument();
    }
    if constexpr (has_amount_order) {
      if (const auto* amount = std::get_if<strategy::AmountIntent>(&instruction)) {
        return amount->instrument_;
      }
    }
    return InstrumentId{};
  }

  // Returns the tag an instruction carries, so a withheld plan can be attributed to it.
  static std::string instruction_tag(const Queued& instruction) {
    if (const auto* target = std::get_if<strategy::TargetPosition>(&instruction)) {
      return target->tag_;
    }
    if (const auto* order = std::get_if<strategy::OrderIntent>(&instruction)) {
      return order->tag();
    }
    if constexpr (has_amount_order) {
      if (const auto* amount = std::get_if<strategy::AmountIntent>(&instruction)) {
        return amount->tag_;
      }
    }
    return {};
  }

  // `fenced`: checked against the batch's session (an old run's cleanup is not).
  void send_cancel(const OrderRef<Tag>& ref, Report& report, bool fenced = false) {
    // Gated like a placement, and in the same order. A cancellation is the one instruction that
    // cannot make an unresolved *position* worse, which is why the ledger does not gate it -- but it
    // still goes through the journal, and a journal that cannot record it must not let it be sent
    // unrecorded.
    // A budgeted run's stopped journal too: after a failed write it may end in a torn line (`run_writes_closed`).
    if (guard_.halted(strategy::HaltReason::LOCAL_FAILURE) || run_writes_closed()) {
      ++instructions_unavailable_;
      report.unavailable_cancel_.push_back(ref);
      return;
    }
    // And a halt stops this runner *sending*, which a cancellation is -- but only a halt that is
    // about this instruction. The argument for refusing here is `StopIntent` reaching this runner
    // from a signal and from a file: exempting cancellations wholesale would let
    // `echo withdraw > /var/run/atl/stop` send an instruction that an operator's own halt forbade,
    // and a kill switch a control file can partly bypass is not one. An operator who wants out
    // resumes first, which is one deliberate act and is visible in the report either way.
    //
    // **That argument covers the holds somebody set, and not the holds that merely mean this runner
    // is uninformed.** Refusing to withdraw a resting order because the *holdings* poll failed is
    // worse than the exposure it guards: the order keeps resting and can fill, and the reference it
    // would be withdrawn by came from a working-order read that succeeded. So the question asked is
    // `InstructionClass::WITHDRAWAL`, and `strategy::halt_blocks` holds the division and its
    // reasoning. The row is still resolved below, and a reference the snapshot cannot place is
    // reported rather than sent blind.
    if (const auto holding = guard_.blocking_reason_for(strategy::InstructionClass::WITHDRAWAL)) {
      ++cancels_refused_;
      report.refused_cancel_.push_back(RefusedCancel<Tag>{ref, *holding});
      return;
    }
    // Resolved against the portfolio first, because building a cancellation needs the order's own
    // quantity on a broker that requires one. A reference not in the snapshot means the snapshot is
    // stale, and sending a cancellation for an order the runner cannot describe is exactly the kind
    // of blind instruction that should be visible instead.
    // The broker's own row first: a reserved row for the same order is this runner's arithmetic.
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
    // **Serialized: a reserved row whose reference the broker did not give is not sent.** A restored
    // order, or one a sweep named, carries the order id alone, which some brokers cannot cancel by; and a
    // row with no id addresses nothing. Refused as the binding would, before anything is sent.
    if (working->reserved_ && serialized() && !cancellable_reservation(*working)) {
      ++cancels_rejected_;
      report.rejected_cancel_.push_back(RejectedCancel<Tag>{ref, /*by_broker=*/false});
      return;
    }
    // After the row is resolved: not sent once the batch's session has ended.
    if (fenced && batch_crossed()) {
      ++instructions_unavailable_;
      report.unavailable_cancel_.push_back(ref);
      return;
    }
    const auto outcome = executor_.cancel(*working);
    note_executor_failure(send_outcome_is_local_failure(outcome));
    // Switched over rather than tested one outcome at a time, deliberately. Three different outcomes
    // once fell through to `would_cancel_` -- the bucket that says the
    // broker withdrew the order -- because each fix handled the case it was told about and left the
    // rest. A switch with no default makes the next added enumerator a compile error in the library's
    // test and example builds (`-Werror=switch`), which is the only version of this that stays fixed.
    switch (outcome) {
      case SendOutcome::ACCEPTED:
        // The broker took the request. Whether the order stops working is a later fact, which only
        // its own listing reports: cancellation is asynchronous, and a broker that answers here can
        // still reject the withdrawal afterwards.
        //
        // **Counted against the rate limit, like a placement.** A withdrawal is a request the
        // broker counted, and a window that does not see it is not the window the operator
        // configured -- a `WITHDRAW` over thirty resting orders is thirty requests the guard was
        // blind to, and the next placement is then checked against a window it believes is empty.
        // It is still never *refused* by that limit: `send_cancel` calls no `check`, because a rate
        // limit must never be the reason an order cannot be withdrawn.
        guard_.note_sent(send_instant());
        // A sent order still counted may have filled before the withdrawal; its history decides.
        note_withdrawal_accepted(ref);
        if (lists_sends_) {
          report.would_cancel_.push_back(ref);
        }
        return;
      case SendOutcome::REJECTED:
        // The broker refused the request, which is an answer: nothing needs reconciling. It is not
        // a withdrawal that happened, and it is not proof the order is working either -- a fill is
        // one of the ordinary reasons a withdrawal is refused. It still spent a request.
        guard_.note_sent(send_instant());
        ++cancels_rejected_;
        report.rejected_cancel_.push_back(RejectedCancel<Tag>{ref, /*by_broker=*/true});
        return;
      case SendOutcome::INDETERMINATE:
        // Marked *and* reported apart from `would_cancel_`. The mark was always here; reporting it
        // as a withdrawal that happened was not right beside it, because the order may still be
        // resting and a caller reading `would_cancel_` would believe it is not.
        ledger_.mark(working->order_.instrument_, "a cancellation request has an unknown outcome");
        // Counted like an acceptance, for the same reason a placement is: the request may well have
        // reached the broker, and a window that assumes it did not is the one that under-counts.
        guard_.note_sent(send_instant());
        ++cancels_indeterminate_;
        report.indeterminate_cancel_.push_back(ref);
        return;
      case SendOutcome::REFUSED_LOCALLY:
        // No `note_sent`, for the reason the placement path gives: nothing was sent, so the broker
        // counted nothing, and a rate limit must never become the reason a later order cannot go.
        // Reported beside the broker's own refusals because what it means for the order is the
        // same -- it was not withdrawn -- while `by_broker_` on the entry says which of the two
        // it was. Not `last_error()`: a later instruction in the same pass clears that.
        ++cancels_rejected_;
        report.rejected_cancel_.push_back(RejectedCancel<Tag>{ref, /*by_broker=*/false});
        return;
      case SendOutcome::UNAVAILABLE:
        // Not reported as a withdrawal that happened, because it did not. A cancellation nobody
        // sent must not read as one the broker has.
        ++instructions_unavailable_;
        report.unavailable_cancel_.push_back(ref);
        return;
    }
  }

  // Plans a weight-sized intent as the target position it states (`strategy::weight_target`).
  //
  // **A resting stop refuses it, and nothing is withdrawn.** Target reconciliation withdraws a
  // resting stop when a trade is needed and waits for the stop's own history before trading, which
  // only a `TargetPosition` in the instruction stream can do (`defer_if_waiting_on_stop`); a weight
  // intent is not one, and an intent has never touched a stop. So a weight on an instrument with a
  // stop resting is refused `STOP_ORDER_RESTING` and the stop stays -- unless the holding already
  // meets it, when nothing is traded or withdrawn at all.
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
      // Met already: nothing to trade, and the stop protects what the weight means to hold, which
      // is `STOP_ORDER_RESTING`'s own rule for a met target. Unlike a target, nothing else on the
      // instrument is withdrawn either.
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

  // Reconciles one queued instruction against the current portfolio.
  //
  // The reference data is borrowed from the context (`find_instrument`) for the duration of the
  // call, as `ReconcileInputs` borrows it in turn, rather than copied: an `Instrument` carries a tick
  // table, and copying one per instruction per bar would pay repeatedly for a value that does not
  // change. Nothing a plan does changes the context's reference data.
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
    // The pass's index of the rows, while it still describes the portfolio; once anything replaced or edited
    // the portfolio, the rest of the pass scans.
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
        // **A weight is a holding, so it is planned as the position it states.** Reconciled as an
        // order it would buy the whole allocation again at every rebalance, which is what
        // `SizeKind::TARGET_WEIGHT` promises it does not do; as a target it is diffed against the
        // position and the working orders, like any target.
        if (strategy::size_kind_is_target(intent->size().kind())) {
          return plan_weight(*intent, inputs);
        }
        return strategy::reconcile(*intent, context_.portfolio(), inputs);
      }
      if constexpr (has_amount_order) {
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

    // Counted per plan rather than per order, and counted even when the plan placed nothing: the
    // figure answers "how often did this run decline to use a band it was holding", which is a fact
    // about the policy. Whether it cost anything is the other counter's question.
    if (band.withheld_) {
      ++price_bands_withheld_;
      mark_withheld_band(plan, *band.withheld_);
    }
    return plan;
  }

  // Records what the broker said about `order`, where the executor can say.
  //
  // Called at the `REJECTED` outcome and nowhere else, which is the only moment the answer is this
  // order's: `SessionExecutor::last_error()` is cleared by the next accepted instruction in the same
  // pass, so reading it later would attribute somebody else's silence to this refusal -- or nothing
  // at all.
  void note_broker_refusal(const strategy::PlannedOrder& order) {
    if constexpr (runner_detail::states_last_error<Executor>::value) {
      const auto& error = executor_.last_error();
      if (!error) {
        // **Cleared, not left alone.** An executor may answer `REJECTED` and state nothing; the
        // counter still moves, and a record kept from an *earlier* refusal would then be handed to
        // the next run as though it described this one -- the wrong instrument under the wrong tag.
        // `SessionExecutor` always states something on this path, so this is about a binding
        // somebody else writes: the contract is "the last refusal, or nothing", never "the last
        // refusal that happened to come with words".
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

  // A band and what its age is measured from; see `set_price_limits`.
  struct DatedBand {
    // The band as the broker published it.
    PriceLimits limits_;
    // When this runner was told about it, which is all an unstamped band has.
    std::chrono::system_clock::time_point received_at_{};
    // Returns the instant the band's age is measured from; see `set_price_limits`.
    //
    // **The exchange's stamp may only make a band look older, never fresher.** It is there to catch
    // a successful fetch of a week-old band, which is an ageing question; a stamp *later* than the
    // moment this process received it answers nothing -- it is two clocks disagreeing, by ordinary
    // skew at best and by a broker's bug at worst -- and taking it at face value would let a band
    // date itself into the future and outlive any stated maximum. Capping it at the receipt instant
    // keeps the case it exists for and gives the other one no purchase, with no invented tolerance
    // for how far apart two clocks may be.
    std::chrono::system_clock::time_point as_of() const noexcept {
      if (!limits_.exchange_time_) {
        return received_at_;
      }
      return *limits_.exchange_time_ < received_at_ ? *limits_.exchange_time_ : received_at_;
    }
  };
  // Which band a plan may use, and which it was denied; see `band_for`.
  struct BandDecision {
    // The band to clamp with, when there is one this runner will stand behind.
    std::optional<PriceLimits> applied_;
    // The band that was held back, when one was, so the decision can be counted.
    std::optional<PriceLimits> withheld_;
  };

  // Returns the band to apply to `id`'s prices, and separately the one that was held back.
  //
  // Exactly one of the two is filled when a band is registered, and neither when none is. The
  // withheld half exists so the decision can be counted and reported: a band silently dropped is
  // the same failure as a band silently applied.
  BandDecision band_for(const InstrumentId& id) const {
    BandDecision decision;
    const auto found = price_limits_.find(id);
    if (found == price_limits_.end()) {
      return decision;
    }
    if (!maximum_price_limits_age_ && !allow_unbounded_price_limits_age_) {
      // No policy stated. Not applied, and deliberately not the same as an absent band: the caller
      // asked for clamping and is getting none, which `price_bands_withheld` reports and a driving
      // loop names in its notes.
      decision.withheld_ = found->second.limits_;
      return decision;
    }
    // **A band dated after the instant it is being aged at is not applied, whatever the policy.**
    // `as_of` can no longer exceed the receipt stamp, so the only way here is a caller moving
    // `set_observed_at` backwards -- reporting day 20, registering a band, then reporting day 10.
    // The subtraction below would then be negative and pass every positive maximum, so a band from
    // the caller's own future would clamp. A duration this runner cannot compute is not an age, and
    // a band whose age is unknown is the case the whole policy exists for.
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

  // Marks the orders in `plan` whose price the band that was **not** applied would have moved.
  //
  // A statement about the planned price, not a prediction about the wire: clamping happens before
  // tick rounding (`reconcile_detail::prepare_price`), so a bound that binds here could in principle
  // round back to the same price. What the flag says is the checkable thing -- this order's price
  // lies outside the withheld band on the side the clamp corrects.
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
  // Placements sent that may have left an order resting; see `placements_at_broker`.
  std::size_t placements_at_broker_{0};
  // Orders sent under a phase the limits did not permit; see `sends_outside_permitted_phase`.
  std::size_t sends_outside_permitted_phase_{0};
  // How old a snapshot may be before a plan derived from it is withheld; see the setter.
  std::optional<std::chrono::nanoseconds> maximum_portfolio_age_;
  // The last wall-clock instant a driving loop reported; see `set_observed_at`.
  std::chrono::system_clock::time_point observed_at_{};
  bool intraday_live_{false};
  std::function<strategy::MarketSession()> session_clock_;
  std::optional<strategy::MarketSession> batch_session_;
  bool closing_pass_{false};
  bool keep_for_phase_{true};
  // The session last reported (`note_session`).
  std::optional<strategy::MarketSession> session_;
  std::function<std::chrono::system_clock::time_point()> wall_clock_;
  // Whether the caller stated this runner may act with no snapshot at all; see the setter.
  bool allow_absent_portfolio_{false};
  // Whether a placement needs a portfolio that has actually been read; see the setter.
  //
  // Defaulted from the executor: a runner that can reach a broker requires it, and one that cannot
  // does not. That is what makes the rule hold for a live runner assembled by hand rather than only
  // for one the binding factories produced.
  bool require_known_portfolio_{runner_detail::sends_to_a_broker<Executor>::value};
  bool probing_sellable_{false};
  strategy::SellableConventionProbe<Tag> sellable_probe_;
  Context context_;
  // Records the first local failure, keeping it rather than overwriting with a later one.
  void note_local_failure(std::string detail) {
    // The *first* reason is kept, not the latest: a storage failure cascades, and the reason the
    // cascade started is the one an operator needs. Taking the hold again would only replace it.
    if (!guard_.halted(strategy::HaltReason::LOCAL_FAILURE)) {
      guard_.halt(strategy::HaltReason::LOCAL_FAILURE, std::move(detail));
    }
  }

  // Makes the executor's own local failure sticky on the runner, if it reported one.
  //
  // Called after every send rather than only after a refusal, because the two are not the same
  // event. A *pre-send* journal write that fails produces `UNAVAILABLE` and nothing was sent. A
  // *terminal* journal write that fails happens after the broker has already answered: the send
  // really did happen, so the outcome passed back stays the broker's, and only this call records
  // that the journal is no longer trustworthy.
  void note_executor_failure(bool refused) {
    const auto failures = executor_journal_failures();
    if (failures > acknowledged_journal_failures_) {
      // A placement's or a cancellation's line may be on disk whole, in part, or not at all.
      note_run_journal_write_failed();
      auto detail = executor_journal_error();
      note_local_failure(detail.empty() ? std::string("the order journal could not be written") : std::move(detail));
      return;
    }
    if (refused && failures == 0) {
      // An executor with no journal behind it can still refuse locally, and it reports no count.
      // Nothing to acknowledge, so a refusal always halts and a resume that does not fix the cause
      // simply halts again on the next send -- which is the truthful outcome.
      note_local_failure("local machinery refused to send");
    }
  }

  // Returns how many journal writes the executor has had fail, or zero when it cannot say.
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

  // Returns what the executor says went wrong, or empty when it reports nothing or cannot.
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
  // The run's cash and own shares, only with `RiskLimits::run_budget_`; a runner that keeps its run in a journal
  // opens it at recovery (`open_run_from`).
  std::optional<RunLedger> run_;
  // What the run's accepted buys commit where no listing keeps them (see `run_pass_inputs`); empty once the sum
  // does not fit, which refuses every later buy.
  std::optional<Decimal64> run_committed_{Decimal64(0, 0)};
  // Whether a replay's queue rows carry the run's open orders (`runner_detail::ReplayAccess::rows_listed`).
  bool run_rows_listed_{false};
  // Whether a report lists the orders and cancellations sent (`runner_detail::ReplayAccess::omit_send_lists`).
  bool lists_sends_{true};
  // The instruments of the run's orders of unknown outcome, while the indeterminacy ledger withholds them.
  std::vector<InstrumentId> run_unknown_;
  std::optional<RunOpening> run_opening_;
  std::optional<RunRecoverySummary> run_recovery_;
  // A resume found an intact journal with no run: nothing is spent or sold, and the journal writes as without a budget.
  bool run_absent_{false};
  // A new run waits while `run_` is the old run, closing: its orders are booked to it, and it spends nothing.
  bool run_closing_{false};
  // The old run's orders whose cancellation was sent, by journal id, so each is sent once per process.
  std::vector<std::string> run_cancels_sent_;
  // Set at a budgeted runner's first failed journal write, for the process's life (`run_writes_closed`).
  bool run_journal_latched_{false};
  // Every ledger-shaped id the journal holds, so a generated one never repeats it.
  std::unordered_set<std::string> run_ids_;
  std::size_t acknowledged_journal_failures_{0};
  std::map<InstrumentId, DatedBand> price_limits_;
  // How old a band may be before it is not applied; see `set_maximum_price_limits_age`.
  std::optional<std::chrono::nanoseconds> maximum_price_limits_age_;
  // Whether the caller stated this runner applies a band of any age; see the setter.
  bool allow_unbounded_price_limits_age_{false};
  // Plans built while a band was held and not applied; see `price_bands_withheld`.
  std::size_t price_bands_withheld_{0};
  // Sent orders a broker refused after a withheld band would have moved them; see the accessor.
  std::size_t unclamped_orders_rejected_{0};
  // Orders nothing sent to a broker while carrying an unclamped price; see the accessor.
  std::size_t unclamped_orders_refused_{0};
  // Instructions that failed by each origin, and refusals a broker made; see the accessors.
  std::size_t orders_unbuildable_{0};
  // @copydoc Runner::orders_unbuildable_
  std::size_t orders_reconcile_withheld_{0};
  // @copydoc Runner::orders_unbuildable_
  std::size_t orders_guard_refused_{0};
  // @copydoc Runner::orders_unbuildable_
  std::size_t orders_binding_refused_{0};
  // @copydoc Runner::orders_unbuildable_
  std::size_t orders_broker_refused_{0};
  // @copydoc Runner::orders_unbuildable_
  std::size_t orders_indeterminate_{0};
  // Withdrawals that failed, by origin; see `cancels_rejected`.
  std::size_t cancels_rejected_{0};
  // @copydoc Runner::cancels_rejected_
  std::size_t cancels_refused_{0};
  // @copydoc Runner::cancels_rejected_
  std::size_t cancels_unresolved_{0};
  // @copydoc Runner::cancels_rejected_
  std::size_t cancels_indeterminate_{0};
  // Plans held back whole, for any of three reasons; see `plans_withheld`.
  std::size_t plans_withheld_{0};
  std::size_t warmup_instructions_discarded_{0};
  // Whether `expect_books` or `allow_undefined_book` was called.
  bool books_stated_{false};
  // Whether `start` has run; see `start`.
  bool started_{false};
  // A stop a deferred target waits on, with the order time its listing showed (if any) to tell it from
  // another day's order under the same number, and its listed time in force.
  struct DeferredStop {
    OrderRef<Tag> ref_;
    std::optional<std::chrono::system_clock::time_point> ordered_at_;
    TimeInForce time_in_force_{TimeInForce::UNKNOWN};
  };
  // One target waiting for a stop's withdrawal, and when a listing first showed the stop gone.
  struct DeferredTarget {
    // The target, exactly as the strategy stated it.
    strategy::TargetPosition target_;
    // The stops it waits on, whose own history rows decide its release.
    std::vector<DeferredStop> stops_;
    // When it was deferred, which bounds the history that can hold those rows.
    std::chrono::system_clock::time_point deferred_at_{};
  };
  // Targets waiting for a stop's withdrawal; see `deferred_targets`.
  std::vector<DeferredTarget> deferred_targets_;

  std::vector<Unconfirmed> unconfirmed_;
  // Serialized mode; see `serialized`.
  static constexpr bool can_serialize = keeps_sent_orders_until_listed && runner_detail::serializes<Executor>::value;
  // Whether a run budget's run can live in this runner's journal; a live budgeted runner needs it.
  static constexpr bool keeps_run_in_journal =
    journals_to_a_broker && can_serialize && runner_detail::can_journal_run<Executor>::value;
  bool overlapping_{false};
  bool recovered_{false};
  std::vector<Boundary> boundaries_;
  std::size_t orders_awaiting_confirmation_{0};
  std::chrono::nanoseconds confirmation_timeout_{std::chrono::minutes(10)};
  std::size_t orders_unconfirmed_timed_out_{0};
  // Targets withheld for want of a trustworthy account, one per instrument; see `retry_retained_targets`.
  // A retained target, and whether it waits for the market phase rather than for the account.
  struct RetainedTarget {
    strategy::TargetPosition target_;
    bool for_phase_{false};
    // Kept because the broker could not be reached: planned again only after a later holdings read.
    std::optional<std::chrono::system_clock::time_point> after_;
    // Kept behind an order it could only withdraw: planned again only once the instrument owes no order.
    bool until_accounted_{false};
  };
  std::vector<RetainedTarget> retained_targets_;
  // An order intent kept for the phase, and the instrument's net holding when it was kept.
  struct KeptIntent {
    std::conditional_t<has_amount_order, runner_detail::OrderOrAmount, strategy::OrderIntent> intent_;
    Decimal64 held_;
    // As for `RetainedTarget::after_`.
    std::optional<std::chrono::system_clock::time_point> after_;
  };
  std::vector<KeptIntent> kept_intents_;
  // The intents `retry_retained_targets` released into the pass in progress.
  std::vector<KeptIntent> releasing_intents_;
  std::size_t kept_intents_dropped_{0};
  // The instructions kept for the phase in the current pass, so each is kept once.
  std::vector<const Queued*> kept_this_pass_;
  // The index of the portfolio's rows for the planning loop of the pass in progress, or null (`settle`), and the
  // context's counts of portfolio replacements and edits when it was built.
  const strategy::PortfolioRows* pass_rows_{nullptr};
  std::uint64_t rows_replacements_{0};
  std::uint64_t rows_edits_{0};
  // True only inside a deferred release's settle, which `plan_withhold_reason` exempts.
  bool releasing_deferred_{false};
  // How many were ever deferred; see `targets_deferred`.
  std::size_t targets_deferred_{0};
  // How many were dropped after a fill; see `deferred_dropped_after_fill`.
  std::size_t deferred_dropped_after_fill_{0};
  // Instructions local machinery was unavailable to send; see the accessor.
  std::size_t instructions_unavailable_{0};
  // What the broker said about the most recent order it refused; see the accessor.
  std::optional<BrokerRefusal> last_broker_refusal_;
  std::optional<strategy::Rejection> last_unbuildable_;
  std::optional<Decimal64> portfolio_value_;
  std::optional<Currency> portfolio_value_currency_;
  strategy::TradeTolerance tolerance_;

  friend struct runner_detail::ReplayAccess;
};

namespace runner_detail {

// How a replay books its executions in a budgeted runner's run (`backtest::Backtester`).
struct ReplayAccess {
  // Whether the runner keeps a run.
  template <typename R>
  static bool has_run(const R& runner) noexcept {
    return runner.run_.has_value();
  }

  // Whether a target waits on a stop's cancellation; `Runner::deferred_targets` copies them.
  template <typename R>
  static bool has_deferred(const R& runner) noexcept {
    return !runner.deferred_targets_.empty();
  }

  // Says the replay's queue rows carry the runner's open orders, so the runner keeps no commitment of its own.
  template <typename R>
  static void rows_listed(R& runner) noexcept {
    runner.run_rows_listed_ = true;
  }

  // Feeds a bar whose series, price and time the replay has already put in the runner's context.
  template <typename R>
  static typename R::Report feed_recorded(R& runner, const strategy::BarEvent& event) {
    runner.refuse_bar_without_books();
    const auto batch = runner.begin_batch();
    return runner.handle_bar(event);
  }

  // Leaves `would_place_` and `would_cancel_` out of the runner's reports, for a caller that reads neither.
  template <typename R>
  static void omit_send_lists(R& runner) noexcept {
    runner.lists_sends_ = false;
  }

  // Books one execution in the runner's run, which must be open; `false` if `RunLedger::book` refuses it.
  template <typename R>
  static bool book(
    R& runner, const InstrumentId& instrument, OrderSide side, const Decimal64& filled, const Money& amount,
    const Decimal64& fee
  ) {
    return runner.run_->book(instrument, side, filled, amount, fee);
  }

  // A copy of the runner's run, if it keeps one, for a replay to book a batch of executions into before any is final.
  template <typename R>
  static std::optional<RunLedger> run_copy(const R& runner) {
    return runner.run_;
  }

  // Replaces the runner's run, which must be open, with a copy `run_copy` returned and the replay booked.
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
