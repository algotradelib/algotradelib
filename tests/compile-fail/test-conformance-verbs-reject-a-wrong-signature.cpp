// expect: no matching[a-z ]*function for call to[^\n]*instrument
#include "mock_broker.hpp"

namespace probe {

/** An adapter whose claimed reference-data thunk forgets the instrument it is asked about. */
struct WrongArityReferenceData : vendor::MockClient {};

} // namespace probe

namespace algotradelib {

template <>
struct BrokerTraits<probe::WrongArityReferenceData> : BrokerTraits<vendor::MockClient> {
  static constexpr bool has_reference_data = true;
  template <typename Token>
  static void instrument(Client&, Token&&) {}
};

} // namespace algotradelib

ATL_ASSERT_BROKER(probe::WrongArityReferenceData);
