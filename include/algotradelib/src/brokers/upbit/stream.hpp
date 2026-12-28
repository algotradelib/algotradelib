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
 */
class OrderStreamSession : public network::OrderStreamSession {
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
  : network::OrderStreamSession(
      ioc, tls, config.host(), config.port(), network::order_stream_options("/websocket/v1/private"), inbox, thread,
      "the Upbit order stream reached its reconnect cap"
    ),
    config_(std::move(config)),
    ticket_(random_uuid()) {
    sign();
  }

protected:
  /** @brief Subscribes and asks for the list. */
  void subscribe() override {
    send(R"([{"ticket":")" + ticket_ + R"("},{"type":"myOrder"}])");
    send(R"([{"ticket":")" + ticket_ + R"("},{"method":"LIST_SUBSCRIPTIONS"}])");
  }

  /**
   * @brief Confirms on the subscription list; raises a notice per order message; gives up for the run on a refusal.
   * @param frame The frame.
   */
  void on_message(std::string_view frame) override {
    switch (classify_myorder_frame(frame, ticket_)) {
      case MyOrderFrame::SUBSCRIBED:
        subscribed();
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

  /**
   * @brief Signs the next upgrade's token, then marks the subscription lost.
   * @param stage Where it failed.
   * @param code Why.
   */
  void on_error(std::string_view stage, beast::error_code code) override {
    sign();
    network::OrderStreamSession::on_error(stage, code);
  }

  /** @brief Signs the next upgrade's token, then marks the subscription lost and tells the thread host. */
  void on_closed() override {
    sign();
    network::OrderStreamSession::on_closed();
  }

private:
  /** @brief Signs the upgrade request; every request needs a new nonce. */
  void sign() {
    options_.headers_["Authorization"] = "Bearer " + token(config_, {}, random_uuid());
  }

  UpbitConfig config_;
  std::string ticket_;
};

} // namespace detail

/**
 * @brief Upbit's order stream (`myOrder` on the private WebSocket, every market): an order message tells the live loop
 *   to read the account now. It carries nothing else; see `order_stream_t`.
 *
 * Upbit keeps five private connections per account pocket and refuses a sixth.
 */
class UpbitOrderStream : public network::SessionOrderStream<UpbitOrderStream, UpbitBlockingClient, UpbitAccount> {
public:
  using SessionOrderStream::SessionOrderStream;

  /** @brief How long after a notice Upbit's REST reads show it. */
  static constexpr std::chrono::seconds settle{1};

private:
  friend SessionOrderStream;

  static std::shared_ptr<network::WssSession> session(
    net::io_context& ioc, ssl::context& tls, const UpbitBlockingClient& client, OrderNoticeInbox& inbox,
    network::StreamThread& thread
  ) {
    return std::make_shared<detail::OrderStreamSession>(ioc, tls, client.config(), inbox, thread);
  }
};

} // namespace upbit
} // namespace algotradelib
