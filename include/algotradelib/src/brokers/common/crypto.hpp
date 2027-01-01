#pragma once

#include "../../core/broker_traits.hpp"
#include "../../core/instrument.hpp"

namespace algotradelib {
namespace crypto {

/** @brief Crypto in won, day and night; each day is a UTC day, and the broker is the venue. */
inline constexpr BrokerMarket KRW_MARKET{Country::KR, Venue::UNSPECIFIED, Venue::UNSPECIFIED, "KRW"};

/** @brief Crypto in USDT, day and night; each day is a UTC day, and the broker is the venue. */
inline constexpr BrokerMarket USDT_MARKET{Country::KR, Venue::UNSPECIFIED, Venue::UNSPECIFIED, "USDT"};

} // namespace crypto
} // namespace algotradelib
