// Every macro checked below arrived through <algotradelib/runner>, the only header included.
// This does not show that libssl is off the link line: the package's one target carries it for every consumer.

#include <algotradelib/runner>

#if defined(ATL_TRANSPORT_LAYER_PRESENT)
#error \
  "<algotradelib/runner> reached the transport layer. A dry run holds no session and must link no \
TLS: that is what makes it impossible for a dry-run binary to place an order. LiveRunner belongs \
in <algotradelib/live>."
#endif

#if defined(ATL_BROKER_ADAPTER_PRESENT)
#error "<algotradelib/runner> reached a broker adapter. A dry run binds no broker."
#endif

#if defined(BOOST_ASIO_VERSION) || defined(BOOST_ASIO_HPP)
#error "<algotradelib/runner> reached Boost.Asio. A dry run performs no I/O."
#endif

#if defined(OPENSSL_VERSION_NUMBER) || defined(OPENSSL_VERSION_TEXT)
#error "<algotradelib/runner> reached OpenSSL. A dry run establishes no TLS connection."
#endif

// Eigen's Core includes Eigen/Version, which defines this.
#if defined(EIGEN_WORLD_VERSION)
#error "<algotradelib/runner> reached Eigen. The library's headers use their own dense types."
#endif

#if !defined(ATL_STRATEGY_SURFACE_PRESENT)
#error \
  "the strategy surface was not reached, so the assertions in this file prove nothing about a \
runner that can actually drive a strategy."
#endif

namespace {

/** A strategy the dry runner can drive, using nothing but the strategy surface. */
struct Flat {
  template <class Ctx>
  void on_bar(Ctx& ctx, const algotradelib::strategy::BarEvent& bar) {
    algotradelib::strategy::TargetPosition target;
    target.instrument_ = bar.instrument_;
    target.target_quantity_ = algotradelib::Decimal64::parse("0");
    ctx.submit(target);
  }
};

} // namespace

int main() {
  algotradelib::runner::DryRunner<Flat> runner;
  return runner.start().quiet() ? 0 : 1;
}
