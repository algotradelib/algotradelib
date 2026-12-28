// expect: no matching (member )?function for call to[^\n]*on_fill
#include <algotradelib/strategy>

using namespace algotradelib;

struct Probe {
  template <class Ctx>
  void on_bar(Ctx&, const strategy::BarEvent&) {}
  template <class Ctx>
  void on_fill(Ctx&, strategy::Fill&) {} // a non-const event
};

ATL_ASSERT_STRATEGY(Probe, strategy::MinimalContext);
