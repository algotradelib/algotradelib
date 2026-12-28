// expect: a strategy context must not be copyable
// The copy constructor takes a mutable reference, so `std::is_copy_constructible` says no though a copy is possible.
#include <algotradelib/strategy>

using namespace algotradelib;

struct MutableCopyContext {
  int submitted = 0;
  MutableCopyContext() = default;
  MutableCopyContext(MutableCopyContext& other) : submitted(other.submitted) {}
  void submit(strategy::TargetPosition) {
    ++submitted;
  }
};

struct Probe {
  template <class Ctx>
  void on_bar(Ctx ctx, const strategy::BarEvent&) {
    ctx.submit(strategy::TargetPosition{});
  }
};

ATL_ASSERT_STRATEGY(Probe, MutableCopyContext);
