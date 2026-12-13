#pragma once

#include "./intent.hpp"

#include <optional>

namespace algotradelib {
namespace strategy {

/** @brief Why `OffsetPricing::limit` gave no price. */
enum class PricingRefusal {
  /** @brief It gave one. */
  NONE,
  /** @brief The basis price was not positive. */
  NO_BASIS_PRICE,
  /** @brief The instrument's price grid is unknown. */
  NO_PRICE_GRID,
  /** @brief The limit, or its rounding onto the grid, did not fit a decimal. */
  NOT_REPRESENTABLE,
  /** @brief The limit on the grid was not positive. */
  NOT_POSITIVE,
};

/** @brief A limit `basis × (1 ± offset)` put on the grid on the order's side: a buy rounded down, a sell up. */
class OffsetPricing {
public:
  /**
   * @brief Whether an offset is at least 0 and below 0.3.
   * @param offset The offset.
   * @return Whether it is.
   */
  static bool in_range(const Decimal64& offset) {
    return !decimal_less(offset, Decimal64(0, 0)) && decimal_less(offset, Decimal64(3, 1));
  }

  /**
   * @brief Makes the pricing.
   * @param offset The offset.
   * @return The pricing; none outside `in_range`, or when `1 ± offset` does not fit a decimal.
   */
  static std::optional<OffsetPricing> of(const Decimal64& offset) {
    const Decimal64 one(1, 0);
    const auto buy = decimal_add(one, offset);
    const auto sell = decimal_subtract(one, offset);
    if (!in_range(offset) || !buy || !sell) {
      return std::nullopt;
    }
    return OffsetPricing(*buy, *sell);
  }

  /**
   * @brief The side of an order that moves a position to a target.
   * @param net The net position.
   * @param target The target.
   * @return The side; none when they are equal.
   */
  static std::optional<OrderSide> side_of(const Decimal64& net, const Decimal64& target) {
    if (decimal_less(net, target)) {
      return OrderSide::BUY;
    }
    if (decimal_less(target, net)) {
      return OrderSide::SELL;
    }
    return std::nullopt;
  }

  /**
   * @brief Prices a limit.
   * @param side The order's side.
   * @param basis The price the offset applies to.
   * @param rule The instrument's price rule; null without reference data.
   * @param refusal Set to why there is no price, or `NONE`.
   * @return The price, or none.
   */
  std::optional<Price> limit(
    OrderSide side, const Decimal64& basis, const PriceRule* rule, PricingRefusal& refusal
  ) const {
    refusal = PricingRefusal::NONE;
    if (basis.coefficient() <= 0) {
      refusal = PricingRefusal::NO_BASIS_PRICE;
    } else if (rule == nullptr || !rule->grid_known()) {
      refusal = PricingRefusal::NO_PRICE_GRID;
    } else {
      const auto wanted = decimal_multiply(basis, side == OrderSide::BUY ? buy_ : sell_);
      auto price = wanted ? Price::rounded(*wanted, *rule, side) : std::nullopt;
      if (!price) {
        refusal = PricingRefusal::NOT_REPRESENTABLE;
      } else if (price->value().coefficient() <= 0) {
        refusal = PricingRefusal::NOT_POSITIVE;
      } else {
        return price;
      }
    }
    return std::nullopt;
  }

private:
  OffsetPricing(Decimal64 buy, Decimal64 sell) : buy_(buy), sell_(sell) {}

  Decimal64 buy_;
  Decimal64 sell_;
};

} // namespace strategy
} // namespace algotradelib
