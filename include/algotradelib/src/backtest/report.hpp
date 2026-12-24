#pragma once

#include "./engine.hpp"

#include <algotradelib/analytics>
#include <algotradelib/core>

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace algotradelib {
namespace backtest {

/**
 * @file
 * @brief The backtest report: performance figures, costs, and every assumption and limitation of
 *   the run as a field (`ReportCaveats`).
 */

/** @brief What a replay's figures assumed and did not account for. */
struct ReportCaveats {
  /** @brief Which price a filled limit order was credited. */
  LimitFillPrice limit_fill_{LimitFillPrice::AT_LIMIT};
  /**
   * @brief Every commission rate that charged an execution, with how many it charged.
   *
   * Only rates actually used, not every rate in the schedule. A zero-cost run that traded lists a
   * zero rate.
   */
  std::vector<AppliedRate> applied_rates_;
  /**
   * @brief How many executions were charged a single combined rate (no institution fee split).
   *
   * Nonzero means `Report::commission_paid_` includes the institution fee for those executions and
   * `Report::institution_fees_paid_` is absent.
   */
  std::size_t inclusive_commission_executions_{0};
  /**
   * @brief The venue costs were computed at, as the caller asserted it (a replay cannot observe where
   *   a fill executed).
   *
   * Empty when no scheduled commission policy was used.
   */
  std::optional<VenueKey> asserted_venue_;
  /** @brief The tariff the commission schedule named; empty for a flat model. */
  std::string commission_tariff_;
  /**
   * @brief Whether some cost could not be summed exactly, so the cost totals are incomplete.
   *
   * When set, every scalar cost total is absent and the per-currency totals hold only what could be
   * added. It takes amounts far beyond any real account.
   */
  bool cost_totals_incomplete_{false};
  /** @brief The basis points of slippage applied. */
  Decimal64 slippage_basis_points_;
  /** @brief The ticks of slippage configured; fewer apply where the grid has no further step. */
  int slippage_ticks_{0};

  /**
   * @brief Whether more than one instrument traded: a caution about survivorship bias.
   *
   * A universe built from a broker's current listings omits instruments delisted during the period,
   * which tends to flatter the result. The engine cannot see how the universe was chosen, so this is
   * a proxy that is also set for a hand-picked universe with no such problem. Figures are still
   * computed.
   */
  bool multiple_instruments_{false};

  /** @brief Bars that did not follow their predecessor (see `ReplayClock::contiguous`); gaps are not interpolated. */
  std::size_t gaps_{0};

  /** @brief Orders still queued, unfilled, when the replay ended. */
  std::size_t unfilled_{0};

  /**
   * @brief How many quotes the replay was fed (zero for a bars-only replay).
   *
   * @note An order placed from `on_quote` does not fill against the quote: it fills against a later
   *   bar (a market order at that bar's open), at the earliest the first bar whose period began at or
   *   after the decision, where the engine can tell when a period began. Live, the same order reaches
   *   the broker at once. So a quote-driven strategy's replayed fills can be later, and at a
   *   different price, than its live ones. The same holds for a book (`books_`). Under a `BookFillModel` it fills
   *   against later books instead.
   */
  std::size_t quotes_{0};

  /**
   * @brief How many times a fill was allowed without the engine being able to prove its price came
   *   after the decision.
   *
   * Counted once per queued order per bar considered (the fill model may still decline). It happens
   * when a bar's period start or end is not known exactly: a close-stamped weekly, monthly or yearly
   * bar, or an open-stamped bar of a day or longer, whose end is nominal (every shipped adapter
   * produces those). An open-stamped weekly series whose bars each start at or after the previous
   * bar's nominal end (Monday to Monday) counts nothing; a close-stamped weekly series counts every
   * decision.
   *
   * With bars only (no quotes, books or records), one interval per instrument and non-overlapping periods, the
   * fills were causal whatever this says. See `ReplayResult::unchecked_fill_causality_`.
   */
  std::size_t unchecked_fill_causality_{0};

  /**
   * @brief Always `true` of the bar model (`NextBarFillModel`): fills are never capped by traded volume, and queue
   *   position, market impact and borrow availability are not modelled. A `BookFillModel` caps fills by the levels
   *   shown and the trades fed (`taker_fills_`, `queue_fills_`).
   */
  static constexpr bool volume_ignored = true;

  /**
   * @brief Always `true`: the replay cannot know which venue's tape its bars came from.
   *
   * A KRX-listed stock trades on KRX and NXT, and KIS serves either tape or the consolidated one
   * (`KisConfig::market_tape_`, consolidated by default; older datasets may be KRX only). Bars
   * carry no venue, so a replay's bars and a live run's can legitimately differ.
   */
  static constexpr bool bar_tape_unverified = true;

  /**
   * @brief Always `true`: a replay reports every held share as sellable.
   *
   * Live, the broker's figure can be smaller (unsettled, pledged or locked shares), so a sale a
   * replay allows can be refused live under `RiskLimits::enforce_sellable_quantity_`.
   */
  static constexpr bool sellable_is_whole_holding = true;

  /**
   * @brief Always `true`: a replay's buying power is the ledger's own cash, not a broker's figure.
   *
   * The ledger models no settlement; a broker computes buying power on its own terms, and which way
   * an account differs cannot be known here. With `RiskLimits::enforce_buying_power_` on, the cash
   * is reduced by what the replay's own resting buys commit (at their limit price or the last close).
   */
  static constexpr bool buying_power_is_ledger_cash = true;

  /**
   * @brief Bars whose equity total could not be computed exactly (`ReplayResult::unvalued_bars_`).
   *
   * Under `EquityCurve::PER_BAR` each has no point on the equity curve and the point after it no return,
   * so the return series is shorter than the bar count by at least this much; per period, a period whose last
   * bar is unvalued has no point, and the next point no return. Weight-sized intents on such a bar are
   * rejected for want of a portfolio value.
   */
  std::size_t unvalued_bars_{0};
  /** @brief The period end of the first unvalued bar, if any. */
  std::optional<std::chrono::system_clock::time_point> first_unvalued_;
  /**
   * @brief How many stop-limit orders a bar released, each using the assumed direction (a sell stop
   *   releases when the price falls to the trigger, a buy stop when it rises; brokers do not document
   *   it).
   */
  std::size_t stop_releases_{0};
  /**
   * @brief Fills of stops released inside a bar, which assume the price moved continuously through
   *   the trigger.
   *
   * A price that jumped past both trigger and limit (a halt reopening, a thin book) would instead
   * have left the stop resting.
   */
  std::size_t stop_fills_intrabar_{0};
  /**
   * @brief Limit-type fills whose price was moved to stay within the bar's range and the limit
   *   (see `LimitFillPrice::AT_LIMIT`).
   */
  std::size_t limit_fills_bounded_{0};
  /**
   * @brief The fill model's market-price rule (`NextBarFillModel::with_market_price`), or empty when market orders
   *   took the next bar's open.
   *
   * A rule's price is not checked against the bar it fills against; a rule that trades at the close the strategy
   * decided on is optimistic, since a live order cannot use a close and still trade at it.
   */
  std::string market_price_rule_;
  /** @brief How many fills the market-price rule priced. */
  std::size_t market_fills_by_rule_{0};
  /**
   * @brief Bars that closed with cash below zero in the replay's currency: the replay borrowed, which
   *   the default limits allow.
   *
   * Figures measured over borrowed money are leveraged. Short sale proceeds count as cash, so
   * leverage through shorts is not counted here. See `ReplayResult::overdrawn_bars_`.
   */
  std::size_t overdrawn_bars_{0};
  /** @brief The first bar end at which cash was below zero. */
  std::optional<std::chrono::system_clock::time_point> first_overdrawn_;
  /** @brief The lowest cash an execution left, if it went below zero. */
  std::optional<Money> lowest_cash_;
  /**
   * @brief Executions in a currency other than the equity curve's (`ReplayConfig::currency_`).
   *
   * The curve and every figure measured from it leave these out, and so does the overdraft check above.
   * When this is nonzero and every execution is one of them, `Report::total_return_`, `sharpe_`,
   * `annualized_sharpe_`, `sortino_` and `max_drawdown_` are `math::missing()`: the curve then holds only the
   * opening cash, which would read as a flat result. The opening and closing equity stay the curve's.
   */
  std::size_t other_currency_executions_{0};
  /** @brief When the lowest cash was reached. */
  std::optional<std::chrono::system_clock::time_point> lowest_cash_at_;
  /** @brief The sale tax given to the fill model; absent if none was modelled. */
  std::optional<SellTax> sell_tax_;
  /** @brief `DAY` orders withdrawn unfilled when their session ended, as they would expire live. */
  std::size_t expired_day_orders_{0};
  /**
   * @brief How many books the replay was fed (zero without books).
   *
   * @note A book prices nothing and fills nothing. An order placed from `on_depth` fills against a later bar, the
   *   earliest eligible one being the first whose period began at or after the book, where the engine can tell when
   *   a period began; where it cannot, the engine counts an unchecked decision in `unchecked_fill_causality_` and
   *   lets the fill model consider the bar. A limit may still rest. Live, the same order reaches the broker at once.
   *   Under a `BookFillModel` an order from `on_depth` or `on_quote` fills against later books instead (`book_latency_`).
   */
  std::size_t books_{0};
  /** @brief Under a `BookFillModel`, its order latency: an order arrives this long after its decision. */
  std::optional<std::chrono::system_clock::duration> book_latency_;
  /** @brief Under a `BookFillModel`, its route, given to every order naming no venue. */
  std::optional<Venue> book_route_;
  /**
   * @brief Executions of orders taking from a book's levels, each at its level's price.
   *
   * A new book is taken as the truth: it resets what this replay's takers took, even where it still shows size they
   * took.
   */
  std::size_t taker_fills_{0};
  /**
   * @brief Executions of resting orders by a trade from the other side at their price, after the size shown ahead of
   *   them; each at the order's limit.
   *
   * Cancels are instant, which is optimistic for a strategy that cancels often, and a feed without aggressor sides
   * gives no resting fills at all.
   */
  std::size_t queue_fills_{0};
  /** @brief Executions of resting orders by a trade from the other side strictly through their price, at their limit. */
  std::size_t through_fills_{0};
  /** @brief Executions that left part of their order unfilled. */
  std::size_t partial_fills_{0};
  /**
   * @brief Books not matchable when fed: not marked continuous by the importer, indicative, with no level, or outside
   *   `OPEN`. Each is a gap: nothing fills on its key until a fresh matchable book.
   */
  std::size_t unmatchable_books_{0};
  /** @brief Orders that ended or were left at the end without ever meeting a matchable book. */
  std::size_t orders_without_book_{0};
  /**
   * @brief Executions against a merged tape or under a smart route: a merged book can be crossed by orders that cannot
   *   meet, and one venue's book misses the other's size, so each is an approximation.
   */
  std::size_t approximate_tape_fills_{0};
};

/**
 * @brief The summary of a replay; read `halted_` and `caveats_` before the figures.
 *
 * Unobserved figures follow the `analytics` conventions (`missing()`, `math::undefined()`).
 */
struct Report {
  /** @brief The bars replayed. */
  std::size_t bars_{0};
  /** @brief The executions. */
  std::size_t executions_{0};

  /** @brief Equity at the first recorded point. */
  Decimal64 opening_equity_;
  /** @brief Equity at the last recorded point. */
  Decimal64 closing_equity_;
  /**
   * @brief The total return over the replay, as a fraction; `math::undefined()` when the opening equity is
   *   zero or negative (a replay may start with negative cash), `math::missing()` when every execution was
   *   in another currency than the curve's (`ReportCaveats::other_currency_executions_`).
   */
  math::Scalar total_return_{0};

  /**
   * @brief The per-period Sharpe ratio; see `analytics::sharpe`.
   *
   * `math::undefined()` when equity was zero or negative at any point but the last: the periods that
   * follow have no return, and a ratio over the rest would describe a run that did not happen.
   */
  math::Scalar sharpe_{0};
  /**
   * @brief The annualized Sharpe ratio; `missing()` unless a period count was given to `summarize`.
   *
   * With a period count, undefined whenever `sharpe_` is.
   */
  math::Scalar annualized_sharpe_{0};
  /**
   * @brief The per-period Sortino ratio; see `analytics::sortino`.
   *
   * `math::undefined()` when equity was zero or negative at any point but the last, as `sharpe_`.
   */
  math::Scalar sortino_{0};
  /** @brief The worst peak-to-trough decline of equity, as a non-negative fraction. */
  math::Scalar max_drawdown_{0};
  /**
   * @brief One-way turnover summed over the replay, as a fraction of equity.
   *
   * `missing()` when any execution was in a currency other than the equity curve's (whatever the opening
   * equity), and otherwise `math::undefined()` when the opening equity is zero or negative.
   */
  math::Scalar total_turnover_{0};

  /**
   * @brief Commission paid.
   *
   * Includes the institution fee for executions charged a combined rate
   * (`ReportCaveats::inclusive_commission_executions_`). Absent when nothing executed, when the
   * executions span currencies (see `commission_by_currency_`), or when a sum did not fit.
   */
  std::optional<Decimal64> commission_paid_;
  /** @brief Commission paid per currency. */
  std::vector<Money> commission_by_currency_;
  /**
   * @brief Institution fees (유관기관제비용) paid.
   *
   * Absent unless every execution's rate split the fee out; also under the same currency rule as
   * `commission_paid_`.
   */
  std::optional<Decimal64> institution_fees_paid_;
  /**
   * @brief Institution fees per currency.
   *
   * Partial when `ReportCaveats::inclusive_commission_executions_` is nonzero: it covers only the
   * executions whose rate split the fee.
   */
  std::vector<Money> institution_by_currency_;
  /**
   * @brief Slippage given up, in money.
   *
   * Absent when nothing executed, the executions span currencies, or a sum did not fit; see
   * `slippage_by_currency_`.
   */
  std::optional<Decimal64> slippage_paid_;
  /** @brief Slippage given up per currency. */
  std::vector<Money> slippage_by_currency_;

  /** @brief Instructions not placed: reconciliation could not build them, or the replay cannot model them (`BINDING_REFUSED`). */
  std::size_t rejected_{0};
  /** @brief Instructions a risk guard refused. */
  std::size_t refused_{0};

  /**
   * @brief Why the replay stopped early, if it did; read this before any figure.
   *
   * Set when an execution could not be costed, the ledger could not record one, or positions could
   * not be marked at a bar's close (`mark_not_representable`). The figures cover the bars up to that
   * point; the halting bar is counted in `bars_`, and fills settled on it before the refusal are
   * included. Nothing ran after the refusal, and `on_stop` was not called.
   */
  std::optional<BrokerError> halted_;
  /** @brief Orders cleared from the queue by a halt (unlike `ReportCaveats::unfilled_`). */
  std::size_t aborted_{0};

  /** @brief What this run assumed and did not model. */
  ReportCaveats caveats_;
  /**
   * @brief Sale tax paid.
   *
   * Absent when no tax was modelled (which is not a tax of zero), nothing executed in the taxed
   * market, the executions in the taxed market span currencies, or a sum did not fit. Untaxed
   * executions in other currencies do not affect it.
   */
  std::optional<Decimal64> tax_paid_;
  /** @brief Sale tax paid per currency, over executions in the taxed market. */
  std::vector<Money> tax_by_currency_;
};

namespace report_detail {

// `summarize`, also handing back the curve's levels and returns as the columns the metrics take (both empty
// for an empty curve), so `measure_input` keeps them without a second pass.
inline Report summarize(
  const ReplayResult& result, const NextBarFillModel& fills, std::optional<math::Scalar> periods_per_year,
  math::Scalar risk_free, math::Vector& levels, math::Vector& returns
) {
  Report report;
  report.bars_ = result.bars_;
  report.executions_ = result.executions_.size();
  report.rejected_ = result.rejected_.size();
  report.refused_ = result.refused_.size();

  report.caveats_.limit_fill_ = fills.limit_price();
  report.halted_ = result.halted_;
  report.aborted_ = result.aborted_;
  if (fills.commission().is_scheduled()) {
    report.caveats_.asserted_venue_ = fills.commission().asserted_venue();
  }
  report.caveats_.commission_tariff_ = std::string(fills.commission().tariff());
  report.caveats_.slippage_basis_points_ = fills.slippage().basis_points_;
  report.caveats_.slippage_ticks_ = fills.slippage().ticks_;
  report.caveats_.gaps_ = result.gaps_;
  report.caveats_.unfilled_ = result.unfilled_;
  report.caveats_.stop_releases_ = result.stop_releases_;
  report.caveats_.stop_fills_intrabar_ = result.stop_fills_intrabar_;
  report.caveats_.limit_fills_bounded_ = result.limit_fills_bounded_;
  report.caveats_.market_price_rule_ = result.market_price_rule_;
  report.caveats_.market_fills_by_rule_ = result.market_fills_by_rule_;
  report.caveats_.quotes_ = result.quotes_;
  report.caveats_.unchecked_fill_causality_ = result.unchecked_fill_causality_;
  report.caveats_.unvalued_bars_ = result.unvalued_bars_;
  report.caveats_.first_unvalued_ = result.first_unvalued_;
  report.caveats_.overdrawn_bars_ = result.overdrawn_bars_;
  report.caveats_.first_overdrawn_ = result.first_overdrawn_;
  report.caveats_.lowest_cash_ = result.lowest_cash_;
  report.caveats_.lowest_cash_at_ = result.lowest_cash_at_;
  report.caveats_.expired_day_orders_ = result.expired_day_orders_;
  report.caveats_.books_ = result.books_;
  report.caveats_.book_latency_ = result.book_latency_;
  report.caveats_.book_route_ = result.book_route_;
  report.caveats_.taker_fills_ = result.taker_fills_;
  report.caveats_.queue_fills_ = result.queue_fills_;
  report.caveats_.through_fills_ = result.through_fills_;
  report.caveats_.partial_fills_ = result.partial_fills_;
  report.caveats_.unmatchable_books_ = result.unmatchable_books_;
  report.caveats_.orders_without_book_ = result.orders_without_book_;
  report.caveats_.approximate_tape_fills_ = result.approximate_tape_fills_;

  // Costs summed exactly, because they are money -- and **per currency**, because a replay whose
  // instruments span markets would otherwise have won added to dollars to make one scalar.
  // Checked, and a refusal is recorded rather than swallowed: leaving the previous total in place
  // and carrying on produced a plausible figure that was short by an unknown amount, which is the
  // one outcome every exact-decimal path here exists to prevent. Two individually representable
  // commissions whose sum does not fit is enough to reach it, and a probe did.
  bool costs_fit = true;
  const auto accumulate = [&costs_fit](std::vector<Money>& totals, const Money& amount) {
    for (auto& held : totals) {
      if (held.currency_ == amount.currency_) {
        const auto sum = decimal_add(held.amount_, amount.amount_);
        if (!sum) {
          costs_fit = false;
          return;
        }
        held.amount_ = *sum;
        return;
      }
    }
    totals.push_back(amount);
  };

  for (const auto& execution : result.executions_) {
    accumulate(report.commission_by_currency_, Money{execution.commission_, execution.currency_});
    if (execution.institution_fee_) {
      accumulate(report.institution_by_currency_, Money{*execution.institution_fee_, execution.currency_});
    } else {
      // The rate stated one figure, so this execution's commission is inclusive and the split total
      // below cannot be completed. Counted rather than approximated.
      ++report.caveats_.inclusive_commission_executions_;
    }
    // The rate that charged it, collapsed so an unchanged rate is one row with a count rather than
    // one row per fill. Accumulated here, from the executions the ledger accepted, rather than from
    // the schedule: a row the replay never used is not a rate this run applied.
    bool counted = false;
    for (auto& applied : report.caveats_.applied_rates_) {
      if (applied == execution.applied_) {
        ++applied.executions_;
        counted = true;
        break;
      }
    }
    if (!counted) {
      auto entry = execution.applied_;
      entry.executions_ = 1;
      report.caveats_.applied_rates_.push_back(std::move(entry));
    }
    // The tax, totalled per currency, over the executions in the market it was stated for: another
    // market's fills pay none by construction, and counting them would add a zero row in their
    // currency and cost a single-currency total its scalar.
    if (fills.sell_tax() && execution.fill_.instrument_.country_ == fills.sell_tax()->country_) {
      accumulate(report.tax_by_currency_, Money{execution.tax_, execution.currency_});
    }
    // Slippage is a per-share price difference, so its cost is that times the quantity -- and it
    // is totalled per currency like every other cost, because a replay can hold fills in more
    // than one and adding them would produce a figure denominated in nothing.
    if (const auto cost = decimal_multiply(execution.slippage_, execution.fill_.quantity_)) {
      accumulate(report.slippage_by_currency_, Money{*cost, execution.currency_});
    } else {
      costs_fit = false;
    }
    if (!(execution.fill_.instrument_ == result.executions_.front().fill_.instrument_)) {
      report.caveats_.multiple_instruments_ = true;
    }
  }
  report.caveats_.cost_totals_incomplete_ = !costs_fit;
  // A scalar is stated only where one can be true: one currency, something executed, and every
  // addition representable. On a mixed-currency replay the per-currency vectors are the whole
  // answer, and on an arithmetic refusal nothing is stated at all rather than a figure short by an
  // amount nobody can name.
  if (costs_fit && report.commission_by_currency_.size() == 1) {
    report.commission_paid_ = report.commission_by_currency_.front().amount_;
  }
  // Present only when every charged rate split the two components, so the total is complete rather
  // than a sum over the subset that happened to state one.
  if (
    costs_fit && report.caveats_.inclusive_commission_executions_ == 0 && report.institution_by_currency_.size() == 1
  ) {
    report.institution_fees_paid_ = report.institution_by_currency_.front().amount_;
  }
  if (costs_fit && report.slippage_by_currency_.size() == 1) {
    report.slippage_paid_ = report.slippage_by_currency_.front().amount_;
  }
  report.caveats_.sell_tax_ = fills.sell_tax();
  if (fills.sell_tax() && costs_fit && report.tax_by_currency_.size() == 1) {
    report.tax_paid_ = report.tax_by_currency_.front().amount_;
  }
  for (const auto& execution : result.executions_) {
    if (!(execution.currency_ == result.currency_)) {
      ++report.caveats_.other_currency_executions_;
    }
  }

  if (result.equity_.empty()) {
    // Nothing to measure. Every figure stays unobserved rather than becoming zero, which would read as
    // a flat result rather than as an absent one.
    report.total_return_ = math::missing();
    report.sharpe_ = math::missing();
    report.annualized_sharpe_ = math::missing();
    report.sortino_ = math::missing();
    report.max_drawdown_ = math::missing();
    report.total_turnover_ = math::missing();
    return report;
  }

  report.opening_equity_ = result.equity_.front().equity_;
  report.closing_equity_ = result.equity_.back().equity_;

  // The returns and the equity curve, as the columns the metrics take.
  returns.resize(static_cast<math::Index>(result.equity_.size()));
  levels.resize(static_cast<math::Index>(result.equity_.size()));
  for (std::size_t at = 0; at < result.equity_.size(); ++at) {
    returns[static_cast<math::Index>(at)] = result.equity_[at].period_return_;
    levels[static_cast<math::Index>(at)] = analytics::to_scalar(result.equity_[at].equity_);
  }

  // From a negative opening the ratio's sign reverses (a replay may start with negative cash), so a
  // non-positive opening has no return and no turnover, as a zero one has none.
  const auto opening = analytics::to_scalar(report.opening_equity_);
  report.total_return_ = !(opening > math::Scalar{0}) ?
    math::undefined() :
    analytics::to_scalar(report.closing_equity_) / opening - math::Scalar{1};

  report.sharpe_ = analytics::sharpe(returns, risk_free);
  report.sortino_ = analytics::sortino(returns, risk_free);
  // Equity at or below zero before the end leaves the periods after it without a return
  // (`EquityPoint::period_return_`), so no ratio describes the run.
  for (std::size_t at = 0; at + 1 < result.equity_.size(); ++at) {
    if (result.equity_[at].equity_.coefficient() <= 0) {
      report.sharpe_ = math::undefined();
      report.sortino_ = math::undefined();
      break;
    }
  }
  report.max_drawdown_ = analytics::max_drawdown(levels).magnitude_;

  report.annualized_sharpe_ =
    periods_per_year ? analytics::annualize_ratio(report.sharpe_, *periods_per_year) : math::missing();

  // Every trade outside the curve: it holds only the opening cash, and its figures describe no trading.
  const auto outside = report.caveats_.other_currency_executions_;
  if (outside > 0 && outside == result.executions_.size()) {
    report.total_return_ = math::missing();
    report.sharpe_ = math::missing();
    report.annualized_sharpe_ = math::missing();
    report.sortino_ = math::missing();
    report.max_drawdown_ = math::missing();
  }

  // Turnover from the executions rather than from a weight matrix, because a replay knows what it
  // actually traded. One-way: the fraction of equity that changed hands.
  // Same money on both sides, or no figure at all.
  report.total_turnover_ = !(opening > math::Scalar{0}) ? math::undefined() : math::Scalar{0};
  if (outside > 0) {
    report.total_turnover_ = math::missing();
  }
  if (math::observed(report.total_turnover_)) {
    for (const auto& execution : result.executions_) {
      const auto traded = decimal_multiply(execution.fill_.quantity_, execution.fill_.price_);
      if (traded) {
        report.total_turnover_ += analytics::to_scalar(*traded) / opening;
      }
    }
  }

  return report;
}

} // namespace report_detail

/**
 * @brief Counts the periods a year an equity curve holds: its points less one, over the years of 365.25 days between
 *   its first and last point.
 *
 * A curve shorter than a year extrapolates its own rate.
 * @param curve The curve, in time order (`ReplayResult::equity_`).
 * @return The count, or `std::nullopt` with fewer than two points or no time between them.
 */
inline std::optional<math::Scalar> counted_periods_per_year(const std::vector<EquityPoint>& curve) {
  if (curve.size() < 2) {
    return std::nullopt;
  }
  using Clock = std::chrono::system_clock;
  const auto first = curve.front().at_.time_since_epoch().count();
  const auto last = curve.back().at_.time_since_epoch().count();
  if (!(first < last)) {
    return std::nullopt;
  }
  // Unsigned, so that a long span does not overflow.
  const auto ticks = static_cast<std::uint64_t>(last) - static_cast<std::uint64_t>(first);
  const auto span = static_cast<math::Scalar>(ticks) * Clock::period::num / Clock::period::den;
  return static_cast<math::Scalar>(curve.size() - 1) / (span / (365.25 * 86400));
}

/**
 * @brief Summarizes a replay into a `Report`.
 *
 * @param result The replay's result.
 * @param fills The fill model the replay used, so the report states its costs and assumptions.
 * @param periods_per_year Periods in a year, for the annualized Sharpe ratio (see
 *   `backtest::periods_per_year` and `counted_periods_per_year`); absent leaves it `missing()`.
 * @param risk_free The risk-free rate per period, in the units of the returns.
 * @return The report.
 * @throws std::invalid_argument if `periods_per_year` is given, not positive, and the equity curve
 *   is not empty.
 */
inline Report summarize(
  const ReplayResult& result, const NextBarFillModel& fills,
  std::optional<math::Scalar> periods_per_year = std::nullopt, math::Scalar risk_free = math::Scalar{0}
) {
  math::Vector levels;
  math::Vector returns;
  return report_detail::summarize(result, fills, periods_per_year, risk_free, levels, returns);
}

/**
 * @brief Summarizes a replay made with a book fill model into a `Report`.
 *
 * As `summarize(const ReplayResult&, const NextBarFillModel&, ...)`, with the costs of `fills.costs()`;
 * `ReportCaveats::limit_fill_` reads `AT_LIMIT`, since takers trade at the levels' prices and resting orders at their
 * limits.
 *
 * @param result The replay's result.
 * @param fills The book fill model the replay used.
 * @param periods_per_year Periods in a year, for the annualized Sharpe ratio; absent leaves it `missing()`.
 * @param risk_free The risk-free rate per period, in the units of the returns.
 * @return The report.
 * @throws std::invalid_argument if `periods_per_year` is given, not positive, and the equity curve is not empty.
 */
inline Report summarize(
  const ReplayResult& result, const BookFillModel& fills, std::optional<math::Scalar> periods_per_year = std::nullopt,
  math::Scalar risk_free = math::Scalar{0}
) {
  auto report = summarize(result, fills.costs(), periods_per_year, risk_free);
  report.caveats_.limit_fill_ = LimitFillPrice::AT_LIMIT;
  return report;
}

/**
 * @brief What a measure of a finished replay reads: the replay, its report, and its equity curve's levels and
 *   returns as the columns `analytics::sharpe`, `analytics::sortino` and `analytics::max_drawdown` take.
 *
 * Built by `measure_input` after the replay, never during it. It borrows the replay: `result_` refers to the
 * `ReplayResult` it was built from, so it must not outlive that result (for `Backtester::result()`, the
 * engine). Nothing checks this. The deleted overload refuses only a temporary `ReplayResult` itself; an input
 * built from `make_engine().result()`, or returned past its result, still dangles.
 *
 * The levels and returns are copies, because the curve keeps each equity as an exact decimal inside a point.
 */
struct MeasureInput {
  /** @brief The replay: its curve (each point's time in `equity_[i].at_`), its executions and its counts. */
  const ReplayResult& result_;
  /** @brief `summarize` of the replay, with every built-in figure, `halted_` and the caveats. */
  Report report_;
  /** @brief Each curve point's equity, in order. */
  math::Vector levels_;
  /**
   * @brief Each curve point's period return, in order; `missing()` where the curve leaves it undefined
   *   (see `EquityPoint::period_return_`), which every analytics reduction skips.
   */
  math::Vector returns_;
  /** @brief The periods per year given to `measure_input`, or `missing()` when none was given. */
  math::Scalar periods_per_year_;
};

/**
 * @brief Builds the input a measure reads from a finished replay, calling `summarize` once.
 *
 * Does not throw for an empty curve or a halted replay: the levels and returns are then empty or end at the
 * halt, as the report's figures do. A measure computing its own ratio applies the report's rule for equity at
 * or below zero by reading `math::is_undefined(report_.sharpe_)`.
 *
 * @param result The replay's result; it must outlive the input (see `MeasureInput`).
 * @param fills The fill model the replay used.
 * @param periods_per_year Periods in a year, as for `summarize`.
 * @return The input.
 * @throws std::invalid_argument if `periods_per_year` is given, not positive, and the equity curve is not
 *   empty.
 */
inline MeasureInput measure_input(
  const ReplayResult& result, const NextBarFillModel& fills, std::optional<math::Scalar> periods_per_year = std::nullopt
) {
  math::Vector levels;
  math::Vector returns;
  auto report = report_detail::summarize(result, fills, periods_per_year, math::Scalar{0}, levels, returns);
  return MeasureInput{
    result, std::move(report), std::move(levels), std::move(returns),
    periods_per_year ? *periods_per_year : math::missing()
  };
}

/**
 * @brief Refused: the input would refer to a temporary result that is gone before the input is read.
 * @return Nothing; it does not compile.
 */
MeasureInput measure_input(
  const ReplayResult&&, const NextBarFillModel&, std::optional<math::Scalar> = std::nullopt
) = delete;

/**
 * @brief Builds the input a measure reads from a finished replay made with a book fill model; see
 *   `measure_input(const ReplayResult&, const NextBarFillModel&, std::optional<math::Scalar>)`.
 *
 * @param result The replay's result; it must outlive the input (see `MeasureInput`).
 * @param fills The book fill model the replay used.
 * @param periods_per_year Periods in a year, as for `summarize`.
 * @return The input, whose report reads `ReportCaveats::limit_fill_` as `AT_LIMIT`.
 * @throws std::invalid_argument if `periods_per_year` is given, not positive, and the equity curve is not empty.
 */
inline MeasureInput measure_input(
  const ReplayResult& result, const BookFillModel& fills, std::optional<math::Scalar> periods_per_year = std::nullopt
) {
  auto input = measure_input(result, fills.costs(), periods_per_year);
  input.report_.caveats_.limit_fill_ = LimitFillPrice::AT_LIMIT;
  return input;
}

/**
 * @brief Refused: the input would refer to a temporary result that is gone before the input is read.
 * @return Nothing; it does not compile.
 */
MeasureInput measure_input(
  const ReplayResult&&, const BookFillModel&, std::optional<math::Scalar> = std::nullopt
) = delete;

/**
 * @brief Chains test replays into one result, so `summarize` and `measure_input` give the chain's figures.
 *
 * The chain is a synthetic account reset to the previous fold's close at each boundary, not a continuously held
 * portfolio. Each later fold's curve is scaled so its first point is the close so far, each point a decimal of
 * fifteen significant digits (a relative error near 1e-15 at each boundary, compounding over the folds) where a
 * decimal's 255 places hold them; a level nearer the 255th place keeps fewer digits and can be far less accurate,
 * but a nonzero level is never rounded to zero. Returns are kept as recorded, and a fold's first point carries none.
 * Executions, rejections and refusals are concatenated and counts summed; each `first_*` instant and the
 * market-price rule come from the first fold that has one, and `lowest_cash_` is the lowest over the folds, each in
 * its own capital. `summarize` measures turnover against fold 0's opening equity. The folds should share one fill
 * model and one `ReplayConfig` but for `trade_from_`; this is not checked, except that folds made with a
 * `BookFillModel` must share its latency and route.
 *
 * @param results The test replays, in order.
 * @return The chained result.
 * @throws std::invalid_argument if `results` is empty or holds a null pointer, a halted result, one with no curve
 *   point or one in another currency, or one whose book latency or route differs from the first fold's; if a fold
 *   does not start after the previous one ends, its first equity or
 *   the close it follows is not positive, or a scaled equity does not fit a decimal (too large, or nonzero and
 *   zero once rounded to 255 places).
 */
inline ReplayResult chain_results(const std::vector<const ReplayResult*>& results) {
  if (results.empty()) {
    throw std::invalid_argument("chain_results needs a result");
  }
  ReplayResult out;
  for (std::size_t f = 0; f < results.size(); ++f) {
    const ReplayResult* fold = results[f];
    const auto refused = "chain_results: fold " + std::to_string(f) + " ";
    if (fold == nullptr || fold->halted_ || fold->equity_.empty()) {
      throw std::invalid_argument(refused + "is null, halted, or has no curve point");
    }
    if (f == 0) {
      out.currency_ = fold->currency_;
      out.equity_ = fold->equity_;
      out.book_latency_ = fold->book_latency_;
      out.book_route_ = fold->book_route_;
    } else {
      if (fold->book_latency_ != out.book_latency_ || fold->book_route_ != out.book_route_) {
        throw std::invalid_argument(refused + "has another book latency or route than the first fold");
      }
      const auto close = out.equity_.back();
      const auto& first = fold->equity_.front();
      const auto from = analytics::to_scalar(first.equity_);
      const auto to = analytics::to_scalar(close.equity_);
      const bool capital = first.equity_.coefficient() > 0 && close.equity_.coefficient() > 0;
      if (!(fold->currency_ == out.currency_) || !(close.at_ < first.at_) || !capital) {
        throw std::invalid_argument(refused + "differs in currency, overlaps the previous one, or follows no capital");
      }
      for (std::size_t at = 0; at < fold->equity_.size(); ++at) {
        auto point = fold->equity_[at];
        const auto value = analytics::to_scalar(point.equity_) * (to / from);
        // As many places as fifteen significant digits need (`to_decimal` multiplies by ten as often), up to 255.
        std::uint8_t places = 0;
        for (auto magnitude = std::abs(value); magnitude != 0 && magnitude < 1e15 && places < 255; ++places) {
          magnitude *= 10;
        }
        const auto scaled = at == 0 ? std::optional<Decimal64>(close.equity_) : analytics::to_decimal(value, places);
        // Nonzero is read from the decimal, not `value`: the scale is positive, and the product can underflow to 0.
        if (!scaled || (point.equity_.coefficient() != 0 && scaled->coefficient() == 0)) {
          throw std::invalid_argument(refused + "has an equity that does not fit a decimal once scaled");
        }
        point.equity_ = *scaled;
        point.period_return_ = at == 0 ? math::missing() : point.period_return_;
        out.equity_.push_back(point);
      }
    }
    out.executions_.insert(out.executions_.end(), fold->executions_.begin(), fold->executions_.end());
    out.rejected_.insert(out.rejected_.end(), fold->rejected_.begin(), fold->rejected_.end());
    out.refused_.insert(out.refused_.end(), fold->refused_.begin(), fold->refused_.end());
    for (
      auto [total, count] : std::initializer_list<std::pair<std::size_t*, std::size_t>>{
        {&out.gaps_, fold->gaps_}, {&out.bars_, fold->bars_}, {&out.unfilled_, fold->unfilled_},
        {&out.aborted_, fold->aborted_}, {&out.quotes_, fold->quotes_}, {&out.records_, fold->records_},
        {&out.unchecked_fill_causality_, fold->unchecked_fill_causality_}, {&out.unvalued_bars_, fold->unvalued_bars_},
        {&out.stop_releases_, fold->stop_releases_}, {&out.stop_fills_intrabar_, fold->stop_fills_intrabar_},
        {&out.limit_fills_bounded_, fold->limit_fills_bounded_},
        {&out.market_fills_by_rule_, fold->market_fills_by_rule_}, {&out.overdrawn_bars_, fold->overdrawn_bars_},
        {&out.expired_day_orders_, fold->expired_day_orders_}, {&out.history_bars_, fold->history_bars_},
        {&out.books_, fold->books_}, {&out.taker_fills_, fold->taker_fills_}, {&out.queue_fills_, fold->queue_fills_},
        {&out.through_fills_, fold->through_fills_}, {&out.partial_fills_, fold->partial_fills_},
        {&out.unmatchable_books_, fold->unmatchable_books_}, {&out.orders_without_book_, fold->orders_without_book_},
        {&out.approximate_tape_fills_, fold->approximate_tape_fills_}
      }
    ) {
      *total += count;
    }
    out.first_unvalued_ = out.first_unvalued_ ? out.first_unvalued_ : fold->first_unvalued_;
    out.first_overdrawn_ = out.first_overdrawn_ ? out.first_overdrawn_ : fold->first_overdrawn_;
    out.market_price_rule_ = out.market_price_rule_.empty() ? fold->market_price_rule_ : out.market_price_rule_;
    if (
      fold->lowest_cash_ && (!out.lowest_cash_ || decimal_less(fold->lowest_cash_->amount_, out.lowest_cash_->amount_))
    ) {
      out.lowest_cash_ = fold->lowest_cash_;
      out.lowest_cash_at_ = fold->lowest_cash_at_;
    }
  }
  return out;
}

} // namespace backtest
} // namespace algotradelib
