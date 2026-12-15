# Transport and request pacing {#transport-and-pacing}

The bottom of the library: one persistent HTTPS connection per client, a bounded queue in front of
it, and an opt-in pacer that decides what goes out and in what order.

## Transport behaviour

- HTTPS connections are persistent per client and requests are serialized on a
  bounded queue.
- In the asynchronous client the broker facades use (`AsyncHttpClient`), DNS,
  connect, TLS, write, and read operations have deadlines. The blocking
  `network::HttpClient` enforces none.
- A failed GET may be replayed once after reconnect. POST requests are never
  replayed automatically. Before a POST is admitted, a connection idle longer than
  `HttpClientOptions::unreplayed_idle_limit_` (one second) is replaced by a fresh
  one, once per request. If the request then waits for rate-limit admission longer
  than that limit, it is still written on the fresh connection. The refresh costs a
  TLS handshake; Kiwoom sends its reads as POSTs, so most paced Kiwoom reads pay it.
- When enabled, `HttpClientOptions::fresh_connection_for_orders_` writes every order (a request whose `HttpRequest::group_` is `RateLimitGroup::TRADING`, which every broker client sets on placements, amendments and cancellations) on a connection no request has used: when it is admitted, a used connection is replaced, and so, once, is an unused one older than `unreplayed_idle_limit_`.
  Such an order costs a TLS handshake (about 20 to 30 ms to the KIS and Kiwoom hosts).
  It is for a server that closes a used connection without saying so, inside its idle timeout: in October 2026 the KIS demo server closed one 0.66 s and another 3 s after an order's reply, and an order written into such a connection is an unknown outcome the broker never received.
  Left empty, the broker client chooses: KIS turns it on for a demo configuration and off for a real one (its real server, read the same way, kept a plain five-second timeout; its order path was not observed); Kiwoom, Toss and a plain `AsyncHttpClient` leave it off.
  Set it to `true` or `false` to choose yourself; an adapter of your own must also set `TRADING` on its order requests.
  An unused connection is not guaranteed to be open either; it is only far less likely to be closed.
- Rate-limit refusals surface as `ErrorCategory::RATE_LIMIT` with whatever hints
  the broker published, and requests are paced against the budget described below.
- TLS sends SNI and installs a host-name check. For the peer to be verified, the
  `ssl::context` you pass must enable `ssl::verify_peer` and hold trusted roots
  (the broker-client examples do).
- WebSocket sessions accept a target path and handshake headers, serialize
  writes and close, and report lifecycle events
  through virtual callbacks. `WssSessionOptions` can enable bounded exponential
  reconnect backoff with jitter; adapters resubscribe from `on_open()`.

## Request pacing

Requests are paced per connection, and the pacing is opt-in: with no budget
configured the transport behaves exactly as an unpaced one (the Alpaca, Upbit and Binance clients are the exceptions, below).

```cpp
network::HttpClientOptions options;
options.rate_limit_ = network::RateLimitBudget{8, 8, 2}; // burst, per second, reserve (KIS: below)
kis::KisBlockingClient client(tls, std::move(config), options);
```

`burst_` is how many requests may be issued back to back from idle, `per_second_`
is the sustained rate, and `trading_reserve_` is the part of the burst that only
order traffic may spend. The defaults are a starting point, not a safe figure: KIS's
per-key allowance is an account-level portal setting its documentation does not
state, so the library cannot assert a number. KIS does note that demo accounts are
metered more tightly than live ones, again without stating either figure.

**Measured on one account (2026-10-02):** a KIS demo account
refused reads closer than about a second apart (`EGW00201`), and with real keys the
20-page holiday calendar was refused at eight a second and served at one. The KIS
examples therefore pace at `RateLimitBudget{1, 1, 0}` (`kis_credentials::paced_options`
in `examples/kis_credentials.hpp`). At a burst of 1 the reserve changes nothing, and
a blocking client sends one operation at a time, so an order waits behind whatever
call is running on the same client: at startup, up to the calendar's 20 seconds.
A later program on the same day can skip that wait by reading the calendar from a calendar cache ([talking to a broker directly](broker-clients.md)).

**Kiwoom, measured on a demo account (2026-10-07):** a second request to the same API within a few
milliseconds of the first is refused (`1700`, with the API's id); 300 ms apart it was served, and
different APIs back to back were too. A quote and a price-limit read are the same API (`ka10007`).
Kiwoom publishes its limits on its Open API introduction page and in its notices, not in the specification
(notice 49, as of 2026-07-02): on a real account, per account (token), 5 domestic-stock order and 5 inquiry
requests a second; on a demo account, 1 a second for each API.
From 2026-11-12 18:00 KST nineteen account inquiries allow 1 a second on a real account too (notice 68; before it 5, and 3 for the balance inquiry `kt00018` since notice 66).
The library calls three of them: `kt00018` (holdings), `kt00001` (buying power) and `kt00007` (order history).
The notice does not say whether the second is counted for each inquiry or across the nineteen.
An unpaced client reading several holdings or order-history pages back to back exceeds it.
The Kiwoom clients of `example-live-program` and
`example-kiwoom-account` pace at the same `RateLimitBudget{1, 1, 0}` (`kiwoom_credentials::paced_options` in
`examples/kiwoom_credentials.hpp`).

**Alpaca, observed on the paper host (2026-11-20):** `X-RateLimit-Limit` was 200 a minute on the trading host's account and order routes and on the market-data host, and 1000 on the clock and calendar, from a bucket that refills continuously; whether the two hosts share one allowance was not observed.
`alpaca::AlpacaBlockingClient` paces itself when `rate_limit_` is empty: it sets `RateLimitBudget{2, 1, 1}` on each of its two connections, one request a second sustained per host, so at most 120 a minute across both, under 200 even if they share it, with one request of the burst reserved for orders.
A budget you set is used as given, on each connection, so twice the budget across both.
The cost is time: before an order the client reads the asset, for a sell the position, and Alpaca's clock, so a buy takes about two seconds and a sell about three, and a rebalance of 20 symbols about a minute.
A 429 on a read carries `X-RateLimit-Reset`, read into `BrokerError::retry_after_`; on an order call it leaves the outcome unknown.

**Upbit, from its documents:** quotation 10 a second per IP and group; exchange `default` 30, `order` 12 and `order-test` 8 a second per pocket.
`upbit::UpbitBlockingClient` sets `RateLimitBudget{6, 6, 2}` on its one connection when `rate_limit_` is empty, under every one of them, with two requests of the burst reserved for orders.
A 429 holds the connection to the next second, or for its `Retry-After` if longer, and a 418 (a temporary ban) for the longer of its `Retry-After` and a wait its message states (`1분 30초` is 90 seconds), or 60 seconds when neither states one, at most a day, through `RateLimitController::hold`; a request that would wait longer than the timeout fails without being sent.

**Binance, from its documents and the testnet's `exchangeInfo`:** 6,000 request weight a minute per IP, and 50 orders in 10 seconds per account.
`binance::Client` sets `RateLimitBudget{10, 1, 2}` on its connection when `rate_limit_` is empty: eight reads back to back from idle, then one request a second.
One bucket admits at most 70 requests in any 60 seconds, 5,600 weight at the heaviest read the client makes (`openOrders` without a symbol, 80), and at most 20 orders in any 10 seconds.
The order stream's connection and other programs on the same IP are outside the bucket.

`network::paced_client` builds any client at `RateLimitBudget{1, 1, 0}`, for a short program that may be started again at once; `network::run_paced_client` gives a long-lived run the client's own `default_rate_limit()` (Alpaca, Upbit, Binance), and one request a second otherwise.

**Leaving `rate_limit_` unset issues requests unpaced**, which is the default for every client but Alpaca's, Upbit's and Binance's. Not
every endpoint is metered, and one that is not should not be slowed down; an
unpaced client sends without waiting, but still in priority order (`AUTH`, then
`TRADING`, `ACCOUNT`, `MARKET_DATA`, `REFERENCE`); arrival order holds within a class.

## Traffic classes

Every request carries a class, assigned by the adapter that builds it rather than
by the caller, so a strategy cannot label its own polling as trading traffic.

| Class | Priority | Spends the reserve | Examples |
| --- | --- | --- | --- |
| `AUTH` | highest | yes | token issue and refresh |
| `TRADING` | | yes | place, modify, cancel |
| `ACCOUNT` | | no | holdings, working orders, order history |
| `MARKET_DATA` | | no | quotes |
| `REFERENCE` | lowest | no | anything unlabelled |

Two consequences are worth knowing:

- The pending queue is priority-ordered, so a cancellation is sent ahead of a
  queued chart backlog rather than behind it. Ordering is stable within a class, so
  a queue carrying one class behaves exactly as a FIFO queue does, and a request
  already on the wire is never reordered around.
- `AUTH` outranks `TRADING` because every request waits behind a token refresh, a
  cancellation included. It cannot flood, because refreshes are coalesced.
  That holds within one client; programs on one key coordinate their token requests through a token store
  ([talking to a broker directly](broker-clients.md)).

KIS's amendable-order inquiry is `ACCOUNT`, not `TRADING`. KIS recommends it before
an amendment but does not require it: a caller tracking its own working orders
already holds the amendable quantity. It outranks polling, and the reserve stays
held for the amendment itself.

## How the two brokers report a refusal

They differ enough that the same handling would be wrong for one of them.

**Toss** answers HTTP 429 and documents a token bucket, publishing
`X-RateLimit-Limit`, `X-RateLimit-Remaining`, `X-RateLimit-Reset`, and
`Retry-After` on the refusal. A stated allowance is adopted directly, because it is
the number the broker is enforcing; `BrokerError::rate_limit_` carries it. The
headers are documented *on the refusal* rather than promised, so an absent one
means waiting rather than guessing.

**KIS** answers with a message code in the body — no 429, no `Retry-After`, no
allowance. On reads it was observed with HTTP 500 (2026-10-02,
`{"rt_cd":"1","msg_cd":"EGW00201",…}`), and the adapter reads the code from a
non-2xx body as well as a 2xx one. **On an order answered with a non-2xx status
the code is kept but not classified:** an HTTP 5xx on an order stays indeterminate, held until the order
list resolves it, because a rate limit is retried and a retry of an order KIS had
in fact processed would double it. KIS meters in two independent layers its
documentation insists not be confused:

| Layer | Code | Scope |
| --- | --- | --- |
| 개인 유량 | `EGW00201` | this application key's own per-second allowance |
| 원장 (ledger) | `EGW00215` | one endpoint's cap, shared with every other customer |

Only `EGW00215` appears in the API workbook; `EGW00201` is documented in KIS's
example repository, which is worth consulting wherever the workbook is silent.
`KisRateLimitLayer` exposes the distinction, because it tells a caller whether the
limit reached was its own or one it shares and cannot influence.

Since KIS states no allowance with either, both hold admission and count the
refusal (except the order refused with a non-2xx status above, which is not
classified and so does neither), and **the configured budget is left exactly as set**. Reducing a stated
budget from a guess would be the same silent downgrade this library refuses
everywhere else; rising `broker_rejections_` is the signal to lower it.

`EGW00317` is deliberately not treated as a rate limit: it reports a scheduled
trading-control window, and waiting it out as congestion would misreport a closed
window.

## Reading the counters

`BrokerSession::rate_limit_stats()` returns per-class `admitted_`, `delayed_`,
`shed_`, and accumulated `waited_`, plus the allowance currently in force and the
number of broker refusals seen. Rising `delayed_` on a polling class while
`TRADING` stays undelayed is the reserve working; rising `shed_` means the queue was
full, or the budget is too slow for the request timeout. The counters are not synchronized: read them on
the client's strand (a broker's reply to a completion handler with no executor of its own runs
there; a refusal before any request is sent does not) or while no request is in progress, such as
between calls on a blocking session.

`example-rate-limit-stats [burst] [per-second] [reserve]` shows offline how a budget is spent: each
class's burst allowance, what the reserve keeps free, the sustained rate, and how a broker's refusal
changes the budget. It needs no credentials and no network access, and reads no live counters.

## Where to go next

[Binding a broker](binding-a-broker.md) sets the budget for a live session, and
[running a strategy live](running-a-strategy-live.md) explains why a polling cadence and a
cancellation compete for the same allowance.
