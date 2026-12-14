#pragma once

// First, so the traits' specialization precedes the stream's start(), which instantiates it.
#include "./traits.hpp"

#include "./auth.hpp"
#include "./client.hpp"

#include "../../core/order_stream.hpp"
#include "../../network/order_stream_base.hpp"
#include "../../network/wss_session.hpp"

#include <boost/json.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace algotradelib {
namespace binance {
namespace detail {

// https://developers.binance.com/docs/binance-spot-api-docs/web-socket-api (docs/api/binance/testnet/web-socket-api.md)

/** @brief The `id` of the stream's subscribe request, which its response echoes. */
inline constexpr std::string_view subscribe_id = "atl-user-stream";

/** @brief What one frame of the WebSocket API means to the order stream. */
enum class StreamFrame {
  /** @brief The subscribe response with status 200 and a `subscriptionId`. */
  SUBSCRIBED,
  /** @brief The subscribe response with a 4xx status, 418 and 429 included: give up. */
  REFUSED,
  /** @brief The subscribe response with a 5xx status: reconnect. */
  RETRY,
  /** @brief An `executionReport` event: an order changed. */
  NOTICE,
  /** @brief A `serverShutdown` or `eventStreamTerminated` event: reconnect. */
  LOST,
  /** @brief Anything else, ignored. */
  OTHER
};

/**
 * @brief Classifies a frame by its `event.e`, or, for the subscribe response, its `status` and `result`.
 * @param frame The frame.
 * @return What it means; `OTHER` for anything unreadable.
 */
inline StreamFrame classify_stream_frame(std::string_view frame) {
  boost::system::error_code error;
  const auto value = json::parse(frame, error);
  if (error || !value.is_object()) {
    return StreamFrame::OTHER;
  }
  const auto& object = value.get_object();
  if (const auto* event = object.if_contains("event")) {
    const auto* type = event->is_object() ? event->get_object().if_contains("e") : nullptr;
    if (type == nullptr || !type->is_string()) {
      return StreamFrame::OTHER;
    }
    if (type->get_string() == "executionReport") {
      return StreamFrame::NOTICE;
    }
    const bool lost = type->get_string() == "serverShutdown" || type->get_string() == "eventStreamTerminated";
    return lost ? StreamFrame::LOST : StreamFrame::OTHER;
  }
  const auto* id = object.if_contains("id");
  const auto* status = object.if_contains("status");
  if (
    id == nullptr || !id->is_string() || id->get_string() != subscribe_id || status == nullptr || !status->is_int64()
  ) {
    return StreamFrame::OTHER;
  }
  const auto code = status->get_int64();
  if (code == 200) {
    const auto* result = object.if_contains("result");
    const auto* subscription =
      result != nullptr && result->is_object() ? result->get_object().if_contains("subscriptionId") : nullptr;
    return subscription != nullptr && subscription->is_int64() ? StreamFrame::SUBSCRIBED : StreamFrame::OTHER;
  }
  if (code >= 400 && code < 500) {
    return StreamFrame::REFUSED;
  }
  return code >= 500 ? StreamFrame::RETRY : StreamFrame::OTHER;
}

/**
 * @brief The `userDataStream.subscribe.signature` request, signed over `apiKey` and `timestamp`.
 * @param api_key The API key.
 * @param timestamp The request time, in Unix milliseconds.
 * @param signer The key.
 * @return The request.
 * @throws std::runtime_error if signing fails.
 */
inline std::string subscribe_request(const std::string& api_key, std::int64_t timestamp, const Signer& signer) {
  const auto signature = signer.sign("apiKey=" + api_key + "&timestamp=" + std::to_string(timestamp));
  return json::serialize(
    json::object{
      {"id", subscribe_id},
      {"method", "userDataStream.subscribe.signature"},
      {"params", json::object{{"apiKey", api_key}, {"timestamp", timestamp}, {"signature", signature}}},
    }
  );
}

/**
 * @brief The connection behind `binance::OrderStream`: a signed subscription per connection, raising a notice per
 *   `executionReport`.
 *
 * Runs on the stream's thread and never touches the client; it logs nothing.
 */
class OrderStreamSession : public network::WssSession {
public:
  /**
   * @brief Constructs the session; nothing connects until `connect()`.
   * @param ioc The stream thread's context.
   * @param tls The TLS context; borrowed.
   * @param host The WebSocket API host.
   * @param port The port.
   * @param api_key The API key.
   * @param signer The stream's own key.
   * @param inbox The stream's inbox; must outlive the session's handlers.
   * @param thread The stream's thread host, told when the session has closed.
   */
  OrderStreamSession(
    net::io_context& ioc, ssl::context& tls, std::string host, std::string port, std::string api_key, Signer signer,
    OrderNoticeInbox& inbox, network::StreamThread& thread
  )
  : WssSession(ioc, tls, std::move(host), std::move(port), options()),
    api_key_(std::move(api_key)),
    signer_(std::move(signer)),
    inbox_(&inbox),
    thread_(&thread) {}

  /**
   * @brief The transport options: path `/ws-api/v3`, 8 reconnects with backoff 1-30 s, 15 s to the subscribe
   *   response, 64 KiB frames, and no write carried across a reconnect.
   * @return The options.
   */
  static network::WssSessionOptions options() {
    network::WssSessionOptions options;
    options.target_ = "/ws-api/v3";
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
  /** @brief Pings after 30 s of silence and fails the read after 60 s, then subscribes with a fresh signature. */
  void on_open() override {
    auto timeout = websocket::stream_base::timeout::suggested(beast::role_type::client);
    timeout.idle_timeout = std::chrono::seconds(60);
    timeout.keep_alive_pings = true;
    conn_->ws_.set_option(timeout);
    send(subscribe_request(api_key_, millis(std::chrono::system_clock::now()), signer_));
  }

  /**
   * @brief Confirms on the subscribe response (a resync from the second subscription on); raises a notice per
   *   `executionReport`; reconnects on a 5xx or a shutdown; gives up for the run on a refusal.
   * @param frame The frame.
   */
  void on_message(std::string_view frame) override {
    switch (classify_stream_frame(frame)) {
      case StreamFrame::SUBSCRIBED:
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
      case StreamFrame::RETRY:
      case StreamFrame::LOST:
        fail("subscription", net::error::connection_aborted);
        break;
      case StreamFrame::REFUSED:
        inbox_->gave_up("Binance refused the user data stream subscription");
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
    inbox_->gave_up("the Binance order stream reached its reconnect cap");
  }

private:
  std::string api_key_;
  Signer signer_;
  OrderNoticeInbox* inbox_;
  network::StreamThread* thread_;
  bool subscribed_{false};
};

} // namespace detail

/**
 * @brief Binance's order stream (the user data stream on the Spot testnet's WebSocket API): an `executionReport`
 *   tells the live loop to read the account now. It carries nothing else; see `order_stream_t`.
 *
 * `start()`, on the loop's thread, loads its own copy of the client's Ed25519 key; `prepare()` has nothing to hand
 * over.
 */
class OrderStream {
public:
  /** @brief How long after a notice Binance's REST reads show it. */
  static constexpr std::chrono::seconds settle{1};

  /**
   * @brief Constructs a stream that connects nothing until `start()`.
   * @param context The TLS context; borrowed, must outlive the stream and not change after `start()`.
   * @param client The trading client the stream is bound to.
   * @param account The bound account (not used: the key is the account).
   */
  OrderStream(ssl::context& context, std::shared_ptr<Client<Rest>> client, const Account& account)
  : context_(context), client_(std::move(client)) {
    static_cast<void>(account);
  }

  OrderStream(const OrderStream&) = delete;
  OrderStream& operator=(const OrderStream&) = delete;

  /** @brief Stops the stream. */
  ~OrderStream() {
    stop();
  }

  /** @brief Connects on the stream's thread, once; gives up without a client, a paced one or a readable key. */
  void start() {
    if (!client_) {
      inbox_.gave_up("the order stream has no client");
      return;
    }
    thread_.start(*client_, inbox_, [this] {
      const auto& config = client_->config();
      session_ = std::make_shared<detail::OrderStreamSession>(
        thread_.context(), context_, config.ws_api_host(), config.port(), config.api_key(),
        detail::Signer::from_file(config.private_key_path()), inbox_, thread_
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

  /** @brief Nothing to hand over: the key does not change during a run. */
  void prepare() {}

private:
  ssl::context& context_;
  std::shared_ptr<Client<Rest>> client_;
  OrderNoticeInbox inbox_;
  std::shared_ptr<detail::OrderStreamSession> session_;
  // Last, so its thread is joined before anything above is destroyed.
  network::StreamThread thread_;
};

} // namespace binance
} // namespace algotradelib
