// Backtest a strategy on bars fetched from a real broker.
//
// Two phases, deliberately separated: **read, then replay**. The session is used once, to fetch bars
// and reference data, and then closed out of the picture — the replay itself touches nothing. That
// separation is the point. A backtest that held a session open could accidentally reach for data
// mid-replay, which is how a backtest ends up using information the strategy could not have had.
//
// It places no orders. There is no code path here that could: the engine's executor queues fills and
// has no session at all.
//
// Run it as:
//
//   example-backtest-broker kis 005930 [--real]
//   example-backtest-broker tossinvest 005930 [account-sequence]
//
// Credentials come from the same environment variables the other examples document; KIS is demo
// without `--real`. What you can fetch bounds what you can test: KIS
// returns 100 daily bars a request and one `bars()` call pages up to 50 requests (about 5,000 bars,
// roughly twenty years of KRX trading days), but serves minute bars one trading day at a time.

#include "env_credentials.hpp"
#include "kis_credentials.hpp"

#include <algotradelib/backtest>
#include <algotradelib/kis>
#include <algotradelib/network>
#include <algotradelib/tossinvest>

#include <boost/asio/ssl/context.hpp>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iomanip>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace ssl = boost::asio::ssl;

namespace {

namespace strategy = algotradelib::strategy;
namespace backtest = algotradelib::backtest;
namespace math = algotradelib::math;

/**
 * @brief Returns a monetary figure, or why there is none.
 *
 * A total that spans currencies is absent rather than summed, and so is one from a replay that
 * executed nothing -- neither is a charge of zero, and printing `0` would say it was.
 */
std::string money_or_absent(const std::optional<algotradelib::Decimal64>& amount) {
  return amount ? amount->str() : std::string("(absent: see the caveats)");
}

using algotradelib::BarInterval;
using algotradelib::BarQuery;
using algotradelib::BarSeries;
using algotradelib::BarUnit;
using algotradelib::BlockingSession;
using algotradelib::Country;
using algotradelib::Currency;
using algotradelib::Decimal64;
using algotradelib::Instrument;
using algotradelib::InstrumentId;
using algotradelib::Venue;

/** @brief What the session was read for. Nothing else is needed, and nothing else is kept. */
struct FetchedHistory {
  Instrument reference_;
  BarSeries bars_;
};

/**
 * @brief Reads reference data and bars, and names no broker in doing it.
 *
 * The same portability the strategy layer has: the session arrives as a template parameter and the body
 * asks only questions both brokers answer.
 */
template <typename Session>
std::optional<FetchedHistory> read_history(Session& session, const InstrumentId& instrument, std::size_t count) {
  auto reference = session.instrument(instrument);
  if (!reference) {
    std::cerr << "could not read reference data: " << reference.error().message_ << '\n';
    return std::nullopt;
  }

  BarQuery query;
  query.instrument_ = instrument;
  query.interval_ = BarInterval{1, BarUnit::DAY};
  query.count_ = count;
  // Adjusted, and this matters more than it looks: unadjusted prices invent a signal at every split
  // and every dividend, so a backtest on them measures corporate actions rather than a strategy.
  query.adjusted_ = true;

  auto bars = session.bars(query);
  if (!bars) {
    std::cerr << "could not read bars: " << bars.error().message_ << '\n';
    return std::nullopt;
  }
  if (bars.value().bars_.size() < 2) {
    std::cerr << "the broker returned too few bars to replay\n";
    return std::nullopt;
  }

  FetchedHistory history;
  history.reference_ = std::move(reference.value());
  history.bars_ = std::move(bars.value());
  return history;
}

// ---------------------------------------------------------------------------------------------
// Two strategies, written here as you would write your own.
// ---------------------------------------------------------------------------------------------

/** @brief Holds a fixed quantity: states the same target on every bar. The benchmark. */
struct HoldsShares {
  /** @brief The shares to hold. */
  Decimal64 quantity_;

  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    strategy::TargetPosition target;
    target.instrument_ = bar.instrument_;
    target.target_quantity_ = quantity_;
    ctx.submit(target);
  }
};

/**
 * @brief Holds `quantity_` while the mean of the last `fast_` closes is above the mean of the last `slow_`,
 *   and nothing otherwise; it keeps its own closes.
 *
 * The means are compared exactly in decimals, `fast_sum * slow > slow_sum * fast`, so nothing rounds.
 */
struct MovingAverageCross {
  /** @brief The fast window; nonzero and below `slow_`. */
  std::size_t fast_{20};
  /** @brief The slow window. */
  std::size_t slow_{50};
  /** @brief The shares to hold while the fast mean leads. */
  Decimal64 quantity_;
  /** @brief The closes seen, newest last. */
  std::vector<Decimal64> closes_;

  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    closes_.push_back(bar.bar_.close_);
    if (fast_ == 0 || slow_ <= fast_ || closes_.size() < slow_) {
      return;
    }
    const auto fast_sum = sum_of_last(fast_);
    const auto slow_sum = sum_of_last(slow_);
    if (!fast_sum || !slow_sum) {
      return;
    }
    const auto left = algotradelib::decimal_multiply(*fast_sum, Decimal64(static_cast<std::int64_t>(slow_), 0));
    const auto right = algotradelib::decimal_multiply(*slow_sum, Decimal64(static_cast<std::int64_t>(fast_), 0));
    if (!left || !right) {
      return;
    }
    strategy::TargetPosition target;
    target.instrument_ = bar.instrument_;
    target.target_quantity_ = algotradelib::decimal_less(*right, *left) ? quantity_ : Decimal64::parse("0");
    ctx.submit(target);
  }

private:
  // The sum of the last `count` closes, or nothing if an addition overflowed.
  std::optional<Decimal64> sum_of_last(std::size_t count) const {
    std::optional<Decimal64> sum = Decimal64::parse("0");
    for (std::size_t at = closes_.size() - count; sum && at < closes_.size(); ++at) {
      sum = algotradelib::decimal_add(*sum, closes_[at]);
    }
    return sum;
  }
};

/** @brief Replays `history` through one strategy and prints the report. */
template <typename Strategy>
void replay_and_report(const char* title, Strategy instance, const FetchedHistory& history) {
  backtest::ReplayConfig config;
  config.cash_ = Decimal64::parse("100000000");
  config.instruments_ = {history.reference_};
  config.currency_ = history.bars_.currency_;
  config.series_capacity_ = 512;
  config.limits_.permitted_phases_ = std::nullopt;

  backtest::Backtester<Strategy> engine(
    std::move(instance), std::move(config),
    backtest::NextBarFillModel(
      backtest::CommissionModel::of(Decimal64::parse("0.00015"), Decimal64::parse("100")),
      backtest::SlippageModel::of_ticks(1)
    )
  );

  for (const auto& bar : history.bars_.bars_) {
    engine.feed(
      strategy::make_bar_event(history.bars_.instrument_, history.bars_.interval_, history.bars_.stamp_, bar)
    );
  }
  engine.finish();

  const auto periods = backtest::periods_per_year(history.bars_.interval_, strategy::SessionWindow::krx(), 245.0);
  const auto report = backtest::summarize(engine.result(), engine.fills(), periods);

  const auto show = [](math::Scalar value, bool as_percent) {
    std::ostringstream text;
    if (!math::observed(value)) {
      text << (math::is_undefined(value) ? "undefined" : "--");
      return text.str();
    }
    text
      << std::fixed << std::setprecision(as_percent ? 2 : 3) << (as_percent ? value * 100.0 : value)
      << (as_percent ? " %" : "");
    return text.str();
  };

  std::cout
    << title << "\n"
    << "  bars            " << report.bars_ << "\n"
    << "  executions      " << report.executions_ << "\n"
    << "  total return    " << show(report.total_return_, true) << "\n"
    << "  Sharpe          " << show(report.sharpe_, false) << " per bar, " << show(report.annualized_sharpe_, false)
    << " annualized\n"
    << "  Sortino         " << show(report.sortino_, false) << "\n"
    << "  max drawdown    " << show(report.max_drawdown_, true) << "\n"
    << "  turnover        " << show(report.total_turnover_, true) << "\n"
    << "  commission      " << money_or_absent(report.commission_paid_) << "\n"
    << "  slippage        " << money_or_absent(report.slippage_paid_) << "\n"
    << "  not modelled    volume, queue position, market impact, borrow\n";
  if (report.caveats_.cost_totals_incomplete_) {
    // The reason a total can be absent that is not "no trades" and not "two currencies": an exact
    // sum was refused, so the figures above are short by an amount nobody can name.
    std::cout
      << "  cost totals     INCOMPLETE -- an exact sum did not fit; slippage is understated"
      << " and the fee totals are withheld\n";
  }
  std::cout << "\n";
}

/** @brief Reads history, then replays it. The session is finished with before the replay starts. */
template <typename Session>
int backtest_with(Session& session, const std::string& symbol) {
  const InstrumentId instrument{Country::KR, Venue::COMBINED, symbol};

  const auto history = read_history(session, instrument, 400);
  if (!history) {
    return 1;
  }

  std::cout
    << "broker: " << Session::BrokerTag::name << "   instrument: " << symbol << "   bars: "
    << history->bars_.bars_.size() << (history->bars_.adjusted_ ? "   adjusted" : "   UNADJUSTED") << "\n"
    << "the session is now finished with: nothing below reads it\n\n";

  replay_and_report(
    "HoldsShares -- the benchmark every strategy is measured against", HoldsShares{Decimal64::parse("100")}, *history
  );

  MovingAverageCross crossing;
  crossing.quantity_ = Decimal64::parse("100");
  replay_and_report("MovingAverageCross(20, 50)", crossing, *history);

  std::cout
    << "These are real prices and a simulated fill model. Every figure assumes the whole order was\n"
    << "available at the price shown, which no bar can tell us -- so treat a small edge here as\n"
    << "noise rather than as a result.\n";
  return 0;
}

int backtest_kis(ssl::context& tls, const std::string& symbol, bool demo) {
  namespace kis = algotradelib::kis;

  kis::KisConfig config;
  kis::KisAccount account;
  kis_credentials::load_environment(demo, config, &account);

  auto client = std::make_shared<kis::KisBlockingClient>(tls, std::move(config), kis_credentials::paced_options());
  BlockingSession<kis::KisBlockingClient> session(std::move(client), std::move(account));
  return backtest_with(session, symbol);
}

int backtest_tossinvest(ssl::context& tls, const std::string& symbol, const char* sequence) {
  namespace toss = algotradelib::tossinvest;

  toss::TossConfig config;
  config.from_json_text(env_credentials::login<toss::TossBlockingClient>(false), "environment variables");
  auto client = std::make_shared<toss::TossBlockingClient>(tls, std::move(config));

  std::int64_t selected = 0;
  if (sequence != nullptr) {
    selected = std::strtoll(sequence, nullptr, 10);
  } else {
    auto accounts = algotradelib::list_accounts(*client);
    if (!accounts || accounts.value().empty()) {
      std::cerr << "could not discover a Toss account\n";
      return 1;
    }
    selected = accounts.value().front().selector_;
  }

  BlockingSession<toss::TossBlockingClient> session(std::move(client), selected);
  return backtest_with(session, symbol);
}

} // namespace

int main(int argc, char** argv) {
  const bool demo = !kis_credentials::take_real(argc, argv);
  const std::string broker = argc > 1 ? argv[1] : "";
  if (broker != "kis" && broker != "tossinvest") {
    std::cerr
      << "usage: example-backtest-broker <kis|tossinvest> [symbol] [account-sequence] [--real]\n\n"
      << "Fetches history and replays it. Places no order: the engine has no session to send to.\n"
      << "KIS is demo without --real; Toss has no demo.\n";
    return 2;
  }
  const std::string symbol = argc > 2 ? argv[2] : "005930";

  try {
    const auto tls = algotradelib::network::verified_tls();

    if (broker == "kis") {
      return backtest_kis(*tls, symbol, demo);
    }
    return backtest_tossinvest(*tls, symbol, argc > 3 ? argv[3] : nullptr);
  } catch (const std::exception& exception) {
    std::cerr << "example failed: " << exception.what() << '\n';
    return 1;
  }
}
