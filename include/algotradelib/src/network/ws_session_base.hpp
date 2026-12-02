#pragma once

/**
 * @brief Defined as 1 once a transport (network) header is included.
 *
 * The library's tests use it to check that the strategy headers include no transport.
 */
#define ATL_TRANSPORT_LAYER_PRESENT 1

#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <utility>

namespace algotradelib {

namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;
namespace net = boost::asio;
/** @brief Short for `boost::asio::ip::tcp`. */
using tcp = net::ip::tcp;

namespace network {

/** @brief Options for a WebSocket session (`WsSession`, `WssSession`). */
struct WebSocketSessionOptions {
  /** @brief The path of the upgrade request. */
  std::string target_{"/"};
  /** @brief Extra headers sent with the upgrade request. */
  std::map<std::string, std::string> headers_;
  /**
   * @brief The deadline for the TCP connect and (for `WssSession`) the TLS handshake. The DNS lookup
   *   has no deadline, and the WebSocket upgrade uses Beast's suggested client timeouts. Those set no
   *   idle timeout, so the session sends no keep-alive ping: a connection that goes silent without
   *   closing is noticed only when TCP reports it.
   */
  std::chrono::seconds operation_timeout_{30};
  /** @brief Whether to reconnect after a failure or a close not requested with `close()`. */
  bool automatic_reconnect_{false};
  /** @brief The first reconnect delay; it doubles on each attempt, plus up to 20% random jitter. */
  std::chrono::seconds reconnect_initial_{1};
  /** @brief The longest reconnect delay (before jitter). */
  std::chrono::seconds reconnect_max_{30};
};

/**
 * @brief The base of the WebSocket clients `WsSession` and `WssSession`: connecting, sending,
 *   receiving, closing and reconnecting.
 *
 * To use a session, derive from `WsSession` or `WssSession`, override `on_message` (and optionally
 * `on_open`, `on_error`, `on_closed`), create it with `std::make_shared`, and call `connect()`. All
 * handlers run on the session's strand.
 *
 * @tparam Derived The transport class (`WsSession` or `WssSession`).
 * @tparam Stream The WebSocket stream type.
 */
template <typename Derived, typename Stream>
class WebSocketSessionBase : public std::enable_shared_from_this<Derived> {
public:
  /**
   * @brief Connects asynchronously in place of any armed reconnect (does nothing if connected, connecting or
   *   closing), and re-enables reconnection after a `close()`.
   */
  void connect() {
    net::post(strand_, [self = shared_derived()] {
      self->stop_requested_ = false;
      self->cancel_reconnect();
      self->do_connect();
    });
  }

  /**
   * @brief Queues a message; messages are sent in order once connected.
   *
   * A message whose write failed, or was in progress when the connection ended, stays queued and is sent again
   * after a reconnect, so the server may receive it twice. `close()` does not clear the queue.
   *
   * @param message The message.
   */
  void send(std::string message) {
    net::post(strand_, [self = shared_derived(), message = std::move(message)]() mutable {
      self->write_queue_.push_back(std::move(message));
      if (self->connected_ && !self->closing_ && !self->writing_) {
        self->do_write();
      }
    });
  }

  /**
   * @brief Closes the session asynchronously after any write in progress, and disables reconnection;
   *   `on_closed` is called once when done. A connect in progress ends at once.
   */
  void close() {
    net::post(strand_, [self = shared_derived()] {
      self->stop_requested_ = true;
      self->cancel_reconnect();
      if (self->closing_) {
        return;
      }
      if (!self->connected_) {
        self->teardown({}, {}, true);
        return;
      }
      self->closing_ = true;
      if (!self->writing_) {
        self->do_close();
      }
    });
  }

protected:
  /**
   * @brief Constructs the session; nothing connects until `connect()`.
   * @param ioc The I/O context.
   * @param host The host.
   * @param port The port.
   * @param options The options.
   */
  WebSocketSessionBase(net::io_context& ioc, std::string host, std::string port, WebSocketSessionOptions options)
  : strand_(net::make_strand(ioc)),
    resolver_(strand_),
    host_(std::move(host)),
    port_(std::move(port)),
    options_(std::move(options)),
    reconnect_rng_(std::random_device{}()) {}

  /** @brief Destroys the session. */
  virtual ~WebSocketSessionBase() = default;

  /**
   * @brief Called with each complete message received.
   * @param message The message; valid only during the call.
   */
  virtual void on_message(std::string_view message) = 0;

  /** @brief Called when the session is connected (after each successful upgrade, reconnects included). */
  virtual void on_open() {}

  /**
   * @brief Called after a failed stage has torn the connection down; the session then reconnects if
   *   `automatic_reconnect_` is set and `close()` was not called.
   * @param stage The stage, such as `"connect"`, `"handshake"`, `"read"` or `"write"`.
   * @param error The error.
   */
  virtual void on_error(std::string_view stage, beast::error_code error) {
    boost::ignore_unused(stage, error);
  }

  /** @brief Called once when the session has closed (by `close()` or by the server). */
  virtual void on_closed() {}

  /** @brief One connection's storage, held by every handler of its operations so it outlives each of them. */
  struct Connection {
    /**
     * @brief Constructs the stream on the session's strand.
     * @param strand The strand.
     * @param args The stream's other constructor arguments (the TLS context for `WssSession`).
     */
    template <typename... Args>
    explicit Connection(net::strand<net::io_context::executor_type>& strand, Args&... args) : ws_(strand, args...) {}

    /** @brief The stream. */
    Stream ws_;
    /** @brief The read buffer. */
    beast::flat_buffer buffer_;
    /** @brief The upgrade response. */
    websocket::response_type response_;
    /** @brief The message being written. */
    std::string payload_;
  };

  /** @brief The strand every handler runs on. */
  net::strand<net::io_context::executor_type> strand_;
  /** @brief The resolver. */
  tcp::resolver resolver_;
  /** @brief The current connection, created by the transport class on each connect; null between connections. */
  std::shared_ptr<Connection> conn_;
  /** @brief Messages waiting to be sent (the one being written is in `conn_`). */
  std::deque<std::string> write_queue_;
  /** @brief The host. */
  std::string host_;
  /** @brief The port. */
  std::string port_;
  /** @brief The `Host` header value (`host:port`), set on connect. */
  std::string host_header_;
  /** @brief The options. */
  WebSocketSessionOptions options_;
  /** @brief Whether the session is connected. */
  bool connected_{false};
  /** @brief Whether a connect is in progress. */
  bool connecting_{false};
  /** @brief Whether a close is in progress. */
  bool closing_{false};
  /** @brief Whether a write is in progress. */
  bool writing_{false};
  /** @brief Whether `close()` was called (no reconnection). */
  bool stop_requested_{false};
  /** @brief The armed reconnect wait, if any; a wait's handler acts only while it is this one. */
  std::shared_ptr<net::steady_timer> reconnect_;
  /** @brief Reconnect attempts since the last successful connect. */
  unsigned int reconnect_attempt_{0};
  /** @brief The random source for reconnect jitter. */
  std::minstd_rand reconnect_rng_;

  /**
   * @brief Returns a shared pointer to this session as the transport type.
   * @return The pointer.
   */
  std::shared_ptr<Derived> shared_derived() {
    return std::static_pointer_cast<Derived>(this->shared_from_this());
  }

  /** @brief Starts the DNS lookup; called by the transport class's `do_connect()` once `conn_` is ready. */
  void start_resolve() {
    connecting_ = true;
    resolver_.async_resolve(
      host_, port_, beast::bind_front_handler(&WebSocketSessionBase::on_resolve, shared_derived(), conn_)
    );
  }

  /**
   * @brief Sends the upgrade request; called once connected (`WsSession`) or after the TLS handshake
   *   (`WssSession`).
   */
  void start_ws_handshake() {
    auto& ws = conn_->ws_;
    beast::get_lowest_layer(ws).expires_never();
    ws.set_option(websocket::stream_base::timeout::suggested(beast::role_type::client));
    ws.set_option(websocket::stream_base::decorator([this](websocket::request_type& request) {
      request.set(http::field::user_agent, "algotradelib");
      for (const auto& header : options_.headers_) {
        request.set(header.first, header.second);
      }
    }));
    ws.async_handshake(
      conn_->response_, host_header_, options_.target_,
      beast::bind_front_handler(&WebSocketSessionBase::on_handshake, shared_derived(), conn_)
    );
  }

  /**
   * @brief Tears the connection down after a failure, calls `on_error` (and `on_closed` if closing),
   *   and schedules a reconnect if configured.
   * @param stage The stage that failed.
   * @param error The error.
   */
  void fail(std::string_view stage, beast::error_code error) {
    teardown(stage, error, false);
  }

private:
  friend struct WebSocketSessionTestAccess;

  /**
   * The one teardown path: ends the current connection (its handlers then do nothing), keeps the message being
   * written for a resend, calls `on_error` after a failure (`error` set or not `closed`), `on_closed` if `closed`
   * or closing, and arms at most one reconnect.
   */
  void teardown(std::string_view stage, beast::error_code error, bool closed) {
    const bool closing = closing_;
    if (conn_) {
      beast::get_lowest_layer(conn_->ws_).close();
      if (writing_) {
        // A copy: the cancelled write still reads the payload until its handler runs.
        write_queue_.push_front(conn_->payload_);
      }
      conn_.reset();
    }
    resolver_.cancel();
    connected_ = false;
    connecting_ = false;
    closing_ = false;
    writing_ = false;
    if (error || !closed) {
      on_error(stage, error);
    }
    if (closed || closing) {
      on_closed();
    }
    schedule_reconnect();
  }

  void on_resolve(std::shared_ptr<Connection> conn, beast::error_code error, tcp::resolver::results_type endpoints) {
    if (conn != conn_) {
      return;
    }
    if (error) {
      fail("resolve", error);
      return;
    }
    beast::get_lowest_layer(conn->ws_).expires_after(options_.operation_timeout_);
    beast::get_lowest_layer(conn->ws_).async_connect(
      endpoints, beast::bind_front_handler(&Derived::on_connect, shared_derived(), conn)
    );
  }

  void on_handshake(std::shared_ptr<Connection> conn, beast::error_code error) {
    if (conn != conn_) {
      return;
    }
    if (error) {
      fail("handshake", error);
      return;
    }
    connecting_ = false;
    connected_ = true;
    reconnect_attempt_ = 0;
    on_open();
    if (conn != conn_) {
      return;
    }
    do_read();
    if (!write_queue_.empty()) {
      do_write();
    }
  }

  void do_write() {
    writing_ = true;
    conn_->payload_ = std::move(write_queue_.front());
    write_queue_.pop_front();
    conn_->ws_.async_write(
      net::buffer(conn_->payload_), beast::bind_front_handler(&WebSocketSessionBase::on_write, shared_derived(), conn_)
    );
  }

  void on_write(std::shared_ptr<Connection> conn, beast::error_code error, std::size_t bytes_transferred) {
    boost::ignore_unused(bytes_transferred);
    if (conn != conn_) {
      return;
    }
    if (error) {
      fail("write", error);
      return;
    }
    writing_ = false;
    std::string().swap(conn->payload_);
    if (closing_) {
      do_close();
    } else if (!write_queue_.empty()) {
      do_write();
    }
  }

  void do_read() {
    conn_->ws_.async_read(
      conn_->buffer_, beast::bind_front_handler(&WebSocketSessionBase::on_read, shared_derived(), conn_)
    );
  }

  void on_read(std::shared_ptr<Connection> conn, beast::error_code error, std::size_t bytes_transferred) {
    boost::ignore_unused(bytes_transferred);
    if (conn != conn_) {
      return;
    }
    if (error == websocket::error::closed) {
      teardown({}, {}, true);
      return;
    }
    if (error) {
      fail("read", error);
      return;
    }
    const auto message = beast::buffers_to_string(conn->buffer_.data());
    conn->buffer_.consume(conn->buffer_.size());
    on_message(message);
    if (conn == conn_) {
      do_read();
    }
  }

  void do_close() {
    conn_->ws_.async_close(
      websocket::close_code::normal, beast::bind_front_handler(&WebSocketSessionBase::on_close, shared_derived(), conn_)
    );
  }

  void on_close(std::shared_ptr<Connection> conn, beast::error_code error) {
    if (conn == conn_) {
      teardown("close", error, true);
    }
  }

  void cancel_reconnect() {
    if (reconnect_) {
      reconnect_->cancel();
      reconnect_.reset();
    }
  }

  void schedule_reconnect() {
    if (stop_requested_ || !options_.automatic_reconnect_ || reconnect_) {
      return;
    }
    const auto shift = std::min(reconnect_attempt_, 16U);
    const auto multiplier = static_cast<std::int64_t>(1ULL << shift);
    const auto delay = std::min(options_.reconnect_initial_ * multiplier, options_.reconnect_max_);
    ++reconnect_attempt_;
    const auto base_delay = std::chrono::duration_cast<std::chrono::milliseconds>(delay);
    const auto jitter_window = base_delay / 5;
    const auto jitter = jitter_window.count() <= 0 ?
      std::chrono::milliseconds(0) :
      std::chrono::milliseconds(std::uniform_int_distribution<std::int64_t>(0, jitter_window.count())(reconnect_rng_));
    reconnect_ = std::make_shared<net::steady_timer>(strand_, base_delay + jitter);
    reconnect_->async_wait([self = shared_derived(), wait = reconnect_](beast::error_code error) {
      if (wait != self->reconnect_) {
        return;
      }
      self->reconnect_.reset();
      if (!error) {
        self->do_connect();
      }
    });
  }
};

} // namespace network
} // namespace algotradelib
