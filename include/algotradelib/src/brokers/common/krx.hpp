#pragma once

#include "../../core/instrument.hpp"

#include <chrono>
#include <cstdint>
#include <ratio>
#include <type_traits>
#include <utility>

namespace algotradelib {
namespace krx {

namespace krx_detail {

template <typename Config, typename = void>
struct HasTape : std::false_type {};
template <typename Config>
struct HasTape<Config, std::void_t<decltype(std::declval<Config&>().market_tape_)>> : std::true_type {};

} // namespace krx_detail

/**
 * @brief Sets a broker's config to read prices from KRX alone, where it has the choice (`market_tape_`).
 * @param config The config; one without the choice is left as it is.
 */
template <typename Config>
void use_krx_tape(Config& config) {
  if constexpr (krx_detail::HasTape<Config>::value) {
    config.market_tape_ = decltype(config.market_tape_)::KRX;
  } else {
    static_cast<void>(config);
  }
}

/**
 * @brief Returns the KRX stock tick table (January 2023 revision).
 * @return The rule.
 */
inline PriceRule equity_price_rule() {
  PriceRule rule;
  rule.kind_ = PriceRule::Kind::STATED;
  rule.source_ = "KRX cash equity tick table, 2023-01 revision (library-maintained)";
  rule.bands_ = {
    TickBand{Decimal64::parse("0"), Decimal64::parse("1")},
    TickBand{Decimal64::parse("2000"), Decimal64::parse("5")},
    TickBand{Decimal64::parse("5000"), Decimal64::parse("10")},
    TickBand{Decimal64::parse("20000"), Decimal64::parse("50")},
    TickBand{Decimal64::parse("50000"), Decimal64::parse("100")},
    TickBand{Decimal64::parse("200000"), Decimal64::parse("500")},
    TickBand{Decimal64::parse("500000"), Decimal64::parse("1000")},
  };
  return rule;
}

/**
 * @brief Returns the KRX tick table for ETFs and ETNs (December 2023 revision).
 * @return The rule.
 */
inline PriceRule fund_price_rule() {
  PriceRule rule;
  rule.kind_ = PriceRule::Kind::STATED;
  rule.source_ = "KRX ETF and ETN tick table, 2023-12 revision (library-maintained)";
  rule.bands_ = {
    TickBand{Decimal64::parse("0"), Decimal64::parse("1")},
    TickBand{Decimal64::parse("2000"), Decimal64::parse("5")},
  };
  return rule;
}

/**
 * @brief Returns the KRX price grid for a kind of security listed on KRX.
 *
 * Stocks, foreign stocks, depositary receipts, infrastructure funds and REITs get the stock table, and ETFs and ETNs the ETF and ETN table.
 * Foreign ETFs, warrants and unknown types get an `UNKNOWN` rule.
 *
 * @param type The security type.
 * @return The rule.
 */
inline PriceRule price_rule_for(SecurityType type) {
  switch (type) {
    case SecurityType::STOCK:
    case SecurityType::FOREIGN_STOCK:
    case SecurityType::DEPOSITARY_RECEIPT:
    case SecurityType::INFRASTRUCTURE_FUND:
    case SecurityType::REIT:
      return equity_price_rule();
    case SecurityType::ETF:
    case SecurityType::ETN:
      return fund_price_rule();
    case SecurityType::FOREIGN_ETF:
      return PriceRule::unknown("no price grid is confirmed for this foreign ETF class");
    case SecurityType::STOCK_WARRANT:
    case SecurityType::CRYPTO:
    case SecurityType::UNKNOWN:
      break;
  }
  return PriceRule::unknown("no KRX price grid is known for this security type");
}

/**
 * @brief Returns whether an instant falls inside KRX's opening or closing call window, 08:30-09:02:30 or
 *   15:20-15:32:30 KST, each end exclusive, on any day.
 *
 * The windows run past the regular 09:00 and 15:30 to the cutoffs of the stated regular-session extensions.
 * A VI during a periodic call adds two minutes (KRX's Guide to Trading in the Korean Stock Market, p. 3), and Random End up to 30 s (KRX's opening-price page, and the KOSPI and KOSDAQ market rules).
 * An intraday VI, a circuit breaker's reopening call and a shifted schedule are not covered.
 *
 * @param at The instant.
 * @return `true` inside a window.
 */
inline bool in_auction_window(std::chrono::system_clock::time_point at) {
  using namespace std::chrono;
  // KST is UTC+9 all year.
  const auto local = at.time_since_epoch() + duration_cast<system_clock::duration>(hours(9));
  const auto into = local - std::chrono::floor<duration<std::int64_t, std::ratio<86400>>>(local);
  const auto opening = hours(8) + minutes(30);
  const auto opening_end = hours(9) + minutes(2) + seconds(30);
  const auto closing = hours(15) + minutes(20);
  const auto closing_end = hours(15) + minutes(32) + seconds(30);
  return (into >= opening && into < opening_end) || (into >= closing && into < closing_end);
}

/**
 * @brief Returns the next start of KRX's opening or closing call window (08:30 or 15:20 KST) strictly after an
 *   instant, on any day, weekends and holidays included, which can only end a book's validity early.
 * @param at The instant.
 * @return The window's start.
 */
inline std::chrono::system_clock::time_point next_auction_start(std::chrono::system_clock::time_point at) {
  using namespace std::chrono;
  // KST is UTC+9 all year.
  const auto offset = duration_cast<system_clock::duration>(hours(9));
  const auto local = at.time_since_epoch() + offset;
  const system_clock::duration midnight = std::chrono::floor<duration<std::int64_t, std::ratio<86400>>>(local);
  for (const minutes start : {hours(8) + minutes(30), hours(15) + minutes(20)}) {
    const auto candidate = midnight + duration_cast<system_clock::duration>(start);
    if (candidate > local) {
      return system_clock::time_point(candidate - offset);
    }
  }
  return system_clock::time_point(
    midnight + duration_cast<system_clock::duration>(hours(24 + 8) + minutes(30)) - offset
  );
}

} // namespace krx
} // namespace algotradelib
