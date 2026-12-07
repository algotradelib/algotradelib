# Reading a backtest honestly {#reading-a-backtest}

A backtester is the easiest place in a library to produce confident, wrong numbers. This page is about
what this one assumes, what it refuses to claim, and which of its figures you should distrust first.

See @ref writing-a-strategy for the strategy side and @ref binding-a-broker for running one live.

## What it is

```cpp
#include <algotradelib/backtest>

backtest::ReplayConfig config;
config.cash_ = atl::Decimal64::parse("100000000");
config.instruments_ = {reference}; // reference data, with its PriceRule

backtest::Backtester<MyStrategy> engine(
  MyStrategy{},
  std::move(config),
  backtest::NextBarFillModel(
    backtest::CommissionModel::of(atl::Decimal64::parse("0.00015")),
    backtest::SlippageModel::of_ticks(1)
  )
);

for (const auto& bar : series.bars_) {
  engine.feed(strategy::make_bar_event(series.instrument_, series.interval_, series.stamp_, bar));
}
engine.finish();

const auto report = backtest::summarize(engine.result(), engine.fills(), periods_per_year);
```

The **third** configuration of `Runner`, after `DryRunner` and the session-backed one. A strategy's
source is identical in all three; if it were not, the surface would be wrong.

## The one guarantee worth relying on

**A fill never comes from the bar that produced the order.** `NextBarFillModel::decide` takes the next
bar and nothing else — it has no way to see the signal's own bar, so an engine wanting to cheat would
have to pass the wrong one deliberately.

That is why `Runner`'s executor accepts an order without filling it. The ordering inside `feed` is the
whole correctness argument:

1. fill what the previous bar asked for, against this bar — **before** the strategy sees it
2. apply the fills and tell the strategy
3. mark positions and record equity
4. advance the clock, fire a phase change
5. show the strategy the bar, which may queue orders for the *next* one

Reversing 1 and 5 is exactly the lookahead defect. Doing 3 before 2 would value a portfolio not yet
updated by its own fills.

An order submitted on the **last** bar never fills, and is counted in `caveats_.unfilled_`. There is no
next bar, and inventing one would be inventing data.

## What the fill model assumes

| | Behaviour | Why |
| --- | --- | --- |
| Market order | fills at the next bar's open, or at your market-price rule's price (below) | the only price the next bar states before trading |
| Buy limit | fills if the bar's low reached it | a bar that never touched the price is one the order sat through |
| Sell limit | fills if the bar's high reached it | the same, mirrored |
| Limit price | **the limit itself under `AT_LIMIT`** — or, when the limit was marketable through the whole bar, the bar's worst price instead (a buy its high, a sell its low), which is better than the limit but never better than anything the bar traded | see below; a price the bar never showed is not a fill |
| Slippage on a limit | never carries the fill through its limit or out of its bar | a limit order that could only have traded worse did not trade worse; `caveats_.limit_fills_bounded_` counts both |
| Missed limit | stays queued **for the rest of its session**, then expires unfilled — on daily bars, after the one bar it can trade against | discarding it at once would turn every limit into fill-or-kill; keeping it past the close would make it good-till-cancelled, which a DAY order is not |

**The limit-price choice is the one to understand.** A bar opening at 69,000 through a buy limit of
70,000 would often fill better in reality. Claiming that improvement assumes the order was in the book
before the auction *and* that volume existed at that level — neither of which a bar can tell you.
Refusing it understates a result; claiming it overstates one, and a backtester that flatters is worse
than one that disappoints.

**A market order's price can be your own rule.**
`NextBarFillModel::with_market_price` takes a name and a function of the order, the price it was decided on (`decision_price_`: the close of the bar, or the quote, the strategy decided on), when it was decided, the bar it fills against and the price grid, and returns a price, or nothing (a DAY order then rests for its session); a price that is not positive halts the replay:

```cpp
// The textbook convention: trade at the close the strategy decided on.
const auto fills = backtest::NextBarFillModel{}.with_market_price("decision-close", [](const backtest::MarketPriceInput& in) {
  return in.decision_price_ ? in.decision_price_ : in.next_.bar_.open_;
});
```

The decision price is the last price the strategy had for the instrument, which after a halt is days old; `decision_price_at_` says when it was observed, so a rule can refuse a stale one:

```cpp
// The decision close only when it is the decision bar's own; otherwise the next open.
[](const backtest::MarketPriceInput& in) {
  const bool fresh = in.decision_price_at_ && in.decided_at_ && !(*in.decision_price_at_ < *in.decided_at_);
  return fresh ? in.decision_price_ : in.next_.bar_.open_;
}
```

Slippage, commission and tax apply as to an open, limits and stops are untouched, and the fill is still stamped at the fill bar's end.
Nothing checks the price against the bar (a close often lies outside the next bar's range after a gap), so a rule is as optimistic as you make it: the decision close above is a price a live order cannot have.
`report.caveats_.market_price_rule_` names the rule and `market_fills_by_rule_` counts its fills.
The mock market (`mock::MarketSettings::fills_`) applies the same rule, so a paper run and a backtest agree; a real broker's fills are the broker's.

**A DAY order lives one session**, as it does at a broker. Its session is that of the first bar it can
trade against: a decision at a daily bar's close trades in the next session, and so does a decision part
way through a daily bar — a quote at 10:00 — because that bar's range includes the hours before it. That
is a one-session shift, the same one a market order decided there takes to the next open, and the order
is listed as working until that shifted session ends: a quote handler that places only when nothing is
working therefore restates every other session on daily bars, where live it would restate every
session — replay such a strategy on minute bars. The order
expires when a bar ends its session: any bar of a day or longer, or a minute bar ending at or after the
`SessionWindow`'s close; a minute replay missing its last bar expires it before the next session's
first bar can fill it. `report.caveats_.expired_day_orders_` counts them. So a limit strategy on daily
bars fills less often than if a missed order stayed queued, and a protective stop has to be restated each
session, as it does live. Three limits:

- a weekly, monthly or yearly bar grants an order its whole range, every session in it, which is
  optimistic; trust limit fills on those intervals least;
- one `SessionWindow` serves a whole replay, so a US minute replay under the KRX default expires orders
  at the KRX close, part way through the US session — give the replay the market's window; it is also
  fixed at 15:30, so on a day KRX closes late a minute replay expires orders at 15:30 and an order
  placed after it lives one bar;
- an instrument with no bar for some sessions (a suspension, missing data) grants its order the first
  bar it has, however late; and a minute series with no bar at the close leaves the order in `working_`
  for the last bar's `on_bar` and for any quote before the next session's first bar, where live it is
  already gone.

So `AT_LIMIT`, the default, never credits the better **open**. It is still not "never better than the
limit": a limit marketable through the whole bar is credited the bar's worst price — a buy limited at
72,000 on a bar whose high is 71,000 fills at 71,000 — because the limit itself is a price nobody traded.
`report.caveats_.limit_fills_bounded_` counts every fill the bar moved.

`LimitFillPrice::AT_OPEN_IF_BETTER` is the optimistic variant: it credits the open when the bar opened
through the limit, opt-in because the assumption is yours to make. Whichever you use,
`report.caveats_.limit_fill_` says which.

**A stop-limit order is dormant until a bar reaches its trigger**, then the limit it becomes:

| | Behaviour | Why |
| --- | --- | --- |
| Release | a sell stop when the bar's low reaches the trigger; a buy stop when its high does | the universal convention; **neither broker documents it**, and `caveats_.stop_releases_` counts how often it was used |
| Opened through the trigger | priced as a limit against the whole bar, under your `LimitFillPrice`, and dated from the open when the open was marketable | the whole bar followed the release |
| Any stop fill | credited a price **inside the bar** and never through the limit — a sell no lower than the higher of the low and its limit, a buy no higher than the lower of the high and its limit | an `AT_LIMIT` credit, or slippage, could otherwise name a price the bar never showed |
| Released inside the bar, limit marketable at the trigger | fills on that bar at **the worst price the bar traded that the limit allows** — a sell the higher of its limit and the low, a buy the lower of its limit and the high | the price at release was the trigger; crediting the limit itself could name a price the bar never reached |
| Released inside the bar, limit not marketable there | fills at the limit on that bar only if the **close** is at or through it, else rests for the rest of its session — on daily bars it expires with that bar | the close is the one price known to come after the release |
| A bar with no open | a release is always "inside the bar" | a close cannot stand in for an open the bar did not state |
| Slippage | never carries a stop fill out of its bar or through its limit — the same bound as a plain limit | a limit order that could only have traded worse did not trade |

`caveats_.stop_fills_intrabar_` counts the fills that relied on a release inside the bar. Each assumes
the price moved continuously through the trigger; a jump past both trigger and limit would have left
the stop released and unfilled. A working stop is shown to the strategy as a stop with its trigger,
released or not, because neither broker's listing says which.

## Quotes, and the one place a quote-driven replay differs from a quote-driven live run

`Backtester::feed` takes a `strategy::QuoteEvent` as well as a `BarEvent`, so `on_quote` fires in a
replay. It did not before: `QuoteEvent` appeared nowhere in `backtest/`, while `PollKind::QUOTES` is
a supported live cadence — so a strategy that acts between bars ran live having been evaluated
against nothing. Interleave quotes and bars in timestamp order yourself, exactly as you already
interleave bars across instruments.

Sketched — `bar` and `quote` stand for events you build from your own data:

```
// yesterday's close -> on_bar
engine.feed(bar);
// today 10:30 -> on_quote; an order placed here cannot fill against today's bar, whose open was 09:00
engine.feed(quote);
// today's close -> on_bar
engine.feed(bar);
// tomorrow's close -> a market order from the quote fills here, at tomorrow's open.
// A limit may miss, and expires with tomorrow's session.
engine.feed(bar);
engine.finish();
```

**A quote does the same thing in both modes, because both go through the same function.**
`Runner::feed(const QuoteEvent&)` sets the price a market order is valued at, advances the decision
clock to the quote's own instant, and calls the handler; live, the quote poll calls exactly that. What
a replay arranges around it is an approximation of the rest of a live iteration, and the last three
rows below say which way each one errs:

| | Live | Replay |
| --- | --- | --- |
| Updates the price a market order is valued at | yes | yes, the same call |
| Advances the clock a decision is stamped with | yes | yes, the same call |
| Re-derives the market phase at that instant | yes, before every due poll | yes |
| Announces an order placed from the handler | when the working-order poll is due | yes, always |
| Marks the book, records an equity point, fills anything | no ledger exists live | **no** |

The phase row matters more than it looks: `RiskLimits::permitted_phases_` defaults to `{OPEN}`, so a
replay that derived the phase only from bars would have shown a mid-session quote the *previous
close's* phase and refused an order a live run would have sent. A change is announced **before**
`on_quote` here and after all polls live, which is the ordering `feed(BarEvent)` has always used; an
order placed from `on_phase` is therefore visible to `on_quote` in a replay and would not yet exist
live. And the announcement of an order is unconditional here and conditional live, on the
working-order poll being due at all.

**So an order placed from `on_quote`, if it fills at all, fills against a later *bar*, at that bar's
price** — and, where
this engine can establish when a bar's period began, specifically against one that began **at or
after** the decision. For a quote part-way through a session that is not that session's bar but the
next one. A period that began earlier *contains* the decision, and its open is a price from before
the strategy decided anything. Today's daily bar opened at 09:00, and
crediting a 09:00 price to a 10:30 decision would be lookahead with the sign flipped. Live, the same
order reaches the broker immediately and can trade at once. `ReportCaveats::quotes_` is non-zero on
any run that fed a quote, and that is what it is telling you. A fill model that executes against a
quote is a different design with its own argument, and this is not it.

**A calendar period boundary the engine cannot establish makes the check impossible, and the report
says so rather than guessing.** It happens on either side of the comparison. A close-stamped weekly,
monthly or yearly bar does not state when its period *began* — and nothing in `feed`'s contract lets
the engine derive it, as three attempts to infer it from a previous bar each proved. An open-stamped
bar of any calendar interval does not state when its period *ended* either: that is
`bar_period_end`'s nominal 24 hours, 7, 31 or 366 days, which is what **every shipped adapter
produces for every non-minute bar**. So an adapter-fetched monthly or yearly replay carries this on
most of its fills — though not all: the nominal end is an upper *bound*, so wherever the next
period's start reaches it the check still passes, which every Monday-to-Monday week does.

Where it does not run: the fill is allowed on the older rule that an order never fills
against the bar that produced it, and `ReportCaveats::unchecked_fill_causality_` counts every such
decision. Non-zero means those fill prices are not guaranteed to come from after the decision, and
**any dated order can be one of them** — a quote is the obvious way in, and a bars-only replay
reaches it too.

**You can discharge it yourself**: with bars only (no quotes, books or records), one interval per
instrument, and series whose periods do not overlap, the fills were causal whatever this figure says. The engine simply could not
prove it from the events it was handed.

## Records of external data

`Backtester::feed` also takes a `strategy::DataEvent`, a record for a strategy declaring `on_data`; its type is
the strategy's own, and the engine reads only `known_at_`, when it became known.
Feed records in time order with the bars and a record before the bars of its instant: a bar's handler then
sees what was known by the bar's end, and with `on_bars` a record at a buffered period's own instant is in that
period's slice.
Feed a record before a quote of the same instant too: a quote delivers a buffered period first, so a record fed
after it would miss that period's slice.
A bar that ended before a record already fed is refused, since it would be decided on with that record in
view, and so is a record earlier than a record or a bar already fed.
An order placed from `on_data` follows the quote's rule above: dated at `known_at_`, it fills against a later
bar, one that began at or after the record wherever a bar's start can be established, and is counted in
`unchecked_fill_causality_` where it cannot.
A record prices nothing, marks nothing and fills nothing; `ReplayResult::records_` counts them.
`known_at_` is your statement of when the record was available: a date with no time of publication is an
assumption, which the replay cannot check.

## Books

`Backtester::feed` also takes a `strategy::DepthEvent`: a recorded book and the instrument subscribed, whose country and symbol must be the book's (the venue may differ, since a streamed book carries the venue that served it).
The book replaces the last one `ctx.depth` returns; a strategy declaring `on_depth` is then called at the book's `received_at_`, and one without it only has the book stored.
A book is refused when it is earlier than a bar period end, a quote, a record or a book already fed; one before `ReplayConfig::trade_from_` is a seed (below), and refused under a `BookFillModel`.
Once a book is accepted, a bar ending at or before it and a record known at or before it are refused, and so is a quote earlier than it.
So a bar or a record at a book's instant must come before the book, and a quote at its instant may come on either side; every refusal happens before anything changes.
Records, then bars, then books and quotes at one instant is the order to feed in; of it, the engine enforces only the ties books add.
With `on_bars`, a buffered period ending at or before the book is delivered first, so its slice does not see the book.
A book prices nothing, marks nothing and fills nothing.
An order placed from `on_depth` follows the quote's rule above: dated at `received_at_`, it fills against a later bar, the earliest eligible one being the first that began at or after the book wherever a bar's start can be established; where it cannot, the engine counts an unchecked decision in `unchecked_fill_causality_` and lets the fill model consider the bar.
A limit may still rest; live, the same order reaches the broker at once.
`ReplayResult::books_` and `ReportCaveats::books_` count the books fed.
Once a book has been fed, each traded intraday bar takes `top_of_book_` from the instrument's last book, by the live rules (see the strategy guide), with the book's `received_at_` as its publication; history and daily bars take none, and a top the caller set is replaced.
A replay has only `received_at_`, so a book received in a bar's last instants can be on a bar the live run left empty.
A book before `ReplayConfig::trade_from_` is a seed, not refused: it serves only as the top of that instrument's traded bars until a book for it is fed, and never reaches `on_start`, `on_depth`, `ctx.depth` or `books_`; a replay under `BookFillModel` refuses it.
So a replay cut over at the first traded bar's end can give that bar its top; a seed after history ended (`finish_history`, or a traded event) is refused.
A strategy declaring `reads_top_of_book` is refused at its first traded bar if no book was fed or seeded, unless `ReplayConfig::undefined_book_` is set; later books still attach.
Replays know no losses: an empty book gives no top, and like any book replaces `ctx.depth`, counts in `books_` and reaches `on_depth`.

## Fills against recorded books

With a third template argument, `Backtester<Strategy, Caps, BookFillModel>`, the replay fills against recorded books and trades instead of bars.
Bars still price the instrument and mark the ledger, but fill nothing; `NextBarFillModel` and every bar replay are unchanged.

```cpp
const backtest::BookFillModel fills(backtest::NextBarFillModel(commission), std::chrono::milliseconds(20), Venue::KRX);
backtest::Backtester<MyStrategy, strategy::NoCaps, backtest::BookFillModel> replay(MyStrategy{}, config, fills);
replay.feed(backtest::RecordedBook{event, true});
replay.feed(trade); // a backtest::RecordedTrade
replay.finish();
const auto report = backtest::summarize(replay.result(), replay.fills());
```

The latency has no default: an order arrives that long after its decision, and its first matchable book is the first one for its key received strictly after that, never the book it was decided on.
The cost model charges commission, institution fee and sale tax per execution; slippage and a market-price rule are refused, since the book sets the price.

The input is one tape per key, qualified by whoever imports it.
`RecordedBook` and `RecordedTrade` carry the importer's `continuous_`: only a book or trade marked continuous fills anything, and the replay applies no exchange windows: the importer qualifies continuity.
At every break the importer knows of (a disconnect, a detected drop, an auction window's opening) it writes a book with no levels, or one not marked continuous; that is a gap, and nothing fills on the key until a fresh matchable book.
A book is matchable when it is marked continuous, has a level, is not indicative, and the phase at it is `OPEN`.
Take trades from one lane of one tape: a merged lane can repeat a venue's trades (Kiwoom's merged lane repeats NXT's), so a tape built from two lanes counts trades twice.
A malformed book or continuous trade is refused where it is fed, before anything changes: every price above zero, asks rising and bids falling from the best, the best bid below the best ask unless the book is indicative.
Every recorded size, continuous trade quantity and order quantity must be positive, below 10^10 and have at most eight fractional digits in its stored scale (`book_quantity_scale`); then every sum and difference the model takes of them fits `Decimal64` exactly, and a finer quantity is refused where it enters (an order at placement) rather than halting the replay later.
Every traded event must come at or after the latest one fed, with the tie rules of the section above; a trade adds the same ties as a book.

What happens to an order:

- **Session.** Each date's trading status is the first `trading_day` given with an event on it, else the calendar (`ReplayConfig::calendar_`); once the calendar's answer decides an order, it is kept, and a later event contradicting a kept answer is refused.
  An order belongs to the first date from its arrival answered as trading; a date nobody answered withdraws it, and an order whose session ended without a book is withdrawn at the next event.
- **Takers.** A market order, or a limit at or through the opposite best, walks the levels shown at each level's price, up to its limit, one execution per level; fill-or-kill fills nothing unless the whole quantity is there.
  Two takers share each level's size until a new book, which is taken as the truth.
- **Resting limits.** A `DAY` limit that is not marketable joins one queue per price, behind the size the book shows there (none inside the spread, unknown beyond the deepest level); a new book only caps that size.
  A trade is spent once: a seller-initiated trade fills only buys, a buyer-initiated one only sells, first those strictly through its price, then the size ahead, then ours, at their limits; a trade with no side fills nothing.
- **Commit.** Every batch of executions is costed and booked on copies of the ledgers first; a refusal halts the replay with nothing booked and no notification, and `on_fill` runs only after the batch is in.
- **Route.** The model's route is given to every order naming no venue; an order naming another venue, and any stop-limit, is refused at placement. A venue route refuses another venue's book or a merged one; an unrouted run may use a merged book, and a smart route any named tape, both counted in `approximate_tape_fills_`.
- **Curve.** A pending period's point is recorded before a book or trade fills; a run with no point yet gets an opening point at the first fill, and a fill after the last point gives a terminal point, with no return, so closing equity includes it.

The report counts `taker_fills_`, `queue_fills_`, `through_fills_`, `partial_fills_`, `unmatchable_books_`, `orders_without_book_` and `approximate_tape_fills_`, and states `book_latency_` and `book_route_`.
What it cannot see: cancels are instant, which is optimistic for a strategy that cancels often; a new book resets what the replay took even where it still shows that size; a feed with no aggressor sides gives no resting fills; and an interval the importer marks continuous is replayed as continuous.

## What it does not model at all

`ReportCaveats::volume_ignored` is always true, and present so you are told rather than left to assume:

- **Volume.** No fill is partial or capped. A bar's volume says how much changed hands in total, not how
  much was available to *your* order at *your* price. A participation rate would be a number with no
  data behind it.
- **Queue position.** The largest hidden cost in real execution, and invisible to bar data.
- **Market impact.** Your order is assumed not to move the price.
- **Borrow availability.** With the default limits a replay refuses a sale of shares it does not
  hold (`quantity_not_sellable`), as a cash account would. Set
  `config.limits_.enforce_sellable_quantity_ = false` to simulate shorts: a short is then assumed
  possible, with no borrow fee, recall, collateral or margin call, and its proceeds count as cash.
- **Settlement.** A sale's proceeds are credited on the fill and the whole holding is reported as
  sellable, so a replay trades in a T+0 world. `ReportCaveats::sellable_is_whole_holding` and
  `buying_power_is_ledger_cash` are both always true and present for the same reason as
  `volume_ignored`.

If a strategy's edge is small relative to these, the backtest cannot tell you whether the edge is real.

## A replay's clock visits bar ends only

A replay advances its clock to each bar's period end and derives the market phase there. For daily
bars stamped at local midnight — every shipped adapter's convention — that is the next midnight, which
is outside the session, so with the default `permitted_phases_ = {OPEN}` a daily replay refuses every
opening order (`phase_not_permitted`) and trades nothing. Every replay example sets
`permitted_phases_ = std::nullopt` for this reason: the order is decided at the bar's end and filled
at the next bar's open, which is what a daily strategy means. **Keep that setting in the replay only.**
Live, the default limits already carry a daily target to the next session's open (see "Running a
strategy live"), and `std::nullopt` there sends every decision at midnight.

For the same reason `on_phase` fires on a daily replay only when the phase at one bar end differs from
the last — in practice once — not once a session as it does live. A strategy that acts in `on_phase`
(a rebalance at the open, a flatten at the close) needs intraday bars to be replayed faithfully.

## What a replay says an account can do

The live path can ask the broker what may be spent and what may be sold. A replay has no broker, so
it answers from its own ledger — and **the two answers are different quantities wearing the same
field**:

- `buying_power_` is the ledger's cash, which the ledger credits on the fill. A live account's
  buying power is priced on the broker's terms, including or excluding amounts this ledger does not
  model. Which way a particular account differs is not something a replay can know, so the report
  states the model rather than a direction.
- `sellable_quantity_` is the whole holding. Live, it is routinely smaller — settlement, pledging,
  locking — so a sale a live account would have refused is not refused here.

**With `enforce_buying_power_` off, its default, a replay borrows without limit.** It is off by
default because live the broker is what decides whether a buy is funded; in a replay nothing does, so
a buy the ledger's cash cannot pay for is filled and the cash goes below zero. A fixed-quantity
strategy whose price rose is then leveraged without having asked to be, and its return, Sharpe and
drawdown are a leveraged strategy's. `ReportCaveats::overdrawn_bars_` counts the bars that closed with
cash below zero, `first_overdrawn_` says when it started and `lowest_cash_` how far it went; read them
before a ranking. They measure cash in the replay's currency only: a short's proceeds count as cash,
so leverage through shorts is not in them (see "Borrow availability" above).

`RiskLimits::run_budget_` is the other way to keep a replay from borrowing, as long as `ReplayConfig::cash_` covers the budget: the two are set separately, and a fee charged above the estimate can take the run's cash below zero.
The run starts with that cash, a buy must carry a limit price and is refused when its value is more than the cash left less its estimated fee (`RiskLimits::run_fees_`), a sell is refused past the shares the run bought, and `Backtester::run_cash` says what is left; each fill books the replay's own costs.
See "The run budget" in [running a strategy live](running-a-strategy-live.md).

Borrowing can lose more than the opening equity. A period whose preceding recorded equity is zero or
negative has no return (`EquityPoint::period_return_` is missing); returns resume once equity is
positive again. If any recorded equity point before the last is zero or negative, `summarize` reports
`sharpe_` and `sortino_` as `math::undefined()` for the whole run, and `annualized_sharpe_` too when a
period count is given. A non-positive last point alone does not invalidate the ratios. Reducing the curve's
returns yourself (`analytics::sharpe` over a slice) skips the missing ones and applies no such rule, so
check the equity each return is measured from.

Turning the check on
refuses such buys, but a market buy is checked at the reference price, without commission, and filled
at the next bar's open, so a gap up can still overdraw a little. Live, whether a buy the cash cannot
cover is refused depends on the account: a Korean account with 미수 (credit) enabled can buy past its
cash, and the broker's buying-power inquiry is what says how far.

The consequence worth keeping in mind: **a strategy sized against the sellable check passes more
easily in a replay than live**, because the whole holding is an upper bound on what a broker will
let you sell. For buying power there is no such direction — ledger cash may be above or below what a
broker would answer — so the difference is real but not one you can lean on either way. Either way,
with `enforce_sellable_quantity_` on (the default) or `enforce_buying_power_` enabled, a clean backtest is not
evidence the live account will accept the same orders; a settlement model in the replay would close
the sellable half, and the library does not have one yet.

## The equity curve is one currency's

`ReplayConfig::currency_` names the currency the report is in, and the equity curve is
`ledger.equity_in()` of it: by default one point per period end, after the period's last bar
(`EquityCurve::PER_PERIOD`; call `finish` for the last one), so a ratio over a replay of many instruments is per
period; `EquityCurve::PER_BAR` records one per bar fed, and `EquityCurve::NONE` none (`summarize` then reports no
ratios). Choose it with `ReplayConfig::equity_curve_`.

It counts only positions in the currency being asked about (adding a won-quoted holding into a
dollar curve at a rate of one would corrupt every derived metric), and the ledger records each
position's currency from the fill that opened it.

The engine books each fill in the instrument's own currency, from the reference data the replay already
needs (`ReplayConfig::currency_` is the currency of the *starting cash*, not of every fill).

**What that means for a multi-currency replay.** Each currency is tracked apart and correctly, and a
replay that opens with won and trades a dollar instrument runs its dollar cash negative from zero,
because funding it would need a conversion this library does not do. The report still curves one
currency, so read it as one currency's result rather than the account's.
`ReportCaveats::other_currency_executions_` counts the executions the curve leaves out; when it is
nonzero and equals `executions_`, nothing traded is in the curve, so the total return, Sharpe and
annualized Sharpe, Sortino and maximum drawdown are missing rather than a flat result (the opening and
closing equity stay the curve's): set `currency_` to the instruments' currency.

## Costs, which are the most common way a backtest lies

A strategy evaluated at zero cost can look excellent and lose money at any real one. So costs are models
you state, and `analytics` deliberately carries none of its own:

```cpp
backtest::CommissionModel::of(rate, per_execution_minimum);
backtest::CommissionModel::of(rate, per_execution_minimum, Decimal64::parse("0.01")); // charged in cents
backtest::SlippageModel::of_ticks(1); // one tick at the instrument's own grid
backtest::SlippageModel::of_basis_points(bps); // a fraction of the price
```

A commission is truncated to whole currency units unless you state its increment, the third argument: right for won,
wrong for dollars, where 2 bps on a $1,900 order would be charged nothing. The minimum is charged as stated.

Slippage always moves **against** the order — slippage that helped would not be slippage, and a model
cutting both ways would be right on average and flattering in exactly the cases a strategy trades most.
A tick means a tick *at that price level*, through the instrument's `PriceRule`, so it is 100 won at
70,000 and 50 at 30,000; an unknown grid contributes nothing rather than a guessed step. Several ticks
walk the grid one step at a time: three ticks up from 4,990 are 4,995, 5,000 and 5,010, and three down
from 5,010 are 5,000, 4,995 and 4,990, so from a price on the KRX grid the tick walk stays on it across a
band boundary (basis points, when combined with ticks, are added after the walk and can leave the grid).
The tick walk never steps a sell to zero or below; the report's `slippage_ticks_` is the count you
configured, and fewer apply where the grid has no further step.

**Charging nothing is itself a model**, and the report says so. A zero-cost run should be your informed
choice, not an oversight you cannot detect.

**Or cost each execution from a schedule.** `backtest::CommissionPolicy::scheduled(schedule, venue,
dating_market)` resolves a rate **per execution**, against that execution's own market, the date your
replay's session gives it, and the venue you assert — so a replay spanning a rate change charges each rate on its own dates instead of one
rate throughout, and a KRX fill and an NXT fill can differ. The schedule can be the one a broker
published (Toss does; KIS publishes none for domestic stock, and
`backtest::commission_model_from(schedule, country, date)` remains for the older one-date shape) or
one you state from your own fee page. A scheduled policy truncates each component to whole currency units, so a US
rate is charged in whole dollars. For cents, and only where the schedule's venue-neutral row is one inclusive rate
(no separate institution fee) that suits the whole replay, take it with `commission_model_from` and set the model's
`quantum_` to `0.01`: that helper reads only the venue-neutral row and only its `rate_`, so a venue-keyed rate, a
split institution fee or a rate change within the replay stays with the scheduled policy, in whole units.

Five things to know before you rely on it:

- **The venue is asserted, never observed.** A replay cannot know where a fill executed — a bar does
  not say, and the broker fields that would are undocumented. `ReportCaveats::asserted_venue_`
  records that you asserted it, and the figure is exactly as good as the assertion. There is one
  assertion per policy and one policy per `Backtester`, so instruments that executed on different
  venues want **separate replays** rather than separate policies.
- **The market comes from the instrument; the calendar comes from your session.** A replay has one
  `SessionWindow`, so it derives one local date — `dating_market` is you saying whose trading day
  that is. If any rate for **another** market carries a dated bound, a fill in that market is
  refused rather than charged against a day computed hours away: which rate applies depends on the
  day, and this replay cannot compute that market's day. A market whose rates are all open-ended is
  charged, because then no boundary can fall on the wrong side of anything.
- **A caller-stated schedule must name its tariff**, because a published fee table is channel by
  venue and the channel is a property of your account that no API states. A schedule without one is
  refused rather than defaulted to a plausible row.
- **A date no window covers halts the replay**, naming the date. It is not a free trade and not a
  fill that quietly did not happen: the refused trade would have changed everything the strategy did
  afterwards, so the run stops and `Report::halted_` says why.
- **A window that could not be read halts it too, and under a different code.** `no_rate_for_date`
  means the schedule covers no such date; `rate_bounds_unreadable` means the broker published a rate
  whose start or end arrived in a form this library cannot parse, so whether it applies on your date
  is unknown rather than known to be no. The remedies differ: the first wants a wider schedule or
  rates you state yourself, and the second wants the schedule refetched — the rate may well be the
  one in force. `CommissionSchedule::unreadable_bounds_` counts the rows it happened to, so you can
  see it before a replay stops on it.

`ReportCaveats::applied_rates_` then lists the rates that actually **charged** something, each with
its origin and how many executions it charged — not the rows the schedule happens to contain.

**`Report::commission_paid_` is optional, and there are three reasons it can be absent.** Two are
ordinary and one is not:

1. **The replay executed nothing.** No trade, no total — which is not a charge of zero.
2. **The replay spanned currencies.** `commission_by_currency_` is the answer, and a scalar could
   only have been a sum of unlike money.
3. **An exact-decimal step was refused** — a sum that does not fit, or a slippage multiplication
   that does not — which sets `ReportCaveats::cost_totals_incomplete_`. Then the per-currency
   vectors hold only what could be accumulated. It takes figures far beyond any real account to
   reach; it is reported because a money total that is quietly short is worse than one that says
   it is short.

`slippage_paid_` is optional for the same three reasons, and `slippage_by_currency_` is the answer
whenever a scalar cannot be — slippage is money, and a replay holding a won fill and a dollar fill
has no single number for it.

`institution_fees_paid_` is absent for those three reasons and a fourth: any rate that stated a
single figure without splitting the components, counted in `inclusive_commission_executions_`.

No tax rate of the library's own, deliberately: Korean securities transaction tax has changed
repeatedly, and a hard-coded number that moves would silently misprice every run after it changed.
**State the rate for the period you replay** — it is charged on sales only, which a commission rate
cannot express, and on KRX it is more than ten times a typical online commission, so a high-turnover
strategy replayed without it is flattered in proportion to its turnover:

```cpp
// The rate in force for the period you replay, stated by you, for the market whose sales pay it.
const auto fills = backtest::NextBarFillModel(commission, slippage)
                     .with_sell_tax(backtest::SellTax{Decimal64::parse("0.0020"), Country::KR});
```

It is floored to a multiple of `SellTax::quantum_` (whole currency units by default, `0.01` for cents), charged to the account with the commission (and, like it,
not in realized profit), and reported apart from it: `Execution::tax_`, `Report::tax_paid_` /
`tax_by_currency_`, and `ReportCaveats::sell_tax_`. Only sales in the stated market pay it. A replay
spanning a change in the rate is charged one rate throughout, and instruments exempt in that market —
Korean ETFs and ETNs pay no transaction tax — need a replay of their own without it.

## Annualizing, and the trap in it

`summarize`'s `periods_per_year` defaults to none, which leaves the annualized Sharpe ratio unobserved,
and `analytics::annualize_ratio` requires one: neither guesses your bar frequency. The number is **245**
for daily bars on KRX and **95,550** for minute bars over the same year.

`backtest::periods_per_year(interval, session, trading_days)` derives it. A calendar interval — weekly,
monthly — returns nothing rather than a plausible constant, because a week's divisor depends on the
market's week.

The trap, which `example-backtest-offline` demonstrates: the same strategy over the same path at two
granularities reports an identical per-bar Sharpe of 0.308, annualizing to **4.82** daily and **95.21**
at minute frequency. Both are arithmetically right. **Mislabel your bar frequency and the annualized
figure is wrong by the square root of the ratio.** And annualizing assumes returns are serially
uncorrelated, which a trending strategy violates by construction — so treat an annualized Sharpe as an
order of magnitude, not a measurement.

Absent a period count, `annualized_sharpe_` stays unobserved rather than being scaled by a guess.

## Absent figures mean something

The metrics keep `analytics`'s two kinds of absence, and the difference is diagnostic:

- `missing()` — not enough data. An empty replay leaves *every* figure unobserved rather than zero,
  because zero reads as a flat result rather than an absent one.
- `undefined()` — the data was there and the statistic does not exist. A Sortino ratio over a run that
  never lost has no downside to divide by; `math::is_undefined()` tells it from a warm-up.

A report that showed `0.0` where a figure did not exist would be the worst kind of wrong.

## Survivorship bias, which the engine cannot fix

`caveats_.multiple_instruments_` is set whenever more than one instrument traded. Broker reference data
lists instruments that exist **now**, so a universe assembled from it silently excludes everything
delisted during the period — and what gets delisted is disproportionately what did badly. A
cross-sectional result built that way is flattered by an amount nothing in the engine can measure.

This is a property of the data, not of the replay, so the engine states it rather than correcting it.
Single-instrument backtests are unaffected.

Read the flag as a **caution, not a finding**. The bias comes from how you *assembled* the universe, and
the engine cannot see that — it only sees how many instruments arrived, so the flag is a proxy and it has
false positives: a hand-picked pair you know was listed for the whole period sets it and carries no
survivorship problem at all.

That is also why the report still computes every metric instead of refusing. Refusing would block a
replay that is perfectly sound in order to prevent a mistake the engine has no way to detect. You know how
you picked the universe; the engine does not, so it tells you what it saw and leaves the judgement with you.

## Intraday

The engine is interval-agnostic by construction, and that is under test: the same strategy replayed at
daily and minute granularity is asserted **equal to itself** on execution count, position, cash and
realized profit. Nothing multiplies by 245 or divides by 24 hours; the clock advances by each bar's own
`period_end_`, and phases come from a `SessionWindow`.

What limits intraday work today is *data*, not the engine. KIS serves minute bars one trading day at a
time and crossing days needs a calendar walk that does not exist yet. A broker that serves intraday
history, or your own bar files, replays without any engine change.

A gap between sessions is counted in `caveats_.gaps_` and **not interpolated across** — nothing happened
in it that a strategy should be told about.

## What to distrust first

In rough order:

1. **A small edge.** If the result is within the range of what volume, queue position and impact could
   account for, the backtest has not measured it.
2. **An annualized ratio**, for the reasons above.
3. **A cross-sectional result** with `multiple_instruments_` set.
4. **Anything from a run whose `caveats_` you have not read.** They are fields precisely so you cannot
   forget which assumptions applied.

And the honest summary: this engine is good for telling a broken strategy from a plausible one, and for
comparing two strategies under identical assumptions. It is not good for predicting a return.
