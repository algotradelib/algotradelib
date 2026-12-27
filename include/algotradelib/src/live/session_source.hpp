#pragma once

#include "../core/order_stream.hpp"
#include "../runner/loop.hpp"
#include "../runner/order_updates.hpp"
#include "../runner/reconcile_orders.hpp"

#include <algorithm>
#include <algotradelib/broker>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iterator>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace algotradelib {
namespace live {

/**
 * @brief Classifies a failed inquiry for a poll.
 *
 * A rate-limit refusal is not a failure: it does not count toward `runner::FailurePolicy`'s budget.
 * No order instruction was sent, so no failed read needs reconciling.
 *
 * @param error The error.
 * @return `RATE_LIMITED` for `ErrorCategory::RATE_LIMIT`, otherwise `FAILED`.
 */
inline runner::PollOutcome poll_outcome_of(const BrokerError& error) noexcept {
  return error_category_is_rate_limit(error.category_) ?
    runner::PollOutcome::RATE_LIMITED :
    runner::PollOutcome::FAILED;
}

/**
 * @brief Makes the error an order-history read reports when the history is incomplete (a page said
 *   there is more, and it was not read).
 *
 * Its category is `PROTOCOL`, with `reached_broker_` set. Callers treat it as a failed read and
 * conclude nothing from the pages that were read.
 *
 * @param code The error code.
 * @param message The message.
 * @return The error.
 */
inline BrokerError incomplete_history(std::string code, std::string message) {
  BrokerError error;
  error.category_ = ErrorCategory::PROTOCOL;
  error.reached_broker_ = true;
  error.broker_code_ = std::move(code);
  error.message_ = std::move(message);
  return error;
}

/**
 * @brief Makes the incomplete-history error for a broker whose adapter cannot read a further page
 *   (`has_history_cursor` is `false`).
 * @return The error (code `history_not_continued`).
 */
inline BrokerError history_not_continued() {
  return incomplete_history(
    "history_not_continued",
    "the broker returned another history page, and this adapter declares no cursor to read it "
    "(has_history_cursor is false): the history is incomplete"
  );
}

/**
 * @brief Makes the incomplete-history error for a history longer than the page limit.
 * @param pages The page limit.
 * @return The error (code `history_page_limit`).
 */
inline BrokerError history_page_limit(int pages) {
  return incomplete_history(
    "history_page_limit",
    "the order history ran past " + std::to_string(pages) +
      " pages and the last still said there is more: "
      "the history is incomplete"
  );
}

namespace session_source_detail {

// Whether `Runner` delivers bars in slices (`Runner::takes_bar_slices`, a strategy declaring `on_bars`).
// A runner of one's own without the constant takes bars one at a time, as before.
template <typename Runner, typename = void>
struct takes_slices : std::false_type {};

template <typename Runner>
struct takes_slices<Runner, std::enable_if_t<Runner::takes_bar_slices>> : std::true_type {};

// Whether `Runner` can be fed `Event` as history.
template <typename Runner, typename Event, typename = void>
struct feeds_warmup_of : std::false_type {};

template <typename Runner, typename Event>
struct feeds_warmup_of<
  Runner, Event, std::void_t<decltype(std::declval<Runner&>().feed_warmup(std::declval<const Event&>()))>
> : std::true_type {};

// Whether `Runner` can be fed history on the route it takes, which every `runner::Runner` can: a slice
// for a strategy declaring `on_bars`, a bar otherwise. Required by `poll_bars`: a runner without it would
// send what was decided on a cold start's history.
template <typename Runner>
struct feeds_warmup
: feeds_warmup_of<Runner, std::conditional_t<takes_slices<Runner>::value, strategy::BarSlice, strategy::BarEvent>> {};

// Whether `Runner` takes `Event` with the session it began in (`Runner::feed(event, began_in)`).
template <typename Runner, typename Event, typename = void>
struct feeds_with_session : std::false_type {};

template <typename Runner, typename Event>
struct feeds_with_session<
  Runner, Event,
  std::void_t<decltype(std::declval<Runner&>().feed(
    std::declval<const Event&>(), std::declval<const strategy::MarketSession&>()
  ))>
> : std::true_type {};

// Whether `Runner` gives the session now (`Runner::session_now`).
template <typename Runner, typename = void>
struct tells_session_now : std::false_type {};

template <typename Runner>
struct tells_session_now<Runner, std::void_t<decltype(std::declval<const Runner&>().session_now())>> : std::true_type {
};

// Whether `Runner` takes the bars of the route it takes with their session.
template <typename Runner>
struct feeds_bars_with_session
: feeds_with_session<Runner, std::conditional_t<takes_slices<Runner>::value, strategy::BarSlice, strategy::BarEvent>> {
};

// Where a source keeps its order stream; an empty base, so nothing, for `NoStream`.
template <typename Stream>
struct StreamSlot {
  Stream* stream_{nullptr};
  bool stream_started_{false};
};

template <>
struct StreamSlot<NoStream> {};

// Each lane's first flow verdict per minute, frozen at its symbol's REST result and kept across failed polls, for the
// minutes a lane's ring holds; nothing without trades.
template <typename Stream, bool = is_trade_stream<Stream>>
struct FlowSlot {};

template <typename Stream>
struct FlowSlot<Stream, true> {
  struct Frozen {
    std::optional<std::chrono::system_clock::time_point> minute_;
    FlowVerdict verdict_;
  };
  std::vector<std::array<Frozen, FlowBuckets::ring_minutes>> frozen_;

  static std::size_t slot(std::chrono::system_clock::time_point minute) {
    const auto count = std::chrono::floor<std::chrono::minutes>(minute.time_since_epoch()).count();
    const auto ring = static_cast<std::int64_t>(FlowBuckets::ring_minutes);
    return static_cast<std::size_t>(((count % ring) + ring) % ring);
  }
};

// Each lane's last book sequence delivered, and why a depth poll stopped the source; nothing without books.
template <typename Stream, bool = is_depth_stream<Stream>>
struct DepthSlot {};

template <typename Stream>
struct DepthSlot<Stream, true> {
  std::vector<std::uint64_t> delivered_;
  // Set by an exception from `on_depth` during a depth poll; every later poll then throws. A bool, so setting it
  // cannot throw and replace the handler's exception.
  bool depth_interrupted_{false};
  // Each instrument's lane, for the bars of a slice, which do not carry it.
  std::unordered_map<InstrumentId, std::size_t, id_detail::InstrumentIdHash> lanes_;
};

template <typename Runner, typename = void>
struct feeds_depth : std::false_type {};

template <typename Runner>
struct feeds_depth<
  Runner, std::void_t<decltype(std::declval<Runner&>().feed(std::declval<const strategy::DepthEvent&>()))>
> : std::true_type {};

// `Stream` in a constructor's parameter, kept out of class template argument deduction.
template <typename T>
struct NotDeduced {
  using type = T;
};

} // namespace session_source_detail

/**
 * @brief The source a `runner::PollingLoop` polls: reads a broker session and feeds bars, quotes,
 *   holdings, orders, buying power, price bands and the calendar to a runner.
 *
 * Bars: each poll reads every instrument, then feeds the bars not fed before in period-end order
 * across instruments. A bar whose period has not ended by the later of `Runner::observed_at()` and
 * the series' receipt time is left for a later poll (a daily bar read during the session waits); this
 * check applies to close-stamped bars and to daily and minute bars, and only once either instant is
 * known (open-stamped weekly, monthly and yearly bars are fed unchecked). Of the bars collected, only
 * each instrument's newest (which may be yesterday's, if today's is still forming) is fed live, and
 * only if it ended strictly after every older bar collected in the same poll, of any instrument (a
 * tie is history; instruments' newest bars are not compared with each other). The rest go through
 * `Runner::feed_warmup`, so a restart does not act on the history it reads. This does not make the
 * newest bar recent.
 *
 * Under the runner's intraday policy (`Runner::set_intraday_live`), an instrument's newest intraday
 * bar that ended after `Runner::observed_at()` is left for the next read, and a newest bar sends only
 * if it began in the session the market is in when it is delivered (`Runner::session_now`, in a phase
 * `RiskLimits::permitted_phases_` names); otherwise it is history.
 *
 * For a strategy declaring `on_bars`, the same bars are recorded in the same order and each period's
 * bars are delivered together (`Runner::feed` or `feed_warmup` of a `strategy::BarSlice`, one per
 * interval) before a later period's. A bar arriving after its period was delivered is cached but not
 * delivered; see `bars_not_delivered`. An exception during such a poll (a bar the cache refuses, a handler
 * that throws) stops the source: its period may be partly recorded and partly delivered, so every later
 * bar poll throws `std::logic_error`. Restart the program with a fresh runner and source: older periods
 * warm up the strategy, and the newest eligible period may trade.
 *
 * Requests are tagged by kind, so a client budget with a trading reserve
 * (`network::RateLimitBudget::trading_reserve_`) keeps capacity for orders. A kind the broker does not offer compiles to no request and returns `UNCHANGED`.
 * A failed poll leaves the previous calendar, buying power and price bands in place.
 *
 * With a journal (`set_journal`), every order listing is also checked against the instructions the
 * journal holds as unresolved, resolving them in the runner's ledger where the broker's rows settle
 * them.
 *
 * Market data can come from a second session (`MarketData`): bars, quotes, price bands and the
 * calendar are read from it, everything about the account from `Session`. For example, a KIS demo
 * account cannot read the calendar, so it is read through a session built from a real account's keys
 * and an empty `KisAccount` (which refuses every account request and order before any I/O).
 *
 * With an order stream (`Stream`, see `order_stream_t`), the first poll starts it and every poll first calls its
 * `prepare()`; where the stream carries order notices (`is_notice_stream`), `runner::PollingLoop` then reads working
 * orders and holdings soon after a notice. A stream without notices (books only) feeds its books, and the loop reads
 * the account on its schedule, as without a stream. A stream's failure is the stream's (it gives up, and polling goes
 * on as without it), never a poll's. A stream that also carries trades
 * (`is_trade_stream`) is given the universe before it starts, so lane `i` is `universe[i]`, and runs while its notices
 * or its trades are live; each instrument's newest one-minute bar then takes its flow (`strategy::BarEvent::flow_`)
 * from `FlowBuckets::flow`, asked once as that instrument's bars arrive, before the next instrument is read. A stream
 * that also carries books (`is_depth_stream`) is given the universe the same way; each depth poll
 * (`runner::PollKind::DEPTH`) feeds, in universe order, each instrument's latest book not fed before, as a
 * `strategy::DepthEvent` keyed by `universe[i]`. An exception from such a feed stops the source: every later poll, of
 * any kind, throws `std::logic_error`; restart with a fresh runner and source. With books, each intraday bar about to
 * reach the strategy live, alone or in a slice, takes its top (`strategy::BarEvent::top_of_book_`) from
 * `BookSlots::top_at` at delivery, and is counted (`tops_attached`, `tops_missing`); warm-up bars take none. A runner
 * whose strategy declares `reads_top_of_book` does not compile with a source without books.
 *
 * @tparam Session The broker session for the account (not a market-data-only source).
 * @tparam Journal The journal type, if one is set.
 * @tparam MarketData The session market data is read from (`Session` by default).
 * @tparam Stream The broker's order stream; `NoStream` (the default) for none.
 */
template <
  typename Session, typename Journal = runner::MemoryJournal, typename MarketData = Session, typename Stream = NoStream
>
class SessionSource
: private session_source_detail::StreamSlot<Stream>,
  private session_source_detail::FlowSlot<Stream>,
  private session_source_detail::DepthSlot<Stream> {
public:
  /** @brief One charge figure of one order, and the filled quantity it was recorded at. */
  struct ObservedFigure {
    /** @brief The amount the broker stated, empty until it states one. */
    std::optional<Money> amount_;
    /** @brief The filled quantity `amount_` was recorded at. */
    Decimal64 at_;
  };

  /** @brief One order's stated charges, as last recorded. */
  struct ObservedCharge {
    /** @brief The commission. */
    ObservedFigure commission_;
    /** @brief The tax. */
    ObservedFigure tax_;
    /** @brief Whether this order was already counted as one that states a cost. */
    bool counted_cost_{false};
  };

  /** @brief An intraday bar delivered live without a top of the book. */
  struct MissingTop {
    /** @brief The instrument subscribed. */
    InstrumentId instrument_;
    /** @brief The bar's period end. */
    std::chrono::system_clock::time_point period_end_{};
  };

  /** @brief The broker's capabilities, from the account session. */
  using Caps = typename Session::Caps;
  /** @brief The broker tag, from the account session. */
  using BrokerTag = typename Session::BrokerTag;

  // The trading session is read for holdings, the order listing and history, which a market-data source
  // does not have; it belongs in `MarketData`, which this does not check.
  static_assert(
    !Caps::data_only,
    "SessionSource's first session is the trading session (holdings, orders), and this one's client is a "
    "market-data source (DataOnlyTraits): pass a broker's session first and the data source as the "
    "market-data session, SessionSource<Trading, Journal, MarketData>"
  );

  // A stream that opts out of notices is in the slot for its trades or books; with neither it would do nothing.
  static_assert(
    !is_order_stream<Stream> || is_notice_stream<Stream> || is_trade_stream<Stream> || is_depth_stream<Stream>,
    "a stream that specializes stream_order_notices as false carries trades or books (set_trades and flow(), or "
    "set_books and books())"
  );

  /**
   * @brief `true` if an order-list read installs the broker's working orders in the portfolio.
   *
   * `false` at a broker without a working-order inquiry: the list is read from history, which lifts
   * the loop's startup gate but lists nothing to cancel, so a closing pass cannot know what rests.
   */
  static constexpr bool provides_working_orders = Caps::has_working_orders;

  /**
   * @brief `true` if the trading session's broker reports buying power (`BrokerCaps::has_buying_power`).
   *
   * `false` (Alpaca): `runner::PollingLoop` then holds every placement unless
   * `strategy::RiskLimits::run_budget_` is set and `enforce_buying_power_` is off; a runner that sends to a broker
   * takes a budget only when serialized and journaled (`runner::Runner::set_run_opening`). A source wrapping this
   * one by composition must forward it.
   */
  static constexpr bool reports_buying_power = Caps::has_buying_power;

  /**
   * @brief `true` if the market-data session's adapter fills each open day's session hours in the calendar it
   *   installs (`BrokerCaps::has_calendar_sessions`), so `runner::PollingLoop` takes the phase from them.
   */
  static constexpr bool states_calendar_sessions = MarketData::Caps::has_calendar_sessions;

  /**
   * @brief Constructs a source that reads everything from one session.
   * @param session The session; borrowed, and must outlive the source.
   * @param universe The instruments to poll.
   */
  template <typename S = Stream, std::enable_if_t<!is_order_stream<S>, int> = 0>
  SessionSource(Session& session, std::vector<InstrumentId> universe)
  : session_(&session), market_data_(&session), universe_(std::move(universe)) {}

  /**
   * @brief Constructs a source that reads market data from a second session.
   * @param session The account session; borrowed, and must outlive the source.
   * @param market_data The session bars, quotes, price bands and the calendar are read from (as its
   *   own capabilities allow); borrowed. No order or cancellation is sent through either session.
   * @param universe The instruments to poll.
   */
  template <typename S = Stream, std::enable_if_t<!is_order_stream<S>, int> = 0>
  SessionSource(Session& session, MarketData& market_data, std::vector<InstrumentId> universe)
  : session_(&session), market_data_(&market_data), universe_(std::move(universe)) {}

  /**
   * @brief Constructs a source that reads everything from one session, with an order stream.
   * @param session The session; borrowed, and must outlive the source.
   * @param stream The broker's order stream; borrowed, and must outlive the source. Its owner stops it.
   * @param universe The instruments to poll.
   */
  template <typename S = Stream, std::enable_if_t<is_order_stream<S>, int> = 0>
  SessionSource(
    Session& session, typename session_source_detail::NotDeduced<Stream>::type& stream,
    std::vector<InstrumentId> universe
  )
  : session_source_detail::StreamSlot<Stream>{&stream},
    session_(&session),
    market_data_(&session),
    universe_(std::move(universe)) {}

  /**
   * @brief Constructs a source that reads market data from a second session, with an order stream.
   * @param session The account session; borrowed, and must outlive the source.
   * @param market_data The session market data is read from; borrowed.
   * @param stream The account broker's order stream; borrowed, and must outlive the source. Its owner stops it.
   * @param universe The instruments to poll.
   */
  template <typename S = Stream, std::enable_if_t<is_order_stream<S>, int> = 0>
  SessionSource(
    Session& session, MarketData& market_data, typename session_source_detail::NotDeduced<Stream>::type& stream,
    std::vector<InstrumentId> universe
  )
  : session_source_detail::StreamSlot<Stream>{&stream},
    session_(&session),
    market_data_(&market_data),
    universe_(std::move(universe)) {}

  /**
   * @brief `true` with a stream that carries order notices (`is_notice_stream`): `runner::PollingLoop` then reads the
   *   account soon after its notices.
   */
  static constexpr bool streams_order_notices = is_notice_stream<Stream>;

  /**
   * @brief Takes the stream's pending notice (with a stream that carries notices only).
   * @return Whether one was pending.
   */
  template <typename S = Stream, std::enable_if_t<is_notice_stream<S>, int> = 0>
  bool take_order_notices() {
    return this->stream_->inbox().take();
  }

  /**
   * @brief Returns whether the stream's notices gave up for the run (with a stream that carries notices only).
   * @return `true` once it did.
   */
  template <typename S = Stream, std::enable_if_t<is_notice_stream<S>, int> = 0>
  bool order_stream_given_up() const {
    return this->stream_->inbox().given_up();
  }

  /**
   * @brief Returns how long after a notice the broker's REST reads show it (`Stream::settle`; with a stream that
   *   carries notices only).
   * @return The delay.
   */
  template <typename S = Stream, std::enable_if_t<is_notice_stream<S>, int> = 0>
  std::chrono::nanoseconds order_notice_settle() const {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(S::settle);
  }

  /**
   * @brief Sets the journal each order listing is checked against.
   *
   * Use the journal the runner writes to (`bind_journaled`). Listings arrive with the startup
   * order-list read and every working-order poll; a broker without a working-order inquiry is checked
   * only at startup.
   *
   * @param journal The journal; borrowed, and must outlive the source.
   */
  void set_journal(Journal& journal) {
    journal_ = &journal;
  }

  /**
   * @brief Sets the tolerance used to match listed orders to journal entries without a broker
   *   reference.
   * @param window The window.
   */
  void set_match_window(runner::MatchWindow window) {
    window_ = window;
  }

  /**
   * @brief Returns what the last check against the journal resolved and left unresolved.
   * @return The report.
   */
  const runner::ReconcileReport& last_reconcile() const noexcept {
    return reconcile_;
  }

  /**
   * @brief Sets the currencies a buying-power poll asks about (one request per currency).
   *
   * Empty by default: a buying-power poll then does nothing.
   *
   * @param currencies The currencies.
   */
  void set_buying_power_currencies(std::vector<Currency> currencies) {
    currencies_ = std::move(currencies);
  }

  /**
   * @brief Returns the buying-power currencies; with `RiskLimits::enforce_buying_power_` on, the loop
   *   holds placements until each has a usable reading.
   * @return The currencies.
   */
  const std::vector<Currency>& buying_power_currencies() const noexcept {
    return currencies_;
  }

  /**
   * @brief Returns how many bars were left for a later poll because their period had not ended.
   *
   * Nonzero is normal for daily bars polled during the session.
   *
   * @return The count over the source's life (each bar counted once).
   */
  std::size_t bars_not_yet_closed() const noexcept {
    return bars_not_yet_closed_;
  }

  /**
   * @brief Returns how many intraday bars were fed as history because the runner turned the intraday
   *   policy on without `session_now` or `feed(event, began_in)`.
   * @return The count over the source's life.
   */
  std::size_t bars_without_session_feed() const noexcept {
    return bars_without_session_feed_;
  }

  /**
   * @brief Returns how many bars were fed as history (`Runner::feed_warmup`), so their decisions
   *   were discarded.
   * @return The count over the source's life.
   */
  std::size_t bars_fed_as_warmup() const noexcept {
    return bars_fed_as_warmup_;
  }

  /**
   * @brief Returns how many bars a strategy declaring `on_bars` was not shown.
   *
   * A bar whose period was already delivered (a name that missed its period's poll and reported in a
   * later one) is cached for its own series, without moving the last price or the clock, and not
   * delivered: a second slice for that period, or an older one after a newer, would decide twice or
   * backwards. A second bar of one instrument and interval for one period is skipped. Zero for a
   * strategy with `on_bar`.
   *
   * @return The count over the source's life (each bar counted once).
   */
  std::size_t bars_not_delivered() const noexcept {
    return bars_not_delivered_;
  }

  /**
   * @brief Returns how many intraday bars were delivered live with a top of the book; zero without a depth stream.
   * @return The count over the source's life (each bar counted once; warm-up and daily bars never).
   */
  std::size_t tops_attached() const noexcept {
    return tops_attached_;
  }

  /**
   * @brief Returns how many intraday bars were delivered live without a top of the book (a book with both sides
   *   empty included); zero without a depth stream.
   * @return The count over the source's life (each bar counted once; warm-up and daily bars never).
   */
  std::size_t tops_missing() const noexcept {
    return tops_missing_;
  }

  /**
   * @brief Returns the first intraday bar delivered live without a top, when `tops_missing` first rose.
   * @return The bar's instrument and period end, or `std::nullopt` while every one had a top.
   */
  const std::optional<MissingTop>& first_missing() const noexcept {
    return first_missing_;
  }

  /**
   * @brief Sets the bars each poll requests.
   * @param interval The bar interval.
   * @param count How many bars to request per instrument.
   */
  void set_bar_query(BarInterval interval, int count) {
    interval_ = interval;
    count_ = count;
  }

  /**
   * @brief Sets the market whose trading calendar the calendar poll asks for (`Country::KR` by
   *   default).
   *
   * A broker that does not publish that market's calendar refuses the request before sending it.
   *
   * @param country The market.
   */
  void set_calendar_country(Country country) {
    calendar_country_ = country;
  }

  /**
   * @brief Returns the market the calendar poll asks about.
   * @return The market.
   */
  Country calendar_country() const noexcept {
    return calendar_country_;
  }

  /**
   * @brief Returns the error recorded by the most recent failing read.
   *
   * A diagnostic, not the outcome of the last poll: a poll that does nothing (a kind the broker does
   * not offer, or nothing configured) leaves it as it was, and a working-order poll can return
   * `UPDATED` while recording a failed journal-reconciliation history read here.
   *
   * @return The error, or empty if cleared by a later successful read.
   */
  const std::optional<BrokerError>& last_error() const noexcept {
    return last_error_;
  }

  /**
   * @brief Polls one kind of data and feeds or installs what arrived in the runner.
   *
   * A poll is not atomic. Buying power and price bands ask for every currency or instrument even
   * after one fails: the answers that arrived are installed, and the poll returns the failure (a
   * failure outranks a rate-limit refusal). A quote poll stops at the first failure, with the quotes
   * before it already fed. A bar poll that fails feeds nothing. A working-order poll installs the
   * listing, reconciles, then feeds order updates, before it reads any history the runner needs; if
   * that read fails it returns the failure with those effects kept. `UPDATED` does not mean journal
   * reconciliation succeeded (see `last_reconcile()` and `last_error()`).
   *
   * @tparam Runner The runner type.
   * @param kind The kind to poll.
   * @param runner_instance The runner.
   * @return `UPDATED` if a read succeeded and fed or installed something (holdings and working
   *   orders: every successful read), `UNCHANGED` if nothing arrived (or the broker does not offer
   *   the kind), `FAILED` or `RATE_LIMITED` on an error (see `last_error()`). A depth poll reads the books the
   *   stream holds in memory and returns only `UPDATED` (a book was fed) or `UNCHANGED`; an exception from
   *   `on_depth` escapes it.
   * @throws std::logic_error after a depth poll threw: the source does not continue.
   */
  template <typename Runner>
  runner::PollOutcome poll(runner::PollKind kind, Runner& runner_instance) {
    // Every poll kind: which one runs is chosen at run time.
    static_assert(
      !Runner::reads_top_of_book || is_depth_stream<Stream>,
      "this runner's strategy reads the top of the book (reads_top_of_book), and this source's stream carries no "
      "books: pass the broker's depth stream (depth_stream_t<Session>) as the source's Stream, or feed the runner "
      "yourself after allow_undefined_book()"
    );
    if constexpr (is_depth_stream<Stream>) {
      if constexpr (Runner::reads_top_of_book) {
        runner_instance.expect_books();
      }
      if (this->depth_interrupted_) {
        throw std::logic_error(
          "a depth poll was interrupted by an exception from on_depth; an order it submitted may be unsettled, so this "
          "source does not continue: restart the program with a fresh runner and source"
        );
      }
    }
    if constexpr (is_order_stream<Stream>) {
      prepare_stream();
    }
    switch (kind) {
      case runner::PollKind::CALENDAR:
        return poll_calendar(runner_instance);
      case runner::PollKind::BARS:
        return poll_bars(runner_instance);
      case runner::PollKind::QUOTES:
        return poll_quotes(runner_instance);
      case runner::PollKind::HOLDINGS:
        return poll_holdings(runner_instance);
      case runner::PollKind::WORKING_ORDERS:
        return poll_working_orders(runner_instance);
      case runner::PollKind::BUYING_POWER:
        return poll_buying_power(runner_instance);
      case runner::PollKind::PRICE_LIMITS:
        return poll_price_limits(runner_instance);
      case runner::PollKind::DATA:
        // Records come from the loop's data poll (`PollingLoop::set_data_poll`), never from a session.
        return runner::PollOutcome::FAILED;
      case runner::PollKind::DEPTH:
        return poll_depth(runner_instance);
    }
    return runner::PollOutcome::UNCHANGED;
  }

  /**
   * @brief Reads the broker's order list once, which lifts `PollingLoop`'s startup hold.
   *
   * Reads the working orders where the broker offers that inquiry; otherwise the whole order history
   * (all pages, or the read fails). A broker with neither does not compile. The listing is adopted as
   * the starting state: orders already resting produce no order updates, and one that fills or is
   * cancelled before the first working-order poll produces none either.
   *
   * @tparam Runner The runner type.
   * @param runner_instance The runner.
   * @return `UPDATED` on success, otherwise `FAILED` or `RATE_LIMITED`.
   */
  template <typename Runner>
  runner::PollOutcome read_order_list(Runner& runner_instance) {
    if constexpr (Caps::has_working_orders) {
      // **No order updates from this read, and the reason is a hazard rather than a preference.**
      // This runs inside `PollingLoop::gate_for`, which the loop calls *before* it applies the
      // startup hold, and it is handed a mutable runner -- so a `Runner::feed` here would dispatch
      // to a strategy that can still submit, against the picture the gate exists to withhold. The
      // listing is adopted as the baseline instead, which is also the honest reading of it: a
      // predecessor's resting order is initial state, not a change, and it is installed on
      // `Portfolio::working_` by the same call, which is where a strategy reads what it inherited.
      //
      // The cost is stated rather than hidden: an order present at startup that fills or is
      // cancelled before the first scheduled poll produces no update at all.
      return poll_working_orders(runner_instance, /*publish=*/false);
    } else {
      OrderHistoryQuery query;
      if constexpr (Caps::has_history_limit) {
        // Gated as `read_history_in` gates it: a broker that cannot honour a limit may refuse the query.
        query.limit_ = history_limit_;
      }
      // Rows are kept as listed, page after page, with no de-duplication: this listing is undated, and
      // two orders on different days can share a number. Nothing reaches `reconcile` unless the whole
      // history was read.
      std::vector<OrderSnapshot> rows;
      bool complete = false;
      for (int page = 0; page < maximum_history_pages_ && !complete; ++page) {
        auto result = session_->order_history(query);
        if (!result) {
          last_error_ = result.error();
          return poll_outcome_of(*last_error_);
        }
        auto& listed = result.value().orders_;
        rows.insert(rows.end(), std::make_move_iterator(listed.begin()), std::make_move_iterator(listed.end()));
        const bool more = result.value().next_cursor_ && !result.value().next_cursor_->empty();
        if (!more) {
          complete = true;
        } else if constexpr (Caps::has_history_cursor) {
          query.cursor_ = result.value().next_cursor_;
        } else {
          last_error_ = history_not_continued();
          return poll_outcome_of(*last_error_);
        }
      }
      if (!complete) {
        last_error_ = history_page_limit(maximum_history_pages_);
        return poll_outcome_of(*last_error_);
      }
      last_error_.reset();
      // What this call establishes, with or without a journal, is the thing the gate actually needs:
      // that this process has looked at the broker's own record before sending.
      reconcile(runner_instance, rows);
      return runner::PollOutcome::UPDATED;
    }
  }

  /**
   * @brief Returns the commission and tax the broker stated on the orders this source has seen.
   *
   * A subtotal: a listing cannot show an order that filled between two polls (see
   * `runner::ChargedCosts`). It accumulates over the source's life; `PollingLoop::run` reports each
   * run's difference.
   *
   * @return The costs.
   */
  const runner::ChargedCosts& charged_costs() const noexcept {
    return charged_;
  }

private:
  // Starts the stream once (a trade or depth stream given the universe first, so lane i is `universe_[i]`), then lets
  // it read what it needs from the client; whatever it throws makes every part give up, and a stream whose parts all
  // gave up is left alone.
  template <typename S = Stream>
  void prepare_stream() {
    if (stream_gone()) {
      return;
    }
    try {
      if (!this->stream_started_) {
        this->stream_started_ = true;
        if constexpr (is_trade_stream<S>) {
          this->stream_->set_trades(universe_);
        }
        if constexpr (is_depth_stream<S>) {
          this->stream_->set_books(universe_);
        }
        this->stream_->start();
        if (stream_gone()) {
          return;
        }
      }
      this->stream_->prepare();
    } catch (const std::exception& error) {
      if constexpr (is_notice_stream<S>) {
        this->stream_->inbox().gave_up(error.what());
      }
      give_up_parts();
    } catch (...) {
      if constexpr (is_notice_stream<S>) {
        this->stream_->inbox().gave_up("the order stream failed");
      }
      give_up_parts();
    }
  }

  // Whether the stream's notices, and its trades and books where it carries them, gave up; a stream without notices
  // is gone once every part it carries gave up.
  template <typename S = Stream>
  bool stream_gone() const {
    bool gone = true;
    if constexpr (is_notice_stream<S>) {
      gone = this->stream_->inbox().given_up();
    }
    if constexpr (is_trade_stream<S>) {
      gone = gone && this->stream_->flow().given_up();
    }
    if constexpr (is_depth_stream<S>) {
      gone = gone && this->stream_->books().given_up();
    }
    return gone;
  }

  template <typename S = Stream>
  void give_up_parts() {
    if constexpr (is_trade_stream<S>) {
      this->stream_->flow().give_up("the stream failed");
    }
    if constexpr (is_depth_stream<S>) {
      this->stream_->books().give_up("the stream failed");
    }
  }

  // At a symbol's REST result, before its series is walked: freezes the flow of the one-minute bar the walk will make
  // newest, once per minute, so a later poll (after failed ones) reuses the first verdict instead of asking again.
  template <typename Runner>
  void freeze_flow(
    const Runner& runner_instance, std::size_t lane, const BarSeries& series,
    const std::optional<std::chrono::system_clock::time_point>& seen, std::chrono::system_clock::time_point instant,
    bool timed, std::chrono::system_clock::time_point observed
  ) {
    if (series.interval_ != BarInterval{1, BarUnit::MINUTE}) {
      return;
    }
    for (auto bar = series.bars_.rbegin(); bar != series.bars_.rend(); ++bar) {
      if (seen && bar->timestamp_ <= *seen) {
        return;
      }
      const auto end = bar_period_end(*bar, series.interval_, series.stamp_);
      if (timed && instant < end) {
        continue;
      }
      if (intraday_live(runner_instance) && observed != std::chrono::system_clock::time_point{} && observed < end) {
        return;
      }
      // Only a bar that is exactly one of the buckets' minutes; a minute whose first verdict has left the ring is
      // not asked again (`attach_flow` then finds none).
      const auto minute = end - std::chrono::minutes(1);
      if (minute.time_since_epoch() % std::chrono::minutes(1) != std::chrono::system_clock::duration::zero()) {
        return;
      }
      this->frozen_.resize(universe_.size());
      auto& frozen = this->frozen_[lane][this->slot(minute)];
      if (!frozen.minute_ || *frozen.minute_ < minute) {
        frozen.minute_ = minute;
        const auto day = runner_instance.context().session().local_date(minute);
        frozen.verdict_ = this->stream_->flow().flow(lane, day, minute, bar->volume_);
      }
      return;
    }
  }

  // Attaches a newest bar's frozen flow, checked again against this read's REST volume.
  template <typename S = Stream>
  void attach_flow(std::size_t lane, strategy::BarEvent& event) {
    const auto minute = event.period_end_ - std::chrono::minutes(1);
    if (lane >= this->frozen_.size() || this->frozen_[lane][this->slot(minute)].minute_ != minute) {
      return;
    }
    const auto& verdict = this->frozen_[lane][this->slot(minute)].verdict_;
    // A refusal at the cutoff stays one; a flow given then is checked again against this read's row.
    if (
      event.interval_ == BarInterval{1, BarUnit::MINUTE} && verdict.gap_ == FlowGap::NONE &&
      trade_flow_matches(verdict.flow_, event.bar_.volume_)
    ) {
      event.flow_ = verdict.flow_;
    }
  }

  // Whether an intraday bar may send under the intraday policy: it began in the session now, in a permitted phase.
  // A bar of a day or longer always may.
  template <typename Runner>
  bool in_this_session(const Runner& runner_instance, const strategy::BarEvent& event) {
    const auto began = session_began_in(runner_instance, event);
    if (!began) {
      return true;
    }
    if constexpr (!runner::runner_reports_intraday_live<Runner>::value) {
      return false;
    } else if constexpr (
      !session_source_detail::tells_session_now<Runner>::value ||
      !session_source_detail::feeds_bars_with_session<Runner>::value
    ) {
      // Without the session now or the session feed, nothing intraday sends; counted.
      ++bars_without_session_feed_;
      return false;
    } else {
      // Without a session clock, nothing intraday sends.
      const auto now = runner_instance.session_now();
      if (!now) {
        return false;
      }
      const auto& permitted = runner_instance.guard().limits().permitted_phases_;
      if (permitted && std::find(permitted->begin(), permitted->end(), now->phase_) == permitted->end()) {
        return false;
      }
      return *began == *now;
    }
  }

  // Whether the runner says its intraday policy is on; false for a runner that does not say.
  template <typename Runner>
  static bool intraday_live(const Runner& runner_instance) {
    if constexpr (runner::runner_reports_intraday_live<Runner>::value) {
      return runner_instance.intraday_live();
    } else {
      static_cast<void>(runner_instance);
      return false;
    }
  }

  // The session an intraday bar began in; nothing for a day or longer.
  template <typename Runner>
  static std::optional<strategy::MarketSession> session_began_in(
    const Runner& runner_instance, const strategy::BarEvent& event
  ) {
    const auto length = bar_interval_length(event.interval_);
    if (!length) {
      return std::nullopt;
    }
    const auto& context = runner_instance.context();
    const auto start = event.period_end_ - *length;
    if constexpr (states_calendar_sessions) {
      return strategy::stated_market_session(context.calendar(), start);
    } else {
      return strategy::window_market_session(context.session(), context.calendar(), start);
    }
  }

  // Attaches an intraday bar's top from the books, at delivery, and counts it; a daily bar takes none and is not
  // counted.
  template <typename Runner>
  void attach_top(const Runner& runner_instance, std::size_t lane, strategy::BarEvent& event) {
    const auto length = bar_interval_length(event.interval_);
    if (!length) {
      return;
    }
    const auto not_before = runner_instance.context().session().opens_at(event.period_end_ - *length);
    event.top_of_book_ = this->stream_->books().top_at(lane, event.period_end_, not_before);
    if (event.top_of_book_) {
      ++tops_attached_;
      return;
    }
    ++tops_missing_;
    if (!first_missing_) {
      first_missing_ = MissingTop{universe_[lane], event.period_end_};
    }
  }

  // Attaches each bar's top in a live slice; the lane is the bar's instrument's position in the universe.
  template <typename Runner>
  void attach_tops(const Runner& runner_instance, strategy::BarSlice& slice) {
    if (this->lanes_.size() != universe_.size()) {
      this->lanes_.clear();
      for (std::size_t lane = 0; lane < universe_.size(); ++lane) {
        this->lanes_.emplace(universe_[lane], lane);
      }
    }
    for (auto& event : slice.bars_) {
      const auto lane = this->lanes_.find(event.instrument_);
      if (lane != this->lanes_.end()) {
        attach_top(runner_instance, lane->second, event);
      }
    }
  }

  // Feeds a bar or a slice live, with the session it began in where the runner takes it.
  template <typename Runner, typename Event>
  static void feed_live(
    Runner& runner_instance, const Event& event, const std::optional<strategy::MarketSession>& began
  ) {
    if constexpr (session_source_detail::feeds_with_session<Runner, Event>::value) {
      if (began) {
        runner_instance.feed(event, *began);
        return;
      }
    }
    runner_instance.feed(event);
  }

  // Fetches bars for each instrument and feeds only those not seen before, in period-end order
  // across the universe; only each instrument's newest may send (older ones are fed as history, see
  // `Runner::feed_warmup`).
  template <typename Runner>
  runner::PollOutcome poll_bars(Runner& runner_instance) {
    if constexpr (session_source_detail::takes_slices<Runner>::value) {
      if (interrupted_) {
        throw std::logic_error(
          "a bar poll for on_bars was interrupted by an exception (" + *interrupted_ +
          "); its period may be "
          "partly recorded and partly delivered, so this source does not continue: restart the program with a "
          "fresh runner and source; older periods warm up the strategy, and the newest eligible period may trade"
        );
      }
    }
    // Nothing configured is nothing read: `last_error()` is left as it was, as the other polls leave it.
    if (universe_.empty()) {
      return runner::PollOutcome::UNCHANGED;
    }
    // **Every instrument is read before anything is fed**, and then the new bars of all of them are
    // fed in period-end order, ties in universe order -- the order a replay feeds them. Fed one
    // instrument at a time, a cold start handed a cross-sectional strategy all of one name's history
    // and then the next name's from its beginning, so the decision instant ran backwards between
    // names and the strategy's state diverged from a replay's. A query that fails feeds nothing this
    // poll; the next poll reads everything again.
    struct Collected {
      std::size_t instrument_{0};
      strategy::BarEvent event_;
      bool newest_{false};
    };
    std::vector<Collected> collected;
    for (std::size_t at = 0; at < universe_.size(); ++at) {
      const auto& instrument = universe_[at];
      BarQuery query;
      query.instrument_ = instrument;
      query.interval_ = interval_;
      query.count_ = count_;

      auto result = market_data_->bars(query);
      if (!result) {
        last_error_ = result.error();
        return poll_outcome_of(*last_error_);
      }
      const auto& series = result.value();
      if (series.bars_.empty()) {
        continue;
      }

      // Only bars newer than the last one fed, and in order. A poll returning the same closed bar
      // again is the normal case between closes, and feeding it twice would double every signal
      // derived from it.
      //
      // **And only bars whose period has ended.** Every shipped adapter's daily query runs up to
      // today, and the broker answers today's row while the session is still trading -- KIS
      // documents `mod_yn` for "the current business day" on `inquire-daily-itemchartprice`, and
      // Kiwoom's daily close field is `cur_prc`, the current price. Fed, that bar reached the
      // strategy with the price so far as its close, `last_bar_` moved past it, and the session's
      // real close was never fed. So a bar ending after the instant the loop reported is left for
      // a later poll, which reads it again. Its period end is `bar_period_end`'s, the instant the
      // runner would have stamped the decision with, so the decision is never dated ahead of the
      // clock either.
      //
      // The instant is the later of the loop's (`Runner::observed_at`) and when this machine
      // received the series (`BarSeries::received_at_`, which every shipped adapter stamps), so a
      // source driven by hand still has one, and one a finished `run` left behind cannot hold back a
      // bar received closed since; with neither, every bar is fed, as before. **Only where the
      // period end is known**: a close-stamped bar states it, and a day or an intraday bar stamped at its
      // open ends one interval later. A week, a month or a year stamped at its open is fed as
      // before, because no adapter's convention for those stamps has been observed and a wrong
      // guess would hold every closed week back by a week.
      const auto observed = runner_instance.observed_at();
      const auto instant = std::max(observed, series.received_at_);
      const bool knowable = series.stamp_ == BarStamp::CLOSE || series.interval_ == BarInterval{1, BarUnit::DAY} ||
        bar_interval_length(series.interval_).has_value();
      const bool timed = knowable && instant != std::chrono::system_clock::time_point{};
      const auto& seen = last_bar_[instrument.symbol_];
      if constexpr (is_trade_stream<Stream>) {
        freeze_flow(runner_instance, at, series, seen, instant, timed, observed);
      }
      const auto first = collected.size();
      for (const auto& bar : series.bars_) {
        if (seen && bar.timestamp_ <= *seen) {
          continue;
        }
        if (timed && instant < bar_period_end(bar, series.interval_, series.stamp_)) {
          // Counted once per bar, not once per poll: a daily bar is met by every poll of its session.
          auto& held = held_bar_[instrument.symbol_];
          if (!held || !(*held == bar.timestamp_)) {
            held = bar.timestamp_;
            ++bars_not_yet_closed_;
          }
          break;
        }
        collected.push_back(
          Collected{at, strategy::make_bar_event(instrument, series.interval_, series.stamp_, bar), false}
        );
      }
      // **Only the newest bar of an instrument's read may send.** The ones before it -- a cold
      // start's history, a backlog after an outage -- are history: the strategy is shown them, so its
      // state evolves as a replay's does, and what it decides on them is discarded
      // (`Runner::feed_warmup`). Otherwise a restart acts on every signal in its history at today's
      // price, which for an event-triggered strategy is a trade nobody decided today.
      //
      // Under the intraday policy, a candidate that ended after the read began may be a partial bar: left for the
      // next read, and the bars before it stay history.
      if (collected.size() > first) {
        const auto& candidate = collected.back().event_;
        if (
          intraday_live(runner_instance) && observed != std::chrono::system_clock::time_point{} &&
          bar_interval_length(candidate.interval_) && observed < candidate.period_end_
        ) {
          auto& held = held_bar_[instrument.symbol_];
          if (!held || !(*held == candidate.bar_.timestamp_)) {
            held = candidate.bar_.timestamp_;
            ++bars_not_yet_closed_;
          }
          collected.pop_back();
        } else {
          collected.back().newest_ = true;
          if constexpr (is_trade_stream<Stream>) {
            attach_flow(at, collected.back().event_);
          }
        }
      }
    }

    std::stable_sort(collected.begin(), collected.end(), [](const Collected& a, const Collected& b) {
      return a.event_.period_end_ < b.event_.period_end_;
    });
    // Under the intraday policy, a newest bar from another session is history.
    if (intraday_live(runner_instance)) {
      for (auto& item : collected) {
        if (item.newest_ && !in_this_session(runner_instance, item.event_)) {
          item.newest_ = false;
        }
      }
    }
    // **And not at or before another instrument's history.** An instrument whose read ends early --
    // a name suspended today, or for days -- has a newest bar no later than the other names' older
    // ones; sent there, a cross-sectional strategy would act on a stale cross-section at today's
    // price. So a newest bar sends only when its period ended strictly after every history bar of the
    // read; one that did not is history too, and that instrument's decision waits for its next bar.
    // Strictly: a tie with a history bar is the same stale session whichever name the universe lists
    // first.
    std::optional<std::chrono::system_clock::time_point> latest_history;
    for (const auto& item : collected) {
      if (!item.newest_ && (!latest_history || *latest_history < item.event_.period_end_)) {
        latest_history = item.event_.period_end_;
      }
    }
    static_assert(
      session_source_detail::feeds_warmup<Runner>::value,
      "SessionSource feeds a read's older bars through Runner::feed_warmup; a runner without it "
      "would send decisions made on history"
    );
    auto outcome = runner::PollOutcome::UPDATED;
    if (collected.empty()) {
      outcome = runner::PollOutcome::UNCHANGED;
    }
    if constexpr (session_source_detail::takes_slices<Runner>::value) {
      // **One delivery per period end and interval.** The bars are in period-end order, so a period is
      // complete when a later one starts. Within one read a period is all history or all live (a newest
      // bar tying a history bar is history), so the whole bucket goes one way.
      //
      // **An exception stops the source** (a bar the cache refuses, a handler that throws). The period
      // being collected may then be partly recorded and partly delivered, and resuming it in a later poll
      // would have to reconcile it with that poll's history and order; every later poll throws instead,
      // so nothing is lost or delivered twice in silence. A restart builds a fresh runner and source.
      strategy::slice_detail::Bucket bucket;
      bool bucket_is_history = false;
      try {
        for (const auto& item : collected) {
          const auto& instrument = universe_[item.instrument_];
          const auto& event = item.event_;
          // **A period already delivered is not reopened.** The bar keeps its own series complete, but an
          // older bar must not overwrite a newer price or turn the clock back.
          if (delivered_through_ && !(*delivered_through_ < event.period_end_)) {
            runner_instance.record_history_only(event);
            last_bar_[instrument.symbol_] = event.bar_.timestamp_;
            ++bars_not_delivered_;
            continue;
          }
          if (!bucket.empty() && bucket.period_end() < event.period_end_) {
            deliver(runner_instance, bucket, bucket_is_history);
          }
          if (bucket.holds(event)) {
            last_bar_[instrument.symbol_] = event.bar_.timestamp_;
            ++bars_not_delivered_;
            continue;
          }
          const bool history = !item.newest_ || (latest_history && !(*latest_history < event.period_end_));
          runner_instance.record(event);
          bucket.add(event);
          bucket_is_history = history;
          last_bar_[instrument.symbol_] = event.bar_.timestamp_;
          if (history) {
            ++bars_fed_as_warmup_;
          }
        }
        deliver(runner_instance, bucket, bucket_is_history);
      } catch (const std::exception& error) {
        interrupted_ = error.what();
        throw;
      } catch (...) {
        interrupted_ = "an unknown exception";
        throw;
      }
    } else {
      for (auto& item : collected) {
        const auto& instrument = universe_[item.instrument_];
        if (!item.newest_ || (latest_history && !(*latest_history < item.event_.period_end_))) {
          runner_instance.feed_warmup(item.event_);
          ++bars_fed_as_warmup_;
          last_bar_[instrument.symbol_] = item.event_.bar_.timestamp_;
          continue;
        }
        // Checked again at delivery: an earlier bar's callback can have crossed the close.
        if (intraday_live(runner_instance) && !in_this_session(runner_instance, item.event_)) {
          runner_instance.feed_warmup(item.event_);
          ++bars_fed_as_warmup_;
          last_bar_[instrument.symbol_] = item.event_.bar_.timestamp_;
          continue;
        }
        runner_instance.context().set_last_price(instrument, item.event_.bar_.close_);
        const auto began =
          intraday_live(runner_instance) ? session_began_in(runner_instance, item.event_) : std::nullopt;
        if constexpr (is_depth_stream<Stream>) {
          attach_top(runner_instance, item.instrument_, item.event_);
        }
        feed_live(runner_instance, item.event_, began);
        last_bar_[instrument.symbol_] = item.event_.bar_.timestamp_;
      }
    }
    last_error_.reset();
    return outcome;
  }

  // Delivers one period's slices, one interval at a time, as history or live.
  template <typename Runner>
  void deliver(Runner& runner_instance, strategy::slice_detail::Bucket& bucket, bool history) {
    while (!bucket.empty()) {
      // **Const, so a runner can only read it.** The delivered slice carries the bucket's table of where each
      // bar is (`BarSlice::find`); a runner offering an overload for a mutable slice must not be handed this one. Only
      // the tops are set in place before, which moves no bar and changes no instrument the table holds.
      auto taken = bucket.take_first();
      const auto& slice = taken;
      delivered_through_ = slice.period_end_;
      // Checked again at delivery, as a single bar is.
      const bool ended = !history && intraday_live(runner_instance) && !slice.bars_.empty() &&
        !in_this_session(runner_instance, slice.bars_.front());
      if (ended) {
        bars_fed_as_warmup_ += slice.bars_.size();
      }
      const auto began = intraday_live(runner_instance) && !slice.bars_.empty() ?
        session_began_in(runner_instance, slice.bars_.front()) :
        std::nullopt;
      if (history || ended) {
        runner_instance.feed_warmup(slice);
      } else {
        if constexpr (is_depth_stream<Stream>) {
          attach_tops(runner_instance, taken);
        }
        feed_live(runner_instance, slice, began);
      }
    }
  }

  // Feeds, in universe order, each instrument's latest book not fed before, once; the sequence is recorded before the
  // feed. A throw from the feed stops the source (see `poll`).
  template <typename Runner>
  runner::PollOutcome poll_depth(Runner& runner_instance) {
    if constexpr (!is_depth_stream<Stream>) {
      static_cast<void>(runner_instance);
      return runner::PollOutcome::UNCHANGED;
    } else {
      static_assert(
        session_source_detail::feeds_depth<Runner>::value,
        "a source whose stream carries books feeds them with Runner::feed(const strategy::DepthEvent&)"
      );
      if (this->delivered_.size() != universe_.size()) {
        this->delivered_.assign(universe_.size(), 0);
      }
      auto outcome = runner::PollOutcome::UNCHANGED;
      try {
        for (std::size_t lane = 0; lane < universe_.size(); ++lane) {
          auto book = this->stream_->books().latest(lane, this->delivered_[lane]);
          if (!book) {
            continue;
          }
          this->delivered_[lane] = book->sequence_;
          runner_instance.feed(strategy::DepthEvent{universe_[lane], std::move(*book)});
          outcome = runner::PollOutcome::UPDATED;
        }
      } catch (...) {
        this->depth_interrupted_ = true;
        throw;
      }
      return outcome;
    }
  }

  // Fetches a quote per instrument and feeds each one.
  template <typename Runner>
  runner::PollOutcome poll_quotes(Runner& runner_instance) {
    if (universe_.empty()) {
      return runner::PollOutcome::UNCHANGED;
    }
    auto outcome = runner::PollOutcome::UNCHANGED;
    for (const auto& instrument : universe_) {
      auto result = market_data_->quote(instrument);
      if (!result) {
        last_error_ = result.error();
        return poll_outcome_of(*last_error_);
      }
      strategy::QuoteEvent event;
      event.quote_ = result.value();
      runner_instance.feed(event);
      outcome = runner::PollOutcome::UPDATED;
    }
    last_error_.reset();
    return outcome;
  }

  // Refreshes positions, keeping whatever working orders the context already holds.
  //
  // The two inquiries are separate calls on their own cadences, so each must merge rather than
  // replace: rebuilding the portfolio from a holdings snapshot alone would silently drop every
  // working order, and reconciliation would then place orders it had already placed.
  template <typename Runner>
  runner::PollOutcome poll_holdings(Runner& runner_instance) {
    auto result = session_->holdings();
    if (!result) {
      last_error_ = result.error();
      return poll_outcome_of(*last_error_);
    }
    last_error_.reset();

    auto portfolio = runner_instance.context().portfolio();
    portfolio.positions_ = result.value().positions_;
    // **The basis travels with the rows it describes, and both directions of leaving it behind are
    // defects.** Keeping the previous basis would let a snapshot that established nothing be measured
    // against an older read's declaration -- a third-party source's undeclared figure authorizing a
    // sell. Dropping it would leave the portfolio unestablished after a broker that *did* declare, so
    // every checked sell would refuse at both shipped adapters. It is assigned, not merged, for the
    // same reason `positions_` is: this is one read, and its figures mean what this read says.
    portfolio.sellable_basis_ = result.value().sellable_basis_;
    // When the snapshot arrived, which is the best the adapters can do: none gets a time from the
    // broker for a holdings answer, so `received_at_` is this machine's clock at parse time. The loop's staleness
    // gate therefore measures time since arrival, and understates the age of the figures by the
    // request's own latency.
    portfolio.as_of_ = result.value().received_at_;
    runner_instance.context().set_portfolio(std::move(portfolio));
    return runner::PollOutcome::UPDATED;
  }

  // Refreshes what may be spent, per configured currency, keeping everything else.
  //
  // One request per currency, on the holdings cadence. A currency whose answer fails leaves the
  // previous reading in place and reports the failure, rather than dropping a figure the guard is
  // about to size against -- the loop's own staleness gate is what decides when an old reading
  // stops being good enough, and it can only do that if the reading is still there.
  template <typename Runner>
  runner::PollOutcome poll_buying_power(Runner& runner_instance) {
    if constexpr (!Caps::has_buying_power) {
      static_cast<void>(runner_instance);
      return runner::PollOutcome::UNCHANGED;
    } else {
      if (currencies_.empty()) {
        return runner::PollOutcome::UNCHANGED;
      }
      auto portfolio = runner_instance.context().portfolio();
      bool updated = false;
      // Kept apart so the winning outcome and the reason reported for it stay the same currency's.
      std::optional<BrokerError> outright;
      std::optional<BrokerError> throttled;
      for (const auto& currency : currencies_) {
        auto result = session_->buying_power(currency);
        if (!result) {
          // **A real failure outranks a rate-limit refusal**, wherever in the sweep each landed.
          // They are not the same news: the limiter refusing is the limiter working, and the loop
          // deliberately does not count it against a poll kind, while an outage must count. Taking
          // whichever came last would let a currency that fails every sweep be reported as merely
          // throttled the moment another currency was throttled behind it, and the failing budget
          // would age on unnoticed.
          //
          // The reason is kept beside its outcome rather than overwritten, because `last_error()`
          // promises why the last failing poll failed: reporting `FAILED` next to a rate-limit
          // reason would send a reader after the wrong currency.
          if (poll_outcome_of(result.error()) == runner::PollOutcome::FAILED) {
            if (!outright) {
              outright = result.error();
            }
          } else if (!throttled) {
            throttled = result.error();
          }
          continue;
        }
        bool replaced = false;
        for (auto& reading : portfolio.buying_power_) {
          if (reading.cash_.currency_ == currency) {
            reading = result.value();
            replaced = true;
            break;
          }
        }
        if (!replaced) {
          portfolio.buying_power_.push_back(result.value());
        }
        updated = true;
      }
      if (updated) {
        runner_instance.context().set_portfolio(std::move(portfolio));
      }
      const auto& reason = outright ? outright : throttled;
      if (reason) {
        last_error_ = *reason;
      } else {
        last_error_.reset();
      }
      // **A partial answer is a failed poll**, even though the currencies that answered were still
      // applied. Reporting `UPDATED` because *something* arrived would reset the loop's consecutive
      // failure count, and a currency failing every time would then never abandon the run: the loop
      // would report healthy polls indefinitely while orders in that currency were sized against a
      // figure from hours ago. The readings are kept because the alternative -- dropping a budget
      // the guard is about to size against -- is worse, and the staleness gate is what decides when
      // an old reading stops being good enough. `last_error_` survives for the same reason.
      if (outright) {
        return runner::PollOutcome::FAILED;
      }
      if (throttled) {
        return poll_outcome_of(*throttled);
      }
      return updated ? runner::PollOutcome::UPDATED : runner::PollOutcome::UNCHANGED;
    }
  }

  // Refreshes today's permitted price band for each instrument, and records it on the runner.
  //
  // The second poll whose result is not an event, and the second that **installs and feeds nothing**
  // -- `runner::PollKind::PRICE_LIMITS` states that obligation and why it is stated for a poll that
  // cannot break it. The band lands in `Runner::set_price_limits`, which dates it, and
  // reconciliation reads it when a plan is built.
  //
  // Swept per instrument, with the partial-failure rules `poll_buying_power` argues in full and for
  // the same reasons: **a real failure outranks a rate-limit refusal** wherever in the sweep each
  // landed, the reason is kept beside its own outcome so `last_error()` describes the failure it
  // reports, and **a partial answer is a failed poll** even though the instruments that answered are
  // still installed.
  //
  // **A failure leaves the previous band in place**, as the calendar and the budget both do. Erasing
  // it would turn a timed-out request into an unclamped order, which is the opposite of the
  // direction a failure should push; the runner's age policy is what decides when the band that is
  // still there has stopped being usable, and it can only decide that if it is still there.
  template <typename Runner>
  runner::PollOutcome poll_price_limits(Runner& runner_instance) {
    if constexpr (!MarketData::Caps::has_price_limits) {
      // A broker that publishes no band compiles no request, and a loop with this cadence set
      // against one simply never reads a band: the capability is absent, and absent is not faked.
      static_cast<void>(runner_instance);
      return runner::PollOutcome::UNCHANGED;
    } else {
      if (universe_.empty()) {
        return runner::PollOutcome::UNCHANGED;
      }
      bool updated = false;
      std::optional<BrokerError> outright;
      std::optional<BrokerError> throttled;
      for (const auto& instrument : universe_) {
        auto result = market_data_->price_limits(instrument);
        if (!result) {
          if (poll_outcome_of(result.error()) == runner::PollOutcome::FAILED) {
            if (!outright) {
              outright = result.error();
            }
          } else if (!throttled) {
            throttled = result.error();
          }
          continue;
        }
        runner_instance.set_price_limits(instrument, std::move(result.value()));
        updated = true;
      }
      const auto& reason = outright ? outright : throttled;
      if (reason) {
        last_error_ = *reason;
      } else {
        last_error_.reset();
      }
      if (outright) {
        return runner::PollOutcome::FAILED;
      }
      if (throttled) {
        return poll_outcome_of(*throttled);
      }
      return updated ? runner::PollOutcome::UPDATED : runner::PollOutcome::UNCHANGED;
    }
  }

  // Refreshes which dates the market trades, and puts the answer where the loop and a strategy read it.
  //
  // The only poll whose result is not an event. It lands in `Context::set_calendar`, from which
  // `runner::PollingLoop` derives the market phase and a strategy answers "does tomorrow trade" --
  // one copy, one owner, and no way for the loop and the strategy to be looking at different
  // calendars.
  //
  // `from` is left absent so each broker supplies its own "today", which is today *there*: KIS dates
  // every request in Korean local time and its traits layer fills that in. Asking with a date derived
  // from this process's clock would consult the wrong day for the hours either side of local midnight.
  //
  // **A failure leaves the previous calendar in place**, exactly as `poll_buying_power` leaves the
  // previous budget. Erasing it would take a run that knew today was a trading day and make it
  // `UNKNOWN` because a reference-data request timed out, which refuses every order; the loop's own
  // reasoning about an uncovered date is what decides when an old answer has stopped being usable,
  // and it can only do that if the answer is still there.
  template <typename Runner>
  runner::PollOutcome poll_calendar(Runner& runner_instance) {
    if constexpr (!MarketData::Caps::has_calendar) {
      // A broker that publishes no calendar compiles no request. The loop then never establishes a
      // phase, which it reports rather than guesses at: the capability is absent, and absent is not
      // faked.
      static_cast<void>(runner_instance);
      return runner::PollOutcome::UNCHANGED;
    } else {
      auto result = market_data_->calendar(calendar_country_);
      if (!result) {
        last_error_ = result.error();
        return poll_outcome_of(*last_error_);
      }
      last_error_.reset();
      runner_instance.context().set_calendar(std::move(result.value()));
      return runner::PollOutcome::UPDATED;
    }
  }

  // Accumulates what the broker stated it charged, from one working-order listing.
  //
  // **One invariant holds the arithmetic together: what `charged_seen_` holds for a figure is
  // exactly what has been contributed to the totals for it, and at which filled quantity.** Every
  // rule below exists to keep that true, and each was a place it was once broken.
  //
  // - **A figure is cumulative per order**, so a total moves by the *delta* against what is held
  //   rather than by the whole figure again.
  // - **A reading that states nothing withdraws nothing**, and does not move the quantity the held
  //   figure belongs to. Silence that advanced the quantity made the next real fee look like a
  //   disagreement about the previous one, and it was dropped.
  // - **A figure for a quantity this figure has not been accepted at is new information**, whether
  //   the order was silent in between or this is its first figure at all.
  // - **Two present figures at one quantity are a conflict**, and the held one stands: nothing in a
  //   snapshot says which the broker sent later.
  // - **An order does not change the currency of its own charge**, so a reading that does is a
  //   conflict rather than a replacement that would strand what was accumulated in the first.
  // - **Absence is not zero.** An order stating nothing contributes to no currency's total.
  void observe_charged(const std::vector<OrderSnapshot>& rows) {
    std::vector<std::string> present;
    present.reserve(rows.size());
    for (const auto& row : rows) {
      present.push_back(row.order_id_);
      const auto& execution = row.execution_;
      const auto states_cost = execution.commission_ || execution.tax_;

      auto held = charged_seen_.find(row.order_id_);
      if (held == charged_seen_.end()) {
        ObservedCharge fresh;
        fresh.counted_cost_ = states_cost;
        charged_seen_.emplace(row.order_id_, std::move(fresh));
        held = charged_seen_.find(row.order_id_);
        if (states_cost) {
          ++charged_.orders_stating_cost_;
        } else {
          // Counted once, at first sight, and never taken back when a figure arrives later: both
          // counters are monotone so that differencing them across runs cannot underflow, and an
          // order that began without a figure is in both counts by design.
          ++charged_.orders_stating_none_;
        }
      } else if (states_cost && !held->second.counted_cost_) {
        held->second.counted_cost_ = true;
        ++charged_.orders_stating_cost_;
      }

      take_figure(charged_.commission_, held->second.commission_, execution.commission_, execution.filled_quantity_);
      take_figure(charged_.tax_, held->second.tax_, execution.tax_, execution.filled_quantity_);
    }

    for (const auto& previous : charged_listing_) {
      bool still_there = false;
      for (const auto& id : present) {
        if (id == previous) {
          still_there = true;
          break;
        }
      }
      if (!still_there) {
        // A row that was there and is not. It says nothing about *why*, and nothing about whether a
        // charge was missed -- see the field's own documentation.
        ++charged_.working_list_disappearances_;
      }
    }
    charged_listing_ = std::move(present);
  }

  // Moves one running total by a new reading, keeping `held` in step with what the total was given.
  //
  // `quantity` is how much of the order had filled when the broker stated `now`. A figure is taken
  // when that exceeds the quantity this figure was last accepted at; at or below it, two present
  // amounts that differ are a conflict and the held one stands.
  void take_figure(
    std::vector<runner::ChargedCosts::StatedTotal>& totals, ObservedFigure& held, const std::optional<Money>& now,
    const Decimal64& quantity
  ) {
    if (!now) {
      // Silence withdraws nothing, and leaves this figure where it was -- including the quantity it
      // belongs to, so a fee arriving later for the filled quantity is still new information.
      return;
    }
    if (!held.amount_) {
      if (charged_.add(totals, *now)) {
        held.amount_ = now;
        held.at_ = quantity;
      }
      return;
    }
    if (!(held.amount_->currency_ == now->currency_)) {
      // An order does not change the currency of its own charge. Replacing it would strand what was
      // accumulated in the first currency and base every later delta on the second.
      ++charged_.conflicting_restatements_;
      return;
    }
    if (!decimal_less(held.at_, quantity)) {
      if (!(held.amount_->amount_ == now->amount_)) {
        // Two present figures for one filled quantity, and nothing says which is later.
        ++charged_.conflicting_restatements_;
      }
      return;
    }
    const auto moved = decimal_subtract(now->amount_, held.amount_->amount_);
    if (!moved) {
      // The delta between two figures the broker stated does not fit -- a held five quintillion
      // restated at a tenth of a won reaches it. Counted for the same reason a failed sum is: the
      // figure is not contributed, and a reader has to be able to see that rather than read the
      // total as complete.
      ++charged_.unrepresentable_sums_;
      return;
    }
    if (charged_.add(totals, Money{*moved, now->currency_})) {
      held.amount_ = now;
      held.at_ = quantity;
    }
  }

  // Refreshes working orders, keeping positions. Compiles to nothing without the capability.
  template <typename Runner>
  runner::PollOutcome poll_working_orders(Runner& runner_instance, bool publish = true) {
    if constexpr (Caps::has_working_orders) {
      auto result = session_->working_orders();
      if (!result) {
        last_error_ = result.error();
        return poll_outcome_of(*last_error_);
      }
      last_error_.reset();

      auto portfolio = runner_instance.context().portfolio();
      portfolio.working_ = result.value().orders_;
      // Stamped with the listing, so a plan sized before the next holdings read can tell the account
      // is older than the orders it is reconciled with; see `Portfolio::listing_newer_than_holdings`.
      portfolio.working_as_of_ = result.value().received_at_;
      runner_instance.context().set_portfolio(std::move(portfolio));

      // Swept from the rows just fetched, so reconciliation costs no request of its own. A
      // `WorkingOrder` carries the normalized snapshot the matcher reads; nothing broker-specific
      // reaches it.
      std::vector<OrderSnapshot> rows;
      rows.reserve(result.value().orders_.size());
      for (const auto& working : result.value().orders_) {
        rows.push_back(working.order_);
      }
      // **Observed here because this is where the rows exist.** `Source::poll` hands the loop a
      // `PollOutcome` and nothing else, and these rows are swept into reconciliation and dropped --
      // so a cost accumulated in the loop could only ever be accumulated from nothing.
      observe_charged(rows);
      reconcile(runner_instance, rows);

      // **Last, and after reconciliation, deliberately.** `Runner::feed` settles, so an order can
      // leave the process from inside this call -- and a strategy answering an update must do so
      // against the portfolio this poll installed, with reconciliation already done and any local
      // failure it raised already standing as a hold. Feeding earlier would let a strategy act on a
      // poll whose own conclusions were still being drawn.
      //
      // `publish` is false only for the startup read; see `read_order_list` for why that is a
      // hazard rather than a preference.
      //
      // **No halt check between updates, which the replay does have, and the asymmetry is the
      // point.** A hold here refuses what a strategy *sends* and does not make what the broker
      // *said* untrue -- a runner that has stopped trading still wants its handler told that a
      // resting order filled. A halted replay is the opposite case: the engine can no longer model
      // what it is being asked to, so no callback may run at all.
      if (publish) {
        for (const auto& update : updates_.changed(result.value().orders_)) {
          runner_instance.feed(update);
        }
      } else {
        updates_.adopt(result.value().orders_);
      }
      // **After** the updates, so a strategy's own `on_order_update` has spoken first. This listing is
      // the only thing that sees a stop leave, and a disappearance feeds no callback -- so where a
      // deferred target's stops are all gone, the broker's own record of them is read here, on demand,
      // and decides it. A failed read leaves the target waiting and reports like any poll failure. See
      // `Runner::deferred_targets`.
      //
      // The same read serves an order this runner sent that only the history can settle now (one a
      // listing carried and no longer does, one it withdrew, one restored that no listing carries, one
      // past the confirmation timeout, one a sweep named; see `Runner::unconfirmed_awaiting_evidence`). Settled first, so a released target is planned against
      // what the history said became of it.
      const auto deferred_since = runner_instance.deferred_awaiting_evidence();
      const auto unconfirmed_since = runner_instance.unconfirmed_awaiting_evidence();
      if (deferred_since || unconfirmed_since) {
        const auto since = !deferred_since ?
          *unconfirmed_since :
          !unconfirmed_since ?
          *deferred_since :
          std::min(*deferred_since, *unconfirmed_since);
        std::vector<OrderSnapshot> evidence;
        // Read through the later of the decision instant and the loop's clock, and never before
        // `since`: a sent order's `since` is the loop's clock, and on daily bars the decision instant
        // is the last session's end -- after a weekend that ended the range before the day the order
        // was sent, and the order could never be found.
        const auto until = std::max({runner_instance.context().now(), runner_instance.observed_at(), since});
        std::vector<std::string> symbols;
        if constexpr (Caps::history_requires_symbol) {
          for (const auto& instrument : runner_instance.instruments_awaiting_evidence()) {
            add_symbol(symbols, instrument);
          }
        }
        if (!read_evidence(since, until, evidence, symbols)) {
          return runner_instance.evidence_can_wait() ? runner::PollOutcome::UPDATED : poll_outcome_of(*last_error_);
        }
        if (unconfirmed_since) {
          runner_instance.confirm_from_history(evidence);
        }
        if (deferred_since) {
          runner_instance.retry_deferred(evidence);
        }
      }
      return runner::PollOutcome::UPDATED;
    } else {
      (void)publish;
      // Unreachable through the loop, which never schedules a kind the caller left unset, and a
      // caller who sets a cadence for an inquiry this broker lacks gets a poll that does nothing
      // rather than a compile error -- the cadence is data, not a capability claim.
      (void)runner_instance;
      return runner::PollOutcome::UNCHANGED;
    }
  }

  // Resolves what `rows` settle, leaving withheld whatever they do not.
  //
  // Does nothing at all without a journal, which is what keeps the pre-existing behaviour exactly
  // as it was: a source with no journal reads the list, lifts the gate, and matches nothing.
  //
  // `now` comes from the runner's own context rather than from the page's `received_at_`. The two
  // are different clocks -- the context's is local, like the journal's stamps, and the page's is the
  // broker's -- and the matcher already widens for that difference in one place. Measuring the
  // window against the broker's clock as well would apply the allowance twice.
  //
  // A budgeted runner's stopped journal (`Runner::run_writes_closed`) is not written either.
  template <typename Runner>
  void reconcile(Runner& runner_instance, const std::vector<OrderSnapshot>& rows) {
    if (journal_ == nullptr || runner_instance.run_writes_closed()) {
      return;
    }
    const auto& replay = journal_->replay();
    const auto open = runner::unresolved_instructions(replay);
    if (open.empty()) {
      reconcile_ = runner::ReconcileReport{};
    } else if (!sweep(runner_instance, replay, open, rows)) {
      return;
    }
    search_again(runner_instance, replay, open, rows);
  }

  // The instant a sweep measures the matching window against.
  //
  // The later of the decision instant and the loop's last reading of the wall clock. The decision
  // instant alone moves only with bars, quotes and phase changes: on daily bars, or with a stop
  // pending, an order that is plainly absent from every listing stayed "not enough time has passed"
  // until the next bar, and its instrument stayed withheld. Both have to be wall time on the journal's
  // clock: the decision instant comes from a bar's or quote's own time or from the caller, the other
  // from whoever drives the runner. One that runs ahead of the journal, or a wall clock set forward,
  // shortens the window; nothing here makes the sweep safe against a clock that is wrong.
  //
  // Before anything was fed and without a loop both are the epoch, as at the startup read after a
  // restart. A resolution stamped there reads back as damage and halts the next start, so the wall
  // clock stands in.
  template <typename Runner>
  static std::chrono::system_clock::time_point sweep_instant(const Runner& runner_instance) {
    const auto now = std::max(runner_instance.context().now(), runner_instance.observed_at());
    return now == std::chrono::system_clock::time_point{} ? std::chrono::system_clock::now() : now;
  }

  // The journal's own sweep: decides what `rows` settle of `open`. Returns `false` where nothing
  // further may be concluded from this read (the history did not arrive, or a resolution could not be
  // written).
  template <typename Runner>
  bool sweep(
    Runner& runner_instance, const runner::JournalReplay& replay, const std::vector<runner::OpenInstruction>& open,
    const std::vector<OrderSnapshot>& rows
  ) {
    auto candidates = rows;
    if (runner::any_placement(open)) {
      // **An open-orders listing cannot answer the placement question.** Each broker's working-order
      // inquiry returns only what is still resting -- Toss maps it to its `OPEN` scope, KIS to the
      // modifiable set, Kiwoom to its unfilled-order list -- and a market or aggressive limit order can fill and leave that listing
      // before the first sweep. Matching against it alone would then find nothing, and after the
      // window closed would report `NOT_PLACED` and clear the ledger for an order that existed and
      // executed. So a sweep with any placement owed reads the history as well.
      //
      // Paid for only when something is actually owed, which is rare: the normal sweep still costs
      // no request of its own.
      std::vector<OrderSnapshot> history;
      if (!read_history(open, history)) {
        // Seeing part of the picture is worse than seeing none. `NOT_PLACED` is a conclusion drawn
        // from absence, and absence from a listing that failed to arrive is not evidence.
        reconcile_ = runner::decide_nothing(
          open, "the order history could not be read, so nothing could be concluded from absence"
        );
        return false;
      }
      if constexpr (Caps::history_requires_range) {
        runner::merge_rows(candidates, history);
      } else {
        // A history that takes no range (Kiwoom reads one date at a time, Toss a cursor); see
        // `runner::merge_dated_history`.
        runner::merge_dated_history(candidates, history);
      }
    }

    // The line says what was found; this says what was read, and what the runner then does about it.
    const auto note = runner_instance.serialized() ?
      std::string_view(
        " (the order list and the order history of its send); that does not establish that no order was "
        "placed, and a serialized runner keeps the order owed until dated evidence accounts for it or an "
        "operator releases it (Runner::release_obligations)"
      ) :
      std::string_view(
        " (the order list and the order history of its send); that does not establish that no order was "
        "placed"
      );
    const auto now = sweep_instant(runner_instance);
    if (runner_instance.guard().limits().run_budget_) {
      // A budgeted run's sweep stops at its first failed append, which stops the runner's writes too.
      RunJournalWrites<Runner> writes{journal_, &runner_instance};
      reconcile_ =
        runner::reconcile_against(open, candidates, replay, now, runner_instance.ledger(), writes, window_, note);
    } else {
      reconcile_ =
        runner::reconcile_against(open, candidates, replay, now, runner_instance.ledger(), *journal_, window_, note);
    }
    if (reconcile_.unrecorded_) {
      // The sweep decided, and the decision could not be written down. Trading on a resolution that
      // exists only in memory is how a restart re-opens a question that was already answered -- and
      // a journal that cannot be written will not manage the next order either.
      runner_instance.halt_locally("the order journal could not record a reconciliation, so the hold stands");
      return false;
    }
    // **A placement whose reply was lost, now answered**: the runner has counted it since the
    // send, and keeps counting a matched one until holdings show it -- the ledger, just cleared, no
    // longer withholds the instrument, and a filled market order is in no listing.
    for (const auto& match : reconcile_.matches_) {
      if (match.verdict_ != runner::MatchVerdict::MATCHED && match.verdict_ != runner::MatchVerdict::NOT_PLACED) {
        continue;
      }
      for (const auto& instruction : open) {
        if (instruction.entry_.id_ != match.entry_id_ || instruction.entry_.action_ != runner::JournalAction::PLACE) {
          continue;
        }
        runner_instance.resolve_indeterminate_placement(
          instruction.entry_.instrument_, instruction.entry_.side_,
          match.verdict_ == runner::MatchVerdict::MATCHED ? std::optional<std::string>(match.order_id_) : std::nullopt,
          instruction.entry_.id_
        );
        break;
      }
    }
    return true;
  }

  // Looks again for the placements a serialized runner still owes without a name after a sweep closed
  // the journal's question about them (`Runner::serialized`): a row can reach the broker's lists after
  // that sweep, and nothing else would ever name the order.
  //
  // Positive evidence only. A row must be dated inside the send's window to count, since this runs for
  // as long as the order is owed and an undated row of the same shape may be another day's order; and a
  // row that could be another placement's as well (an order of the same shape sent just before or after,
  // whatever number the journal has for it) is nobody's here. Anything but one row left changes nothing
  // and writes nothing: no order is forgotten here.
  template <typename Runner>
  void search_again(
    Runner& runner_instance, const runner::JournalReplay& replay, const std::vector<runner::OpenInstruction>& open,
    const std::vector<OrderSnapshot>& rows
  ) {
    if (!runner_instance.serialized()) {
      return;
    }
    std::vector<std::string> ids;
    for (const auto& owed : runner_instance.obligations()) {
      const bool still_open = std::any_of(open.begin(), open.end(), [&](const runner::OpenInstruction& instruction) {
        return instruction.entry_.id_ == owed.journal_id_;
      });
      if (owed.state_ == runner::ObligationState::UNNAMED && !owed.journal_id_.empty() && !still_open) {
        ids.push_back(owed.journal_id_);
      }
    }
    const auto late = runner::placements_of(replay, ids);
    if (late.empty()) {
      return;
    }
    std::vector<OrderSnapshot> history;
    if (!read_history(late, history)) {
      return;
    }
    // Undated rows go before the two lists are merged: a listing row with no date (KIS real dates none)
    // would otherwise stand in for the dated history row of the same order, and then be set aside.
    const auto dated = [](std::vector<OrderSnapshot> all) {
      all.erase(
        std::remove_if(
          all.begin(), all.end(),
          [](const OrderSnapshot& row) {
            return !row.ordered_at_;
          }
        ),
        all.end()
      );
      return all;
    };
    auto candidates = dated(rows);
    runner::merge_dated_history(candidates, dated(history));
    // A listing row whose day the history did not establish is undated here too.
    candidates.erase(
      std::remove_if(
        candidates.begin(), candidates.end(),
        [](const OrderSnapshot& row) {
          return row.ordered_date_assumed_;
        }
      ),
      candidates.end()
    );
    runner::drop_rows_fitting_another_placement(candidates, replay, late, window_);
    const auto now = sweep_instant(runner_instance);
    for (const auto& instruction : late) {
      const auto match = runner::match_against(instruction, candidates, now, window_);
      if (match.verdict_ != runner::MatchVerdict::MATCHED) {
        continue;
      }
      // Written before the runner hears of it, as every resolution is: a restart restores the name.
      if (runner_instance.run_writes_closed()) {
        return;
      }
      if (!journal_->append(runner::resolution_entry(instruction, match, now))) {
        runner_instance.note_run_journal_write_failed();
        runner_instance.halt_locally("the order journal could not record a reconciliation, so the hold stands");
        return;
      }
      runner_instance.resolve_indeterminate_placement(
        instruction.entry_.instrument_, instruction.entry_.side_, std::optional<std::string>(match.order_id_),
        instruction.entry_.id_
      );
      // The ledger: what may have marked the instrument meanwhile is this order's own timeout, which a
      // named order does not carry. Lifted unless this sweep left something undecided on the instrument,
      // or the runner still owes there an order no sweep named or one held for an operator.
      const auto& withheld = reconcile_.withheld_;
      if (
        std::find(withheld.begin(), withheld.end(), match.instrument_) == withheld.end() &&
        runner_instance.obligation_state(match.instrument_) == runner::ObligationState::NAMED
      ) {
        runner_instance.ledger().resolve_after_reading_orders(match.instrument_);
      }
    }
  }

  // Fills `into` with the order history covering everything `open` could have reached the broker in.
  //
  // Returns whether the whole range was read. A partial read is a failure, not a smaller success,
  // because every row this misses is one the matcher will count as absent.
  //
  // Both broker differences are handled here rather than pushed onto the caller: a calendar range
  // where the broker requires one, and cursor paging where the broker offers one. The page cap is a
  // guard against a cursor that never terminates, and exhausting it is reported as a failure for the
  // same reason -- a truncated listing is a listing with holes in it.
  bool read_history(const std::vector<runner::OpenInstruction>& all, std::vector<OrderSnapshot>& into) {
    // **An operator-only instruction sets no bound.** A sweep cannot resolve it, and one salvaged from a
    // torn line carries no time, which reads as the epoch: counted, it would ask for every day since 1970.
    std::vector<runner::OpenInstruction> open;
    for (const auto& instruction : all) {
      if (!instruction.entry_.requires_operator_) {
        open.push_back(instruction);
      }
    }
    if (open.empty()) {
      return true;
    }
    std::vector<std::string> symbols;
    if constexpr (Caps::history_requires_symbol) {
      for (const auto& instruction : open) {
        add_symbol(symbols, instruction.entry_.instrument_);
      }
    }
    if constexpr (Caps::history_requires_range) {
      return read_history_in(runner::history_range_for(open, window_), into, true, symbols);
    } else {
      // **One stated date at a time** for a broker whose history takes a single date -- Kiwoom's
      // `kt00007` requires it and refuses a range, so an undated sweep failed every time and a journalled
      // Kiwoom runner could resolve nothing. The days are the ones `history_range_for` spans: a day
      // either side of the instructions' own window, in UTC, which contains every market-local day.
      auto earliest = open.front().opened_at_;
      auto latest = runner::instruction_sent_by(open.front(), window_);
      for (const auto& instruction : open) {
        if (instruction.opened_at_ < earliest) {
          earliest = instruction.opened_at_;
        }
        const auto sent_by = runner::instruction_sent_by(instruction, window_);
        if (sent_by > latest) {
          latest = sent_by;
        }
      }
      return read_history_days(earliest, latest, into, symbols);
    }
  }

  // Adds `instrument`'s symbol to `symbols` unless it is there; see `BrokerCaps::history_requires_symbol`.
  static void add_symbol(std::vector<std::string>& symbols, const InstrumentId& instrument) {
    if (std::find(symbols.begin(), symbols.end(), instrument.symbol_) == symbols.end()) {
      symbols.push_back(instrument.symbol_);
    }
  }

  // Reads the history one stated date at a time, for every UTC day from the day before `from` to the
  // day after `to`: a broker's order date is its own market's, and that span contains it.
  bool read_history_days(
    std::chrono::system_clock::time_point from, std::chrono::system_clock::time_point to,
    std::vector<OrderSnapshot>& into, const std::vector<std::string>& symbols = {}
  ) {
    std::vector<Date> days;
    const auto add = [&days](const Date& day) {
      for (const auto& seen : days) {
        if (seen.year_ == day.year_ && seen.month_ == day.month_ && seen.day_ == day.day_) {
          return;
        }
      }
      days.push_back(day);
    };
    const auto until = to + std::chrono::hours(24);
    for (auto at = from - std::chrono::hours(24); at < until; at += std::chrono::hours(24)) {
      add(runner::date_of(at));
    }
    add(runner::date_of(until));
    // Pages are concatenated, dropping only an **exact** copy -- the same id and instrument with the
    // same order time stated on both. Two days' orders can share a number, so the id alone is not
    // identity, and a row with no time is never assumed to be another's copy. See
    // `runner::merge_dated_history`.
    for (const auto& day : days) {
      std::vector<OrderSnapshot> page;
      if (!read_history_in({day, day}, page, true, symbols)) {
        return false;
      }
      for (const auto& row : page) {
        bool copy = false;
        for (const auto& held : into) {
          if (same_history_row(held, row)) {
            copy = true;
            break;
          }
        }
        if (!copy) {
          into.push_back(row);
        }
      }
    }
    return true;
  }

  // Fills `into` with the history a deferred target's stops can appear in: from the day before it was
  // deferred to today.
  //
  // **Two query shapes, because the brokers that hold stops disagree.** KIS takes a range
  // (`history_requires_range`), so one query covers it. Kiwoom's `kt00007` takes **one** date, which it
  // requires, and refuses a range -- so each day is asked for on its own, from the day before the
  // deferral (or the send) to the day after now, both in UTC so the market-local day is always inside:
  // three or four requests within a week, six across a weekend on daily bars, repeated on each listing
  // poll while an entry waits. A broker taking neither shape is asked each day as well, which states a
  // date it may ignore rather than omitting one it may need.
  bool read_evidence(
    std::chrono::system_clock::time_point since, std::chrono::system_clock::time_point now,
    std::vector<OrderSnapshot>& into, const std::vector<std::string>& symbols
  ) {
    if constexpr (Caps::history_requires_range) {
      return read_history_in(
        {runner::date_of(since - std::chrono::hours(24)), runner::date_of(now + std::chrono::hours(24))}, into, true,
        symbols
      );
    } else {
      // **Through the day after `now` in UTC**, the same upper bound as the ranged query. `date_of` is a
      // UTC date and a broker's order date is its own market's: at 08:45 KST it is still the previous
      // day in UTC, and stopping at `date_of(now)` never asked for the Korean day the stop was on.
      return read_history_days(since, now, into, symbols);
    }
  }

  // Fills `into` with the order history over `range` where the broker takes one, or wherever `dated`
  // asks for the dates to be stated regardless; see `read_history`. Where the broker requires a symbol
  // (`history_requires_symbol`), asks once per one of `symbols`, and nothing without one.
  bool read_history_in(
    const std::pair<Date, Date>& range, std::vector<OrderSnapshot>& into, bool dated = Caps::history_requires_range,
    const std::vector<std::string>& symbols = {}
  ) {
    if constexpr (Caps::history_requires_symbol) {
      for (const auto& symbol : symbols) {
        if (!read_history_pages(range, into, dated, symbol)) {
          return false;
        }
      }
      return true;
    } else {
      (void)symbols;
      return read_history_pages(range, into, dated, std::nullopt);
    }
  }

  // One inquiry of `read_history_in`, page after page, for `symbol` where it names one.
  bool read_history_pages(
    const std::pair<Date, Date>& range, std::vector<OrderSnapshot>& into, bool dated,
    const std::optional<std::string>& symbol
  ) {
    OrderHistoryQuery query;
    query.symbol_ = symbol;
    if constexpr (Caps::has_history_limit) {
      // Gated, because KIS does not ignore a limit it cannot honour -- it refuses the whole inquiry
      // with `limit_unsupported`. An ungated assignment here made every KIS placement sweep take the
      // history-failure branch, so a KIS runner recovered nothing and withheld forever.
      query.limit_ = history_limit_;
    }
    if (dated) {
      query.from_ = range.first;
      query.to_ = range.second;
    }

    for (int page = 0; page < maximum_history_pages_; ++page) {
      auto result = session_->order_history(query);
      if (!result) {
        last_error_ = result.error();
        return false;
      }
      // A row already read is dropped only as an exact copy (`same_history_row`): a range spans days,
      // and two days' orders can share a number.
      for (const auto& row : result.value().orders_) {
        bool copy = false;
        for (const auto& held : into) {
          if (same_history_row(held, row)) {
            copy = true;
            break;
          }
        }
        if (!copy) {
          into.push_back(row);
        }
      }
      const bool more = result.value().next_cursor_ && !result.value().next_cursor_->empty();
      if (!more) {
        return true;
      }
      if constexpr (Caps::has_history_cursor) {
        query.cursor_ = result.value().next_cursor_;
      } else {
        // The page says there is more and this adapter cannot ask for it. Reading what arrived as the
        // whole history would conclude an order absent that may be on the next page.
        last_error_ = history_not_continued();
        return false;
      }
    }
    // Every `false` carries an error about this read: a caller reports `*last_error_`.
    last_error_ = history_page_limit(maximum_history_pages_);
    return false;
  }

  // Whether two history rows are the same report of one order: `runner::exact_copy`, and the same status
  // and filled quantity. Two reads that disagree about an order are both kept, so whoever reads them
  // sees the disagreement rather than whichever came first.
  static bool same_history_row(const OrderSnapshot& a, const OrderSnapshot& b) {
    return runner::exact_copy(a, b) && a.status_ == b.status_ &&
      !decimal_less(a.execution_.filled_quantity_, b.execution_.filled_quantity_) &&
      !decimal_less(b.execution_.filled_quantity_, a.execution_.filled_quantity_);
  }

  Session* session_;
  MarketData* market_data_;
  std::vector<InstrumentId> universe_;
  std::vector<Currency> currencies_;
  // What the broker has stated it charged, across every run made against this source.
  runner::ChargedCosts charged_;
  // The last accepted reading per order id, so a cumulative figure is not added twice.
  std::map<std::string, ObservedCharge> charged_seen_;
  // The order ids in the previous working-order listing, for the disappearance diagnostic.
  std::vector<std::string> charged_listing_;
  Country calendar_country_{Country::KR};
  // The journal a budgeted runner's sweep appends through: it refuses every append once the runner's writes are
  // closed, and closes them at a failed one, so the sweep writes nothing after it (`Runner::run_writes_closed`).
  template <typename Runner>
  struct RunJournalWrites {
    Journal* journal_;
    Runner* runner_;
    bool append(const runner::JournalEntry& entry) {
      if (runner_->run_writes_closed()) {
        return false;
      }
      if (journal_->append(entry)) {
        return true;
      }
      runner_->note_run_journal_write_failed();
      return false;
    }
  };

  Journal* journal_{nullptr};
  int maximum_history_pages_{20};
  runner::MatchWindow window_;
  runner::ReconcileReport reconcile_;
  // Turns successive working-order listings into `on_order_update` events.
  runner::OrderUpdateWatch<BrokerTag> updates_;
  BarInterval interval_{1, BarUnit::DAY};
  int count_{100};
  std::size_t bars_not_yet_closed_{0};
  std::size_t bars_without_session_feed_{0};
  std::size_t bars_fed_as_warmup_{0};
  // For a strategy declaring `on_bars`: bars not delivered (a period already delivered, or a second bar
  // of one instrument in a period), and the last period end delivered, over the source's life.
  std::size_t bars_not_delivered_{0};
  // Intraday bars delivered live with and without a top, and the first without; with a depth stream only.
  std::size_t tops_attached_{0};
  std::size_t tops_missing_{0};
  std::optional<MissingTop> first_missing_;
  std::optional<std::chrono::system_clock::time_point> delivered_through_;
  // Set by an exception during a bar poll for `on_bars`; every later bar poll then throws.
  std::optional<std::string> interrupted_;
  std::map<std::string, std::optional<std::chrono::system_clock::time_point>> held_bar_;
  int history_limit_{100};
  std::map<std::string, std::optional<std::chrono::system_clock::time_point>> last_bar_;
  std::optional<BrokerError> last_error_;
};

} // namespace live
} // namespace algotradelib
