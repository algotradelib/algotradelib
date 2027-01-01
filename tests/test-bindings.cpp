#include <algotradelib/bindings>

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace algotradelib;

/** What the mock trade asks of a package that never fails. */
struct Package {
  static constexpr const char* name = "test";
  static constexpr const char* stopped_by = "stopped";

  static void print(const std::string&) {}
  runner::StopSource& stop() {
    return source;
  }
  void check_signals() {}
  bool raised() const {
    return false;
  }
  bool interrupted() const {
    return false;
  }
  [[noreturn]] void raise(const std::string& note) {
    throw std::runtime_error(note);
  }
  template <class Body>
  decltype(auto) released(Body body) {
    return body();
  }

  runner::StopSource source;
};

/** Holds 10 shares from its first bar on. */
struct Hold {
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& event) {
    strategy::TargetPosition target;
    target.instrument_ = event.instrument_;
    target.target_quantity_ = Decimal64(10, 0);
    ctx.submit(target);
  }
};

} // namespace

TEST_CASE("a package's mock run trades a plain C++ strategy", "[bindings]") {
  bindings::Series series;
  series.symbol_ = "SPY";
  for (const double price : {100, 110, 120}) {
    const auto day = 20000 + static_cast<std::int64_t>(series.bars_.size());
    series.bars_.push_back(bindings::bar_of(day * 86'400'000'000'000, price, price, price, price, 1, 0, 0));
  }
  bindings::order_series(series, 0);
  const auto journal = std::filesystem::temp_directory_path() / "atl-test-bindings.jsonl";
  std::filesystem::remove(journal);

  Package package;
  const auto result = bindings::trade(Hold{}, package, {series}, {}, 1, journal);
  CHECK(result.ending_ == "clean");
  CHECK(result.fill_quantity_ == std::vector<double>{10});
  CHECK(result.positions_ == std::vector<std::pair<std::string, double>>{{"SPY", 10}});
  CHECK(result.currency_ == "USD");
  std::filesystem::remove(journal);
}
