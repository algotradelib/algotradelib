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

/** @brief Whether `Runner` takes bars in slices (a strategy declaring `on_bars`); false when undeclared. */
template <typename Runner, typename = void>
struct takes_slices : std::false_type {};

template <typename Runner>
struct takes_slices<Runner, std::enable_if_t<Runner::takes_bar_slices>> : std::true_type {};

/** @brief Whether `Runner` can be fed `Event` as history. */
template <typename Runner, typename Event, typename = void>
struct feeds_warmup_of : std::false_type {};

template <typename Runner, typename Event>
struct feeds_warmup_of<
  Runner, Event, std::void_t<decltype(std::declval<Runner&>().feed_warmup(std::declval<const Event&>()))>
> : std::true_type {};

/** @brief Whether `Runner` can be fed history on the route it takes: slices, or single bars. */
template <typename Runner>
struct feeds_warmup
: feeds_warmup_of<Runner, std::conditional_t<takes_slices<Runner>::value, strategy::BarSlice, strategy::BarEvent>> {};

/** @brief Whether `Runner` takes `Event` with the session it began in. */
template <typename Runner, typename Event, typename = void>
struct feeds_with_session : std::false_type {};

template <typename Runner, typename Event>
struct feeds_with_session<
  Runner, Event,
  std::void_t<decltype(std::declval<Runner&>().feed(
    std::declval<const Event&>(), std::declval<const strategy::MarketSession&>()
  ))>
> : std::true_type {};

/** @brief Whether `Runner` gives the session now. */
template <typename Runner, typename = void>
struct tells_session_now : std::false_type {};

template <typename Runner>
struct tells_session_now<Runner, std::void_t<decltype(std::declval<const Runner&>().session_now())>> : std::true_type {
};

/** @brief Whether `Runner` takes the bars of the route it takes with their session. */
template <typename Runner>
struct feeds_bars_with_session
: feeds_with_session<Runner, std::conditional_t<takes_slices<Runner>::value, strategy::BarSlice, strategy::BarEvent>> {
};

/** @brief A source's order stream; empty for `NoStream`. */
template <typename Stream>
struct StreamSlot {
  Stream* stream_{nullptr};
  bool stream_started_{false};
};

template <>
struct StreamSlot<NoStream> {};

/** @brief Each lane's first flow verdict per minute, kept across failed polls; empty without trades. */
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

/** @brief Each lane's last book sequence delivered, and whether a depth poll was interrupted; empty without books. */
template <typename Stream, bool = is_depth_stream<Stream>>
struct DepthSlot {};

template <typename Stream>
struct DepthSlot<Stream, true> {
  std::vector<std::uint64_t> delivered_;
  /** @brief Set by an exception from `on_depth` during a depth poll; every later poll then throws. */
  bool depth_interrupted_{false};
  /** @brief Each instrument's lane, for the bars of a slice. */
  std::unordered_map<InstrumentId, std::size_t, id_detail::InstrumentIdHash> lanes_;
};

template <typename Runner, typename = void>
struct feeds_depth : std::false_type {};

template <typename Runner>
struct feeds_depth<
  Runner, std::void_t<decltype(std::declval<Runner&>().feed(std::declval<const strategy::DepthEvent&>()))>
> : std::true_type {};

/** @brief Keeps a constructor's parameter out of class template argument deduction. */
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

  static_assert(
    !Caps::data_only,
    "SessionSource's first session is the trading session (holdings, orders), and this one's client is a "
    "market-data source (DataOnlyTraits): pass a broker's session first and the data source as the "
    "market-data session, SessionSource<Trading, Journal, MarketData>"
  );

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
      // Publishes no updates: this read runs before the startup hold, so a handler could still send. An order that
      // changes before the first scheduled poll is therefore never reported.
      return poll_working_orders(runner_instance, /*publish=*/false);
    } else {
      OrderHistoryQuery query;
      if constexpr (Caps::has_history_limit) {
        // Gated as `read_history_in` gates it: a broker that cannot honour a limit may refuse the query.
        query.limit_ = history_limit_;
      }
      // No de-duplication: the listing is undated, and two orders on different days can share a number.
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
  /**
   * @brief Starts the stream once, giving a trade or depth stream the universe first (lane i is `universe_[i]`), then
   *   prepares it; if either throws, every part gives up.
   */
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

  /** @brief Whether every part the stream carries (notices, trades, books) gave up. */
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

  /** @brief Freezes, once per minute, the flow of the one-minute bar about to be delivered as newest. */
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
      // Only a bar that is exactly one of the buckets' minutes; one whose first verdict has left the ring is not asked
      // again.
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

  /** @brief Attaches a newest bar's frozen flow if it still matches this read's volume. */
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

  /**
   * @brief Whether a bar may send under the intraday policy: it began in the session now, in a permitted phase. A bar
   *   of a day or longer always may.
   */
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
      ++bars_without_session_feed_;
      return false;
    } else {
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

  /** @brief Whether the runner says its intraday policy is on; false for a runner that does not say. */
  template <typename Runner>
  static bool intraday_live(const Runner& runner_instance) {
    if constexpr (runner::runner_reports_intraday_live<Runner>::value) {
      return runner_instance.intraday_live();
    } else {
      static_cast<void>(runner_instance);
      return false;
    }
  }

  /** @brief Returns the session an intraday bar began in; nothing for a day or longer. */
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

  /** @brief Attaches an intraday bar's top of book and counts it; a daily bar takes none and is not counted. */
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

  /** @brief Attaches each bar's top of book in a live slice. */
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

  /** @brief Feeds a bar or a slice live, with the session it began in where the runner takes it. */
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

  /**
   * @brief Fetches bars and feeds the unseen ones in period-end order across the universe; only each instrument's
   *   newest may send.
   */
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
    // `last_error()` is left as it was, as the other polls leave it.
    if (universe_.empty()) {
      return runner::PollOutcome::UNCHANGED;
    }
    // Everything is read before anything is fed, then fed in period-end order across instruments, as a replay does.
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

      // A broker answers today's daily row while the session still trades, with the price so far as its close (KIS,
      // Kiwoom), so a bar waits until its period has ended.
      const auto observed = runner_instance.observed_at();
      const auto instant = std::max(observed, series.received_at_);
      // The end of a week, month or year stamped at its open is unknown (no broker's stamp for them has been observed),
      // so it is fed at once.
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
      // Only an instrument's newest bar may send. Under the intraday policy, one that ended after the read began may be
      // partial and waits for the next read.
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
    // A newest bar no later than another instrument's history (a suspended name) is history too: sent, it would trade
    // on a stale cross-section.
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
      // An exception stops the source for good: the period may be partly recorded and partly delivered.
      strategy::slice_detail::Bucket bucket;
      bool bucket_is_history = false;
      try {
        for (const auto& item : collected) {
          const auto& instrument = universe_[item.instrument_];
          const auto& event = item.event_;
          // An older bar completes its own series but must not overwrite a newer price or turn the clock back.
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

  /** @brief Delivers one period's slices, one interval at a time, as history or live. */
  template <typename Runner>
  void deliver(Runner& runner_instance, strategy::slice_detail::Bucket& bucket, bool history) {
    while (!bucket.empty()) {
      // Const, so that a runner cannot change the slice under its `find` table.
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

  /**
   * @brief Feeds, in universe order, each instrument's latest book not fed before. A throw from the feed stops the
   *   source.
   */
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

  /** @brief Fetches a quote per instrument and feeds each one. */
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

  /**
   * @brief Refreshes positions, keeping the working orders the context holds: without them, reconciliation would place
   *   the same orders again.
   */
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
    // Assigned with its rows: an older basis could authorize a sell this read did not establish.
    portfolio.sellable_basis_ = result.value().sellable_basis_;
    // This machine's clock at parse time: no broker states a time for a holdings answer.
    portfolio.as_of_ = result.value().received_at_;
    runner_instance.context().set_portfolio(std::move(portfolio));
    return runner::PollOutcome::UPDATED;
  }

  /** @brief Refreshes buying power, one request per currency; a currency whose request fails keeps its last reading. */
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
      std::optional<BrokerError> outright;
      std::optional<BrokerError> throttled;
      for (const auto& currency : currencies_) {
        auto result = session_->buying_power(currency);
        if (!result) {
          // A real failure outranks a rate-limit refusal, which the loop does not count as a failure.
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
      // A partial answer is a failed poll: `UPDATED` would reset the loop's failure count.
      if (outright) {
        return runner::PollOutcome::FAILED;
      }
      if (throttled) {
        return poll_outcome_of(*throttled);
      }
      return updated ? runner::PollOutcome::UPDATED : runner::PollOutcome::UNCHANGED;
    }
  }

  /**
   * @brief Refreshes each instrument's price band on the runner. An instrument whose request fails keeps its last band,
   *   and the poll is then not `UPDATED`.
   */
  template <typename Runner>
  runner::PollOutcome poll_price_limits(Runner& runner_instance) {
    if constexpr (!MarketData::Caps::has_price_limits) {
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

  /**
   * @brief Refreshes the context's trading calendar; a failure keeps the last one. The request states no date, so that
   *   each broker uses its own market's today.
   */
  template <typename Runner>
  runner::PollOutcome poll_calendar(Runner& runner_instance) {
    if constexpr (!MarketData::Caps::has_calendar) {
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

  /**
   * @brief Adds the costs one working-order listing states to the running totals. Each figure is cumulative per order,
   *   so only its change since the last accepted reading is added.
   */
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
          // Not taken back when a figure arrives later: such an order is in both counts.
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
        ++charged_.working_list_disappearances_;
      }
    }
    charged_listing_ = std::move(present);
  }

  /**
   * @brief Moves one running total by a new reading taken at filled `quantity`. A reading is accepted only at a larger
   *   quantity than the held one; a different amount at the same or a smaller quantity counts as a conflict.
   */
  void take_figure(
    std::vector<runner::ChargedCosts::StatedTotal>& totals, ObservedFigure& held, const std::optional<Money>& now,
    const Decimal64& quantity
  ) {
    if (!now) {
      // Leaves `held.at_` too, so that a fee stated later for this quantity is still new.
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
      ++charged_.conflicting_restatements_;
      return;
    }
    if (!decimal_less(held.at_, quantity)) {
      if (!(held.amount_->amount_ == now->amount_)) {
        ++charged_.conflicting_restatements_;
      }
      return;
    }
    const auto moved = decimal_subtract(now->amount_, held.amount_->amount_);
    if (!moved) {
      ++charged_.unrepresentable_sums_;
      return;
    }
    if (charged_.add(totals, Money{*moved, now->currency_})) {
      held.amount_ = now;
      held.at_ = quantity;
    }
  }

  /** @brief Refreshes working orders, keeping positions; does nothing without the capability. */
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
      portfolio.working_as_of_ = result.value().received_at_;
      runner_instance.context().set_portfolio(std::move(portfolio));

      std::vector<OrderSnapshot> rows;
      rows.reserve(result.value().orders_.size());
      for (const auto& working : result.value().orders_) {
        rows.push_back(working.order_);
      }
      observe_charged(rows);
      reconcile(runner_instance, rows);

      // Last: a handler may send, so it must see this portfolio and any hold the reconciliation raised. Fed under a
      // hold too, which stops what is sent, not what happened.
      if (publish) {
        for (const auto& update : updates_.changed(result.value().orders_)) {
          runner_instance.feed(update);
        }
      } else {
        updates_.adopt(result.value().orders_);
      }
      // After the updates. A stop leaving the listing feeds no callback, so the broker's history settles a deferred
      // target, and an order this runner sent that no listing can settle.
      const auto deferred_since = runner_instance.deferred_awaiting_evidence();
      const auto unconfirmed_since = runner_instance.unconfirmed_awaiting_evidence();
      if (deferred_since || unconfirmed_since) {
        const auto since = !deferred_since ?
          *unconfirmed_since :
          !unconfirmed_since ?
          *deferred_since :
          std::min(*deferred_since, *unconfirmed_since);
        std::vector<OrderSnapshot> evidence;
        // Never before `since`: on daily bars the decision instant is the last session's end, which can precede the
        // send.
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
      (void)runner_instance;
      return runner::PollOutcome::UNCHANGED;
    }
  }

  /**
   * @brief Resolves the journal's open instructions that `rows` settle; does nothing without a journal or once the
   *   run's writes are closed.
   */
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

  /**
   * @brief Returns the instant a sweep measures the matching window against: the later of the decision instant and the
   *   loop's last clock reading, or the wall clock before either is set. A resolution stamped with the epoch reads back
   *   as damage and halts the next start.
   */
  template <typename Runner>
  static std::chrono::system_clock::time_point sweep_instant(const Runner& runner_instance) {
    const auto now = std::max(runner_instance.context().now(), runner_instance.observed_at());
    return now == std::chrono::system_clock::time_point{} ? std::chrono::system_clock::now() : now;
  }

  /**
   * @brief Decides what `rows` settle of `open`. Returns `false` if the history could not be read or a resolution not
   *   written.
   */
  template <typename Runner>
  bool sweep(
    Runner& runner_instance, const runner::JournalReplay& replay, const std::vector<runner::OpenInstruction>& open,
    const std::vector<OrderSnapshot>& rows
  ) {
    auto candidates = rows;
    if (runner::any_placement(open)) {
      // A filled order leaves the open-orders listing, so a sweep with a placement owed reads the history as well.
      std::vector<OrderSnapshot> history;
      if (!read_history(open, history)) {
        // Absence from a listing that did not arrive is not evidence.
        reconcile_ = runner::decide_nothing(
          open, "the order history could not be read, so nothing could be concluded from absence"
        );
        return false;
      }
      if constexpr (Caps::history_requires_range) {
        runner::merge_rows(candidates, history);
      } else {
        // A history that takes no range: Kiwoom reads one date at a time, Toss a cursor.
        runner::merge_dated_history(candidates, history);
      }
    }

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
      runner_instance.halt_locally("the order journal could not record a reconciliation, so the hold stands");
      return false;
    }
    // A matched placement stays counted until holdings show it: a filled market order is in no listing.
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

  /**
   * @brief Looks again for a serialized runner's unnamed placements that a sweep already closed in the journal. Only a
   *   single dated row that fits no other placement names one.
   */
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
    // Undated rows go first: a listing row without a date (KIS real dates none) would stand in for the dated history
    // row of the same order.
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
      // The mark may be this order's own timeout, which a named order does not carry.
      const auto& withheld = reconcile_.withheld_;
      if (
        std::find(withheld.begin(), withheld.end(), match.instrument_) == withheld.end() &&
        runner_instance.obligation_state(match.instrument_) == runner::ObligationState::NAMED
      ) {
        runner_instance.ledger().resolve_after_reading_orders(match.instrument_);
      }
    }
  }

  /**
   * @brief Reads the order history covering every time `all` could have reached the broker. Returns `false` if any part
   *   could not be read.
   */
  bool read_history(const std::vector<runner::OpenInstruction>& all, std::vector<OrderSnapshot>& into) {
    // An operator-only instruction may carry the epoch as its time, which would ask for every day since 1970.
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

  /** @brief Adds `instrument`'s symbol to `symbols` unless it is there. */
  static void add_symbol(std::vector<std::string>& symbols, const InstrumentId& instrument) {
    if (std::find(symbols.begin(), symbols.end(), instrument.symbol_) == symbols.end()) {
      symbols.push_back(instrument.symbol_);
    }
  }

  /**
   * @brief Reads the history one date at a time, as Kiwoom's `kt00007` requires (it refuses a range). Asks every UTC
   *   day from the day before `from` to the day after `to`, since a broker's order date is its own market's.
   */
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
    // Only an exact copy is dropped: two days' orders can share a number.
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

  /**
   * @brief Reads the history from the day before `since` to the day after `now`, as one range or day by day as the
   *   broker takes it.
   */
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
      // Through the day after `now` in UTC: at 08:45 KST the UTC date is still the previous day.
      return read_history_days(since, now, into, symbols);
    }
  }

  /**
   * @brief Reads the history over `range`, stating the dates where `dated`; once per symbol where the broker requires
   *   one.
   */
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

  /** @brief Reads one history inquiry page after page, for `symbol` if given. */
  bool read_history_pages(
    const std::pair<Date, Date>& range, std::vector<OrderSnapshot>& into, bool dated,
    const std::optional<std::string>& symbol
  ) {
    OrderHistoryQuery query;
    query.symbol_ = symbol;
    if constexpr (Caps::has_history_limit) {
      // The KIS and Kiwoom adapters refuse the whole inquiry when a limit is set.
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
      // Only an exact copy is dropped: two days' orders can share a number.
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
        // Taking this page as the whole history would count an order on the next one as absent.
        last_error_ = history_not_continued();
        return false;
      }
    }
    // Every `false` carries an error about this read: a caller reports `*last_error_`.
    last_error_ = history_page_limit(maximum_history_pages_);
    return false;
  }

  /** @brief Whether two history rows are the same report of one order, with the same status and filled quantity. */
  static bool same_history_row(const OrderSnapshot& a, const OrderSnapshot& b) {
    return runner::exact_copy(a, b) && a.status_ == b.status_ &&
      !decimal_less(a.execution_.filled_quantity_, b.execution_.filled_quantity_) &&
      !decimal_less(b.execution_.filled_quantity_, a.execution_.filled_quantity_);
  }

  Session* session_;
  MarketData* market_data_;
  std::vector<InstrumentId> universe_;
  std::vector<Currency> currencies_;
  /** @brief What the broker has stated it charged, over the source's life. */
  runner::ChargedCosts charged_;
  /** @brief The last accepted reading per order id. */
  std::map<std::string, ObservedCharge> charged_seen_;
  /** @brief The order ids in the previous working-order listing. */
  std::vector<std::string> charged_listing_;
  Country calendar_country_{Country::KR};
  /**
   * @brief The journal a budgeted runner's sweep appends through; it writes nothing once the runner's writes are
   *   closed, and a failed append closes them.
   */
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
  /** @brief Turns successive working-order listings into `on_order_update` events. */
  runner::OrderUpdateWatch<BrokerTag> updates_;
  BarInterval interval_{1, BarUnit::DAY};
  int count_{100};
  std::size_t bars_not_yet_closed_{0};
  std::size_t bars_without_session_feed_{0};
  std::size_t bars_fed_as_warmup_{0};
  /**
   * @brief Bars not delivered to `on_bars`: a period already delivered, or an instrument's second bar in one period.
   */
  std::size_t bars_not_delivered_{0};
  /** @brief Intraday bars delivered live with a top of book. */
  std::size_t tops_attached_{0};
  std::size_t tops_missing_{0};
  std::optional<MissingTop> first_missing_;
  /** @brief The last period end delivered to `on_bars`. */
  std::optional<std::chrono::system_clock::time_point> delivered_through_;
  /** @brief Set by an exception during a bar poll for `on_bars`; every later bar poll then throws. */
  std::optional<std::string> interrupted_;
  std::map<std::string, std::optional<std::chrono::system_clock::time_point>> held_bar_;
  int history_limit_{100};
  std::map<std::string, std::optional<std::chrono::system_clock::time_point>> last_bar_;
  std::optional<BrokerError> last_error_;
};

} // namespace live
} // namespace algotradelib
