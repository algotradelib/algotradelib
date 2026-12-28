// expect: lists_every_value checks a list of a scoped enum's values
#include <algotradelib/core>

#include <array>

namespace probe {

enum Plain {
  FIRST,
  SECOND,
};

inline constexpr std::array<Plain, 2> plain_values{FIRST, SECOND};

static_assert(algotradelib::lists_every_value(plain_values, [](Plain value) {
  return value == FIRST || value == SECOND;
}));

} // namespace probe
