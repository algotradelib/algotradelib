// expect: reads_bar_history must be a public `static constexpr bool`
// variants: 1 2 3 4 5 6 7 8
#include <algotradelib/runner>

using namespace algotradelib;

inline constexpr bool no = false;

struct PolicyProxy {
  constexpr operator bool() const {
    return false;
  }
  constexpr const bool* operator&() const {
    return nullptr;
  }
};

struct Probe {
#if ATL_PROBE_VARIANT == 1 || ATL_PROBE_VARIANT == 8
  static constexpr int reads_bar_history = 0;
#elif ATL_PROBE_VARIANT == 2
  const bool reads_bar_history = false;
#elif ATL_PROBE_VARIANT == 3
private:
  static constexpr bool reads_bar_history = false;

public:
#elif ATL_PROBE_VARIANT == 4
  static constexpr bool reads_bar_history() {
    return false;
  }
#elif ATL_PROBE_VARIANT == 5
  static bool reads_bar_history;
#elif ATL_PROBE_VARIANT == 6
  static constexpr const bool& reads_bar_history = no;
#elif ATL_PROBE_VARIANT == 7
  static constexpr PolicyProxy reads_bar_history{};
#endif
  template <class Ctx>
  void on_bar(Ctx&, const strategy::BarEvent&) {}
};

#if ATL_PROBE_VARIANT == 8
bool records() {
  return runner::DryRunner<Probe>::records_bar_history;
}
#else
ATL_ASSERT_STRATEGY(Probe, strategy::MinimalContext);
#endif
