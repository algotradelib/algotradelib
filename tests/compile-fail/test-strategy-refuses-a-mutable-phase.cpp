// expect: no matching (member )?function for call to[^\n]*on_phase
#include <algotradelib/strategy>

using namespace algotradelib;

struct Probe {
  template <class Ctx>
  void on_bar(Ctx&, const strategy::BarEvent&) {}
  template <class Ctx>
  void on_phase(Ctx&, strategy::MarketPhase&) {} // the runner passes it const
};

ATL_ASSERT_STRATEGY(Probe, strategy::MinimalContext);
