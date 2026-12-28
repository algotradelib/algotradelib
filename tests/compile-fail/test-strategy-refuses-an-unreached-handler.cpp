// expect: no matching (member )?function for call to[^\n]*on_quote
#include <algotradelib/strategy>

using namespace algotradelib;

struct Probe {
  template <class Ctx>
  void on_bar(Ctx&, const strategy::BarEvent&) {}
  template <class Ctx>
  void on_quote(Ctx&, const strategy::BarEvent&) {} // the wrong event
};

ATL_ASSERT_STRATEGY(Probe, strategy::MinimalContext);
