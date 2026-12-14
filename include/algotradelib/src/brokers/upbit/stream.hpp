#pragma once

// First, so the traits' specialization precedes the stream's start(), which instantiates it.
#include "./traits.hpp"

#include "./auth.hpp"

#include "../../core/order_stream.hpp"
#include "../../network/order_stream_base.hpp"
#include "../../network/wss_session.hpp"

#include <boost/json.hpp>

#include <chrono>
#include <memory>
#include <string>
#include <string_view>

namespace algotradelib {
namespace upbit {
namespace detail {

/** @brief What one frame of Upbit's private WebSocket means to the order stream. */
enum class MyOrderFrame {
  /** @brief The subscription list names `myOrder`. */
  SUBSCRIBED,
  /** @brief An `error` frame, or a subscription list without `myOrder`. */
  REFUSED,
  /** @brief A `myOrder` message: an order changed. */
  NOTICE,
  /** @brief Anything else, ignored (`{"status":"UP"}` among them). */
  OTHER
};

/**
 * @brief Classifies a frame of the private WebSocket in the default format.
 * @param frame The frame.
 * @param ticket The session's ticket; a subscription list carrying another ticket is `OTHER`.
 * @return What it means; `OTHER` for anything unreadable.
 */
inline MyOrderFrame classify_myorder_frame(std::string_view frame, std::string_view ticket) {
  boost::system::error_code error;
  const auto value = json::parse(frame, error);
  if (error || !value.is_object()) {
    return MyOrderFrame::OTHER;
  }
  const auto& object = value.get_object();
  if (object.contains("error")) {
    return MyOrderFrame::REFUSED;
  }
  const auto* type = object.if_contains("type");
  if (type != nullptr && type->is_string() && type->get_string() == "myOrder") {
    return MyOrderFrame::NOTICE;
  }
  const auto* method = object.if_contains("method");
  if (method == nullptr || !method->is_string() || method->get_string() != "LIST_SUBSCRIPTIONS") {
    return MyOrderFrame::OTHER;
  }
  const auto* echoed = object.if_contains("ticket");
  if (echoed != nullptr && (!echoed->is_string() || echoed->get_string() != ticket)) {
    return MyOrderFrame::OTHER;
  }
  const auto* result = object.if_contains("result");
  if (result != nullptr && result->is_array()) {
    for (const auto& entry : result->get_array()) {
      const auto* listed = entry.is_object() ? entry.get_object().if_contains("type") : nullptr;
      if (listed != nullptr && listed->is_string() && listed->get_string() == "myOrder") {
        return MyOrderFrame::SUBSCRIBED;
      }
    }
  }
  return MyOrderFrame::REFUSED;
}

/**
 * @brief The connection behind `UpbitOrderStream`: a fresh token on every upgrade, then `myOrder` on every market and
 *   the subscription list that confirms it, raising a notice per order message.
 *
 * Runs on the stream's thread and never touches the client; it logs nothing.
 */
class OrderStreamSession : public network::WssSession {
public:
  /**
   * @brief Constructs the session; nothing connects until `connect()`.
   * @param ioc The stream thread's context.
   * @param tls The TLS context; borrowed.
   * @param config The keys, copied.
   * @param inbox The stream's inbox; must outlive the session's handlers.
   * @param thread The stream's thread host, told when the session has closed.
   * @throws std::runtime_error if the token cannot be signed.
   */
  OrderStreamSession(
    net::io_context& ioc, ssl::context& tls, UpbitConfig config, OrderNoticeInbox& inbox, network::StreamThread& thread
  )
  : WssSession(ioc, tls, config.host(), config.port(), options()),
    config_(std::move(config)),
    ticket_(random_uuid()),
    inbox_(&inbox),
    thread_(&thread) {
    sign();
  }

  /**
   * @brief The transport options: path `/websocket/v1/private`, 8 reconnects with backoff 1-30 s, 15 s to the
   *   subscription list, 64 KiB frames, and no write carried across a reconnect.
   * @return The options.
   */
  static network::WssSessionOptions options() {
    network::WssSessionOptions options;
    options.target_ = "/websocket/v1/private";
    options.automatic_reconnect_ = true;
    options.reconnect_initial_ = std::chrono::seconds(1);
    options.reconnect_max_ = std::chrono::seconds(30);
    options.max_reconnect_attempts_ = 8;
    options.subscribe_deadline_ = std::chrono::seconds(15);
    options.max_message_size_ = 64 * 1024;
    options.max_queued_writes_ = 4;
    options.clear_writes_on_disconnect_ = true;
    return options;
  }

protected:
  /** @brief Pings after 30 s of silence and fails the read after 60 s, then subscribes and asks for the list. */
  void on_open() override {
    auto timeout = websocket::stream_base::timeout::suggested(beast::role_type::client);
    timeout.idle_timeout = std::chrono::seconds(60);
    timeout.keep_alive_pings = true;
    conn_->ws_.set_option(timeout);
    send(R"([{"ticket":")" + ticket_ + R"("},{"type":"myOrder"}])");
    send(R"([{"ticket":")" + ticket_ + R"("},{"method":"LIST_SUBSCRIPTIONS"}])");
  }

  /**
   * @brief Confirms on the subscription list (a resync from the second on); raises a notice per order message; gives
   *   up for the run on a refusal.
   * @param frame The frame.
   */
  void on_message(std::string_view frame) override {
    switch (classify_myorder_frame(frame, ticket_)) {
      case MyOrderFrame::SUBSCRIBED:
        confirm_open();
        inbox_->ready(true);
        if (subscribed_) {
          inbox_->resync();
        }
        subscribed_ = true;
        break;
      case MyOrderFrame::NOTICE:
        inbox_->notice();
        break;
      case MyOrderFrame::REFUSED:
        inbox_->gave_up("Upbit refused the myOrder subscription");
        close();
        break;
      case MyOrderFrame::OTHER:
        break;
    }
  }

  /** @brief Marks the subscription lost and signs the next upgrade's token (the arguments are not used). */
  void on_error(std::string_view, beast::error_code) override {
    inbox_->ready(false);
    sign();
  }

  /** @brief Marks the subscription lost, signs the next upgrade's token and tells the thread host. */
  void on_closed() override {
    inbox_->ready(false);
    sign();
    thread_->closed();
  }

  /** @brief Gives up for the run after the reconnect cap. */
  void on_gave_up() override {
    inbox_->gave_up("the Upbit order stream reached its reconnect cap");
  }

private:
  // Upbit wants a new nonce on every request, the upgrade included.
  void sign() {
    options_.headers_["Authorization"] = "Bearer " + token(config_, {}, random_uuid());
  }

  UpbitConfig config_;
  std::string ticket_;
  OrderNoticeInbox* inbox_;
  network::StreamThread* thread_;
  bool subscribed_{false};
};

} // namespace detail

/**
 * @brief Upbit's order stream (`myOrder` on the private WebSocket, every market): an order message tells the live loop
 *   to read the account now. It carries nothing else; see `order_stream_t`.
 *
 * The keys are read from the client in `start()`, on the loop's thread; `prepare()` has nothing to hand over. Upbit
 * keeps five private connections per account pocket and refuses a sixth.
 */
class UpbitOrderStream {
public:
  /** @brief How long after a notice Upbit's REST reads show it. */
  static constexpr std::chrono::seconds settle{1};

  /**
   * @brief Constructs a stream that connects nothing until `start()`.
   * @param context The TLS context; borrowed, must outlive the stream and not change after `start()`.
   * @param client The trading client the stream is bound to.
   * @param account The bound account (not used: the keys are the account).
   */
  UpbitOrderStream(ssl::context& context, std::shared_ptr<UpbitBlockingClient> client, const UpbitAccount& account)
  : context_(context), client_(std::move(client)) {
    static_cast<void>(account);
  }

  UpbitOrderStream(const UpbitOrderStream&) = delete;
  UpbitOrderStream& operator=(const UpbitOrderStream&) = delete;

  /** @brief Stops the stream. */
  ~UpbitOrderStream() {
    stop();
  }

  /** @brief Connects on the stream's thread, once; refuses (gives up) without a client or a paced one. */
  void start() {
    if (!client_) {
      inbox_.gave_up("the order stream has no client");
      return;
    }
    thread_.start(*client_, inbox_, [this] {
      session_ =
        std::make_shared<detail::OrderStreamSession>(thread_.context(), context_, client_->config(), inbox_, thread_);
      session_->connect();
    });
  }

  /** @brief Closes (waiting at most 2 s), joins the thread and drops the session; also when never started. */
  void stop() {
    thread_.stop([this] {
      session_->close();
    });
    session_.reset();
  }

  /**
   * @brief Returns the inbox the loop takes notices from.
   * @return The inbox.
   */
  OrderNoticeInbox& inbox() noexcept {
    return inbox_;
  }

  /** @brief Nothing to hand over: the keys do not change during a run. */
  void prepare() {}

private:
  ssl::context& context_;
  std::shared_ptr<UpbitBlockingClient> client_;
  OrderNoticeInbox inbox_;
  std::shared_ptr<detail::OrderStreamSession> session_;
  // Last, so its thread is joined before anything above is destroyed.
  network::StreamThread thread_;
};

} // namespace upbit
} // namespace algotradelib
