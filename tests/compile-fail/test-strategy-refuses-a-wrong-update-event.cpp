// expect: no matching (member )?function for call to[^\n]*on_order_update
#include <algotradelib/strategy>

using namespace algotradelib;

struct Probe {
  template <class Ctx>
  void on_bar(Ctx&, const strategy::BarEvent&) {}
  template <class Ctx>
  void on_order_update(Ctx&, const strategy::QuoteEvent&) {} // the wrong event
};

ATL_ASSERT_STRATEGY(Probe, strategy::MinimalContext);
