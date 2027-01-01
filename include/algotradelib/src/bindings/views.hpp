#pragma once

#include "./series.hpp"

#include <algotradelib/analytics>
#include <algotradelib/strategy>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace algotradelib {
namespace bindings {

/** @brief Converts an instant. @param at The instant. @return ns since the epoch. */
inline std::int64_t to_ns(std::chrono::system_clock::time_point at) {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(at.time_since_epoch()).count();
}

/** @brief Converts a decimal. @param value The decimal. @return The nearest double. */
inline double to_double(const atl::Decimal64& value) {
  return atl::analytics::to_scalar(value);
}

/** @brief One bar as doubles. */
struct Bar {
  /** @brief The symbol. */
  std::string symbol;
  /** @brief The period end, ns since the epoch (UTC). */
  std::int64_t time{0};
  /** @brief The open; NaN where the source has none. */
  double open{NAN};
  /** @brief The high. */
  double high{0};
  /** @brief The low. */
  double low{0};
  /** @brief The close. */
  double close{0};
  /** @brief The volume. */
  double volume{0};

  /** @brief Writes `event` into this bar. @param event The bar as the library gives it. */
  void fill(const atl::strategy::BarEvent& event) {
    if (symbol != event.instrument_.symbol_) {
      symbol = event.instrument_.symbol_;
    }
    time = to_ns(event.period_end_);
    open = event.bar_.open_ ? to_double(*event.bar_.open_) : NAN;
    high = to_double(event.bar_.high_);
    low = to_double(event.bar_.low_);
    close = to_double(event.bar_.close_);
    volume = to_double(event.bar_.volume_);
  }
};

/**
 * @brief The running context, as a strategy of another language sees it.
 *
 * The library's context type is a template parameter of every handler; here it is erased behind function pointers that
 * `bind` sets. It is valid only during a handler call; outside one every method throws `std::logic_error`.
 * @tparam Package States `name`, the tag of every order.
 */
template <class Package>
class Context {
public:
  /**
   * @brief Makes an unbound context.
   * @param ids The run's symbols; they must outlive the context's last bound call.
   * @param currency The currency `cash` reads.
   */
  explicit Context(const std::unordered_map<std::string, atl::InstrumentId>* ids, atl::Currency currency)
  : ids_(ids), currency_(std::move(currency)) {}

  /** @brief Binds the context for one handler call. @param ctx The library's context. */
  template <class Ctx>
  void bind(Ctx& ctx) {
    ctx_ = &ctx;
    submit_ = [](void* p, const atl::InstrumentId& id, std::int64_t quantity) {
      atl::strategy::TargetPosition target;
      target.instrument_ = id;
      target.target_quantity_ = atl::Decimal64(quantity, 0);
      target.tag_ = Package::name;
      static_cast<Ctx*>(p)->submit(std::move(target));
    };
    order_ = [](void* p, atl::strategy::OrderIntent intent) {
      static_cast<Ctx*>(p)->submit(std::move(intent));
    };
    position_ = [](void* p, const atl::InstrumentId& id) {
      return static_cast<Ctx*>(p)->portfolio().net_quantity_of(id);
    };
    cash_ = [](void* p, const atl::Currency& currency) {
      return static_cast<Ctx*>(p)->portfolio().cash_in(currency);
    };
    instrument_ = [](void* p, const atl::InstrumentId& id) {
      return static_cast<Ctx*>(p)->find_instrument(id);
    };
    now_ = to_ns(ctx.now());
  }

  /** @brief Ends the call, and forgets what it stated. */
  void unbind() noexcept {
    ctx_ = nullptr;
    targeted_.clear();
    ordered_.clear();
  }

  /** @brief Returns the run's clock. @return ns since the epoch (UTC). */
  std::int64_t now() const {
    require_bound();
    return now_;
  }

  /**
   * @brief Asks the runner to hold a quantity of a symbol; it sends what the difference needs.
   * @param symbol The symbol.
   * @param quantity The quantity; below zero is a short.
   * @throws std::invalid_argument for an unknown symbol, or one this call already bought or sold.
   */
  void target(const std::string& symbol, std::int64_t quantity) {
    require_bound();
    const auto& id = id_of(symbol);
    refuse_mixed(ordered_, id);
    targeted_.push_back(&id);
    submit_(ctx_, id, quantity);
  }

  /**
   * @brief Submits one day order: at the market, or at `limit` put on the instrument's grid (a buy down, a sell up).
   * @param side Buy or sell.
   * @param symbol The symbol.
   * @param quantity The quantity, above 0.
   * @param limit The limit; none: a market order.
   * @throws std::invalid_argument before anything is recorded.
   */
  void order(atl::OrderSide side, const std::string& symbol, std::int64_t quantity, std::optional<double> limit) {
    require_bound();
    const auto& id = id_of(symbol);
    if (quantity <= 0) {
      throw std::invalid_argument("quantity is above 0");
    }
    const auto* instrument = limit ? instrument_(ctx_, id) : nullptr;
    if (limit && instrument == nullptr) {
      throw std::invalid_argument(symbol + " has no reference data");
    }
    const auto size = atl::strategy::SizeSpec::quantity(atl::Decimal64(quantity, 0));
    auto intent = limit ?
      atl::strategy::OrderIntent::limit(id, side, size, limit_price(*limit, side, instrument->price_rule_)) :
      atl::strategy::OrderIntent::market(id, side, size);
    refuse_mixed(targeted_, id);
    ordered_.push_back(&id);
    order_(ctx_, intent.with_tag(Package::name));
  }

  /**
   * @brief Returns the net quantity held.
   * @param symbol The symbol.
   * @return The quantity, negative for a short.
   * @throws std::overflow_error if the sum does not fit: never read that as flat.
   */
  double position(const std::string& symbol) const {
    require_bound();
    const auto held = position_(ctx_, id_of(symbol));
    if (!held) {
      throw std::overflow_error("the position of " + symbol + " overflowed");
    }
    return to_double(*held);
  }

  /** @brief Returns the cash in the run's currency. @return The cash, or none if none is recorded. */
  std::optional<double> cash() const {
    require_bound();
    const auto amount = cash_(ctx_, currency_);
    if (!amount) {
      return std::nullopt;
    }
    return to_double(*amount);
  }

private:
  /** @brief Throws outside a handler call. */
  void require_bound() const {
    if (ctx_ == nullptr) {
      throw std::logic_error("ctx is valid only inside a strategy handler");
    }
  }

  /** @brief Finds a symbol's id. */
  const atl::InstrumentId& id_of(const std::string& symbol) const {
    const auto found = ids_->find(symbol);
    if (found == ids_->end()) {
      throw std::invalid_argument("unknown symbol: " + symbol);
    }
    return found->second;
  }

  /** @brief Puts a limit on a price rule's grid. */
  static atl::strategy::Price limit_price(double limit, atl::OrderSide side, const atl::PriceRule& rule) {
    if (!std::isfinite(limit) || limit <= 0) {
      throw std::invalid_argument("limit is a finite price above 0");
    }
    // A rule without bands takes any price.
    std::uint8_t scale = rule.bands_.empty() ? 8 : 0;
    for (const auto& band : rule.bands_) {
      scale =
        std::max({scale, atl::decimal_normalized(band.from_).scale(), atl::decimal_normalized(band.tick_).scale()});
    }
    const auto rounded =
      rule.grid_known() ? atl::analytics::round_scalar_to_tick(limit, rule, side, scale) : std::nullopt;
    const auto price = rounded ? atl::strategy::Price::checked(*rounded, rule) : std::nullopt;
    if (!price || price->value().coefficient() <= 0) {
      throw std::invalid_argument("limit is not a price above 0 on the tick grid");
    }
    return *price;
  }

  /** @brief Refuses a symbol with both a target and an order in one call. */
  static void refuse_mixed(const std::vector<const atl::InstrumentId*>& stated, const atl::InstrumentId& id) {
    if (std::find(stated.begin(), stated.end(), &id) != stated.end()) {
      throw std::invalid_argument(id.symbol_ + " has both a target and a buy or sell in this call");
    }
  }

  /** @brief The run's symbols. */
  const std::unordered_map<std::string, atl::InstrumentId>* ids_;
  /** @brief The currency `cash` reads. */
  atl::Currency currency_;
  /** @brief The library's context during a call, else null. */
  void* ctx_{nullptr};
  /** @brief The symbols this call gave a target, each by its address in `ids_`. */
  std::vector<const atl::InstrumentId*> targeted_;
  /** @brief The symbols this call bought or sold, each by its address in `ids_`. */
  std::vector<const atl::InstrumentId*> ordered_;
  /** @brief Submits a target. */
  void (*submit_)(void*, const atl::InstrumentId&, std::int64_t){nullptr};
  /** @brief Submits an order. */
  void (*order_)(void*, atl::strategy::OrderIntent){nullptr};
  /** @brief Reads a position. */
  std::optional<atl::Decimal64> (*position_)(void*, const atl::InstrumentId&){nullptr};
  /** @brief Reads the cash. */
  std::optional<atl::Decimal64> (*cash_)(void*, const atl::Currency&){nullptr};
  /** @brief Finds reference data. */
  const atl::Instrument* (*instrument_)(void*, const atl::InstrumentId&){nullptr};
  /** @brief The clock at the last `bind`. */
  std::int64_t now_{0};
};

} // namespace bindings
} // namespace algotradelib
