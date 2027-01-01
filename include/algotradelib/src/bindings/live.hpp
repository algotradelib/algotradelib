#pragma once

#include "./fills.hpp"
#include "./series.hpp"
#include "./views.hpp"

#include "../brokers/mock/client.hpp"
#include "../brokers/mock/clock.hpp"
#include "../brokers/mock/market.hpp"
#include "../brokers/mock/traits.hpp"
#include "../core/broker_session.hpp"
#include "../core/instrument.hpp"
#include "../core/market_data.hpp"
#include "../core/path_text.hpp"
#include "../core/types.hpp"
#include "../live/start_read.hpp"
#include "../live/trade.hpp"
#include "../runner/file_journal.hpp"
#include "../runner/loop.hpp"
#include "../runner/stop.hpp"
#include "../strategy/event.hpp"
#include "../strategy/intent.hpp"
#include "../strategy/offset_pricing.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace algotradelib {
namespace bindings {

/** @brief How far each wait moves the mock market, and how often the loop reads it. */
inline constexpr std::chrono::minutes MARKET_STEP{15};

/** @brief How long after its last bar a run may take to withdraw and account for its orders, in market time. */
inline constexpr std::chrono::hours SETTLE_WITHIN{24};

/** @brief How often a wait looks for Ctrl-C, in real time. */
inline constexpr std::chrono::milliseconds INTERRUPT_EVERY{100};

/**
 * @brief Notes a wait before a read before the run is tried again.
 * @param package The package's object.
 * @param what What is read.
 * @param wait The wait.
 */
template <class Package>
void note_start_wait(Package& package, const std::string& what, const live::StartWait& wait) {
  const auto why = wait.kind_ == live::StartRead::TOKEN ? "the broker's one access token a minute" : "its rate";
  package.print(what + " was refused for " + why + "; reading again in " + std::to_string(wait.wait_.count()) + " s");
}

/** @brief Another's order resting on a run's symbol when it ended. */
struct OpenOrder {
  /** @brief The symbol. */
  std::string symbol_;
  /** @brief `buy` or `sell`. */
  std::string side_;
  /** @brief The broker's id. */
  std::string order_id_;
  /** @brief The quantity ordered. */
  Decimal64 quantity_;
  /** @brief The limit; none: a market order. */
  std::optional<Decimal64> limit_;
};

/** @brief What a run left, in plain types. */
struct TradeResult {
  /** @brief How it ended, for a person. */
  std::string ending_;
  /** @brief Whether the orders, fills, cash and positions are the mock market's. */
  bool market_read_{false};
  /** @brief When each order was accepted, ns since the epoch (UTC). */
  std::vector<std::int64_t> order_time_;
  /** @brief When each fill happened, ns since the epoch (UTC). */
  std::vector<std::int64_t> fill_time_;
  /** @brief Each order's symbol. */
  std::vector<std::string> order_symbol_;
  /** @brief `buy` or `sell`. */
  std::vector<std::string> order_side_;
  /** @brief Each order's id. */
  std::vector<std::string> order_id_;
  /** @brief `filled`, `canceled` or `open`. */
  std::vector<std::string> order_status_;
  /** @brief Each fill's symbol. */
  std::vector<std::string> fill_symbol_;
  /** @brief `buy` or `sell`. */
  std::vector<std::string> fill_side_;
  /** @brief The id of the order that filled. */
  std::vector<std::string> fill_order_id_;
  /** @brief Each order's quantity. */
  std::vector<double> order_quantity_;
  /** @brief Each fill's quantity. */
  std::vector<double> fill_quantity_;
  /** @brief Each fill's price. */
  std::vector<double> fill_price_;
  /** @brief Each fill's commission. */
  std::vector<double> fill_commission_;
  /** @brief Each fill's tax. */
  std::vector<double> fill_tax_;
  /** @brief The orders refused by the run's checks or the broker, and the targets that could not be priced. */
  std::size_t refused_{0};
  /** @brief The cash at the end; a broker's only with a run budget. */
  std::optional<double> cash_;
  /** @brief The run's currency. */
  std::string currency_;
  /** @brief The quantity held of each symbol. */
  std::vector<std::pair<std::string, double>> positions_;
  /** @brief The others' orders left on the run's symbols. */
  std::vector<OpenOrder> open_orders_;
};

/** @brief Prices each target as a limit `offset` from its symbol's last close, on the instrument's grid, as atls does. */
class TargetPricing {
public:
  /** @brief Keeps the offset. @param offset The offset as decimal text; none: every target passes as it is. */
  explicit TargetPricing(std::optional<std::string> offset) : offset_(std::move(offset)) {}

  /** @brief Reads the offset, before any bar. @throws std::invalid_argument unless it is at least 0 and below 0.3. */
  void read() {
    if (!offset_) {
      return;
    }
    pricing_ = strategy::OffsetPricing::of(Decimal64::parse(*offset_));
    if (!pricing_) {
      throw std::invalid_argument("limit_offset is at least 0 and below 0.3");
    }
  }

  /** @brief Keeps a completed bar's close as its symbol's basis. @param event The bar. */
  void saw(const strategy::BarEvent& event) {
    if (pricing_) {
      closes_[event.instrument_.symbol_] = event.bar_.close_;
    }
  }

  /**
   * @brief Sets a target's limit, but not where it equals the position.
   * @param ctx The library's context.
   * @param target The target.
   * @return `false` after counting a refusal.
   */
  template <class Ctx>
  bool price(Ctx& ctx, strategy::TargetPosition& target) {
    if (!pricing_) {
      return true;
    }
    const auto net = ctx.portfolio().net_quantity_of(target.instrument_);
    const auto side = net ? strategy::OffsetPricing::side_of(*net, target.target_quantity_) : std::nullopt;
    if (net && !side) {
      return true;
    }
    const auto close = closes_.find(target.instrument_.symbol_);
    if (side && close != closes_.end()) {
      const auto* instrument = ctx.find_instrument(target.instrument_);
      strategy::PricingRefusal refusal{};
      target.limit_ = pricing_->limit(*side, close->second, instrument ? &instrument->price_rule_ : nullptr, refusal);
    }
    if (target.limit_ && target.limit_->value().coefficient() > 0) {
      return true;
    }
    ++refused_;
    return false;
  }

  /** @brief Returns how many targets had no price. @return The count. */
  std::size_t refused() const noexcept {
    return refused_;
  }

private:
  /** @brief The offset's text. */
  std::optional<std::string> offset_;
  /** @brief The offset, once read. */
  std::optional<strategy::OffsetPricing> pricing_;
  /** @brief Each symbol's last close. */
  std::unordered_map<std::string, Decimal64> closes_;
  /** @brief The targets that had no price. */
  std::size_t refused_{0};
};

/** @brief The account as a handler reads it; live, the library states buying power and leaves `cash_in` empty. */
template <class Portfolio>
struct LiveAccount {
  /** @brief The library's. */
  const Portfolio& portfolio_;

  /** @brief Returns the net quantity held. @param id The instrument. @return The quantity, or none on overflow. */
  std::optional<Decimal64> net_quantity_of(const InstrumentId& id) const {
    return portfolio_.net_quantity_of(id);
  }

  /** @brief Returns the buying power. @param currency The currency. @return The amount, or none if not known. */
  std::optional<Decimal64> cash_in(const Currency& currency) const {
    return portfolio_.buying_power_in(currency);
  }
};

/** @brief The library's context, holding a handler's targets and orders back until the handler has returned. */
template <class Ctx>
struct DeferredContext {
  /** @brief The library's. */
  Ctx& ctx_;
  /** @brief What the handler stated, in call order. */
  std::vector<std::variant<strategy::TargetPosition, strategy::OrderIntent>> stated_;

  /** @brief Holds a target. @param target The target. */
  void submit(strategy::TargetPosition target) {
    stated_.emplace_back(std::move(target));
  }

  /** @brief Holds an order. @param intent The order. */
  void submit(strategy::OrderIntent intent) {
    stated_.emplace_back(std::move(intent));
  }

  /** @brief Returns the account. @return Its view. */
  auto portfolio() const {
    return LiveAccount<std::decay_t<decltype(ctx_.portfolio())>>{ctx_.portfolio()};
  }

  /** @brief Returns the run's clock. @return The instant. */
  auto now() const {
    return ctx_.now();
  }

  /** @brief Finds reference data. @param id The instrument. @return The data, or null. */
  const Instrument* find_instrument(const InstrumentId& id) const {
    return ctx_.find_instrument(id);
  }
};

/** @brief A strategy that sends nothing before the run gives its first bar that may trade. */
struct WarmsUp {
  /** @brief The period end of that bar. */
  TimePoint first_trading_end_;
};

/**
 * @brief Gives a strategy its first bar that may trade, if it asks.
 * @param strategy The strategy.
 * @param end The bar's period end.
 * @throws What a strategy of the other language throws if it cannot run.
 */
template <class Strategy>
void trade_from(Strategy& strategy, TimePoint end) {
  if constexpr (std::is_base_of_v<WarmsUp, Strategy>) {
    strategy.begin(end);
  }
}

/** @brief `Adapter` in a live run: holds its orders back until the handler returns, and prices its targets. */
template <class Adapter, class Package>
struct LiveLifecycle : WarmsUp {
  /** @brief Whether the strategy reads the library's bar history. */
  static constexpr bool reads_bar_history = false;

  /** @brief Calls the other language's handlers. */
  Adapter adapter_;
  /** @brief The package's object. */
  Package* package_;
  /** @brief The run's. */
  TargetPricing* pricing_;

  /** @brief Reads the limit offset and checks the strategy. @param end The first period end that may trade. */
  void begin(TimePoint end) {
    first_trading_end_ = end;
    pricing_->read();
    adapter_.check();
  }

  /** @brief Calls the handler. @param ctx The library's context. */
  template <class Ctx>
  void on_start(Ctx& ctx) {
    call(ctx, [&](auto& deferred) {
      return adapter_.on_start(deferred);
    });
  }

  /** @brief Calls the handler. @param ctx The library's context. */
  template <class Ctx>
  void on_stop(Ctx& ctx) {
    call(ctx, [&](auto& deferred) {
      return adapter_.on_stop(deferred);
    });
  }

protected:
  /**
   * @brief Calls a handler, and then sends what it stated.
   * @param ctx The library's context.
   * @param handler Calls it with the context it is given.
   * @param sends Whether to send.
   */
  template <class Ctx, class Handler>
  void call(Ctx& ctx, Handler handler, bool sends = true) {
    DeferredContext<Ctx> deferred{ctx, {}};
    const bool returned = package_->call([&] {
      return handler(deferred);
    });
    if (!returned || !sends) {
      return;
    }
    for (auto& instruction : deferred.stated_) {
      auto* target = std::get_if<strategy::TargetPosition>(&instruction);
      if (target != nullptr && !pricing_->price(ctx, *target)) {
        continue;
      }
      std::visit(
        [&ctx](auto& one) {
          ctx.submit(std::move(one));
        },
        instruction
      );
    }
  }
};

/** @brief `LiveLifecycle` of a strategy that takes each bar. */
template <class Adapter, class Package>
struct LiveOnBar : LiveLifecycle<Adapter, Package> {
  /** @brief Calls the handler. @param ctx The library's context. @param event The bar. */
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& event) {
    this->pricing_->saw(event);
    const auto handler = [&](auto& deferred) {
      return this->adapter_.on_bar(deferred, event);
    };
    this->call(ctx, handler, this->first_trading_end_ <= event.period_end_);
  }
};

/** @brief `LiveLifecycle` of a strategy that takes every instrument's bar for a period at once. */
template <class Adapter, class Package>
struct LiveOnBars : LiveLifecycle<Adapter, Package> {
  /** @brief Calls the handler. @param ctx The library's context. @param slice The bars. */
  template <class Ctx>
  void on_bars(Ctx& ctx, const strategy::BarSlice& slice) {
    for (const auto& bar : slice.bars_) {
      this->pricing_->saw(bar);
    }
    const auto handler = [&](auto& deferred) {
      return this->adapter_.on_bars(deferred, slice);
    };
    this->call(ctx, handler, this->first_trading_end_ <= slice.period_end_);
  }
};

/**
 * @brief Runs a strategy of the other language, its orders held back until each handler returns.
 * @tparam OnBar The adapter that calls `on_bar`.
 * @tparam OnBars The adapter that calls `on_bars`.
 * @param handlers The strategy's handlers, which an adapter is made of.
 * @param package The package's object.
 * @param limit_offset As `TargetPricing` takes it; the run reads it.
 * @param run Called with the wrapped strategy; trades it.
 * @return What `run` returns, with the targets that could not be priced among the refused.
 * @throws What `run` throws.
 */
template <class OnBar, class OnBars, class Handlers, class Package, class Run>
TradeResult hold_back(Handlers& handlers, Package& package, const std::optional<std::string>& limit_offset, Run run) {
  TargetPricing pricing(limit_offset);
  auto out = handlers.takes_bar() ?
    run(LiveOnBar<OnBar, Package>{{{}, OnBar{{&handlers}}, &package, &pricing}}) :
    run(LiveOnBars<OnBars, Package>{{{}, OnBars{{&handlers}}, &package, &pricing}});
  out.refused_ += pricing.refused();
  return out;
}

/** @brief The mock market's clock, which stops the run after its last bar and on Ctrl-C. */
template <class Package>
class TradeClock : public mock::MarketClock {
public:
  /**
   * @brief Makes the clock.
   * @param market The market it drives.
   * @param last_bar The period end of the last bar.
   * @param package The package's object.
   */
  TradeClock(mock::Market& market, TimePoint last_bar, Package& package)
  : MarketClock(market), last_bar_(last_bar), package_(&package) {}

  /**
   * @brief Moves the market.
   * @param duration How far.
   * @throws std::runtime_error once the run has had `SETTLE_WITHIN` after the last bar.
   */
  void wait_for(std::chrono::nanoseconds duration) {
    const auto left = last_bar_ + SETTLE_WITHIN - now();
    if (left <= left.zero()) {
      throw std::runtime_error("its orders were not accounted for within a day of the last bar");
    }
    MarketClock::wait_for(std::min<std::chrono::nanoseconds>(duration, left));
    if (last_bar_ + MARKET_STEP <= now()) {
      package_->stop().request(runner::StopIntent::WITHDRAW);
    }
    check_interrupt();
  }

private:
  /** @brief Looks for Ctrl-C every `INTERRUPT_EVERY`. */
  void check_interrupt() {
    const auto real = std::chrono::steady_clock::now();
    if (package_->raised() || real - checked_ < INTERRUPT_EVERY) {
      return;
    }
    checked_ = real;
    package_->check_signals();
  }

  /** @brief The period end of the last bar. */
  TimePoint last_bar_;
  /** @brief The package's object. */
  Package* package_;
  /** @brief When it last looked. */
  std::chrono::steady_clock::time_point checked_{std::chrono::steady_clock::now()};
};

/** @brief Says how a run ended, for a person. @param result The run's result. @return The text. */
inline std::string ending_text(const live::RunResult& result) {
  using End = live::RunEnd;
  const auto name = [&]() -> std::string {
    switch (result.end_) {
      case End::CLEAN:
        return "clean";
      case End::RECOVERY_HALTED:
        return "the journal could not be used";
      case End::REFERENCE_UNREADABLE:
        return "an instrument could not be read";
      case End::LOCAL_FAILURE:
        return "the run halted itself, usually because its journal could not be written";
      case End::LOOP_ABANDONED:
        return "the broker's reads kept failing";
      case End::CLOSING_INCOMPLETE:
        return "not every order could be withdrawn";
      case End::OWED_ORDER:
      case End::OWED_AT_END:
        return "an order is not accounted for";
      case End::NOT_STARTED:
        return "not started";
      default:
        return "the run did not finish";
    }
  }();
  return result.detail_.empty() ? name : name + ": " + result.detail_;
}

/** @brief Counts the orders the run's checks or the broker refused. @param report The loop's report. @return The count. */
inline std::size_t refused_in(const runner::LoopReport& report) {
  return report.orders_unbuildable_ + report.orders_guard_refused_ + report.orders_binding_refused_ +
    report.orders_broker_refused_ + report.stop_handler_refused_;
}

/** @brief Names a side. @param side The side. @return `buy` or `sell`. */
inline const char* side_text(OrderSide side) {
  return side == OrderSide::BUY ? "buy" : "sell";
}

/** @brief Names a status. @param status The status. @return `filled`, `canceled` or `open`. */
inline const char* order_status_text(OrderStatus status) {
  switch (status) {
    case OrderStatus::FILLED:
      return "filled";
    case OrderStatus::CANCELED:
      return "canceled";
    default:
      return "open";
  }
}

/**
 * @brief Reads the mock market at the end of a run.
 * @param market The market.
 * @param ending How the run ended.
 * @param refused How many orders were refused.
 * @return The result.
 * @throws std::runtime_error if the positions cannot be read.
 */
inline TradeResult trade_result_of(const mock::Market& market, std::string ending, std::size_t refused) {
  TradeResult out;
  out.ending_ = std::move(ending);
  out.refused_ = refused;
  out.market_read_ = true;
  for (const auto& order : market.order_history({}).orders_) {
    const std::string side = side_text(order.side_);
    out.order_time_.push_back(to_ns(*order.ordered_at_));
    out.order_symbol_.push_back(order.instrument_.symbol_);
    out.order_side_.push_back(side);
    out.order_id_.push_back(order.order_id_);
    out.order_quantity_.push_back(to_double(order.quantity_));
    out.order_status_.emplace_back(order_status_text(order.status_));
    if (order.status_ != OrderStatus::FILLED) {
      continue;
    }
    const auto& fill = order.execution_;
    out.fill_time_.push_back(to_ns(*fill.filled_at_));
    out.fill_symbol_.push_back(order.instrument_.symbol_);
    out.fill_side_.push_back(side);
    out.fill_order_id_.push_back(order.order_id_);
    out.fill_quantity_.push_back(to_double(fill.filled_quantity_));
    out.fill_price_.push_back(to_double(*fill.average_filled_price_));
    out.fill_commission_.push_back(to_double(fill.commission_->amount_));
    out.fill_tax_.push_back(to_double(fill.tax_->amount_));
  }
  const auto cash = market.cash();
  out.cash_ = to_double(cash.amount_);
  out.currency_ = cash.currency_.str();
  const auto holdings = market.holdings();
  if (!holdings) {
    throw std::runtime_error("the final positions could not be read: " + holdings.error().message_);
  }
  for (const auto& row : holdings.value().positions_) {
    out.positions_.emplace_back(row.instrument_.symbol_, to_double(row.quantity_));
  }
  return out;
}

/** @brief A run's hooks: reference reads tried again, the cancels refused as another's at the stop, and its cash. */
template <class Package, class Others>
struct RunHooks : live::RunHooks {
  /** @brief The package's object. */
  Package& package_;
  /** @brief The start waits already used; none: one read. */
  live::StartBudget* budget_;
  /** @brief Counts the cancels refused as another's. */
  Others& refused_as_others_;
  /** @brief The run's cash, as last booked. */
  std::optional<double>& cash_;
  /** @brief The symbol whose reference read was stopped. */
  std::string& interrupted_at_;
  /** @brief The orders owed at the end. */
  std::string& owed_;

  /**
   * @brief Reads an instrument's reference data.
   * @param market Where it is read.
   * @param id The instrument.
   * @param clock The run's.
   * @return The market's answer.
   */
  template <class Market, class Clock>
  auto reference(Market& market, const InstrumentId& id, Clock& clock) {
    const auto read = [&market, &id] {
      return market.instrument(id);
    };
    if (budget_ == nullptr) {
      return read();
    }
    const auto note = [this, &id](const live::StartWait& wait) {
      note_start_wait(package_, "reference data for " + id.symbol_, wait);
    };
    const auto stopped = [this] {
      return package_.interrupted() || package_.raised();
    };
    auto answer = live::read_at_start(read, clock, note, *budget_, live::StartRetries{}, stopped);
    if (answer.refused_ == live::StartRead::INTERRUPTED) {
      interrupted_at_ = id.symbol_;
    }
    return std::move(answer.answer_);
  }

  /** @brief Counts the cancels refused as another's. @param runner The runner. @return The count. */
  template <class Runner>
  std::size_t others(Runner& runner) {
    return refused_as_others_(runner);
  }

  /** @brief Keeps the run's cash and the orders it owes. @param runner The runner. */
  template <class Runner>
  void ended(Runner& runner, const live::RunResult&) {
    if (const auto booked = runner.run_cash()) {
      cash_ = to_double(booked->amount_);
    }
    for (const auto& one : runner.obligations()) {
      owed_ += std::string(owed_.empty() ? "" : ", ") + side_text(one.side_) + " " + one.quantity_.str() + " " +
        one.instrument_.symbol_ +
        (one.order_id_.empty() ? " (journal id " + one.journal_id_ : " (order id " + one.order_id_) + ")";
    }
  }
};

/** @brief How `trade_live` ended. */
struct LiveEnd {
  /** @brief For a person. */
  std::string ending_;
  /** @brief The orders refused. */
  std::size_t refused_{0};
  /** @brief A budgeted run's cash, as last booked. */
  std::optional<double> cash_;
};

/** @brief Finds the note on a final phase the loop could not establish. @param report Its report. @return It, or "". */
inline std::string phase_note_in(const runner::LoopReport& report) {
  for (const auto& note : report.notes_) {
    if (note.rfind("the market phase ", 0) == 0) {
      return note;
    }
  }
  return "";
}

/**
 * @brief Runs `live::trade` without the language's lock: a stop withdraws the run's orders, and the run confirms them.
 * @param strategy The strategy.
 * @param package The package's object.
 * @param session Where the run trades.
 * @param market Where it reads bars, reference data and the calendar.
 * @param journal The run's journal, open.
 * @param run The run's settings.
 * @param clock The run's clock.
 * @param market_budget The market session's start waits; none: a reference is read once.
 * @param others Called with the runner at the stop: how many cancels were refused as another's.
 * @param nothing_rests Whether none of the run's orders rests, asked at the end.
 * @param what What ran, for an unclean ending's message.
 * @param left Text for that message: what the run left.
 * @param phase_note Whether to print the loop's final-phase note; none: never.
 * @return How it ended.
 * @throws What the strategy raised, or `std::runtime_error` for an unclean ending.
 */
template <
  class Strategy, class Package, class Session, class Market, class Clock, class Others, class Rests, class Left
>
LiveEnd trade_live(
  Strategy strategy, Package& package, Session& session, Market& market, runner::FileJournal& journal,
  const live::RunSettings& run, Clock clock, live::StartBudget* market_budget, Others others, Rests nothing_rests,
  const std::string& what, Left left, const std::function<bool()>& phase_note = {}
) {
  LiveEnd out;
  std::string unclean;
  std::string note;
  std::string interrupted_at;
  std::string owed;
  package.released([&] {
    RunHooks<Package, Others> hooks{{}, package, market_budget, others, out.cash_, interrupted_at, owed};
    try {
      auto result =
        live::trade(session, market, journal, std::move(strategy), run, package.stop(), clock, nothing_rests, hooks);
      // Stopped while a reference read waited: the normal stop, unless recovery left an order owed.
      if (!interrupted_at.empty() && package.interrupted()) {
        result.end_ = owed.empty() ? live::RunEnd::CLEAN : live::RunEnd::OWED_AT_END;
        result.detail_ = std::string(Package::stopped_by) + " while reference data for " + interrupted_at +
          " waited to be read again" + (owed.empty() ? "" : "; owed: " + owed);
      }
      out.ending_ = ending_text(result);
      if (const auto& report = result.report_) {
        out.refused_ = refused_in(*report);
        note = phase_note_in(*report);
      }
      if (result.end_ != live::RunEnd::CLEAN) {
        unclean = out.ending_;
      }
    } catch (const std::exception& error) {
      unclean = error.what();
    } catch (...) {
      unclean = "an unknown error";
    }
  });
  if (!note.empty() && phase_note && phase_note()) {
    package.print(note);
  }
  if (!unclean.empty()) {
    unclean = what + " did not end cleanly: " + unclean + left();
  }
  if (package.raised()) {
    package.raise(unclean);
  }
  if (!unclean.empty()) {
    throw std::runtime_error(unclean);
  }
  return out;
}

/**
 * @brief Maps the symbol of each series to its instrument's id.
 * @param settings The settings.
 * @param data The series.
 * @return The ids.
 * @throws std::invalid_argument for an unknown market.
 */
inline std::unordered_map<std::string, InstrumentId> ids_of(const Settings& settings, const std::vector<Series>& data) {
  std::vector<std::string> symbols;
  for (const auto& series : data) {
    symbols.push_back(series.symbol_);
  }
  return ids_of(settings, symbols);
}

/**
 * @brief Trades daily bars on a new mock market until they end; no real order is sent.
 * @param strategy The strategy.
 * @param package The package's object.
 * @param data The bars, one series a symbol.
 * @param settings The market, its costs and its cash.
 * @param warmup How many periods the strategy sees before the first it may trade on.
 * @param journal_path The run's journal, which must be new.
 * @return The result.
 * @throws std::invalid_argument for settings, data or a journal a run cannot start with.
 * @throws What the strategy raised, or `std::runtime_error` for an unclean ending.
 */
template <class Strategy, class Package>
TradeResult trade(
  Strategy strategy, Package& package, const std::vector<Series>& data, const Settings& settings, int warmup,
  const std::filesystem::path& journal_path
) {
  const auto currency = currency_of(settings);
  std::vector<BarSeries> bars;
  std::vector<Instrument> instruments;
  std::vector<TimePoint> ends;
  live::RunSettings run;
  for (const auto& series : data) {
    instruments.push_back(instrument_of(settings, series.symbol_));
    const auto& id = instruments.back().id_;
    run.universe_.push_back(id);
    ends.insert(ends.end(), series.ends_.begin(), series.ends_.end());
    BarSeries listed;
    listed.instrument_ = id;
    listed.interval_ = series.interval_;
    listed.stamp_ = series.stamp_;
    listed.currency_ = currency;
    listed.bars_ = series.bars_;
    bars.push_back(std::move(listed));
  }
  std::sort(ends.begin(), ends.end());
  ends.erase(std::unique(ends.begin(), ends.end()), ends.end());
  if (warmup < 0 || ends.size() <= static_cast<std::size_t>(warmup)) {
    throw std::invalid_argument(
      "warmup is 0 or more and leaves a period to trade; the data has " + std::to_string(ends.size())
    );
  }

  const auto start = ends[static_cast<std::size_t>(warmup)];
  trade_from(strategy, start);

  mock::MarketSettings market_settings;
  market_settings.cash_ = Money{cash_of(settings), currency};
  market_settings.start_ = start;
  market_settings.fills_ = fill_model_of(settings);
  market_settings.session_ = session_of(settings);
  mock::Market mock(std::move(bars), market_settings, std::move(instruments));
  BlockingSession<mock::MockClient> session(std::make_shared<mock::MockClient>(mock), mock::MockAccount{});

  run.limits_.permitted_phases_ = std::nullopt;
  run.limits_.enforce_buying_power_ = true;
  run.schedule_.tick_ = MARKET_STEP;
  run.schedule_.bars_ = MARKET_STEP;
  run.schedule_.holdings_ = MARKET_STEP;
  run.schedule_.working_orders_ = MARKET_STEP;
  run.schedule_.buying_power_ = MARKET_STEP;
  run.bar_count_ = warmup + 1;
  run.window_ = market_settings.session_;
  run.country_ = market_of(settings).market_.country_;
  run.currency_ = currency;

  // Opened first, so the check is made under the journal's own lock.
  runner::FileJournal journal(journal_path, std::string("mock:") + Package::name);
  if (!journal.open()) {
    throw std::invalid_argument(journal.rejection());
  }
  const auto& held = journal.replay();
  if (!held.entries_.empty() || !held.intact() || !journal.repaired().empty()) {
    throw std::invalid_argument(
      "the journal at " + path_text(journal_path) + " already holds a run; a mock run starts a new one"
    );
  }

  auto ended = trade_live(
    std::move(strategy), package, session, session, journal, run, TradeClock<Package>(mock, ends.back(), package),
    nullptr,
    [](const auto&) {
      return std::size_t{0};
    },
    [&mock] {
      return mock.working_orders().orders_.empty();
    },
    "the mock run",
    [&journal_path] {
      return " (journal: " + path_text(journal_path) + ")";
    }
  );
  return trade_result_of(mock, std::move(ended.ending_), ended.refused_);
}

} // namespace bindings
} // namespace algotradelib
