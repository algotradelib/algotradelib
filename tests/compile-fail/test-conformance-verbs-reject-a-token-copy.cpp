// expect: deleted (copy )?constructor[^\n]*MoveOnlyCallback|MoveOnlyCallback[^\n]*deleted|use of deleted function[^\n]*MoveOnlyCallback
#include "mock_broker.hpp"

namespace probe {

/** An adapter whose quote thunk keeps a copy of the caller's token. */
struct CopiesItsToken : vendor::MockClient {};

} // namespace probe

namespace algotradelib {

template <>
struct BrokerTraits<probe::CopiesItsToken> : BrokerTraits<vendor::MockClient> {
  template <typename Token>
  static auto quote(Client& client, InstrumentId instrument, Token&& token) {
    std::decay_t<Token> kept = token;
    return BrokerTraits<vendor::MockClient>::quote(client, std::move(instrument), std::move(kept));
  }
};

} // namespace algotradelib

ATL_ASSERT_BROKER(probe::CopiesItsToken);
