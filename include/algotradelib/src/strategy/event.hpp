#pragma once

#include <algotradelib/core>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ratio>
#include <string>
#include <utility>
#include <vector>

namespace algotradelib {
namespace strategy {

/**
 * @file
 * @brief The events a runner delivers to a strategy's handlers, and the market phase.
 *
 * Each event is complete when the handler receives it; a handler decides and returns without
 * requesting more data.
 */

/**
 * @brief Where the clock stands relative to the trading session.
 *
 * Whether a date trades comes from the broker's calendar. The intraday open and close come from the
 * session hours the adapter fills in that calendar where the source declares them (see
 * `stated_session_phase`), and otherwise from the configured `SessionWindow`.
 */
enum class MarketPhase {
  /**
   * @brief Nothing is known about this instant: the calendar does not cover its date, or the filled session hours
   *   do not decide it.
   */
  UNKNOWN,
  /** @brief A date the market does not trade. */
  CLOSED,
  /**
   * @brief A trading day, before the session opens; under filled session hours, the day's earlier stated sessions.
   */
  PRE_OPEN,
  /** @brief Inside the session. */
  OPEN,
  /**
   * @brief A trading day, after the session closed; under filled session hours, until the next day's first session,
   *   `CLOSED` taking over when a closed day is listed between.
   */
  POST_CLOSE,
};

/** @brief Every `MarketPhase`, in declaration order. */
inline constexpr std::array<MarketPhase, 5> all_market_phases{
  MarketPhase::UNKNOWN,
  MarketPhase::CLOSED,
  MarketPhase::PRE_OPEN,
  MarketPhase::OPEN,
  MarketPhase::POST_CLOSE,
};

/**
 * @brief Returns a lowercase name for a phase, such as `"pre_open"`, for logs and display.
 * @param phase The phase.
 * @return The name; empty for a value that is not a `MarketPhase`.
 */
inline constexpr std::string_view market_phase_name(MarketPhase phase) noexcept {
  switch (phase) {
    case MarketPhase::UNKNOWN:
      return "unknown";
    case MarketPhase::CLOSED:
      return "closed";
    case MarketPhase::PRE_OPEN:
      return "pre_open";
    case MarketPhase::OPEN:
      return "open";
    case MarketPhase::POST_CLOSE:
      return "post_close";
  }
  return "";
}

/**
 * @brief Tests whether a phase means the day's session is over (or never opened), so a day order no
 *   longer works.
 * @param phase The phase.
 * @return `true` for `CLOSED` and `POST_CLOSE`; `false` for `UNKNOWN`, `PRE_OPEN` and `OPEN`.
 */
inline constexpr bool market_phase_session_ended(MarketPhase phase) noexcept {
  switch (phase) {
    case MarketPhase::CLOSED:
    case MarketPhase::POST_CLOSE:
      return true;
    case MarketPhase::UNKNOWN:
    case MarketPhase::PRE_OPEN:
    case MarketPhase::OPEN:
      return false;
  }
  return false;
}

static_assert(
  lists_every_value(
    all_market_phases,
    [](MarketPhase phase) {
      return !market_phase_name(phase).empty();
    }
  ),
  "all_market_phases must list every MarketPhase"
);

/**
 * @brief The intraday session of a market, as the operator states it.
 *
 * Times are minutes from local midnight, with a fixed UTC offset. The default is the KRX regular
 * session, 09:00-15:30 KST.
 *
 * @note The offset is fixed: a market that observes daylight saving needs a different window
 *   each season, or an adapter that fills each day's session hours (see `stated_session_phase`).
 */
struct SessionWindow {
  /** @brief The session open, in minutes from local midnight. */
  std::chrono::minutes open_{std::chrono::hours(9)};
  /** @brief The session close, in minutes from local midnight. */
  std::chrono::minutes close_{std::chrono::hours(15) + std::chrono::minutes(30)};
  /** @brief The market's offset from UTC. */
  std::chrono::minutes utc_offset_{std::chrono::hours(9)};
  /** @brief A description of where the window came from, for reports. */
  std::string source_{"KRX regular session, 09:00-15:30 KST (library default)"};

  /**
   * @brief Returns the KRX regular session, 09:00-15:30 KST.
   * @return The default window.
   */
  static SessionWindow krx() {
    return SessionWindow{};
  }

  /**
   * @brief Returns the market phase at an instant.
   *
   * @param now The instant.
   * @param trading_day Whether `now`'s local date (see `local_date`) is a trading day, as
   *   `TradingCalendar::is_trading_day` answered it.
   * @return `UNKNOWN` if `trading_day` is empty, `CLOSED` if it is `false`, and otherwise
   *   `PRE_OPEN`, `OPEN` or `POST_CLOSE` by local time. The open is inclusive, the close exclusive.
   */
  MarketPhase phase(std::chrono::system_clock::time_point now, std::optional<bool> trading_day) const {
    if (!trading_day) {
      return MarketPhase::UNKNOWN;
    }
    if (!*trading_day) {
      return MarketPhase::CLOSED;
    }
    const auto local = now + utc_offset_;
    const auto since_midnight = std::chrono::duration_cast<std::chrono::minutes>(local - local_midnight(now));
    if (since_midnight < open_) {
      return MarketPhase::PRE_OPEN;
    }
    if (close_ <= since_midnight) {
      return MarketPhase::POST_CLOSE;
    }
    return MarketPhase::OPEN;
  }

  /**
   * @brief Returns the market's local date at an instant.
   *
   * Ask the `TradingCalendar` about this date, not the machine's own: in another time zone they
   * differ for part of each day.
   *
   * @param now The instant.
   * @return The date in the market's time zone.
   */
  Date local_date(std::chrono::system_clock::time_point now) const {
    using Days = std::chrono::duration<std::int64_t, std::ratio<86400>>;
    return date_from_epoch_days(std::chrono::duration_cast<Days>(local_midnight(now).time_since_epoch()).count());
  }

  /**
   * @brief Returns the instant the session opens on the local date of an instant.
   *
   * @param now Any instant on the date in question.
   * @return The open of `local_date(now)`, whether or not that date trades.
   */
  std::chrono::system_clock::time_point opens_at(std::chrono::system_clock::time_point now) const {
    return local_midnight(now) - utc_offset_ + open_;
  }

  /**
   * @brief Returns the instant the session closes on the local date of an instant.
   *
   * @param now Any instant on the date in question.
   * @return The close of `local_date(now)`, whether or not that date trades.
   */
  std::chrono::system_clock::time_point closes_at(std::chrono::system_clock::time_point now) const {
    return local_midnight(now) - utc_offset_ + close_;
  }

private:
  // The market's local midnight before `now`, as a UTC-shifted instant. floor rounds toward
  // negative infinity, so instants before the epoch work too. phase() and local_date() share it so
  // they always agree on the day.
  std::chrono::time_point<std::chrono::system_clock, std::chrono::seconds> local_midnight(
    std::chrono::system_clock::time_point now
  ) const {
    using Days = std::chrono::duration<std::int64_t, std::ratio<86400>>;
    return std::chrono::time_point_cast<std::chrono::seconds>(std::chrono::floor<Days>(now + utc_offset_));
  }
};

namespace event_detail {

// Whether a day has stated hours: open, with a regular session that opens before it closes.
inline bool has_stated_hours(const TradingDay& day) {
  return day.open_ && day.regular_ && day.regular_->opens_at_ < day.regular_->closes_at_;
}

// A day's span: its extended hours when they contain the regular session, else the regular session.
inline SessionHours stated_span(const TradingDay& day) {
  const auto& regular = *day.regular_;
  if (
    day.extended_ && day.extended_->opens_at_ <= regular.opens_at_ && regular.closes_at_ <= day.extended_->closes_at_
  ) {
    return *day.extended_;
  }
  return regular;
}

} // namespace event_detail

/**
 * @brief Returns the market phase at an instant from the session hours filled in a calendar.
 *
 * A day has hours when it is open and its `regular_` opens before it closes. Its span is its
 * `extended_` when that contains `regular_`, and otherwise its `regular_`. Of the days with hours, `p`
 * is the one whose span ends last at or before `now`, and `n` the one whose span starts first after
 * `now`. The rules, first match wins:
 *
 * - two days' spans overlap: `UNKNOWN`;
 * - inside a day's regular session: `OPEN`;
 * - inside a day's span, before its regular open: `PRE_OPEN`; at or after its regular close: `POST_CLOSE`;
 * - no `p` or no `n` (before the first span or after the last): `UNKNOWN`;
 * - `p`'s date is not before `n`'s: `UNKNOWN`;
 * - an open day dated strictly between `p` and `n`, or any unreadable row (`unreadable_days_`): `UNKNOWN`;
 * - a closed day dated strictly between them: `CLOSED`;
 * - otherwise, the gap between two consecutive stated days, unlisted dates included: `POST_CLOSE`.
 *
 * So `OPEN` is exactly a stated regular session, and an open day without readable hours refuses
 * opening orders around it. A pre-session that is not contiguous with the regular one stays `PRE_OPEN`
 * through the hole between them. The order of `days_` does not matter.
 *
 * @param calendar The calendar.
 * @param now The instant.
 * @return The phase by the rules above.
 */
inline MarketPhase stated_session_phase(const TradingCalendar& calendar, std::chrono::system_clock::time_point now) {
  const auto has_hours = event_detail::has_stated_hours;
  const auto span_of = event_detail::stated_span;
  const auto& days = calendar.days_;
  for (std::size_t i = 0; i < days.size(); ++i) {
    if (!has_hours(days[i])) {
      continue;
    }
    const auto first = span_of(days[i]);
    for (std::size_t j = i + 1; j < days.size(); ++j) {
      if (!has_hours(days[j])) {
        continue;
      }
      const auto second = span_of(days[j]);
      if (first.opens_at_ < second.closes_at_ && second.opens_at_ < first.closes_at_) {
        return MarketPhase::UNKNOWN;
      }
    }
  }
  const TradingDay* previous = nullptr;
  const TradingDay* next = nullptr;
  for (const auto& day : days) {
    if (!has_hours(day)) {
      continue;
    }
    const auto& regular = *day.regular_;
    const auto span = span_of(day);
    if (regular.opens_at_ <= now && now < regular.closes_at_) {
      return MarketPhase::OPEN;
    }
    if (span.opens_at_ <= now && now < span.closes_at_) {
      return now < regular.opens_at_ ? MarketPhase::PRE_OPEN : MarketPhase::POST_CLOSE;
    }
    if (span.closes_at_ <= now && (previous == nullptr || span_of(*previous).closes_at_ < span.closes_at_)) {
      previous = &day;
    }
    if (now < span.opens_at_ && (next == nullptr || span.opens_at_ < span_of(*next).opens_at_)) {
      next = &day;
    }
  }
  if (previous == nullptr || next == nullptr || !(previous->date_ < next->date_)) {
    return MarketPhase::UNKNOWN;
  }
  bool closed_between = false;
  for (const auto& day : days) {
    if (previous->date_ < day.date_ && day.date_ < next->date_) {
      if (day.open_) {
        return MarketPhase::UNKNOWN;
      }
      closed_between = true;
    }
  }
  if (calendar.unreadable_days_ > 0) {
    return MarketPhase::UNKNOWN;
  }
  return closed_between ? MarketPhase::CLOSED : MarketPhase::POST_CLOSE;
}

/**
 * @brief Which market session an instant belongs to: its phase, its market date and, under stated
 *   session hours, whether it lies in the gap after a day's span. Two instants of one session compare equal.
 */
struct MarketSession {
  /** @brief The phase. */
  MarketPhase phase_{MarketPhase::UNKNOWN};
  /** @brief The market date, or nothing when it is not known. */
  std::optional<Date> date_;
  /** @brief Under stated hours: after the dated day's span and before the next day's. */
  bool between_spans_{false};
};

/**
 * @brief Compares two sessions.
 * @param a One.
 * @param b The other.
 * @return Whether phase, date and gap agree.
 */
inline bool operator==(const MarketSession& a, const MarketSession& b) {
  return a.phase_ == b.phase_ && a.date_ == b.date_ && a.between_spans_ == b.between_spans_;
}

/**
 * @brief Compares two sessions.
 * @param a One.
 * @param b The other.
 * @return Whether they differ.
 */
inline bool operator!=(const MarketSession& a, const MarketSession& b) {
  return !(a == b);
}

/**
 * @brief Returns the session an instant belongs to, from the session hours filled in a calendar.
 * @param calendar The calendar.
 * @param now The instant.
 * @return The session; no date before the first span the calendar states.
 */
inline MarketSession stated_market_session(const TradingCalendar& calendar, std::chrono::system_clock::time_point now) {
  MarketSession session;
  session.phase_ = stated_session_phase(calendar, now);
  const TradingDay* latest = nullptr;
  for (const auto& day : calendar.days_) {
    if (!event_detail::has_stated_hours(day) || now < event_detail::stated_span(day).opens_at_) {
      continue;
    }
    if (latest == nullptr || event_detail::stated_span(*latest).opens_at_ < event_detail::stated_span(day).opens_at_) {
      latest = &day;
    }
  }
  if (latest != nullptr) {
    session.date_ = latest->date_;
    session.between_spans_ = !(now < event_detail::stated_span(*latest).closes_at_);
  }
  return session;
}

/**
 * @brief Returns the session an instant belongs to, from a session window and the calendar's trading days.
 * @param window The window.
 * @param calendar The calendar.
 * @param now The instant.
 * @return The window's phase and local date.
 */
inline MarketSession window_market_session(
  const SessionWindow& window, const TradingCalendar& calendar, std::chrono::system_clock::time_point now
) {
  MarketSession session;
  session.date_ = window.local_date(now);
  session.phase_ = window.phase(now, calendar.is_trading_day(*session.date_));
  return session;
}

/**
 * @brief One bar, delivered to `on_bar`.
 *
 * `interval_` and `stamp_` say which period the bar covers; `period_end_` is the instant that
 * period ended, the earliest moment the bar could be known. See `bar_` for which bars a live
 * source may deliver while still forming.
 */
struct BarEvent {
  /** @brief The instrument the bar is for. */
  InstrumentId instrument_;
  /** @brief The period length the bar covers. */
  BarInterval interval_{BarInterval::ONE_DAY};
  /** @brief Whether `bar_.timestamp_` marks the period's open or close. */
  BarStamp stamp_{BarStamp::CLOSE};
  /**
   * @brief The bar.
   *
   * @note Live, `live::SessionSource` holds back a daily or minute bar whose period has not
   *   ended, such as the broker's row for the current session. Weekly, monthly and yearly bars
   *   stamped at their open are delivered as read and may still be forming.
   */
  Bar bar_;
  /** @brief When the bar's period ended: the earliest moment the bar could be known. */
  std::chrono::system_clock::time_point period_end_{};
  /**
   * @brief The minute's volume by side, from a broker's trade stream; empty unless `live::SessionSource` reads one
   *   and the trades proved this one-minute bar complete (`FlowBuckets::flow`). Replays leave it empty.
   */
  std::optional<TradeFlow> flow_{};
  /**
   * @brief The top of the book as it stood at `period_end_`: from the last book published before it, live
   *   (`live::SessionSource` with a depth stream) or in a replay given books; empty where that book is not known.
   *
   * Empty on a daily or longer bar, a warm-up bar, before the lane's acknowledgement or after a loss, for an
   * `indicative_` or expired book (`DepthSnapshot::valid_until_`), and for a book published before the session opened
   * on the bar's date; a one-sided book leaves the other side empty.
   */
  std::optional<TopOfBook> top_of_book_{};
};

/**
 * @brief Computes the instant a bar's period ended.
 *
 * @param bar The bar.
 * @param interval The period length the bar covers.
 * @param stamp Whether `bar.timestamp_` marks the period's open or close.
 * @return `bar.timestamp_` for a `CLOSE`-stamped bar; for an `OPEN`-stamped bar, the timestamp
 *   plus one interval. A month counts as 31 days and a year as 366, so for those intervals the
 *   result is an upper bound, not the exact end. So is an intraday bar cut short by the session's
 *   close (KRX's 15:00 hourly bar ends at 15:30, not 16:00): late, never early.
 */
inline std::chrono::system_clock::time_point bar_period_end(const Bar& bar, BarInterval interval, BarStamp stamp) {
  if (stamp == BarStamp::CLOSE) {
    return bar.timestamp_;
  }
  switch (interval) {
    case BarInterval::ONE_MINUTE:
      return bar.timestamp_ + std::chrono::minutes(1);
    case BarInterval::FIVE_MINUTES:
      return bar.timestamp_ + std::chrono::minutes(5);
    case BarInterval::FIFTEEN_MINUTES:
      return bar.timestamp_ + std::chrono::minutes(15);
    case BarInterval::THIRTY_MINUTES:
      return bar.timestamp_ + std::chrono::minutes(30);
    case BarInterval::ONE_HOUR:
      return bar.timestamp_ + std::chrono::hours(1);
    case BarInterval::THREE_MINUTES:
      return bar.timestamp_ + std::chrono::minutes(3);
    case BarInterval::TEN_MINUTES:
      return bar.timestamp_ + std::chrono::minutes(10);
    case BarInterval::FOUR_HOURS:
      return bar.timestamp_ + std::chrono::hours(4);
    case BarInterval::ONE_DAY:
      return bar.timestamp_ + std::chrono::hours(24);
    case BarInterval::ONE_WEEK:
      return bar.timestamp_ + std::chrono::hours(24 * 7);
    case BarInterval::ONE_MONTH:
      // Nominal: a month has no fixed length. Documented on the function.
      return bar.timestamp_ + std::chrono::hours(24 * 31);
    case BarInterval::ONE_YEAR:
      return bar.timestamp_ + std::chrono::hours(24 * 366);
  }
  return bar.timestamp_;
}

/**
 * @brief Makes a bar event, computing its `period_end_` with `bar_period_end`.
 *
 * @param instrument The instrument the bar is for.
 * @param interval The period length the bar covers.
 * @param stamp Whether the bar's timestamp marks the period's open or close.
 * @param bar The bar.
 * @return The event.
 */
inline BarEvent make_bar_event(InstrumentId instrument, BarInterval interval, BarStamp stamp, Bar bar) {
  BarEvent event;
  event.instrument_ = std::move(instrument);
  event.interval_ = interval;
  event.stamp_ = stamp;
  event.period_end_ = bar_period_end(bar, interval, stamp);
  event.bar_ = std::move(bar);
  return event;
}

/**
 * @brief Returns when a bar's period began, where the bar says so.
 *
 * An open-stamped bar states it; an intraday close-stamped bar began one interval before its end; a
 * close-stamped daily bar began at its session's open, so one stamped at the open is an empty period, a
 * single price at the open. A close-stamped weekly, monthly or yearly bar does not say.
 *
 * @param event The bar.
 * @param session The session window, for close-stamped daily bars.
 * @return The start, or `std::nullopt` when the bar does not say.
 */
inline std::optional<std::chrono::system_clock::time_point> bar_period_start(
  const BarEvent& event, const SessionWindow& session
) {
  if (event.stamp_ == BarStamp::OPEN) {
    return event.bar_.timestamp_;
  }
  if (const auto duration = bar_interval_length(event.interval_)) {
    return event.period_end_ - *duration;
  }
  if (event.interval_ == BarInterval::ONE_DAY) {
    return session.opens_at(event.period_end_);
  }
  return std::nullopt;
}

/** @brief Whether a bar opens or closes its session, as `SessionEdges::next` decided it. */
struct SessionEdge {
  /**
   * @brief The bar opens its session: the first bar of its market-local date that reaches into the session,
   *   ending after the open (or a single price at it) and starting before the close.
   */
  bool opens_{false};
  /**
   * @brief The bar closes its session: the first bar of its date whose period holds the close, starting at or
   *   before it and ending at or after it.
   */
  bool closes_{false};
  /** @brief The bar's period is empty: it is one price at one instant, such as a daily bar stamped at the open. */
  bool point_{false};
};

/**
 * @brief Follows a strategy's bars and says which bar opens its session and which closes it, by the session
 *   window, whatever the bar interval.
 *
 * Bar-driven: a bar is known at its period end, so the bar that opens a session is known at the end of its
 * first period (a minute after the open on minute bars, at the close on a daily bar), and the bar that closes
 * it at the close or after. A session with no bar reaching its close has no closing bar. A daily bar is both
 * the opening and the closing bar of its session; a daily bar stamped at the open (a point) before one stamped
 * at the close opens the session, and the second closes it.
 *
 * Which minute bar closes depends on its stamp: of start-stamped KRX minute bars, the 15:29 bar (its period, 15:29 to
 * 15:30, holds the close), and the 15:30 auction bar after it closes nothing more; of end-stamped ones, the bar stamped
 * 15:30. Bars wholly before the open or after the close count in `outside()` and close nothing. Under the KRX window
 * a close-stamped daily bar at midnight UTC is a point at the open (09:00 KST), which opens the session and closes
 * nothing; one at midnight KST ends before its session opens and is neither edge.
 *
 * Feed it the bars of one series, or the first bar of each `BarSlice` (one interval), in time order.
 */
class SessionEdges {
public:
  /**
   * @brief Decides whether the next bar opens or closes its session.
   * @param event The bar, later than the previous one.
   * @param session The session window.
   * @return Its edges.
   */
  SessionEdge next(const BarEvent& event, const SessionWindow& session) {
    SessionEdge edge;
    const auto end = event.period_end_;
    const auto start = bar_period_start(event, session).value_or(end);
    const auto date = session.local_date(start);
    const auto open = session.opens_at(start);
    const auto close = session.closes_at(start);
    edge.point_ = start == end;
    const bool reaches = start < close && (open < end || (edge.point_ && end == open));
    const bool holds_close = start <= close && close <= end;
    if (!reaches && !holds_close) {
      // Before the open or after the close: pre-market or after-hours data, which still enters a strategy's series.
      ++outside_count_;
    }
    if (reaches && !(opened_ && *opened_ == date)) {
      edge.opens_ = true;
      opened_ = date;
      ++opened_count_;
    }
    if (holds_close && !(closed_ && *closed_ == date)) {
      edge.closes_ = true;
      closed_ = date;
      ++closed_count_;
    }
    return edge;
  }

  /**
   * @brief Returns how many sessions a bar has opened so far.
   * @return The count; zero tells a tool that the bars never reached into a session.
   */
  std::size_t opened() const noexcept {
    return opened_count_;
  }

  /**
   * @brief Returns how many sessions a bar has closed so far.
   * @return The count; zero tells a tool that no bar's period held a session's close.
   */
  std::size_t closed() const noexcept {
    return closed_count_;
  }

  /**
   * @brief Returns how many bars lay wholly outside their session (before its open or after its close).
   * @return The count; above zero, pre-market or after-hours bars are in the data.
   */
  std::size_t outside() const noexcept {
    return outside_count_;
  }

private:
  std::optional<Date> opened_;
  std::optional<Date> closed_;
  std::size_t opened_count_{0};
  std::size_t closed_count_{0};
  std::size_t outside_count_{0};
};

struct BarSlice;

/// \cond ATL_SLICE_DETAIL
namespace slice_detail {

// Where each bar of a delivered slice is, by instrument, and the bars it was built over (their storage and
// count). Only the period bucket fills it, on the slice it delivers; **a copy or a move of a slice starts with
// none**, so the only slice that can use it is the one the library built and hands on only as a const reference
// (to a handler, and from `live::SessionSource` to a runner), whose bars nobody changes. A copy, a move, or a slice
// built by its holder has no table and is scanned.
class SliceIndex {
public:
  SliceIndex() = default;
  SliceIndex(const SliceIndex&) noexcept {}
  SliceIndex(SliceIndex&&) noexcept {}
  SliceIndex& operator=(const SliceIndex&) noexcept {
    forget();
    return *this;
  }
  SliceIndex& operator=(SliceIndex&&) noexcept {
    forget();
    return *this;
  }

private:
  friend struct strategy::BarSlice;
  friend class Bucket;

  void forget() noexcept {
    table_.reset();
    built_over_ = nullptr;
    count_ = 0;
  }

  id_detail::PositionTable table_;
  const void* built_over_{nullptr};
  std::size_t count_{0};
};

} // namespace slice_detail
/// \endcond

/**
 * @brief Every instrument's bar of one interval for one period end, delivered to `on_bars`.
 *
 * A runner calls `on_bars` once per period end and interval, after every bar of that period has been
 * fed, priced and clocked.
 * With bar history kept, `ctx.bars(id, interval_)` then ends at `period_end_` for each instrument here.
 * A strategy declaring `reads_bar_history = false` still receives its slice; its runner only checks each
 * bar's order, and `ctx.bars()` throws `std::logic_error`.
 * An instrument with no bar for the period is absent; there is no deadline and no placeholder.
 * Several intervals ending at the same instant give one slice each.
 *
 * The slice is valid only during the call.
 */
struct BarSlice {
  /** @brief When the period ended, shared by every bar in `bars_`. */
  std::chrono::system_clock::time_point period_end_{};
  /** @brief The period length every bar in `bars_` covers. */
  BarInterval interval_{BarInterval::ONE_DAY};
  /** @brief The bars, one per instrument, in the order they were fed. */
  std::vector<BarEvent> bars_;

  /**
   * @brief Finds an instrument's bar.
   *
   * The slice a runner hands to `on_bars` finds it by hash; a copy, a move, or a slice built by its holder, by a
   * scan.
   *
   * @param id The instrument.
   * @return Its bar, or `nullptr` if it has none for this period.
   */
  const BarEvent* find(const InstrumentId& id) const noexcept {
    if (!index_.table_.empty() && index_.built_over_ == bars_.data() && index_.count_ == bars_.size()) {
      const auto at = index_.table_.find(id, Ids{&bars_});
      return at ? &bars_[*at] : nullptr;
    }
    for (const auto& event : bars_) {
      if (event.instrument_ == id) {
        return &event;
      }
    }
    return nullptr;
  }

  /// \cond ATL_SLICE_DETAIL
  // The bucket's table of where each bar is, on the slice it delivers only (`slice_detail::SliceIndex`). The
  // storage and count are checked too, which catches bars reallocated or resized since; it cannot catch bars
  // changed in place, which is why only a slice handed on as const carries the table.
  slice_detail::SliceIndex index_;

  // The instrument at a position of `bars_`, for the table.
  struct Ids {
    const std::vector<BarEvent>* bars_;
    const InstrumentId& operator()(std::size_t at) const noexcept {
      return (*bars_)[at].instrument_;
    }
  };
  /// \endcond
};

/// \cond ATL_SLICE_DETAIL
namespace slice_detail {

/**
 * Every bar fed with one period end, split into one slice per interval in the order each interval was
 * first seen. Used by the runner's sources to group bars before `on_bars`.
 */
class Bucket {
  // The id at a position of a slice, for its table.
  struct SliceIds {
    const BarSlice* slice_;
    const InstrumentId& operator()(std::size_t at) const noexcept {
      return slice_->bars_[at].instrument_;
    }
  };
  static SliceIds ids_of(const BarSlice& slice) noexcept {
    return SliceIds{&slice};
  }

public:
  Bucket() = default;
  Bucket(const Bucket&) = default;
  Bucket(Bucket&&) = default;
  Bucket& operator=(Bucket&&) = default;

  /** Copies all or nothing, so a slice and its table never disagree after a failed copy. */
  Bucket& operator=(const Bucket& other) {
    if (this != &other) {
      Bucket copy(other);
      *this = std::move(copy);
    }
    return *this;
  }

  /** Whether the bucket holds no bar. */
  bool empty() const noexcept {
    return slices_.empty();
  }

  /** The period end of the bars held; meaningless when empty. */
  std::chrono::system_clock::time_point period_end() const noexcept {
    return period_end_;
  }

  /** Whether `event` would be the second bar of its instrument and interval here. */
  bool holds(const BarEvent& event) const noexcept {
    for (const auto& slice : slices_) {
      if (slice.interval_ == event.interval_) {
        if (slice.bars_.size() > id_detail::scan_limit) {
          if (const auto* entry = wide(event.interval_)) {
            return entry->table_.find(event.instrument_, ids_of(slice)).has_value();
          }
        }
        return slice.find(event.instrument_) != nullptr;
      }
    }
    return false;
  }

  /**
   * Adds a bar its caller knows is the first of its instrument and interval in this period, and whose period end
   * matches a non-empty bucket, without keeping the table `holds` reads (a replay tracks membership itself); the
   * table is built when the slice is delivered. A bucket filled this way answers `holds` only for slices narrow
   * enough to scan, so its caller does not ask.
   */
  void add_checked(const BarEvent& event) {
    if (slices_.empty()) {
      period_end_ = event.period_end_;
    }
    for (auto& slice : slices_) {
      if (slice.interval_ == event.interval_) {
        slice.bars_.push_back(event);
        return;
      }
    }
    BarSlice slice;
    slice.period_end_ = event.period_end_;
    slice.interval_ = event.interval_;
    slice.bars_.push_back(event);
    slices_.push_back(std::move(slice));
  }

  /** Adds a bar; the caller has checked `holds` and that its period end matches a non-empty bucket. */
  void add(const BarEvent& event) {
    if (slices_.empty()) {
      period_end_ = event.period_end_;
    }
    for (auto& slice : slices_) {
      if (slice.interval_ == event.interval_) {
        slice.bars_.push_back(event);
        // If the table cannot grow, the bar comes out again, so the two never disagree.
        try {
          if (slice.bars_.size() == id_detail::scan_limit + 1) {
            widen(slice);
          } else if (slice.bars_.size() > id_detail::scan_limit) {
            if (auto* entry = wide(slice.interval_)) {
              entry->table_.insert(event.instrument_, slice.bars_.size() - 1, ids_of(slice));
              entry->count_ = slice.bars_.size();
            }
          }
        } catch (...) {
          slice.bars_.pop_back();
          throw;
        }
        return;
      }
    }
    BarSlice slice;
    slice.period_end_ = event.period_end_;
    slice.interval_ = event.interval_;
    slice.bars_.push_back(event);
    slices_.push_back(std::move(slice));
  }

  /** Takes the first slice out; the bucket must not be empty. */
  BarSlice take_first() {
    // Moved out first, since a move does not carry the table (`SliceIndex`); the bars keep their storage.
    BarSlice slice = std::move(slices_.front());
    hand_index_to(slice);
    slices_.erase(slices_.begin());
    return slice;
  }

  /** Takes the slices out, leaving the bucket empty. */
  std::vector<BarSlice> take() {
    for (auto& slice : slices_) {
      hand_index_to(slice);
    }
    std::vector<BarSlice> slices = std::move(slices_);
    slices_.clear();
    return slices;
  }

  /** Drops every bar held. */
  void clear() noexcept {
    slices_.clear();
  }

private:
  // An interval's table, which describes that interval's slice only while the slice holds more than
  // `id_detail::scan_limit` bars: `widen` refills it when a slice passes that size and `add` extends it after,
  // and nothing reads it while the slice is narrower. It outlives the slice, so the next wide slice of the
  // interval reuses its storage; a bucket that never holds a wide slice has none.
  struct Wide {
    BarInterval interval_;
    id_detail::PositionTable table_;
    // How many of the slice's bars the table holds: all of them after `add` or `widen`, fewer after
    // `add_checked`.
    std::size_t count_{0};
  };

  const Wide* wide(BarInterval interval) const noexcept {
    for (const auto& entry : wide_) {
      if (entry.interval_ == interval) {
        return &entry;
      }
    }
    return nullptr;
  }

  Wide* wide(BarInterval interval) noexcept {
    for (auto& entry : wide_) {
      if (entry.interval_ == interval) {
        return &entry;
      }
    }
    return nullptr;
  }

  // Moves the table of a wide slice into it, with the bars it describes, so `BarSlice::find` can use it after
  // the slice is delivered. Moving a slice keeps its bars' storage, so the table stays valid for it; the bucket's
  // own table is rebuilt (`widen`) when a later period's slice grows wide again.
  void hand_index_to(BarSlice& slice) noexcept {
    if (slice.bars_.size() <= id_detail::scan_limit) {
      return;
    }
    // Built now if `add_checked` left it unbuilt (or behind); a failed allocation only leaves the slice scanned.
    const auto* built = wide(slice.interval_);
    if (built == nullptr || built->count_ != slice.bars_.size() || built->table_.empty()) {
      try {
        widen(slice);
      } catch (...) {
        return;
      }
    }
    if (auto* entry = wide(slice.interval_)) {
      slice.index_.table_ = std::move(entry->table_);
      entry->table_.reset();
      entry->count_ = 0;
      slice.index_.built_over_ = slice.bars_.data();
      slice.index_.count_ = slice.bars_.size();
    }
  }

  // Refills the interval's table from its slice, which has just passed `id_detail::scan_limit` bars (or is being
  // delivered). On a failure the table is left empty, and the caller takes the bar back out or scans, so nothing
  // reads it.
  void widen(const BarSlice& slice) {
    Wide* entry = wide(slice.interval_);
    if (entry == nullptr) {
      wide_.push_back(Wide{slice.interval_, {}});
      entry = &wide_.back();
    }
    entry->table_.reset();
    entry->count_ = 0;
    try {
      for (std::size_t at = 0; at < slice.bars_.size(); ++at) {
        entry->table_.insert(slice.bars_[at].instrument_, at, ids_of(slice));
      }
    } catch (...) {
      entry->table_.reset();
      throw;
    }
    entry->count_ = slice.bars_.size();
  }

  std::chrono::system_clock::time_point period_end_{};
  std::vector<BarSlice> slices_;
  // At most one entry per interval that has had a wide slice.
  std::vector<Wide> wide_;
};

} // namespace slice_detail
/// \endcond

/** @brief A quote the runner has just read, delivered to `on_quote`. */
struct QuoteEvent {
  /** @brief The quote, as the broker reported it. */
  QuoteSnapshot quote_;
};

/** @brief A book the runner has just taken from a stream, or a replay was given, delivered to `on_depth`. */
struct DepthEvent {
  /** @brief The instrument subscribed, the key `ctx.depth` finds the book under; its venue may differ from the book's. */
  InstrumentId instrument_;
  /** @brief The whole book, replacing the last one for `instrument_`. */
  DepthSnapshot book_;
};

/**
 * @brief A record of data from outside the broker, delivered to `on_data`.
 *
 * What the record holds is the strategy's own type: its source, the instrument it is about, the date it
 * describes and its values are whatever the strategy decides to use. The library reads only when the record
 * became known, to order it with the bars and to date what the strategy decides on it.
 *
 * @tparam T The record type, the strategy's `data_type`.
 */
template <typename T>
struct DataEvent {
  /**
   * @brief When the record became known: the earliest moment a strategy may see it, as `BarEvent::period_end_`
   *   is for a bar.
   *
   * In a backtest it is the caller's statement of when the record was available; in a live run
   * (`runner::PollingLoop::set_data_poll`) it is when the loop received it, never earlier.
   */
  std::chrono::system_clock::time_point known_at_{};
  /** @brief The record. */
  T record_;
};

/**
 * @brief One execution of an order the strategy placed, delivered to `on_fill`.
 *
 * Each execution is its own event, so a partial fill arrives as several; `quantity_` is this
 * execution's quantity, and the order's running total is in the portfolio. `order_id_` names the
 * order that traded: by the broker's id where the source states one, and in a `Backtester` by the
 * id the replay issued the order, the one its `on_order_update` events carry. A replay's fill can
 * come with no update at all (an order placed and filled between two observations), so the id
 * joins a fill to its order, not necessarily to an update. A replay's ids are its own: another
 * replay restarts them, so a chained result (`backtest::chain_results`) can repeat one across
 * folds. A fill from `backtest::NextBarFillModel::decide` called directly has none, and live,
 * `on_fill` does not fire (`Runner::on_fill_never_fires`). Look orders up in `ctx.portfolio()`.
 *
 * @warning A backtest delivers fills, but the shipped live loop never does: no broker inquiry
 *   produces a `Fill`. A strategy that reacts to fills in `on_fill` (for example, to set a stop)
 *   does nothing live. Live, executions show up through `on_order_update` and the portfolio.
 */
struct Fill {
  /** @brief The id of the order that traded: the broker's, or in a backtest the replay's. */
  std::string order_id_;
  /** @brief The instrument traded. */
  InstrumentId instrument_;
  /** @brief The side of the order. */
  OrderSide side_{OrderSide::BUY};
  /** @brief The quantity of this execution, not the order's running total. */
  Decimal64 quantity_;
  /** @brief The execution price. */
  Decimal64 price_;
  /** @brief The tag of the intent that produced the order. */
  std::string tag_;
  /** @brief When the execution happened. */
  std::chrono::system_clock::time_point at_{};
};

} // namespace strategy
} // namespace algotradelib
