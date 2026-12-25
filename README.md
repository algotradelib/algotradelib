# algotradelib <img src="doxygen/figures/logo.png" align="right" height="139" alt="" />

<!-- badges: start -->
[![Release](https://img.shields.io/github/v/release/algotradelib/algotradelib)](https://github.com/algotradelib/algotradelib/releases/latest)
[![cmake-check](https://github.com/algotradelib/algotradelib/actions/workflows/cmake-check.yaml/badge.svg?branch=main)](https://github.com/algotradelib/algotradelib/actions/workflows/cmake-check.yaml?query=branch%3Amain)
[![codecov](https://codecov.io/gh/algotradelib/algotradelib/graph/badge.svg)](https://codecov.io/gh/algotradelib/algotradelib)
<!-- badges: end -->

A header-only C++ library for algorithmic trading through broker APIs.
A strategy is a plain struct that names no broker, so one source is backtested, dry-run and run live without being rewritten.

> **This library sends real orders to real accounts.**
> It is in development (`0.0.0.9000`, no release yet) and has run on demo and paper accounts only.
> Rehearse on a demo account first.

![How the modules depend on one another](doxygen/figures/architecture.png)

## Install

Requires C++17, CMake, Boost (`json`) and OpenSSL; add it as a submodule and link `algotradelib::algotradelib`:

```cmake
add_subdirectory(libs/algotradelib)
target_link_libraries(my_alpha PRIVATE algotradelib::algotradelib)
```

Or install it, for `find_package(algotradelib)`:

```sh
curl -fsSL https://raw.githubusercontent.com/algotradelib/install/main/install.sh | sh -s -- algotradelib
```

The [main page](doxygen/index.md#install) has the versions, the installed package and the build options.

## Using it

A strategy receives events and states what it wants to hold.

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

[`examples/`](examples/) has an offline backtest and a live program to copy; the [main page](doxygen/index.md#using-it) walks through them.

## Brokers

| Broker | Market | Paper trading |
| --- | --- | --- |
| KIS | Korea | default |
| Kiwoom | Korea | default |
| Toss | Korea | **none: real money** |
| Alpaca | US equities | default |
| Upbit | KRW crypto | **none: real money** |
| Binance | USDT crypto | Spot testnet only |
| Mock | bars you give | always: sends nothing |

Each broker's limits are on the [main page](doxygen/index.md#brokers-and-accounts).

## Documentation

The [user guide](doxygen/vignettes/guide.md) goes from writing a strategy to recovering after a crash.

## Acknowledgements

This project was developed with the assistance of generative AI tools.

## Disclaimer

algotradelib is released under the MIT license; see [LICENSE](LICENSE).
The software is provided as is, without warranty of any kind, and the authors are not liable for any loss, including trading losses, arising from its use.
Nothing in this repository is investment advice.
