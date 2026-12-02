#pragma once

#include "./traits.hpp"

#include "../../core/order_stream.hpp"
#include "../../network/order_stream_base.hpp"
#include "../../network/wss_session.hpp"

#include <boost/json.hpp>

#include <charconv>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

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
 * @brief Classifies a frame from Kiwoom's WebSocket by `trnm`, `return_code` (a number or a string of digits) and the
 *   `type` of each `REAL` row; nothing else is read.
 * @param frame The frame.
 * @return What it means; `OTHER` for anything else, a `LOGIN` or `REG` without a readable `return_code` included.
 */
inline StreamFrame classify_stream_frame(std::string_view frame) {
  namespace json = boost::json;
  boost::system::error_code error;
  const auto value = json::parse(frame, error);
  const auto* object = error ? nullptr : value.if_object();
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

namespace stream_detail {

/**
 * @brief The session behind `KiwoomOrderStream`: LOGIN with the REST token, REG for `00`, PING echoed, and only
 *   notices, resyncs, readiness and give-ups to the inbox.
 *
 * It connects once it holds a token. A refused LOGIN closes the connection until a different token arrives; a
 * refused REG, or `max_reconnect_attempts_` reconnects in a row, gives up for the run.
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
   */
  NoticeSession(
    net::io_context& ioc, ssl::context& tls, std::string host, std::string port, OrderNoticeInbox& inbox,
    network::StreamThread& thread
  )
  : WssSession(ioc, tls, std::move(host), std::move(port), options()), inbox_(inbox), thread_(thread) {}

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
    send(boost::json::serialize(boost::json::object{{"trnm", "LOGIN"}, {"token", sent_}}));
  }

  /**
   * @brief Answers a frame, and raises a notice for an order notice.
   * @param frame The frame.
   */
  void on_message(std::string_view frame) override {
    switch (classify_stream_frame(frame)) {
      case StreamFrame::PING:
        send(std::string(frame));
        break;
      case StreamFrame::LOGIN_ACCEPTED:
        send(R"({"trnm":"REG","grp_no":"1","refresh":"1","data":[{"item":[""],"type":["00"]}]})");
        break;
      case StreamFrame::LOGIN_REFUSED:
        refused_ = sent_;
        waiting_ = true;
        close();
        break;
      case StreamFrame::REG_ACCEPTED:
        confirm_open();
        inbox_.ready(true);
        if (subscribed_) {
          inbox_.resync();
        }
        subscribed_ = true;
        break;
      case StreamFrame::REG_REFUSED:
        inbox_.gave_up("Kiwoom refused the order-notice registration (REG)");
        close();
        break;
      case StreamFrame::ORDER_NOTICE:
        inbox_.notice();
        break;
      case StreamFrame::OTHER:
        break;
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
    }
  }

  /** @brief Marks the subscription lost, tells the thread host, and reconnects if a usable token is waiting. */
  void on_closed() override {
    inbox_.ready(false);
    thread_.closed();
    connect_if_waiting();
  }

  /** @brief Gives up for the run after the reconnect cap. */
  void on_gave_up() override {
    inbox_.gave_up("the Kiwoom order stream reached its reconnect limit");
  }

private:
  std::shared_ptr<NoticeSession> shared_this() {
    return std::static_pointer_cast<NoticeSession>(shared_from_this());
  }

  // Connects once nothing is open and a token other than the refused one is held.
  void connect_if_waiting() {
    if (
      waiting_ && !ended_ && !inbox_.given_up() && !token_.empty() && token_ != refused_ && !connected_ &&
      !connecting_ && !closing_
    ) {
      waiting_ = false;
      connect();
    }
  }

  OrderNoticeInbox& inbox_;
  network::StreamThread& thread_;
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
  : tls_(tls), client_(std::move(client)) {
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
      return;
    }
    host_.start(*client_, inbox_, [this] {
      const auto& config = client_->config();
      session_ = std::make_shared<stream_detail::NoticeSession>(
        host_.context(), tls_, config.ws_host(), config.ws_port(), inbox_, host_
      );
    });
  }

  /** @brief Hands the client's token to the stream when it has changed; on the loop's thread, between REST calls. */
  void prepare() {
    if (!session_ || !host_.running() || inbox_.given_up()) {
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

private:
  ssl::context& tls_;
  std::shared_ptr<KiwoomBlockingClient> client_;
  std::string delivered_;
  OrderNoticeInbox inbox_;
  std::shared_ptr<stream_detail::NoticeSession> session_;
  // Last, so it is stopped and destroyed first.
  network::StreamThread host_;
};

} // namespace kiwoom
} // namespace algotradelib
