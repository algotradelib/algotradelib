// Every macro checked below arrived through <algotradelib/strategy>, the only header included.

#include <algotradelib/strategy>

#if defined(ATL_TRANSPORT_LAYER_PRESENT)
#error \
  "<algotradelib/strategy> reached the transport layer. A strategy performs no I/O: it receives \
events and emits intents, and the runner is the only component that holds a session. Move the \
include to the runner."
#endif

#if defined(ATL_BROKER_ADAPTER_PRESENT)
#error \
  "<algotradelib/strategy> reached a broker adapter. A strategy names no broker; it reaches a \
broker-specific feature through the context under a capability gate, never by including the \
adapter. Move the include to the runner."
#endif

#if defined(BOOST_ASIO_VERSION) || defined(BOOST_ASIO_HPP)
#error "<algotradelib/strategy> reached Boost.Asio. A strategy performs no I/O."
#endif

#if defined(BOOST_BEAST_VERSION)
#error "<algotradelib/strategy> reached Boost.Beast. A strategy speaks no HTTP or WebSocket."
#endif

#if defined(OPENSSL_VERSION_NUMBER) || defined(OPENSSL_VERSION_TEXT)
#error "<algotradelib/strategy> reached OpenSSL. A strategy establishes no TLS connection."
#endif

#if !defined(ATL_STRATEGY_SURFACE_PRESENT)
#error \
  "the strategy surface was not included, so the assertions in this file prove nothing. Check \
that <algotradelib/strategy> defines ATL_STRATEGY_SURFACE_PRESENT."
#endif

namespace {

/**
 * The surface is usable from here, which is the other half of the claim.
 *
 * Isolation is only worth having if what remains is enough to write a strategy with. This
 * compiles a handler that prices a limit order and submits it, using nothing but the strategy
 * headers.
 */
struct IsolatedStrategy {
  template <class Ctx>
  void on_bar(Ctx& ctx, const algotradelib::strategy::BarEvent& bar) {
    const auto reference = ctx.instrument(bar.instrument_);
    if (!reference) {
      return;
    }
    const auto limit =
      algotradelib::strategy::Price::rounded(bar.bar_.close_, reference->price_rule_, algotradelib::OrderSide::BUY);
    if (!limit) {
      return;
    }
    ctx.submit(
      algotradelib::strategy::OrderIntent::limit(
        bar.instrument_, algotradelib::OrderSide::BUY,
        algotradelib::strategy::SizeSpec::quantity(algotradelib::Decimal64::parse("1")), *limit
      )
        .with_tag("isolated")
    );
  }
};

} // namespace

ATL_ASSERT_STRATEGY(IsolatedStrategy, algotradelib::strategy::MinimalContext);
ATL_ASSERT_STRATEGY(IsolatedStrategy, algotradelib::strategy::FullContext);

int main() {
  return 0;
}
