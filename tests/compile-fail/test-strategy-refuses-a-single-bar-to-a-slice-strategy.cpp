// expect: this strategy declares on_bars, so its bars are delivered in slices
// variants: 1 2 3
#include <algotradelib/runner>

using namespace algotradelib;

struct SliceOnly {
  template <class Ctx>
  void on_bars(Ctx&, const strategy::BarSlice&) {}
};

void feeds_one_bar(const strategy::BarEvent& bar) {
  runner::DryRunner<SliceOnly> dry;
#if ATL_PROBE_VARIANT == 1
  SliceOnly strategy;
  runner::dispatch::bar(strategy, dry.context(), bar);
#elif ATL_PROBE_VARIANT == 2
  dry.feed(bar);
#elif ATL_PROBE_VARIANT == 3
  dry.feed_warmup(bar);
#endif
}
