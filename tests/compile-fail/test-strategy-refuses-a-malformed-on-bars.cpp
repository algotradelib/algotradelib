// expect: no matching (member )?function for call to[^\n]*on_bars
#include <algotradelib/strategy>

using namespace algotradelib;

struct MutableSlice {
  template <class Ctx>
  void on_bars(Ctx&, strategy::BarSlice&) {}
};

ATL_ASSERT_STRATEGY(MutableSlice, strategy::MinimalContext);
