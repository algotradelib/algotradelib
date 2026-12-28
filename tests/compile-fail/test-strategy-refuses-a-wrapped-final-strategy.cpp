// expect: a final strategy cannot be checked for a handler the runner would skip
#include <algotradelib/runner>

using namespace algotradelib;

struct Inner final {
  template <class Ctx>
  void on_bar(Ctx&, const strategy::BarEvent&) {}
};

struct Outer {
  Inner inner_;
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    runner::dispatch::bar(inner_, ctx, bar);
  }
};

ATL_ASSERT_STRATEGY(Outer, strategy::MinimalContext);
