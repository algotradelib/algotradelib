// Every macro checked below arrived through <algotradelib/mock>, the only header included.
// ATL_TRANSPORT_LAYER_PRESENT is not checked: network/rate_limit.hpp, which does no I/O, defines it.

#include <algotradelib/mock>

#if defined(BOOST_BEAST_VERSION)
#error "<algotradelib/mock> reached Boost.Beast, the HTTP and WebSocket clients. A mock broker sends nothing."
#endif

#if defined(OPENSSL_VERSION_NUMBER) || defined(OPENSSL_VERSION_TEXT)
#error "<algotradelib/mock> reached OpenSSL. A mock broker establishes no TLS connection."
#endif

#if !defined(ATL_BROKER_ADAPTER_PRESENT)
#error "<algotradelib/mock> is a broker: it must mark itself as one, so the strategy isolation tests see it."
#endif

int main() {
  return 0;
}
