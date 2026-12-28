// expect: call to deleted constructor of[^\n]*Context<|use of deleted function[^\n]*Context<
#include <algotradelib/runner>

using namespace algotradelib;

struct Probe {
  template <class Ctx>
  void on_bar(Ctx&, const strategy::BarEvent&) {}
  template <class Ctx>
  void on_fill(Ctx ctx, const strategy::Fill&) {
    ctx.submit(strategy::TargetPosition{});
  }
};

using RunnerContext = runner::Context<strategy::ProbeBroker, strategy::NoCaps>;
ATL_ASSERT_STRATEGY(Probe, RunnerContext);
