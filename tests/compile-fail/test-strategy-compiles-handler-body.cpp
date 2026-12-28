// expect: no member named 'no_such_member'
// variants: 1 2 3 4 5 6 7 8 9
// Nothing feeds an event: only the assertion's check of every handler call reaches the body.
#include <algotradelib/strategy>

using namespace algotradelib;

struct Probe {
#if ATL_PROBE_VARIANT == 1
  template <class Ctx>
  void on_start(Ctx& ctx) {
    ctx.no_such_member();
  }
#elif ATL_PROBE_VARIANT == 2
  template <class Ctx>
  void on_stop(Ctx& ctx) {
    ctx.no_such_member();
  }
#elif ATL_PROBE_VARIANT == 3
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent&) {
    ctx.no_such_member();
  }
#elif ATL_PROBE_VARIANT == 4
  template <class Ctx>
  void on_quote(Ctx& ctx, const strategy::QuoteEvent&) {
    ctx.no_such_member();
  }
#elif ATL_PROBE_VARIANT == 5
  template <class Ctx>
  void on_fill(Ctx& ctx, const strategy::Fill&) {
    ctx.no_such_member();
  }
#elif ATL_PROBE_VARIANT == 6
  template <class Ctx>
  void on_order_update(Ctx& ctx, const OrderSnapshot&) {
    ctx.no_such_member();
  }
#elif ATL_PROBE_VARIANT == 7
  template <class Ctx>
  void on_phase(Ctx& ctx, const strategy::MarketPhase&) {
    ctx.no_such_member();
  }
#elif ATL_PROBE_VARIANT == 8
  template <class Ctx>
  void on_bars(Ctx& ctx, const strategy::BarSlice&) {
    ctx.no_such_member();
  }
#elif ATL_PROBE_VARIANT == 9
  using data_type = int;
  template <class Ctx>
  void on_data(Ctx& ctx, const strategy::DataEvent<int>&) {
    ctx.no_such_member();
  }
#endif
};

ATL_ASSERT_STRATEGY(Probe, strategy::MinimalContext);
