#pragma once

// First, so the traits' specialization precedes the stream's start(), which instantiates it.
#include "./traits.hpp"

#include "../../core/order_stream.hpp"
#include "../../network/order_stream_base.hpp"
#include "../../network/wss_session.hpp"

#include <boost/json.hpp>

#include <chrono>
#include <memory>
#include <string>
#include <string_view>

namespace algotradelib {
namespace alpaca {
namespace detail {

/** @brief What one frame of Alpaca's `/stream` means to the order stream. */
enum class StreamFrame {
  /** @brief The keys were accepted: listen next. */
  AUTHORIZED,
  /** @brief The keys were refused, or the listen acknowledgement leaves out `trade_updates`. */
  REFUSED,
  /** @brief The listen acknowledgement lists `trade_updates`. */
  LISTENING,
  /** @brief A `trade_updates` message: an order changed. */
  NOTICE,
  /** @brief Anything else, ignored (Alpaca closes after its `error` action). */
  OTHER
};

/**
 * @brief Classifies a frame, text or binary alike, by its `stream` and, for authorization and listening, its `data`.
 * @param frame The frame.
 * @return What it means; `OTHER` for anything unreadable.
 */
inline StreamFrame classify_stream_frame(std::string_view frame) {
  boost::system::error_code error;
  const auto value = json::parse(frame, error);
  if (error || !value.is_object()) {
    return StreamFrame::OTHER;
  }
  const auto* stream = value.get_object().if_contains("stream");
  const auto* data = value.get_object().if_contains("data");
  if (stream == nullptr || !stream->is_string()) {
    return StreamFrame::OTHER;
  }
  if (stream->get_string() == "trade_updates") {
    return StreamFrame::NOTICE;
  }
  if (data == nullptr || !data->is_object()) {
    return StreamFrame::OTHER;
  }
  if (stream->get_string() == "authorization") {
    const auto* status = data->get_object().if_contains("status");
    if (status == nullptr || !status->is_string()) {
      return StreamFrame::OTHER;
    }
    if (status->get_string() == "authorized") {
      return StreamFrame::AUTHORIZED;
    }
    return status->get_string() == "unauthorized" ? StreamFrame::REFUSED : StreamFrame::OTHER;
  }
  if (stream->get_string() == "listening") {
    const auto* streams = data->get_object().if_contains("streams");
    if (streams != nullptr && streams->is_array()) {
      for (const auto& name : streams->get_array()) {
        if (name.is_string() && name.get_string() == "trade_updates") {
          return StreamFrame::LISTENING;
        }
      }
    }
    return StreamFrame::REFUSED;
  }
  return StreamFrame::OTHER;
}

/**
 * @brief The connection behind `AlpacaOrderStream`: auth, then listen to `trade_updates`, raising a notice per update.
 *
 * Runs on the stream's thread and never touches the client; it logs nothing.
 */
class OrderStreamSession : public network::WssSession {
public:
  /**
   * @brief Constructs the session; nothing connects until `connect()`.
   * @param ioc The stream thread's context.
   * @param tls The TLS context; borrowed.
   * @param host The trading host.
   * @param port The port.
   * @param auth The serialized auth message, holding the keys.
   * @param inbox The stream's inbox; must outlive the session's handlers.
   * @param thread The stream's thread host, told when the session has closed.
   */
  OrderStreamSession(
    net::io_context& ioc, ssl::context& tls, std::string host, std::string port, std::string auth,
    OrderNoticeInbox& inbox, network::StreamThread& thread
  )
  : WssSession(ioc, tls, std::move(host), std::move(port), options()),
    auth_(std::move(auth)),
    inbox_(&inbox),
    thread_(&thread) {}

  /**
   * @brief The transport options: path `/stream`, 8 reconnects with backoff 1-30 s, 15 s to the listen
   *   acknowledgement, 64 KiB frames, and no write carried across a reconnect.
   * @return The options.
   */
  static network::WssSessionOptions options() {
    network::WssSessionOptions options;
    options.target_ = "/stream";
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
  /** @brief Pings after 30 s of silence and fails the read after 60 s, then sends the auth message. */
  void on_open() override {
    auto timeout = websocket::stream_base::timeout::suggested(beast::role_type::client);
    timeout.idle_timeout = std::chrono::seconds(60);
    timeout.keep_alive_pings = true;
    conn_->ws_.set_option(timeout);
    send(auth_);
  }

  /**
   * @brief Listens once authorized; confirms on the acknowledgement (a resync from the second subscription on);
   *   raises a notice per update; gives up for the run on a refusal.
   * @param frame The frame.
   */
  void on_message(std::string_view frame) override {
    switch (classify_stream_frame(frame)) {
      case StreamFrame::AUTHORIZED:
        send(R"({"action":"listen","data":{"streams":["trade_updates"]}})");
        break;
      case StreamFrame::LISTENING:
        confirm_open();
        inbox_->ready(true);
        if (subscribed_) {
          inbox_->resync();
        }
        subscribed_ = true;
        break;
      case StreamFrame::NOTICE:
        inbox_->notice();
        break;
      case StreamFrame::REFUSED:
        inbox_->gave_up("Alpaca refused the keys or the trade_updates stream");
        close();
        break;
      case StreamFrame::OTHER:
        break;
    }
  }

  /**
   * @brief Marks the subscription lost (the arguments are not used).
   */
  void on_error(std::string_view, beast::error_code) override {
    inbox_->ready(false);
  }

  /** @brief Marks the subscription lost and tells the thread host. */
  void on_closed() override {
    inbox_->ready(false);
    thread_->closed();
  }

  /** @brief Gives up for the run after the reconnect cap. */
  void on_gave_up() override {
    inbox_->gave_up("the Alpaca order stream reached its reconnect cap");
  }

private:
  std::string auth_;
  OrderNoticeInbox* inbox_;
  network::StreamThread* thread_;
  bool subscribed_{false};
};

} // namespace detail

/**
 * @brief Alpaca's order stream (`trade_updates` on the trading host's `/stream`): an order event tells the live loop
 *   to read the account now. It carries nothing else; see `order_stream_t`.
 *
 * Paper or live follows the client's config. The keys are read from the client in `start()`, on the loop's thread;
 * `prepare()` has nothing to hand over. Paper's REST reads showed a fill within 1 s of its notice.
 */
class AlpacaOrderStream {
public:
  /** @brief How long after a notice Alpaca's REST reads show it. */
  static constexpr std::chrono::seconds settle{1};

  /**
   * @brief Constructs a stream that connects nothing until `start()`.
   * @param context The TLS context; borrowed, must outlive the stream and not change after `start()`.
   * @param client The trading client the stream is bound to.
   * @param account The bound account (not used: the keys are the account).
   */
  AlpacaOrderStream(ssl::context& context, std::shared_ptr<AlpacaBlockingClient> client, const AlpacaAccount& account)
  : context_(context), client_(std::move(client)) {
    static_cast<void>(account);
  }

  AlpacaOrderStream(const AlpacaOrderStream&) = delete;
  AlpacaOrderStream& operator=(const AlpacaOrderStream&) = delete;

  /** @brief Stops the stream. */
  ~AlpacaOrderStream() {
    stop();
  }

  /** @brief Connects on the stream's thread, once; refuses (gives up) without a client or a paced one. */
  void start() {
    if (!client_) {
      inbox_.gave_up("the order stream has no client");
      return;
    }
    thread_.start(*client_, inbox_, [this] {
      const auto& config = client_->config();
      auto auth = json::serialize(json::object{{"action", "auth"}, {"key", config.key()}, {"secret", config.secret()}});
      session_ = std::make_shared<detail::OrderStreamSession>(
        thread_.context(), context_, config.trading_host(), config.port(), std::move(auth), inbox_, thread_
      );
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
  std::shared_ptr<AlpacaBlockingClient> client_;
  OrderNoticeInbox inbox_;
  std::shared_ptr<detail::OrderStreamSession> session_;
  // Last, so its thread is joined before anything above is destroyed.
  network::StreamThread thread_;
};

} // namespace alpaca
} // namespace algotradelib
