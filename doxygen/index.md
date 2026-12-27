> **AI-GENERATED DOCUMENTATION**
> 
> This documentation was generated with the assistance of AI and may contain inaccuracies.

## Overview

A C++ library for algorithmic trading through broker APIs — currently Korea Investment &
Securities (KIS), Kiwoom Securities and Toss Securities in Korea, Alpaca for US equities, and Upbit for KRW crypto markets.

Header-only, consumed through CMake. A strategy is a plain struct that performs no I/O and names no
broker, so one source is replayed against history, dry-run with no credentials, and then run live
without being rewritten — against KIS, Toss, Kiwoom, Alpaca or Upbit, where a runner needs a few statements from you
first (see "Brokers and accounts"). Selecting a broker is choosing a type parameter.

> **This library sends real orders to real accounts.** It has placed orders on KIS and Kiwoom demo
> accounts and the Alpaca paper account, but has not yet run end to end on a real account. It is in development (`0.0.0.9000`, no
> release yet). Rehearse on a demo account first, and read "Brokers and accounts" and the Disclaimer
> below before you do.

## Architecture

![How the modules depend on one another](figures/architecture.png)

Blue is what you bring; orange is the side that talks to a broker, and its HTTP and TLS code is in
network and the adapters. Green reaches no transport header and
instantiates no adapter or TLS code — asserted at compile time, not by convention, so there is no
instantiated code path from a backtest to a market. It does **not** mean libssl is off the link
line; the package exports one interface target for every consumer, as the prerequisites below
explain. The [architecture vignette](vignettes/architecture.md) has the full picture, the dependency rule
underneath it, and what that compile-time claim does and does not cover.

## Prerequisites

| Dependency | Floor | Needed for |
| --- | --- | --- |
| A C++17 compiler | — | everything |
| CMake | 3.10 for the library, **3.16** for the consumer example below, 3.19 for the tests | everything |
| Boost | 1.87, component `json` | everything (see below for where to get it) |
| OpenSSL | 3.0; 3.2 on Windows | everything (see below) |

Three of those floors are worth a sentence each.

**The CMake numbers are not a typo.** The library itself configures under 3.10, so an existing
project on an old CMake can consume it. The consumer `CMakeLists.txt` shown below asks for 3.16,
which is simply a saner floor to start a new project on. Lower it to 3.10 in your own project if you
need to; nothing here requires the newer version. Building this
repository's tests needs 3.19, for Catch2's test discovery, and downloads Catch2 if it is not installed.
The commands on this page use `cmake -S . -B build`, which needs 3.13, and `ctest --test-dir`, which needs
3.20; on an older CMake, configure from inside the build directory and run `ctest` there.

**OpenSSL's floor is an API minimum, not a recommendation.** The headers call OpenSSL directly only
to set the TLS server name, which OpenSSL has offered since long before 3.0, and on Windows to read the
system's certificates, which needs 3.2; everything else goes through Boost.Asio's `ssl` layer.
So the build accepts 3.0, and 3.2 on Windows. But upstream support for 3.0 ended in
September 2026: for anything that trades, use 3.5, the long-term support line (supported until April
2030), or a distribution package that still receives security fixes. The tests have been built against
3.6 and 4.0 (Homebrew), and the coverage workflow builds them against Ubuntu 24.04's 3.0 package.
Homebrew's `openssl@3` is keg-only: if CMake does not find it, pass
`-DOPENSSL_ROOT_DIR=$(brew --prefix openssl@3)`.

**Boost 1.87 is newer than many Linux distributions ship** (Ubuntu 24.04 has 1.83).
Homebrew has it; elsewhere, build Boost from source, or configure this repository with `-DATL_FETCH_DEPS=ON` (CMake 3.24), which downloads Boost 1.87 into the build tree, and Catch2 when the tests are on, and installs nothing.
OpenSSL is never fetched.

**Boost and OpenSSL are required even for a backtest that touches no network.** The library exports
one interface target for every consumer, so an offline program still links `libssl`, `libcrypto` and
`boost_json`. That is measured, not assumed — inspecting a dry-run binary's dynamic dependencies
shows them. What is genuinely true is the narrower claim above: a dry run or a replay instantiates
no adapter and no transport code, asserted at compile time by `tests/test-runner-isolation.cpp`.

## Install

### As a submodule

```sh
git submodule add https://github.com/algotradelib/algotradelib.git libs/algotradelib
git submodule update --init --recursive
```

```cmake
cmake_minimum_required(VERSION 3.16)
project(my_alpha LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)

add_subdirectory(libs/algotradelib)

add_executable(my_alpha src/main.cpp)
target_link_libraries(my_alpha PRIVATE algotradelib::algotradelib)
```

That is the whole of it. `ATL_BUILD_EXAMPLES` and `ATL_BUILD_TESTS` default to `OFF`, so a submodule
build compiles nothing but your own sources against the headers.

### As an installed package

```sh
cmake -S . -B build -DCMAKE_INSTALL_PREFIX=/your/prefix
cmake --build build --target install
```

```cmake
find_package(algotradelib REQUIRED)
target_link_libraries(my_alpha PRIVATE algotradelib::algotradelib)
```

Configure your project with `-DCMAKE_PREFIX_PATH=/your/prefix` if that is not a location CMake already searches.

### Checking the version

`<algotradelib/version>` (also included by `<algotradelib/core>`) defines `ATL_VERSION_MAJOR`,
`ATL_VERSION_MINOR`, `ATL_VERSION_PATCH` and `ATL_VERSION_DEV`, and `ATL_VERSION_STRING`. The header is
the only place the version is written; CMake reads it, so the package version always agrees.

```cpp
#include <algotradelib/version>

#if ATL_VERSION >= ATL_VERSION_ENCODE(0, 1, 0)
// something 0.1.0 added
#endif
```

`ATL_VERSION` encodes the release only, as `BOOST_VERSION` does. `ATL_VERSION_DEV` is 0 for a release
and otherwise marks unreleased work after it: today's `0.0.0.9000` is the development version before
any release.

### Build options

| Option | Default | Effect |
| --- | --- | --- |
| `ATL_BUILD_EXAMPLES` | `OFF` | the `example-*` programs in `examples/` |
| `ATL_BUILD_TESTS` | `OFF` | the Catch2 suite in `tests/` |
| `ATL_ENABLE_COVERAGE` | `OFF` | coverage instrumentation for that suite (Clang or GCC) |
| `ATL_FETCH_DEPS` | `OFF` | download Boost, and Catch2 when the tests are on, instead of finding them; installs nothing (CMake 3.24; the CI uses it) |

To build and run the library's own checks:

```sh
cmake -S . -B build -DATL_BUILD_EXAMPLES=ON -DATL_BUILD_TESTS=ON
cmake --build build
ctest --test-dir build/tests --output-on-failure
```

## Using it

A strategy receives events and emits intents. It holds no session, so this same struct runs in all
three configurations below.

```cpp
#include <algotradelib/strategy>

using namespace algotradelib;

struct MyStrategy {
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    strategy::TargetPosition target;
    target.instrument_ = bar.instrument_;
    target.target_quantity_ = Decimal64::parse("10");
    ctx.submit(target); // state a position, not an order
  }
};
```

**Replay it against history.** `Backtester` is `Runner` with a replay clock and a fill model; the
fill never comes from the bar that produced the order, so the lookahead discipline is structural.

```cpp
#include <algotradelib/backtest>

backtest::Backtester<MyStrategy> engine(MyStrategy{}, config, fills);
for (const auto& bar : series.bars_) {
  engine.feed(strategy::make_bar_event(series.instrument_, series.interval_, series.stamp_, bar));
}
engine.finish();
const auto report = backtest::summarize(engine.result(), engine.fills(), periods_per_year);
```

[`examples/example-backtest-offline.cpp`](https://github.com/algotradelib/algotradelib/blob/main/examples/example-backtest-offline.cpp) does this offline
for a strategy of its own, at two bar granularities and at no cost, and prints each report with its caveats.

**Run it live.** Copy [`examples/example-live-program.cpp`](https://github.com/algotradelib/algotradelib/blob/main/examples/example-live-program.cpp) with
the four headers it includes ([`live_program.hpp`](https://github.com/algotradelib/algotradelib/blob/main/examples/live_program.hpp),
[`env_credentials.hpp`](https://github.com/algotradelib/algotradelib/blob/main/examples/env_credentials.hpp),
[`kis_credentials.hpp`](https://github.com/algotradelib/algotradelib/blob/main/examples/kis_credentials.hpp) and
[`kiwoom_credentials.hpp`](https://github.com/algotradelib/algotradelib/blob/main/examples/kiwoom_credentials.hpp)), and replace the strategy — `HoldsShares`, one
share held — with yours. It is the production path, for KIS and Toss (on Kiwoom it observes, and places
nothing until you state what its holdings inquiry covers and give the runner a trading calendar, since
Kiwoom publishes none; lifting the market-phase limit instead would send a daily strategy's decisions
at midnight, where brokers reject them):

```sh
export KIS_DEMO_API_KEY=... KIS_DEMO_SECRET_KEY=... KIS_DEMO_ACCOUNT_NUMBER=...
./build/bin/example-live-program kis 005930 # observe: nothing can be sent
./build/bin/example-live-program kis 005930 --live # may send orders to the demo account, through a journal
```

`--real` reads the real login instead, from `KIS_API_KEY`, `KIS_SECRET_KEY` and `KIS_ACCOUNT_NUMBER`.
[The login variables](@ref login_variables.hpp) of every broker are on one page.

On demo these two stop at reference data, which a KIS demo host refuses, unless market data comes from
elsewhere, as below.

Or keep each account's keys in its own file and pass the directory: `--credentials DIR` (or
`ATL_CREDENTIALS_DIR`) reads `DIR/kis/demo.json`, or `real.json` with `--real`. On demo, market data
then comes from `real.json` through a session with no account, because a KIS demo host refuses
reference data and the calendar; `--market-data toss` reads it from Toss instead (demo only). With
either, a demo run knows the market phase, so `--live` places demo orders. Kiwoom issues one key per
account, so it reads `DIR/kiwoom/demo-<label>.json` (`real-` with `--real`), the label chosen
with `--kiwoom-account` (default `kr`). With a directory, neither broker reads its environment keys. See
"Credentials from files" in [Talking to a broker directly](vignettes/broker-clients.md).

Without `--live` the runner is bound with `live::bind_observer`, which has nothing to send through.
With it, `live_program::trade` does what a restartable run needs, in the order it needs it:

```cpp
runner::FileJournal journal(settings.journal_path_, settings.journal_scope_); // one per account
if (!journal.open()) { /* a runner that cannot record what it sends does not send */ }

auto bound = live::bind_journaled(
  session, journal, std::move(strategy), settings.limits_,
  live::default_series_capacity, settings.default_route_ // where unrouted orders go; Kiwoom: KRX
);
const auto recovery = runner::recover_runner(bound, journal); // printed; a global halt stops here
// ... reference data for each instrument, then:
live::SessionSource<Session, runner::FileJournal> source(session, settings.universe_);
source.set_journal(journal); // lets the listings it reads resolve the journal

runner::PollingLoop<decltype(bound), decltype(source), Clock> loop(bound, source, settings.schedule_);
loop.set_maximum_portfolio_age(settings.maximum_portfolio_age_); // every age stated
loop.set_maximum_price_limits_age(settings.maximum_price_limits_age_);
loop.set_closing_wait(settings.closing_wait_); // a withdraw waits for its reads
loop.set_owed_order_limit(settings.owed_order_limit_); // exit 8 below
loop.set_control_file(runner::FileStopChannel(settings.control_file_)); // echo withdraw > it
const auto report = loop.run(stop); // stop also comes from SIGINT / SIGTERM
// ... the report, its notes, and closing_complete()
```

The journal is named after the account and scoped to broker, demo or live, and account, so a demo
journal refuses to continue as a live one. The exit code tells the endings apart: 0 clean, 1 a closing
pass that did not get everything out, 2 journal refused, 3 recovery halted (the program prints the
manual procedure), 4 reference data unreadable, 5 polling abandoned, 6 a local failure during the run
(usually a journal write; read the broker's order list), 7 the account could not be settled (a Toss
key reaching several accounts needs `--toss-account`), 8 the run stopped placing by itself because an
order has been owed too long with nobody able to account for it (do not restart it: read the broker's
lists first), 64 a usage error, 70 an exception escaped (what
was in flight may then be unknown). Within an iteration the loop polls the order
list, then holdings, then bars, of whichever are due, so every bar reaches the strategy against an
account already read (when that read succeeded; a failed one holds sending, not the bars). At start the
strategy is shown the history read, but only the newest closed bar's decision can be sent: at once if
the market is open; otherwise an opening order waits for the first open iteration and an exit is sent,
and kept if the broker refuses it. After that a daily bar is fed at the first poll after midnight KST,
its session over, under the same rule.
The buying-power guard is left off, its default. **On Kiwoom it places nothing as shipped** — see "Brokers and accounts" below.
[Recovering after a crash](vignettes/recovering-after-a-crash.md) explains each step, the report
`recover_runner` returns, and the five verdicts a sweep of the broker's lists gives.

Bars reach a replay either from a broker (`example-backtest-broker` fetches real history through KIS,
with real-account keys and `--real` since a KIS demo host refuses the reference data it reads
first, or through Toss) or from `Bar` values you construct yourself. This library reads no files on purpose: parsing
somebody's CSV is not a thing it can do honestly for everyone, and it belongs in your project where
its assumptions are yours.

Seven of the programs in `examples/` need no credentials, no network and no broker at all, and are
the fastest way to see each layer work: `example-strategy-dryrun`, `example-backtest-offline`,
`example-inverse-fund`, `example-live-loop`, `example-order-journal`,
`example-analytics-offline` and `example-rate-limit-stats`. `example-kis-place-order` is offline too
— it constructs and prints an `OrderRequest` and can send nothing. The rest read credentials from
[environment variables](@ref login_variables.hpp), and the KIS and Kiwoom ones also from a credentials directory, except
`example-backtest-broker`, which reads only the environment; the
[broker clients](vignettes/broker-clients.md) page lists which.

## Brokers and accounts

| Broker | State | Paper trading |
| --- | --- | --- |
| KIS | market data, calendar, reference data, holdings, buying power, orders (including stop-limit), order history | default (`"demo": false` for live) |
| Kiwoom | market data, reference data, buying power, orders (including stop-limit) and order history through the session; **no calendar**; **holdings refuse** until you state what its `kt00018` inquiry covers (below); **a strategy runner needs a stated route** (below) | default (`"demo": false` for live) |
| Toss | market data, calendar, reference data, holdings, buying power, orders (no stop-limit), order history | **none** |
| Alpaca | market data (IEX), calendar with session hours, reference data, holdings, orders (limit and market, day, whole shares), order history; exchange-listed US equities only; **no buying power: buys can borrow on margin** | default (`"demo": false` for live) |
| Upbit | market data, calendar (every UTC day open), reference data, holdings, buying power, orders (limit resting, IOC or FOK; market sells), order history (7-day window); KRW markets only | **none** |
| Binance | market data, calendar (every UTC day open), reference data, holdings, buying power, orders (limit GTC or IOC; market by quantity), order history (per symbol and UTC date); USDT markets only | default, the Spot testnet (`"demo": false` for live) |
| Mock | an in-memory market over bars you give: quotes, calendar, reference data, holdings, buying power, market and limit orders, order history | always: it reaches no broker |

**KIS, Kiwoom, Alpaca and Binance are demo unless you say live.** Live — the one choice that moves real money — has
to be written down: `"demo": false` in the credential document, or `is_demo_ = false` in code. Anything
unstated uses the broker's 모의투자 (paper-trading) endpoints, where live keys are refused, so a forgotten
setting fails instead of trading. A `"demo"` that is not `true` or `false` refuses to load.
No client or config reads an environment variable: `network::login_from_variables` reads [a broker's variables](@ref login_variables.hpp), demo or real as the caller says, and the examples ask for the real ones only with `--real`.

**A KIS demo account cannot read reference data or the calendar.** Its host refuses both
(`EGW02006`). Given a credentials directory with `kis/real.json`, `example-live-program` reads them,
and all market data, from the real account's keys with no account selected, or from Toss
(`--market-data toss`), while orders go to demo. Without one, a demo run stops at reference data.

**Toss has no paper-trading environment.** A Toss program with credentials trades real money; rehearse
a strategy with a replay or a dry run, or on a KIS or Kiwoom demo account, first.

**Alpaca: exchange-listed US equities, paper unless you say live.**
`<algotradelib/alpaca>` holds `alpaca::AlpacaBlockingClient` (a blocking client only), with keys from `{"key_id", "secret_key", "demo"}` in a credential document, or from `ALPACA_DEMO_API_KEY` and `ALPACA_DEMO_SECRET_KEY` (`ALPACA_API_KEY` and `ALPACA_SECRET_KEY` for live).
Live trading (`"demo": false`) is the same code path on `api.alpaca.markets`; it is supported, but the library's own checks ran on the paper account only.
It sends limit and market day orders in the regular session, in whole shares, on the US price grid (`us::equity_price_rule()`); OTC equities and any asset not listed on a US national exchange, or not active and tradable, are refused before any order request.
Before each order it also reads Alpaca's clock, and sends nothing unless the regular session is on, since Alpaca would queue a day order for the next session.
That refusal is `CANCELLED` with nothing sent, so a runner keeps the instruction: a flatten refused after the close is offered again and sent once the clock says the session is on, at a fresh price (by the runner's rules; not yet run over Alpaca).
Its calendar fills each day's session hours, so a live loop over it takes the market phase from them, across daylight saving and early closes; call `set_calendar_country(Country::US)` on its `live::SessionSource` first, or the phase stays unknown.
It declares no buying power: no Alpaca figure is cash net of resting buys without credit, so `RiskLimits::enforce_buying_power_` (off by default) would refuse every buy, and with it off a buy above the cash borrows on the account's margin.
So a live loop over it holds every placement unless `RiskLimits::run_budget_`, the run's starting cash kept in the order journal, is set; a budgeted dry run over it places.
The sellable figure is each position's `qty_available`, stated as KIS states its own (`WHOLE_HOLDING`, `DEDUCT`, not verified), and a symbol listed twice fails the holdings read; a short US equity position anywhere in the account stops the read, crypto and option rows are skipped, and the fraction of a fractional position bought elsewhere cannot be sold through the library.
Alpaca refuses a sell limit at or below the limit of a buy resting on the same symbol (its wash-trade protection, HTTP 403; a market sell, or a sell placed after the buy is cancelled, was accepted on the paper account), and a runner does not offer a refused exit again, so a strategy that states its target once loses that exit.
An opening order refused by the clock inside `OPEN` (an unscheduled closure) is kept the same way as a flatten and offered again after each newer holdings read, costing the reads before each try.

**Upbit: KRW crypto markets, no paper trading.**
`<algotradelib/upbit>` holds `upbit::UpbitBlockingClient` (a blocking client only), with keys from `{"access_key", "secret_key"}` in a credential document, or from `UPBIT_API_KEY` (the access key) and `UPBIT_SECRET_KEY`; every request is signed with a fresh HS512 token.
Upbit has no demo environment: a program with Upbit keys trades real money.
A market is `InstrumentId{Country::KR, Venue::UNSPECIFIED, "KRW-ETH"}`, quantities are decimal (lot 0.00000001), and prices follow Upbit's KRW grid with a total from 5,000 to 1,000,000,000 won.
It sends limits good till cancelled, immediate or cancel, or fill or kill, and `DAY` market sells; Upbit has no day order, so a `DAY` limit is sent as its resting limit, which stays until filled or cancelled; a market buy (Upbit sizes it in won) is refused before any request.
Every order carries `smp_type=cancel_taker`; the client cancels one order at a time and never in bulk.
A refusal Upbit documents for the call is `INVALID_ARGUMENT`; any other failure of an order call, a 418 or 429 included, leaves its outcome unknown, to be read back.
A 429 holds every request to the next second (or its `Retry-After`, if longer) and a 418 for the longer of its `Retry-After` and a wait its message states (60 seconds when neither states one), so a held request sends nothing.
Its calendar is local: every UTC day is one open session, so a live loop stays open across midnight.
Closed orders are read over at most 7 UTC dates, and a full page is marked as cut.

**Binance: USDT markets, the Spot testnet unless you say live.**
`<algotradelib/binance>` holds `binance::Client<>` (blocking, over REST), with `{"api_key", "secret_key"}` in a credential document: the API key, and its Ed25519 private key, as PEM text or the PEM's base64 body on one line; `BINANCE_DEMO_API_KEY` and `BINANCE_DEMO_SECRET_KEY` hold them as variables (`BINANCE_API_KEY` and `BINANCE_SECRET_KEY` for live).
A market is `InstrumentId{Country::KR, Venue::UNSPECIFIED, "BTCUSDT"}`, in USDT; the lot and the price tick come from Binance's filters, which also judge each order.
It sends limits good till cancelled or immediate or cancel, and market buys and sells by quantity; Binance has no day order, so a `DAY` limit is sent good till cancelled.
-1000, -1001, -1006, -1007 and a 5xx leave an order call's outcome unknown, to be read back; another 4xx is a refusal; after a 418 or 429, every request is refused unsent until its `Retry-After` (or a second) has passed.
With no `rate_limit_` set the client paces itself at `RateLimitBudget{10, 1, 2}` ([pacing](vignettes/transport-and-pacing.md)).
Order history is asked per symbol and UTC date and returns the orders created on it, read by order id through all the market's orders; a live loop reads 20 pages per date and symbol, each up to 1,000 of Binance's rows and up to its limit of kept rows (100 by default), so a market with more orders than that fails the read; commissions come from the market's trades of the date, read in a few pages, or from an order's own trades when those do not add up.
Binance takes a buy's commission from the coin bought, so holdings show less than was filled, unless the account pays it in BNB.
A journaled runner (`live::bind_journaled`) accounts for such a buy once its history row states the commission; without a journal, or with overlapping orders allowed, the buy stays unaccounted for.
A run budget books a commission in the coin against the run's holding (`fee_in` on the journal line, which an older library refuses to read) and one in BNB as zero.
Do not trade BNB itself while commissions are paid in BNB: a sell then takes more BNB than it sold, and the runner holds it for an operator.

**The mock broker reaches no broker.**
`<algotradelib/mock>` (included by no other umbrella) is a broker client like the others, `mock::MockClient` behind a `BlockingSession`, over a `mock::Market`: bars you give, a clock you drive (`mock::MarketClock`, which a polling loop waits on), and one account's cash, holdings and orders.
Orders fill by the backtest's rule (`backtest::NextBarFillModel`, with its costs) against the first bar that began at or after the instant the market accepted them, and a `DAY` order expires as in a replay.
Reference data and the trading days are what you give it, or defaults: a lot of one share and no price grid, and every date with a bar open.
It models no trading hours, price band, partial fill, settlement or short sale, and keeps cash in one currency.
It lives in memory unless it is kept in a state file (`mock::MarketFile`), for a program that runs once per command and trades one account each time.
The file records each placement, cancellation and clock move before the market makes it, and opening it again with the same bars, settings and reference data replays it to the same market; a file of another market is refused.
A market whose market orders a caller's own function prices cannot be kept, and the file keeps no scripted fault.
Its environment is always `"mock"` (`mock::environment`): it is not a broker's demo account.
`mock::MockClient` can fail a call, lose a reply or repeat a stale read on purpose, for testing what a program does with an unknown outcome.
Its calendar gives the loop a market phase, so `RiskLimits::permitted_phases_` applies as with a real broker: a daily bar stamped at the close is seen after the close (`POST_CLOSE`), which the default (`OPEN` only) does not permit.
The library's tests run one example: daily bars, a poll on every close, nothing fed as warm-up, a strategy that decides from each bar alone, and the same reference data, cash, fill model and limits; there a live run on it fills as a backtest of the same bars.
That is not a general guarantee: a poll that lands after a bar's close accepts an order later, and so may fill it later, and a callback or a check that only one side has can make them differ.

**Kiwoom's holdings need a statement from you.** `kt00018`, the inquiry holdings come from, takes a
venue and does not say whether it filters positions by venue or values them by it. Rather than guess,
the adapter refuses holdings — and so every sellable and position check — until
`KiwoomConfig::holdings_venue_` and `holdings_position_scope_` are set (and
`holdings_sellable_scope_` for checked sells). The members' documentation explains each choice.

**A Kiwoom strategy runner needs its route stated.** Kiwoom requires every order to name its venue,
and the orders a strategy produces name none, so bind the runner with a default route —
`live::bind_journaled(session, journal, strategy, limits, live::default_series_capacity, Venue::KRX)`,
or `Venue::NXT`, or `Venue::COMBINED` for Kiwoom's SOR, which every Kiwoom order endpoint documents.
Prefer KRX or NXT for now: Kiwoom's working-order listing marks a SOR order with a separate `sor_yn`
flag, which the adapter reads so that recovery after a crash recognises the order, but neither that
flag nor whether a Kiwoom demo account accepts SOR has been seen on an account (see
`SessionExecutor::default_route`). Without a route the adapter refuses each order before sending it. `example-live-program` states KRX. Kiwoom also publishes no trading calendar, so a
runner's market phase stays unknown and the default limits open no position.

**KIS: not the partner program.** The library sends `custtype P`. KIS's field reference reads `B : 법인 /
P : 개인`; its token guide groups 일반개인고객 and 일반법인고객 under the one-day client-credentials token,
apart from 제휴법인 (partner corporations: a three-month token by authorization code). That partner flow,
`custtype B` with `personalseckey` (고객식별키 for 제휴사 회원 관리), per-member `phone_number` / `ip_addr`
and `gt_uid`, is not supported.

**Order routing across both Korean books is opt-in.** At KIS an order that names no venue routes to
KRX; `Venue::COMBINED` asks for SOR, and a runner opts in by binding with `Venue::COMBINED` as its
default route. That is not the default because a KIS demo account refuses SOR, and a default that
fails on demo would stop a demo run rehearsing the live one. As at Kiwoom, prefer KRX or NXT until SOR
has been observed: whether KIS lists a SOR order back as SOR or as the venue it rested at is unknown,
and recovery after a crash depends on it (see `SessionExecutor::default_route`). A Kiwoom order must
name its venue. Toss offers no choice.

## Documentation

The [user guide](vignettes/guide.md) is eleven pages in the order they are worth reading:

| | Page | What it answers |
| --- | --- | --- |
| 1 | [Architecture](vignettes/architecture.md) | what the pieces are, and why the strategy holds no session |
| 2 | [Writing a strategy](vignettes/writing-a-strategy.md) | the handlers, warm-up, prices, reaching a broker-specific feature |
| 3 | [Binding a broker](vignettes/binding-a-broker.md) | the limits, how finely a target is chased, what killing the process does |
| 4 | [Market data](vignettes/market-data.md) | bars and paging, the stamp conventions, the price grid, the calendar |
| 5 | [Analytics conventions](vignettes/analytics-conventions.md) | two numeric types, two kinds of absence, what this layer leaves to you |
| 6 | [Reading a backtest honestly](vignettes/reading-a-backtest.md) | what the fill model assumes, and what to distrust first |
| 7 | [Running a strategy live](vignettes/running-a-strategy-live.md) | the three stops, the gates, the supervisor grace period |
| 8 | [Recovering after a crash](vignettes/recovering-after-a-crash.md) | the journal, the five verdicts, reading them under pressure |
| 9 | [The broker port](vignettes/the-broker-port.md) | `BrokerTraits`, `BrokerCaps`, order identity — read this to add a broker |
| 10 | [Talking to a broker directly](vignettes/broker-clients.md) | the KIS, Kiwoom, Toss, Alpaca and Upbit clients, and the order-safety rules |
| 11 | [Transport and request pacing](vignettes/transport-and-pacing.md) | the pacer, the traffic classes, how each broker reports a refusal |

The same pages, with the API reference, build into HTML with Doxygen, in a build directory configured
as in "Build options":

```sh
cmake --build build --target docs      # doxygen/docs/html/index.html, stamped with the version
```

The target exists when CMake finds Doxygen and this library is the top-level project; a project that
adds it with `add_subdirectory` does not get it. `doxygen doxygen/Doxyfile`, run from the repository
root, builds the same pages without the version.

## Acknowledgements

This project was developed with the assistance of generative AI tools.

## Disclaimer

algotradelib is released under the MIT license; see `LICENSE` at the repository root. The software
is provided as is, without warranty of any kind, and the authors are not liable for any loss,
including trading losses, arising from its use. Nothing in this repository is investment advice.
