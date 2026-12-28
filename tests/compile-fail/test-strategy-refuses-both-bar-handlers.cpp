// expect: declares on_bar or on_bars, not both
#include <algotradelib/strategy>

using namespace algotradelib;

struct Both {
  template <class Ctx>
  void on_bar(Ctx&, const strategy::BarEvent&) {}
  template <class Ctx>
  void on_bars(Ctx&, const strategy::BarSlice&) {}
};

ATL_ASSERT_STRATEGY(Both, strategy::MinimalContext);
