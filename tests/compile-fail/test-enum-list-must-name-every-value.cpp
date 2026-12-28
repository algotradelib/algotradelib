// expect: probe_values must list every Probe
#include <algotradelib/core>

#include <array>
#include <string_view>

namespace probe {

enum class Probe {
  FIRST,
  SECOND,
  ADDED,
};

/** @brief Names every value, as the switch flag requires. */
constexpr std::string_view probe_name(Probe value) noexcept {
  switch (value) {
    case Probe::FIRST:
      return "first";
    case Probe::SECOND:
      return "second";
    case Probe::ADDED:
      return "added";
  }
  return "";
}

/** @brief The list, without `ADDED`. */
inline constexpr std::array<Probe, 2> probe_values{Probe::FIRST, Probe::SECOND};

static_assert(
  algotradelib::lists_every_value(
    probe_values,
    [](Probe value) {
      return !probe_name(value).empty();
    }
  ),
  "probe_values must list every Probe"
);

} // namespace probe
