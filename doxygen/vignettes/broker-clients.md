# Talking to a broker directly {#broker-clients}

`KisClient`, `KiwoomClient`, `TossClient`, `alpaca::AlpacaBlockingClient` and `upbit::UpbitBlockingClient` are the layer underneath the
[broker port](the-broker-port.md). Strategy
code should not name them — that is what the port is for — but a program that needs one broker's
particular verb, or that is not running a strategy at all, talks to them.

For KIS, Kiwoom and Toss every verb exists twice: an asynchronous form taking a completion handler, and a blocking facade
(`KisBlockingClient`, `KiwoomBlockingClient`, `TossBlockingClient`) that drives the same implementation on the caller's thread
and keeps the HTTPS connection between sequential calls. Both apply the same normalizers, so they
cannot disagree about what a broker response means.
Alpaca and Upbit have the blocking client only (see their sections below).

The brokers expose the same broker-neutral results while retaining concrete client types; this page
covers KIS and Toss in detail, and Kiwoom's own examples are `example-kiwoom-*`. The first
supported instrument scope is Korean equities.

## Quote clients

```cpp
#include <algotradelib/kis>
#include <algotradelib/network>

namespace net = boost::asio;

net::io_context ioc;
const auto tls = algotradelib::network::verified_tls();

algotradelib::kis::KisConfig config;
config.from_json("kis-demo.json"); // {"app_key": ..., "app_secret": ..., "demo": true}
auto client = std::make_shared<algotradelib::kis::KisClient>(
  ioc.get_executor(), *tls, config);

client->async_quote(
  {algotradelib::Country::KR, algotradelib::Venue::COMBINED, "005930"},
  [](algotradelib::Result<algotradelib::QuoteSnapshot> result) {
    if (result) {
      std::cout << result.value().last_price_.str() << '\n';
    } else {
      std::cerr << result.error().message_ << '\n';
    }
  });
ioc.run();
```

[`examples/example-kis-quote.cpp`](https://github.com/algotradelib/algotradelib/blob/main/examples/example-kis-quote.cpp) is the
complete runnable version.
It reads the 모의투자 login, `KIS_DEMO_API_KEY` and `KIS_DEMO_SECRET_KEY`, from the environment, or with `--real` the real one, `KIS_API_KEY` and `KIS_SECRET_KEY` (["Credentials from environment variables"](#login-variables)).
The default symbol is Samsung Electronics (`005930`); pass another Korean equity symbol as the first argument.

```sh
cmake -S . -B build -DATL_BUILD_EXAMPLES=ON
cmake --build build --target example-kis-quote
./build/bin/example-kis-quote 005930
```

[`examples/example-tossinvest-quote.cpp`](https://github.com/algotradelib/algotradelib/blob/main/examples/example-tossinvest-quote.cpp) provides the same workflow for Toss Securities. It reads the client ID from `TOSS_API_KEY` and the client secret from `TOSS_SECRET_KEY`; Toss has no demo, so the login is always the real one.

```sh
cmake -S . -B build -DATL_BUILD_EXAMPLES=ON
cmake --build build --target example-tossinvest-quote
./build/bin/example-tossinvest-quote 005930
```

`KisBlockingClient` and `TossBlockingClient` provide blocking convenience APIs.
They drive the same async implementation on the caller's thread and retain the
HTTP connection between sequential calls.

## Account and holdings clients

[`examples/example-kis-account.cpp`](https://github.com/algotradelib/algotradelib/blob/main/examples/example-kis-account.cpp) loads
the demo login, or the real one with `--real`, and its account: `KIS_DEMO_ACCOUNT_NUMBER` plus optional `KIS_DEMO_ACCOUNT_PRODUCT_CODE` (default `01`), or `KIS_ACCOUNT_NUMBER` and `KIS_ACCOUNT_PRODUCT_CODE`.
It requests and prints normalized positions and KRW totals without displaying the account number.

```sh
cmake --build build --target example-kis-account
./build/bin/example-kis-account
```

### Credentials from environment variables {#login-variables}

`network::login_from_variables<Client>(demo)` reads a built-in broker's login from its environment variables and returns the document for `from_json_text`, or nothing when a key is unset.
No client or config reads a variable by itself, and the caller says demo or real.
[The header's page](@ref login_variables.hpp) lists every name: `KIS_API_KEY` is a real key, and `KIS_DEMO_API_KEY` a demo one.

- KIS: the app key is `KIS_API_KEY` and the app secret `KIS_SECRET_KEY`; trading also needs `KIS_ACCOUNT_NUMBER`.
- Kiwoom: the `appkey` is `KIWOOM_API_KEY` and the `secretkey` `KIWOOM_SECRET_KEY`; the key is the account.
- Toss: the client ID is `TOSS_API_KEY` and the client secret `TOSS_SECRET_KEY`; there is no demo.
- Alpaca: the key ID is `ALPACA_API_KEY` and the secret key `ALPACA_SECRET_KEY`; demo is the paper account.
- Upbit: the access key is `UPBIT_API_KEY` and the secret key `UPBIT_SECRET_KEY`; there is no demo.
- Binance: the API key is `BINANCE_API_KEY` and the Ed25519 private key's PEM text `BINANCE_SECRET_KEY`; demo is the Spot testnet.

The KIS and Kiwoom examples read the demo login, and the real one with `--real`; `--live`, where an example has it, sends orders on whichever was chosen.

### Credentials from files

An account's keys can also live in one JSON file per account, in a directory you choose and pass
at run time: `--credentials DIR` to `example-live-program kis` and the `example-kis-*` programs that
call KIS (not the offline `example-kis-place-order`), or
`ATL_CREDENTIALS_DIR`, which `example-portable-*` and `example-strategy-live` also read. They then read
`DIR/kis/demo.json`, or `DIR/kis/real.json` with `--real`, through `KisConfig::from_json` and
`KisAccount::from_json` (`app_key`, `app_secret`, `account_number`, `account_product_code`,
`demo`, and optionally `hts_id`, the HTS ID that KIS's order stream subscribes with; without a directory the examples read it from `KIS_DEMO_HTS_ID` or `KIS_HTS_ID`). A file whose `"demo"` contradicts its name is refused, and a directory without the file
stops the program rather than falling back to the environment. Keep the files `chmod 600`.

A KIS demo host refuses reference data (`CTPF1002R`) and the holiday calendar (`CTCA0903R`) with
`EGW02006`, "모의투자 TR 이 아닙니다". Both are market data, the same from any account. So
`live::SessionSource` takes a second session for its four market reads (bars, quotes, price limits,
the calendar), and `live_program::trade` and `observe` take one for those and for reference data.
`BrokerSetup<Traits>::demo_needs_real_market_data` states this at compile time.
`example-live-program kis` on demo builds one when `DIR/kis/real.json` exists, with an empty
`KisAccount`: the KIS client refuses every account request and order through it before any I/O
(`invalid_account`). `--market-data toss` reads them from Toss instead (`DIR/tossinvest/real.json`,
no account selected), and only on demo. Either way the run knows the market phase, so with
`--live` it trades on demo. The example paces every KIS client at one request a second
(`kis_credentials::paced_options`): faster, KIS refuses reads with `EGW00201`, and the real keys'
holiday calendar takes about 20 s of pages at startup. Toss's daily price band can differ from
KIS's for the same stock: after the close Toss already publishes the next session's band while KIS
keeps the day's (observed 2026-10-01). The band clamps limit prices, so KIS may
refuse an order priced from it.

**Kiwoom issues one key per account**: a Korean-stock and a US-stock account each have a key, and no
request carries an account number. So the Kiwoom examples (`example-kiwoom-*` and
`example-live-program kiwoom`) read one file per key: `DIR/kiwoom/demo-<label>.json`, or
`real-<label>.json` with `--real`, through `KiwoomConfig::from_json` (`appkey`, `secretkey`,
`demo`). `--kiwoom-account LABEL` picks the file (default `kr`; lowercase letters, digits and `-`). As
for KIS, a directory without the file stops the program, a file whose `"demo"` contradicts its name is
refused, and **with a directory the `KIWOOM_*` variables are not read**, so setting
`ATL_CREDENTIALS_DIR` for KIS also moves Kiwoom to its files. Without a directory `--kiwoom-account` is
refused. The adapter calls domestic-stock endpoints only, so a US account's key authenticates, and its
requests answer as Kiwoom answers them for that account. Toss trading still reads its environment variables, and
`example-live-program` refuses `--credentials` for it.

[`examples/example-tossinvest-account.cpp`](https://github.com/algotradelib/algotradelib/blob/main/examples/example-tossinvest-account.cpp)
loads `TOSS_API_KEY` (the client ID) and `TOSS_SECRET_KEY`, discovers brokerage accounts,
prints masked account numbers, and requests holdings for the first account. To
select another discovered account, pass its displayed sequence as the first
argument.

```sh
cmake --build build --target example-tossinvest-account
./build/bin/example-tossinvest-account
./build/bin/example-tossinvest-account 123456
```

A Toss key holds one access token at a time: issuing a token revokes the one issued before it. Two
programs running with the same key therefore revoke each other's token. When Toss refuses a token
(HTTP 401), the request fails, and `TossClient` asks for a new token on the next request. The refused
request is not sent again.
The KIS and Kiwoom clients drop a refused token the same way (KIS `EGW00121` and `EGW00123`, Kiwoom `8005` and `8010`).

### Any built-in broker in one program

`BrokerSetup<Traits>` states what a program needs to set up a broker without naming it: the login's fields (`login_fields`), the market its accounts trade (`market`), and whether it has a demo (`has_demo`).
`live::BrokerSessions<Client>` then holds the session that trades and the one that reads market data:

```cpp
namespace atl = algotradelib;

// `real_login` is read only where a demo account needs it for market data.
template <typename Client>
void run(
  const std::string& login, const std::string& real_login, typename atl::BrokerTraits<Client>::Account account,
  const std::vector<atl::InstrumentId>& instruments, const atl::network::HttpClientOptions& options,
  const atl::network::ClientStores& stores
) {
  using Traits = atl::BrokerTraits<Client>;
  const auto tls = atl::network::verified_tls();
  typename Traits::Config config;
  config.from_json_text(login, "my login");
  std::shared_ptr<Client> reader;
  if (atl::BrokerSetup<Traits>::demo_needs_real_market_data && atl::is_demo_login(config)) {
    typename Traits::Config real;
    real.from_json_text(real_login, "my real login");
    reader = atl::network::make_client<Client>(*tls, real, options, stores);
  }
  atl::live::BrokerSessions<Client> sessions(
    atl::network::make_client<Client>(*tls, config, options, stores), reader
  );
  sessions.bind(account, instruments);
}
```

Where `BrokerCaps<Client>::has_account_discovery`, `account` is the `selector_` that `resolve_account(*sessions.client(), std::nullopt, number)` returns; elsewhere read it from the login with `Traits::Account::from_json_text`.
Check `is_demo_login(config)` against the environment you meant: a broker without a demo ignores `"demo"`.
Kiwoom refuses orders until you state what its holdings request covers; `krx::assume_whole_holdings(config)` states what the library observed.

### Sharing a token between programs

KIS issues one token per key per minute (`EGW00133`), a new Toss token revokes the one before it, and a Kiwoom token works only from the address that requested it.
KIS's code is `BrokerSetup<Traits>::token_minute_code`, empty for a broker that states none.
So programs on one key, on one machine, should share one token.
Give their blocking clients one token store, `network::TokenStore`, as the constructor's last argument:

```cpp
auto tokens = std::make_shared<algotradelib::network::FileTokenStore>("atl-tokens");
algotradelib::kis::KisBlockingClient client(*tls, config, options, tokens);
```

`network::FileTokenStore` keeps one token file and one lock file per broker, environment and key, in a folder only the user can read (on Windows, as private as the folder it is in).
Before a call, a client without a valid token takes the key's lock, uses the stored token if it is valid, and otherwise requests one and stores it before sending anything else.
It requests no token during a call: a call whose token stops being usable while it runs (between two pages of a Kiwoom listing, for example) returns `token_unusable`, and the next call prepares one.
When the broker refuses the token a call carried, the client removes it from the store, if the store still holds it, and the next call requests a new one.
A store that cannot be used (a folder others can read, which Windows does not check, a lock not obtained in time, a failed write) fails the call with `token_store`; nothing is sent.
Both errors are `AUTHENTICATION` failures that did not reach the broker.

Two limits remain.
A request authorized just before another program replaced the token can still be refused (on Toss, as revoked); it is returned as the broker answered and not sent again.
A program stopped after the broker issued a token and before it was stored leaves the old token stored until the broker refuses it.

The asynchronous clients take no store; they offer `token()` and `adopt_token()` to hand a token over yourself, and `async_ensure_token()` to request one.
`examples/example-live-program.cpp` shares its tokens through `--tokens DIR`.

### Sharing the KIS calendar between programs

KIS asks that its holiday inquiry (국내휴장일조회) be made at most once a day, and one inquiry takes up to 20 pages, about 20 s at one request a second.
A KIS client keeps the calendar for its life; to share it with later programs on the machine, give the blocking clients one calendar cache, `network::CalendarCache`, after the token store:

```cpp
auto calendars = std::make_shared<algotradelib::network::FileCalendarCache>("atl-calendars");
algotradelib::kis::KisBlockingClient client(*tls, config, options, tokens, calendars);
```

`network::FileCalendarCache` keeps one file, `kis-kr.calendar`, for every key and environment, in a folder only the user can read (on Windows, as private as the folder it is in).
A client uses a stored calendar that was received on today's date in Seoul and covers the date asked, with no request and no token; otherwise it asks KIS and stores the answer, unless the inquiry ran across midnight in Seoul.
A cache that cannot be read or written fails nothing (an allocation can still throw): the client asks KIS, or returns what KIS answered.
It is not a promise of one inquiry a day: programs that start together each ask, and so does `calendar(from, true)`, which is also the only way to see a correction KIS makes during the day.
The asynchronous client offers `adopt_calendar()` to hand a calendar over yourself.

### Building any blocking client with the run's stores

`network::ClientStores` holds a run's token store and calendar cache, and `network::make_client` builds a blocking client with them, giving each client what its constructor takes: the token store always, the calendar cache only to a client that accepts one (KIS's).
It sends nothing.

```cpp
const algotradelib::network::ClientStores stores{tokens, calendars};
auto client = algotradelib::network::make_client<algotradelib::kis::KisBlockingClient>(*tls, config, options, stores);
```

It accepts a client constructible as `Client(ssl::context&, Config, HttpClientOptions, std::shared_ptr<TokenStore>)`, optionally with a trailing `std::shared_ptr<CalendarCache>`; a client of another shape is constructed by hand.
The options are passed as given: no pacing is added.

## Order clients

Both brokers expose order placement, modification, cancellation, and order
inquiry through matching async and blocking entry points.

### Ordering safety

Read these before using the order clients.

- **An order POST is never replayed.** A `TRANSPORT` error therefore leaves the
  outcome *indeterminate*: the order may or may not have reached the broker.
  Reconcile against an order inquiry before resubmitting; do not retry blindly.
- **Toss supports idempotency; KIS and Kiwoom do not, and say so.** Setting
  `OrderRequest::client_order_id_` makes a Toss resubmission safe for ten
  minutes. KIS offers no such key for individual customers — `gt_uid` is
  documented `[법인 전용]` — so **KIS refuses an order carrying one** with
  `ErrorCategory::INVALID_ARGUMENT` and `idempotency_key_unsupported`, before
  authentication and before any socket write. Accepting it and dropping it would
  leave a caller believing a resubmission is safe when it would place a second
  live order. The library never generates a key on its own either, so its absence
  stays a visible caller decision. Kiwoom refuses one the same way
  (`client_order_id_unsupported`).
- **Acceptance is not execution.** An `OrderAck` means the broker recorded the
  instruction. Read the resulting state back through an order inquiry.
- **Unsupported instructions are rejected, never downgraded.** An order shape a
  broker cannot honour fails with `ErrorCategory::INVALID_ARGUMENT` before
  authentication and before any socket write, rather than silently becoming a
  nearby shape, because a downgrade changes when and at what price the order
  executes.
- **An order's shape is three facts, not one.** `OrderType` is the price basis
  (limit, market, best-limit, primary-limit, mid-price, conditional-limit,
  stop-limit, closing-price), `TimeInForce` is the execution condition (day,
  immediate-or-cancel, fill-or-kill), and `OrderSession` is the session
  (regular, opening auction, closing auction, pre-market, after-hours,
  after-hours auction, after-market, GTP). A broker names an order with a single
  code and that code is a product of the three: KIS's `ORD_DVSN` `16` is a
  best-limit order, filled-or-killed, in the regular session. Splitting them is
  what lets a caller ask "is this a best-limit order" without enumerating seven
  spellings, and what lets the two brokers report a session in one field when
  KIS spells it inside `ORD_DVSN` and Toss spells it on `timeInForce`.
- **A shape is offered per venue, not per broker.** KRX, NXT and SOR each
  publish their own set of `ORD_DVSN` codes, and they differ: a plain (day) market
  order (`01`) is listed at KRX and SOR but **not** at NXT, while a market order that
  is immediate-or-cancel or fill-or-kill (`13`, `14`) is listed at all three. The library
  holds the workbook's table and refuses a combination the requested venue does
  not list, so the refusal arrives before the POST rather than after it — which
  matters because an order POST is never replayed.
- **Routing is `OrderRequest::venue_`, and it is not the instrument's venue.**
  An `InstrumentId` names an instrument and compares its venue, and every limit
  that asks "what have I already got resting in this" compares `InstrumentId`s —
  while a broker reports a holding with no venue at all. An order whose
  *identity* carried the venue it was routed to would stop matching its own
  holding, and the resting quantity would read zero. So routing has its own
  field, an adapter refuses an instrument naming a venue it does not report, and
  `OrderSnapshot::venue_` reports the routing back. Leaving `venue_` unspecified
  sends no venue and takes the broker's documented default; `Venue::COMBINED`
  asks KIS to route the order, which it calls SOR.
- **Routing across both books is opt-in, and that is deliberate.** At KIS an
  unspecified venue routes to **KRX**, and SOR is a choice the caller makes with
  `Venue::COMBINED`. It is not the default because a KIS demo account refuses
  SOR: a default that fails on demo would make a demo run stop rehearsing the
  live one. Kiwoom documents its `dmst_stex_tp` as required with no default, so
  a Kiwoom order must name a venue and is refused before any request otherwise
  (a strategy runner names it with the binding's `default_route`). Every Kiwoom
  order endpoint documents `SOR` as a venue, and its working-order listing marks
  a SOR order with `sor_yn`, which the adapter reads; whether a Kiwoom demo
  account accepts SOR has not been observed. Toss offers
  no venue choice at all, and an order naming one is refused.
- **KIS and Kiwoom prices are KRX's and NXT's combined by default.**
  `krx::use_krx_tape(config)` reads KRX's alone; orders go where they went.
- **A demo account trades on KRX.** Both KIS order sheets say so, and a route it
  cannot reach is refused before any request rather than after the POST.
- **A code the library does not recognize is reported rather than discarded.**
  `OrderSnapshot::shape_code_` carries the broker's own code verbatim beside the
  three normalized facts, so an order placed through the broker's own
  application — or under a code added after this release — arrives with
  `UNKNOWN` in the enums and the real code beside them. The field stores up to
  eight characters from `A`-`Z`, `0`-`9` and `_`, which covers every code either
  broker publishes today; a future code outside that alphabet leaves it empty,
  so empty means either "no code" or "a code this field cannot hold".
- **An unreadable code is not read as an absent order.** Crash recovery cannot
  claim such a row *is* the order it recorded sending, because the shape and the
  price are both missing from it — but it does not conclude the order is gone
  either. It reports the instrument as ambiguous and withholds it, because
  concluding absence would send the order a second time beside the one already
  resting.
- KIS's modifiable-order inquiry is unavailable on demo accounts. There the
  adapter answers it from today's daily order inquiry, unfilled orders only
  (`VTTC0081R`, `CCLD_DVSN=02`): each row with a remaining quantity is listed,
  with that quantity as the amendable one. The listing then lags as the history
  lags; on the demo (2026-10-02) both showed a new order within one paced poll.
  A runner keeps what it sent counted until holdings or the history account for
  it, so the lag does not place an order twice in one process; across a restart
  it still can (`running-a-strategy-live.md`, "What this does not do yet"). On demo
  the listing also keeps a DAY order that expired at the close, until the date
  changes. A released stop cannot be told apart there, and the rows
  carry an order time the live listing lacks, so recovery on demo takes a
  different matching branch than on live.
- KIS's daily inquiry reports no status column, so an order's status is derived
  from its quantity, fill, remainder, rejection, and cancellation columns.

### Order inquiries

[`examples/example-kis-orders.cpp`](https://github.com/algotradelib/algotradelib/blob/main/examples/example-kis-orders.cpp) is
read-only. It lists every modifiable or cancellable order with its amendable
quantity and branch code, then prints today's orders and executions. It uses
the same environment variables as the KIS account example, and `--real` in the same way.

```sh
cmake --build build --target example-kis-orders
./build/bin/example-kis-orders
```

[`examples/example-tossinvest-orders.cpp`](https://github.com/algotradelib/algotradelib/blob/main/examples/example-tossinvest-orders.cpp)
is also read-only. It prints each open order on one line, then requests only
the first page of closed orders and reports whether another cursor is
available. It does not automatically exhaust closed-order history because both
order-list requests use Toss's `ORDER_HISTORY` rate-limit group. It uses the
same environment variables as the Toss account example. Pass an account
sequence as the first argument to avoid an additional account-discovery
request; without one, the example selects the first returned account.

```sh
cmake --build build --target example-tossinvest-orders
./build/bin/example-tossinvest-orders
./build/bin/example-tossinvest-orders 123456
```

### Order request dry-run

[`examples/example-kis-place-order.cpp`](https://github.com/algotradelib/algotradelib/blob/main/examples/example-kis-place-order.cpp)
only constructs and prints an `OrderRequest`. It never creates a client, loads
credentials, reads environment variables, or performs network I/O, so it
cannot submit an order. Every argument is optional and positional:

```text
example-kis-place-order [symbol] [quantity] [BUY|SELL] [LIMIT|MARKET] [limit-price]
```

With no arguments it shows a one-share limit buy of `005930` at KRW 70,000.
The limit price applies only to `LIMIT`; a `MARKET` dry-run must omit it.

```sh
cmake --build build --target example-kis-place-order

./build/bin/example-kis-place-order

# Shows a different dry-run request; still sends nothing.
./build/bin/example-kis-place-order 000660 2 SELL MARKET

# Shows a two-share limit buy at KRW 180,000.
./build/bin/example-kis-place-order 005380 2 BUY LIMIT 180000
```

This executable deliberately demonstrates request construction rather than
broker submission. Applications place orders through
`KisBlockingClient::place_order` or `TossBlockingClient::place_order`; for
Toss, `OrderRequest::client_order_id_` carries the idempotency key, and KIS
refuses an order that sets it.

### Stop-limit orders

A **stop-limit** order is placeable at KIS (`ORD_DVSN` `22`, trigger in
`CNDT_PRIC`) and at Kiwoom (`trde_tp` `28`, trigger in `cond_uv`) through
`OrderRequest::trigger_price_`, which a stop-limit order requires beside its
limit and every other basis refuses. Both adapters read the trigger back onto
`OrderSnapshot::trigger_price_`.

On an amendment, `OrderShape::trigger_price_` follows the same rule as the
condition and the session: **set means the new trigger, unset means keep the
resting one** — but only when both the resting order and the new shape are
stop-limit orders (`amended_trigger_price`). A change of basis into a stop must
state a trigger, a change out of one carries none, and an instruction with no
resting shape inherits nothing. `reprice` and `cancel_all` restate the resting
trigger explicitly.

A broker whose `BrokerCaps::has_trigger_price` is false, Toss included, never
receives a trigger on a placement or a modification: the session refuses it as
`unsupported_trigger_price`. The session never refuses a cancellation for carrying
one, and `cancel_all` restates the resting trigger; Kiwoom alone refuses a
cancellation that states a *different* trigger, because `kt10003` cannot change
one on the way out.

### Fractions at Toss

Toss trades a fraction of a US stock at the market only, from the regular open until an hour before the close.

- **A sale** states its quantity, to six decimal places.
- **A buy** states the dollars to spend, `OrderRequest::order_amount_`, with no quantity: how many shares it bought is known when it fills.

```cpp
algotradelib::OrderRequest order;
order.instrument_ = {algotradelib::Country::US, algotradelib::Venue::UNSPECIFIED, "AAPL"};
order.side_ = algotradelib::OrderSide::BUY;
order.type_ = algotradelib::OrderType::MARKET;
order.order_amount_ = algotradelib::Decimal64::parse("100.5");
```

Until it fills, a listing shows its amount (`OrderSnapshot::order_amount_`), and its quantity may be zero or Toss's estimate, so a strategy trading the same stock may miscount an order placed outside it: keep the two apart.

A strategy states such a buy as an `AmountIntent` ([Spend an amount](writing-a-strategy.md)).
A Korean stock takes no amount, so there it buys a quantity.
Toss takes either order from the regular open to one hour before the close, and refuses it at any other time (`422`).
The refusal is reported and the order is not sent again, so run the strategy in a session window that keeps those hours, US summer time included.

### Not supported yet

A budgeted run's buy by amount at Toss (`RiskLimits::run_budget_` refuses every market buy). Toss conditional
orders. KIS credit, reserved and overseas orders. KIS's 시간외 단일가 (`07`):
the inquiry publishes it, the order sheet does not. KIS history older than
three months, and real-time execution notifications.


## The Alpaca client

`<algotradelib/alpaca>` holds `alpaca::AlpacaBlockingClient`, for Alpaca's Trading API and Market Data API: exchange-listed US equities, whole shares, limit and market day orders in the regular session.
With `AlpacaConfig::fractional_` it also trades fractions, to nine decimals, in the stocks Alpaca calls `fractionable`: their step (`Instrument::lot_size_`) is then 0.000000001 instead of 1, and a fraction of another stock is refused.
It is paper unless live is stated (`"demo": false` or `is_demo_ = false`), which changes only the trading host, `paper-api.alpaca.markets` or `api.alpaca.markets`; market data comes from `data.alpaca.markets` for both.
Live is supported on the same code path, but the library's own checks ran on paper only.

- **Keys, no token.** `AlpacaConfig` reads `{"key_id", "secret_key", "demo"}` from a credential file or text, and every request carries both as `APCA-API-KEY-ID` and `APCA-API-SECRET-KEY`. The token store `make_client` passes is ignored.
- **Pacing.** With `HttpClientOptions::rate_limit_` empty, each of its two connections (trading, market data) is paced at `RateLimitBudget{2, 1, 1}`; see [transport and pacing](transport-and-pacing.md).
- **Refusals before sending.** `alpaca::detail::validate_order`, which the session's `validate_place` returns and the client's own `place_order` calls first, refuses more than nine decimals (and the client any fraction unless `fractional_`), any time in force but `DAY`, any session but `REGULAR` (no extended hours), stops and every type but `LIMIT` and `MARKET`, a venue, a limit off `us::equity_price_rule()`, and a `client_order_id_` that is empty or over 128 characters.
- **Reads before sending.** `place_order` then reads the asset and refuses one not listed on a US national exchange (OTC included) or not active and tradable, reads the position for a sell and refuses one above `qty_available`, and reads Alpaca's clock last: unless its New York Stock Exchange phase is `core`, nothing is sent (`market_closed`, `CANCELLED`, not sent, which a runner keeps). A buy costs two reads and a sell three before the order.
- **Outcomes.** The refusals Alpaca was seen to give (422 `42210000` and 403 `40310000` on a placement, 422 `42210000` on a cancellation) are `INVALID_ARGUMENT`; any other failure of an order call leaves its outcome unknown, to be read back.
- **Replacements are refused** (`replace_unsupported`): Alpaca's replacement is a new order that drops your `client_order_id`, and a runner cancels and places instead. Cancellation is of the whole order.
- **No buying power.** The capability is `false`; see the main page.

```cpp
#include <algotradelib/alpaca>
#include <algotradelib/live>

using namespace algotradelib;

void run(ssl::context& tls) {
  alpaca::AlpacaConfig config;
  config.from_json("alpaca.json"); // paper unless it says "demo": false
  auto client = std::make_shared<alpaca::AlpacaBlockingClient>(tls, std::move(config));
  BlockingSession<alpaca::AlpacaBlockingClient> session(std::move(client), alpaca::AlpacaAccount{});
  live::SessionSource<BlockingSession<alpaca::AlpacaBlockingClient>> source(
    session, {InstrumentId{Country::US, Venue::UNSPECIFIED, "SPY"}}
  );
  source.set_calendar_country(Country::US); // before the first poll: the default market is KR
  // ... bind a runner and a PollingLoop as on the other brokers' pages
}
```

## The Upbit client

`<algotradelib/upbit>` holds `upbit::UpbitBlockingClient`, for Upbit's KRW crypto markets on `api.upbit.com`.
Upbit has no demo environment: every order is real.

- **Keys, a token per request.** `UpbitConfig` reads `{"access_key", "secret_key"}`; each request carries a fresh HS512 token whose `query_hash` covers its parameters. The token store `make_client` passes is ignored.
- **Pacing.** With `HttpClientOptions::rate_limit_` empty, the one connection is paced at `RateLimitBudget{6, 6, 2}`, under every limit Upbit states. A 429 holds every request to the next second, or for its `Retry-After` if longer; a 418 for the longer of its `Retry-After` and a wait its message states, or 60 seconds when neither states one, at most a day.
- **Refusals before sending.** `upbit::detail::validate_order`, which the session's `validate_place` returns and the client's own `place_order` calls first, sends a limit that is `DAY` (sent as Upbit's resting limit), good till cancelled, immediate or cancel, or fill or kill, on Upbit's KRW grid with a total from 5,000 to 1,000,000,000 won, and a `DAY` market sell; everything else is refused, an order by amount first.
- **Every order carries `smp_type=cancel_taker`**, and the client cancels one order by its UUID; it has no bulk cancellation.
- **Outcomes.** A refusal Upbit documents for the call (such as 400 `insufficient_funds_bid`, 403 `market_offline`, or 404 `order_not_found` on a cancellation) is `INVALID_ARGUMENT`; any other failure of an order call, and a success reply that does not describe the order sent, leave its outcome unknown, to be read back. Orders are sent once.
- **Replacements are refused** (`replace_unsupported`), as on Alpaca.

```cpp
#include <algotradelib/live>
#include <algotradelib/upbit>

using namespace algotradelib;

void run(ssl::context& tls) {
  upbit::UpbitConfig config;
  config.from_json("upbit.json"); // real money: Upbit has no demo
  auto client = std::make_shared<upbit::UpbitBlockingClient>(tls, std::move(config));
  BlockingSession<upbit::UpbitBlockingClient> session(std::move(client), upbit::UpbitAccount{});
  live::SessionSource<BlockingSession<upbit::UpbitBlockingClient>> source(
    session, {InstrumentId{Country::KR, Venue::UNSPECIFIED, "KRW-ETH"}}
  );
  // ... bind a runner and a PollingLoop as on the other brokers' pages
}
```

## Where to go next

The [broker port](the-broker-port.md) is the layer above these clients, and is what strategy-side
code should be written against. [Binding a broker](binding-a-broker.md) is the operator's view of
putting one behind a running strategy.
