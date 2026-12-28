// expect: error: enumeration value 'ADDED' not handled in switch
// The pattern requires an error: without -Werror=switch the same text is only a warning.
#include <string_view>

namespace probe {

enum class Probe {
  FIRST,
  SECOND,
  ADDED,
};

/** @brief Names every value but `ADDED`. */
constexpr std::string_view probe_name(Probe value) noexcept {
  switch (value) {
    case Probe::FIRST:
      return "first";
    case Probe::SECOND:
      return "second";
  }
  return "";
}

static_assert(probe_name(Probe::FIRST) == "first");

} // namespace probe
