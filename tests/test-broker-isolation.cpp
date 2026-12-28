// Every macro checked below arrived through <algotradelib/broker>, the only header included before the checks.

#include <algotradelib/broker>

#if defined(BOOST_BEAST_VERSION) || defined(BOOST_BEAST_CORE_DETAIL_CONFIG_HPP)
#error "<algotradelib/broker> reached Boost.Beast. The broker interface speaks no HTTP or WebSocket."
#endif

#if defined(OPENSSL_VERSION_NUMBER) || defined(OPENSSL_VERSION_TEXT)
#error "<algotradelib/broker> reached OpenSSL. The broker interface establishes no TLS connection."
#endif

#if defined(ATL_BROKER_ADAPTER_PRESENT)
#error "<algotradelib/broker> reached a broker adapter. Adapters include the interface, not the reverse."
#endif

#if !defined(ATL_ASSERT_BROKER)
#error "<algotradelib/broker> did not supply the broker interface, so the checks above prove nothing."
#endif

#include "data_only_vendor.hpp"

ATL_ASSERT_BROKER(vendor::BlockingClient);
ATL_ASSERT_BROKER(vendor::AsyncClient);

int main() {
  auto client = std::make_shared<vendor::BlockingClient>();
  algotradelib::BlockingSession<vendor::BlockingClient> session(client, algotradelib::data_only::NoAccount{});
  // A data-only session refuses holdings before calling the vendor.
  return session.holdings() ? 1 : 0;
}
