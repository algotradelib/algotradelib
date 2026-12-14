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
 */
class OrderStreamSession : public network::OrderStreamSession {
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
  : network::OrderStreamSession(
      ioc, tls, std::move(host), std::move(port), network::order_stream_options("/stream"), inbox, thread,
      "the Alpaca order stream reached its reconnect cap"
    ),
    auth_(std::move(auth)) {}

protected:
  /** @brief Sends the auth message. */
  void subscribe() override {
    send(auth_);
  }

  /**
   * @brief Listens once authorized; confirms on the acknowledgement; raises a notice per update; gives up for the run
   *   on a refusal.
   * @param frame The frame.
   */
  void on_message(std::string_view frame) override {
    switch (classify_stream_frame(frame)) {
      case StreamFrame::AUTHORIZED:
        send(R"({"action":"listen","data":{"streams":["trade_updates"]}})");
        break;
      case StreamFrame::LISTENING:
        subscribed();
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

private:
  std::string auth_;
};

} // namespace detail

/**
 * @brief Alpaca's order stream (`trade_updates` on the trading host's `/stream`): an order event tells the live loop
 *   to read the account now. It carries nothing else; see `order_stream_t`.
 *
 * Paper or live follows the client's config. Paper's REST reads showed a fill within 1 s of its notice.
 */
class AlpacaOrderStream : public network::SessionOrderStream<AlpacaOrderStream, AlpacaBlockingClient, AlpacaAccount> {
public:
  using SessionOrderStream::SessionOrderStream;

  /** @brief How long after a notice Alpaca's REST reads show it. */
  static constexpr std::chrono::seconds settle{1};

private:
  friend SessionOrderStream;

  static std::shared_ptr<network::WssSession> session(
    net::io_context& ioc, ssl::context& tls, const AlpacaBlockingClient& client, OrderNoticeInbox& inbox,
    network::StreamThread& thread
  ) {
    const auto& config = client.config();
    auto auth = json::serialize(json::object{{"action", "auth"}, {"key", config.key()}, {"secret", config.secret()}});
    return std::make_shared<detail::OrderStreamSession>(
      ioc, tls, config.trading_host(), config.port(), std::move(auth), inbox, thread
    );
  }
};

} // namespace alpaca
} // namespace algotradelib
