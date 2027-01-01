#pragma once

#include "./live.hpp"
#include "./series.hpp"

#include "../core/broker_traits.hpp"
#include "../core/market_data.hpp"
#include "../core/path_text.hpp"
#include "../core/types.hpp"
#include "../live/broker_sessions.hpp"
#include "../live/start_read.hpp"
#include "../live/trade.hpp"
#include "../network/folders.hpp"
#include "../runner/clock.hpp"
#include "../runner/file_journal.hpp"
#include "../runner/file_lock.hpp"
#include "../runner/run_ledger.hpp"
#include "../strategy/risk.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <ratio>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace algotradelib {
namespace bindings {

/** @brief What the gate asks of the broker. */
struct RunFacts {
  /** @brief Whether an order's reference never names another order (`BrokerSetup::unique_order_references`). */
  bool unique_references_{false};
  /** @brief The offset from UTC that dates the market's day. */
  std::chrono::minutes utc_offset_{0};
};

/** @brief What a run at a broker is asked for; amounts are exact decimal text. */
struct BrokerRun {
  /** @brief A built-in broker's name; not read for one of the package's own. */
  std::string broker_;
  /** @brief The bars' interval, as `parse_interval` reads it. */
  std::string interval_;
  /** @brief The run's journal. */
  std::filesystem::path journal_;
  /** @brief `demo` or `real`; none: the demo. */
  std::optional<std::string> env_;
  /** @brief The symbols traded. */
  std::vector<std::string> symbols_;
  /** @brief How many finished bars the strategy sees before the first it may trade on. */
  int warmup_{0};
  /** @brief The amounts given, by name: `cash`, the costs and the limits. */
  std::map<std::string, std::string> amounts_;
  /** @brief The most orders in a minute; none: no limit. */
  std::optional<std::size_t> max_orders_per_minute_;
  /** @brief Where the run's lock is; empty: the package's. */
  std::filesystem::path lock_folder_;

  /** @brief Finds an amount. @param name Its name. @return Its text, or none if it was not given. */
  std::optional<std::string> amount(const char* name) const {
    const auto found = amounts_.find(name);
    return found != amounts_.end() ? std::optional(found->second) : std::nullopt;
  }
};

/**
 * @brief Makes the run's limits; where the broker states no buying power, `cash` bounds the run's buys.
 * @param asked What the run is asked for.
 * @param states_buying_power Whether the broker does.
 * @param currency The run's currency.
 * @return The limits.
 * @throws std::invalid_argument for a cash missing or not for this broker, for costs without it, or for no decimal.
 */
inline strategy::RiskLimits limits_of(const BrokerRun& asked, bool states_buying_power, Currency currency) {
  const auto exact = [&asked](const char* name) {
    const auto text = asked.amount(name);
    return text ? std::optional(Decimal64::parse(*text)) : std::nullopt;
  };
  strategy::RiskLimits limits;
  limits.max_order_notional_ = exact("max_order_value");
  limits.max_position_quantity_ = exact("max_position");
  limits.max_gross_exposure_ = exact("max_gross_exposure");
  limits.max_orders_per_window_ = asked.max_orders_per_minute_;
  limits.enforce_buying_power_ = states_buying_power;
  const auto cash = exact("cash");
  if (states_buying_power == cash.has_value()) {
    throw std::invalid_argument(
      states_buying_power ?
        "cash is for a broker that states no buying power" :
        "this broker states no buying power: give cash, what the run may spend"
    );
  }
  if (!cash) {
    if (asked.amount("commission") || asked.amount("min_commission") || asked.amount("sell_tax")) {
      throw std::invalid_argument("commission, min_commission and sell_tax are for a run with cash");
    }
    return limits;
  }
  limits.run_budget_ = Money{*cash, std::move(currency)};
  strategy::RunFees fees;
  fees.commission_rate_ = exact("commission").value_or(fees.commission_rate_);
  fees.commission_minimum_ = exact("min_commission").value_or(fees.commission_minimum_);
  fees.sell_tax_rate_ = exact("sell_tax");
  limits.run_fees_ = fees;
  return limits;
}

/**
 * @brief Makes a run's settings at a broker.
 * @tparam MarketData The session bars and the calendar are read from.
 * @param asked What the run is asked for.
 * @param broker The broker's name, for a message.
 * @param market The market it trades.
 * @param states_buying_power Whether it does.
 * @param supported Whether it gives bars of an interval.
 * @return The settings.
 * @throws std::invalid_argument for an interval it does not give or a run does not trade, and as `limits_of`.
 */
template <class MarketData, class Supported>
live::RunSettings broker_settings(
  const BrokerRun& asked, const std::string& broker, const BrokerMarket& market, bool states_buying_power,
  Supported supported
) {
  live::RunSettings run;
  run.interval_ = parse_interval(asked.interval_);
  if (!live::trades_interval(run.interval_)) {
    throw std::invalid_argument(
      "interval '" + asked.interval_ + "': a run trades bars of " + std::string(live::traded_intervals)
    );
  }
  if (!supported(run.interval_)) {
    throw std::invalid_argument("interval '" + asked.interval_ + "' is not available at " + broker);
  }
  for (const auto& symbol : asked.symbols_) {
    run.universe_.push_back(InstrumentId{market.country_, market.venue_, symbol});
  }
  run.country_ = market.country_;
  run.currency_ = Currency(std::string(market.currency_));
  run.window_ = live::session_window(market);
  run.limits_ = limits_of(asked, states_buying_power, run.currency_);
  live::set_account_pace<MarketData>(run);
  return run;
}

/**
 * @brief Finds the folder of the runs' locks, in the user's state folder; not made here.
 * @param name The folder's name, such as `Package::lock_folder`.
 * @return The folder.
 * @throws std::runtime_error if the user has no home folder.
 */
inline std::filesystem::path lock_folder(const char* name) {
  const auto folder = network::user_folder("XDG_STATE_HOME", ".local/state", name);
  if (!folder) {
    throw std::runtime_error("no absolute home folder is set for this user");
  }
  return *folder;
}

/**
 * @brief Returns the lock folder a run asked for, else the package's.
 * @param asked The run.
 * @param name The package's folder.
 * @return The folder.
 */
inline std::filesystem::path lock_folder_of(const BrokerRun& asked, const char* name) {
  return asked.lock_folder_.empty() ? lock_folder(name) : asked.lock_folder_;
}

/** @brief Held by one run at a time; the file stays. */
class RunLock {
public:
  /**
   * @brief Takes the lock.
   * @param folder The lock folder, made if missing.
   * @param name The broker and the environment.
   * @param holders The packages whose runs may hold it, for the message.
   * @throws std::runtime_error at once if another run holds it.
   */
  RunLock(const std::filesystem::path& folder, const std::string& name, const std::string& holders)
  : lock_(folder.lexically_normal() / (name + ".lock")) {
    if (const int error = network::make_private_folders(folder)) {
      throw std::runtime_error("the folder " + path_text(folder) + " could not be made: " + std::strerror(error));
    }
    const auto never = [] {
      return false;
    };
    const auto taken = lock_.acquire(std::chrono::milliseconds(0), std::chrono::milliseconds(1), never, never);
    if (taken == Lock::Outcome::BUSY) {
      throw std::runtime_error("another " + holders + " run trades at " + name);
    }
    if (taken == Lock::Outcome::NOT_SINGLE) {
      throw std::runtime_error("the lock " + path_text(lock_.path()) + " is not a regular file with one name");
    }
    if (taken != Lock::Outcome::HELD) {
      throw std::runtime_error(
        "the lock " + path_text(lock_.path()) + " could not be taken: " + std::strerror(lock_.error_number())
      );
    }
  }

private:
  /** @brief The library's. */
  using Lock = runner::FileLock<>;
  /** @brief Held until the run ends. */
  Lock lock_;
};

/**
 * @brief The run's only way to place or cancel.
 *
 * An order is the run's own while the broker's acknowledgement of its reference to this process lasts: for the process
 * where references are unique, else for the market day on which it was both sent and acknowledged; two listed rows under
 * one reference are neither's, nor is a row on another instrument than the acknowledged one. Nothing is placed after
 * Ctrl-C or a stop, which it looks for before each placement, nor on a symbol where another order rests, nor on one whose
 * cancel was refused or failed while a listing still shows that order.
 */
template <class Session, class Clock, class Package>
class Gate {
public:
  /** @brief The session's. */
  using Caps = typename Session::Caps;
  /** @brief The session's. */
  using BrokerTag = typename Session::BrokerTag;
  /** @brief The session's. */
  using Traits = typename Session::Traits;
  /** @brief The session's. */
  using Ref = typename Session::Ref;
  /** @brief A listed order. */
  using Row = typename decltype(std::declval<Session&>().working_orders().value().orders_)::value_type;
  static_assert(Caps::has_working_orders, "the gate holds symbols from the broker's working orders");

  /**
   * @brief Makes the gate, which keeps the session, the clock and the package's object by reference.
   * @param session Where the run trades.
   * @param facts What the broker guarantees.
   * @param clock The run's clock.
   * @param package The package's object.
   */
  Gate(Session& session, RunFacts facts, const Clock& clock, Package& package)
  : session_(&session), facts_(facts), clock_(&clock), package_(&package) {}

  /** @brief Places an order, unless the gate refuses it. @param order The order. @return The answer, or the refusal. */
  auto place(OrderRequest order) {
    using Answer = decltype(session_->place(order));
    package_->check_signals();
    if (package_->stop().requested() || held(order.instrument_)) {
      return Answer(refusal("not sent: the run has ended, or this symbol is held"));
    }
    const auto asked = today();
    const auto instrument = order.instrument_;
    auto answer = session_->place(std::move(order));
    if (answer && !answer.value().ref_.primary_.empty()) {
      acknowledged_.push_back({answer.value().ref_, instrument, asked, facts_.unique_references_ || asked == today()});
    }
    return answer;
  }

  /**
   * @brief Cancels one of the run's own orders.
   * @param ref The order.
   * @param instruction What to cancel.
   * @return The answer, or the refusal of another's.
   */
  auto cancel(const Ref& ref, const AmendInstruction& instruction) {
    using Answer = decltype(session_->cancel(ref, instruction));
    const bool own = owns(ref);
    auto answer =
      own ? session_->cancel(ref, instruction) : Answer(refusal("not sent: the order is not this run's own"));
    if (!answer) {
      if (
        !own && package_->stop().requested() &&
        std::find(refused_at_stop_.begin(), refused_at_stop_.end(), ref) == refused_at_stop_.end()
      ) {
        refused_at_stop_.push_back(ref);
      }
      for (const auto& ack : acknowledged_) {
        if (ack.ref_ == ref) {
          failed_.emplace_back(ref, ack.instrument_);
        }
      }
      for (const auto& row : listed_) {
        if (row.ref_ == ref) {
          failed_.emplace_back(ref, row.order_.instrument_);
        }
      }
    }
    return answer;
  }

  /** @brief Tells whether the run may cancel the order, checked now. @param ref The order. @return `true` if so. */
  bool owns(const Ref& ref) const {
    const auto matches = [&ref](const Row& row) {
      return row.ref_ == ref;
    };
    const auto row = std::find_if(listed_.begin(), listed_.end(), matches);
    const auto day = today();
    return std::count_if(listed_.begin(), listed_.end(), matches) <= 1 &&
      std::any_of(acknowledged_.begin(), acknowledged_.end(), [&](const Ack& ack) {
        return ack.ref_ == ref && ack.proved_ && (facts_.unique_references_ || ack.day_ == day) &&
          (row == listed_.end() || row->order_.instrument_ == ack.instrument_);
      });
  }

  /** @brief Looks for a listed order ever acknowledged to this run. @return `true` if there is one, provably its or not. */
  bool lists_its_own() const {
    return std::any_of(listed_.begin(), listed_.end(), [this](const Row& row) {
      return acknowledged(row.ref_);
    });
  }

  /**
   * @brief Counts the cancels refused at the stop as another's.
   * @param obligations The orders the run owes, which are left out.
   * @return The count.
   */
  template <class Obligations>
  std::size_t others(const Obligations& obligations) const {
    return std::count_if(refused_at_stop_.begin(), refused_at_stop_.end(), [&](const Ref& ref) {
      return !acknowledged(ref) && std::none_of(obligations.begin(), obligations.end(), [&](const auto& owed) {
        return owed.order_id_ == ref.primary_;
      });
    });
  }

  /** @brief Returns the latest successful listing. @return Every order in it. */
  const std::vector<Row>& listed() const noexcept {
    return listed_;
  }

  /** @brief Reads the holdings. @return The session's answer. */
  auto holdings() {
    return session_->holdings();
  }
  /** @brief Reads the buying power. @param currency The currency. @return The session's answer. */
  auto buying_power(Currency currency) {
    return session_->buying_power(std::move(currency));
  }
  /** @brief Reads what may be sold. @param instrument The instrument. @return The session's answer. */
  auto sellable_quantity(InstrumentId instrument) {
    return session_->sellable_quantity(std::move(instrument));
  }
  /** @brief Reads past orders. @param query Which. @return The session's answer. */
  auto order_history(const OrderHistoryQuery& query) {
    return session_->order_history(query);
  }
  /** @brief Reads the working orders, which decide what is held. @return The session's answer. */
  auto working_orders() {
    auto answer = session_->working_orders();
    if (answer) {
      listed_ = answer.value().orders_;
      held_.clear();
      for (const auto& row : listed_) {
        if (!owns(row.ref_)) {
          held_.push_back(row.order_.instrument_);
        }
      }
      failed_.erase(
        std::remove_if(
          failed_.begin(), failed_.end(),
          [this](const auto& failed) {
            return std::none_of(listed_.begin(), listed_.end(), [&](const Row& row) {
              return row.ref_ == failed.first;
            });
          }
        ),
        failed_.end()
      );
    }
    return answer;
  }

private:
  /** @brief An order the broker acknowledged to this run. */
  struct Ack {
    /** @brief Its reference. */
    Ref ref_;
    /** @brief Its instrument. */
    InstrumentId instrument_;
    /** @brief The market day it was sent on. */
    long long day_;
    /** @brief Whether it was acknowledged on that day too, or references are unique. */
    bool proved_;
  };

  /** @brief Whether nothing may be placed on an instrument. */
  bool held(const InstrumentId& instrument) const {
    return std::find(held_.begin(), held_.end(), instrument) != held_.end() ||
      std::any_of(failed_.begin(), failed_.end(), [&](const auto& failed) {
        return failed.second == instrument;
      });
  }

  /** @brief Whether a reference was ever acknowledged to this run. */
  bool acknowledged(const Ref& ref) const {
    return std::any_of(acknowledged_.begin(), acknowledged_.end(), [&](const Ack& ack) {
      return ack.ref_ == ref;
    });
  }

  /** @brief The market's day, now. */
  long long today() const {
    using Days = std::chrono::duration<long long, std::ratio<86400>>;
    return std::chrono::floor<Days>(clock_->now().time_since_epoch() + facts_.utc_offset_).count();
  }

  /** @brief A refusal that reached no broker. */
  static BrokerError refusal(const char* message) {
    BrokerError error;
    error.category_ = ErrorCategory::INVALID_ARGUMENT;
    error.reached_broker_ = false;
    error.message_ = message;
    return error;
  }

  /** @brief Where the run trades. */
  Session* session_;
  /** @brief What the broker guarantees. */
  RunFacts facts_;
  /** @brief The run's clock. */
  const Clock* clock_;
  /** @brief The package's object. */
  Package* package_;
  /** @brief The orders acknowledged to this run. */
  std::vector<Ack> acknowledged_;
  /** @brief The latest listing. */
  std::vector<Row> listed_;
  /** @brief No placement on these until the next listing. */
  std::vector<InstrumentId> held_;
  /** @brief The refused or failed cancels, while their orders are listed. */
  std::vector<std::pair<Ref, InstrumentId>> failed_;
  /** @brief The cancels refused at the stop. */
  std::vector<Ref> refused_at_stop_;
};

/** @brief Where a run at a broker reads the time and waits: real time, unless a test gives its own. */
struct RunTime {
  /** @brief Reads the time. */
  std::function<TimePoint()> now_ = [] {
    return std::chrono::system_clock::now();
  };
  /** @brief Reads the clock that waits are measured by. */
  std::function<std::chrono::steady_clock::time_point()> monotonic_ = [] {
    return std::chrono::steady_clock::now();
  };
  /** @brief Waits. */
  std::function<void(std::chrono::nanoseconds)> sleep_ = [](std::chrono::nanoseconds duration) {
    std::this_thread::sleep_for(duration);
  };
};

/**
 * @brief Makes a run's clock: `time`, in waits short enough to see Ctrl-C; the first wait after it returns at once.
 * @param package The package's object.
 * @param time The time.
 * @return The clock.
 */
template <class Package>
auto broker_clock(Package& package, const RunTime& time = {}) {
  auto signalled = [&package] {
    package.check_signals();
    return package.interrupted() || package.raised();
  };
  return runner::SlicedClock(
    runner::WakeOnce<decltype(signalled)>{signalled}, INTERRUPT_EVERY, time.now_, time.monotonic_, time.sleep_
  );
}

/**
 * @brief Reads something before the run, again within `StartRetries{}`.
 * @param package The package's object.
 * @param what What is read, for a message.
 * @param ask Reads it.
 * @param budget The start waits already used.
 * @return What it read.
 * @throws std::invalid_argument for a read refused before it was sent, `std::runtime_error` for another that failed,
 *   and Ctrl-C as the package raises it.
 */
template <class Package, class Ask>
auto read_at_start(Package& package, const std::string& what, Ask ask, live::StartBudget& budget) {
  package.check_start();
  auto answer = package.released([&] {
    auto clock = runner::SlicedClock(
      [&package] {
        package.check_start();
        return false;
      },
      INTERRUPT_EVERY
    );
    const auto note = [&package, &what](const live::StartWait& wait) {
      note_start_wait(package, what, wait);
    };
    return live::read_at_start(ask, clock, note, budget, live::StartRetries{}, [] {
      return false; // the clock raises
    });
  });
  package.check_start(); // so that a failed read does not hide Ctrl-C
  if (!answer.answer_) {
    const auto& error = answer.answer_.error();
    const auto text = what + " could not be read: " + error.message_;
    if (error.category_ == ErrorCategory::INVALID_ARGUMENT && !error.reached_broker_) {
      throw std::invalid_argument(text);
    }
    throw std::runtime_error(text);
  }
  return std::move(answer.answer_.value());
}

/**
 * @brief Trades at a session until Ctrl-C, which withdraws the run's orders. **This places orders.**
 * @param strategy The strategy.
 * @param package The package's object.
 * @param session Where the run trades.
 * @param market Where bars, reference data and the calendar are read; may be `session`.
 * @param journal_path The run's journal; an earlier run's goes on.
 * @param scope The broker, environment and account the journal belongs to.
 * @param settings Its `bar_count_` and `opening_` are set here.
 * @param warmup How many finished bars the strategy sees before the first it may trade on.
 * @param facts What the broker guarantees.
 * @param clock The run's clock.
 * @param budget The trading session's start waits already used.
 * @param market_budget The market session's; may be `budget`.
 * @param phase_note As `trade_live`'s.
 * @return The result, which lists the others' orders left on the run's symbols.
 * @throws std::invalid_argument for a negative warm-up or a journal that cannot be used.
 * @throws What the strategy raised, or `std::runtime_error` for an order resting at the start or an unclean ending.
 */
template <class Strategy, class Package, class Session, class Market, class Clock>
TradeResult run_steps(
  Strategy strategy, Package& package, Session& session, Market& market, const std::filesystem::path& journal_path,
  const std::string& scope, live::RunSettings settings, int warmup, RunFacts facts, Clock clock,
  live::StartBudget& budget, live::StartBudget& market_budget, const std::function<bool()>& phase_note = {}
) {
  if (warmup < 0) {
    throw std::invalid_argument("warmup is 0 or more");
  }
  settings.bar_count_ = warmup + 2; // one row may be unfinished, and one may be the first to trade
  trade_from(strategy, clock.now() + TimePoint::duration{1});

  runner::FileJournal journal(journal_path, scope);
  if (!journal.open()) {
    throw std::invalid_argument(journal.rejection());
  }
  // Read under the journal's lock: a run it opened goes on with its own balance.
  if (settings.limits_.run_budget_) {
    settings.opening_.emplace().resume_ = runner::latest_run_opening(journal.replay()).has_value();
  }
  Gate<Session, Clock, Package> gate(session, facts, clock, package);
  const auto on_symbols = [&] {
    std::vector<OpenOrder> found;
    for (const auto& row : gate.listed()) {
      const auto& order = row.order_;
      const auto& universe = settings.universe_;
      if (std::count(universe.begin(), universe.end(), order.instrument_) != 0) {
        found.push_back(
          {order.instrument_.symbol_, side_text(order.side_), row.ref_.primary_, order.quantity_, order.price_}
        );
      }
    }
    return found;
  };
  (void)read_at_start(
    package, "the broker's orders",
    [&] {
      return gate.working_orders();
    },
    budget
  );
  for (const auto& order : on_symbols()) {
    throw std::runtime_error(
      "an order rests on " + order.symbol_ + " (order id " + order.order_id_ + "): cancel it, then start again"
    );
  }

  package.begin();
  auto ended = trade_live(
    std::move(strategy), package, gate, market, journal, settings, clock, &market_budget,
    [&gate](const auto& runner) {
      return gate.others(runner.obligations());
    },
    [&gate] {
      return gate.working_orders() && !gate.lists_its_own();
    },
    "the run",
    [&] {
      std::string text;
      for (const auto& order : on_symbols()) {
        text += "; resting: " + order.side_ + " " + order.quantity_.str() + " " + order.symbol_ + " (order id " +
          order.order_id_ + ")";
      }
      return text + " (journal: " + path_text(journal_path) + ")";
    },
    phase_note
  );
  TradeResult out;
  out.ending_ = std::move(ended.ending_);
  out.refused_ = ended.refused_;
  out.cash_ = ended.cash_;
  out.currency_ = settings.currency_.str();
  out.open_orders_ = on_symbols(); // the run's own are gone
  return out;
}

} // namespace bindings
} // namespace algotradelib
