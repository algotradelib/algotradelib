#pragma once

#include "./traits.hpp"

#include "../../core/order_stream.hpp"
#include "../../network/order_stream_base.hpp"
#include "../../network/wss_session.hpp"

#include <boost/json.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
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

  // A lane's previous row with readable totals, for its count deltas.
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
  // Each lane's code and number, sorted by code.
  std::vector<std::pair<std::string, std::size_t>> lanes_;
  std::vector<Last> last_;
};

/**
 * @brief The session behind `KiwoomOrderStream` and `KiwoomTradeStream`: LOGIN with the REST token, REG for `00`,
 *   PING echoed, and only notices, resyncs, readiness and give-ups to the inbox; with a `TradeTape`, then REG for `0B`.
 *
 * It connects once it holds a token. A refused LOGIN closes the connection until a different token arrives; a
 * refused REG of `00`, or `max_reconnect_attempts_` reconnects in a row, gives up for the run (the trades too).
 *
 * The REGs go one at a time, so a reply (which names no group) acknowledges the one in flight: `0B` only after
 * `00` is acknowledged, with its own deadline (`TradeTape::deadline_`), past which the connection is retired and
 * reconnected (LOGIN and both REGs again) before anything else is registered. A refused `0B` gives up the trades
 * alone. Every disconnect is a loss on every lane.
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
   * @param trades The trades to register after the notices, or null for none; must outlive the session.
   */
  NoticeSession(
    net::io_context& ioc, ssl::context& tls, std::string host, std::string port, OrderNoticeInbox& inbox,
    network::StreamThread& thread, TradeTape* trades = nullptr
  )
  : WssSession(ioc, tls, std::move(host), std::move(port), options()),
    inbox_(inbox),
    thread_(thread),
    trades_(trades),
    trade_deadline_(strand_) {}

  /**
   * @brief The transport options: `/api/websocket`, reconnects 1-60 s capped at 10, 15 s to the REG
   *   acknowledgement, 64 KiB frames, and no write carried across connections.
   * @return The options.
   */
  static network::WssSessionOptions options() {
    network::WssSessionOptions options;
    options.target_ = "/api/websocket";
    options.automatic_reconnect_ = true;
    options.reconnect_initial_ = std::chrono::seconds(1);
    options.reconnect_max_ = std::chrono::seconds(60);
    options.max_reconnect_attempts_ = 10;
    options.subscribe_deadline_ = std::chrono::seconds(15);
    options.max_message_size_ = 64 * 1024;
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
   * @brief Answers a frame, and raises a notice for an order notice. With trades, a LOGIN reply is taken only while
   *   LOGIN awaits one, and a REG reply only while a REG does (`00`, then `0B`); any other is a protocol error, which
   *   retires the connection as a passed deadline does. Without trades, every successful REG reply confirms the
   *   notices (a resync after the first).
   * @param frame The frame.
   */
  void on_message(std::string_view frame) override {
    boost::system::error_code error;
    const auto value = boost::json::parse(frame, error);
    const auto kind = error ? StreamFrame::OTHER : classify_stream_value(value);
    const bool login_reply = kind == StreamFrame::LOGIN_ACCEPTED || kind == StreamFrame::LOGIN_REFUSED;
    const bool reg_reply = kind == StreamFrame::REG_ACCEPTED || kind == StreamFrame::REG_REFUSED;
    if (
      trades_ != nullptr &&
      ((login_reply && pending_ != Pending::LOGIN) ||
        (reg_reply && pending_ != Pending::NOTICES && pending_ != Pending::TRADES))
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
        pending_ = Pending::NONE;
        confirm_open();
        if (!inbox_.given_up()) {
          inbox_.ready(true);
          if (subscribed_) {
            inbox_.resync();
          }
        }
        subscribed_ = true;
        register_trades();
        break;
      case StreamFrame::REG_REFUSED:
        if (pending_ == Pending::TRADES) {
          pending_ = Pending::NONE;
          trade_deadline_.cancel();
          trades_->give_up("Kiwoom refused the trade registration (REG of 0B)");
          break;
        }
        pending_ = Pending::NONE;
        inbox_.gave_up("Kiwoom refused the order-notice registration (REG)");
        give_up_trades("Kiwoom refused the order-notice registration (REG)");
        close();
        break;
      case StreamFrame::ORDER_NOTICE:
        inbox_.notice();
        break;
      case StreamFrame::OTHER:
        break;
    }
    if (trades_ != nullptr) {
      trades_->take(error ? nullptr : &value, today_in_seoul());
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
      drop_trades();
    }
  }

  /** @brief Marks the subscription lost, tells the thread host, and reconnects if a usable token is waiting. */
  void on_closed() override {
    inbox_.ready(false);
    drop_trades();
    thread_.closed();
    connect_if_waiting();
  }

  /** @brief Gives up for the run after the reconnect cap. */
  void on_gave_up() override {
    inbox_.gave_up("the Kiwoom order stream reached its reconnect limit");
    give_up_trades("the Kiwoom stream reached its reconnect limit");
  }

private:
  std::shared_ptr<NoticeSession> shared_this() {
    return std::static_pointer_cast<NoticeSession>(shared_from_this());
  }

  // Connects once nothing is open, the notices or the trades are live, and a token other than the refused one is
  // held.
  void connect_if_waiting() {
    if (
      waiting_ && !ended_ && (!inbox_.given_up() || (trades_ != nullptr && trades_->live())) && !token_.empty() &&
      token_ != refused_ && !connected_ && !connecting_ && !closing_
    ) {
      waiting_ = false;
      connect();
    }
  }

  // Sends the REG of 0B, once 00 is acknowledged, and retires the connection if no reply comes in time.
  void register_trades() {
    if (trades_ == nullptr || !trades_->subscribes()) {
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

  // A connection ended: nothing is in flight, and every lane lost its chain.
  void drop_trades() {
    pending_ = Pending::NONE;
    trade_deadline_.cancel();
    if (trades_ != nullptr) {
      trades_->lost();
    }
  }

  void give_up_trades(const char* reason) {
    if (trades_ != nullptr) {
      trades_->give_up(reason);
    }
  }

  // The reply awaited: LOGIN's, the REG of 00's, the REG of 0B's, or none.
  enum class Pending { NONE, LOGIN, NOTICES, TRADES };

  OrderNoticeInbox& inbox_;
  network::StreamThread& thread_;
  TradeTape* trades_;
  net::steady_timer trade_deadline_;
  Pending pending_{Pending::NONE};
  // The latest token, the one the last LOGIN carried, and the one LOGIN refused.
  std::string token_;
  std::string sent_;
  std::string refused_;
  bool waiting_{true};
  bool subscribed_{false};
  bool ended_{false};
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
      return;
    }
    host_.start(*client_, inbox_, tape_ != nullptr ? tape_->flow() : nullptr, [this] {
      const auto& config = client_->config();
      session_ = std::make_shared<stream_detail::NoticeSession>(
        host_.context(), tls_, config.ws_host(), config.ws_port(), inbox_, host_, tape_
      );
    });
  }

  /** @brief Hands the client's token to the stream when it has changed; on the loop's thread, between REST calls. */
  void prepare() {
    if (!session_ || !host_.running() || (inbox_.given_up() && (tape_ == nullptr || !tape_->live()))) {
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

private:
  ssl::context& tls_;
  std::string delivered_;
  OrderNoticeInbox inbox_;
  std::shared_ptr<stream_detail::NoticeSession> session_;
  // Last, so it is stopped and destroyed first.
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
 * It is not a `KiwoomOrderStream` to its users (the inheritance is private), so it is never destroyed as one.
 */
class KiwoomTradeStream : private KiwoomOrderStream {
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

} // namespace kiwoom
} // namespace algotradelib
