// expect: a fold scheme needs the member IndexRange train
#include <algotradelib/backtest>

using namespace algotradelib;

/** Names its member differently, so `folds` cannot call it. */
struct TrainsWrongly {
  backtest::IndexRange training(std::size_t test_begin, const backtest::FoldLengths&) const {
    return backtest::IndexRange{0, test_begin};
  }
};

std::size_t lists_folds() {
  return backtest::folds(100, backtest::FoldLengths{10, 5, 5, 0}, TrainsWrongly{}).size();
}
