# algotradelib <img src="doxygen/figures/logo.png" align="right" height="139" alt="" />

<!-- badges: start -->
[![cmake-check](https://github.com/algotradelib/algotradelib/actions/workflows/cmake-check.yaml/badge.svg?branch=main)](https://github.com/algotradelib/algotradelib/actions/workflows/cmake-check.yaml?query=branch%3Amain)
[![codecov](https://codecov.io/gh/algotradelib/algotradelib/graph/badge.svg)](https://codecov.io/gh/algotradelib/algotradelib)
[![Release](https://img.shields.io/github/v/release/algotradelib/algotradelib)](https://github.com/algotradelib/algotradelib/releases/latest)
<!-- badges: end -->

A C++ library for algorithmic trading through broker APIs
— currently Korea Investment & Securities (KIS), Kiwoom Securities and Toss Securities in Korea, Alpaca for US equities, and Upbit for KRW crypto markets.

Header-only, consumed through CMake.
A strategy is a plain struct that performs no I/O and names no broker, so one source is replayed against history, dry-run with no credentials, and then run live without being rewritten.
Selecting a broker is choosing a type parameter.

> **This library sends real orders to real accounts.**
> It has placed orders on KIS and Kiwoom demo accounts and the Alpaca paper account, but has not yet run end to end on a real account.
> It is in development (`0.0.0.9000`, no release yet).
> Rehearse on a demo account first, and read "Brokers and accounts" and the Disclaimer below before you do.

![How the modules depend on one another](doxygen/figures/architecture.png)

Blue is what you bring; orange is the side that talks to a broker, and its HTTP and TLS code is in network and the adapters.
Green reaches no transport header and instantiates no adapter or TLS code
— asserted at compile time, so there is no instantiated code path from a backtest to a market.
The [architecture page](doxygen/vignettes/architecture.md) explains the rule and what it does not cover.

## Install

Requires a C++17 compiler, CMake 3.10, Boost 1.87 (`json`) and OpenSSL 3.0.
Boost and OpenSSL are linked even by a program that never touches the network.
Use OpenSSL 3.5 (long-term support), or a distribution package that still gets security fixes, for anything that trades.
Where the system Boost is older (Ubuntu 24.04 has 1.83), `-DATL_FETCH_DEPS=ON` downloads it into the build tree; the [main page](doxygen/index.md) has the details.

As a submodule:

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

It also installs as a CMake package (`find_package(algotradelib)`).
The [documentation main page](doxygen/index.md) covers that, the build options and the version macros.

## Using it

A strategy receives events and emits intents.
It holds no session, so the same struct is replayed, dry-run and run live.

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

[`examples/example-backtest-offline.cpp`](examples/example-backtest-offline.cpp) replays a strategy against history, offline.
To run one live, copy [`examples/example-live-program.cpp`](examples/example-live-program.cpp)
with the four headers it includes ([`live_program.hpp`](examples/live_program.hpp), [`env_credentials.hpp`](examples/env_credentials.hpp), [`kis_credentials.hpp`](examples/kis_credentials.hpp) and [`kiwoom_credentials.hpp`](examples/kiwoom_credentials.hpp)) and replace the strategy with yours.
The examples build in a checkout of this repository:

```sh
cmake -S . -B build -DATL_BUILD_EXAMPLES=ON
cmake --build build
./build/bin/example-backtest-offline # offline: no credentials, no network
export KIS_APP_KEY=... KIS_APP_SECRET=... KIS_CANO=... KIS_DEMO=1
./build/bin/example-live-program kis 005930 # observe: real data, nothing can be sent
./build/bin/example-live-program kis 005930 --live # trade, through a journal
```

A KIS demo host refuses reference data,
so on demo these stop there unless market data comes from elsewhere;
the header of `examples/example-live-program.cpp` explains how, and how it reads credential files.
The [main page](doxygen/index.md#using-it) walks through the program, its credential files and its exit codes.
Before `--live`, read [Running a strategy live](doxygen/vignettes/running-a-strategy-live.md): how a run stops, and what it refuses to send.

## Brokers and accounts

| Broker | State | Paper trading |
| --- | --- | --- |
| KIS | market data, calendar, reference data, holdings, buying power, orders (including stop-limit), order history | default (`"demo": false` for live) |
| Kiwoom | market data, reference data, buying power, orders (including stop-limit), order history; **no calendar**; holdings and strategy orders need settings first | default (`"demo": false` for live) |
| Toss | market data, calendar, reference data, holdings, buying power, orders (no stop-limit), order history | **none** |
| Alpaca | market data (IEX), calendar with session hours, reference data, holdings, orders (limit and market, day, whole shares), order history; exchange-listed US equities only; **no buying power: buys can borrow on margin** | default (`"demo": false` for live) |
| Upbit | market data, calendar (every UTC day open), reference data, holdings, buying power, orders (limit resting, IOC or FOK; market sells), order history (7-day window); KRW markets only | **none** |
| Binance | Spot testnet only: market data, calendar (every UTC day open), reference data, holdings, buying power, orders (limit GTC or IOC; market by quantity), order history (per symbol and UTC date); USDT markets only, no testnet commissions (opt-in) | always: the testnet |
| Mock (`<algotradelib/mock>`) | an in-memory market over bars you give: quotes, calendar, reference data, holdings, buying power, market and limit orders, order history | always: it reaches no broker |

- **KIS, Kiwoom and Alpaca are demo unless you say live** (`"demo": false` in the credential document, or `is_demo_ = false` in code; the examples read `KIS_DEMO=0` and `KIWOOM_DEMO=0`). Demo endpoints refuse live keys, so a forgotten setting fails instead of trading.
- **Toss and Upbit have no paper-trading environment.** A program with their credentials trades real money.
- **The mock broker sends nothing.** It fills orders against bars you give, by the backtest's rule, as a clock you drive passes them, and can fail calls on purpose for tests. It is not a broker's demo account.
- **Kiwoom places nothing as shipped.** Its holdings inquiry and its strategy orders refuse until you state what the inquiry covers and which venue orders go to, and with no calendar the default limits open no position.
- **Alpaca sends an order only while its clock says the regular session is on**, and refuses OTC and other assets not listed on a US national exchange before any order request.
  It declares no buying power, so a buy above the cash borrows on the account's margin; a live loop over it holds every placement unless `RiskLimits::run_budget_`, the run's starting cash kept in the order journal, is set.
  Live trading is the same code path as paper, but has been checked on paper only.
- **Upbit's limit orders rest until cancelled**: Upbit has no day order, so a runner's `DAY` target limit is sent as its resting limit, and a market buy (Upbit sizes it in won) is refused, so a buy target needs a limit.
  Every order carries `smp_type=cancel_taker`, and the client never cancels in bulk.
- **SOR (`Venue::COMBINED`) is opt-in**, and KRX or NXT is the safer choice until SOR has been seen on an account.

The [main page](doxygen/index.md#brokers-and-accounts) has the details of each.

## Documentation

The [user guide](doxygen/vignettes/guide.md) is eleven pages, from writing a strategy to recovering after a crash.
With Doxygen installed, the guide and the API reference build into HTML:

```sh
cmake --build build --target docs # doxygen/docs/html/index.html
```

## Acknowledgements

This project was developed with the assistance of generative AI tools.

## Disclaimer

algotradelib is released under the MIT license; see [LICENSE](LICENSE). The software is provided as
is, without warranty of any kind, and the authors are not liable for any loss, including trading
losses, arising from its use. Nothing in this repository is investment advice.
