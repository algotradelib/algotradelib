/**
 * @file
 * @brief The live program to copy: KIS, Kiwoom or Toss, journalled, recoverable, stoppable.
 *
 * ```
 * example-live-program <kis|kiwoom|toss> <symbol> [--real] [--live] [--journal PATH]
 *                      [--control PATH] [--toss-account SEQUENCE] [--credentials DIR]
 *                      [--market-data kis|toss] [--kiwoom-account LABEL] [--tokens DIR]
 * ```
 *
 * Without `--live` it **observes**: real market data, holdings and orders run through the real
 * pipeline, guard and gates, and the send step goes to an executor that holds no session, so nothing
 * can leave. With `--live` it trades, through a journal, after recovering whatever a previous run
 * left owed.
 *
 * **KIS and Kiwoom are demo without `--real`**, which chooses the login: the real account's file or
 * variables (`network/login_variables.hpp`). `--live` alone trades the demo account. **Toss has no
 * paper-trading environment**: `toss --live` trades real money.
 *
 * **KIS credentials and market data** (`kis_credentials.hpp`). With a credentials directory
 * (`--credentials DIR`, else `ATL_CREDENTIALS_DIR`) KIS reads `DIR/kis/demo.json` or `real.json`.
 * A KIS demo host refuses reference data and the calendar (`EGW02006`), so on demo the market reads
 * go to a second session that cannot trade:
 * - `--market-data kis`, the default on demo when `DIR/kis/real.json` exists: the real account's keys
 *   with an empty `KisAccount`;
 * - `--market-data toss`: Toss from `DIR/tossinvest/real.json`, with no account selected. The price
 *   band and reference data are then Toss's, which can differ from KIS's (after the close Toss
 *   publishes the next session's band, KIS keeps the day's): KIS may refuse an order clamped to
 *   Toss's band.
 *
 * Without a directory, or without `DIR/kis/real.json`, the demo session reads its own market data,
 * and stops at reference data. With `kis/real.json` the run reads reference data and the calendar
 * through the real keys, so the market phase is known and, with `--live`, the strategy trades.
 * Every KIS client here is paced at one request a second (`kis_credentials::paced_options`): KIS
 * refuses faster reads (`EGW00201`), and the calendar's pages take about 20 s at startup.
 * The Kiwoom client is paced the same way (`kiwoom_credentials::paced_options`): Kiwoom refuses a
 * second request to the same API at once (`1700`), and a quote and a price-limit read are one API.
 *
 * **Kiwoom credentials** (`kiwoom_credentials.hpp`). Kiwoom issues one key per account, so with a
 * directory Kiwoom reads `DIR/kiwoom/demo-<label>.json` (or `real-<label>.json` with `--real`),
 * the label from `--kiwoom-account` (default `kr`). With a directory, the `KIWOOM_*` variables are not
 * read; without one they are, and `--kiwoom-account` is refused.
 *
 * Toss reads its environment variables, so `--credentials` given to it is refused rather than ignored.
 *
 * **Access tokens** are shared through files in `--tokens DIR` (default `atl-tokens`, created private;
 * on Windows, as private as the folder it is in), one per broker, environment and key, so a restart or a
 * second program on the same key uses the token already issued: KIS issues one a minute per key, and a
 * new Toss token revokes the one before it. Keep the folder as private as the credentials.
 * KIS's trading calendar is shared the same way, for the day, through `atl-calendars` in the folder that holds the token folder (inside `DIR` when it is given as `DIR/`).
 *
 * The broker-free part -- the order of journal, recovery, loop and report -- is `live_program.hpp`,
 * which the test suite drives against an in-memory session. This file only chooses a broker and a
 * strategy. The strategy is deliberately trivial: `HoldsShares`, one share held. Replace it with yours,
 * and its limits in `settings_for`; on KIS and Toss nothing else has to change. On Kiwoom two
 * statements are yours to make before it can place (see `run_kiwoom`).
 */

#include "env_credentials.hpp"
#include "kis_credentials.hpp"
#include "kiwoom_credentials.hpp"
#include "live_program.hpp"

#include <algotradelib/kis>
#include <algotradelib/kiwoom>
#include <algotradelib/network>
#include <algotradelib/tossinvest>

#include <boost/asio/ssl/context.hpp>

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace ssl = boost::asio::ssl;
namespace atl = algotradelib;
namespace runner = algotradelib::runner;
namespace strategy = algotradelib::strategy;

/** @brief What the command line said. */
struct Arguments {
  std::string broker_;
  std::string symbol_;
  bool real_{false};
  bool live_{false};
  std::optional<std::string> journal_;
  std::optional<std::string> control_;
  std::optional<std::int64_t> toss_account_;
  std::optional<std::filesystem::path> credentials_;
  bool credentials_from_flag_{false};
  std::optional<std::string> market_data_;
  std::optional<std::string> kiwoom_account_;
  std::optional<std::string> tokens_;
};

/**
 * @brief The strategy this program runs: one share, held. The struct a consumer replaces.
 *
 * It states the same target on every bar of its instrument, so it buys once and then sends nothing while the
 * holding matches, including after a restart.
 */
struct HoldsShares {
  /** @brief The instrument to hold; bars of any other are ignored. */
  atl::InstrumentId instrument_;
  /** @brief The shares to hold. */
  atl::Decimal64 quantity_;

  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    if (!(bar.instrument_ == instrument_)) {
      return;
    }
    strategy::TargetPosition target;
    target.instrument_ = instrument_;
    target.target_quantity_ = quantity_;
    target.tag_ = "hold";
    ctx.submit(target);
  }
};

/** @brief The strategy this program runs, for `instrument`. */
HoldsShares strategy_for(const atl::InstrumentId& instrument) {
  return HoldsShares{instrument, atl::Decimal64::parse("1")};
}

/**
 * @brief Settings for one instrument, with every age the loop asks about stated.
 *
 * The limits are sized for one share on purpose. A consumer's own limits belong to their strategy.
 */
live_program::Settings settings_for(const atl::InstrumentId& instrument) {
  live_program::Settings settings;
  settings.universe_ = {instrument};

  settings.limits_.max_order_notional_ = atl::Decimal64::parse("500000");
  settings.limits_.max_position_quantity_ = atl::Decimal64::parse("1");
  settings.limits_.max_orders_per_window_ = 2;

  // At start the strategy is shown the history, but only the newest closed bar's decision can be sent. After that a
  // day's bar is fed once, at the first poll after midnight KST. A minute-bar strategy sets `bar_interval_`.
  settings.schedule_.bars_ = std::chrono::minutes(1);
  settings.schedule_.holdings_ = std::chrono::seconds(30);
  settings.schedule_.working_orders_ = std::chrono::seconds(30);
  // A band is a per-trading-day value; refresh it well inside a session.
  settings.schedule_.price_limits_ = std::chrono::minutes(10);
  // The calendar keeps its six-hour default.

  // Holdings older than four missed polls stop sizing; a band older than two missed polls stops clamping.
  settings.maximum_portfolio_age_ = std::chrono::minutes(2);
  settings.maximum_price_limits_age_ = std::chrono::minutes(20);
  return settings;
}

/** @brief Keeps letters, digits and `-`, so an account label can name a file. */
std::string file_safe(std::string text) {
  for (auto& ch : text) {
    if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '-') {
      ch = '_';
    }
  }
  return text;
}

/**
 * @brief Names the journal after the account, and scopes it to broker, environment and account.
 *
 * The scope is written into the journal's header, and a file whose header names another scope
 * refuses to open. So a demo journal cannot be continued by a live run, and one account's unresolved
 * orders cannot be read as another's.
 */
void name_journal(
  live_program::Settings& settings, const Arguments& arguments, const std::string& broker, bool demo,
  const std::string& account
) {
  settings.journal_scope_ = broker + ':' + (demo ? "demo" : "live") + ':' + account;
  const std::string stem = "atl-" + broker + '-' + (demo ? "demo" : "live") + '-' + file_safe(account);
  settings.journal_path_ = arguments.journal_ ? *arguments.journal_ : stem + ".jsonl";
  settings.control_file_ = arguments.control_ ? *arguments.control_ : stem + ".stop";
}

/** @brief Prints what is about to happen, before anything is read or sent. */
void announce(const Arguments& arguments, const live_program::Settings& settings, bool demo) {
  std::cout << "broker     : " << arguments.broker_ << (demo ? " (demo)" : " (LIVE ACCOUNT)") << '\n';
  if (demo) {
    std::cout << "             demo by default; --real chooses the real account\n";
  }
  std::cout
    << "instrument : " << arguments.symbol_ << '\n'
    << "mode       : " << (arguments.live_ ? "TRADE -- orders will be sent" : "observe") << '\n'
    << "limits     : at most " << settings.limits_.max_position_quantity_->str() << " share(s), "
    << settings.limits_.max_order_notional_->str() << " per order\n";
  if (settings.default_route_ != atl::Venue::UNSPECIFIED) {
    std::cout << "route      : " << atl::venue_name(settings.default_route_) << '\n';
  }
  if (arguments.live_) {
    std::cout << "journal    : " << settings.journal_path_ << " (scope " << settings.journal_scope_ << ")\n";
  }
}

/** @brief The store every client of this run shares its access token through. */
std::shared_ptr<atl::network::TokenStore> token_store(const Arguments& arguments) {
  return std::make_shared<atl::network::FileTokenStore>(arguments.tokens_ ? *arguments.tokens_ : "atl-tokens");
}

/** @brief The cache every KIS client of this run shares the trading calendar through. */
std::shared_ptr<atl::network::CalendarCache> calendar_cache(const Arguments& arguments) {
  const std::filesystem::path tokens = arguments.tokens_ ? *arguments.tokens_ : "atl-tokens";
  return std::make_shared<atl::network::FileCalendarCache>((tokens.parent_path() / "atl-calendars").string());
}

/** @brief Runs the chosen mode, installing the signal stop for the run's duration. */
template <typename Session, typename MarketData>
int run(
  Session& session, MarketData& market_data, const atl::InstrumentId& instrument,
  const live_program::Settings& settings, bool live
) {
  runner::StopSource stop;
  runner::SignalStop::install(stop);
  const auto exit = live ?
    live_program::trade(session, market_data, strategy_for(instrument), settings, stop, std::cout) :
    live_program::observe(session, market_data, strategy_for(instrument), settings, stop, std::cout);
  runner::SignalStop::uninstall();
  return static_cast<int>(exit);
}

/** @brief Runs the chosen mode with one session for everything. */
template <typename Session>
int run(Session& session, const atl::InstrumentId& instrument, const live_program::Settings& settings, bool live) {
  return run(session, session, instrument, settings, live);
}

int run_kis(ssl::context& tls, const Arguments& arguments) {
  namespace kis = algotradelib::kis;

  kis::KisConfig config;
  kis::KisAccount account;
  kis_credentials::load(arguments.credentials_, !arguments.real_, config, &account, std::cout);
  const bool demo = config.is_demo_;

  const atl::InstrumentId instrument{atl::Country::KR, atl::Venue::COMBINED, arguments.symbol_};
  auto settings = settings_for(instrument);
  name_journal(settings, arguments, "kis", demo, account.account_number_ + '-' + account.product_code_);
  announce(arguments, settings, demo);

  const auto tokens = token_store(arguments);
  const auto calendars = calendar_cache(arguments);
  atl::BlockingSession<kis::KisBlockingClient> session(
    std::make_shared<kis::KisBlockingClient>(
      tls, std::move(config), kis_credentials::paced_options(), tokens, calendars
    ),
    std::move(account)
  );

  // This session has no account, so an order or account read sent through it is refused before any I/O.
  if (arguments.market_data_ == "toss") {
    if (!demo) {
      // Toss publishes the next session's band after the close, before KIS does.
      throw std::runtime_error("--market-data toss is for a KIS demo run only");
    }
    if (!arguments.credentials_) {
      throw std::runtime_error("--market-data toss reads tossinvest/real.json; give --credentials DIR");
    }
    const auto path = *arguments.credentials_ / "tossinvest" / "real.json";
    algotradelib::tossinvest::TossConfig toss_config;
    toss_config.from_json(path.string());
    atl::BlockingSession<algotradelib::tossinvest::TossBlockingClient> market_data(
      std::make_shared<algotradelib::tossinvest::TossBlockingClient>(
        tls, std::move(toss_config), atl::network::HttpClientOptions{}, tokens
      ),
      0
    );
    std::cout << "market data: toss " << path.string() << " (no account: cannot trade)\n";
    return run(session, market_data, instrument, settings, arguments.live_);
  }
  if (!demo && arguments.market_data_ == "kis") {
    throw std::runtime_error("--market-data kis is for a demo run; a live run reads its own market data");
  }
  if (demo) {
    auto market_config = kis_credentials::market_data_config(arguments.credentials_);
    if (market_config) {
      atl::BlockingSession<kis::KisBlockingClient> market_data(
        std::make_shared<kis::KisBlockingClient>(
          tls, std::move(*market_config), kis_credentials::paced_options(), tokens, calendars
        ),
        kis::KisAccount{}
      );
      std::cout
        << "market data: kis " << (*arguments.credentials_ / "kis" / "real.json").string()
        << " (no account: cannot trade)\n";
      return run(session, market_data, instrument, settings, arguments.live_);
    }
    if (arguments.market_data_ == "kis") {
      throw std::runtime_error(
        arguments.credentials_ ?
          "--market-data kis reads kis/real.json, and there is none" :
          "--market-data kis reads kis/real.json; give --credentials DIR"
      );
    }
    std::cout
      << "market data: the demo account's own (no kis/real.json); a demo host refuses\n"
      << "             reference data, so this run stops there\n";
  }
  return run(session, instrument, settings, arguments.live_);
}

int run_kiwoom(ssl::context& tls, const Arguments& arguments) {
  namespace kiwoom = algotradelib::kiwoom;

  kiwoom::KiwoomConfig config;
  kiwoom_credentials::load(arguments.credentials_, arguments.kiwoom_account_, !arguments.real_, config, std::cout);
  // Kiwoom does not say whether the venue filters the positions or only values them, so holdings are refused until
  // you state both scopes. Measure first: run `example-kiwoom-account` for KRX, then for NXT.
  config.holdings_venue_ = atl::Venue::KRX;
  // Without the sellable scope the guard refuses every sell, a flatten's closing sell included.
  // config.holdings_position_scope_ = kiwoom::KiwoomPositionScope::WHOLE_HOLDING;
  // config.holdings_sellable_scope_ = kiwoom::KiwoomSellableScope::WHOLE_HOLDING;
  const bool demo = config.is_demo_;

  atl::BlockingSession<kiwoom::KiwoomBlockingClient> session(
    std::make_shared<kiwoom::KiwoomBlockingClient>(
      tls, std::move(config), kiwoom_credentials::paced_options(), token_store(arguments)
    ),
    kiwoom::KiwoomAccount{}
  );
  // Kiwoom takes no account number (the key is the account), so the journal is named by the one Kiwoom reports.
  const auto accounts = session.accounts();
  if (!accounts || accounts.value().empty()) {
    std::cerr
      << "could not read which account this Kiwoom key drives"
      << (accounts ? std::string() : ": " + accounts.error().message_) << '\n';
    return static_cast<int>(live_program::Exit::ACCOUNT_UNRESOLVED);
  }

  const atl::InstrumentId instrument{atl::Country::KR, atl::Venue::COMBINED, arguments.symbol_};
  auto settings = settings_for(instrument);
  // A Kiwoom order must name its venue, and a strategy's orders name none. `Venue::NXT` is Nextrade; `Venue::COMBINED`
  // is SOR, which has not been observed on a demo account.
  settings.default_route_ = atl::Venue::KRX;
  name_journal(settings, arguments, "kiwoom", demo, accounts.value().front().display_number_);
  announce(arguments, settings, demo);
  std::cout
    << "note       : on Kiwoom this program places nothing yet -- holdings need a stated\n"
    << "             scope, and the market phase is unknown without a calendar\n";
  return run(session, instrument, settings, arguments.live_);
}

int run_toss(ssl::context& tls, const Arguments& arguments) {
  namespace toss = algotradelib::tossinvest;

  toss::TossConfig config;
  config.from_json_text(env_credentials::login<toss::TossBlockingClient>(false), "environment variables");
  std::cout << "credentials: environment variables (Toss reads no credentials directory)\n";
  auto client = std::make_shared<toss::TossBlockingClient>(
    tls, std::move(config), atl::network::HttpClientOptions{}, token_store(arguments)
  );

  // Toss selects an account by sequence number: with several, the program does not guess which should trade.
  const int unresolved = static_cast<int>(live_program::Exit::ACCOUNT_UNRESOLVED);
  auto accounts = atl::list_accounts(*client);
  if (!accounts || accounts.value().empty()) {
    std::cerr
      << "could not list the accounts these Toss credentials reach"
      << (accounts ? std::string() : ": " + accounts.error().message_) << '\n';
    return unresolved;
  }
  if (!arguments.toss_account_ && accounts.value().size() > 1) {
    std::cerr
      << "these Toss credentials reach " << accounts.value().size() << " accounts; choose one with --toss-account:\n";
    for (const auto& account : accounts.value()) {
      std::cerr << "  --toss-account " << account.selector_ << "   (" << account.type_ << ")\n";
    }
    return unresolved;
  }
  auto chosen = accounts.value().front();
  if (arguments.toss_account_) {
    bool found = false;
    for (const auto& account : accounts.value()) {
      if (account.selector_ == *arguments.toss_account_) {
        chosen = account;
        found = true;
      }
    }
    if (!found) {
      std::cerr << "no Toss account has sequence " << *arguments.toss_account_ << '\n';
      return unresolved;
    }
  }
  if (chosen.display_number_.empty()) {
    std::cerr
      << "Toss reported no account number for sequence " << chosen.selector_
      << ", so the journal could not be named after the account\n";
    return unresolved;
  }

  const atl::InstrumentId instrument{atl::Country::KR, atl::Venue::COMBINED, arguments.symbol_};
  auto settings = settings_for(instrument);
  // The account number, not the sequence: two credential sets can both have a sequence 1.
  name_journal(settings, arguments, "toss", false, chosen.display_number_);
  announce(arguments, settings, false);
  std::cout << "note       : Toss has no paper-trading environment; --live trades real money\n";

  atl::BlockingSession<toss::TossBlockingClient> session(std::move(client), chosen.selector_);
  return run(session, instrument, settings, arguments.live_);
}

/** @brief Parses the command line, or explains it. */
std::optional<Arguments> parse(int argc, char** argv) {
  Arguments arguments;
  const int given = argc;
  try {
    arguments.credentials_ = kis_credentials::take_directory(argc, argv);
    arguments.credentials_from_flag_ = argc != given;
    arguments.kiwoom_account_ = kiwoom_credentials::take_label(argc, argv);
  } catch (const std::runtime_error& error) {
    std::cerr << "example-live-program: " << error.what() << '\n';
    return std::nullopt;
  }
  std::vector<std::string> positional;
  for (int i = 1; i < argc; ++i) {
    const std::string argument = argv[i];
    const bool has_value = i + 1 < argc;
    if (argument == "--real") {
      arguments.real_ = true;
    } else if (argument == "--live") {
      arguments.live_ = true;
    } else if (argument == "--journal" && has_value) {
      arguments.journal_ = argv[++i];
    } else if (argument == "--control" && has_value) {
      arguments.control_ = argv[++i];
    } else if (argument == "--tokens" && has_value) {
      arguments.tokens_ = argv[++i];
    } else if (argument == "--toss-account" && has_value) {
      arguments.toss_account_ = std::strtoll(argv[++i], nullptr, 10);
    } else if (argument == "--market-data" && has_value) {
      arguments.market_data_ = argv[++i];
      if (*arguments.market_data_ != "kis" && *arguments.market_data_ != "toss") {
        return std::nullopt;
      }
    } else if (argument.rfind("--", 0) == 0) {
      return std::nullopt;
    } else {
      positional.push_back(argument);
    }
  }
  if (positional.size() != 2) {
    return std::nullopt;
  }
  arguments.broker_ = positional[0];
  arguments.symbol_ = positional[1];
  if (arguments.broker_ != "kis" && arguments.broker_ != "kiwoom" && arguments.broker_ != "toss") {
    return std::nullopt;
  }
  // A setting the chosen broker would ignore is refused, or it could trade another account.
  if (arguments.market_data_ && arguments.broker_ != "kis") {
    return std::nullopt;
  }
  if (arguments.credentials_from_flag_ && arguments.broker_ == "toss") {
    return std::nullopt;
  }
  if (arguments.kiwoom_account_ && arguments.broker_ != "kiwoom") {
    return std::nullopt;
  }
  return arguments;
}

} // namespace

/**
 * @brief Chooses a broker from the command line and observes or trades through it.
 * @param argc The argument count.
 * @param argv The arguments.
 * @return A `live_program::Exit` value, 64 for a usage error, or 70 if an exception escaped (what was
 *   in flight may then be unknown).
 */
int main(int argc, char** argv) {
  const auto arguments = parse(argc, argv);
  if (!arguments) {
    std::cerr
      << "usage: example-live-program <kis|kiwoom|toss> <symbol> [--real] [--live] [--journal PATH]\n"
      << "                            [--control PATH] [--toss-account SEQUENCE]\n"
      << "                            [--credentials DIR] [--market-data kis|toss]\n"
      << "                            [--kiwoom-account LABEL] [--tokens DIR]\n\n"
      << "Without --live it observes: nothing can be sent. KIS and Kiwoom are demo without\n"
      << "--real; Toss has no demo, so toss --live trades real money.\n";
    return 64;
  }

  try {
    const auto tls = atl::network::verified_tls();

    if (arguments->broker_ == "kis") {
      return run_kis(*tls, *arguments);
    }
    if (arguments->broker_ == "kiwoom") {
      return run_kiwoom(*tls, *arguments);
    }
    return run_toss(*tls, *arguments);
  } catch (const std::exception& exception) {
    std::cerr << "example-live-program: " << exception.what() << '\n';
    return 70;
  }
}
