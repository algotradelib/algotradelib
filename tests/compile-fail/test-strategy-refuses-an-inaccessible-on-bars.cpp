// expect: (private|inaccessible)
// variants: 1 2
#include <algotradelib/strategy>

using namespace algotradelib;

#if ATL_PROBE_VARIANT == 1
class Hidden {
  template <class Ctx>
  void on_bars(Ctx&, const strategy::BarSlice&) {}
};
#elif ATL_PROBE_VARIANT == 2
struct Base {
  template <class Ctx>
  void on_bars(Ctx&, const strategy::BarSlice&) {}
};
struct Hidden : private Base {};
#endif

ATL_ASSERT_STRATEGY(Hidden, strategy::MinimalContext);
