// expect: no member named 'data_only' in [^\n]*SilentAboutDataOnly|'data_only' is not a member of [^\n]*SilentAboutDataOnly
#include <algotradelib/live>

#include "mock_broker.hpp"

namespace probe {

/** The in-memory client under an adapter that answers everything except `data_only`. */
struct SilentAboutDataOnly : vendor::MockClient {};

} // namespace probe

namespace algotradelib {

template <>
struct BrokerTraits<probe::SilentAboutDataOnly> : mock_port::Members, mock_port::Capabilities {
  static constexpr bool working_orders_state_terminal = true;
};

} // namespace algotradelib

static_assert(sizeof(algotradelib::live::SessionExecutor<algotradelib::BrokerSession<probe::SilentAboutDataOnly>>) > 0);
