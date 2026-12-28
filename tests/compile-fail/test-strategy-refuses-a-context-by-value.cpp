// expect: call to deleted constructor of[^\n]*ProbeContextT|use of deleted function[^\n]*ProbeContextT
#include <algotradelib/strategy>

using namespace algotradelib;

struct Probe {
  template <class Ctx>
  void on_bar(Ctx&, const strategy::BarEvent&) {}
  template <class Ctx>
  void on_fill(Ctx ctx, const strategy::Fill&) {
    ctx.submit(strategy::TargetPosition{});
  }
};

ATL_ASSERT_STRATEGY(Probe, strategy::MinimalContext);
