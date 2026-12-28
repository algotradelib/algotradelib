// expect: this strategy declares no on_data, so no record would reach it
// `on_dta` is misspelled on purpose.
#include <algotradelib/strategy>

using namespace algotradelib;

struct Probe {
  using data_type = int;
  template <class Ctx>
  void on_bar(Ctx&, const strategy::BarEvent&) {}
  template <class Ctx>
  void on_dta(Ctx&, const strategy::DataEvent<int>&) {}
};

ATL_ASSERT_STRATEGY(Probe, strategy::MinimalContext);
