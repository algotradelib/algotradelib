#pragma once

#include "./ws_session_base.hpp"

#include <boost/asio/ssl.hpp>
#include <boost/beast/websocket/ssl.hpp>

namespace algotradelib {

namespace ssl = net::ssl;

namespace network {

/** @brief Options for a `WssSession`. */
using WssSessionOptions = WebSocketSessionOptions;

/**
 * @brief A WebSocket client over TLS; derive from it and override `on_message`.
 *
 * It installs SNI and a host-name check. For the peer to be verified, the TLS context must enable
 * `ssl::verify_peer` and hold trusted roots.
 *
 * See `WebSocketSessionBase` for its use.
 */
class WssSession : public WebSocketSessionBase<WssSession, websocket::stream<ssl::stream<beast::tcp_stream>>> {
public:
  /**
   * @brief Constructs a session.
   * @param ioc The I/O context.
   * @param context The TLS context; borrowed, must outlive the session and must not be changed after `connect()`
   *   (see the class description on peer verification).
   * @param host The host.
   * @param port The port.
   * @param options The options.
   */
  WssSession(
    net::io_context& ioc, ssl::context& context, std::string host, std::string port, WssSessionOptions options = {}
  )
  : WebSocketSessionBase(ioc, std::move(host), std::move(port), std::move(options)), context_(context) {}

  /**
   * @brief Constructs a session with default options except the target and headers.
   * @param ioc The I/O context.
   * @param context The TLS context; borrowed, must outlive the session and must not be changed after `connect()`
   *   (see the class description on peer verification).
   * @param host The host.
   * @param port The port.
   * @param target The path of the upgrade request.
   * @param headers Extra headers sent with the upgrade request.
   */
  WssSession(
    net::io_context& ioc, ssl::context& context, std::string host, std::string port, std::string target,
    std::map<std::string, std::string> headers = {}
  )
  : WssSession(
      ioc, context, std::move(host), std::move(port), WssSessionOptions{std::move(target), std::move(headers)}
    ) {}

private:
  template <typename, typename>
  friend class WebSocketSessionBase;
  friend struct WebSocketSessionTestAccess;
  using Stream = websocket::stream<ssl::stream<beast::tcp_stream>>;

  ssl::context& context_;

  void do_connect() {
    if (connected_ || connecting_ || closing_ || stop_requested_) {
      return;
    }
    conn_ = std::make_shared<Connection>(strand_, context_);
    auto& tls = conn_->ws_.next_layer();
    if (!SSL_set_tlsext_host_name(tls.native_handle(), host_.c_str())) {
      fail("sni", beast::error_code(static_cast<int>(::ERR_get_error()), net::error::get_ssl_category()));
      return;
    }
    tls.set_verify_callback(ssl::host_name_verification(host_));
    start_resolve();
  }

  void on_connect(
    std::shared_ptr<Connection> conn, beast::error_code error, tcp::resolver::results_type::endpoint_type endpoint
  ) {
    if (conn != conn_) {
      return;
    }
    if (error) {
      fail("connect", error);
      return;
    }
    host_header_ = host_ + ":" + std::to_string(endpoint.port());
    beast::get_lowest_layer(conn->ws_).expires_after(options_.operation_timeout_);
    conn->ws_.next_layer().async_handshake(
      ssl::stream_base::client, beast::bind_front_handler(&WssSession::on_ssl_handshake, shared_derived(), conn)
    );
  }

  void on_ssl_handshake(std::shared_ptr<Connection> conn, beast::error_code error) {
    if (conn != conn_) {
      return;
    }
    if (error) {
      fail("ssl_handshake", error);
      return;
    }
    start_ws_handshake();
  }
};

} // namespace network
} // namespace algotradelib
