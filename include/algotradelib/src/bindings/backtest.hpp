#pragma once

#include "./fills.hpp"
#include "./series.hpp"
#include "./views.hpp"

#include "../backtest/engine.hpp"
#include "../backtest/fill.hpp"
#include "../backtest/report.hpp"
#include "../core/market_data.hpp"
#include "../core/types.hpp"
#include "../strategy/event.hpp"
#include "../strategy/reconcile.hpp"
#include "../strategy/risk.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <queue>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace algotradelib {
namespace bindings {

/** @brief What a replay produced, in plain types: columns for its rows, and NaN for a figure it does not have. */
struct Result {
  /** @brief Bars replayed. */
  std::size_t bars_{0};
  /** @brief The currency of every amount. */
  std::string currency_;
  /** @brief When each fill happened, ns since the epoch (UTC). */
  std::vector<std::int64_t> fill_time_;
  /** @brief Each fill's symbol. */
  std::vector<std::string> fill_symbol_;
  /** @brief `buy` or `sell`. */
  std::vector<std::string> fill_side_;
  /** @brief The id of the order that filled. */
  std::vector<std::string> fill_order_id_;
  /** @brief That order's tag. */
  std::vector<std::string> fill_tag_;
  /** @brief Each fill's quantity. */
  std::vector<double> fill_quantity_;
  /** @brief Each fill's price, slippage included. */
  std::vector<double> fill_price_;
  /** @brief Each fill's commission. */
  std::vector<double> fill_commission_;
  /** @brief Each fill's tax. */
  std::vector<double> fill_tax_;
  /** @brief The price per share each fill gave up. */
  std::vector<double> fill_slippage_;
  /** @brief The time of each point of the equity curve, ns since the epoch (UTC). */
  std::vector<std::int64_t> equity_time_;
  /** @brief The equity at each point. */
  std::vector<double> equity_;
  /** @brief The return since the point before. */
  std::vector<double> period_return_;
  /** @brief The first equity, as exact text; empty without a point. */
  std::string opening_equity_;
  /** @brief The last equity, as exact text; empty without a point. */
  std::string closing_equity_;
  /** @brief Why the replay stopped early; none: it did not. */
  std::optional<std::string> halted_;
  /** @brief The return over the run. */
  double total_return_{NAN};
  /** @brief The Sharpe ratio per period. */
  double sharpe_{NAN};
  /** @brief `sharpe_` times the square root of `periods_per_year_`. */
  double annualized_sharpe_{NAN};
  /** @brief The largest fall from a peak, as a fraction. */
  double max_drawdown_{NAN};
  /** @brief The Sortino ratio per period. */
  double sortino_{NAN};
  /** @brief Everything traded, over the opening equity. */
  double turnover_{NAN};
  /** @brief The commissions' total. */
  double commission_paid_{NAN};
  /** @brief The taxes' total. */
  double tax_paid_{NAN};
  /** @brief The slippage's total. */
  double slippage_paid_{NAN};
  /** @brief The symbols of targets that gave no order. */
  std::vector<std::string> rejected_symbol_;
  /** @brief Why each gave none. */
  std::vector<std::string> rejected_reason_;
  /** @brief The symbols of orders a limit refused. */
  std::vector<std::string> refused_symbol_;
  /** @brief Why each was refused. */
  std::vector<std::string> refused_reason_;
  /** @brief The limit each met. */
  std::vector<double> refused_limit_;
  /** @brief The value each attempted. */
  std::vector<double> refused_attempted_;
  /** @brief Orders still waiting at the end. */
  std::size_t unfilled_{0};
  /** @brief Bars that did not follow the bar before them. */
  std::size_t gaps_{0};
  /** @brief Bars whose equity could not be computed exactly. */
  std::size_t unvalued_bars_{0};
  /** @brief Orders a halt cleared. */
  std::size_t aborted_{0};
  /** @brief Bars that ended with cash below zero. */
  std::size_t overdrawn_bars_{0};
  /** @brief Fill decisions that could not be checked against the time of their bar. */
  std::size_t unchecked_fill_causality_{0};
  /** @brief The lowest cash below zero. */
  double lowest_cash_{NAN};
  /** @brief The market-price rule if not the default. */
  std::string market_price_rule_;
  /** @brief The fills that rule priced. */
  std::size_t market_fills_by_rule_{0};
  /** @brief Orders that expired with their session. */
  std::size_t expired_day_orders_{0};
  /** @brief Whether more than one symbol traded. */
  bool multiple_instruments_{false};
  /** @brief Whether a cost could not be summed. */
  bool cost_totals_incomplete_{false};
  /** @brief `ReportCaveats::volume_ignored`. */
  bool volume_ignored_{false};
  /** @brief `ReportCaveats::bar_tape_unverified`. */
  bool bar_tape_unverified_{false};
  /** @brief `ReportCaveats::sellable_is_whole_holding`. */
  bool sellable_is_whole_holding_{false};
  /** @brief `ReportCaveats::buying_power_is_ledger_cash`. */
  bool buying_power_is_ledger_cash_{false};
  /** @brief The periods in a year, given or counted. */
  double periods_per_year_{NAN};
};

/** @brief Converts a decimal there may be. @param value The decimal. @return The nearest double, or NaN for none. */
inline double to_double_or_nan(const std::optional<Decimal64>& value) {
  return value ? to_double(*value) : NAN;
}

/** @brief Bars in the order they are to be fed. */
struct Block {
  /** @brief Each bar's index into the replay's symbols. */
  std::vector<std::size_t> symbol_;
  /** @brief The bars. */
  std::vector<algotradelib::Bar> bars_;
  /** @brief `bar_period_end` of each bar. */
  std::vector<TimePoint> ends_;
};

/**
 * @brief Reads a finished replay.
 * @param engine The `backtest::Backtester`.
 * @param periods_per_year The periods in a year; none: counted from the equity curve.
 * @return The result, without its currency.
 */
template <class Engine>
Result result_of(const Engine& engine, std::optional<double> periods_per_year) {
  Result out;
  const auto& result = engine.result();
  out.bars_ = result.bars_;
  for (
    auto* column : {&out.fill_quantity_, &out.fill_price_, &out.fill_commission_, &out.fill_tax_, &out.fill_slippage_}
  ) {
    column->reserve(result.executions_.size());
  }
  out.fill_time_.reserve(result.executions_.size());
  out.fill_symbol_.reserve(result.executions_.size());
  out.fill_side_.reserve(result.executions_.size());
  out.fill_order_id_.reserve(result.executions_.size());
  out.fill_tag_.reserve(result.executions_.size());
  for (const auto& execution : result.executions_) {
    const auto& fill = execution.fill_;
    out.fill_time_.push_back(to_ns(fill.at_));
    out.fill_symbol_.push_back(fill.instrument_.symbol_);
    out.fill_side_.push_back(fill.side_ == OrderSide::BUY ? "buy" : "sell");
    out.fill_order_id_.push_back(fill.order_id_);
    out.fill_tag_.push_back(fill.tag_);
    out.fill_quantity_.push_back(to_double(fill.quantity_));
    out.fill_price_.push_back(to_double(fill.price_));
    out.fill_commission_.push_back(to_double(execution.commission_));
    out.fill_tax_.push_back(to_double(execution.tax_));
    out.fill_slippage_.push_back(to_double(execution.slippage_));
  }
  for (const auto& rejection : result.rejected_) {
    out.rejected_symbol_.push_back(rejection.instrument_.symbol_);
    out.rejected_reason_.emplace_back(strategy::reject_reason_name(rejection.reason_));
  }
  for (const auto& refusal : result.refused_) {
    out.refused_symbol_.push_back(refusal.instrument_.symbol_);
    out.refused_reason_.emplace_back(strategy::guard_reason_name(refusal.reason_));
    out.refused_limit_.push_back(to_double_or_nan(refusal.limit_));
    out.refused_attempted_.push_back(to_double_or_nan(refusal.attempted_));
  }
  out.unfilled_ = result.unfilled_;
  out.gaps_ = result.gaps_;
  out.unvalued_bars_ = result.unvalued_bars_;
  out.aborted_ = result.aborted_;
  out.overdrawn_bars_ = result.overdrawn_bars_;
  out.unchecked_fill_causality_ = result.unchecked_fill_causality_;
  out.market_price_rule_ = result.market_price_rule_;
  out.market_fills_by_rule_ = result.market_fills_by_rule_;
  if (result.lowest_cash_) {
    out.lowest_cash_ = to_double(result.lowest_cash_->amount_);
  }
  out.equity_time_.reserve(result.equity_.size());
  out.equity_.reserve(result.equity_.size());
  out.period_return_.reserve(result.equity_.size());
  for (const auto& point : result.equity_) {
    out.equity_time_.push_back(to_ns(point.at_));
    out.equity_.push_back(to_double(point.equity_));
    out.period_return_.push_back(point.period_return_); // missing() is a NaN already
  }
  if (result.halted_) {
    out.halted_ = result.halted_->message_;
  }
  // Annualized by the caller's count, else by the periods the replay's own curve shows in a year.
  const auto periods = periods_per_year ? periods_per_year : backtest::counted_periods_per_year(result.equity_);
  out.periods_per_year_ = periods ? *periods : NAN;
  const auto report = backtest::summarize(result, engine.fills(), periods);
  out.commission_paid_ = to_double_or_nan(report.commission_paid_);
  out.tax_paid_ = to_double_or_nan(report.tax_paid_);
  out.slippage_paid_ = to_double_or_nan(report.slippage_paid_);
  // The caveats these inputs can set, and the library's constant ones, which hold for every replay.
  const auto& caveats = report.caveats_;
  out.expired_day_orders_ = caveats.expired_day_orders_;
  out.multiple_instruments_ = caveats.multiple_instruments_;
  out.cost_totals_incomplete_ = caveats.cost_totals_incomplete_;
  out.volume_ignored_ = backtest::ReportCaveats::volume_ignored;
  out.bar_tape_unverified_ = backtest::ReportCaveats::bar_tape_unverified;
  out.sellable_is_whole_holding_ = backtest::ReportCaveats::sellable_is_whole_holding;
  out.buying_power_is_ledger_cash_ = backtest::ReportCaveats::buying_power_is_ledger_cash;
  if (!result.equity_.empty()) {
    out.opening_equity_ = report.opening_equity_.str();
    out.closing_equity_ = report.closing_equity_.str();
    out.total_return_ = report.total_return_;
    out.sharpe_ = report.sharpe_;
    out.annualized_sharpe_ = report.annualized_sharpe_;
    out.max_drawdown_ = report.max_drawdown_;
    out.sortino_ = report.sortino_;
    out.turnover_ = report.total_turnover_;
  }
  return out;
}

/** @brief The engine of any strategy, so that a replay is one type. */
class EngineBase {
public:
  virtual ~EngineBase() = default;
  /** @brief Feeds one bar. @param event The bar. */
  virtual void feed(const strategy::BarEvent& event) = 0;
  /** @brief Ends the run and reads it. @param periods_per_year None: counted. @return The result. */
  virtual Result finish(std::optional<double> periods_per_year) = 0;
};

/** @brief The engine of one strategy. */
template <class Strategy>
class EngineOf final : public EngineBase {
public:
  /**
   * @brief Makes the engine.
   * @param strategy The strategy.
   * @param config The run's configuration.
   * @param fills How its orders fill.
   */
  EngineOf(Strategy strategy, backtest::ReplayConfig config, backtest::NextBarFillModel fills)
  : engine_(std::move(strategy), std::move(config), std::move(fills)) {}

  /** @brief Feeds one bar. @param event The bar. */
  void feed(const strategy::BarEvent& event) override {
    engine_.feed(event);
  }

  /** @brief Ends the run and reads it. @param periods_per_year None: counted. @return The result. */
  Result finish(std::optional<double> periods_per_year) override {
    engine_.finish();
    return result_of(engine_, periods_per_year);
  }

private:
  /** @brief The engine. */
  backtest::Backtester<Strategy> engine_;
};

/**
 * @brief One run, fed by its owner in as many calls as it likes, then finished once.
 *
 * Every feed is checked whole before its first bar reaches the engine, so a refused feed changes nothing. An
 * exception from the strategy or the engine marks the replay failed; a feed or finish from inside one of its own
 * handlers is refused.
 * @tparam Package What the language's package gives. It states `first_row`, the number of a first row (0 or 1); `none`,
 *   its word for no value; and `Error`, what its handlers throw, with a static `describe(Error&)` for the message. Its
 *   `check()` throws for a strategy that cannot run.
 */
template <class Package>
class Replay {
public:
  /**
   * @brief Makes a replay of any C++ strategy.
   * @param strategy The strategy.
   * @param package The package's object, such as what `strategy` refers to. It is dropped after the strategy, once the
   *   replay has finished or failed.
   * @param symbols Every symbol the replay may receive; their order breaks ties between bars of the same period.
   * @param settings The market, costs and cash.
   * @param interval The bars' interval.
   * @param stamp What a bar's time is.
   * @throws std::invalid_argument for a setting that cannot be read, or a symbol given twice; what `check()` throws.
   */
  template <class Strategy>
  Replay(
    Strategy strategy, std::unique_ptr<Package> package, const std::vector<std::string>& symbols,
    const Settings& settings, const std::string& interval, const std::string& stamp
  )
  : interval_(parse_interval(interval)),
    stamp_(parse_stamp(stamp)),
    currency_(currency_of(settings)),
    periods_per_year_(settings.periods_per_year_),
    package_(std::move(package)) {
    if (periods_per_year_ && !(std::isfinite(*periods_per_year_) && *periods_per_year_ > 0)) {
      throw std::invalid_argument(
        std::string("periods_per_year is a finite number above 0, or ") + Package::none + " to count it"
      );
    }
    backtest::ReplayConfig config;
    config.cash_ = cash_of(settings);
    config.currency_ = currency_;
    config.session_ = session_of(settings);
    config.limits_.permitted_phases_ = std::nullopt;
    config.limits_.enforce_sellable_quantity_ = !settings.shorts_;
    for (const auto& symbol : symbols) {
      if (!index_.emplace(symbol, symbols_.size()).second) {
        throw std::invalid_argument("symbol given twice: " + symbol);
      }
      symbols_.push_back(symbol);
      config.instruments_.push_back(instrument_of(settings, symbol));
      by_index_.push_back(config.instruments_.back().id_);
    }
    last_.resize(symbols_.size());
    const auto fills = fill_model_of(settings);
    package_->check();
    engine_ = std::make_unique<EngineOf<Strategy>>(std::move(strategy), std::move(config), fills);
  }

  Replay(const Replay&) = delete;
  Replay& operator=(const Replay&) = delete;

  /** @brief Destroys the strategy before the package's object. */
  ~Replay() {
    release();
  }

  /** @brief Returns the symbols. @return The symbols, in the order that breaks ties. */
  const std::vector<std::string>& symbols() const noexcept {
    return symbols_;
  }

  /**
   * @brief Feeds whole series, merged by period end; ties go to the earlier symbol in `symbols()`.
   * @param all One series a symbol, as `order_series` leaves it.
   * @throws std::invalid_argument for a series that does not belong or comes too early.
   * @throws std::runtime_error if the replay is not open.
   */
  void feed_series(const std::vector<Series>& all) {
    require_open();
    std::vector<std::size_t> symbol_of(all.size());
    std::vector<bool> seen(symbols_.size(), false);
    std::optional<TimePoint> first;
    for (std::size_t k = 0; k < all.size(); ++k) {
      const auto& series = all[k];
      if (series.interval_ != interval_ || series.stamp_ != stamp_) {
        throw std::invalid_argument(series.symbol_ + ": its interval or stamp differs from the replay's");
      }
      const auto at = index_.find(series.symbol_);
      if (at == index_.end()) {
        throw std::invalid_argument("unknown symbol: " + series.symbol_);
      }
      if (seen[at->second]) {
        throw std::invalid_argument("symbol given twice: " + series.symbol_);
      }
      seen[at->second] = true;
      symbol_of[k] = at->second;
      if (series.bars_.empty()) {
        continue;
      }
      // Within a series, order_series ordered the bars and refused a repeated period.
      if (!later_than(last_[at->second], series.ends_.front(), series.bars_.front().timestamp_)) {
        throw std::invalid_argument(series.symbol_ + ": its first bar is not later than the last bar fed for it");
      }
      if (!first || series.ends_.front() < *first) {
        first = series.ends_.front();
      }
    }
    if (first && !not_before(last_fed_, *first)) {
      throw std::invalid_argument("the earliest bar given ends before the last bar fed");
    }

    run([&] {
      merge(all, symbol_of);
    });
  }

  /**
   * @brief Feeds a block in its own order.
   * @param block The bars.
   * @throws std::invalid_argument for a bar not later than its symbol's last, or that ends before the one before it.
   * @throws std::runtime_error if the replay is not open.
   */
  void feed_block(const Block& block) {
    require_open();
    check_order(block);
    run([&] {
      for (std::size_t i = 0; i < block.bars_.size(); ++i) {
        feed_one(block.symbol_[i], block.bars_[i], block.ends_[i]);
      }
    });
  }

  /** @brief Ends the run. @return Its result. @throws std::runtime_error if the replay is not open. */
  Result finish() {
    require_open();
    Result result;
    run([&] {
      result = engine_->finish(periods_per_year_);
    });
    result.currency_ = currency_.str();
    state_ = State::FINISHED;
    release();
    return result;
  }

  /** @brief Returns how many symbols there are. @return The count. */
  std::size_t symbol_count() const noexcept {
    return symbols_.size();
  }

  /** @brief Returns the bars' interval. @return The interval. */
  BarInterval interval() const noexcept {
    return interval_;
  }

  /** @brief Returns what a bar's time is. @return The stamp. */
  BarStamp stamp() const noexcept {
    return stamp_;
  }

  /** @brief Returns the package's object. @return The object, or null once it is dropped. */
  const Package* package() const noexcept {
    return package_.get();
  }

  /** @brief Drops the strategy and the package's object, for a garbage collector; every later feed throws. */
  void clear() {
    if (state_ == State::FEEDING) {
      return;
    }
    if (state_ == State::OPEN) {
      state_ = State::CLEARED;
    }
    release();
  }

private:
  /** @brief What may still be done. */
  enum class State { OPEN, FEEDING, FINISHED, FAILED, CLEARED };

  /** @brief A symbol's last bar. */
  struct Last {
    /** @brief Its period end. */
    TimePoint end_;
    /** @brief Its time. */
    TimePoint time_;
  };

  /** @brief Throws unless the replay may be fed or finished. */
  void require_open() const {
    switch (state_) {
      case State::OPEN:
        return;
      case State::FEEDING:
        throw std::runtime_error("a replay cannot be fed or finished from inside its own strategy handler");
      case State::FINISHED:
        throw std::runtime_error("this replay has finished");
      case State::FAILED:
        throw std::runtime_error("this replay failed: " + failure_);
      case State::CLEARED:
        throw std::runtime_error("this replay was cleared by the garbage collector");
    }
  }

  /** @brief Feeds every series' bars by period end; ties go to the earlier symbol. */
  void merge(const std::vector<Series>& all, const std::vector<std::size_t>& symbol_of) {
    std::vector<std::size_t> active;
    for (std::size_t k = 0; k < all.size(); ++k) {
      if (!all[k].bars_.empty()) {
        active.push_back(k);
      }
    }
    std::sort(active.begin(), active.end(), [&](std::size_t a, std::size_t b) {
      return symbol_of[a] < symbol_of[b];
    });
    std::vector<std::size_t> next(all.size(), 0);
    std::size_t scanned = 0, fed = 0;
    while (!active.empty()) {
      if (scanned > 4 * fed + 4096) {
        break;
      }
      auto earliest = all[active.front()].ends_[next[active.front()]];
      for (const auto k : active) {
        earliest = std::min(earliest, all[k].ends_[next[k]]);
      }
      scanned += active.size();
      std::size_t kept = 0;
      for (const auto k : active) {
        if (all[k].ends_[next[k]] == earliest) {
          feed_one(symbol_of[k], all[k].bars_[next[k]], earliest);
          ++next[k];
          ++fed;
        }
        if (next[k] < all[k].bars_.size()) {
          active[kept++] = k;
        }
      }
      active.resize(kept);
    }
    // (period end, symbol index, series position): the smallest first.
    using Head = std::tuple<TimePoint, std::size_t, std::size_t>;
    std::priority_queue<Head, std::vector<Head>, std::greater<Head>> heads;
    for (const auto k : active) {
      heads.emplace(all[k].ends_[next[k]], symbol_of[k], k);
    }
    while (!heads.empty()) {
      const auto [end, symbol, k] = heads.top();
      heads.pop();
      feed_one(symbol, all[k].bars_[next[k]], end);
      if (++next[k] < all[k].bars_.size()) {
        heads.emplace(all[k].ends_[next[k]], symbol, k);
      }
    }
  }

  /** @brief Whether a bar is strictly later than its symbol's previous one, by period end and by time. */
  static bool later_than(const std::optional<Last>& last, TimePoint end, TimePoint time) {
    return !last || (last->end_ < end && last->time_ < time);
  }

  /** @brief Whether a period end is not before the last one fed. */
  static bool not_before(const std::optional<TimePoint>& previous, TimePoint end) {
    return !previous || !(end < *previous);
  }

  /** @brief Refuses a block out of order. */
  void check_order(const Block& block) const {
    auto last = last_;
    auto previous = last_fed_;
    for (std::size_t i = 0; i < block.bars_.size(); ++i) {
      const auto end = block.ends_[i];
      const auto time = block.bars_[i].timestamp_;
      auto& mine = last[block.symbol_[i]];
      if (!later_than(mine, end, time)) {
        throw std::invalid_argument(
          "row " + std::to_string(i + Package::first_row) + ": " + symbols_[block.symbol_[i]] +
          " is not later than its previous bar"
        );
      }
      if (!not_before(previous, end)) {
        throw std::invalid_argument(
          "row " + std::to_string(i + Package::first_row) + " ends before the bar fed before it"
        );
      }
      mine = Last{end, time};
      previous = end;
    }
  }

  /** @brief Feeds one bar that was checked. */
  void feed_one(std::size_t symbol, const algotradelib::Bar& bar, TimePoint end) {
    engine_->feed(strategy::make_bar_event(by_index_[symbol], interval_, stamp_, bar));
    last_[symbol] = Last{end, bar.timestamp_};
    last_fed_ = end;
  }

  /** @brief Runs the engine; what it throws fails the replay. */
  template <class Body>
  void run(Body body) {
    state_ = State::FEEDING;
    try {
      body();
    } catch (typename Package::Error& error) {
      fail();
      failure_ = Package::describe(error);
      throw;
    } catch (const std::exception& error) {
      fail();
      failure_ = error.what();
      throw;
    } catch (...) {
      fail();
      failure_ = "an unknown error";
      throw;
    }
    state_ = State::OPEN;
  }

  /** @brief Marks the replay failed. */
  void fail() noexcept {
    state_ = State::FAILED;
    release();
  }

  /** @brief Drops the engine first: its strategy may refer to the package's object. */
  void release() noexcept {
    engine_.reset();
    package_.reset();
  }

  /** @brief The bars' interval. */
  BarInterval interval_;
  /** @brief What a bar's time is. */
  BarStamp stamp_;
  /** @brief The run's currency. */
  Currency currency_;
  /** @brief The periods in a year, if given. */
  std::optional<double> periods_per_year_;
  /** @brief The symbols, in the order that breaks ties. */
  std::vector<std::string> symbols_;
  /** @brief Each symbol's index. */
  std::unordered_map<std::string, std::size_t> index_;
  /** @brief Each symbol's id. */
  std::vector<InstrumentId> by_index_;
  /** @brief Each symbol's last bar. */
  std::vector<std::optional<Last>> last_;
  /** @brief The period end of the last bar fed. */
  std::optional<TimePoint> last_fed_;
  /** @brief The package's object. */
  std::unique_ptr<Package> package_;
  /** @brief The engine. */
  std::unique_ptr<EngineBase> engine_;
  /** @brief What may still be done. */
  State state_{State::OPEN};
  /** @brief Why the replay failed. */
  std::string failure_;
};

} // namespace bindings
} // namespace algotradelib
