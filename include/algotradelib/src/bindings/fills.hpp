#pragma once

#include "./series.hpp"

#include <algotradelib/backtest>

#include <stdexcept>
#include <string>

namespace algotradelib {
namespace bindings {

/**
 * @brief Reads `Settings::fill`.
 * @param text `next-open`, `decision-close` or `next-close`.
 * @return The price a market order fills at.
 * @throws std::invalid_argument for any other text.
 */
inline atl::backtest::MarketPrice parse_fill(const std::string& text) {
  if (text == "next-open") {
    return atl::backtest::MarketPrice::NEXT_OPEN;
  }
  if (text == "decision-close") {
    return atl::backtest::MarketPrice::DECISION_CLOSE;
  }
  if (text == "next-close") {
    return atl::backtest::MarketPrice::NEXT_CLOSE;
  }
  throw std::invalid_argument("unknown fill '" + text + "' (next-open, decision-close, next-close)");
}

/**
 * @brief Makes the fill model of a replay or a mock market.
 * @param settings The costs, the fill rule and the market, whose country the sell tax is for.
 * @return The model.
 * @throws std::invalid_argument for a setting that cannot be read.
 */
inline atl::backtest::NextBarFillModel fill_model_of(const Settings& settings) {
  return atl::backtest::NextBarFillModel(
    atl::backtest::CommissionModel::of(
      atl::Decimal64::parse(settings.commission), atl::Decimal64::parse(settings.min_commission)
    ),
    atl::backtest::SlippageModel::of_ticks(settings.slippage_ticks)
  )
    .with_sell_tax(
      atl::backtest::SellTax{atl::Decimal64::parse(settings.sell_tax), market_of(settings).market_.country_}
    )
    .with_market_price(parse_fill(settings.fill));
}

} // namespace bindings
} // namespace algotradelib
