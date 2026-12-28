// expect: SessionSource's first session is the trading session
#include "data_only_vendor.hpp"

#include <algotradelib/live>

void wire(BlockingSession<vendor::BlockingClient>& session) {
  live::SessionSource<BlockingSession<vendor::BlockingClient>> source(session, {});
  static_cast<void>(source);
}
