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
 */
class OrderStreamSession : public network::OrderStreamSession {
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
  : network::OrderStreamSession(
      ioc, tls, std::move(host), std::move(port), network::order_stream_options("/ws-api/v3"), inbox, thread,
      "the Binance order stream reached its reconnect cap"
    ),
    api_key_(std::move(api_key)),
    signer_(std::move(signer)) {}

protected:
  /** @brief Subscribes with a fresh signature. */
  void subscribe() override {
    send(subscribe_request(api_key_, millis(std::chrono::system_clock::now()), signer_));
  }

  /**
   * @brief Confirms on the subscribe response; raises a notice per `executionReport`; reconnects on a 5xx or a
   *   shutdown; gives up for the run on a refusal.
   * @param frame The frame.
   */
  void on_message(std::string_view frame) override {
    switch (classify_stream_frame(frame)) {
      case StreamFrame::SUBSCRIBED:
        subscribed();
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

private:
  std::string api_key_;
  Signer signer_;
};

} // namespace detail

/**
 * @brief Binance's order stream (the user data stream on the Spot testnet's WebSocket API): an `executionReport`
 *   tells the live loop to read the account now. It carries nothing else; see `order_stream_t`.
 *
 * `start()`, on the loop's thread, loads its own copy of the client's Ed25519 key.
 */
class OrderStream : public network::SessionOrderStream<OrderStream, Client<Rest>, Account> {
public:
  using SessionOrderStream::SessionOrderStream;

  /** @brief How long after a notice Binance's REST reads show it. */
  static constexpr std::chrono::seconds settle{1};

private:
  friend SessionOrderStream;

  static std::shared_ptr<network::WssSession> session(
    net::io_context& ioc, ssl::context& tls, const Client<Rest>& client, OrderNoticeInbox& inbox,
    network::StreamThread& thread
  ) {
    const auto& config = client.config();
    return std::make_shared<detail::OrderStreamSession>(
      ioc, tls, config.ws_api_host(), config.port(), config.api_key(),
      detail::Signer::from_file(config.private_key_path()), inbox, thread
    );
  }
};

} // namespace binance
} // namespace algotradelib
