#pragma once

#include "./traits.hpp"

#include "../../core/book_slots.hpp"
#include "../../core/order_stream.hpp"
#include "../../network/order_stream_base.hpp"
#include "../../network/wss_session.hpp"
#include "../common/krx.hpp"

#include <boost/json.hpp>

#include <algorithm>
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
namespace tossinvest {
namespace detail {

/**
 * @brief Returns whether a symbol is Toss's domestic code: six characters, each an ASCII digit or uppercase letter
 *   (`005930`, `0101N0`).
 * @param symbol The symbol.
 * @return `true` for such a code.
 */
inline bool domestic_code(std::string_view symbol) {
  return symbol.size() == 6 && std::all_of(symbol.begin(), symbol.end(), [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z');
  });
}

/**
 * @brief Marks a streamed Toss book `indicative_` when its `received_at_`, or its `exchange_time_` where Toss sent
 *   one, falls inside KRX's auction windows (`krx::in_auction_window`), `false` otherwise; and sets `valid_until_` to
 *   the start of the next KRX auction window after the earlier of the two (`received_at_` alone without a stamp).
 *
 * Toss marks no phase, and its books merge KRX and NXT, so the rule is the clock's and fail-closed: NXT's
 * continuous books inside the windows are marked too.
 *
 * @param book The book, `received_at_` set.
 */
inline void mark_auction(DepthSnapshot& book) {
  book.indicative_ =
    krx::in_auction_window(book.received_at_) || (book.exchange_time_ && krx::in_auction_window(*book.exchange_time_));
  book.valid_until_ = krx::next_auction_start(
    book.exchange_time_ ? std::min(*book.exchange_time_, book.received_at_) : book.received_at_
  );
}

/**
 * @brief Returns whether a frame is an order notice of an account: a `message` on `personal:order:{account}`.
 * @param frame The frame.
 * @param account The account sequence, as declared.
 * @return `true` for such a notice; its `data` is not read.
 */
inline bool order_notice(const boost::json::object& frame, std::string_view account) {
  const auto* type = frame.if_contains("type");
  const auto* topic = frame.if_contains("topic");
  if (
    account.empty() || type == nullptr || !type->is_string() || type->get_string() != "message" || topic == nullptr ||
    !topic->is_string()
  ) {
    return false;
  }
  const std::string_view name = topic->get_string();
  constexpr std::string_view prefix = "personal:order:";
  return name.size() == prefix.size() + account.size() && name.substr(0, prefix.size()) == prefix &&
    name.substr(prefix.size()) == account;
}

/**
 * @brief The session behind `TossOrderStream` and `TossDepthStream`: one WSS connection with the REST token as its
 *   bearer, one declaration of `personal:order` and `orderbook:kr` (the parts still live), notices into the inbox, each
 *   book frame put on its code's lanes, and `PING` every `ping_interval_`.
 *
 * It connects once it holds a token. A token handed over while a connection exists or is being made waits until
 * that connection ends. `auth-revoked` closes the connection until a token other than the refused one arrives. A
 * refused part gives up alone; a declaration error of ours or the reconnect cap gives up both, and the session ends
 * once nothing it carries is live. It never touches the client and logs nothing.
 */
class TossSession : public network::WssSession {
public:
  /**
   * @brief Constructs a session that connects nothing until `use_token`.
   * @param ioc The stream's context.
   * @param tls The TLS context; borrowed.
   * @param host The host.
   * @param port The port.
   * @param inbox The notices; must outlive the session.
   * @param books The books, or null for none; must outlive the session.
   * @param thread The thread host, told when the session has ended; must outlive the session.
   * @param lanes Each lane's code and number, sorted by code; empty without books.
   * @param account The account sequence whose notices are declared, or empty for none.
   * @param options The transport options.
   */
  TossSession(
    net::io_context& ioc, ssl::context& tls, std::string host, std::string port, OrderNoticeInbox& inbox,
    BookSlots* books, network::StreamThread& thread, std::vector<std::pair<std::string, std::size_t>> lanes,
    std::string account, network::WssSessionOptions options = TossSession::options()
  )
  : WssSession(ioc, tls, std::move(host), std::move(port), std::move(options)),
    inbox_(inbox),
    books_(books),
    thread_(thread),
    lanes_(std::move(lanes)),
    account_(std::move(account)),
    retry_(strand_),
    ping_(strand_) {
    for (std::size_t index = 0; index < lanes_.size(); ++index) {
      if (index == 0 || lanes_[index].first != lanes_[index - 1].first) {
        codes_.push_back(lanes_[index].first);
      }
    }
  }

  /**
   * @brief The transport options: `/ws/v1`, reconnects 1-30 s capped at 8, 15 s to the acknowledgement, 1 MiB frames,
   *   at most 4 queued writes, and no write carried across connections.
   * @return The options.
   */
  static network::WssSessionOptions options() {
    network::WssSessionOptions options;
    options.target_ = "/ws/v1";
    options.automatic_reconnect_ = true;
    options.reconnect_initial_ = std::chrono::seconds(1);
    options.reconnect_max_ = std::chrono::seconds(30);
    options.max_reconnect_attempts_ = 8;
    options.subscribe_deadline_ = std::chrono::seconds(15);
    options.max_message_size_ = 1024 * 1024;
    options.max_queued_writes_ = 4;
    options.clear_writes_on_disconnect_ = true;
    return options;
  }

  /**
   * @brief Hands over the REST token, from any thread: it becomes the bearer at once with no connection open or
   *   being made, else when the connection ends; connects if waiting for one other than the token refused.
   * @param token The token.
   */
  void use_token(std::string token) {
    net::post(strand_, [self = shared_this(), token = std::move(token)]() mutable {
      if (self->ended_) {
        return;
      }
      self->token_ = std::move(token);
      if (!self->connected_ && !self->connecting_ && !self->closing_) {
        self->promote();
      }
      self->connect_if_waiting();
    });
  }

  /** @brief Ends the session for good, from any thread: nothing reconnects, and `on_closed` tells the thread host. */
  void end() {
    net::post(strand_, [self = shared_this()] {
      self->end_now();
    });
  }

  /** @brief How long after `rate-limit-exceeded` the declaration is sent again; set before `use_token`. */
  std::chrono::milliseconds retry_delay_{std::chrono::seconds(1)};
  /** @brief How often `PING` is sent on a connection, whatever arrives; set before `use_token`. */
  std::chrono::milliseconds ping_interval_{std::chrono::seconds(60)};
  /** @brief How long a connection may receive nothing before it fails; set before `use_token`. */
  std::chrono::milliseconds idle_timeout_{std::chrono::seconds(150)};

protected:
  /** @brief Records the bearer sent, sets the idle timeout (no keep-alive pings), declares and starts `PING`. */
  void on_open() override {
    sent_ = held_;
    acknowledged_here_ = false;
    auto timeout = websocket::stream_base::timeout::suggested(beast::role_type::client);
    timeout.idle_timeout = idle_timeout_;
    timeout.keep_alive_pings = false;
    conn_->ws_.set_option(timeout);
    send(declaration());
    arm_ping();
  }

  /**
   * @brief Answers a frame by its top-level `type`: an acknowledgement, a notice or a book, an error; `pong` and any
   *   other type are ignored. Nothing it does throws out of it.
   * @param frame The frame.
   */
  void on_message(std::string_view frame) override {
    try {
      take(frame);
    } catch (...) {
      // Only an allocation or a lock can throw here; a throw would end the thread and give up both parts, so the
      // frame, which may have carried any lane, empties every lane instead.
      try {
        dropped();
      } catch (...) {
      }
    }
  }

  /**
   * @brief Ends the connection's timers and lanes, and promotes a waiting token, after a failed stage; a refused send
   *   (the socket still open) fails the connection instead, so the reconnect declares again.
   * @param stage The stage.
   * @param error The error.
   */
  void on_error(std::string_view stage, beast::error_code error) override {
    if (stage == "send") {
      if (connected_ && !closing_) {
        fail("queue", error);
      }
      return;
    }
    connection_ended();
  }

  /**
   * @brief Ends the connection's timers and lanes and promotes a waiting token; tells the thread host once the session
   *   has ended, else reconnects if waiting for a usable token.
   */
  void on_closed() override {
    connection_ended();
    if (ended_) {
      thread_.closed();
      return;
    }
    connect_if_waiting();
  }

  /** @brief Gives up both parts after the reconnect cap. */
  void on_gave_up() override {
    inbox_.gave_up("the Toss order stream reached its reconnect cap");
    if (books_ != nullptr) {
      books_->give_up("the Toss book stream reached its reconnect cap");
    }
  }

private:
  std::shared_ptr<TossSession> shared_this() {
    return std::static_pointer_cast<TossSession>(shared_from_this());
  }

  bool notices_live() const {
    return !account_.empty() && !inbox_.given_up();
  }

  bool books_live() const {
    return books_ != nullptr && !codes_.empty() && !books_->given_up();
  }

  // The parts still live, as one full-replace declaration.
  std::string declaration() const {
    boost::json::array items;
    if (notices_live()) {
      items.push_back(boost::json::object{{"type", "personal:order"}, {"codes", boost::json::array{account_}}});
    }
    if (books_live()) {
      boost::json::array codes;
      for (const auto& code : codes_) {
        codes.emplace_back(code);
      }
      items.push_back(boost::json::object{{"type", "orderbook:kr"}, {"codes", std::move(codes)}});
    }
    return boost::json::serialize(items);
  }

  void take(std::string_view frame) {
    boost::system::error_code error;
    const auto value = boost::json::parse(frame, error);
    const auto* object = error ? nullptr : value.if_object();
    const auto* type = object != nullptr ? object->if_contains("type") : nullptr;
    if (type == nullptr || !type->is_string() || type->get_string().empty()) {
      // Unreadable, it may have been any lane's newest book.
      dropped();
      return;
    }
    const std::string_view kind = type->get_string();
    if (kind == "subscriptions") {
      acknowledge(*object);
    } else if (kind == "message") {
      if (order_notice(*object, account_)) {
        if (notices_live()) {
          inbox_.notice();
        }
      } else if (!personal(*object)) {
        put_book(*object);
      }
    } else if (kind == "error") {
      answer_error(*object);
    }
  }

  static bool personal(const boost::json::object& frame) {
    const auto* topic = frame.if_contains("topic");
    return topic != nullptr && topic->is_string() && std::string_view(topic->get_string()).substr(0, 9) == "personal:";
  }

  // Each live part is kept when every key it declared is subscribed and none rejected, and gives up alone
  // otherwise; a part kept confirms the connection, and with none kept the session ends.
  void acknowledge(const boost::json::object& frame) {
    const auto* subscribed = frame.if_contains("subscribed");
    const auto* rejected = frame.if_contains("rejected");
    const bool readable =
      subscribed != nullptr && subscribed->is_array() && (rejected == nullptr || rejected->is_array());
    std::vector<std::string_view> keys;
    std::vector<std::string_view> refused;
    if (readable) {
      for (const auto& key : subscribed->get_array()) {
        if (key.is_string()) {
          keys.emplace_back(key.get_string());
        }
      }
      if (rejected != nullptr) {
        for (const auto& item : rejected->get_array()) {
          const auto* target = item.is_object() ? item.get_object().if_contains("target") : nullptr;
          if (target != nullptr && target->is_string()) {
            refused.emplace_back(target->get_string());
          }
        }
      }
    }
    std::sort(keys.begin(), keys.end());
    std::sort(refused.begin(), refused.end());
    const auto kept = [&](const std::string& key) {
      return std::binary_search(keys.begin(), keys.end(), std::string_view(key)) &&
        !std::binary_search(refused.begin(), refused.end(), std::string_view(key));
    };
    const bool notices = notices_live() && readable && kept("personal:order:" + account_);
    bool books = books_live() && readable;
    for (std::size_t index = 0; books && index < codes_.size(); ++index) {
      books = kept(std::string(topic_prefix) + codes_[index]);
    }
    if (notices_live() && !notices) {
      inbox_.gave_up("Toss refused the order-notice subscription");
    }
    if (books_live() && !books) {
      books_->give_up("Toss refused a book subscription");
    }
    if (!notices && !books) {
      end_now();
      return;
    }
    if (books) {
      for (const auto& lane : lanes_) {
        books_->acknowledged(lane.second);
      }
    }
    if (notices) {
      inbox_.ready(true);
      if (!acknowledged_here_ && acknowledged_before_) {
        // Notices are lossless only within one connection.
        inbox_.resync();
      }
      acknowledged_here_ = true;
      acknowledged_before_ = true;
    }
    confirm_open();
  }

  void put_book(const boost::json::object& frame) {
    if (!books_live()) {
      return;
    }
    const auto* topic = frame.if_contains("topic");
    const std::string_view name = topic != nullptr && topic->is_string() ? topic->get_string() : std::string_view();
    if (name.substr(0, topic_prefix.size()) != topic_prefix || !domestic_code(name.substr(topic_prefix.size()))) {
      dropped();
      return;
    }
    const auto code = name.substr(topic_prefix.size());
    const auto first = std::lower_bound(lanes_.begin(), lanes_.end(), code, [](const auto& lane, std::string_view key) {
      return std::string_view(lane.first) < key;
    });
    auto last = first;
    while (last != lanes_.end() && last->first == code) {
      ++last;
    }
    if (first == last) {
      return;
    }
    std::optional<DepthSnapshot> book;
    const auto* data = frame.if_contains("data");
    // A `timestamp` other than a date-time string, `null` or absent leaves the book without its cutoff: not put.
    const auto* stamp = data != nullptr && data->is_object() ? data->get_object().if_contains("timestamp") : nullptr;
    if (data != nullptr && data->is_object() && (stamp == nullptr || stamp->is_null() || stamp->is_string())) {
      try {
        // Toss's Korean books merge KRX and NXT (`TossClient::instrument_venue`).
        book = read_book(data->get_object(), InstrumentId{Country::KR, Venue::COMBINED, std::string(code)});
        mark_auction(*book);
      } catch (...) {
        book.reset();
      }
    }
    try {
      for (auto lane = first; lane != last; ++lane) {
        if (book) {
          books_->put(lane->second, *book);
        } else {
          dropped(lane->second);
        }
      }
    } catch (...) {
      // A book not put on every lane of its code: none of them keeps the book it replaces, even one already given it.
      try {
        for (auto lane = first; lane != last; ++lane) {
          dropped(lane->second);
        }
      } catch (...) {
      }
    }
  }

  void answer_error(const boost::json::object& frame) {
    const auto* error = frame.if_contains("error");
    const auto* code = error != nullptr && error->is_object() ? error->get_object().if_contains("code") : nullptr;
    const std::string_view name = code != nullptr && code->is_string() ? code->get_string() : std::string_view();
    if (name == "server-shutdown") {
      // The server closes next, and the connection reconnects as after any close.
      return;
    }
    if (name == "rate-limit-exceeded") {
      arm_retry();
    } else if (name == "auth-revoked") {
      refused_ = sent_;
      waiting_ = true;
      close();
    } else if (name == "internal-error") {
      fail("internal-error", boost::system::errc::make_error_code(boost::system::errc::protocol_error));
    } else {
      inbox_.gave_up("Toss refused the subscription declaration");
      if (books_ != nullptr) {
        books_->give_up("Toss refused the subscription declaration");
      }
      end_now();
    }
  }

  // A connection ended (the teardown hooks, before any reconnect): its timers stop, its lanes are lost, the notices
  // wait for the next acknowledgement, and a waiting token becomes the next bearer.
  void connection_ended() {
    retry_.cancel();
    ping_.cancel();
    inbox_.ready(false);
    lost();
    promote();
  }

  void promote() {
    if (ended_ || token_.empty()) {
      return;
    }
    held_ = std::move(token_);
    token_.clear();
    options_.headers_["Authorization"] = "Bearer " + held_;
  }

  // Connects once nothing is open, a part is live, and a token other than the refused one is held.
  void connect_if_waiting() {
    if (
      waiting_ && !ended_ && (notices_live() || books_live()) && !held_.empty() && held_ != refused_ && !connected_ &&
      !connecting_ && !closing_
    ) {
      waiting_ = false;
      connect();
    }
  }

  void end_now() {
    ended_ = true;
    retry_.cancel();
    ping_.cancel();
    token_.clear();
    close();
  }

  // The declaration again after `rate-limit-exceeded`, on the same connection only.
  void arm_retry() {
    retry_.expires_after(retry_delay_);
    retry_.async_wait([self = shared_this(), conn = conn_](beast::error_code error) {
      if (!error && conn != nullptr && conn == self->conn_ && !self->ended_) {
        self->send(self->declaration());
      }
    });
  }

  // `PING` every `ping_interval_` while this connection lasts.
  void arm_ping() {
    ping_.expires_after(ping_interval_);
    ping_.async_wait([self = shared_this(), conn = conn_](beast::error_code error) {
      if (!error && conn != nullptr && conn == self->conn_ && !self->ended_) {
        self->send("PING");
        self->arm_ping();
      }
    });
  }

  // Each at the store's clock, read under its lock. Every lane, until its next acknowledgement and book.
  void lost() {
    if (books_ != nullptr) {
      books_->lost();
    }
  }

  // A frame that names no recoverable lane: every lane, until its next book.
  void dropped() {
    if (books_live()) {
      books_->dropped();
    }
  }

  // A lane's frame whose book does not parse: that lane, until its next book.
  void dropped(std::size_t lane) {
    books_->dropped(lane);
  }

  static constexpr std::string_view topic_prefix = "orderbook:kr:";

  OrderNoticeInbox& inbox_;
  BookSlots* books_;
  network::StreamThread& thread_;
  std::vector<std::pair<std::string, std::size_t>> lanes_;
  std::vector<std::string> codes_;
  std::string account_;
  net::steady_timer retry_;
  net::steady_timer ping_;
  // The token waiting for the connection to end, the bearer for the next upgrade, the one the last upgrade sent, and
  // the one `auth-revoked` refused.
  std::string token_;
  std::string held_;
  std::string sent_;
  std::string refused_;
  bool waiting_{true};
  bool ended_{false};
  bool acknowledged_here_{false};
  bool acknowledged_before_{false};
};

} // namespace detail

/**
 * @brief Toss's order stream (`BrokerTraits<TossBlockingClient>::OrderStream`): each `personal:order` notice of the
 *   account on `wss://openapi-ws.tossinvest.com/ws/v1` tells the live loop to read now.
 *
 * - The TLS context must verify the peer against trusted roots (`set_default_verify_paths`, `verify_peer`).
 * - Its bearer is the REST token the client already holds, read by `prepare()`; it never requests one. Toss allows two
 *   connections per account and a third closes the oldest, so a run, a recorder and a check on one account evict each
 *   other; a new token revokes the old, which costs one reconnect and one read.
 *
 * See `order_stream_t` for the contract.
 */
class TossOrderStream {
public:
  /** @brief Until Toss's REST lag after a notice is measured. */
  static constexpr std::chrono::seconds settle{1};

  /**
   * @brief Constructs a stream that does nothing until `start()`.
   * @param tls The TLS context; borrowed, must outlive the stream and must not change after `start()`.
   * @param client The trading client; its token is read by `prepare()` only.
   * @param account The account sequence whose notices are declared.
   */
  TossOrderStream(ssl::context& tls, std::shared_ptr<TossBlockingClient> client, const std::int64_t& account)
  : client_(std::move(client)), tls_(tls), account_(account > 0 ? std::to_string(account) : std::string()) {
    if (account_.empty()) {
      inbox_.gave_up("the Toss order stream has no account");
    }
  }

  TossOrderStream(const TossOrderStream&) = delete;
  TossOrderStream& operator=(const TossOrderStream&) = delete;

  /** @brief Stops the stream. */
  ~TossOrderStream() {
    stop();
  }

  /** @brief Starts the thread, once; with no client, or a client without a rate-limit budget, it gives up instead. */
  void start() {
    if (!client_) {
      inbox_.gave_up("the Toss order stream has no client");
      if (books_ != nullptr) {
        books_->give_up("the Toss book stream has no client");
      }
      return;
    }
    if (books_ != nullptr && lanes_.empty()) {
      books_->give_up("the Toss book stream has no symbols");
    }
    host_.start(*client_, inbox_, nullptr, books_, [this] {
      session_ = std::make_shared<detail::TossSession>(
        host_.context(), tls_, "openapi-ws.tossinvest.com", "443", inbox_, books_, host_, lanes_, account_
      );
    });
  }

  /** @brief Hands the client's token to the stream when it has changed; on the loop's thread, between REST calls. */
  void prepare() {
    const bool live = !inbox_.given_up() || (books_ != nullptr && !books_->given_up());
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

  /** @brief Ends the session (waiting at most 2 s for its close), stops the thread and drops the session. */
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
  /** @brief The books the session declares beside the notices; null without books. */
  BookSlots* books_{nullptr};
  /** @brief Each book lane's code and number, sorted by code. */
  std::vector<std::pair<std::string, std::size_t>> lanes_;

private:
  std::shared_ptr<TossBlockingClient> client_;
  ssl::context& tls_;
  std::string account_;
  std::string delivered_;
  OrderNoticeInbox inbox_;
  std::shared_ptr<detail::TossSession> session_;
  // Last, so it is stopped and destroyed first.
  network::StreamThread host_;
};

/**
 * @brief Toss's order stream with books (`BrokerTraits<TossBlockingClient>::DepthStream`): beside the notices, each
 *   subscribed Korean instrument's whole book from `orderbook:kr` on the same connection, one `DepthSnapshot` per
 *   frame, into `books()`.
 *
 * - A book is KRX and NXT merged by price (`Venue::COMBINED`) and may look crossed or locked (`spread()` zero or
 *   negative); it is kept as sent. `exchange_time_` is when the book last changed, not when the frame was sent.
 * - Toss sends no book on subscribing: a lane has no book until its book next changes, which may take minutes.
 * - A book received or stamped inside KRX's auction windows is marked `indicative_` (`detail::mark_auction`).
 * - A book serves no bar ending at or after the opening of the next KRX auction window after the earlier of its stamp
 *   and its receipt (`valid_until_`); a closed connection leaves every lane without a top until its next
 *   acknowledgement and book, and a malformed frame its lanes, or every lane when it names none, until their next book.
 * - One refused code gives up every lane for the run, and never the notices; a refused account gives up the notices
 *   and never the books.
 *
 * See `order_stream_t` and `is_depth_stream` for the contract. It is not a `TossOrderStream` to its users (the
 * inheritance is private), so it is never destroyed as one.
 */
class TossDepthStream : private TossOrderStream {
public:
  using TossOrderStream::inbox;
  using TossOrderStream::prepare;
  using TossOrderStream::settle;
  using TossOrderStream::start;
  using TossOrderStream::stop;

  /** @brief The most distinct codes one connection subscribes: 100 a connection, the notices' account among them. */
  static constexpr std::size_t max_symbols = 99;

  /**
   * @brief Constructs a stream that does nothing until `start()`.
   * @param tls The TLS context; borrowed, must outlive the stream and must not change after `start()`.
   * @param client The trading client; its token is read by `prepare()` only.
   * @param account The account sequence whose notices are declared.
   */
  TossDepthStream(ssl::context& tls, std::shared_ptr<TossBlockingClient> client, const std::int64_t& account)
  : TossOrderStream(tls, std::move(client), account) {
    this->books_ = &slots_;
  }

  /** @brief Stops the stream before the books are destroyed. */
  ~TossDepthStream() {
    this->stop();
  }

  /**
   * @brief Returns whether a lane is one Toss streams: a Korean instrument with Toss's six-character domestic code
   *   (digits and uppercase letters). The venue is not checked.
   * @param instrument The instrument.
   * @return `true` for such a lane.
   */
  static bool accepts(const InstrumentId& instrument) {
    return instrument.country_ == Country::KR && detail::domestic_code(instrument.symbol_);
  }

  /**
   * @brief Takes the lanes (lane `i` is `universe[i]`; lanes sharing a code share its books); call once, before
   *   `start()`. The books give up instead, and only the notices are declared, with no symbols, a lane `accepts`
   *   refuses, or more than `max_symbols` distinct codes.
   * @param universe The instruments.
   */
  void set_books(const std::vector<InstrumentId>& universe) {
    const char* refusal = universe.empty() ? "the Toss book stream has no symbols" : nullptr;
    std::vector<std::pair<std::string, std::size_t>> lanes;
    for (std::size_t lane = 0; lane < universe.size() && refusal == nullptr; ++lane) {
      if (!accepts(universe[lane])) {
        refusal = "a book lane is not a Toss domestic code (KR, six digits or uppercase letters)";
      }
      lanes.emplace_back(universe[lane].symbol_, lane);
    }
    std::sort(lanes.begin(), lanes.end());
    std::size_t codes = 0;
    for (std::size_t index = 0; index < lanes.size(); ++index) {
      codes += index == 0 || lanes[index].first != lanes[index - 1].first ? 1 : 0;
    }
    if (refusal == nullptr && codes > max_symbols) {
      refusal = "more codes than Toss streams on one connection beside the notices (99)";
    }
    slots_.set_lanes(universe.size());
    if (refusal != nullptr) {
      lanes.clear();
      slots_.give_up(refusal);
    }
    this->lanes_ = std::move(lanes);
  }

  /**
   * @brief Returns the books.
   * @return The books.
   */
  BookSlots& books() noexcept {
    return slots_;
  }

private:
  BookSlots slots_;
};

} // namespace tossinvest
} // namespace algotradelib
