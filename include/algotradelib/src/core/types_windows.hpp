#pragma once

#include <ctime>

namespace algotradelib {
namespace core_detail {

/** @brief Splits a time into its UTC parts. */
inline void time_to_utc(const std::time_t& time, std::tm& parts) noexcept {
  gmtime_s(&parts, &time);
}

/** @brief The time of UTC parts, -1 for none; parts out of range are normalized. */
inline std::time_t utc_to_time(std::tm& parts) noexcept {
  return _mkgmtime(&parts);
}

} // namespace core_detail
} // namespace algotradelib
