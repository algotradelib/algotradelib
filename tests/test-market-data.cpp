#include <algotradelib/core>
#include <algotradelib/krx>
#include <algotradelib/markets>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <vector>

using namespace algotradelib;

namespace {

/** Returns the instrument used throughout these tests. */
InstrumentId samsung() {
  return InstrumentId{Country::KR, Venue::COMBINED, "005930"};
}

/** Returns a depth snapshot with one level on each side. */
DepthSnapshot book(const char* bid, const char* ask) {
  DepthSnapshot snapshot;
  snapshot.instrument_ = samsung();
  if (bid) {
    snapshot.bids_.push_back(DepthLevel{Decimal64::parse(bid), Decimal64::parse("10")});
  }
  if (ask) {
    snapshot.asks_.push_back(DepthLevel{Decimal64::parse(ask), Decimal64::parse("7")});
  }
  return snapshot;
}

} // namespace

TEST_CASE("a fixed-capacity code preserves an unfamiliar value without allocating") {
  const Code<12> segment("KR_ETC");
  REQUIRE(segment.view() == "KR_ETC");
  REQUIRE(segment.str() == "KR_ETC");
  REQUIRE(segment.size() == 6);
  REQUIRE_FALSE(segment.empty());
  REQUIRE(Code<12>::capacity() == 12);

  const Code<12> same("KR_ETC");
  const Code<12> other("US_ETC");
  REQUIRE(segment == same);
  REQUIRE(segment != other);

  const Code<4> blank;
  REQUIRE(blank.empty());
  REQUIRE(blank.view().empty());

  REQUIRE_THROWS_AS(Code<4>("TOOLONG"), std::invalid_argument);
  REQUIRE_THROWS_AS(Code<8>("kospi"), std::invalid_argument);
  REQUIRE_THROWS_AS(Code<8>("KO SPI"), std::invalid_argument);
}

TEST_CASE("decimal addition and subtraction align scales exactly") {
  const auto sum = decimal_add(Decimal64::parse("70000"), Decimal64::parse("0.25"));
  REQUIRE(sum.has_value());
  REQUIRE(sum->str() == "70000.25");

  const auto difference = decimal_subtract(Decimal64::parse("70100"), Decimal64::parse("70000"));
  REQUIRE(difference.has_value());
  REQUIRE(difference->str() == "100");

  const auto negative = decimal_subtract(Decimal64::parse("1.5"), Decimal64::parse("2"));
  REQUIRE(negative.has_value());
  REQUIRE(negative->str() == "-0.5");

  // A result is normalized, so it compares equal to the same number parsed.
  const auto trailing = decimal_add(Decimal64::parse("1.25"), Decimal64::parse("0.25"));
  REQUIRE(trailing.has_value());
  REQUIRE(*trailing == Decimal64::parse("1.5"));
  REQUIRE(trailing->str() == "1.5");
}

TEST_CASE("decimal arithmetic reports overflow instead of wrapping") {
  const Decimal64 huge(std::numeric_limits<std::int64_t>::max(), 0);
  REQUIRE_FALSE(decimal_add(huge, Decimal64::parse("1")).has_value());

  const Decimal64 tiny(std::numeric_limits<std::int64_t>::min(), 0);
  REQUIRE_FALSE(decimal_subtract(tiny, Decimal64::parse("1")).has_value());

  // Aligning scales can overflow even when the sum would not.
  REQUIRE_FALSE(decimal_add(huge, Decimal64::parse("0.0001")).has_value());
}

TEST_CASE("a depth snapshot reports the best levels, the spread, and the midpoint") {
  const auto full = book("70000", "70100");
  REQUIRE(full.best_bid().has_value());
  REQUIRE(full.best_bid()->price_ == Decimal64::parse("70000"));
  REQUIRE(full.best_ask()->quantity_ == Decimal64::parse("7"));
  REQUIRE(full.spread()->str() == "100");
  REQUIRE(full.mid()->str() == "70050");

  const auto odd = book("70000", "70001");
  REQUIRE(odd.mid()->str() == "70000.5");
}

TEST_CASE("an empty side of the book yields no price rather than zero") {
  REQUIRE_FALSE(book(nullptr, "70100").best_bid().has_value());
  REQUIRE_FALSE(book("70000", nullptr).best_ask().has_value());
  REQUIRE_FALSE(book(nullptr, "70100").spread().has_value());
  REQUIRE_FALSE(book("70000", nullptr).mid().has_value());
  REQUIRE_FALSE(DepthSnapshot{}.spread().has_value());
}

TEST_CASE("the KRX grid selects the right tick at every band boundary") {
  const auto rule = krx::equity_price_rule();
  REQUIRE_FALSE(rule.source_.empty());
  REQUIRE(rule.kind_ == PriceRule::Kind::STATED);

  struct Case {
    const char* price;
    const char* tick;
  };
  // The bottom of a band is inclusive: 2000 pays the higher tick, 1999 the lower.
  const Case cases[] = {
    {"1", "1"},
    {"1999", "1"},
    {"2000", "5"},
    {"4999", "5"},
    {"5000", "10"},
    {"19999", "10"},
    {"20000", "50"},
    {"49999", "50"},
    {"50000", "100"},
    {"199999", "100"},
    {"200000", "500"},
    {"499999", "500"},
    {"500000", "1000"},
    {"1000000", "1000"},
  };
  for (const auto& entry : cases) {
    const auto tick = rule.tick_at(Decimal64::parse(entry.price));
    REQUIRE(tick.has_value());
    REQUIRE(tick->str() == entry.tick);
  }
}

TEST_CASE("rounding to the grid never improves a price past the instruction") {
  PriceRule rule;
  rule.kind_ = PriceRule::Kind::STATED;
  rule.bands_ = {
    TickBand{Decimal64::parse("0"), Decimal64::parse("1")},
    TickBand{Decimal64::parse("2000"), Decimal64::parse("5")},
    TickBand{Decimal64::parse("50000"), Decimal64::parse("100")},
  };

  const auto buy = rule.round_to_tick(Decimal64::parse("70123"), OrderSide::BUY);
  REQUIRE(buy->str() == "70100");

  const auto sell = rule.round_to_tick(Decimal64::parse("70123"), OrderSide::SELL);
  REQUIRE(sell->str() == "70200");

  REQUIRE(rule.on_tick(Decimal64::parse("70100")) == true);
  REQUIRE(rule.round_to_tick(Decimal64::parse("70100"), OrderSide::BUY)->str() == "70100");
  REQUIRE(rule.round_to_tick(Decimal64::parse("70100"), OrderSide::SELL)->str() == "70100");
  REQUIRE(rule.on_tick(Decimal64::parse("70123")) == false);

  REQUIRE(rule.round_to_tick(Decimal64::parse("1999.5"), OrderSide::BUY)->str() == "1999");
  REQUIRE(rule.round_to_tick(Decimal64::parse("2003"), OrderSide::SELL)->str() == "2005");
}

TEST_CASE("the KRX ETP grid ticks 1 below 2000 and 5 from 2000") {
  // KRX's ETF and ETN table since 2023-12-11: 1 KRW below 2,000 KRW, 5 KRW from 2,000 KRW.
  const auto rule = krx::fund_price_rule();
  REQUIRE(rule.kind_ == PriceRule::Kind::STATED);

  struct Case {
    const char* price;
    const char* tick;
  };
  const Case cases[] = {
    {"1", "1"},
    {"1999", "1"},
    {"2000", "5"},
    {"34567", "5"},
    {"1000000", "5"},
  };
  for (const auto& entry : cases) {
    const auto tick = rule.tick_at(Decimal64::parse(entry.price));
    REQUIRE(tick.has_value());
    REQUIRE(tick->str() == entry.tick);
  }

  REQUIRE(rule.round_to_tick(Decimal64::parse("1999"), OrderSide::BUY)->str() == "1999");
  REQUIRE(rule.round_to_tick(Decimal64::parse("1999"), OrderSide::SELL)->str() == "1999");
  REQUIRE(rule.round_to_tick(Decimal64::parse("1999.5"), OrderSide::BUY)->str() == "1999");
  REQUIRE(rule.round_to_tick(Decimal64::parse("1999.5"), OrderSide::SELL)->str() == "2000");
  REQUIRE(rule.round_to_tick(Decimal64::parse("2000"), OrderSide::BUY)->str() == "2000");
  REQUIRE(rule.round_to_tick(Decimal64::parse("2000"), OrderSide::SELL)->str() == "2000");
  REQUIRE(rule.round_to_tick(Decimal64::parse("2003"), OrderSide::BUY)->str() == "2000");
  REQUIRE(rule.round_to_tick(Decimal64::parse("2003"), OrderSide::SELL)->str() == "2005");
  REQUIRE(rule.round_to_tick(Decimal64::parse("34567"), OrderSide::BUY)->str() == "34565");
  REQUIRE(rule.round_to_tick(Decimal64::parse("34567"), OrderSide::SELL)->str() == "34570");

  REQUIRE(rule.on_tick(Decimal64::parse("1999")) == true);
  REQUIRE(rule.on_tick(Decimal64::parse("2000")) == true);
  REQUIRE(rule.on_tick(Decimal64::parse("2001")) == false);
  REQUIRE(rule.on_tick(Decimal64::parse("2005")) == true);
}

TEST_CASE("the KRX grid an instrument gets depends on its security type") {
  // ETFs and ETNs have their own KRX ladder; foreign ETFs, warrants and unknown types have no confirmed one.
  REQUIRE(krx::price_rule_for(SecurityType::STOCK).kind_ == PriceRule::Kind::STATED);
  REQUIRE(krx::price_rule_for(SecurityType::REIT).kind_ == PriceRule::Kind::STATED);
  REQUIRE(krx::price_rule_for(SecurityType::DEPOSITARY_RECEIPT).kind_ == PriceRule::Kind::STATED);

  for (const auto type : {SecurityType::ETF, SecurityType::ETN}) {
    const auto rule = krx::price_rule_for(type);
    REQUIRE(rule.kind_ == PriceRule::Kind::STATED);
    REQUIRE(rule.tick_at(Decimal64::parse("1999"))->str() == "1");
    REQUIRE(rule.tick_at(Decimal64::parse("2000"))->str() == "5");
    REQUIRE(rule.tick_at(Decimal64::parse("30000"))->str() == "5");
  }
  REQUIRE(krx::price_rule_for(SecurityType::STOCK).tick_at(Decimal64::parse("30000"))->str() == "50");

  REQUIRE(krx::price_rule_for(SecurityType::FOREIGN_ETF).kind_ == PriceRule::Kind::UNKNOWN);
  REQUIRE(krx::price_rule_for(SecurityType::STOCK_WARRANT).kind_ == PriceRule::Kind::UNKNOWN);
  REQUIRE(krx::price_rule_for(SecurityType::UNKNOWN).kind_ == PriceRule::Kind::UNKNOWN);
}

TEST_CASE("a market segment normalizes what it knows and preserves what it does not") {
  REQUIRE(market_segment("KOSPI").known_ == MarketSegment::Known::KOSPI);
  REQUIRE(market_segment("NASDAQ").known_ == MarketSegment::Known::NASDAQ);
  REQUIRE(market_segment("KOSPI").str() == "KOSPI");

  const auto other = market_segment("KR_ETC");
  REQUIRE(other.known_ == MarketSegment::Known::UNKNOWN);
  REQUIRE(other.other_.view() == "KR_ETC");
  REQUIRE(other.str() == "KR_ETC");
  REQUIRE(other != market_segment("US_ETC"));

  const auto unstorable = market_segment("A_VERY_LONG_SEGMENT_NAME");
  REQUIRE(unstorable.known_ == MarketSegment::Known::UNKNOWN);
  REQUIRE(unstorable.other_.empty());
  REQUIRE(unstorable.str() == "UNKNOWN");
}

namespace {

/** One lane's tape: each trade advances the day totals, delivered to the buckets or not (a trade the stream missed). */
struct Tape {
  FlowBuckets& buckets_;
  std::size_t lane_{0};
  Date day_{2026, 12, 3};
  std::int64_t cumulative_{100};
  std::int64_t buy_{60};
  std::int64_t sell_{40};

  int days_{20425};

  std::chrono::system_clock::time_point at(int minute, int second = 0) const {
    return std::chrono::system_clock::time_point{} + std::chrono::hours(24 * days_) + std::chrono::minutes(minute) +
      std::chrono::seconds(second);
  }

  TradeRow next(int minute, std::int64_t volume, TradeSide side, bool several = false, bool auction = false) {
    cumulative_ += volume;
    buy_ += side == TradeSide::BUY ? volume : 0;
    sell_ += side == TradeSide::SELL ? volume : 0;
    TradeRow print;
    print.lane_ = lane_;
    print.stamp_ = at(minute, 30);
    print.day_ = day_;
    print.volume_ = Decimal64(volume, 0);
    print.cumulative_ = Decimal64(cumulative_, 0);
    print.buy_total_ = Decimal64(buy_, 0);
    print.sell_total_ = Decimal64(sell_, 0);
    print.side_ = side;
    print.may_hold_several_ = several;
    print.auction_ = auction;
    return print;
  }

  TradeRow trade(int minute, std::int64_t volume, TradeSide side, bool several = false, bool auction = false) {
    const auto print = next(minute, volume, side, several, auction);
    buckets_.add(print);
    return print;
  }

  FlowGap gap(int minute, std::int64_t rest_volume) {
    return buckets_.flow(lane_, day_, at(minute), Decimal64(rest_volume, 0)).gap_;
  }
};

} // namespace

TEST_CASE("flow buckets attach a minute only when an unbroken chain closes it", "[flow]") {
  FlowBuckets buckets;
  buckets.set_lanes(2);
  Tape tape{buckets};
  constexpr auto BUY = TradeSide::BUY;
  constexpr auto SELL = TradeSide::SELL;
  REQUIRE(tape.gap(1, 0) == FlowGap::NOT_ACKNOWLEDGED);
  buckets.acknowledged(0);
  REQUIRE_FALSE(buckets.all_acknowledged());
  buckets.acknowledged(1);
  REQUIRE(buckets.all_acknowledged());
  // The chain starts mid-day in minute 0, which it cannot cover.
  tape.trade(0, 5, BUY);

  SECTION("a minute closed by a later trade, and asked before that, at the cutoff, is not closed") {
    tape.trade(1, 10, BUY);
    tape.trade(1, 4, SELL);
    REQUIRE(tape.gap(1, 14) == FlowGap::NOT_CLOSED);
    tape.trade(2, 1, SELL);
    const auto verdict = buckets.flow(0, tape.day_, tape.at(1), Decimal64(14, 0));
    REQUIRE(verdict.gap_ == FlowGap::NONE);
    REQUIRE(verdict.flow_.buy_ == Decimal64(10, 0));
    REQUIRE(verdict.flow_.sell_ == Decimal64(4, 0));
    REQUIRE(tape.gap(1, 13) == FlowGap::VOLUME_MISMATCH);
    REQUIRE(tape.gap(0, 5) == FlowGap::BROKEN);
    REQUIRE(buckets.count(FlowGap::NONE) == 1);
    REQUIRE(buckets.count(FlowGap::NOT_CLOSED) == 1);
  }

  SECTION("a missed buy, a replayed buy and a missed sell agree with REST's volume and still break the chain") {
    tape.next(0, 10, BUY);
    const auto buy = tape.trade(1, 10, BUY);
    buckets.add(buy);
    tape.next(1, 10, SELL);
    tape.trade(2, 1, BUY);
    tape.trade(3, 1, BUY);
    tape.trade(4, 1, BUY);
    REQUIRE(tape.gap(1, 20) == FlowGap::BROKEN);
    // The chain restarts in minute 2, so minute 3 is the first it covers.
    REQUIRE(tape.gap(2, 1) == FlowGap::BROKEN);
    REQUIRE(tape.gap(3, 1) == FlowGap::NONE);
  }

  SECTION("a stamp a minute back within a chain disqualifies the lane until the next day") {
    tape.trade(2, 1, BUY);
    tape.trade(3, 1, BUY);
    tape.trade(2, 1, BUY);
    tape.trade(4, 1, BUY);
    REQUIRE(tape.gap(1, 0) == FlowGap::DISQUALIFIED);
    tape.day_ = Date{2026, 12, 4};
    ++tape.days_;
    tape.cumulative_ = tape.buy_ = tape.sell_ = 0;
    tape.trade(2, 3, SELL);
    tape.trade(3, 1, BUY);
    // Started at day volume zero, so minute 2 and the empty one before it are covered.
    REQUIRE(tape.gap(1, 0) == FlowGap::NONE);
    REQUIRE(tape.gap(2, 3) == FlowGap::NONE);
    REQUIRE(buckets.flow(0, Date{2026, 12, 3}, tape.at(1 - 24 * 60), Decimal64(0, 0)).gap_ == FlowGap::EVICTED);
  }

  SECTION("rows that may merge trades withhold every minute they could have members in") {
    // Unqualified, a merged row disqualifies the lane: six of its sells may be in minute 1, already closed.
    tape.trade(1, 10, BUY);
    tape.trade(2, 1, BUY);
    tape.trade(2, 7, SELL, true);
    REQUIRE(tape.gap(1, 10) == FlowGap::DISQUALIFIED);
    // Constituents ordered across rows: a merged row withholds the minutes from its previous row's through its own.
    FlowBuckets qualified;
    qualified.set_lanes(2, MergeQualification::CONSTITUENTS_ORDERED);
    qualified.qualify(1, MergeQualification::ONE_BOUNDARY);
    qualified.acknowledged(0);
    qualified.acknowledged(1);
    Tape ordered{qualified};
    // Equal volumes shifted across both edges of minute 2 with different sides keep its volume and the chain.
    ordered.trade(1, 6, BUY);
    ordered.trade(2, 6, SELL, true);
    ordered.trade(3, 6, BUY, true);
    ordered.trade(4, 1, BUY);
    REQUIRE(ordered.gap(2, 6) == FlowGap::AMBIGUOUS);
    // A merged row in minute 7 closing minute 5 can hold a trade of 5; one inside its previous row's minute cannot.
    ordered.trade(5, 2, SELL);
    ordered.trade(7, 3, BUY, true);
    ordered.trade(8, 1, BUY);
    ordered.trade(8, 2, SELL, true);
    ordered.trade(9, 1, BUY);
    REQUIRE(ordered.gap(4, 1) == FlowGap::NONE);
    REQUIRE(ordered.gap(5, 2) == FlowGap::AMBIGUOUS);
    REQUIRE(ordered.gap(6, 0) == FlowGap::AMBIGUOUS);
    REQUIRE(ordered.gap(7, 3) == FlowGap::AMBIGUOUS);
    REQUIRE(ordered.gap(8, 3) == FlowGap::NONE);
    // Auctions are ordered too: a merged row stamped before an auction it follows disqualifies the lane.
    ordered.trade(10, 1, BUY);
    ordered.trade(12, 7, TradeSide::UNKNOWN, false, true);
    ordered.trade(11, 7, BUY, true);
    ordered.trade(12, 1, BUY);
    REQUIRE(ordered.gap(10, 1) == FlowGap::DISQUALIFIED);
    // At most one edge: only the row's minute and the one before.
    Tape one{qualified, 1};
    one.trade(4, 1, BUY);
    one.trade(5, 2, SELL);
    one.trade(7, 3, BUY, true);
    one.trade(8, 1, BUY);
    one.trade(8, 2, SELL, true);
    one.trade(9, 1, BUY);
    REQUIRE(one.gap(5, 2) == FlowGap::NONE);
    REQUIRE(one.gap(6, 0) == FlowGap::AMBIGUOUS);
    REQUIRE(one.gap(8, 3) == FlowGap::NONE);
  }

  SECTION("a loss withholds every minute not yet asked and keeps the verdicts taken") {
    tape.trade(1, 2, BUY);
    tape.trade(2, 2, SELL);
    tape.trade(3, 1, SELL);
    REQUIRE(tape.gap(1, 2) == FlowGap::NONE);
    buckets.lost();
    REQUIRE(tape.gap(2, 2) == FlowGap::BROKEN);
    REQUIRE(tape.gap(3, 1) == FlowGap::BROKEN);
    tape.next(3, 7, BUY);
    tape.trade(4, 1, BUY);
    tape.trade(5, 1, SELL);
    tape.trade(6, 1, SELL);
    REQUIRE(tape.gap(1, 2) == FlowGap::NONE);
    REQUIRE(tape.gap(4, 1) == FlowGap::BROKEN);
    REQUIRE(tape.gap(5, 1) == FlowGap::NONE);
    // A loss on the other lane leaves this one alone.
    buckets.lost(1);
    tape.trade(7, 1, BUY);
    REQUIRE(tape.gap(6, 1) == FlowGap::NONE);
    // A row without a positive volume is a loss, never a closing trade.
    tape.trade(8, 0, BUY);
    REQUIRE(tape.gap(7, 1) == FlowGap::BROKEN);
  }

  SECTION("a row that does not extend the chain withholds every minute not yet asked") {
    // A duplicate keeps a verdict already taken and withholds the rest, closed or not.
    const auto early = tape.trade(1, 3, BUY);
    tape.trade(2, 4, SELL);
    tape.trade(3, 1, SELL);
    REQUIRE(tape.gap(1, 3) == FlowGap::NONE);
    buckets.add(early);
    tape.trade(4, 1, BUY);
    tape.trade(5, 1, BUY);
    tape.trade(6, 1, BUY);
    REQUIRE(tape.gap(1, 3) == FlowGap::NONE);
    REQUIRE(tape.gap(2, 4) == FlowGap::BROKEN);
    REQUIRE(tape.gap(4, 1) == FlowGap::BROKEN);
    // A consistent duplicate is no contradiction: fresh coverage after it recovers.
    REQUIRE(tape.gap(5, 1) == FlowGap::NONE);
    // Each sequence contradicts the rows that closed minute 1, or bounds it with an auction: none gives flow.
    FlowBuckets fresh;
    fresh.set_lanes(12);
    std::vector<Tape> lanes;
    for (std::size_t lane = 0; lane < 12; ++lane) {
      fresh.acknowledged(lane);
      lanes.push_back(Tape{fresh, lane});
    }
    for (std::size_t lane = 0; lane < 6; ++lane) {
      auto& one = lanes[lane];
      if (lane == 4) {
        const auto behind = one.next(1, 3, SELL);
        one.next(0, 1, BUY);
        one.trade(0, 1, BUY);
        one.trade(1, 10, BUY);
        one.trade(2, 1, SELL);
        fresh.add(behind);
        continue;
      }
      one.trade(0, 5, BUY);
      const auto buy = one.trade(1, 10, BUY);
      one.trade(2, 1, SELL);
      if (lane == 0) {
        one.next(2, 2, BUY);
        one.trade(1, 7, SELL);
      } else if (lane == 1) {
        fresh.add(buy);
        one.trade(1, 7, SELL);
      } else if (lane == 2) {
        const auto late = one.next(1, 4, SELL);
        one.trade(2, 8, TradeSide::UNKNOWN, false, true);
        fresh.add(late);
      } else if (lane == 3) {
        const auto sell = one.next(1, 7, SELL);
        one.trade(4, 3, BUY);
        fresh.add(sell);
      } else {
        auto aggregate = one.next(1, 7, SELL);
        aggregate.volume_ = Decimal64(8, 0);
        fresh.add(aggregate);
      }
    }
    lanes[6].trade(0, 5, BUY);
    lanes[6].next(2, 7, SELL);
    lanes[6].trade(1, 5, TradeSide::UNKNOWN, false, true);
    lanes[7].trade(1, 5, TradeSide::UNKNOWN, false, true);
    for (std::size_t lane = 6; lane < 8; ++lane) {
      lanes[lane].trade(2, 10, BUY);
      lanes[lane].trade(3, 1, SELL);
    }
    // A refused verdict shields nothing: asked before its closer, minute 1 is then withheld by a duplicate.
    lanes[8].trade(0, 5, BUY);
    lanes[8].trade(1, 10, BUY);
    REQUIRE(lanes[8].gap(1, 10) == FlowGap::NOT_CLOSED);
    const auto closer = lanes[8].trade(2, 1, SELL);
    fresh.add(closer);
    // A restart stamped before the furthest row seen proves an inversion across the gap.
    lanes[9].trade(2, 5, BUY);
    lanes[9].next(4, 7, SELL);
    lanes[9].trade(1, 1, BUY);
    lanes[9].trade(4, 10, BUY);
    lanes[9].trade(5, 1, SELL);
    // A row behind the furthest one but stamped after it, and two contradicting replays, each disqualify the lane.
    lanes[10].trade(1, 1, BUY);
    const auto behind_later = lanes[10].next(4, 7, BUY);
    lanes[10].trade(3, 2, BUY);
    fresh.add(behind_later);
    auto& replays = lanes[11];
    replays.trade(0, 1, BUY);
    const auto first = replays.next(1, 4, BUY);
    const auto second = replays.next(0, 2, BUY);
    replays.trade(3, 3, BUY);
    fresh.add(first);
    fresh.add(second);
    for (std::size_t lane = 10; lane < 12; ++lane) {
      lanes[lane].trade(4, 1, BUY);
      lanes[lane].trade(5, 10, BUY);
      lanes[lane].trade(6, 1, SELL);
      REQUIRE(lanes[lane].gap(5, 10) == FlowGap::DISQUALIFIED);
    }
    const std::array<FlowGap, 6> expected{
      FlowGap::DISQUALIFIED,
      FlowGap::DISQUALIFIED,
      FlowGap::BROKEN,
      FlowGap::BROKEN,
      FlowGap::BROKEN,
      FlowGap::DISQUALIFIED,
    };
    for (std::size_t lane = 0; lane < 6; ++lane) {
      INFO("lane " << lane);
      REQUIRE(lanes[lane].gap(1, 10) == expected[lane]);
    }
    REQUIRE(lanes[6].gap(2, 10) == FlowGap::BROKEN);
    REQUIRE(lanes[7].gap(2, 10) == FlowGap::BROKEN);
    REQUIRE(lanes[8].gap(1, 10) == FlowGap::BROKEN);
    REQUIRE(lanes[9].gap(4, 10) == FlowGap::DISQUALIFIED);
  }

  SECTION("an empty minute the chain runs across has zero flow, and the ring forgets old minutes") {
    tape.trade(1, 2, BUY);
    tape.trade(4, 2, BUY);
    REQUIRE(tape.gap(2, 0) == FlowGap::NONE);
    REQUIRE(tape.gap(3, 1) == FlowGap::VOLUME_MISMATCH);
    tape.trade(1 + static_cast<int>(FlowBuckets::ring_minutes), 1, BUY);
    REQUIRE(tape.gap(1, 2) == FlowGap::EVICTED);
    REQUIRE(tape.gap(4, 2) == FlowGap::NONE);
  }

  SECTION("an auction print withholds its minute and closes nothing") {
    tape.trade(1, 2, BUY);
    tape.trade(2, 50, TradeSide::UNKNOWN, false, true);
    REQUIRE(tape.gap(1, 2) == FlowGap::NOT_CLOSED);
    tape.trade(3, 1, SELL);
    tape.trade(4, 1, SELL);
    REQUIRE(tape.gap(1, 2) == FlowGap::NONE);
    REQUIRE(tape.gap(2, 50) == FlowGap::AUCTION);
    // An auction stamped in a closed minute not yet asked withholds it; before the previous row, the whole lane.
    tape.trade(3, 7, TradeSide::UNKNOWN, false, true);
    REQUIRE(tape.gap(3, 1) == FlowGap::AUCTION);
  }

  SECTION("trades that gave up answer nothing") {
    tape.trade(1, 2, BUY);
    tape.trade(2, 2, BUY);
    buckets.give_up("refused");
    REQUIRE(tape.gap(1, 2) == FlowGap::GIVEN_UP);
    REQUIRE(std::string(buckets.reason()) == "refused");
  }
}

TEST_CASE("a bar interval is any number of a unit, and its name reads back") {
  for (const char* name : {"1s", "45m", "90m", "24h", "3d", "2w", "6mo", "1y", "999999s"}) {
    const auto interval = bar_interval_named(name);
    REQUIRE(interval);
    CHECK(bar_interval_name(*interval) == name);
  }
  for (const char* text : {"", "m", "0m", "05m", "+5m", "5", "5M", "5 m", "5mi", "1000000s"}) {
    CHECK_FALSE(bar_interval_named(text));
  }
  CHECK_THROWS_AS(BarInterval(0, BarUnit::DAY), std::invalid_argument);
  CHECK_THROWS_AS(BarInterval(1000000, BarUnit::SECOND), std::invalid_argument);
  STATIC_REQUIRE(BarInterval{60, BarUnit::MINUTE} != BarInterval{1, BarUnit::HOUR});
  STATIC_REQUIRE(bar_interval_length({60, BarUnit::MINUTE}) == bar_interval_length({1, BarUnit::HOUR}));
  STATIC_REQUIRE(within_a_day({24, BarUnit::HOUR}));
  STATIC_REQUIRE_FALSE(within_a_day({25, BarUnit::HOUR}));
  STATIC_REQUIRE_FALSE(within_a_day({2, BarUnit::DAY}));
}

TEST_CASE("each market gives its instruments and the defaults of a replay on it") {
  struct Row {
    const char* word_;
    InstrumentId id_;
    const char* currency_;
    SecurityType type_;
    const char* lot_;
    std::int64_t cash_;
    PriceRule rule_;
    BrokerMarket hours_;
  };
  const auto none = PriceRule::unconstrained();
  const BrokerMarket whole_day{Country::KR, Venue::UNSPECIFIED, Venue::UNSPECIFIED, ""};
  const Row rows[] = {
    {"kr", {Country::KR, Venue::COMBINED, "A"}, "KRW", SecurityType::STOCK, "1", 100000000, krx::equity_price_rule(),
      krx::MARKET},
    {"us", {Country::US, Venue::UNSPECIFIED, "A"}, "USD", SecurityType::STOCK, "1", 100000, none, us::MARKET},
    {"crypto", {Country::KR, Venue::UNSPECIFIED, "A"}, "KRW", SecurityType::CRYPTO, "0.00000001", 100000000, none,
      whole_day},
    {"crypto-usdt", {Country::KR, Venue::UNSPECIFIED, "A"}, "USDT", SecurityType::CRYPTO, "0.00000001", 100000, none,
      whole_day},
  };
  CHECK(markets::ALL.size() == std::size(rows));
  for (const auto& row : rows) {
    INFO(row.word_);
    const auto* market = markets::find(row.word_);
    REQUIRE(market != nullptr);
    CHECK(market->cash_ == row.cash_);
    CHECK(market->market_.open_ == row.hours_.open_);
    CHECK(market->market_.close_ == row.hours_.close_);
    CHECK(market->market_.utc_offset_ == row.hours_.utc_offset_);
    const auto instrument = market->instrument("A");
    CHECK(instrument.id_ == row.id_);
    CHECK(instrument.currency_ == Currency{row.currency_});
    CHECK(instrument.type_ == row.type_);
    CHECK(instrument.lot_size_ == Decimal64::parse(row.lot_));
    CHECK(instrument.price_rule_.kind_ == row.rule_.kind_);
    CHECK(instrument.price_rule_.source_ == row.rule_.source_);
  }
  CHECK(markets::find("jp") == nullptr);
}
