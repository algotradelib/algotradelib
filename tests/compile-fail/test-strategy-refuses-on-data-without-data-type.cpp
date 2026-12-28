// expect: a strategy declaring on_data names the record type it takes
#include <algotradelib/strategy>

using namespace algotradelib;

struct Probe {
  template <class Ctx>
  void on_data(Ctx&, const strategy::DataEvent<int>&) {}
};

ATL_ASSERT_STRATEGY(Probe, strategy::MinimalContext);
