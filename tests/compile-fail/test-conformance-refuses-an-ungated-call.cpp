// expect: gate the call with BrokerCaps<Client>::has_depth
#include "mock_broker.hpp"

#include <boost/asio/io_context.hpp>

using namespace algotradelib;

void ungated(BrokerSession<vendor::MockClient>& session) {
  session.async_depth(InstrumentId{}, [](Result<DepthSnapshot>) {});
}
