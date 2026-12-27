# Running a strategy live {#running-a-strategy-live}

This is the operational half of `runner::PollingLoop`: how to start one, how to stop one on purpose,
and which of the ways to stop it will cost you money. The programming half is in the header. Read this
before the first time you leave a strategy running unattended, because two of the things below cannot
be discovered from the API and one of them is a supervisor setting on a machine you may not have
configured yourself.

## What the loop adds over `feed`

`Runner::feed(event)` runs the pipeline once. Everything in this library is built so that call is the
same in a backtest and in production, and it is genuinely all you need for one decision.

What you must not do is write the obvious wrapper:

```cpp
while (true) { runner.feed(next_bar()); } // don't
```

At that moment you own four things you probably did not mean to: a cadence, a rate-limit interaction, a
reconciliation obligation, and a stop control. The loop exists to own them for you.

The whole production path — journal, recovery, loop, stops and the report — is
[`examples/example-live-program.cpp`](https://github.com/algotradelib/algotradelib/blob/main/examples/example-live-program.cpp) with
[`examples/live_program.hpp`](https://github.com/algotradelib/algotradelib/blob/main/examples/live_program.hpp); copy those, with the three
credential headers the program includes (`examples/env_credentials.hpp`, `examples/kis_credentials.hpp`, `examples/kiwoom_credentials.hpp`).
It reads the login from [environment variables](@ref login_variables.hpp) or files, demo for KIS and Kiwoom unless `--real` is given.
The loop at its centre:

```cpp
runner::FileJournal journal(path, scope); // one journal per account
auto live_runner = live::bind_journaled(session, journal, MyStrategy{}, limits); // Kiwoom: add a route
const auto recovery = runner::recover_runner(live_runner, journal);
live::SessionSource<Session, runner::FileJournal> source(session, {samsung()});
source.set_journal(journal);

runner::PollSchedule schedule;
schedule.bars_ = std::chrono::minutes(1);
schedule.holdings_ = std::chrono::seconds(30);
schedule.working_orders_ = std::chrono::seconds(30);
schedule.price_limits_ = std::chrono::minutes(10);
schedule.tick_ = std::chrono::seconds(1);

runner::PollingLoop loop(live_runner, source, schedule);
loop.set_maximum_portfolio_age(std::chrono::minutes(2));
loop.set_maximum_price_limits_age(std::chrono::minutes(20));

runner::StopSource stop;
runner::SignalStop::install(stop);

const auto report = loop.run(stop);
```

`live::trade` takes these steps for you, with the reference data before them and the final reads after, and returns how the run ended; `live::LiveRun` is the same steps one at a time.

`tick_` is not a poll. It is how often the loop wakes to check whether anything is due and whether a
stop has been requested, so it is also the floor on how quickly an operator gets a response. A loop
trading daily bars with a one-second tick wakes 86,400 times a day and polls once — which is the point.

**Data from outside the broker** reaches a strategy declaring `on_data` through a data poll the program
installs, `loop.set_data_poll(poll)`, on its own cadence, `schedule.data_`: a function given the loop's clock
reading that returns the records received since its last call (`std::nullopt` for a failed read, counted like
any other poll).
It runs before the bars of the same iteration, and each record is known when the loop received it, never
earlier, whatever the vendor's own stamp says (keep that in the record). `mock::DataFeed` is one, over records
you give it.

## The three stops, and what each leaves you holding

| Intent | Stops sending | Cancels resting orders | Closes positions |
| --- | --- | --- | --- |
| `QUIESCE` | yes | no | no |
| `WITHDRAW` | yes | yes | no |
| `FLATTEN` | yes | yes | yes |

`QUIESCE` is the default and is what both signals mean. That is deliberate: `SIGTERM` arrives for
entirely routine reasons — a deploy, a host reboot, `docker stop` — and flattening on a reboot would
turn routine maintenance into a liquidation.

`SIGHUP` is ignored, so a dropped SSH connection cannot stop a process holding positions.

**A `WITHDRAW` or a `FLATTEN` may wait before it acts.** Both are built from the holdings and the order
list in hand, and right after one of your orders went out neither shows it yet: the order has filled and
left the listing, and holdings still say what they said before. A flatten built at that moment withdraws
an order that is gone and closes nothing. So when the account in hand does not account for what this
runner sent, the loop reads both again, every five seconds, and acts as soon as they do, or after thirty
seconds whichever comes first (`PollingLoop::set_closing_wait`; `Settings::closing_wait_` in the example
program). Nothing a strategy asks for is sent while it waits.

- It waits while the picture is unverified (below), an order of this runner is not yet in holdings or
  its history, or an instrument that is held is marked in the indeterminacy ledger. With none of those,
  it acts in the same iteration. It also acts at once under an `OPERATOR` or `LOCAL_FAILURE` hold, when
  the pass can send nothing, and it does not wait for an order held for an operator.
- The iteration that takes the stop up reads the account as any other iteration does. Only the wait's
  further reads are paced: neither endpoint is asked again within five seconds of its last request,
  whoever made it, and an order-list read that failed at the start is retried on the same footing.
- When the limit ends the wait, the pass runs on what is in hand, as it did before there was a wait,
  and the report says so (`closing_wait_expired_`, and a note). `closing_waited_` is how long it took.
- The limit is counted on the clock's monotonic reading, so setting the machine's clock neither cuts it
  short nor extends it. The reads themselves are stamped with wall time, so a clock step can still change
  which of them looks fresh.
- It cannot always tell that no read will help, and then it waits the whole limit. A mark made in the
  last minute or two outlasts thirty seconds: an order whose reply was lost cannot be concluded absent
  from a listing until the broker has had time to list it. So does a mark nothing sweeps (a source with
  no journal), and a serialized runner's order whose reply was lost. Raise the limit if you would rather
  wait for a recent mark than read the account yourself.
- An order of yours that is simply resting is not waited for. The flatten withdraws it and leaves what
  is held behind it; ask again once the withdrawal shows.
- A second word in the control file does not restart the wait. `withdraw` may become `flatten`; nothing
  becomes weaker, and a `SIGTERM` during a pending flatten does not turn it into a quiesce.

## How to stop one, from outside

**Signals**, which already reach a detached process every way you would want:

```sh
kill -TERM <pid>                              # anywhere
tmux send-keys -t trading:0.0 C-c             # into a tmux pane, from outside it
```

Both quiesce. Note the tmux form: a `Ctrl+C` typed in some *other* terminal does not reach the pane,
which is the property you wanted when you ran it in tmux in the first place.

**A control file**, which is the only channel that can name an intent other than quiesce:

```sh
echo quiesce  > /var/run/atl/stop
echo withdraw > /var/run/atl/stop
echo flatten  > /var/run/atl/stop
```

The loop reads it once per tick, so the response time is one tick. A word it does not recognize is
**reported, not guessed at** — `report.notes_` will say so — because picking the nearest intent would
mean choosing how much of your position to close on your behalf. Check the notes if a stop seems not to
have taken.

The file is never deleted by the loop, so "did my stop get read?" stays answerable afterwards. **It also
means a word left in it is carried out at every start**: a process started with `withdraw` or `flatten`
written reads the broker's order list and holdings, does that to the whole account — every working order
the account lists, every position it holds, not only this strategy's — and exits without letting the
strategy trade.
Remove the file before you start trading again.

## The hierarchy that actually matters

The fastest stop is the worst one. In increasing order of damage:

1. **Quiesce, finish the iteration, exit.** The request in flight completes and is classified, so
   nothing is left unknown. Costs one iteration plus one request timeout.
2. **Quiesce and withdraw.** Adds a cancellation per resting order, each of which can itself fail
   indeterminately.
3. **Quiesce and flatten.** Adds market orders — a trading decision taken under duress.
4. **Killing the process mid-flight.** *Manufactures* an unknown outcome: an order may have reached the
   broker with the reply lost, and nothing recorded that it might exist.
5. **`SIGKILL`.** Everything in 4, and the indeterminacy ledger dies with the process.

Levels 4 and 5 are the emergency doors. They are not faster in any way that helps you, because what
they save in seconds they cost in having to read the broker's order list by hand before trading can
resume.

## The trap: your supervisor's grace period

**This is the one thing here you cannot find out from the code, and it silently converts level 1 into
level 5.**

`systemd` sends `SIGTERM`, waits `TimeoutStopSec`, then sends `SIGKILL`. `docker stop` does the same
with a ten-second default. If that grace period is shorter than *one loop iteration plus one request
timeout*, then every clean shutdown you ever perform ends with a process killed mid-request — and you
will believe you shut down cleanly, because you asked nicely and it exited.

A signal quiesces, and a quiesce does not wait. But a supervisor that stops the process while a
`withdraw` or `flatten` from the control file is pending has to outlast that stop: the closing wait
(thirty seconds unless you set it), the reads in flight when it ends (a paginated order list, a paced
request), and the closing orders themselves.

So make the grace period generous:

```ini
[Service]
TimeoutStopSec=120
```

```sh
docker stop --time 120 trading
```

And size it against your actual HTTP timeout and your closing wait, not against how long a shutdown
usually takes.

## The three gates that stop you trading, on purpose

**The order list must be read before anything is sent.** A process that has just started cannot know
whether a *previous* process died mid-POST. An empty indeterminacy ledger does not mean nothing is
owed — it means nothing is remembered. So the loop reads the broker's own order list once before it
will send anything, and retries until it succeeds. While that is pending, `report.final_gate_` is
`order_list_unread`.

This is the cheapest half of reconciliation and it needs no persistence at all. The durable half is
the journal: `bind_journaled`, `recover_runner` and `set_journal`, in
[Recovering after a crash](recovering-after-a-crash.md).

**A stale or absent holdings snapshot blocks sizing, and stating a policy is not optional.** A
placement-enabled loop calls either `set_maximum_portfolio_age` or `allow_unbounded_portfolio_age`;
one that states neither holds and the report names the missing call. The library picks no default
duration, because how stale a position may be before it must not be sized against is a risk policy
only the operator can state. A snapshot that was **never read** is a separate hold,
`portfolio_absent`, which no age limit can express — an empty portfolio is the *permissive* answer to
every ceiling and to every target subtraction, so a run that has never read the account would
otherwise size an entry as though it were flat. `allow_absent_portfolio` is the deliberate way out
for a run that genuinely has no holdings to read.

**Within an iteration, the loop polls the order list, then holdings, then data, bars and quotes** — whichever
of them are due. A resting buy that fills
between the two account reads is the reason. Read holdings first and the listing second, and the fill
lands in neither: holdings still flat, the order already gone, and a target strategy buys again on the
next bar. Read the listing first and the same fill lands in both — the target reads as met, and at
worst a cancellation of an order that already filled is refused. Bars and quotes come after both,
because they can send, so on a cold start the first bars meet an account already read.

**A plan sized against holdings older than the listing is withheld** (`portfolio_superseded`), which
no opt-out reaches: it happens when a holdings read failed after a listing, when working orders are
polled more often than holdings (the loop notes it once per run), and for a target an
`on_order_update` handler states during the listing poll. A withheld `TargetPosition` — withheld for
this or because the account was never read or is too old — is retained and planned again at the end of
an iteration — after its polls and `on_phase` — once the account can be trusted and nothing holds; a
later target or order for the same instrument replaces it, and a stop discards it. An `OrderIntent` is dropped, because a fixed quantity
decided against the wrong picture should not be replayed later.

**These holds stop a placement, not everything.** A cancellation naming a row you chose still goes
out under them, because an order that cannot be withdrawn keeps resting and can fill. What does *not*
go out is a plan the library derived from the snapshot it cannot stand behind: a target of zero
against an account that merely *looks* flat would withdraw the orders protecting a real holding, so
such a plan is withheld whole and reported in `withheld_plans_` rather than half-sent.

**A checked sell also needs to know what the broker's figure means.** With
`enforce_sellable_quantity_` on, as it is by default, the guard measures a sale against the quantity the broker said may be
sold — and it refuses, with `sellable_basis_unestablished`, when nobody has established what that
quantity *covers*. That is a different refusal from `quantity_not_sellable`, deliberately: one means
resize the order, this one means declare a basis.

KIS and Toss declare one, so an ordinary cash holding there passes. **A declared basis is not the same
as a coherent reading, though.** KIS can report one instrument as several rows (its pages can repeat a
code), and when those rows state different sellable figures, or
different bases, the guard cannot tell which lot a sale draws from: it refuses **every** sell of that
instrument, a one-share reduction and a flatten's closing sell alike (`sellable_basis_unestablished`).
The library does not add the rows' figures up and does not pick a lot, and a smaller order does not
help. With the check on by default this now applies to every KIS program, not only to those that asked
for it: if your account holds an instrument in more than one row, read its holdings
(`example-kis-account`) before relying on the runner to exit it, and sell such a holding yourself, or
turn the check off knowing what that gives up. **Kiwoom does not by default** — its
coverage is something *you* assert, because Kiwoom's own specification does not say whether
`dmst_stex_tp` filters the positions or only values them, so a Kiwoom run refuses
every sell, a flatten's included, until you set `KiwoomConfig::holdings_sellable_scope_`. You will also meet it if you write
your own source or your own adapter: fill `HoldingsSnapshot::sellable_basis_` (or, for a figure that
arrived per instrument, that row's `HoldingPosition::sellable_basis_`) with the coverage and the
resting treatment your broker actually supports, and the guard enforces. Leave it unstated and the
refusal names the declaration to add rather than being measured against a number of unknown meaning.

With a policy stated, the loop refuses to place while the snapshot is older than it, reporting
`portfolio_stale`. Reconciling a target against
stale positions is how a position gets double-sized by a route that `working_quantity` does not close.
Staleness is measured against `Portfolio::as_of_`, and **that is when the reply arrived here, not
when the positions were true at the broker**. No adapter here gets a time from the broker for a
holdings answer, so the adapters stamp `HoldingsSnapshot::received_at_` with the local clock as they parse, and
`SessionSource` copies it straight into `as_of_`. The gate therefore understates the age of the
figures by however long the request took: a snapshot the broker computed slowly can pass an age
limit it should have failed. Set the limit with that headroom in mind.

**A run that sends to a broker needs the order listing too.** A holdings poll refreshes positions and
keeps the working orders it had; only a working-order poll replaces them. And an order the runner
sends stays counted until holdings, a listing or the order history account for it (below), and the
history is read only after a listing, so without a listing an order that expired or was refused would
stay "working" for the rest of the run. So a runner that sends to a broker
(`Runner::keeps_sent_orders_until_listed`) holds with `portfolio_stale` while the source publishes no
listing, while `PollSchedule::working_orders_` is not set, and while the last listing is older than
`set_maximum_portfolio_age` — whatever the age policy, because opting out of a holdings age is not
opting out of a listing. The report names the missing piece once. Poll the listing more often than
the age by at least a tick: a cadence equal to the age reaches the limit a tick before each poll.
A dry run and an observer are not held.

**A price band is a per-trading-day value, and one nobody has aged is not applied.** `PriceLimits`
is "the highest price allowed today" and for KRX it moves with the previous close, so a band
registered once at startup (`Runner::set_price_limits`) describes the day the process started on, and
would otherwise be clamped into every limit price for as long as the process lived. So:

- `PollSchedule::price_limits_` refreshes it, one request per instrument in the source's universe, at
  market-data priority. Absent by default like every cadence but the calendar's.
- A run states `set_maximum_price_limits_age` or `allow_unbounded_price_limits_age`. A band with
  neither stated is **not applied**, and the report's notes name the two calls, once.
- A band the broker dated is aged from **the exchange's own stamp** — Toss publishes `timestamp`,
  Kiwoom `date` and `tm` — so a successful poll returning yesterday's band does not read as fresh.
  KIS publishes no stamp, so for a KIS band the policy bounds only how long ago it was *fetched*.
  The stamp may only make a band look **older**: one dated after the moment this process received it
  is capped at the receipt instant, because two clocks disagreeing is not evidence of freshness.

**Withholding a band does not refuse an order and does not hold anything.** It returns the order to
the state every run that registers no band is already in: the strategy's own price on the wire. That
is not free, and it is worth knowing what it costs before choosing the policy:

- **A fill can be lost.** Where the stated price is outside *today's real* band, the exchange refuses
  the order, and the clamped price would have been accepted and could have traded. A reducing sell is
  the case that stings — an exit priced below today's floor is refused instead of being lifted onto
  it. `LoopReport::unclamped_orders_rejected_` moves when an order it sent was refused.
- **Or nothing sends it at all.** A buy left above a withheld ceiling is the larger notional, so the
  per-order ceiling, the buying-power check or the gross exposure ceiling can refuse it; and a price
  no adapter will send — a sell at zero passes the grid check — is refused by the binding before any
  request goes out. `LoopReport::unclamped_orders_refused_` moves for both, and no exchange ever sees
  them.

Read both as **co-occurrence, not causation**: orders are refused for many reasons, and a count of
one is one order that happened to be carrying an unclamped price. They are a reason to look at the
policy, not proof about any single order — and **neither can see the case with no refusal in it**, an
order accepted at the raw price that then never filled. `LoopReport::price_bands_withheld_` counts
the decisions rather than their cost. The reason
withholding is still the default: a band whose age nobody has bounded is not evidence about today's
band, and this library does not alter an order's price on the strength of something that is not
evidence. The alternative is not "clamp correctly", it is "clamp to a number from an unknown day",
and that failure is an order resting at a price nobody chose which may never fill. One line of policy
overrides it either way.

## What the report says about orders that did not go out

`Runner::feed` returns a report describing what became of every instruction — fourteen vectors of it
— and `live::SessionSource` discards that report on every poll. Without the loop report's own
figures below, a run in which the broker refused every order would look like one in which it accepted
every order: same iterations, same poll counts, no failures. Apart from those figures, a refusal is
recorded only in the order journal, **if you bound a journaling executor whose terminal write
landed**. `live::bind` does not journal at all: journalling is
`live::bind_journaled`, so a run built with `live::bind` has no record of a refusal beyond the
report. And `bind_journaled` is not itself a promise of durability — it takes whatever journal you hand
it, including a `MemoryJournal` that is gone when the process is, and its *terminal* append can fail
after the broker has already answered, leaving the `PENDING` line and no outcome.

`LoopReport` carries thirteen figures and two records (`last_broker_refusal_`, `last_unbuildable_`), all
describing **the polling loop** — the
stop handler and the closing pass keep their own families, `stop_handler_*` and `closing_*`, so a
refused flatten is reported once rather than twice.

| Figure | What happened |
| --- | --- |
| `orders_unbuildable_` | reconciliation could not build the instruction: no reference data, no price, an unknown grid — **or a quantity that rounded to zero**, which is a deliberate drop rather than a fault, so a non-zero figure is not by itself a reason to go looking for missing data |
| `orders_reconcile_withheld_` | the indeterminacy ledger is holding that instrument: until a listing settles an unknown outcome, or, after a confirmation timeout, until you clear it (or a restart, below). A serialized runner keeps the target and counts it again at each later holdings read |
| `orders_unconfirmed_timed_out_` | an order this run sent was not confirmed by holdings, a listing or its history within the confirmation timeout, or, once its history settled it, a holdings read a timeout later did not show the fill. A serialized runner goes on owing it: its instrument waits for holdings or the order's history, or for you if no sweep ever named it. An overlapping runner withholds the instrument until you clear the ledger or the process restarts (below) |
| `orders_guard_refused_` | `RiskGuard` refused it — **a hold as well as a limit**, since it checks the active holds first, so a halted run reports every order here. Nothing was sent |
| `orders_binding_refused_` | the binding would not send it, or could not reach the broker (a DNS, connect or TLS failure; such an order is kept and retried, see the kept-instructions rules); no request went out |
| `orders_broker_refused_` | the broker was asked and said no; a request was spent. At KIS, Toss and Kiwoom most refusals are counted in the next row instead (counted here: on the KIS and Kiwoom demo servers a sell with nothing to sell and an order sent before the market opens or after it has closed; on the real servers a KIS order of the wrong type for the after-market session and a Kiwoom sell with nothing held; at Toss a placement refused because an opposite order on the instrument is open or being cancelled, `409 opposite-pending-order-exists`, as Toss documents it) |
| `orders_indeterminate_` | the outcome is unknown, so the order may or may not exist: the request failed in transit or was cancelled, the reply could not be read, the broker answered with an HTTP 5xx, or (at KIS, Toss and Kiwoom) its refusal arrived as `PROTOCOL` |
| `cancels_rejected_` | a withdrawal refused outright — **by the broker or by the binding**; `RejectedCancel::by_broker_` distinguishes them and this figure does not. On the KIS and Kiwoom demo servers and on Kiwoom's real server, a withdrawal of an order with nothing left to cancel (one that has filled or already ended) is counted here; on a real KIS account it is still in `cancels_indeterminate_` |
| `cancels_refused_` | a hold refused the withdrawal before anything was sent |
| `cancels_unresolved_` | the reference named an order the snapshot does not hold |
| `cancels_indeterminate_` | the withdrawal's outcome is unknown, for the same reasons; **it may still have withdrawn the order** |
| `plans_withheld_` | a whole plan held back before any of its parts was judged — **for one of four reasons this figure does not distinguish**: the account was never read, it is older than your stated maximum, it was read before the working-order listing it would be reconciled with (`portfolio_superseded`), or a hold is refusing placements for a plan that also wanted to withdraw something. The last two happen on a perfectly fresh portfolio, so do not read this as "the account is unknown". And **`final_gate_` does not always show it**: with `allow_absent_portfolio` the gate is open while a plan that would withdraw something is still withheld |
| `instructions_unavailable_` | local machinery was unavailable, so it was not sent — a pre-send journal write that failed is the usual cause and **not the only one**, since any executor answering `UNAVAILABLE` lands here. Placements and withdrawals together. It leaves a sticky `local_failure` hold, which `final_gate_` *may* name — a higher-priority hold can be reported while that one is still in force — so read this as how many instructions it cost |

A broker's refusal still spends a slot of `max_orders_per_window_`, which every instrument shares, so a target restated after a refusal spends another one each time its order reaches the broker; a later exit on another instrument can then be refused with `ORDER_RATE_EXCEEDED`, which keeps nothing, and must be restated.

**And `last_broker_refusal_`, which is the one worth reading first.** A count tells you orders are
being refused; this tells you which instrument, under which of your own tags, with the broker's own
code and message. One record, overwritten — a run refused ten thousand times keeps the last
one **that came with an error**, and a refusal that says nothing clears it rather than leaving the
previous order's words behind. Empty when *this* run's polling saw no refusal, even though the runner
may still hold one from an earlier run; and empty, with a non-zero count beside it, when the refusals
themselves were silent. It is empty on a dry runner and in a replay, which have no broker to be refused by,
and it misses the KIS, Toss and Kiwoom refusals counted as unknown outcomes (most business refusals;
[Binding a broker](binding-a-broker.md) names the refusals that are not).

**`last_unbuildable_` does the same for `orders_unbuildable_`**: the reconciliation's reason
(`RejectReason`), the instrument and your tag, for the last instruction this run's polling could not
build, and empty when it built them all. `live_program` prints it as `last unbuildable`. A common live
answer is `no_portfolio_value`: a weight-sized instruction (`SizeSpec::target_weight`, which a
rebalancing strategy states) needs a portfolio value, which a replay supplies and a live runner does
not unless you set `Runner::set_portfolio_value`, so it is refused on every pass.

**An unknown buying power blocks buying.** Only if you asked for the check: set
`RiskLimits::enforce_buying_power_` and the loop refuses to send while it has no answer from the
broker about what may be spent, reporting `buying_power_unread`. Set a cadence with
`PollSchedule::buying_power_` and the currencies with `SessionSource::set_buying_power_currencies`,
and optionally an age with `set_maximum_buying_power_age`. Over a broker that reports buying power, a loop
that never asked for the check is never held by it; over one that reports none, see "The run budget".

**Every currency you configure has to answer.** The gate holds until each one the source was told to
poll has a reading the age rule accepts — not merely until one of them does. An account trading two
currencies where only one answers is a budget that never arrived, and one currency's figure is not
permission to spend another's.

The reason it is a hold rather than a refusal per order: sizing a buy against a budget nobody has
stated is the thing the check exists to stop, and a runner that has never been told cannot make a
per-order decision about it. Once a reading exists, an order too large for it is an ordinary
refusal — `insufficient_buying_power`, carrying the budget and the attempt.

All three gates work by holding the guard, which is the library's one primitive for "stop sending
without withdrawing or flattening". **A hold names who took it**, and is released only by them: the loop takes
`portfolio_stale`, `order_list_unread` and `buying_power_unread`, you take `operator` when you call
`halt()` by hand, and the runner takes `local_failure` when local machinery cannot send — usually a journal write that failed, and not only that. Trading resumes when the last hold is
released, so the loop opening its gate cannot lift your halt, and your `resume()` cannot lift the
loop's.

**Your strategy's `on_stop` cannot trade during a stop.** It is dispatched first, while the loop's
hold stands, so anything it submits is refused and counted in `stop_handler_refused_`. A stop belongs
to the operator; an order the strategy adds in that window would be planned against the same snapshot
as the loop's own closing orders and could close the same position twice.

**A `flatten` states its instructions directly** rather than expressing them as a target position.
It asks once for the withdrawal of every listed working order — including one on the same side as the
close, which ordinary reconciliation would keep as progress toward the target, and except an order of
this runner whose withdrawal the broker has already accepted — and then sends a market order for
the position. An order the broker does not list cannot be withdrawn or sized around: at Toss, an order
of a type the API does not list (such as an after-hours closing-price order placed in the app).

**It closes only the part no working order was already trading**, and that subtlety is worth the
paragraph. Ten held against a resting sell for ten: closing all ten alongside it could sell the
position twice, because a cancellation is a request and the resting sell can fill while its
withdrawal is still pending. Ten long would become ten short. So the close is sized to the holding
minus whatever is still working on the closing side — nothing at all, in that example — and
`closing_contended_` counts the positions where that happened. Whichever way it resolves is safe:
if the withdrawal completes, part of the position is still held and the report says so; if it fails
because the order filled, the account is flat. Neither is complete, so `closing_complete()` is
false, and a later holdings snapshot is what tells you which one you got.

**And when the picture itself is unverified, no close is sent at all.** That deduction can only
subtract orders the loop can see, so an order sent after the last listing — or a source that cannot
enumerate orders, like the history fallback — would slip past it and the full-size close would be
the same double sell by a different route. The withdrawals still go, because cancelling only reduces
exposure; the position stays, held and reported. A stop pending when the process starts (the control
file already says `flatten`) makes the startup read itself before it closes anything, so this case is
one of those listed under `closing_source_unverified_` below: a failed order-list or holdings read,
holdings or a listing that are too old, a source with no working-order inquiry, or an order sent after
the last listing.

**A flatten beside your own protective stop therefore takes two runs.** The first withdraws the stop and
leaves the position, contended, and the program exits `CLOSING_INCOMPLETE`. Start the program again with
`flatten` still in the control file: it reads the order list before anything else, sends nothing for the
strategy (the stop's hold is in force from the first iteration, so the strategy cannot place its stop
again), and closes what is held once nothing is resting on the closing side. Between the two runs the
position has no stop. If the cancellation is still pending at the broker, that run is contended too,
sends nothing (its second cancellation may be refused, which the report counts) — run it again; the same
if the first run never saw the stop. Then remove the file.

**An operator's halt refuses cancellations too, including a stop's own.** Note that this is `halt()`
specifically, and not the uninformed holds described above — those let a withdrawal you named go out,
which is the distinction that paragraph turns on. `halt()` means "this runner sends
nothing", and a cancellation is a send — an order-writing request that can itself fail
indeterminately. So a `withdraw` or `flatten` arriving while you are halted cancels nothing, reports
`closing_refused_`, and says "the position is still held" in the notes. That is deliberate: a stop
reaches the process from a signal and from a control file, so a cancellation exempt from the halt
would let `echo withdraw > /var/run/atl/stop` send an instruction your own halt forbade. To get out
after halting, `resume()` first — one deliberate act, and `closing_complete()` then tells you whether
every instruction was accepted.

`report.final_gate_` is an optional, and names the most fundamental hold in force rather than only the
loop's own — so a run that sent nothing because *you* halted it says `operator`, instead of showing you
an open gate while nothing goes out. `guard().holds()` lists every hold when more than one stands, and
`guard().hold_detail(HaltReason::LOCAL_FAILURE)` carries a local-failure detail — whatever the binding
said it could not do, or whatever a caller of `halt_locally` supplied, such as a source that could not
journal a reconciliation decision. A failed journal write is the usual answer and not the only one.
Recorded through the runner it is the **first** such detail, kept while the hold stands; a program that
reaches past it and calls `guard().halt(LOCAL_FAILURE, …)` itself replaces the detail, so if you take
that hold directly the value is yours, not the first cause.

## Did everything I asked for go out?

Ask, because it is not always yes — and note that this is a narrower question than "am I flat", for
the reasons below:

```cpp
if (!report.closing_complete()) {
  for (const auto& note : report.notes_) { std::cerr << note << '\n'; }
}
```

`withdrawn_` and `flattened_` count what the loop **asked for**. `closing_placed_` counts what actually
**went out**. They differ, and the most common reason is the one below.

`closing_complete()` is false if *any* closing instruction failed to go, and there are six ways that
happens — `closing_rejected_` (reconciliation could not build it, the broker refused it, or the
binding refused to send it),
`closing_refused_`, `closing_withheld_`, `closing_indeterminate_`, `closing_unavailable_` (the
local machinery was unavailable, so no broker was
asked — usually a journal write that failed, and not only that) and `closing_unresolved_` (a cancellation named
an order the snapshot does not hold). Cancellations count in these as well as placements: a
withdrawal that failed in transit may have withdrawn the order or may not, and that is not the same
as one that went.

A seventh, `closing_contended_`, counts something different: a close the pass deliberately made
smaller, or did not send at all, because another order might close the same position. See the
flatten note above.

**And one flag covers the case before any of those**, `closing_source_unverified_`. A stop builds its
instructions from the portfolio snapshot — working orders for a `withdraw`, positions for a `flatten`
— so it can only be complete if that picture is current. Six ways it is not:

- **The startup read failed.** A `withdraw` or `flatten` requested before the loop's first iteration
  attempts the startup read itself; if that read fails, the picture cannot contain an order a *previous
  process* left resting. (A `quiesce` does not read: it sends nothing.)
- **An order was sent after the working orders were last read.** The holdings and working-order
  inquiries are separate polls on separate cadences, and `as_of_` is the *holdings* timestamp — so a
  snapshot stamped a second ago can carry working orders read an hour ago, missing an order this
  runner placed in between.
- **A listing is older than `set_maximum_portfolio_age`.** With no age policy stated, no age makes the
  picture unverified.
- **The holdings were never read, or are older than `set_maximum_portfolio_age`.**
- **The holdings are older than the listing** — a holdings read failed after it. A fill between the two
  would be in neither, so a `flatten` could miss both the order and the shares it bought.
- **The source does not publish working orders at all.** A broker without the working-order inquiry
  falls back to reading order *history*, which satisfies the startup gate but never fills
  `working_`, so a withdrawal cannot be built from it. A source declares
  `static constexpr bool provides_working_orders = true` to say it does; anything that does not
  declare it is treated as one that does not, because the cost of guessing wrong is a stop that
  reports complete with an order still resting.

All but the last are what the closing wait reads for, and usually cures. When it
cannot, the pass still sends what it can see, because withdrawing some beats withdrawing none, but it
will not call the result complete, and the note says which of these it was.

Three more keep `closing_complete()` false. `closing_unsizable_` counts positions whose close could not
be sized: holding rows that do not add up, a closing quantity that cannot be represented, or a same-side
working quantity that cannot be subtracted. `closing_unconfirmed_` counts orders this runner sent that
neither holdings nor a listing accounted for when the pass ran: exposure it could not withdraw or size
around. And `closing_interrupted_` says the run was abandoned for failing polls while a `withdraw` or
`flatten` was pending: the pass did not run at all, and the runner is left unable to send.

**It is not a confirmation of anything at the exchange.** `true` means every instruction the loop
asked for was *accepted by the broker*, and that is where the library's knowledge stops. An accepted
closing order may not have filled, which only a later holdings snapshot shows. An accepted
cancellation may not have completed: cancellation is asynchronous — Toss, for one, publishes
`PENDING_CANCEL` while it is in flight and `CANCEL_REJECTED` when it fails, returning the order to its
previous state — so a withdraw that reports complete can still have orders working.

So after any stop, read the broker's own order list and holdings before believing anything about the
state. `closing_complete()` answers one question only: did anything fail to go out.

**`RiskLimits::permitted_phases_` defaults to `{MarketPhase::OPEN}`, and a flatten outside market
hours still goes out.** The phase limit governs what an order *opens*, not what it closes: an order
reducing a held position toward flat is permitted in any phase, because a limit that cannot be
de-risked past turns "the market is shut" into "you may not reduce risk". So an operator who asks to
be flat at 22:00 gets a request sent, and very likely a *broker's* rejection rather than the
library's — which is the better answer, since it is the venue's own, and recorded beyond the report
**if you bound a journaling executor and its terminal write landed**: `live::bind` does not journal,
`live::bind_journaled` does, and a failed terminal append leaves the `PENDING` line with no answer
beside it. Whether a recorded answer then outlives the process is a property of the journal you handed
in — a `MemoryJournal` is gone when the process is.
`LoopReport::sends_outside_permitted_phase_` counts how often that happened. When that request came
from a strategy's `TargetPosition` — a flatten stated on `POST_CLOSE` is one — and the
broker rejected it, the target is kept and the exit is sent again at the next session's open (below).
The operator's own `flatten` is an order, not a target, and ends with the rejection.

**Every other limit still applies to that flatten, and each of them is silent in the same way.** A
sellable check with no broker reading, a per-order ceiling, a position ceiling, a halt: any of these
refuses the exit, the report says `closing_refused_`, and a note ends "the position is still held".
An operator who asks to be flat and hears nothing would believe they are. This is why the counts are
separate rather than one number, and why `closing_complete()` exists.

**An opening order after the close is refused exactly as before** — `PHASE_NOT_PERMITTED` — **but a
target, or an order, is kept for the next session.** This is the case every daily strategy meets: each shipped
adapter stamps a daily bar at 00:00 KST, `SessionSource` feeds it once its day has ended (at the next
midnight), and the strategy decides while the market is shut. A `TargetPosition` whose opening order
the phase limit refused, or whose exit it admitted and the broker (or the binding) then refused (a
broker not taking orders at midnight does), is kept (`Runner::targets_retained_for_phase`) and planned again in the
first iteration whose phase the limit admits — against that iteration's holdings, listing and prices.
That is what a replay does by filling at the next bar's open. An exit refused because an opposite order
on the instrument is open or being cancelled (`BrokerError::opposing_order_pending_`, Toss's
`409 opposite-pending-order-exists`) is not kept: the open says nothing about that order, so the
strategy's next statement decides. The rules around it:

- One per instrument, the latest statement kept; a later target or order for the instrument replaces
  it, as does an `on_phase` target at the open.
- A stop discards it, and so does an operator's halt or a local failure: a decision made hours before
  a halt must not go out when the halt is lifted.
- **An order the broker could not be reached for is kept the same way**, whatever the phase it failed
  in (it is still released only in a phase the limits admit): a DNS, connect or
  TLS failure, a closed client, or a failed token request -- anything that never left the process,
  except the client's own validation, which would refuse it again. Dropped, the decision waited for its
  next bar: a day, for a daily strategy, and a protective stop missing for the whole session. It is
  offered again only after a holdings read newer than the failure, which is the evidence the broker
  answers again, so a dead connection is not retried every tick. Each failed attempt is reported as a
  `BINDING_REFUSED` rejection while the order waits, and it is counted in the `_for_phase` figures
  above. **So is an order the broker turned away for its rate limit** (KIS's `EGW00201` at a busy
  open, when answered with HTTP 200; KIS's HTTP 500 shape leaves an order indeterminate instead, see
  [Transport and pacing](transport-and-pacing.md)): the broker answered and processed nothing, so it
  is reported as `BROKER_REFUSED` and kept the same way, except an `OrderIntent` carrying an
  idempotency key, which the broker has seen. Like a phase refusal neither has an age limit: one kept near the close and not stated again goes out at the
  next open (an intent only if its book is unchanged). A rate-limited retry is a request like any other,
  so a tight `max_orders_per_window_` can refuse it, and a guard's refusal is final. An order whose
  request *was* written and whose reply was
  lost is not this: it may exist, and recovery resolves it from the broker's lists.
- **An `OrderIntent` is kept the same way** (`Runner::intents_kept_for_phase`) — the commonest is a
  daily strategy's protective stop, which a broker refuses at midnight; unkept, it would be restated
  and refused every midnight, and the position would never be protected live. But an intent states a quantity
  decided against midnight's book, so at release it goes out only if the instrument's holding is still
  what it was when it was kept, and a kept intent carrying a trigger -- a stop sell or a breakout stop
  buy alike -- only if no stop now rests there; otherwise it is dropped and counted
  (`Runner::kept_intents_dropped`). The check reads the book before the kept targets it follows are
  placed, so a kept exit and a kept stop on one instrument go out together, as the pass stated them;
  `enforce_sellable_quantity_` or the broker's own sellable check is what refuses the second sell. Each instruction is kept once, intents in the order
  stated, after the kept targets. An intent withheld for the account is still dropped; so is a keyed
  intent a broker answered (a second order would reuse the key). A weight-sized intent skips the
  holding check, because it is planned again as the position it states. Kept intents are not
  journalled: a restart before the open loses those the newest bar does not state again (a stop the
  strategy restates on every bar comes back from the history the new process reads). **A restart during
  the session sends any quantity- or notional-sized `OrderIntent` the newest bar states again**: the new
  process feeds that bar live, in `OPEN`, and such an intent is planned without reading the book, so
  nothing sees the copy an earlier process sent this session -- the morning's release, or a process
  started after the open. Each restart sends it once more; a supervisor restarting a crashing process
  every minute sends it every minute (`max_orders_per_window_` counts in memory). A second stop sell is
  likely refused by the broker's sellable check, or by `enforce_sellable_quantity_`, which deducts the
  resting stop. A limit buy is sent again whenever the strategy states it again (always, while the first
  copy rests unfilled); of this library's limits only `max_position_quantity_` and
  `max_gross_exposure_`, which count the resting buy, refuse it. A `TargetPosition` counts what is
  working and is not affected (nor is a weight-sized intent, planned as one): state one for anything
  that must survive a restart. A `CancelIntent` does not forget them; released together at the open they
  can meet `max_orders_per_window_`; and a target and an intent kept by one pass while a stop rests can
  supersede each other on release (the later statement wins, as always). The run's report notes how many
  were dropped.
- It lives for one `PollingLoop::run`. A restarted process re-derives it from the history the source
  feeds on its first poll; a second `run` on the same source does not, because that source has already
  fed those bars, so the decision waits for the next bar.
- It is placed in the first `OPEN` iteration, after 09:00, so it misses the opening auction the replay's
  fill at the open stands for. **Do not add `MarketPhase::PRE_OPEN` to `permitted_phases_` to reach
  the auction**: `PRE_OPEN` begins at 00:00 on a trading day, so the midnight decision would go out at
  midnight, a broker not taking orders would reject it, and — the phase having permitted it — the
  target would be dropped.
- **It helps only while `permitted_phases_` stays inside the hours the broker takes orders.** A target
  whose order a broker rejects in a permitted phase is not kept: that is a refusal of the order, not of
  the hour. (A rate-limit refusal is the exception, above: it is about the moment, and is kept.)
- It is planned against that iteration's holdings and listing, and against the **last price the runner
  has**: with bars alone that is yesterday's close, because the session's forming bar is not fed, so
  sizing and the buying-power check do not see the opening gap. Poll quotes (`PollSchedule::quotes_`)
  for a price from the session.
- **Do not copy a replay's `permitted_phases_ = std::nullopt` into a live program.** Every replay example
  sets it, because a replay's clock visits only bar period ends; live, it sends every daily decision at
  midnight, where a broker rejects it.

### The history a cold start reads

**An instruction reaches a broker only when it was decided on the newest closed bar the source held
for that instrument at that poll.** A cold start's first read is a history — `live_program::Settings::
bar_count_` bars per instrument — and `SessionSource` shows all of it to the strategy, in period-end
order across the universe as a replay would, so indicators and a strategy's own state are warm. But
everything decided on the older bars is discarded (`Runner::feed_warmup`), counted
(`Runner::warmup_instructions_discarded`, `SessionSource::bars_fed_as_warmup`) and noted once in the
run's report; only the newest bar's decision can be sent, or kept for the phase. The same holds for a
backlog after an outage: two missed daily bars are both shown, and only the newer one acts.

Why it matters: otherwise a restarted process would act on every signal in its history, at today's
price. An event-triggered strategy — one that enters on "not holding and oversold" — would meet an
oversold bar months back against a flat book and buy again a minute after the previous process had
sold. A level strategy (a moving-average crossover stating its target every bar) would be right only
by accident, because only its last target survives.
So a process started overnight and one started during the session take the same decision: the
newest bar's. Four consequences to design for:

- **State levels, not transitions**, including for cancellations: a transition detected on history is
  not acted on, and the newest bar's pass must be able to say what to hold without having seen it
  happen.
- **Poll bars no slower than their interval.** A poll that brings five minute bars acts on the newest
  only; for a level strategy that is the position a continuous process would hold, for an event
  strategy a signal lost (and counted) rather than one acted on late.
- **An instrument whose read ends early waits.** Only a newest bar whose period ended strictly after
  every history bar of the read can send, so a name suspended today or for days — its newest bar no
  later than the others' history — is shown to the strategy as history, and its own decision waits
  for its next bar.
- **A bar query that fails feeds nothing that poll**, for any instrument: the next poll reads them all
  again. One name that always fails therefore stops bars for the whole universe, and the loop reports
  the failing poll.

A source of your own must do the same: feed a read's new bars in period-end order across
instruments, and feed live only each instrument's newest bar whose period ended strictly after every
bar of the read fed as history; everything else goes through `feed_warmup`.

## The market phase, and what the loop needs to know it

The loop derives the phase each iteration from two things:

- **the session's open and close**, from one of two places, chosen at compile time from the source:
  - a source that declares `states_calendar_sessions` (a `live::SessionSource` whose market-data broker declares `has_calendar_sessions`) takes them from the hours its adapter fills in each calendar day, as instants, so daylight saving and early closes are right (`strategy::stated_session_phase`);
  - any other source uses **a session window you state**, `set_session_window(...)`, defaulting to `SessionWindow::krx()`.
    Of the library's brokers only Alpaca fills session hours; for the others this is configuration rather than something the library discovers.

  For a market that is not KRX, state the window either way: under stated hours the phase comes from the calendar, but `Context::session()`, which `SessionEdges` and `bar_period_start` read, is still the window.
- **a trading calendar it polls**, `PollKind::CALENDAR`. This is the one cadence in `PollSchedule` that
  is **on by default**, six hours, because a loop without a calendar has an uncovered date, an
  uncovered date is `MarketPhase::UNKNOWN`, and `UNKNOWN` is not in the default
  `permitted_phases_` — so every order opening a position would be refused. KIS's client caches and
  answers a covered date without a request, so four polls a day cost one request a day.
  For a broker without a calendar (Kiwoom), `live::TradedToday` over its market-data session states today open once one of the first three instruments has a daily bar dated today with volume, read after the open.
  Poll it every minute (`PollSchedule::calendar_`) and permit only `OPEN`.

`on_phase` fires on a change, once, with this iteration's prices and portfolio already installed. A
strategy written on it — a flatten at the close, as in `example-strategy-dryrun` — behaves the same live as in a
replay **of intraday bars**. A daily replay's clock visits only bar ends, so there it fires about once
in the whole run (see "Reading a backtest honestly").

**If you write your own source**, one rule is yours to keep, in two halves: write the trading calendar
during `PollKind::CALENDAR`, nowhere else, and **do not feed the runner from that poll**. The loop
re-derives the phase before every call it makes that could send, but nothing of its runs between your
`set_calendar` and your `Runner::feed`, so a poll that does both settles an order against the phase as
it stood when that poll began. `SessionSource::poll_calendar` installs a calendar and feeds nothing,
which is the shape with no edge.

A source that wraps a `SessionSource` by composition must also forward its `states_calendar_sessions`, and its `reports_buying_power`.
A source that does not declare `reports_buying_power` is treated as one over a broker that reports no buying power: without `RiskLimits::run_budget_`, every placement is held as `buying_power_unread`, and a note names the missing constant (see "The run budget").
A source of your own that stands for no broker declares `static constexpr bool reports_buying_power = true`.
If a source that does not declare `states_calendar_sessions` installs a calendar whose open days carry session hours, the loop does not fall back to the window: the phase is `UNKNOWN`, every opening order is refused, and a note names the missing constant.
The loop cannot see the one case left: over a declaring broker whose hours all failed to parse, such a source still runs on the window.

The same rule applies to a **strategy**: `on_phase` and `on_stop` receive a mutable context, and
`Context::set_calendar` is not theirs to call — read `calendar()` instead, which is what it is published
for. A calendar revised by `on_stop` is the one case the loop can still answer, because the closing pass
is a separate call and the phase is re-derived before it.

Where it cannot, it witnesses: `LoopReport::sends_under_a_revised_phase_` counts the calls where the
phase moved *and* a request went out, with a note naming the call. It is a contract diagnostic rather
than proof that a particular order was mis-checked, and it says so.

When the phase cannot be established, the run says so: `final_phase_` is `unknown` and a note names the reason — a calendar with session hours under a source that does not declare them, no cadence configured, no calendar published by the broker, every poll failed, the date is uncovered, or (under filled hours) the hours do not decide the instant.
It is deliberately **not** a halt: a halt would also stop cancellations, which `Runner::send_cancel` exempts from the phase limit because withdrawing only ever reduces exposure.
`RiskGuard` already refuses every *placement that opens a position* with `PHASE_NOT_PERMITTED`, and permits one that closes a held position — which is the case a halt would wrongly stop, for the same reason it would wrongly stop a cancellation.
So there is nothing a halt would add and something it would take away.

## Reading soon after an order notice

A source built with a broker's order stream (`live::SessionSource<Session, Journal, MarketData, Stream>`, with `Stream` from `order_stream_t<Session>`) reads working orders and holdings soon after the broker says an order moved, instead of at their next due time.
A notice means only "read now": it carries nothing into the runner, and the REST reads stay the only truth.
The loop reads the listing, then holdings, the stream's `settle` time after the notice, under the same phase and gate as an iteration; nothing else runs, and the iteration cadence keeps its times.
It starts once an iteration has read both kinds; a failed or refused triggered read turns it off until an iteration reads both again, and is not counted by `FailurePolicy`.
The control file is read before a triggered read, as an iteration reads it; a stop ends the wait at once, and a waiting stop reads on its own floor, not on notices.
A triggered read never comes sooner than `settle` after the last account read, and an iteration due at the same time that reads both kinds takes its place.
The stream starts only over a client with a rate-limit budget, so the reads it triggers are paced like every poll; a stream that fails or gives up leaves the run polling as before.
Its owner stops it after the run, the journal and the report.

## Books from a stream

A broker whose stream carries books names it in its traits, and `depth_stream_t<Session>` is that type (`NoStream` otherwise); pass it to the source as its stream.
Set `PollSchedule::depth_` to the tick: each depth poll reads the books the stream holds in memory and feeds each instrument's latest book received since the last poll, in universe order, to `on_depth` and `ctx.depth` (see the strategy guide).
Universe-order delivery can move the callback clock backward between instruments; compare a book's age against a current observation when freshness matters.
An exception from `on_depth` during that poll ends the source, because an order the handler submitted may be unsettled: every later poll of it throws `std::logic_error`, so restart with a fresh runner and source.
Kiwoom's `depth_stream_t` registers `0D` on its notices' session for each instrument on the client's market tape, and its books carry that tape's venue whatever the subscribed instrument names.
A Kiwoom book serves no bar ending at or after the opening of the next KRX call window after the earlier of its stamp and its receipt (`valid_until_`), and a disconnect or a malformed frame leaves the lanes without a top until their next book.
KIS's `depth_stream_t` subscribes `H0STASP0` on its order-notice connection, KIS's one stream connection per app key, for at most `max_symbols` distinct symbols, and every lane gets KRX's book with `venue_` `KRX`, whatever venue it names.
Books KIS marks as expected and books stamped or received inside KRX's call windows are `indicative_`; the demo host closes the connection on the hour, so the lanes have no top until the reconnect resubscribes them and their next book.
A KIS book serves no bar ending at or after the opening of the next KRX call window after the earlier of its `BSOP_HOUR` and its receipt (`valid_until_`), and a rejected record or frame leaves its lanes without a top until their next book.
Toss's `depth_stream_t` declares `orderbook:kr` beside `personal:order` on its order-notice connection, one of the account's two Toss connections, for at most `max_symbols` distinct codes; its books are KRX and NXT merged (`COMBINED`) and may look crossed, books received or stamped inside KRX's auction windows are marked `indicative_`, and a lane has no book until its book first changes after the subscription.
A Toss book serves no bar ending at or after the opening of the next KRX call window after the earlier of its stamp and its receipt (`valid_until_`), and a disconnect or a malformed frame leaves the lanes without a top until their next book.
With a depth stream each intraday bar delivered live also takes its top (`BarEvent::top_of_book_`), read from the stream's store at delivery, with no depth poll needed; `tops_attached()`, `tops_missing()` and `first_missing()` count the bars that had one and did not.
A strategy declaring `reads_top_of_book` does not compile with a source whose stream carries no books.

## Poll failures are not send failures

A poll that fails sent nothing, so nothing needs reconciling and no ledger entry is owed. A quote that
did not arrive is an absence of information, and the loop carries on without it.

What it does bound is repetition: `FailurePolicy::consecutive_limit_` consecutive failures of one kind
and the loop quiesces rather than spinning against a broker that is refusing it, reporting
`final_gate_ == poll_failing` with `stopped_by_` empty — so you can tell the loop's own decision from an
operator's stop. Counted per kind, so a
broken working-order inquiry does not mask a healthy bar feed, and **consecutive** rather than
cumulative, so one failure in three is degraded rather than down.

A rate-limit refusal is specifically **not** a failure. It is the limiter working, and the controller
already holds capacity back from polling so that an order is never the request that waits.

## Asking the broker what the account can do

Two checks, each the broker's answer rather than a limit you chose. The sellable check is on by
default; the buying-power check is off until you turn it on.

```cpp
// enforce_sellable_quantity_ is true: refuse a sell of shares the broker has not said may be sold
strategy::RiskLimits limits;
// refuse a buy the broker cannot fund
limits.enforce_buying_power_ = true;
```

The sellable check is on because the alternative is worse than a refusal. A sale the account cannot
make is refused by the broker in its reply, which at KIS, Kiwoom and Toss reads as an unknown outcome
(the KIS and Kiwoom demo servers' refusal and Kiwoom's real server's are recognized as a rejection; the real
KIS server's is not):
a serialized runner then owes an order nobody can find, and the instrument stays withheld until you
release it (`Runner::release_obligations`). Refused by the guard instead, no placement is sent or
journaled and no new obligation is created (at Toss the read-only sellable inquiry may still have been
made, and an order owed from earlier stays owed). Turning the check off is for an account that can borrow, or for a simulation; it borrows
nothing by itself.

**What they cost differs by broker, and `BrokerCaps::sellable_source` says which you have.** At KIS
the sellable figure arrives on every holdings row, so the check costs nothing at all. At Toss it
takes a request per instrument you actually sell, spent at the moment the sell is planned and kept
with the position until the next holdings poll replaces it.

**At Toss the check is a request, and a request can fail.** If the inquiry is refused or does not answer
(Toss rate-limits), the figure stays absent and that pass's sell is refused, a flatten's closing sell
included. Nothing retries it: the sell goes out when the strategy states its target again, or the
flatten is asked again, and the inquiry answers. This is the one network call the default adds to an
exit.

**The observer at Toss cannot ask.** `live::bind_observer` records and sends nothing, and it cannot
make Toss's per-instrument inquiry, so it reports a sell as refused where a live run would ask and
could send it. At KIS, and at Kiwoom once the scope is set, the figure is on the holdings and the
observer sees what a live run sees.

**Absent is not zero.** A figure the broker has not stated is unknown, and unknown refuses. Neither
check falls back to what you hold or to `cash_in()` — a position is not evidence of a *sellable*
position, and settlement, pledging and locking are exactly the gap being reported.

**A pass sizes against what it has already sent.** Two sells of sixty against a hundred sellable do
not both go out, and neither do two buys the budget can only fund once. The reservation outlives the
pass, so a second bar before the next poll cannot re-spend the same money.

**Every order sent to a broker counts as working until the broker shows what became of it, whatever
the limits** — on a broker that lists working orders, which all four shipped ones do. Any later pass
therefore sees the order an earlier one sent and does not send it again: two bars of a minute strategy
between listings, a runner driven by hand, a quote and a bar in one iteration, with or without the
checks above (and `SessionSource` feeds a cold start's history as history, above, so only its newest bar
can send at all). A dry run and `live::bind_observer` send to no broker, so their rows carry
no broker reference — a later opposing target would ask to withdraw an order identified by nothing — and
for them an order stays counted across passes only when `enforce_buying_power_`,
`enforce_sellable_quantity_`, `max_position_quantity_`, `max_gross_exposure_` or `run_budget_` reads it,
or it is a stop; otherwise they report a restated target again on every pass.

A listing alone does not end it. A market order that filled at once is in no listing, a
resting order may not be listed yet, and a listed one can fill and leave; in each case a holdings answer
that lags the fill does not show it either, and a target would send the order again.
So the runner remembers each accepted order with the instrument's holding when it was sent
(`Runner::unconfirmed_orders`), and before every pass shows it as a reserved row of whatever nothing
explains yet: the order's quantity, less what holdings have moved since in its direction, less what a
listing still shows for it. It ends when holdings show the whole quantity. An order that left the
listing, or that the runner withdrew, is looked up in the order history after the next listing
(`SessionSource` reads it on demand), and its filled quantity becomes what holdings must show; one that
ended with nothing filled is forgotten. For a runner that overlaps orders, on a loop with a market
calendar, a DAY order's history row is taken as final once the session closed. An order whose quantity
stays unexplained for ten minutes (`set_confirmation_timeout`) is looked up once more; if the history
says what it filled, holdings get one more timeout (judged by a holdings read taken that much later) to
show it. One still unexplained then is counted as `LoopReport::orders_unconfirmed_timed_out_`, and what
follows depends on the runner:

- **A serialized runner** (`Runner::serialized`, the default for one that journals what it sends) goes
  on owing the order. Its instrument stays withheld until holdings or the order's own history account
  for it, in this process and after a restart, since the journal restores it. The ledger is marked only
  for an order no sweep ever named.
- **A runner that overlaps orders** withholds the instrument in the ledger until you clear it (or the
  process restarts: the ledger is in memory; and a sweep that resolves another open instruction on the
  same instrument lifts it too).

A timeout too short costs trading, never a second order. Either way the count waits for a holdings read
taken a full timeout after the quantity became unexplained (or after the history settled it), so a slow
holdings cadence delays it, never makes it early.

**An order whose reply was lost is counted the same way, from the send.** Its instrument is
withheld in the ledger until a sweep of the broker's lists says what became of it, and meanwhile the
order is tracked but not shown: no placement on the instrument can go out, and a listing that already
carries the order would otherwise count it twice and have a target withdraw the real one. It does not
time out while the ledger holds the instrument. When the sweep finds it (`MATCHED`), the order is
counted on, by the number the sweep found, until holdings show it, and the ledger lets the instrument
trade again once the sweep has decided everything open on it. (Otherwise a market order that had filled
would be in no listing, holdings lagging the fill would not show it, and the next bar's target would buy
it again.) `SessionSource` does this for every recorded resolution; a source of your own that
calls `reconcile_against` should call `Runner::resolve_indeterminate_placement` the same way, and so
must you after clearing the ledger by hand: an order nothing names once the ledger is clear shows as a
reserved row with no broker reference (a resting one is then counted beside its own listed row), waits
for holdings, and past the confirmation timeout withholds its instrument again, counted.

**When the sweep finds no order (`NOT_PLACED`), the two kinds of runner part.** The finding is that no
row of the order list or of the order history of its send matched within the window, and the journal
line says that and no more: a list can lag an order the broker accepted, and nothing the brokers
publish says "every order accepted so far is listed".

- A runner that overlaps orders forgets the order.
- A serialized runner keeps it owed, with no name (`ObligationState::UNNAMED`), and places nothing on
  its instrument. From then on `SessionSource` looks for it again at every order-list read, in the order
  history of the days around its send, and names it on one dated row of the same shape inside the send's
  window, never on an undated row and never on a row that could be another of the journal's orders as
  well (one of the same shape sent within half a minute of it: such an order stays unfound). A named
  order is accounted for as any other, by holdings or its own history. If no such row ever comes (the request
  did not reach the broker, or the row never appears), only `Runner::release_obligations` ends it, in
  this process and after a restart. The search costs one history read per order-list read while such an
  order is owed.

The first sweep's rule is narrower, in either kind of runner: a row carrying the order number the journal
records for another of its placements, inside that placement's own send, is not the lost order's, and
makes the verdict `ambiguous` (an order of the same shape that this runner sent just before is not taken
for it). A row of that shape whose number the journal does not record for anyone is still a candidate,
and two rows that both fit read as `ambiguous`.

### An order nobody can account for stops the run

One instrument held back does not hold back the rest of a strategy. A pair goes on trading its other
leg against one that cannot move; a rotation buys the next name beside one it could not sell. Every
order stays inside its own limits while the account holds what the strategy never asked for.
`RiskLimits::max_gross_exposure_` bounds what such a run can buy on top; nothing in the library keeps
two legs together.

So a loop stops placing by itself, in two steps, for an order a serialized runner owes that has no
name (`UNNAMED`) or is held for an operator (`OPERATOR`):

1. **Ten minutes after the order was sent** (`PollingLoop::set_owed_order_limit`), on the loop's clock,
   the loop holds every instrument (`final_gate_` reads `stopping`): nothing a strategy asks for goes
   out, a withdrawal included. The loop takes the hold where it checks its holds, before every poll and
   once after an iteration's polls, and everything up to its next check runs on the last one: a poll
   already begun when the ten minutes pass is not interrupted, nor is the end of an iteration (the
   phase handler, then the retry of kept targets). So an order can still go out after the ten minutes,
   until that next check. Every order-list read that begins after it runs under the hold, its handlers
   too, and the hold stays through a failed read and through a run that gives up on failing polls.
2. **At the next successful read of the order list in an iteration that began after the ten minutes**,
   whose sweep is the order's chance to be named: if
   the order is still not accounted for, the loop requests a `quiesce`. Nothing is cancelled or closed,
   and the order is still owed. `LoopReport::owed_stop_` names the order and a note says what to do;
   `example-live-program` exits 8. If that read names the order instead, the hold is lifted and the run
   goes on.

So ten minutes, and whatever the loop was doing when they passed, bounds how long a run places beside
such an order, not when it ends: a loop that reads the order list every fifteen minutes stops at that
read, and later still while reads fail. The ages are
measured on the loop's wall clock against the journal's stamps, as everything about a serialized order
is; a clock set forward shortens them and one set back lengthens them. A start with such an order from
an earlier day places nothing at all, on any instrument, and stops again at every start until the
order is accounted for.

What it does not do:

- **It does not repair anything.** An order lost beside another sent in the same pass leaves the account
  as that pass left it: one leg of two, or three names where two were meant. The stop prevents further
  strategy submissions, and that is all: a resting order of the strategy's can still fill, and the
  strategy can no longer withdraw it or close what it holds.
- **It does not say the order failed.** An order the broker accepted, whose reply was lost and whose row
  no list showed within the limit, stops the run too.
- **It does not watch an order the broker named.** Such an order waits for holdings or its history
  however long that takes; `Runner::obligations` lists it with the time it was sent.

To go on, read the broker's order list, order history and holdings for the instrument yourself and
decide what the account should hold (cancel the order if it is resting). Then, in a program of your
own: `Runner::release_obligations(instrument, reason)`, `ledger().resolve_after_reading_orders(instrument)`
if the ledger still holds the instrument (a release leaves the ledger alone), `StopSource::clear` and
`guard().resume(strategy::HaltReason::STOPPING)`; the next order on the instrument waits for a holdings
read received after the release. Orders the journal owes on other instruments stay owed.

`example-live-program` has no command for a release, and its only way on gives up the whole journal:
moving it aside, keeping it, so that the next start begins a new one. That forgets **every** order the
journal still owes, on every instrument, and a new journal lets such an order be sent again: a resting
order shows in the new run's order list, but once it fills and leaves the list before holdings show the
fill, nothing remembers it. The program lists the orders when it exits 8. Move the journal aside only
once **none of them can execute any more**: each has ended (filled in full, or cancelled with its
history row saying so) and holdings show its final fills. A cancellation only requested, an order list
that no longer shows the order, and the close of the session do not show that. An order you mean to
leave working keeps its place in the journal; the example offers no safe way on in that case, and a
program of your own releases the one instrument instead.
The same condition holds when the program starts nothing because a journal line cannot be read (exit
3): its way on is also a new journal, and a damaged journal may not name every order it tracks, so
the orders to check are all those sent on the account since the journal began, on every day of the
order history, and those still working.
`set_owed_order_limit(0)` turns the stop off, for a program that watches `Runner::obligations` itself.

A serialized runner over a broker that lists no working orders places nothing (`Runner::serialized`), so the only such
order it can owe is one a journal restored; the stop then comes at the startup read of the order list.

**A target never re-places what it only reserved.** A reserved row has often filled already,
so when a target finds more working on its side than it wants, it still withdraws every row there, but
sizes the replacement net of the reserved ones: withdrawing a finished order is refused, and a whole
remainder sent beside it would buy again every bar while holdings lagged. A reserved order that was still resting is withdrawn all the same.

**In serialized mode the target is then kept** (`Runner::targets_retained`) until every order on the
instrument is accounted for, and planned again against holdings that show what the order did: the rest is
placed, or nothing if the target is already met. A reversal is the plainest case. Flat, stated right after
a buy that holdings do not show yet, withdraws the buy (refused, if it has filled), waits, and sells what
was bought once holdings show it; a strategy that states a change once does not lose it to the
unconfirmed order. A kept target passes every limit again when it is planned, though, and a guard's
refusal then ends it as it ends any target (only a phase refusal is kept): if the sellable check
refuses that sell, because the figure is absent, lower than the holding or unanswered at Toss, the exit
is gone until the strategy states it again.
The withdrawal is attempted once and not repeated while the target waits: on the KIS and Kiwoom demo
servers a second one was refused, and outside the recognized replies (those two servers', and Kiwoom's
real server's) such a refusal reads as an unknown outcome that holds the instrument. So if the first withdrawal failed
or could not be sent (an order restored after a restart has no reference to withdraw by until a listing
shows it) and the order is really resting, the kept target does nothing more by itself; a target stated
again withdraws again. A target whose order the ledger withholds (`orders_reconcile_withheld_`) is kept
the same way, and planned again at each later holdings read until a listing has settled the instrument.
Keeping a target promises neither the withdrawal nor the position, and it does not survive a restart.
In overlapping mode nothing is kept, and the rest is placed the next time the target is stated, once the
order's history says what it filled or holdings show it.

The cost is waiting, on exits as on entries: a sell target whose reserved sells exceed the need sends
nothing until holdings credit them (or the confirmation timeout withholds the instrument), and at
Kiwoom, whose cancelled-order rows are not yet verified, a withdrawn order may wait for that timeout. A
replay or a dry run does not do this.

A trade made outside the runner on the same instrument never doubles an order either: one in the same
direction ends the wait early, one in the other direction keeps it until the timeout withholds the
instrument. A source of your own that reads no history never times one out: the row stays for the rest
of the run, which under-trades the instrument.

**On Kiwoom, an order the runner withdrew may end in that mark.** Kiwoom gives a cancellation its own
order number, and whether the original order's history row then reads as ended has not been observed;
if it does not, its instrument is withheld ten minutes after the withdrawal, until you clear it. KIS's
was observed and is read as ended.

**Passing is not a promise.** These are readings, and a fill against a resting order moves them
without telling anyone. The check is the difference between sizing against the broker's last answer
and sizing against nothing.

## Short positions

A `TargetPosition` is signed, and a replay will short if you let it. Live, **no adapter this library
ships can open a short**: KIS, Kiwoom and Toss are bound to their cash orders, and Alpaca's client reads the position before each sell and refuses one above it. A target below zero
becomes a sale of shares the account does not hold, and the sellable check refuses it
(`quantity_not_sellable`; at Kiwoom with no sellable scope set, `sellable_basis_unestablished`, as for any sell). A target that crosses zero, from five held to minus one, is refused whole:
the runner does not sell the five and call it done, because turning a reversal into an exit is your
strategy's decision. State flat if flat is what you want on a cash account. (Stated while the
instrument still owes an order or is marked, such a target is first kept and counted withheld at each
read, and refused once the instrument clears.)

The refusal is of the order, not of everything the target implied. A target's withdrawals go out
before the guard sees its orders, so a target below zero behind a resting protective stop withdraws
the stop, waits for it, and is then refused: the holding is left long and unprotected. The same holds
for any target whose sell the check refuses, a flat target at Kiwoom with no sellable scope included. "A refused
short sends no placement" is always true; "it sends nothing" only where no working order stood in the
target's way.

What a cash account can do is buy a fund that moves against an index.
[`examples/example-inverse-fund.cpp`](https://github.com/algotradelib/algotradelib/blob/main/examples/example-inverse-fund.cpp)
is a strategy that reads one instrument for its signal and states an ordinary long target for an
inverse fund, by the fund's own name, with the fund's own prices, lot and bars. The library does not
translate a negative target into such a purchase, and should not be asked to: the two are different
positions.

- An inverse fund targets the opposite of its benchmark's **daily** return and resets every day. Over
  weeks its value parts from what a short opened at the start would be worth, in either direction. A
  benchmark that goes 100, 110, 100 is flat; a perfect daily inverse of it goes 100, 90, 98.2.
- It is an index product. It is not a short of a stock, and it does not hedge one.
- It spends cash; a short credits cash and owes shares, with a borrow fee, a recall risk and margin.
- It has its own costs and tracking difference, and its benchmark is usually a futures index.
- Whether an account may buy a given fund is the broker's to say.

Korean brokers do offer real shorts through other doors (a stock loan order at KIS, futures), on
real accounts and with agreements this library knows nothing about. Neither is implemented.

## What the broker says it charged you

`LoopReport::charged_costs_` carries the commission and tax the broker stated on the orders this run
saw, per currency. Toss states both on every order; at KIS the order snapshots state neither, and
that absence is reported as an absence rather than as a charge of zero.

It exists because a replay reports a modelled commission and a live run reported **nothing at all**,
so there was no direction in which the two could be compared.

**Read it as a subtotal of unknown coverage, not as a total**, and the field's own documentation says
so first. The loop polls *working* orders: an order that fills and leaves that listing between two
polls is never seen carrying its final commission, and one placed and filled between two polls is
never seen at all. Neither is detectable from a listing, so:

- `working_list_disappearances_` counts rows that left the listing — on a fill, and equally on a
  cancellation. It is a diagnostic, and it **can read zero over a charge that was missed**.
- `conflicting_restatements_` counts orders that restated a different amount at the same filled
  quantity. Nothing on a snapshot says which reading is later, so the first is kept and the
  disagreement is reported rather than settled by arrival order.
- The figures are differenced per `run`, so a second run on the same source reports its own
  observations rather than the first run's as well.

A total with known coverage needs a deliberate order-history poll, which this loop does not make.

## The portfolio exposure ceiling, and what it means by "portfolio"

`RiskLimits::max_gross_exposure_` caps the exposure the account may reach: the exposure if this order
and every outstanding one filled, valued at the highest price that could apply, so a ten-million
ceiling stops a strategy reaching twenty million two million at a time.

```cpp
strategy::RiskLimits limits;
limits.max_gross_exposure_ = Decimal64::parse("10000000");
```

Three things to know before turning it on.

**It is a ceiling per currency.** The same number is applied independently to each currency, in the
currency the order is priced in, as `max_order_notional_` reads it: the library does not add
currencies without a rate you can see. So an account holding ten million of exposure in won and
ten million in dollars passes a fifteen-million ceiling. If you need a converted account-wide cap,
this is not it; the library has no exchange rates yet.

**It measures what would happen if everything outstanding filled**, not what the last poll reported —
the same standard `max_position_quantity_` uses. Working orders count, so two orders in one pass
cannot each fit and together breach it, and the reservation carries across a bar so a second bar
before the next poll cannot either. An instrument is valued at the most expensive price that could
apply to it, so a limit buy above the current quote is not under-counted.

**It governs what an order adds, so it never blocks the way out.** An order that does not raise
reachable exposure is permitted however far over the ceiling the account already sits — a sell
against a long position up to flat, or a buy covering a short up to flat. The corollary is a real
loosening: such an order is allowed even when it is larger than the ceiling itself.

It is *not* true that any order opposing a position is exempt. Selling 300 against a long of 100
reaches a short of 200, which is more reachable exposure than the 100 it started from, and the same
rule refuses it. The test is what the order does to the projection, not which way it points. If you
wanted a cap on a single order, that is `max_order_notional_`.

**An account it cannot value refuses everything.** Every instrument the account holds or has working
needs registered reference data, and a mark. One that has neither is not quietly left out of the sum —
it would under-count, which is the direction a risk limit must not err in — so the order is refused
with `GuardReason::VALUE_NOT_KNOWN` until you register it.

## The run budget

`RiskLimits::run_budget_` is the run's starting cash, as if a sub-account were opened when the run began: "this run may use $5,000".

```cpp
strategy::RiskLimits limits;
limits.run_budget_ = Money{Decimal64::parse("5000"), Currency{"USD"}};
limits.run_fees_ = strategy::RunFees{}; // the broker charges no commission
```

Buys spend the cash, sells return their proceeds, and the run never borrows.
With $5,000, a buy of 10 shares at a $500 limit leaves no cash, and the next buy is refused with `run_budget_exceeded` until a sell brings cash back.
A fall in price frees no room: the cash moves only with the run's own fills.
It is not a loss limit either: a run that sells at a loss has less to spend, and one that sells at a gain has more.

**Buys carry a limit price.**
A budgeted buy that is not a limit or stop-limit order with a positive price (a market order, a broker's own price such as best or closing, or a conditional limit, which becomes a market order at the close) is refused with `run_buy_needs_limit`, since there is no cap to reserve against.
A strategy that wants a market-like buy places a marketable limit.
Sells may be market orders.

**A buy spends the smaller of two bounds.**
The run's room is its cash less what its open buys reserve less this buy's estimated fee.
With `enforce_buying_power_` on, the broker's buying power is the other bound, and a buy is checked against the smaller; with it off, against the room alone.
A buy whose limit price times its quantity is more is refused, naming the smaller bound: `run_budget_exceeded` (the room and the value) when the run's is smaller, `insufficient_buying_power` (the reading and the value) when the broker's is smaller or equal; equal passes.
A buy fills at or below its limit, so what it books is never more than what it reserved, except by a charged fee above the estimate; that is booked as charged, and can take the cash below zero, which refuses every buy until a sell lifts it.
A budgeted market buy is refused either way, but another limit can refuse it first: with no quote and a notional or exposure ceiling, or `enforce_buying_power_`, it is `value_not_known`, and one past `max_order_notional_` is `order_notional_too_large`.

**Fees are required.**
A runner with a budget and no `run_fees_` refuses to construct.
`RunFees` states a commission rate with a minimum per order, an institution rate charged on top, and a sell tax rate.
The minimum and the rounding apply once to an order's traded value, however many fills make it up.
Each charge rounds up to a whole currency unit, so in dollars the commission and the institution fee together can reserve up to two dollars an order more than charges in cents.
State the broker's real schedule; per-share fees have no field yet.
In a replay, each fill books the replay's own commission, institution fee and tax.

**The run owns only what it bought.**
The run starts flat, and a sell is checked against the smaller of the run's own shares less its open sells and, with `enforce_sellable_quantity_` on, the broker's sellable quantity less resting sells.
A sell past the run's shares is refused with `run_holding_exceeded`, also while the account holds more from before the run; when the broker's room is smaller or equal, it is `quantity_not_sellable` with the broker's figures.
So a budgeted run is long-only, also with the sellable check off.
A strategy still sizes its targets from the account's holdings: on a symbol the account holds outside the run, a target plans sells of those shares, which are refused on every pass, and a buy toward a target the account already meets never comes.
Give a budgeted run symbols the account does not otherwise hold.

**One currency.**
Name it: `Currency` defaults to KRW, so a budget written without one is a won budget.
A buy priced in another currency is refused with `run_budget_exceeded` and no attempted figure.

**When the run's cash is not known, buys stop.**
In a replay or a dry run, the run's open orders are the listing's rows: an open buy whose instrument has no reference data, whose price is missing or not positive, or whose remainder is negative cannot be reserved, and every budgeted buy of that pass is refused with `run_ledger_unsettled`; an open sell whose remainder is negative refuses the budgeted sells of its instrument the same way.
A live run reserves its own orders from its journal instead, whole until booked, and the account's other listed rows do not unset its cash.
So is every budgeted buy after an order of the run whose outcome is unknown (`SendOutcome::INDETERMINATE`), from the rest of that pass on: in a dry run until the indeterminacy ledger no longer withholds its instrument (`Runner::ledger`); in a live run until a sweep names the order, which its journal keeps across a restart.

**Replays and dry runs.**
A replay (`backtest::Backtester`) books every execution, and `Backtester::run_cash` and `Backtester::run_holding` read the result.
A dry run (`DryRunner`) keeps what the buys it would send commit for the rest of the run, whatever a later working-order listing shows, since no listing carries them; it never fills, so its cash never moves and the commitment never ends.
`Runner::run_cash` and `Runner::run_holding` read any runner's.

**A live run keeps its ledger in the order journal.**
A runner that sends to a broker takes a budget only when it is serialized and journaled (`live::bind_journaled`, or a `JournalingExecutor` over a broker that lists working orders); any other throws `std::invalid_argument` at construction.
Its run opens in `runner::recover_runner`, never before, as `Runner::set_run_opening` says; `RecoveryReport::run_` and `Runner::run_recovery` say how.

```cpp
runner::RunOpening opening;
opening.resume_ = true; // leave it out (the default) for a new run
live_runner.set_run_opening(opening); // before recovery
const auto recovery = runner::recover_runner(live_runner, journal);
// recovery.run_: opened, resumed, or closing_ (the old run's orders are still owed)
```

- **A new run is the default**, with `run_budget_` and no shares, labelled by the library (`run-...`); a journal with no run, the first start or a lost journal, opens one at once.
  If the journal holds an earlier run, the old run closes first: each of its orders a listing shows is cancelled (or waited for, with `RunOpening::wait_for_open_orders_`), each is accounted for and booked to the old run as usual (one you release waits for `Runner::book_run_fill`), and only then is the new run's opening written.
  The cancellation goes out once per process, by the broker row's own reference, and not while a hold refuses withdrawals; one the broker refuses is not resent.
  Until then the new run spends nothing (`RecoveryReport::run_->closing_`); the old run's remaining shares are the account's, and orders you placed by hand do not hold it back.
- **Resume only when stated** (`RunOpening::resume_`): recovery resumes the journal's latest run at its own cash and shares, whatever `run_budget_` now says; on an intact journal with no run nothing opens (`RecoveryReport::run_->refusal_` is `RunRefusal::NO_RUN`): the run's buys and sells are refused, and withdrawals go as without a budget.
- **Deposits and withdrawals, once each.** `RunOpening::transfers_` are applied to a resumed run in order, each recorded once under its id; one the run already holds is skipped, and one reused with another amount halts.
  The whole list is checked before anything is written: a withdrawal more than the cash less the open buys' reservations, or while the cash is below zero or the run is unsettled, halts and writes nothing.
- **A fill is booked from the order's own history row**, once per order: the amount (`filled_amount_`, else the average price times the quantity) and the commission and tax the row states, each missing one estimated from `run_fees_` on the order's amount.
  Until a row books it, the order is still owed and counted as unexplained; the booking rides on its `confirmed` line, and a fee above the estimate is booked as charged and noted there.
- **What only an operator can settle.** An order held for an operator, or released by one (`release_obligations`), refuses every buy of the run and sells of its instrument (`Runner::run_unsettled`); so does a placement whose request never reached the broker, which a serialized runner keeps owed until you release it.
  After reading the broker's history, `Runner::book_run_fill` books a released one (zero for one that never filled), written to the journal first.
- **A failed journal write stops the run's writes.** The line may be on disk whole, in part or not at all, so the runner writes nothing more, sends no cancellation and refuses the run's orders until a new process recovers what persisted (`Runner::run_writes_closed`); `resume_after_local_failure` does not lift it.
- **A damaged journal stops the run.** A line recovery cannot read, a torn last line, or a line recovered from damage opens no run (`RunRefusal::DAMAGED`; records that do not add up are `LEDGER`), on every start, and nothing is written to it; reconcile the file, or start on a new one.
- **Many processes, one run.** Every process on the account that states `resume_`, with the same budget and fees, resumes the same run, one at a time (the journal's lock); one started without it closes that run and opens a new one; a runner without a budget that accounts for a run's order leaves it unbooked.

**Beside the broker's buying power.**
The budget does not turn on `enforce_buying_power_`; the fee estimate lowers only the run's room, and the broker's reading keeps its meaning.

| Broker | `enforce_buying_power_` | No budget | With a budget |
| --- | --- | --- | --- |
| reports buying power (KIS, Kiwoom, Toss) | off | as before | the room limits buys; the broker still refuses a buy past its own buying power |
| reports buying power | on | as before | the smaller of the reading and the room limits buys |
| reports none (Alpaca) | off | the loop holds every placement, sells included, as `buying_power_unread`, with a note naming the budget | the room alone limits buys |
| reports none | on | the same hold | the loop holds, with a note: the check can never be met, so turn it off |

The loop decides the last two rows at compile time from the source's `reports_buying_power`, which `SessionSource` takes from `BrokerCaps::has_buying_power`.
The hold stands from before the startup order-list read, and through a stop: a flatten still withdraws, but its closing orders are refused, the report counts them in `closing_refused_` and `closing_complete()` is false.
A live loop over Alpaca therefore needs a journaled runner with a budget; a budgeted dry run over it places too.
A program that calls `Runner::feed` itself, without `PollingLoop`, gets the guard's check only: over a broker that reports no buying power, check `BrokerCaps<Client>::has_buying_power` before running it without a budget.

**How it differs from the exposure ceiling.**
`max_gross_exposure_` is account-wide, counts both sides at market value, and applies the same number to each currency; the budget is one run's cash in one currency.
Both apply when both are set, as does `max_order_notional_`, which caps one order.

## What this does not do yet

- **Remember an unconfirmed order across a restart, for a runner that overlaps orders.** A serialized
  runner restores every order its journal leaves unaccounted for (`runner::recover_runner`). After
  `Runner::allow_overlapping_orders`, or with no journal, the rule above lives in memory: a process
  started inside the lag of its predecessor's last order does not know it, feeds the newest bar again,
  and a target can send the order twice.
- **Release an order nobody can find.** A serialized runner's order whose request never reached the
  broker is owed until you release it (above); no rule ends it at the close of its session.
- **Identify a KIS protective stop's history row from a listing with no time.** A target waiting for its stop to end
  is released by the stop's own history row, found within an hour of the time its listing showed. KIS's
  real-account listing shows no time, so there the row is found by order number and instrument alone,
  and if KIS reuses a number across days, the previous day's cancelled order can release the target
  before today's stop is in the history. The second sell is then one the broker should refuse for want
  of shares.
- **Run several budgets on one account.** One account journal keeps one run ("The run budget", above).
- **Act on what a stream says.** An order stream only makes the loop read sooner ("Reading soon after an order notice", above); fills, holdings and orders still come from the REST reads.
- **Run more than one loop.** One loop, one thread.
- **Tell you whether the sellable figure already excludes your resting orders.** No broker this
  library binds is known to document it, so the guard subtracts them — safe, and possibly twice. Turn on
  `probe_sellable_convention()` and a run that observes one says so in `report.notes_`.

Surviving a restart is not on this list, except for the lag above. Bind a
`runner::FileJournal` and the ledger becomes durable: every instruction is recorded before it is sent, a
restarted runner recovers what its predecessor left owed, and the listings this source already reads
resolve it. See the
[recovering after a crash](recovering-after-a-crash.md) vignette — including why `not_placed` and
`undecided` are the pair to get right, and why an `ambiguous` verdict is a stop rather than a retry.

## Trying it without a broker

`examples/example-live-loop.cpp` runs the real loop against a source that invents its data — no
credentials, no network, and it finishes instantly because it uses `ManualClock`. It is also the
shortest worked example of writing a source for a broker this library does not support: implement
`poll` and `read_order_list`, and the cadence, the stop intents, the gates and the failure policy all
come along unchanged.

**That is enough only because the example's runner sends nothing** (`runner::DryRunner`). A source that
feeds a runner which sends to a broker owes more, and `live::SessionSource` is the reference for each
of these:

- **A working-order listing, published (`provides_working_orders`) and polled, that replaces
  `working_` wholesale** and stamps `working_as_of_`. An order the runner sent counts as working until
  that listing arrives. A source that merges the listing in leaves an expired or refused order working
  for ever, and the loop cannot see it: the row silently stands in for the target. A source that
  publishes or polls no listing is held instead.
- **A holdings poll that keeps `working_`**, replacing only the positions, their `sellable_basis_` and
  `as_of_`. Rebuilt from the holdings answer alone, the portfolio drops the order just sent, and the
  next bar sends it again. Leave `as_of_` unstamped and the run holds as never read; leave
  `sellable_basis_` undeclared and every checked sell refuses.
- **Answer a listing poll `UPDATED` or `UNCHANGED` only when the broker answered.** The loop dates the
  listing by that outcome, so a made-up answer keeps the gate open on a stale listing.
- **Bars: each closed bar once, none still forming, history through `Runner::feed_warmup`.** Only
  each instrument's newest bar, by the rule in "The history a cold start reads", goes through `feed`.
  A bar fed twice sends an `OrderIntent` twice; a broker's daily query includes the session still
  trading.
- **A calendar written during `PollKind::CALENDAR` only**, and no bar fed from that poll ("The market
  phase, and what the loop needs to know it", above).
- **`reports_buying_power` declared**, from the broker's `BrokerCaps::has_buying_power`: a source that does
  not declare it is held without `RiskLimits::run_budget_` ("The run budget", above). The example's source
  declares `true`, since it stands for no broker.
- **For a journaling binding, listings handed to the journal's reconciliation**
  (`SessionSource::set_journal`).
