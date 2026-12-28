// expect: SessionExecutor sends orders, and this session's client is a market-data source
#include "data_only_vendor.hpp"

#include <algotradelib/live>

void wire(BlockingSession<vendor::BlockingClient>& session) {
  live::SessionExecutor<BlockingSession<vendor::BlockingClient>> executor(session);
  static_cast<void>(executor);
}
