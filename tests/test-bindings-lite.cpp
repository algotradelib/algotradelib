#include <algotradelib/bindings_lite>

#if defined(OPENSSL_VERSION_NUMBER) || defined(OPENSSL_VERSION_TEXT)
#error "<algotradelib/bindings_lite> reached OpenSSL. A package's backtest links none."
#endif

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>

namespace {

using namespace algotradelib;

struct Package {
  static constexpr const char* none = "nothing";
  static constexpr std::size_t first_row = 1;
  struct Error {};
  void check() const {}
  static std::string describe(const Error&) {
    return "a handler failed";
  }
};

/** Buys on the first bar; fails on a close of 666. */
struct Hold {
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& event) {
    if (event.bar_.close_ == Decimal64(666, 0)) {
      throw Package::Error{};
    }
    strategy::TargetPosition target;
    target.instrument_ = event.instrument_;
    target.target_quantity_ = Decimal64(10, 0);
    ctx.submit(target);
  }
};

bindings::Block days(int first, std::initializer_list<double> prices) {
  constexpr std::int64_t day = 86'400'000'000'000;
  bindings::Block block;
  for (const auto price : prices) {
    block.symbol_.push_back(0);
    block.bars_.push_back(bindings::bar_of(first * day, price, price, price, price, 1, 0, 1));
    block.ends_.push_back(bar_period_end(block.bars_.back(), {1, BarUnit::DAY}, BarStamp::OPEN));
    ++first;
  }
  return block;
}

} // namespace

TEST_CASE("a package's replay runs a plain C++ strategy", "[bindings]") {
  bindings::Settings settings;
  bindings::Replay<Package> replay(Hold{}, std::make_unique<Package>(), {"SPY"}, settings, "1d", "open");
  replay.feed_block(days(20000, {100, 110}));
  CHECK_THROWS_AS(replay.feed_block(days(20001, {120})), std::invalid_argument);
  replay.feed_block(days(20002, {120}));
  const auto result = replay.finish();
  CHECK(result.bars_ == 3);
  CHECK(result.fill_price_ == std::vector<double>{110});
  CHECK(result.closing_equity_ == "100100");
  CHECK(result.currency_ == "USD");
  CHECK(replay.package() == nullptr);

  settings.market_ = "kr";
  bindings::Replay<Package> failing(Hold{}, std::make_unique<Package>(), {"005930"}, settings, "1d", "open");
  CHECK_THROWS_AS(failing.feed_block(days(20000, {100, 666})), Package::Error);
  CHECK(failing.package() == nullptr);
  CHECK_THROWS_AS(failing.finish(), std::runtime_error);
}
