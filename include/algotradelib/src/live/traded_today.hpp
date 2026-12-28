#pragma once

#include "../core/calendar.hpp"
#include "../core/instrument.hpp"
#include "../core/market_data.hpp"
#include "../core/types.hpp"
#include "../strategy/event.hpp"

#include <chrono>
#include <cstddef>
#include <functional>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace algotradelib {
namespace live {

/**
 * @brief A market-data session for a broker without a trading calendar (Kiwoom): its calendar holds today, open, once
 *   one of the first instruments has a daily bar dated today with volume, read at or after the window's open.
 *
 * Before that proof the calendar holds no day, so the phase stays `UNKNOWN`; a failed read proves nothing.
 * A proof is kept for the day with no further request. Every other call is forwarded.
 * The caller reads the calendar every minute (`PollSchedule::calendar_`; the default is six hours) and permits only
 * `MarketPhase::OPEN`.
 * @tparam Session The broker's blocking session.
 */
template <typename Session>
class TradedToday {
public:
  /** @brief The broker's capabilities, with a calendar that states no session hours. */
  struct Caps : Session::Caps {
    /** @brief `true`: today, once proven. */
    static constexpr bool has_calendar = true;
    /** @brief `false`: never another day. */
    static constexpr bool has_calendar_range = false;
    /** @brief `false`: the session window gives the phase. */
    static constexpr bool has_calendar_sessions = false;
  };
  /** @brief The broker tag. */
  using BrokerTag = typename Session::BrokerTag;
  /** @brief The broker's traits. */
  using Traits = typename Session::Traits;
  /** @brief An order reference. */
  using Ref = typename Session::Ref;
  /** @brief How many of the instruments are read for the proof, in order. */
  static constexpr std::size_t PROBES = 3;

  /**
   * @brief Returns the broker's name.
   * @return The name.
   */
  static constexpr std::string_view broker_name() {
    return Session::broker_name();
  }

  /**
   * @brief Wraps a session.
   * @param session The broker's session; borrowed, and must outlive this.
   * @param country The calendar's country.
   * @param window The market's session window.
   * @param instruments The instruments; the first `PROBES` are read.
   * @param now The clock.
   */
  TradedToday(
    Session& session, Country country, strategy::SessionWindow window, std::vector<InstrumentId> instruments,
    std::function<std::chrono::system_clock::time_point()> now =
      [] {
        return std::chrono::system_clock::now();
      }
  )
  : session_(&session),
    country_(country),
    window_(std::move(window)),
    instruments_(std::move(instruments)),
    now_(std::move(now)) {}

  /**
   * @brief Returns today, open, once proven; otherwise, and for another country, a calendar with no day.
   * @param country The market.
   * @return The calendar; never an error.
   */
  Result<TradingCalendar> calendar(Country country, std::optional<Date> /*from*/ = std::nullopt) {
    TradingCalendar calendar;
    calendar.country_ = country;
    calendar.received_at_ = now_();
    const auto at = calendar.received_at_;
    if (country != country_ || at < window_.opens_at(at)) {
      return Result<TradingCalendar>(std::move(calendar));
    }
    const auto today = window_.local_date(at);
    if (!proven_ || !(*proven_ == today)) {
      proven_.reset();
      for (std::size_t i = 0; i < instruments_.size() && i < PROBES && !proven_; ++i) {
        BarQuery query;
        query.instrument_ = instruments_[i];
        query.interval_ = BarInterval{1, BarUnit::DAY};
        query.count_ = 1;
        const auto series = session_->bars(std::move(query));
        if (series && traded_on(series.value(), today)) {
          proven_ = today;
        }
      }
    }
    if (proven_) {
      TradingDay day;
      day.date_ = today;
      day.open_ = true;
      calendar.days_.push_back(day);
    }
    return Result<TradingCalendar>(std::move(calendar));
  }

  /** @brief Forwarded. @param instrument The instrument. @return The answer. */
  auto quote(InstrumentId instrument) {
    return session_->quote(std::move(instrument));
  }
  /** @brief Forwarded. @param subject The instrument. @return The answer. */
  auto instrument(InstrumentId subject) {
    return session_->instrument(std::move(subject));
  }
  /** @brief Forwarded. @param instrument The instrument. @return The answer. */
  auto price_limits(InstrumentId instrument) {
    return session_->price_limits(std::move(instrument));
  }
  /** @brief Forwarded. @param query The query. @return The answer. */
  auto bars(BarQuery query) {
    return session_->bars(std::move(query));
  }

private:
  /** @brief Whether the newest daily bar is dated `today` and has volume. */
  bool traded_on(const BarSeries& series, const Date& today) const {
    if (series.bars_.empty() || !decimal_less(Decimal64(0, 0), series.bars_.back().volume_)) {
      return false;
    }
    // A bar stamped at its end belongs to the instant before.
    const auto stamp = series.stamp_ == BarStamp::OPEN ?
      series.bars_.back().timestamp_ :
      series.bars_.back().timestamp_ - std::chrono::system_clock::duration(1);
    return window_.local_date(stamp) == today;
  }

  Session* session_;
  Country country_;
  strategy::SessionWindow window_;
  std::vector<InstrumentId> instruments_;
  std::function<std::chrono::system_clock::time_point()> now_;
  std::optional<Date> proven_;
};

/**
 * @brief Whether a market-data session proves its trading day from the day's trades (`TradedToday`), so its calendar is
 *   read every minute and may hold no day at the start.
 * @tparam Market The session type.
 */
template <typename Market>
struct ProvesTradingDay : std::false_type {};
/** @brief `TradedToday` does. */
template <typename Session>
struct ProvesTradingDay<TradedToday<Session>> : std::true_type {};

} // namespace live
} // namespace algotradelib
