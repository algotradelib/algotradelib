#pragma once

#include "../../core/broker_traits.hpp"
#include "../../core/instrument.hpp"
#include "../../core/types.hpp"
#include "./crypto.hpp"
#include "./krx.hpp"
#include "./us.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace algotradelib {
namespace markets {

/** @brief A market a backtest or a mock run may be on, with the defaults of its instruments and its cash. */
struct Market {
  /** @brief Its word, such as `"kr"`. */
  std::string_view word_;
  /** @brief Its country, venue, currency and session. */
  BrokerMarket market_;
  /** @brief The kind of security its instruments are. */
  SecurityType type_;
  /** @brief The decimals of its default lot: 0 for a lot of 1, 8 for 0.00000001. */
  std::uint8_t lot_decimals_;
  /** @brief The default starting cash, in whole units of its currency. */
  std::int64_t cash_;
  /** @brief Returns the default price rule of its instruments. */
  PriceRule (*price_rule_)();

  /**
   * @brief Returns the default lot.
   * @return The smallest quantity an order changes by.
   */
  Decimal64 lot_size() const {
    return Decimal64(1, lot_decimals_);
  }

  /**
   * @brief Makes the reference data of a symbol on this market, with its default lot and price rule.
   * @param symbol The symbol, which is also the name.
   * @return The instrument; change `lot_size_` or `price_rule_` for other ones.
   */
  Instrument instrument(const std::string& symbol) const {
    Instrument made;
    made.id_ = InstrumentId{market_.country_, market_.venue_, symbol};
    made.name_ = symbol;
    made.type_ = type_;
    made.currency_ = Currency{market_.currency_};
    made.lot_size_ = lot_size();
    made.price_rule_ = price_rule_();
    return made;
  }
};

/**
 * @brief The markets: Korean shares in won, US shares in dollars, crypto in won and crypto in USDT.
 *
 * Only `kr` has a price grid. For US shares on the regulated one, set `us::equity_price_rule()` on the instrument.
 */
inline constexpr std::array<Market, 4> ALL{{
  {"kr", krx::MARKET, SecurityType::STOCK, 0, 100000000, &krx::equity_price_rule},
  {"us", us::MARKET, SecurityType::STOCK, 0, 100000, &PriceRule::unconstrained},
  {"crypto", crypto::KRW_MARKET, SecurityType::CRYPTO, 8, 100000000, &PriceRule::unconstrained},
  {"crypto-usdt", crypto::USDT_MARKET, SecurityType::CRYPTO, 8, 100000, &PriceRule::unconstrained},
}};

/**
 * @brief Finds a market by its word.
 * @param word `kr`, `us`, `crypto` or `crypto-usdt`.
 * @return The market, or `nullptr` for any other word.
 */
constexpr const Market* find(std::string_view word) noexcept {
  for (const auto& market : ALL) {
    if (market.word_ == word) {
      return &market;
    }
  }
  return nullptr;
}

} // namespace markets
} // namespace algotradelib
