#pragma once

#include "./series.hpp"

#include "../backtest/cost.hpp"
#include "../backtest/fill.hpp"
#include "../core/types.hpp"

#include <stdexcept>
#include <string>

namespace algotradelib {
namespace bindings {

/**
 * @brief Reads `Settings::fill_`.
 * @param text `next-open`, `decision-close` or `next-close`.
 * @return The price a market order fills at.
 * @throws std::invalid_argument for any other text.
 */
inline backtest::MarketPrice parse_fill(const std::string& text) {
  if (text == "next-open") {
    return backtest::MarketPrice::NEXT_OPEN;
  }
  if (text == "decision-close") {
    return backtest::MarketPrice::DECISION_CLOSE;
  }
  if (text == "next-close") {
    return backtest::MarketPrice::NEXT_CLOSE;
  }
  throw std::invalid_argument("unknown fill '" + text + "' (next-open, decision-close, next-close)");
}

/**
 * @brief Makes the fill model of a replay or a mock market.
 * @param settings The costs, the fill rule and the market, whose country the sell tax is for.
 * @return The model.
 * @throws std::invalid_argument for a setting that cannot be read.
 */
inline backtest::NextBarFillModel fill_model_of(const Settings& settings) {
  return backtest::NextBarFillModel(
    backtest::CommissionModel::of(Decimal64::parse(settings.commission_), Decimal64::parse(settings.min_commission_)),
    backtest::SlippageModel::of_ticks(settings.slippage_ticks_)
  )
    .with_sell_tax(backtest::SellTax{Decimal64::parse(settings.sell_tax_), market_of(settings).market_.country_})
    .with_market_price(parse_fill(settings.fill_));
}

} // namespace bindings
} // namespace algotradelib
