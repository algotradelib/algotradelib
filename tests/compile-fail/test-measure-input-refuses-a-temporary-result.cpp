// expect: deleted function[^\n]*measure_input
#include <algotradelib/backtest>

using namespace algotradelib;

double reads_a_temporary(const backtest::NextBarFillModel& fills) {
  const auto in = backtest::measure_input(backtest::ReplayResult{}, fills);
  return in.periods_per_year_;
}
