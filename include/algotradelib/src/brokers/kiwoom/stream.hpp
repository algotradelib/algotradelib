#pragma once

#include "./traits.hpp"

#include "../../core/order_stream.hpp"
#include "../../network/order_stream_base.hpp"
#include "../../network/wss_session.hpp"
#include "../common/krx.hpp"

#include <boost/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <ratio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace algotradelib {
namespace kiwoom {

/** @brief What a frame from Kiwoom's WebSocket means to the order stream. */
enum class StreamFrame {
  /** @brief `PING`, echoed unchanged. */
  PING,
  /** @brief `LOGIN` with `return_code` 0. */
  LOGIN_ACCEPTED,
  /** @brief `LOGIN` with another `return_code`. */
  LOGIN_REFUSED,
  /** @brief `REG` with `return_code` 0. */
  REG_ACCEPTED,
  /** @brief `REG` with another `return_code`. */
  REG_REFUSED,
  /** @brief `REAL` with a `00` 주문체결 row. */
  ORDER_NOTICE,
  /** @brief Anything else, ignored. */
  OTHER
};

/**
 * @brief Classifies a parsed frame from Kiwoom's WebSocket, as `classify_stream_frame` does.
 * @param value The parsed frame.
 * @return What it means.
 */
inline StreamFrame classify_stream_value(const boost::json::value& value) {
  namespace json = boost::json;
  const auto* object = value.if_object();
  const auto* trnm = object ? object->if_contains("trnm") : nullptr;
  if (trnm == nullptr || !trnm->is_string()) {
    return StreamFrame::OTHER;
  }
  const std::string_view name = trnm->get_string();
  if (name == "PING") {
    return StreamFrame::PING;
  }
  if (name == "REAL") {
    const auto* data = object->if_contains("data");
    if (data != nullptr && data->is_array()) {
      for (const auto& row : data->get_array()) {
        const auto* type = row.is_object() ? row.get_object().if_contains("type") : nullptr;
        if (type != nullptr && type->is_string() && type->get_string() == "00") {
          return StreamFrame::ORDER_NOTICE;
        }
      }
    }
    return StreamFrame::OTHER;
  }
  const auto* code = object->if_contains("return_code");
  std::optional<std::int64_t> number;
  if (code != nullptr && code->is_int64()) {
    number = code->get_int64();
  } else if (code != nullptr && code->is_string()) {
    const std::string_view text = code->get_string();
    std::int64_t parsed = 0;
    const auto read = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (!text.empty() && read.ec == std::errc() && read.ptr == text.data() + text.size()) {
      number = parsed;
    }
  }
  if (!number || (name != "LOGIN" && name != "REG")) {
    return StreamFrame::OTHER;
  }
  if (name == "LOGIN") {
    return *number == 0 ? StreamFrame::LOGIN_ACCEPTED : StreamFrame::LOGIN_REFUSED;
  }
  return *number == 0 ? StreamFrame::REG_ACCEPTED : StreamFrame::REG_REFUSED;
}

/**
 * @brief Classifies a frame from Kiwoom's WebSocket by `trnm`, `return_code` (a number or a string of digits) and the
 *   `type` of each `REAL` row; nothing else is read.
 * @param frame The frame.
 * @return What it means; `OTHER` for anything else, a `LOGIN` or `REG` without a readable `return_code` included.
 */
inline StreamFrame classify_stream_frame(std::string_view frame) {
  boost::system::error_code error;
  const auto value = boost::json::parse(frame, error);
  return error ? StreamFrame::OTHER : classify_stream_value(value);
}

namespace stream_detail {

/**
 * @brief Reads a field's digits as a number, after leading spaces and, with `signed_text`, one sign (`+` or `-`).
 * @param values The row's values.
 * @param key The field.
 * @param signed_text Whether one leading sign is allowed.
 * @param sign Where the sign read is written (unchanged without one); null to discard it.
 * @return The number, or nothing for a field absent, not a string, empty, malformed or out of range.
 */
inline std::optional<std::int64_t> read_integer(
  const boost::json::object& values, const char* key, bool signed_text = false, char* sign = nullptr
) noexcept {
  const auto* field = values.if_contains(key);
  if (field == nullptr || !field->is_string()) {
    return std::nullopt;
  }
  std::string_view text = field->get_string();
  while (!text.empty() && text.front() == ' ') {
    text.remove_prefix(1);
  }
  if (signed_text && !text.empty() && (text.front() == '+' || text.front() == '-')) {
    if (sign != nullptr) {
      *sign = text.front();
    }
    text.remove_prefix(1);
  }
  std::int64_t value = 0;
  const auto read = std::from_chars(text.data(), text.data() + text.size(), value);
  if (text.empty() || text.front() == '-' || read.ec != std::errc() || read.ptr != text.data() + text.size()) {
    return std::nullopt;
  }
  return value;
}

/**
 * @brief Returns a field's text.
 * @param values The row's values.
 * @param key The field.
 * @return The text, or empty for a field absent or not a string.
 */
inline std::string_view text(const boost::json::object& values, const char* key) noexcept {
  const auto* field = values.if_contains(key);
  return field != nullptr && field->is_string() ? std::string_view(field->get_string()) : std::string_view();
}

/**
 * @brief Returns whether a clock time is `HHmmss` with each field in range; anything else is refused, never
 *   normalized.
 * @param clock The text.
 * @return `true` for a valid clock time.
 */
inline bool clock_in_range(std::string_view clock) noexcept {
  if (clock.size() != 6) {
    return false;
  }
  for (const char digit : clock) {
    if (digit < '0' || digit > '9') {
      return false;
    }
  }
  const auto field = [&clock](std::size_t at) {
    return (clock[at] - '0') * 10 + (clock[at + 1] - '0');
  };
  return field(0) < 24 && field(2) < 60 && field(4) < 60;
}

/**
 * @brief The trades a Kiwoom stream carries: `0B` 주식체결 rows of each lane's plain (KRX) code, read into a
 *   `FlowBuckets` on the stream's thread.
 *
 * A row is read from `item`, `20` (HHmmss on the given KST date), `15` (`+` buy, `-` sell, else no side; the volume
 * unsigned), `13`, `1031` and `1030` (the day's volume, buy and sell totals), `1072` and `1071` (the day's buy and
 * sell trade counts), `290` and `9081`. A row outside the regular session (`290` not `2`) is left out, so it never
 * bounds a minute and the next row finds a hole. A row without a side, or stamped 09:00 or 15:20-15:30, is an auction
 * row. A row may hold several trades unless its count deltas total at most one, neither negative, against the
 * lane's previous row ending where it starts (or, as the lane's first row starting at zero, its own counts). A row
 * of an unsubscribed code is ignored; an unreadable one (a clock out of range included), or one whose `9081` is not
 * `KRX`, is a loss on its lanes, and a frame or row whose `trnm`, `type` or `item` is missing or empty a loss on
 * every lane. `take` feeds rows to the buckets only when `BrokerTraits<KiwoomBlockingClient>::trade_flow_enabled` is
 * set.
 */
class TradeTape {
public:
  /**
   * @brief Takes the lanes (lane `i` is `universe[i]`, its symbol without an `A` prefix or tape suffix) and the
   *   buckets; call before the stream starts.
   * @param universe The instruments.
   * @param flow The buckets; must outlive the tape.
   */
  void assign(const std::vector<InstrumentId>& universe, FlowBuckets& flow) {
    flow_ = &flow;
    subscribe_ = !universe.empty();
    lanes_.clear();
    for (std::size_t lane = 0; lane < universe.size(); ++lane) {
      lanes_.push_back({detail::bare_symbol(universe[lane].symbol_), lane});
    }
    std::sort(lanes_.begin(), lanes_.end());
    last_.assign(universe.size(), Last{});
  }

  /** @brief Stops registering the trades (after a refusal), from the stream's thread or before it starts. */
  void stop_subscribing() noexcept {
    subscribe_ = false;
  }

  /**
   * @brief Returns whether the trades are to be registered on each connection.
   * @return `true` with lanes and no refusal.
   */
  bool subscribes() const noexcept {
    return subscribe_ && flow_ != nullptr;
  }

  /**
   * @brief Returns the buckets.
   * @return The buckets, or null before `assign`.
   */
  FlowBuckets* flow() const noexcept {
    return flow_;
  }

  /**
   * @brief Returns whether the trades are live: assigned and not given up.
   * @return `true` while the buckets take losses and acknowledgements.
   */
  bool live() const {
    return flow_ != nullptr && !flow_->given_up();
  }

  /**
   * @brief The `REG` of `0B` for every lane's code, in group 2 with `refresh` 1.
   * @return The request.
   */
  std::string request() const {
    boost::json::array items;
    for (std::size_t index = 0; index < lanes_.size(); ++index) {
      if (index == 0 || lanes_[index].first != lanes_[index - 1].first) {
        items.emplace_back(lanes_[index].first);
      }
    }
    boost::json::object data{{"item", std::move(items)}, {"type", boost::json::array{"0B"}}};
    return boost::json::serialize(
      boost::json::object{{"trnm", "REG"}, {"grp_no", "2"}, {"refresh", "1"}, {"data", boost::json::array{data}}}
    );
  }

  /** @brief Records the `0B` registration's acknowledgement on every lane. */
  void acknowledged() {
    for (const auto& lane : lanes_) {
      flow_->acknowledged(lane.second);
    }
  }

  /** @brief Records a loss on every lane. */
  void lost() {
    if (flow_ != nullptr) {
      flow_->lost();
    }
  }

  /**
   * @brief Gives the trades up for the run.
   * @param reason A string literal.
   */
  void give_up(const char* reason) {
    subscribe_ = false;
    if (flow_ != nullptr) {
      flow_->give_up(reason);
    }
  }

  /**
   * @brief Reads the `0B` rows of a frame into the buckets, as the stream does; rows are added only while
   *   `BrokerTraits<KiwoomBlockingClient>::trade_flow_enabled` is set.
   * @param frame The parsed frame, or null for a frame that did not parse (a loss on every lane).
   * @param day The KST date the frame was received on, which dates the rows' clock times.
   */
  void take(const boost::json::value* frame, const Date& day) {
    read_rows(frame, day, [this](const TradeRow& row) {
      if constexpr (BrokerTraits<KiwoomBlockingClient>::trade_flow_enabled) {
        flow_->add(row);
      } else {
        boost::ignore_unused(row);
      }
    });
  }

  /**
   * @brief Reads the `0B` rows of a frame as `take` does (losses to the buckets), but hands each readable row to
   *   `sink` instead of the buckets.
   * @tparam Sink A callable taking `const TradeRow&`.
   * @param frame The parsed frame, or null for a frame that did not parse (a loss on every lane).
   * @param day The KST date the frame was received on, which dates the rows' clock times.
   * @param sink What receives the rows.
   */
  template <typename Sink>
  void read_rows(const boost::json::value* frame, const Date& day, Sink&& sink) {
    if (flow_ == nullptr) {
      return;
    }
    const auto* object = frame != nullptr ? frame->if_object() : nullptr;
    const auto* trnm = object ? object->if_contains("trnm") : nullptr;
    if (trnm == nullptr || !trnm->is_string() || trnm->get_string().empty()) {
      // Unparsed or unnamed, it may have carried any lane's trade.
      flow_->lost();
      return;
    }
    if (trnm->get_string() != "REAL") {
      return;
    }
    const auto* data = object->if_contains("data");
    if (data == nullptr || !data->is_array()) {
      flow_->lost();
      return;
    }
    for (const auto& entry : data->get_array()) {
      const auto* row = entry.if_object();
      const auto* type = row ? row->if_contains("type") : nullptr;
      if (type == nullptr || !type->is_string() || type->get_string().empty()) {
        flow_->lost();
        continue;
      }
      if (type->get_string() != "0B") {
        continue;
      }
      const auto* item = row->if_contains("item");
      const auto* values = row->if_contains("values");
      if (
        item == nullptr || !item->is_string() || item->get_string().empty() || values == nullptr || !values->is_object()
      ) {
        flow_->lost();
        continue;
      }
      const std::string_view code = item->get_string();
      auto lane = std::lower_bound(lanes_.begin(), lanes_.end(), code, [](const auto& entry, std::string_view key) {
        return std::string_view(entry.first) < key;
      });
      for (; lane != lanes_.end() && lane->first == code; ++lane) {
        TradeRow trade;
        switch (read(lane->second, values->get_object(), day, trade)) {
          case Read::ROW:
            sink(trade);
            break;
          case Read::EXCLUDED:
            break;
          case Read::UNREADABLE:
            flow_->lost(lane->second);
            break;
        }
      }
    }
  }

  /** @brief How long the `0B` registration waits for its reply before the connection is retired. */
  std::chrono::milliseconds deadline_{std::chrono::seconds(15)};

private:
  enum class Read { ROW, EXCLUDED, UNREADABLE };

  /** @brief A lane's previous row with readable totals, for its count deltas. */
  struct Last {
    bool seen_{false};
    bool counted_{false};
    Date day_;
    std::int64_t cumulative_{0};
    std::int64_t buys_{0};
    std::int64_t sells_{0};
  };

  Read read(std::size_t lane, const boost::json::object& values, const Date& day, TradeRow& trade) {
    char sign = ' ';
    if (!clock_in_range(text(values, "20"))) {
      return Read::UNREADABLE;
    }
    const auto stamp = detail::seoul_timestamp(day, text(values, "20"));
    const auto volume = read_integer(values, "15", true, &sign);
    const auto cumulative = read_integer(values, "13");
    const auto buys = read_integer(values, "1031");
    const auto sells = read_integer(values, "1030");
    if (!stamp || !volume || !cumulative || !buys || !sells || text(values, "9081") != "KRX" || *cumulative < *volume) {
      return Read::UNREADABLE;
    }
    // One trade only when the buy and sell trade counts moved by at most one in total, neither backwards.
    const auto buy_count = read_integer(values, "1072");
    const auto sell_count = read_integer(values, "1071");
    const auto start = *cumulative - *volume;
    Last& last = last_[lane];
    bool several = true;
    // Counts are never negative, so their differences cannot overflow; nothing parsed is added.
    const auto one_trade = [](std::int64_t buys, std::int64_t sells) {
      return buys >= 0 && sells >= 0 && buys <= 1 && sells <= 1 && !(buys == 1 && sells == 1);
    };
    if (buy_count && sell_count) {
      if (!last.seen_ && start == 0) {
        several = !one_trade(*buy_count, *sell_count);
      } else if (last.seen_ && last.counted_ && last.cumulative_ == start && last.day_ == day) {
        several = !one_trade(*buy_count - last.buys_, *sell_count - last.sells_);
      }
    }
    last = Last{true, buy_count && sell_count, day, *cumulative, buy_count.value_or(0), sell_count.value_or(0)};
    if (text(values, "290") != "2") {
      return Read::EXCLUDED;
    }
    // KRX's opening and closing single-price minutes, by the clock: 09:00 and 15:20-15:30.
    const auto minute = std::chrono::floor<std::chrono::minutes>(*stamp + std::chrono::hours(9)).time_since_epoch() %
      std::chrono::hours(24);
    const bool auction_minute = minute == std::chrono::hours(9) ||
      (minute >= std::chrono::minutes(15 * 60 + 20) && minute <= std::chrono::minutes(15 * 60 + 30));
    trade.lane_ = lane;
    trade.stamp_ = *stamp;
    trade.day_ = day;
    trade.volume_ = Decimal64(*volume, 0);
    trade.cumulative_ = Decimal64(*cumulative, 0);
    trade.buy_total_ = Decimal64(*buys, 0);
    trade.sell_total_ = Decimal64(*sells, 0);
    trade.side_ = sign == '+' ? TradeSide::BUY : (sign == '-' ? TradeSide::SELL : TradeSide::UNKNOWN);
    trade.may_hold_several_ = several;
    trade.auction_ = trade.side_ == TradeSide::UNKNOWN || auction_minute;
    return Read::ROW;
  }

  FlowBuckets* flow_{nullptr};
  bool subscribe_{false};
  /** @brief Each lane's code and number, sorted by code. */
  std::vector<std::pair<std::string, std::size_t>> lanes_;
  std::vector<Last> last_;
};

/**
 * @brief The books a Kiwoom stream carries: `0D` 주식호가잔량 rows of each lane's item on the client's market tape, each full row one whole `DepthSnapshot` put on its lanes' `BookSlots`, on the stream's thread.
 *
 * A row is taken only from a `REAL` frame after this connection's `0D` acknowledgement, when its `type` is `0D` and its `item` equals a lane's item exactly (`005930` on KRX, `005930_NX` on NXT, `005930_AL` combined).
 * The book's `instrument_` is the lane's instrument with the venue the tape serves.
 * Level `k` (1 to 10) is ask `40+k` by `60+k` and bid `50+k` by `70+k`; a price drops one leading sign (a direction against the previous close), a size takes none.
 * A price that is empty, blank or 0 leaves its level out.
 * A key absent, a value not a string, malformed or out of range drops the row, as does a size that does not read on a present level, a `21` (HHmmss, dated by the KST day of the receipt) that does not read, or a `291` that is neither blank nor readable.
 * The book is `indicative_` when `291` (예상체결가) is non-zero, or when its `21` or its receipt falls in `krx::in_auction_window`.
 * A dropped row leaves the lane's last book.
 * Totals, expected sizes, `81..100` and the SOR fields are not read.
 */
class BookTape {
public:
  /**
   * @brief Takes the lanes (lane `i` is `universe[i]`) and the books; call before the stream starts.
   * @param universe The instruments.
   * @param books The books; must outlive the tape.
   * @param tape The tape the client reads, which decides each lane's item and the venue its books carry.
   */
  void assign(const std::vector<InstrumentId>& universe, BookSlots& books, MarketTape tape) {
    books_ = &books;
    subscribe_ = !universe.empty();
    taking_ = false;
    const Venue served =
      tape == MarketTape::KRX ? Venue::KRX : (tape == MarketTape::NXT ? Venue::NXT : Venue::COMBINED);
    lanes_.clear();
    for (std::size_t lane = 0; lane < universe.size(); ++lane) {
      Lane entry{universe[lane].symbol_ + tape_suffix(tape), lane, universe[lane]};
      entry.instrument_.venue_ = served;
      lanes_.push_back(std::move(entry));
    }
    std::sort(lanes_.begin(), lanes_.end(), [](const Lane& lhs, const Lane& rhs) {
      return lhs.item_ < rhs.item_ || (lhs.item_ == rhs.item_ && lhs.lane_ < rhs.lane_);
    });
  }

  /** @brief Stops registering the books, from the stream's thread or before it starts. */
  void stop_subscribing() noexcept {
    subscribe_ = false;
  }

  /**
   * @brief Returns whether the books are to be registered on each connection.
   * @return `true` with lanes, no refusal and the books not given up.
   */
  bool subscribes() const {
    return subscribe_ && live();
  }

  /**
   * @brief Returns the books.
   * @return The books, or null before `assign`.
   */
  BookSlots* books() const noexcept {
    return books_;
  }

  /**
   * @brief Returns whether the books are live: assigned and not given up.
   * @return `true` while the books take rows and acknowledgements.
   */
  bool live() const {
    return books_ != nullptr && !books_->given_up();
  }

  /**
   * @brief Gives the books up for the run, and stops registering them.
   * @param reason A string literal.
   */
  void give_up(const char* reason) {
    subscribe_ = false;
    if (books_ != nullptr) {
      books_->give_up(reason);
    }
  }

  /**
   * @brief The `REG` of `0D` for every distinct item, in group 3 with `refresh` 1.
   * @return The request.
   */
  std::string request() const {
    boost::json::array items;
    for (std::size_t index = 0; index < lanes_.size(); ++index) {
      if (index == 0 || lanes_[index].item_ != lanes_[index - 1].item_) {
        items.emplace_back(lanes_[index].item_);
      }
    }
    boost::json::object data{{"item", std::move(items)}, {"type", boost::json::array{"0D"}}};
    return boost::json::serialize(
      boost::json::object{{"trnm", "REG"}, {"grp_no", "3"}, {"refresh", "1"}, {"data", boost::json::array{data}}}
    );
  }

  /** @brief Records the `0D` registration's acknowledgement on every lane; rows are taken from now. */
  void acknowledged() {
    taking_ = true;
    for (const auto& lane : lanes_) {
      books_->acknowledged(lane.lane_);
    }
  }

  /** @brief Records that the connection ended; rows are refused until the next acknowledgement. */
  void disconnected() noexcept {
    taking_ = false;
  }

  /**
   * @brief Puts the full `0D` rows of a frame on their lanes; never throws.
   *
   * Once this connection's registration is acknowledged, a frame or row that may have carried any lane (one that did
   * not parse, a frame without a `trnm`, a `REAL` frame without its `data` array, a row without a `type`, a `0D` row
   * without an `item`; an empty string counts as none) empties every lane, and a `0D` row of a lane's item that does
   * not read empties that item's lanes, until each lane's next book.
   * The books are put and emptied at the store's clock, read when it takes them (`publish_at_` in its place).
   *
   * @param frame The parsed frame, or null for a frame that did not parse.
   * @param received_at When the frame arrived, on this machine's clock: each book's `received_at_`, from which its
   *   expiry and its mark are read.
   */
  void take(const boost::json::value* frame, std::chrono::system_clock::time_point received_at) {
    if (books_ == nullptr || !taking_) {
      return;
    }
    const auto* object = frame != nullptr ? frame->if_object() : nullptr;
    const auto* trnm = object != nullptr ? object->if_contains("trnm") : nullptr;
    if (!named(trnm)) {
      drop_all();
      return;
    }
    if (trnm->get_string() != "REAL") {
      return;
    }
    const auto* data = object->if_contains("data");
    if (data == nullptr || !data->is_array()) {
      drop_all();
      return;
    }
    for (const auto& entry : data->get_array()) {
      const auto* row = entry.if_object();
      const auto* type = row != nullptr ? row->if_contains("type") : nullptr;
      if (!named(type)) {
        drop_all();
        continue;
      }
      if (type->get_string() != "0D") {
        continue;
      }
      const auto* item = row->if_contains("item");
      if (!named(item)) {
        drop_all();
        continue;
      }
      const std::string_view code = item->get_string();
      const auto first =
        std::lower_bound(lanes_.begin(), lanes_.end(), code, [](const Lane& lane, std::string_view key) {
          return std::string_view(lane.item_) < key;
        });
      if (first == lanes_.end() || first->item_ != code) {
        continue;
      }
      const auto* values = row->if_contains("values");
      if (values == nullptr || !values->is_object()) {
        drop_item(first, code);
        continue;
      }
      // An exception would end the stream's thread and the order notices with it: it drops the row instead.
      try {
        DepthSnapshot book;
        if (!read(values->get_object(), received_at, book)) {
          drop_item(first, code);
          continue;
        }
        for (auto lane = first; lane != lanes_.end() && lane->item_ == code; ++lane) {
          DepthSnapshot copy = book;
          copy.instrument_ = lane->instrument_;
          if (publish_at_ != nullptr) {
            books_->put(lane->lane_, std::move(copy), *publish_at_);
          } else {
            books_->put(lane->lane_, std::move(copy));
          }
        }
      } catch (...) {
        drop_item(first, code);
      }
    }
  }

  /** @brief How long the `0D` registration waits for its reply before the books give up for the run. */
  std::chrono::milliseconds deadline_{std::chrono::seconds(15)};

  /** @brief For tests: when set, the instant books are put and emptied at, in place of the store's clock. */
  const std::chrono::system_clock::time_point* publish_at_{nullptr};

private:
  struct Lane {
    std::string item_;
    std::size_t lane_;
    InstrumentId instrument_;
  };

  /** @brief A field's two-digit key. */
  static std::array<char, 3> key(int number) noexcept {
    return {static_cast<char>('0' + number / 10), static_cast<char>('0' + number % 10), '\0'};
  }

  /** @brief Reads a level's price and size onto `side`; `false` drops the row. */
  static bool read_level(
    const boost::json::object& values, int price_key, int size_key, std::vector<DepthLevel>& side
  ) {
    const auto price_name = key(price_key);
    const auto size_name = key(size_key);
    const auto* price = values.if_contains(price_name.data());
    const auto* size = values.if_contains(size_name.data());
    if (price == nullptr || !price->is_string() || size == nullptr || !size->is_string()) {
      return false;
    }
    if (blank(price->get_string())) {
      return true;
    }
    const auto amount = read_integer(values, price_name.data(), true);
    if (!amount) {
      return false;
    }
    if (*amount == 0) {
      return true;
    }
    const auto quantity = read_integer(values, size_name.data());
    if (!quantity) {
      return false;
    }
    side.push_back(DepthLevel{Decimal64(*amount, 0), Decimal64(*quantity, 0)});
    return true;
  }

  /** @brief Whether `value` is a non-empty string. */
  static bool named(const boost::json::value* value) noexcept {
    return value != nullptr && value->is_string() && !value->get_string().empty();
  }

  /** @brief Empties every lane until its next book. */
  void drop_all() noexcept {
    try {
      if (publish_at_ != nullptr) {
        books_->dropped(*publish_at_);
      } else {
        books_->dropped();
      }
    } catch (...) {
    }
  }

  /** @brief Empties the lanes of the item `first` starts, until each one's next book. */
  void drop_item(std::vector<Lane>::const_iterator first, std::string_view code) noexcept {
    try {
      for (auto lane = first; lane != lanes_.end() && lane->item_ == code; ++lane) {
        if (publish_at_ != nullptr) {
          books_->dropped(lane->lane_, *publish_at_);
        } else {
          books_->dropped(lane->lane_);
        }
      }
    } catch (...) {
    }
  }

  static bool blank(std::string_view text) noexcept {
    return text.find_first_not_of(' ') == std::string_view::npos;
  }

  /** @brief Reads a row into `book`; `false` drops it. */
  static bool read(
    const boost::json::object& values, std::chrono::system_clock::time_point received_at, DepthSnapshot& book
  ) {
    const auto clock = text(values, "21");
    if (!clock_in_range(clock)) {
      return false;
    }
    const auto* expected = values.if_contains("291");
    if (expected == nullptr || !expected->is_string()) {
      return false;
    }
    std::optional<std::int64_t> auction_price;
    if (!blank(expected->get_string())) {
      auction_price = read_integer(values, "291", true);
      if (!auction_price) {
        return false;
      }
    }
    // The KST date of the receipt.
    const auto local = received_at.time_since_epoch() + std::chrono::hours(9);
    const auto day =
      date_from_epoch_days(std::chrono::floor<std::chrono::duration<std::int64_t, std::ratio<86400>>>(local).count());
    book.exchange_time_ = detail::seoul_timestamp(day, clock);
    if (!book.exchange_time_) {
      return false;
    }
    book.received_at_ = received_at;
    book.currency_ = Currency::krw();
    for (int level = 1; level <= 10; ++level) {
      if (
        !read_level(values, 40 + level, 60 + level, book.asks_) ||
        !read_level(values, 50 + level, 70 + level, book.bids_)
      ) {
        return false;
      }
    }
    book.indicative_ = (auction_price && *auction_price != 0) || krx::in_auction_window(received_at) ||
      krx::in_auction_window(*book.exchange_time_);
    // A book stamped before a call window and delivered late serves no bar past the window's opening.
    book.valid_until_ = krx::next_auction_start(std::min(*book.exchange_time_, received_at));
    order_depth(book);
    return true;
  }

  BookSlots* books_{nullptr};
  bool subscribe_{false};
  /** @brief Whether this connection's `0D` registration was acknowledged. */
  bool taking_{false};
  /** @brief Each lane's item, number and published instrument, sorted by item. */
  std::vector<Lane> lanes_;
};

/**
 * @brief The session behind Kiwoom's streams: LOGIN with the REST token, REG for `00`, PING echoed, and only notices, resyncs, readiness and give-ups to the inbox; with a `BookTape`, then REG for `0D`; with a `TradeTape`, then REG for `0B`.
 *
 * It connects once it holds a token.
 * A refused LOGIN closes the connection until a different token arrives; a refused REG of `00`, or `max_reconnect_attempts_` reconnects in a row, gives up for the run (the trades and the books too).
 *
 * The REGs go one at a time, so a reply (which names no group) acknowledges the one in flight: `00`, then `0D`, then `0B`, each sent only after the previous one is answered.
 * A refused `0D` gives up the books alone.
 * A `0D` unanswered past `BookTape::deadline_` gives them up for the run without retiring the connection: one late REG reply is then ignored, and no other REG is sent on that connection.
 * A `0B` unanswered past `TradeTape::deadline_` retires the connection, which is reconnected (LOGIN and the REGs again) before anything else is registered; a refused `0B` gives up the trades alone.
 * Every disconnect is a loss on every trade lane, and the books take no row until the next `0D` acknowledgement.
 */
class NoticeSession : public network::WssSession {
public:
  /**
   * @brief Constructs a session that connects nothing until `use_token`.
   * @param ioc The stream's context.
   * @param tls The TLS context; borrowed.
   * @param host The host.
   * @param port The port.
   * @param inbox The stream's inbox; must outlive the session.
   * @param thread The thread host, told when the session has closed; must outlive the session.
   * @param trades The trades to register after the notices and the books, or null for none; must outlive the session.
   * @param books The books to register after the notices, or null for none; must outlive the session.
   */
  NoticeSession(
    net::io_context& ioc, ssl::context& tls, std::string host, std::string port, OrderNoticeInbox& inbox,
    network::StreamThread& thread, TradeTape* trades = nullptr, BookTape* books = nullptr
  )
  : WssSession(ioc, tls, std::move(host), std::move(port), options(books != nullptr)),
    inbox_(inbox),
    thread_(thread),
    trades_(trades),
    books_(books),
    trade_deadline_(strand_),
    book_deadline_(strand_) {}

  /**
   * @brief The transport options: `/api/websocket`, reconnects 1-60 s capped at 10, 15 s to the REG acknowledgement, 64 KiB frames (1 MiB with books, whose frames may batch rows of many items), and no write carried across connections.
   * @param books Whether the session carries books.
   * @return The options.
   */
  static network::WssSessionOptions options(bool books = false) {
    network::WssSessionOptions options;
    options.target_ = "/api/websocket";
    options.automatic_reconnect_ = true;
    options.reconnect_initial_ = std::chrono::seconds(1);
    options.reconnect_max_ = std::chrono::seconds(60);
    options.max_reconnect_attempts_ = 10;
    options.subscribe_deadline_ = std::chrono::seconds(15);
    options.max_message_size_ = books ? 1024 * 1024 : 64 * 1024;
    options.max_queued_writes_ = 8;
    options.clear_writes_on_disconnect_ = true;
    return options;
  }

  /**
   * @brief Hands over the REST token, from any thread; connects if waiting for one other than the one LOGIN refused.
   * @param token The token.
   */
  void use_token(std::string token) {
    net::post(strand_, [self = shared_this(), token = std::move(token)]() mutable {
      self->token_ = std::move(token);
      self->connect_if_waiting();
    });
  }

  /** @brief Closes for good, from any thread. */
  void end() {
    net::post(strand_, [self = shared_this()] {
      self->ended_ = true;
      self->close();
    });
  }

protected:
  /** @brief Sends LOGIN with the latest token. */
  void on_open() override {
    sent_ = token_;
    pending_ = Pending::LOGIN;
    send(boost::json::serialize(boost::json::object{{"trnm", "LOGIN"}, {"token", sent_}}));
  }

  /**
   * @brief Answers a frame, and raises a notice for an order notice.
   *
   * With trades or books, a LOGIN reply is taken only while LOGIN awaits one, and a REG reply only while a REG does (`00`, `0D`, then `0B`), apart from the one late reply a `0D` timeout leaves; any other is a protocol error, which retires the connection as a passed deadline does.
   * Without either, every successful REG reply confirms the notices (a resync after the first).
   *
   * @param frame The frame.
   */
  void on_message(std::string_view frame) override {
    const auto received_at = std::chrono::system_clock::now();
    boost::system::error_code error;
    const auto value = boost::json::parse(frame, error);
    const auto kind = error ? StreamFrame::OTHER : classify_stream_value(value);
    const bool login_reply = kind == StreamFrame::LOGIN_ACCEPTED || kind == StreamFrame::LOGIN_REFUSED;
    const bool reg_reply = kind == StreamFrame::REG_ACCEPTED || kind == StreamFrame::REG_REFUSED;
    if (reg_reply && stray_reply_ && pending_ == Pending::NONE) {
      // The silent 0D registration's late reply.
      stray_reply_ = false;
      return;
    }
    if (
      (trades_ != nullptr || books_ != nullptr) &&
      ((login_reply && pending_ != Pending::LOGIN) ||
        (reg_reply && pending_ != Pending::NOTICES && pending_ != Pending::BOOKS && pending_ != Pending::TRADES))
    ) {
      fail("protocol", boost::system::errc::make_error_code(boost::system::errc::protocol_error));
      return;
    }
    switch (kind) {
      case StreamFrame::PING:
        send(std::string(frame));
        break;
      case StreamFrame::LOGIN_ACCEPTED:
        send(R"({"trnm":"REG","grp_no":"1","refresh":"1","data":[{"item":[""],"type":["00"]}]})");
        pending_ = Pending::NOTICES;
        break;
      case StreamFrame::LOGIN_REFUSED:
        pending_ = Pending::NONE;
        refused_ = sent_;
        waiting_ = true;
        close();
        break;
      case StreamFrame::REG_ACCEPTED:
        if (pending_ == Pending::TRADES) {
          pending_ = Pending::NONE;
          trade_deadline_.cancel();
          trades_->acknowledged();
          break;
        }
        if (pending_ == Pending::BOOKS) {
          pending_ = Pending::NONE;
          book_deadline_.cancel();
          books_->acknowledged();
          register_trades();
          break;
        }
        pending_ = Pending::NONE;
        confirm_open();
        if (!inbox_.given_up()) {
          inbox_.ready(true);
          if (subscribed_) {
            inbox_.resync();
          }
        }
        subscribed_ = true;
        register_books();
        break;
      case StreamFrame::REG_REFUSED:
        if (pending_ == Pending::TRADES) {
          pending_ = Pending::NONE;
          trade_deadline_.cancel();
          trades_->give_up("Kiwoom refused the trade registration (REG of 0B)");
          break;
        }
        if (pending_ == Pending::BOOKS) {
          pending_ = Pending::NONE;
          book_deadline_.cancel();
          books_->give_up("Kiwoom refused the book registration (REG of 0D)");
          register_trades();
          break;
        }
        pending_ = Pending::NONE;
        inbox_.gave_up("Kiwoom refused the order-notice registration (REG)");
        give_up_parts("Kiwoom refused the order-notice registration (REG)");
        close();
        break;
      case StreamFrame::ORDER_NOTICE:
        inbox_.notice();
        break;
      case StreamFrame::OTHER:
        break;
    }
    const auto* parsed = error ? nullptr : &value;
    if (books_ != nullptr) {
      books_->take(parsed, received_at);
    }
    if (trades_ != nullptr) {
      trades_->take(parsed, seoul_date(received_at));
    }
  }

  /**
   * @brief Marks the subscription lost after a failed stage (a refused send tears nothing down).
   * @param stage The stage.
   * @param error The error.
   */
  void on_error(std::string_view stage, beast::error_code error) override {
    boost::ignore_unused(error);
    if (stage != "send") {
      inbox_.ready(false);
      drop_parts();
    }
  }

  /** @brief Marks the subscription lost, tells the thread host, and reconnects if a usable token is waiting. */
  void on_closed() override {
    inbox_.ready(false);
    drop_parts();
    thread_.closed();
    connect_if_waiting();
  }

  /** @brief Gives up for the run after the reconnect cap. */
  void on_gave_up() override {
    inbox_.gave_up("the Kiwoom order stream reached its reconnect limit");
    give_up_parts("the Kiwoom stream reached its reconnect limit");
  }

private:
  std::shared_ptr<NoticeSession> shared_this() {
    return std::static_pointer_cast<NoticeSession>(shared_from_this());
  }

  /** @brief Returns the KST date of an instant. */
  static Date seoul_date(std::chrono::system_clock::time_point at) {
    const auto local = at.time_since_epoch() + std::chrono::hours(9);
    return date_from_epoch_days(
      std::chrono::floor<std::chrono::duration<std::int64_t, std::ratio<86400>>>(local).count()
    );
  }

  /** @brief Connects once nothing is open, a part is live, and a token other than the refused one is held. */
  void connect_if_waiting() {
    const bool live =
      !inbox_.given_up() || (trades_ != nullptr && trades_->live()) || (books_ != nullptr && books_->live());
    if (
      waiting_ && !ended_ && live && !token_.empty() && token_ != refused_ && !connected_ && !connecting_ && !closing_
    ) {
      waiting_ = false;
      connect();
    }
  }

  /**
   * @brief Sends the REG of `0D` if there are books, else goes on to the trades.
   *
   * With no reply in time the books are given up, and nothing more is registered on this connection.
   */
  void register_books() {
    if (books_ == nullptr || !books_->subscribes()) {
      register_trades();
      return;
    }
    send(books_->request());
    pending_ = Pending::BOOKS;
    book_deadline_.expires_after(books_->deadline_);
    book_deadline_.async_wait([self = shared_this(), conn = conn_](beast::error_code error) {
      if (!error && conn == self->conn_ && self->pending_ == Pending::BOOKS) {
        self->pending_ = Pending::NONE;
        self->stray_reply_ = true;
        self->no_more_reg_ = true;
        self->books_->give_up("Kiwoom did not answer the book registration (REG of 0D)");
      }
    });
  }

  /** @brief Sends the REG of `0B`, and retires the connection if no reply comes in time. */
  void register_trades() {
    if (no_more_reg_ || trades_ == nullptr || !trades_->subscribes()) {
      return;
    }
    send(trades_->request());
    pending_ = Pending::TRADES;
    trade_deadline_.expires_after(trades_->deadline_);
    trade_deadline_.async_wait([self = shared_this(), conn = conn_](beast::error_code error) {
      if (!error && conn == self->conn_ && self->pending_ == Pending::TRADES) {
        self->fail("subscribe", beast::error::timeout);
      }
    });
  }

  /** @brief Clears what a connection held: the awaited reply, the timers, and every trade and book lane. */
  void drop_parts() {
    pending_ = Pending::NONE;
    trade_deadline_.cancel();
    book_deadline_.cancel();
    stray_reply_ = false;
    no_more_reg_ = false;
    if (trades_ != nullptr) {
      trades_->lost();
    }
    if (books_ != nullptr) {
      books_->disconnected();
      if (books_->books() != nullptr) {
        books_->books()->lost();
      }
    }
  }

  void give_up_parts(const char* reason) {
    if (trades_ != nullptr) {
      trades_->give_up(reason);
    }
    if (books_ != nullptr) {
      books_->give_up(reason);
    }
  }

  /** @brief The reply awaited: LOGIN's, or that of the REG of `00` (`NOTICES`), `0D` (`BOOKS`) or `0B` (`TRADES`). */
  enum class Pending { NONE, LOGIN, NOTICES, BOOKS, TRADES };

  OrderNoticeInbox& inbox_;
  network::StreamThread& thread_;
  TradeTape* trades_;
  BookTape* books_;
  net::steady_timer trade_deadline_;
  net::steady_timer book_deadline_;
  Pending pending_{Pending::NONE};
  /** @brief The latest token. */
  std::string token_;
  /** @brief The token the last LOGIN carried. */
  std::string sent_;
  /** @brief The token LOGIN refused. */
  std::string refused_;
  bool waiting_{true};
  bool subscribed_{false};
  bool ended_{false};
  /** @brief Whether a late REG reply is ignored, after a `0D` timeout on this connection. */
  bool stray_reply_{false};
  /** @brief Whether no other REG is sent on this connection, after a `0D` timeout. */
  bool no_more_reg_{false};
};

} // namespace stream_detail

/**
 * @brief Kiwoom's order stream (`BrokerTraits<KiwoomBlockingClient>::OrderStream`): a `00` 주문체결 notice on
 *   `wss://api.kiwoom.com:10000/api/websocket` (demo `mockapi.kiwoom.com`) tells the live loop to read now.
 *
 * It logs in with the REST token the client already holds, read by `prepare()`, and never requests one: Kiwoom
 * allows one session per token, so a second program on the same key may displace it, or be displaced. See
 * `order_stream_t` for the contract.
 */
class KiwoomOrderStream {
public:
  /** @brief Holdings showed a fill 1.2-1.44 s after its notice on the demo host. */
  static constexpr std::chrono::seconds settle{2};

  /**
   * @brief Constructs a stream that does nothing until `start()`.
   * @param tls The TLS context; borrowed, must outlive the stream and must not change after `start()`.
   * @param client The trading client; its token is read by `prepare()` only.
   * @param account The account (Kiwoom's key is the account).
   */
  KiwoomOrderStream(ssl::context& tls, std::shared_ptr<KiwoomBlockingClient> client, const KiwoomAccount& account)
  : client_(std::move(client)), tls_(tls) {
    boost::ignore_unused(account);
  }

  KiwoomOrderStream(const KiwoomOrderStream&) = delete;
  KiwoomOrderStream& operator=(const KiwoomOrderStream&) = delete;

  /** @brief Stops the stream. */
  ~KiwoomOrderStream() {
    stop();
  }

  /** @brief Starts the thread, once; a client without a rate-limit budget gives up instead. */
  void start() {
    if (!client_) {
      inbox_.gave_up("the Kiwoom order stream has no client");
      if (tape_ != nullptr) {
        tape_->give_up("the Kiwoom stream has no client");
      }
      if (book_tape_ != nullptr) {
        book_tape_->give_up("the Kiwoom stream has no client");
      }
      return;
    }
    FlowBuckets* trades = tape_ != nullptr ? tape_->flow() : nullptr;
    BookSlots* books = book_tape_ != nullptr ? book_tape_->books() : nullptr;
    host_.start(*client_, inbox_, trades, books, [this] {
      const auto& config = client_->config();
      session_ = std::make_shared<stream_detail::NoticeSession>(
        host_.context(), tls_, config.ws_host(), config.ws_port(), inbox_, host_, tape_, book_tape_
      );
    });
  }

  /** @brief Hands the client's token to the stream when it has changed; on the loop's thread, between REST calls. */
  void prepare() {
    const bool live =
      !inbox_.given_up() || (tape_ != nullptr && tape_->live()) || (book_tape_ != nullptr && book_tape_->live());
    if (!session_ || !host_.running() || !live) {
      return;
    }
    auto token = client_->token().access_token_;
    if (token.empty() || token == delivered_) {
      return;
    }
    delivered_ = token;
    session_->use_token(std::move(token));
  }

  /** @brief Closes the session (waiting at most 2 s), stops the thread and drops the session. */
  void stop() {
    host_.stop([this] {
      if (session_) {
        session_->end();
      }
    });
    session_.reset();
  }

  /**
   * @brief Returns the inbox the loop reads.
   * @return The inbox.
   */
  OrderNoticeInbox& inbox() noexcept {
    return inbox_;
  }

protected:
  /** @brief The trading client. */
  std::shared_ptr<KiwoomBlockingClient> client_;
  /** @brief The trades the session registers after the notices; null for an order stream. */
  stream_detail::TradeTape* tape_{nullptr};
  /** @brief The books the session registers after the notices; null without books. */
  stream_detail::BookTape* book_tape_{nullptr};

private:
  ssl::context& tls_;
  std::string delivered_;
  OrderNoticeInbox inbox_;
  std::shared_ptr<stream_detail::NoticeSession> session_;
  /** @brief The stream's thread; last, so it is stopped and destroyed first. */
  network::StreamThread host_;
};

/**
 * @brief Kiwoom's order stream with trades (`BrokerTraits<KiwoomBlockingClient>::TradeStream`): after the `00`
 *   registration, `0B` 주식체결 for each lane's plain code (the KRX tape) on the same connection, read into `flow()`
 *   (see `stream_detail::TradeTape` for the rows and `stream_detail::NoticeSession` for the registrations).
 *
 * The lanes are qualified `BrokerTraits<KiwoomBlockingClient>::trade_merges`. Rows reach `flow()` only while
 * `BrokerTraits<KiwoomBlockingClient>::trade_flow_enabled` is set; until then the trades are registered and
 * acknowledged and every minute is left without flow. See `order_stream_t` and `is_trade_stream` for the contract.
 * It is not a `KiwoomOrderStream` to its users (the inheritance is protected), so it is never destroyed as one.
 */
class KiwoomTradeStream : protected KiwoomOrderStream {
public:
  using KiwoomOrderStream::inbox;
  using KiwoomOrderStream::prepare;
  using KiwoomOrderStream::settle;
  using KiwoomOrderStream::start;
  using KiwoomOrderStream::stop;

  /** @brief The most symbols Kiwoom streams on one session (`docs/api/kiwoom/notices/49.txt`). */
  static constexpr std::size_t max_symbols = 200;

  /**
   * @brief Constructs a stream that does nothing until `start()`.
   * @param tls The TLS context; borrowed, must outlive the stream and must not change after `start()`.
   * @param client The trading client; its token is read by `prepare()` only.
   * @param account The account (Kiwoom's key is the account).
   */
  KiwoomTradeStream(ssl::context& tls, std::shared_ptr<KiwoomBlockingClient> client, const KiwoomAccount& account)
  : KiwoomOrderStream(tls, std::move(client), account) {
    tape_ = &trades_;
  }

  /** @brief Stops the stream before the trades are destroyed. */
  ~KiwoomTradeStream() {
    stop();
  }

  /**
   * @brief Takes the lanes (lane `i` is `universe[i]`); call once, before `start()`. The trades give up instead,
   *   and are never registered, with no symbols, more than `max_symbols`, or a client reading another tape than KRX.
   * @param universe The instruments.
   */
  void set_trades(const std::vector<InstrumentId>& universe) {
    const char* refusal = nullptr;
    if (universe.empty()) {
      refusal = "the Kiwoom trade stream has no symbols";
    } else if (universe.size() > max_symbols) {
      refusal = "more symbols than Kiwoom streams on one session (200)";
    } else if (client_ && client_->config().market_tape_ != MarketTape::KRX) {
      refusal = "the client reads another tape than KRX, the one the trade stream carries";
    }
    const std::vector<InstrumentId> none;
    const auto& lanes = refusal != nullptr ? none : universe;
    flow_.set_lanes(lanes.size(), BrokerTraits<KiwoomBlockingClient>::trade_merges);
    trades_.assign(lanes, flow_);
    if (refusal != nullptr) {
      trades_.give_up(refusal);
    }
  }

  /**
   * @brief Returns the trades' buckets.
   * @return The buckets.
   */
  FlowBuckets& flow() noexcept {
    return flow_;
  }

private:
  FlowBuckets flow_;
  stream_detail::TradeTape trades_;
};

/**
 * @brief Kiwoom's order stream with books (`BrokerTraits<KiwoomBlockingClient>::DepthStream`): after the `00` registration, `0D` 주식호가잔량 for each lane's item on the client's market tape on the same connection, each full row a whole book in `books()` (see `stream_detail::BookTape` for the rows and `stream_detail::NoticeSession` for the registrations).
 *
 * The client's `KiwoomConfig::market_tape_` chooses the item and the venue served: `005930` and `KRX`, `005930_NX` and `NXT`, or `005930_AL` and `COMBINED`.
 * Each book's `instrument_` is the lane's instrument with that venue, whatever venue the lane names.
 * It also carries trades as `KiwoomTradeStream` does, after the books, but while `BrokerTraits<KiwoomBlockingClient>::trade_flow_enabled` is false `set_trades` gives them up and `0B` is never registered.
 * See `order_stream_t`, `is_depth_stream` and `is_trade_stream` for the contract.
 * It is not a `KiwoomTradeStream` to its users (the inheritance is private).
 */
class KiwoomDepthStream : private KiwoomTradeStream {
public:
  using KiwoomTradeStream::flow;
  using KiwoomTradeStream::inbox;
  using KiwoomTradeStream::max_symbols;
  using KiwoomTradeStream::prepare;
  using KiwoomTradeStream::settle;
  using KiwoomTradeStream::start;
  using KiwoomTradeStream::stop;

  /**
   * @brief Constructs a stream that does nothing until `start()`.
   * @param tls The TLS context; borrowed, must outlive the stream and must not change after `start()`.
   * @param client The trading client; its token is read by `prepare()` only.
   * @param account The account (Kiwoom's key is the account).
   */
  KiwoomDepthStream(ssl::context& tls, std::shared_ptr<KiwoomBlockingClient> client, const KiwoomAccount& account)
  : KiwoomTradeStream(tls, std::move(client), account) {
    book_tape_ = &rows_;
  }

  /** @brief Stops the stream before the books are destroyed. */
  ~KiwoomDepthStream() {
    stop();
  }

  /**
   * @brief Takes the trade lanes as `KiwoomTradeStream::set_trades` does; call once, before `start()`.
   *
   * While `BrokerTraits<KiwoomBlockingClient>::trade_flow_enabled` is false the trades give up instead and are never registered.
   *
   * @param universe The instruments.
   */
  void set_trades(const std::vector<InstrumentId>& universe) {
    KiwoomTradeStream::set_trades(universe);
    if constexpr (!BrokerTraits<KiwoomBlockingClient>::trade_flow_enabled) {
      tape_->give_up("Kiwoom's trade flow is not enabled");
    }
  }

  /**
   * @brief Returns whether a lane can carry Kiwoom books: a domestic code (`Country::KR`, six or seven characters), as Kiwoom's market-data reads accept.
   * @param instrument The instrument.
   * @return `true` if `set_books` takes it.
   */
  static bool accepts(const InstrumentId& instrument) {
    return instrument.country_ == Country::KR && broker_detail::valid_symbol(instrument.symbol_) &&
      (instrument.symbol_.size() == 6 || instrument.symbol_.size() == 7);
  }

  /**
   * @brief Takes the lanes (lane `i` is `universe[i]`); call once, before `start()`.
   *
   * The books give up instead, and are never registered, with no client, no symbols, more than `max_symbols`, or a lane `accepts` refuses.
   *
   * @param universe The instruments.
   */
  void set_books(const std::vector<InstrumentId>& universe) {
    const char* refusal = nullptr;
    if (!client_) {
      refusal = "the Kiwoom depth stream has no client";
    } else if (universe.empty()) {
      refusal = "the Kiwoom depth stream has no symbols";
    } else if (universe.size() > max_symbols) {
      refusal = "more symbols than Kiwoom streams on one session (200)";
    } else if (!std::all_of(universe.begin(), universe.end(), &KiwoomDepthStream::accepts)) {
      refusal = "a symbol is not a Kiwoom domestic code, the only kind the depth stream carries";
    }
    const std::vector<InstrumentId> none;
    const auto& lanes = refusal != nullptr ? none : universe;
    books_.set_lanes(lanes.size());
    rows_.assign(lanes, books_, client_ ? client_->config().market_tape_ : MarketTape::CONSOLIDATED);
    if (refusal != nullptr) {
      rows_.give_up(refusal);
    }
  }

  /**
   * @brief Returns the books.
   * @return The books.
   */
  BookSlots& books() noexcept {
    return books_;
  }

private:
  BookSlots books_;
  stream_detail::BookTape rows_;
};

} // namespace kiwoom
} // namespace algotradelib
