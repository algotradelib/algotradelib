// What a failed allocation leaves behind in the lookup tables a wide replay builds, and in the descriptors a file
// journal or a kept mock market opens. This executable replaces the global allocator so a test can make its n-th allocation fail, and
// walks n from the first allocation to the last one the operation makes.

#include <algotradelib/backtest>
#include <algotradelib/krx>
#include <algotradelib/mock>
#include <algotradelib/runner>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

namespace {

// How many more allocations succeed before one fails; negative means none fails.
long allocations_left = -1;

void* allocate(std::size_t size) {
  if (allocations_left == 0) {
    allocations_left = -1;
    throw std::bad_alloc();
  }
  if (allocations_left > 0) {
    --allocations_left;
  }
  if (void* memory = std::malloc(size == 0 ? 1 : size)) {
    return memory;
  }
  throw std::bad_alloc();
}

} // namespace

void* operator new(std::size_t size) {
  return allocate(size);
}
void* operator new[](std::size_t size) {
  return allocate(size);
}
void operator delete(void* memory) noexcept {
  std::free(memory);
}
void operator delete[](void* memory) noexcept {
  std::free(memory);
}
void operator delete(void* memory, std::size_t) noexcept {
  std::free(memory);
}
void operator delete[](void* memory, std::size_t) noexcept {
  std::free(memory);
}

using namespace algotradelib;

namespace {

/**
 * Skips a case whose operation reaches, inside a `noexcept` function, a construction the standard library allocates
 * for: MSVC's, with iterator debugging on (the default in a Debug build), allocates a proxy for a string or container
 * as it is constructed, default and move construction included, and its hash map's copy builds its bucket vector
 * through such a `noexcept` constructor. Here: growing a vector of strings or containers (moves), copying a
 * `BarSlice` (its index's empty `noexcept` copy constructor default-constructs a vector), copying the replay queue
 * (its map by instrument) and moving it (its vector of orders). A failure injected there ends the process in
 * `std::terminate`, and a Debug build's abort can then wait on a dialog nobody closes.
 */
void skip_where_moves_allocate() {
#if defined(_MSVC_STL_VERSION) && _ITERATOR_DEBUG_LEVEL != 0
  SKIP("MSVC's iterator debugging allocates inside noexcept constructions here");
#endif
}

/**
 * Runs `operation` with its n-th allocation failing, for n = 0, 1, ... until it completes; calls `check` after
 * each failure. Returns how many failures were tried.
 */
template <typename Operation, typename Check>
int fail_each_allocation(Operation operation, Check check) {
  for (int n = 0;; ++n) {
    allocations_left = n;
    try {
      operation();
      allocations_left = -1;
      return n;
    } catch (const std::bad_alloc&) {
      allocations_left = -1;
      check();
    }
  }
}

InstrumentId named(const std::string& symbol) {
  return InstrumentId{Country::KR, Venue::COMBINED, symbol};
}

Currency krw() {
  return Currency{"KRW"};
}

backtest::Execution bought(const InstrumentId& id, const char* quantity) {
  backtest::Execution execution;
  execution.fill_.instrument_ = id;
  execution.fill_.side_ = OrderSide::BUY;
  execution.fill_.quantity_ = Decimal64::parse(quantity);
  execution.fill_.price_ = Decimal64::parse("1000");
  execution.commission_ = Decimal64::parse("0");
  execution.slippage_ = Decimal64::parse("0");
  return execution;
}

backtest::ReplayLedger holding(
  const std::string& prefix, int lots, backtest::ExecutionHistory history = backtest::ExecutionHistory::KEEP
) {
  backtest::ReplayLedger ledger(Decimal64::parse("9000000000000000"), krw(), history);
  for (int k = 0; k < lots; ++k) {
    REQUIRE(ledger.apply(bought(named(prefix + std::to_string(k)), "1"), krw()));
  }
  return ledger;
}

// Every lot the ledger lists is the one its lookups find.
void require_lookups_match_positions(const backtest::ReplayLedger& ledger) {
  for (const auto& lot : ledger.positions()) {
    REQUIRE(ledger.quantity_of(lot.instrument_) == std::optional<Decimal64>(lot.quantity_));
  }
}

// Equity as a scan of every lot computes it: the flat ones skipped, the rest multiplied and added in order.
std::optional<Decimal64> equity_by_scan(const backtest::ReplayLedger& ledger) {
  auto total = ledger.cash_in(krw()).value_or(Decimal64::parse("0"));
  for (const auto& lot : ledger.positions()) {
    if (lot.quantity_.coefficient() == 0) {
      continue;
    }
    const auto value = decimal_multiply(lot.quantity_, lot.last_price_);
    const auto sum = value ? decimal_add(total, *value) : std::nullopt;
    if (!sum) {
      return std::nullopt;
    }
    total = *sum;
  }
  return total;
}

void require_equity_as_scanned(const backtest::ReplayLedger& ledger) {
  const auto scanned = equity_by_scan(ledger);
  // Both the full sum and the running total the replay reads.
  for (const auto& equity : {ledger.equity_in(krw()), ledger.equity()}) {
    REQUIRE(equity.has_value() == scanned.has_value());
    if (equity) {
      REQUIRE(equity->coefficient() == scanned->coefficient());
      REQUIRE(equity->scale() == scanned->scale());
    }
  }
}

// A failed `apply` leaves the ledger as it was: the same lots in the same places, cash and executions.
void require_unchanged(const backtest::ReplayLedger& ledger, const backtest::ReplayLedger& before) {
  REQUIRE(ledger.positions().size() == before.positions().size());
  for (std::size_t at = 0; at < ledger.positions().size(); ++at) {
    REQUIRE(ledger.positions()[at].instrument_ == before.positions()[at].instrument_);
    REQUIRE(ledger.positions()[at].quantity_ == before.positions()[at].quantity_);
    REQUIRE(ledger.positions()[at].last_price_ == before.positions()[at].last_price_);
  }
  REQUIRE(ledger.cash_in(krw()) == before.cash_in(krw()));
  REQUIRE(ledger.history() == before.history());
  if (ledger.history() == backtest::ExecutionHistory::KEEP) {
    REQUIRE(ledger.executions().size() == before.executions().size());
  }
}

bool lists(const backtest::ReplayLedger& ledger, const InstrumentId& id) {
  for (const auto& lot : ledger.positions()) {
    if (lot.instrument_ == id) {
      return true;
    }
  }
  return false;
}

strategy::BarEvent bar_of(const std::string& symbol, BarInterval interval) {
  Bar bar;
  bar.timestamp_ = std::chrono::system_clock::time_point{} + std::chrono::hours(24 * 20000);
  const auto price = Decimal64::parse("100");
  bar.open_ = price;
  bar.high_ = price;
  bar.low_ = price;
  bar.close_ = price;
  bar.volume_ = Decimal64::parse("1");
  return strategy::make_bar_event(named(symbol), interval, BarStamp::CLOSE, bar);
}

// Buys ten of the bar's instrument at market on every bar.
struct BuysTen {
  template <class Ctx>
  void on_bar(Ctx& ctx, const strategy::BarEvent& bar) {
    ctx.submit(
      strategy::OrderIntent::market(
        bar.instrument_, OrderSide::BUY, strategy::SizeSpec::quantity(Decimal64::parse("10"))
      )
    );
  }
};

std::vector<std::string> symbols_of(const strategy::BarSlice& slice) {
  std::vector<std::string> symbols;
  for (const auto& event : slice.bars_) {
    symbols.push_back(event.instrument_.symbol_);
  }
  return symbols;
}

} // namespace

static_assert(std::is_nothrow_move_assignable<backtest::ReplayLedger>::value);
static_assert(std::is_nothrow_move_constructible<backtest::ReplayLedger>::value);
static_assert(std::is_nothrow_move_assignable<strategy::slice_detail::Bucket>::value);
static_assert(std::is_nothrow_move_constructible<strategy::slice_detail::Bucket>::value);
// The replay queue promises not to throw on a move only where its map's move does not.
static_assert(
  std::is_nothrow_move_constructible<backtest::QueueingExecutor<backtest::BacktestTag>>::value ==
  std::is_nothrow_move_constructible<
    std::unordered_map<InstrumentId, std::vector<std::uint64_t>, id_detail::InstrumentIdHash>
  >::value
);

TEST_CASE("a ledger opening a lot finds every lot it lists after a failed allocation") {
  skip_where_moves_allocate();
  // At 0, 1 and 8 lots before the fill, narrow ledgers whose list of held lots must grow first (a copy's list has
  // no room to spare, and 8 fills the first growth); at 16, 17, 20 and 32: the last scan, the index being built,
  // the index extended, and the index growing its storage.
  // Both with the execution history and without it (a replay's ledger), which reserves nothing for it.
  for (const auto history : {backtest::ExecutionHistory::KEEP, backtest::ExecutionHistory::NONE}) {
    for (const int lots : {0, 1, 8, 16, 17, 20, 32}) {
      INFO(lots << " lots before the fill; history kept: " << (history == backtest::ExecutionHistory::KEEP));
      const auto opened = named("NEW");
      const auto before = holding("S", lots, history);
      auto ledger = before;
      const auto fill = bought(opened, "3");
      bool applied = false;
      const int failures = fail_each_allocation(
        [&] {
          applied = ledger.apply(fill, krw());
        },
        [&] {
          require_lookups_match_positions(ledger);
          require_equity_as_scanned(ledger);
          require_unchanged(ledger, before);
          CHECK_FALSE(lists(ledger, opened));
          ledger = before;
        }
      );
      CHECK(failures > 0);
      CHECK(applied);
      require_lookups_match_positions(ledger);
      CHECK(ledger.quantity_of(opened) == std::optional<Decimal64>(Decimal64::parse("3")));
      CHECK(ledger.positions().size() == static_cast<std::size_t>(lots + 1));
      require_equity_as_scanned(ledger);
    }
  }
}

TEST_CASE("a reopened lot that cannot be recorded leaves equity as a scan of the lots says") {
  skip_where_moves_allocate();
  // A copy holds its list of held lots without room to spare: 100 lots opened, 99 closed, copied (by
  // construction and by assignment), then one of the closed lots reopened in the copy.
  auto book = holding("S", 100);
  for (int k = 1; k < 100; ++k) {
    auto sold = bought(named("S" + std::to_string(k)), "1");
    sold.fill_.side_ = OrderSide::SELL;
    REQUIRE(book.apply(sold, krw()));
  }
  for (const bool assigned : {false, true}) {
    INFO((assigned ? "copy assigned" : "copy constructed"));
    auto before = book;
    if (assigned) {
      before = holding("T", 3);
      before = book;
    }
    auto ledger = before;
    const auto reopened = bought(named("S50"), "2");
    bool applied = false;
    const int failures = fail_each_allocation(
      [&] {
        applied = ledger.apply(reopened, krw());
      },
      [&] {
        require_lookups_match_positions(ledger);
        // Every allocation is made before the lot changes, so a failure leaves it, and the running equity, as
        // they were.
        require_equity_as_scanned(ledger);
        require_unchanged(ledger, before);
        ledger = before;
      }
    );
    CHECK(failures > 0);
    CHECK(applied);
    CHECK(ledger.quantity_of(named("S50")) == std::optional<Decimal64>(Decimal64::parse("2")));
    require_equity_as_scanned(ledger);
  }
}

TEST_CASE("a reservation that cannot be recorded leaves the rows and the buying power together") {
  skip_where_moves_allocate();
  // `Runner::persist_reservation` writes in place: the row is appended whole or not at all, and the buying
  // power is lowered only after it is in. A failure later in the pass (after the order was sent) can leave the
  // reservation in; it never leaves half of one.
  strategy::RiskLimits limits;
  limits.enforce_buying_power_ = true;
  limits.enforce_sellable_quantity_ = false;
  limits.permitted_phases_ = std::nullopt;
  runner::DryRunner<BuysTen> dry(BuysTen{}, limits);
  using Tag = runner::DryRunner<BuysTen>::Tag;
  // A symbol too long for a short string, so copying the row allocates.
  const auto symbol = std::string("A-SYMBOL-LONGER-THAN-ANY-SHORT-STRING");
  Instrument reference;
  reference.id_ = named(symbol);
  reference.type_ = SecurityType::STOCK;
  reference.currency_ = krw();
  reference.lot_size_ = Decimal64::parse("1");
  reference.price_rule_ = krx::equity_price_rule();
  dry.context().set_instrument(reference);
  dry.context().set_phase(strategy::MarketPhase::OPEN);
  // Each attempt a day later, since a bar must be later than the last one fed.
  auto event = bar_of(symbol, BarInterval{1, BarUnit::DAY});
  const auto next_day = [&event] {
    event.bar_.timestamp_ += std::chrono::hours(24);
    event.period_end_ += std::chrono::hours(24);
  };
  strategy::Portfolio<Tag> funded;
  funded.as_of_ = event.period_end_;
  funded.cash_.push_back(Money{Decimal64::parse("100000000"), krw()});
  funded.buying_power_.push_back(BuyingPower{Money{Decimal64::parse("100000000"), krw()}, event.period_end_});
  dry.context().set_portfolio(funded);

  const auto require_whole = [&dry] {
    const auto& portfolio = dry.context().portfolio();
    REQUIRE(portfolio.working_.size() <= 1);
    REQUIRE(portfolio.buying_power_.size() == 1);
    // Ten at the bar's close of a hundred.
    const char* left = portfolio.working_.empty() ? "100000000" : "99999000";
    REQUIRE(portfolio.buying_power_[0].cash_.amount_ == Decimal64::parse(left));
  };
  const int failures = fail_each_allocation(
    [&] {
      next_day();
      dry.feed(event);
    },
    [&] {
      require_whole();
      dry.context().set_portfolio(funded);
    }
  );
  CHECK(failures > 0);
  require_whole();
  CHECK(dry.context().portfolio().working_.size() == 1);
}

TEST_CASE("a replay queue copy that fails leaves the destination as it was") {
  skip_where_moves_allocate();
  // The queue keeps its orders and an index of them by instrument; a copy assigned whole or not at all leaves
  // the two agreeing, so every order the destination lists is found, walked and withdrawn.
  const auto order_in = [](const std::string& symbol) {
    strategy::PlannedOrder order;
    order.instrument_ = named(symbol);
    order.type_ = OrderType::MARKET;
    order.time_in_force_ = TimeInForce::DAY;
    order.quantity_ = Decimal64::parse("1");
    return order;
  };
  using Queue = backtest::QueueingExecutor<backtest::BacktestTag>;
  Queue source;
  for (int k = 0; k < 6; ++k) {
    REQUIRE(
      source.place(order_in("SOURCE-INSTRUMENT-WITH-A-LONG-NAME-" + std::to_string(k % 3))) ==
      runner::SendOutcome::ACCEPTED
    );
  }
  Queue destination;
  REQUIRE(destination.place(order_in("DESTINATION-INSTRUMENT-WITH-A-LONG-NAME")) == runner::SendOutcome::ACCEPTED);
  const auto require_consistent = [](Queue& queue, std::size_t expected) {
    REQUIRE(queue.queued().size() == expected);
    std::vector<OrderRef<backtest::BacktestTag>> refs;
    for (const auto& entry : queue.queued()) {
      refs.push_back(entry.ref_);
      std::size_t found = 0;
      queue.for_each_queued_in(entry.order_.instrument_, [&](const auto& mine) {
        found += mine.ref_ == entry.ref_;
      });
      REQUIRE(found == 1);
    }
    REQUIRE(refs.size() == expected);
    return refs;
  };
  const int failures = fail_each_allocation(
    [&] {
      destination = source;
    },
    [&] {
      auto copy = destination;
      const auto refs = require_consistent(copy, 1);
      for (const auto& ref : refs) {
        REQUIRE(copy.withdraw(ref));
      }
      REQUIRE(copy.queued().empty());
    }
  );
  CHECK(failures > 0);
  const auto refs = require_consistent(destination, 6);
  for (const auto& ref : refs) {
    REQUIRE(destination.withdraw(ref));
  }
  CHECK(destination.queued().empty());
}

TEST_CASE("a risk guard copy that fails leaves the destination counting as it was") {
  skip_where_moves_allocate();
  // A guard counts recent sends by binary search while they are in time order. A copy assigned in part could leave
  // the source's out-of-order sends in a destination still marked in order, and miscount.
  strategy::RiskLimits limits;
  limits.max_orders_per_window_ = 1;
  limits.rate_window_ = std::chrono::seconds(60);
  const auto start = std::chrono::system_clock::time_point{} + std::chrono::hours(24);
  const auto at = [&](int seconds) {
    return start + std::chrono::seconds(seconds);
  };
  strategy::RiskGuard destination(limits);
  destination.note_sent(at(0));
  destination.note_sent(at(10));
  strategy::RiskGuard source(limits);
  source.note_sent(at(100));
  for (int k = 0; k < 2000; ++k) {
    source.note_sent(at(0));
  }
  const int failures = fail_each_allocation(
    [&] {
      destination = source;
    },
    [&] {
      REQUIRE(destination.recent_orders(at(30)) == 2);
      REQUIRE(destination.recent_orders(at(65)) == 1);
      REQUIRE(destination.recent_orders(at(70)) == 0);
    }
  );
  CHECK(failures > 0);
  CHECK(destination.recent_orders(at(30)) == 2001);
  CHECK(destination.recent_orders(at(70)) == 1);
}

TEST_CASE("a replay queue move that fails leaves the source as it was") {
  skip_where_moves_allocate();
  // Only Microsoft's map allocates when moved; elsewhere the move makes no allocation and the loop ends at once.
  using Queue = backtest::QueueingExecutor<backtest::BacktestTag>;
  Queue source;
  strategy::PlannedOrder order;
  order.instrument_ = named("QUEUED");
  order.type_ = OrderType::MARKET;
  order.time_in_force_ = TimeInForce::DAY;
  order.quantity_ = Decimal64::parse("1");
  REQUIRE(source.place(order) == runner::SendOutcome::ACCEPTED);
  std::optional<Queue> moved;
  fail_each_allocation(
    [&] {
      moved.emplace(std::move(source));
    },
    [&] {
      REQUIRE(source.queued().size() == 1);
      std::size_t found = 0;
      source.for_each_queued_in(order.instrument_, [&](const auto&) {
        ++found;
      });
      REQUIRE(found == 1);
    }
  );
  REQUIRE(moved->queued().size() == 1);
  CHECK(source.queued().empty());
}

TEST_CASE("a ledger copy that fails leaves the destination as it was") {
  const auto source = holding("T", 25);
  const auto original = holding("S", 20);
  auto ledger = original;
  const int failures = fail_each_allocation(
    [&] {
      ledger = source;
    },
    [&] {
      REQUIRE(ledger.positions().size() == 20);
      require_lookups_match_positions(ledger);
      require_equity_as_scanned(ledger);
      CHECK(ledger.quantity_of(named("S19")) == std::optional<Decimal64>(Decimal64::parse("1")));
      CHECK_FALSE(ledger.quantity_of(named("T0")));
    }
  );
  CHECK(failures > 0);
  CHECK(ledger.positions().size() == 25);
  require_lookups_match_positions(ledger);
  CHECK_FALSE(ledger.quantity_of(named("S0")));
}

TEST_CASE("a period bucket adding a bar keeps its slice and its ids together after a failed allocation") {
  skip_where_moves_allocate();
  // At 16, 17, 20 and 32 bars before the add: the last scan, the table being filled, the table extended, and
  // the table growing its storage.
  for (const int bars : {16, 17, 20, 32}) {
    INFO(bars << " bars before the add");
    strategy::slice_detail::Bucket before;
    for (int k = 0; k < bars; ++k) {
      before.add(bar_of("S" + std::to_string(k), BarInterval{1, BarUnit::DAY}));
    }
    auto bucket = before;
    const auto added = bar_of("NEW", BarInterval{1, BarUnit::DAY});
    const int failures = fail_each_allocation(
      [&] {
        bucket.add(added);
      },
      [&] {
        // The bar was not added, so it is not held.
        CHECK_FALSE(bucket.holds(added));
        for (int k = 0; k < bars; ++k) {
          REQUIRE(bucket.holds(bar_of("S" + std::to_string(k), BarInterval{1, BarUnit::DAY})));
        }
        bucket = before;
      }
    );
    CHECK(failures > 0);
    CHECK(bucket.holds(added));
    const auto slices = bucket.take();
    REQUIRE(slices.size() == 1);
    CHECK(slices[0].bars_.size() == static_cast<std::size_t>(bars + 1));
  }
}

TEST_CASE("a period bucket copy that fails leaves the destination as it was") {
  skip_where_moves_allocate();
  strategy::slice_detail::Bucket source;
  strategy::slice_detail::Bucket bucket;
  for (int k = 0; k < 25; ++k) {
    source.add(bar_of("T" + std::to_string(k), BarInterval{1, BarUnit::DAY}));
  }
  for (int k = 0; k < 20; ++k) {
    bucket.add(bar_of("S" + std::to_string(k), BarInterval{1, BarUnit::DAY}));
  }
  const int failures = fail_each_allocation(
    [&] {
      bucket = source;
    },
    [&] {
      CHECK(bucket.holds(bar_of("S19", BarInterval{1, BarUnit::DAY})));
      CHECK_FALSE(bucket.holds(bar_of("T0", BarInterval{1, BarUnit::DAY})));
    }
  );
  CHECK(failures > 0);
  CHECK(bucket.holds(bar_of("T24", BarInterval{1, BarUnit::DAY})));
  CHECK_FALSE(bucket.holds(bar_of("S0", BarInterval{1, BarUnit::DAY})));
}

TEST_CASE("a wide slice taken first leaves a narrow one answering by its own bars") {
  // A wide daily slice and a narrow hourly one end at one instant; taking the daily one must not take the
  // hourly one's answers with it, and the hourly one turning wide later gets ids of its own.
  strategy::slice_detail::Bucket bucket;
  for (int k = 0; k < 20; ++k) {
    bucket.add(bar_of("S" + std::to_string(k), BarInterval{1, BarUnit::DAY}));
  }
  bucket.add(bar_of("S3", BarInterval{1, BarUnit::HOUR}));
  CHECK(bucket.holds(bar_of("S3", BarInterval{1, BarUnit::HOUR})));
  CHECK_FALSE(bucket.holds(bar_of("S4", BarInterval{1, BarUnit::HOUR})));

  const auto daily = bucket.take_first();
  CHECK(daily.interval_ == BarInterval{1, BarUnit::DAY});
  CHECK(daily.bars_.size() == 20);
  CHECK_FALSE(bucket.holds(bar_of("S5", BarInterval{1, BarUnit::DAY})));
  CHECK(bucket.holds(bar_of("S3", BarInterval{1, BarUnit::HOUR})));

  for (int k = 0; k < 20; ++k) {
    if (k != 3) {
      bucket.add(bar_of("S" + std::to_string(k), BarInterval{1, BarUnit::HOUR}));
    }
  }
  for (int k = 0; k < 20; ++k) {
    CHECK(bucket.holds(bar_of("S" + std::to_string(k), BarInterval{1, BarUnit::HOUR})));
  }
  CHECK_FALSE(bucket.holds(bar_of("S20", BarInterval{1, BarUnit::HOUR})));
  CHECK_FALSE(bucket.holds(bar_of("S0", BarInterval{1, BarUnit::DAY})));

  // A new daily slice turning wide answers by its own ids, not the ones taken out with the first; it is smaller
  // than the first, so a position left over from that one would point past its end.
  for (int k = 0; k < 17; ++k) {
    bucket.add(bar_of("D" + std::to_string(k), BarInterval{1, BarUnit::DAY}));
  }
  CHECK(bucket.holds(bar_of("D16", BarInterval{1, BarUnit::DAY})));
  CHECK_FALSE(bucket.holds(bar_of("S0", BarInterval{1, BarUnit::DAY})));
  CHECK_FALSE(bucket.holds(bar_of("S19", BarInterval{1, BarUnit::DAY})));
  CHECK(bucket.take_first().interval_ == BarInterval{1, BarUnit::HOUR});
  CHECK(bucket.take_first().interval_ == BarInterval{1, BarUnit::DAY});
  CHECK(bucket.empty());

  // Emptied by `take_first` alone, as the live source empties it, and filled again: the same.
  for (int k = 0; k < 20; ++k) {
    bucket.add(bar_of("E" + std::to_string(k), BarInterval{1, BarUnit::DAY}));
  }
  CHECK(bucket.holds(bar_of("E0", BarInterval{1, BarUnit::DAY})));
  CHECK_FALSE(bucket.holds(bar_of("D0", BarInterval{1, BarUnit::DAY})));
  CHECK(bucket.take_first().bars_.size() == 20);
  bucket.add(bar_of("S3", BarInterval{1, BarUnit::HOUR}));

  // Emptied and reused, the bucket answers by what it holds now.
  bucket.clear();
  CHECK(bucket.empty());
  CHECK_FALSE(bucket.holds(bar_of("S3", BarInterval{1, BarUnit::HOUR})));
  for (int k = 0; k < 18; ++k) {
    bucket.add(bar_of("U" + std::to_string(k), BarInterval{1, BarUnit::HOUR}));
  }
  CHECK(bucket.holds(bar_of("U17", BarInterval{1, BarUnit::HOUR})));
  CHECK_FALSE(bucket.holds(bar_of("S3", BarInterval{1, BarUnit::HOUR})));
  const auto hourly = bucket.take_first();
  CHECK(symbols_of(hourly).size() == 18);
  CHECK(bucket.empty());
}

TEST_CASE("a wide bucket moved away leaves its source empty and usable") {
  const auto daily = [](const std::string& symbol) {
    return bar_of(symbol, BarInterval{1, BarUnit::DAY});
  };
  const auto twenty = [&daily](const std::string& prefix) {
    strategy::slice_detail::Bucket bucket;
    for (int k = 0; k < 20; ++k) {
      bucket.add(daily(prefix + std::to_string(k)));
    }
    return bucket;
  };
  // The source holds nothing, and a wide slice added to it again answers by its own bars.
  const auto check_source = [&daily](strategy::slice_detail::Bucket& source) {
    CHECK(source.empty());
    CHECK_FALSE(source.holds(daily("S0")));
    for (int k = 0; k < 18; ++k) {
      source.add(daily("E" + std::to_string(k)));
    }
    CHECK(source.holds(daily("E17")));
    CHECK_FALSE(source.holds(daily("S0")));
  };
  const auto check_destination = [&daily](strategy::slice_detail::Bucket& destination) {
    CHECK(destination.holds(daily("S19")));
    CHECK_FALSE(destination.holds(daily("E0")));
    CHECK(destination.take_first().bars_.size() == 20);
  };

  SECTION("by construction") {
    auto source = twenty("S");
    strategy::slice_detail::Bucket destination(std::move(source));
    check_source(source);
    check_destination(destination);
  }
  SECTION("by assignment") {
    auto source = twenty("S");
    auto destination = twenty("T");
    destination = std::move(source);
    check_source(source);
    check_destination(destination);
  }
}

#if !defined(_WIN32)
namespace {

// Counts the process's open descriptors.
long open_descriptors() {
  const long limit = ::sysconf(_SC_OPEN_MAX);
  const long last = limit > 0 ? std::min(limit, 65536L) : 1024L;
  long count = 0;
  for (long descriptor = 0; descriptor < last; ++descriptor) {
    if (::fcntl(static_cast<int>(descriptor), F_GETFD) != -1) {
      ++count;
    }
  }
  return count;
}

runner::JournalEntry journal_entry() {
  runner::JournalEntry entry;
  entry.id_ = "run-1";
  entry.action_ = runner::JournalAction::PLACE;
  entry.outcome_ = runner::JournalOutcome::PENDING;
  entry.recorded_at_ = std::chrono::system_clock::now();
  entry.instrument_ = named("NEW");
  entry.side_ = OrderSide::BUY;
  entry.quantity_ = Decimal64::parse("1");
  entry.price_ = Decimal64::parse("1000");
  return entry;
}

} // namespace

TEST_CASE("a journal refused for another writer's lock closes its descriptor after a failed allocation") {
  const std::string path = "atl-test-allocation-failure-locked.jsonl";
  std::remove(path.c_str());
  {
    runner::FileJournal first(path, "test:account");
    REQUIRE(first.open());
    const auto before = open_descriptors();
    std::string rejection;
    const int failures = fail_each_allocation(
      [&] {
        runner::FileJournal second(path, "test:account");
        rejection = second.rejection();
      },
      [&] {
        CHECK(open_descriptors() == before);
      }
    );
    if (failures == 0) {
      // macOS's sanitizer runtime interposes the allocator the standard library's compiled strings call.
      SKIP("no allocation the refusal makes reaches the replaced allocator here");
    }
    CHECK(rejection.find("one journal, one writer") != std::string::npos);
    CHECK(open_descriptors() == before);
    CHECK(first.append(journal_entry()));
  }
  {
    runner::FileJournal third(path, "test:account");
    REQUIRE(third.open());
    CHECK(third.replay().entries_.size() == 1);
  }
  std::remove(path.c_str());
}

TEST_CASE("a journal that fails to open for an allocation closes its descriptor and releases its lock") {
  const std::string path = "atl-test-allocation-failure-open.jsonl";
  std::remove(path.c_str());
  const auto before = open_descriptors();
  bool opened = false;
  const int failures = fail_each_allocation(
    [&] {
      runner::FileJournal journal(path, "test:account");
      opened = journal.open();
    },
    [&] {
      CHECK(open_descriptors() == before);
      std::remove(path.c_str());
    }
  );
  CHECK(failures > 0);
  CHECK(opened);
  CHECK(open_descriptors() == before);
  std::remove(path.c_str());
}
TEST_CASE("a journal's replay interrupted by a failed allocation reads as a whole read at the next call") {
  const std::string path = "atl-test-allocation-failure-replay.jsonl";
  std::remove(path.c_str());
  {
    runner::FileJournal journal(path, "test:account");
    REQUIRE(journal.open());
    REQUIRE(journal.append(journal_entry()));
    REQUIRE(journal.replay().entries_.size() == 1);
    const auto same_as_whole_read = [&] {
      const auto& kept = journal.replay();
      const auto whole = runner::read_journal_file(path);
      REQUIRE(kept.entries_.size() == whole.entries_.size());
      for (std::size_t at = 0; at < kept.entries_.size(); ++at) {
        CHECK(runner::journal_entry_to_line(kept.entries_[at]) == runner::journal_entry_to_line(whole.entries_[at]));
      }
      CHECK(kept.unreadable_lines_ == whole.unreadable_lines_);
      CHECK(kept.truncated_tail_ == whole.truncated_tail_);
    };
    int round = 0;
    const int failures = fail_each_allocation(
      [&] {
        auto entry = journal_entry();
        entry.id_ = "run-" + std::to_string(++round);
        // Outside the assertion macros, which would catch the injected failure themselves.
        const bool placed = journal.append(entry);
        entry.outcome_ = runner::JournalOutcome::ACCEPTED;
        const bool answered = journal.append(entry);
        if (!placed || !answered) {
          throw std::runtime_error("the journal could not be written");
        }
        const auto& kept = journal.replay();
        (void)kept;
      },
      same_as_whole_read
    );
    if (failures == 0) {
      SKIP("no allocation the replay makes reaches the replaced allocator here");
    }
    same_as_whole_read();
  }
  std::remove(path.c_str());
}

namespace {

// Three daily bars of one instrument, stamped at their close.
std::vector<BarSeries> market_bars() {
  BarSeries series;
  series.instrument_ = named("KEPT");
  series.stamp_ = BarStamp::CLOSE;
  series.currency_ = krw();
  for (int day = 0; day < 3; ++day) {
    series.bars_.push_back(bar_of("KEPT", BarInterval{1, BarUnit::DAY}).bar_);
    series.bars_.back().timestamp_ += std::chrono::hours(24 * day);
  }
  return {series};
}

// A million won, from the first bar's close.
mock::MarketSettings market_settings() {
  mock::MarketSettings settings;
  settings.cash_ = Money{Decimal64::parse("1000000"), krw()};
  settings.start_ = market_bars()[0].bars_[0].timestamp_;
  return settings;
}

} // namespace

TEST_CASE("a kept mock market that fails to open for an allocation closes its file and releases its lock") {
  const std::string path = "atl-test-allocation-failure-market.jsonl";
  std::remove(path.c_str());
  {
    // A file with changes to replay: a resting order and a clock move.
    mock::MarketFile first(path, market_bars(), market_settings());
    REQUIRE(first.open());
    OrderRequest order;
    order.instrument_ = named("KEPT");
    order.side_ = OrderSide::BUY;
    order.type_ = OrderType::LIMIT;
    order.quantity_ = Decimal64::parse("1");
    order.price_ = Decimal64::parse("50");
    REQUIRE(first.market().place(order));
    first.market().advance_to(market_settings().start_ + std::chrono::hours(1));
  }
  const auto before = open_descriptors();
  bool opened = false;
  const int failures = fail_each_allocation(
    [&] {
      mock::MarketFile kept(path, market_bars(), market_settings());
      opened = kept.open();
    },
    [&] {
      CHECK(open_descriptors() == before);
    }
  );
  CHECK(failures > 0);
  // A lock left by a failed attempt would have refused this one.
  CHECK(opened);
  CHECK(open_descriptors() == before);
  std::remove(path.c_str());
}

TEST_CASE("a kept mock market refused for another market's lock closes its descriptor after a failed allocation") {
  const std::string path = "atl-test-allocation-failure-market-locked.jsonl";
  std::remove(path.c_str());
  {
    mock::MarketFile first(path, market_bars(), market_settings());
    REQUIRE(first.open());
    const auto before = open_descriptors();
    std::string rejection;
    const int failures = fail_each_allocation(
      [&] {
        mock::MarketFile second(path, market_bars(), market_settings());
        rejection = second.rejection();
      },
      [&] {
        CHECK(open_descriptors() == before);
      }
    );
    CHECK(failures > 0);
    CHECK(rejection.find("open in another market") != std::string::npos);
    CHECK(open_descriptors() == before);
    CHECK(first.open());
  }
  std::remove(path.c_str());
}
#endif
