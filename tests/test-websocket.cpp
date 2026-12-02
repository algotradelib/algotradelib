#include <algotradelib/src/network/order_stream_base.hpp>
#include <algotradelib/src/network/ws_session.hpp>
#include <algotradelib/src/network/wss_session.hpp>

#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/ssl/context.hpp>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <vector>

using namespace algotradelib;

namespace algotradelib::network {

/** Drives a session's connect stages directly, as if each had completed. */
struct WebSocketSessionTestAccess {
  /** Gives a session the connection `do_connect()` would, without starting the lookup. */
  template <typename Session>
  static auto connecting(Session& session) {
    if constexpr (std::is_base_of_v<WssSession, Session>) {
      session.conn_ = std::make_shared<typename Session::Connection>(session.strand_, session.context_);
    } else {
      session.conn_ = std::make_shared<typename Session::Connection>(session.strand_);
    }
    session.connecting_ = true;
    return session.conn_;
  }

  /**
   * Delivers a connect stage's completion (0 the lookup, 1 the TCP connect, 2 the TLS handshake, 3 the upgrade),
   * then a failed write, read and close, as if they had been in flight.
   */
  template <typename Session, typename Conn>
  static void complete(Session& session, const Conn& conn, int stage, beast::error_code error) {
    if (stage == 0) {
      session.on_resolve(conn, error, tcp::resolver::results_type{});
    } else if (stage == 1) {
      session.on_connect(conn, error, tcp::endpoint{});
    } else if (stage == 3) {
      session.on_handshake(conn, error);
    } else if constexpr (std::is_base_of_v<WssSession, Session>) {
      session.on_ssl_handshake(conn, error);
    }
    session.on_write(conn, net::error::operation_aborted, 0);
    session.on_read(conn, net::error::operation_aborted, 0);
    session.on_close(conn, net::error::operation_aborted);
  }

  template <typename Session>
  static bool writing(const Session& session) {
    return session.writing_;
  }

  template <typename Session>
  static bool idle(const Session& session) {
    return !session.connected_ && !session.connecting_ && !session.closing_ && !session.conn_;
  }
};

} // namespace algotradelib::network

namespace {

using network::WebSocketSessionTestAccess;
using Socket = websocket::stream<beast::tcp_stream>;

/** Counts the callbacks a session makes, and sends `first_` when it first opens. */
template <typename Transport>
class Probe : public Transport {
public:
  using Transport::Transport;
  int opened_{0};
  int closed_{0};
  int errors_{0};
  int gave_up_{0};
  int reconnect_by_hand_{0};
  std::string stage_;
  std::string first_;

protected:
  void on_message(std::string_view) override {}
  void on_open() override {
    if (++opened_ == 1 && !first_.empty()) {
      // Small buffers on both ends keep the large first write in flight.
      beast::get_lowest_layer(this->conn_->ws_).socket().set_option(net::socket_base::send_buffer_size(16 << 10));
      this->send(first_);
    }
  }
  void on_error(std::string_view stage, beast::error_code) override {
    ++errors_;
    stage_ = stage;
    if (reconnect_by_hand_ > 0) {
      --reconnect_by_hand_;
      this->connect();
    }
  }
  void on_closed() override {
    ++closed_;
  }
  void on_gave_up() override {
    ++gave_up_;
  }
};

/** Calls `close()` during a connect stage, then completes the stage, with and without an error, on the ended connection. */
template <typename Session>
void check_stage(net::io_context& ioc, const std::shared_ptr<Session>& session, int stage) {
  CAPTURE(stage);
  const auto conn = WebSocketSessionTestAccess::connecting(*session);
  session->close();
  ioc.restart();
  ioc.run();
  WebSocketSessionTestAccess::complete(*session, conn, stage, beast::error_code{});
  WebSocketSessionTestAccess::complete(*session, conn, stage, net::error::operation_aborted);
  CHECK(session->opened_ == 0);
  CHECK(session->closed_ == 1);
  CHECK(session->errors_ == 0);
  CHECK(WebSocketSessionTestAccess::idle(*session));
  // A later close is not ignored.
  session->close();
  ioc.restart();
  ioc.run();
  CHECK(session->closed_ == 2);
}

/** A WebSocket server on 127.0.0.1, on the test's context: each upgraded connection goes to `accepted_`. */
struct LoopbackServer {
  explicit LoopbackServer(net::io_context& ioc) : acceptor_(ioc) {
    const tcp::endpoint endpoint(net::ip::make_address_v4("127.0.0.1"), 0);
    acceptor_.open(endpoint.protocol());
    // Accepted sockets inherit the small receive buffer, which keeps a client's large write in flight.
    acceptor_.set_option(net::socket_base::receive_buffer_size(16 << 10));
    acceptor_.bind(endpoint);
    acceptor_.listen();
    accept();
  }

  std::string port() const {
    return std::to_string(acceptor_.local_endpoint().port());
  }

  void accept() {
    acceptor_.async_accept([this](beast::error_code error, tcp::socket socket) {
      if (error) {
        return;
      }
      auto ws = std::make_shared<Socket>(std::move(socket));
      ws->read_message_max(64 << 20);
      ws->async_accept([this, ws](beast::error_code accept_error) {
        if (!accept_error) {
          held_.push_back(ws);
          accepted_(ws);
        }
      });
      accept();
    });
  }

  tcp::acceptor acceptor_;
  std::vector<std::shared_ptr<Socket>> held_;
  std::function<void(const std::shared_ptr<Socket>&)> accepted_;
};

} // namespace

TEST_CASE(
  "close() during a connect stage closes the session once; a cancelled operation keeps its storage",
  "[network][websocket]"
) {
  net::io_context ioc;

  SECTION("WsSession: the lookup, the TCP connect and the upgrade") {
    // A braced target picks the target constructor, as before the options one was added.
    const Probe<network::WsSession> braced(ioc, "localhost", "80", {"/"});
    for (const int stage : {0, 1, 3}) {
      check_stage(ioc, std::make_shared<Probe<network::WsSession>>(ioc, "localhost", "1"), stage);
    }
  }
  SECTION("WssSession: the lookup, the TCP connect, the TLS handshake and the upgrade") {
    ssl::context context(ssl::context::tls_client);
    for (const int stage : {0, 1, 2, 3}) {
      check_stage(ioc, std::make_shared<Probe<network::WssSession>>(ioc, context, "localhost", "1"), stage);
    }
  }

  LoopbackServer server(ioc);
  network::WebSocketSessionOptions options;
  options.automatic_reconnect_ = true;
  options.reconnect_initial_ = std::chrono::seconds(0);

  SECTION("a write in flight when the server drops is sent again after one reconnect") {
    auto session = std::make_shared<Probe<network::WsSession>>(ioc, "127.0.0.1", server.port(), options);
    // Larger than both sockets' buffers, so the write is still in flight when the server drops.
    session->first_ = std::string(std::size_t{4} << 20, 'x');
    std::string received;
    net::steady_timer poll(ioc);
    std::function<void()> drop_once_writing;
    server.accepted_ = [&](const std::shared_ptr<Socket>& ws) {
      if (server.held_.size() == 1) {
        drop_once_writing = [&, ws] {
          if (WebSocketSessionTestAccess::writing(*session)) {
            beast::get_lowest_layer(*ws).close();
            return;
          }
          poll.expires_after(std::chrono::milliseconds(5));
          poll.async_wait([&](beast::error_code) {
            drop_once_writing();
          });
        };
        drop_once_writing();
        return;
      }
      auto buffer = std::make_shared<beast::flat_buffer>();
      ws->async_read(*buffer, [&, ws, buffer](beast::error_code, std::size_t) {
        received = beast::buffers_to_string(buffer->data());
        server.acceptor_.close();
        session->close();
        // The server answers the client's close frame while reading.
        ws->async_read(*buffer, [ws, buffer](beast::error_code, std::size_t) {});
      });
    };
    session->connect();
    ioc.run_for(std::chrono::seconds(20));
    CHECK(received.size() == session->first_.size());
    CHECK(session->opened_ == 2);
    // The write and the read both failed on the dropped connection: one teardown.
    CHECK(session->errors_ == 1);
    CHECK(session->closed_ == 1);
    CHECK(WebSocketSessionTestAccess::idle(*session));
  }

  SECTION("a server that upgrades but never confirms the subscription is retried only up to the cap") {
    options.max_reconnect_attempts_ = 2;
    options.subscribe_deadline_ = std::chrono::milliseconds(20);
    options.reconnect_initial_ = std::chrono::seconds(10);
    auto session = std::make_shared<Probe<network::WsSession>>(ioc, "127.0.0.1", server.port(), options);
    // Each connect() from on_error replaces the armed 10 s reconnect; the attempts still count.
    session->reconnect_by_hand_ = 2;
    server.accepted_ = [&](const std::shared_ptr<Socket>&) {
      if (server.held_.size() == 3) {
        server.acceptor_.close();
      }
    };
    session->connect();
    ioc.run_for(std::chrono::seconds(20));
    CHECK(session->opened_ == 3);
    CHECK(session->errors_ == 3);
    CHECK(session->stage_ == "subscribe");
    CHECK(session->gave_up_ == 1);
    CHECK(WebSocketSessionTestAccess::idle(*session));

    // A connect that fails at once (a TLS host name over 255 bytes) after a manual connect() counts the same: the
    // replaced wait's completion neither disarms the new wait nor hides it from a later connect(), which cancels it.
    // The 1 s waits keep each one pending until it is replaced.
    options.reconnect_initial_ = std::chrono::seconds(1);
    options.reconnect_max_ = std::chrono::seconds(1);
    ssl::context context(ssl::context::tls_client);
    for (const bool later : {false, true}) {
      CAPTURE(later);
      auto tls = std::make_shared<Probe<network::WssSession>>(ioc, context, std::string(256, 'h'), "1", options);
      tls->reconnect_by_hand_ = 1;
      net::steady_timer second(ioc);
      if (later) {
        second.expires_after(std::chrono::milliseconds(300));
        second.async_wait([tls](beast::error_code) {
          tls->connect();
        });
      }
      tls->connect();
      ioc.restart();
      ioc.run_for(std::chrono::seconds(20));
      CHECK(tls->errors_ == 3);
      CHECK(tls->stage_ == "sni");
      CHECK(tls->gave_up_ == 1);
    }
  }
}

namespace {

/** A trading client, with or without a rate-limit budget. */
struct StreamClient {
  bool paced_{true};
};

} // namespace

namespace algotradelib {

/** Only what a stream's admission reads. */
template <>
struct BrokerTraits<StreamClient> {
  static const StreamClient* rate_limit_stats(const StreamClient& client) {
    return client.paced_ ? &client : nullptr;
  }
};

} // namespace algotradelib

namespace {

/** A session on a stream's thread that tells the host when it has closed. */
class HostedSession : public network::WsSession {
public:
  HostedSession(net::io_context& ioc, std::string port, network::StreamThread& host)
  : WsSession(ioc, "127.0.0.1", std::move(port)), host_(&host) {}

protected:
  void on_message(std::string_view) override {}
  void on_closed() override {
    host_->closed();
  }

private:
  network::StreamThread* host_;
};

/** Seconds since `began`. */
double seconds_since(std::chrono::steady_clock::time_point began) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
}

} // namespace

TEST_CASE("a stream thread stops in bounded time with work pending", "[websocket][stream]") {
  using std::chrono::steady_clock;
  // A listener that never accepts: the kernel completes the TCP connect, and the upgrade waits for ever.
  net::io_context listening;
  tcp::acceptor acceptor(listening, tcp::endpoint(net::ip::make_address_v4("127.0.0.1"), 0));
  const auto port = std::to_string(acceptor.local_endpoint().port());

  SECTION("a session that closes ends the wait for it") {
    // As a broker stream lays them out: the session before the host, dropped after the host's stop.
    std::shared_ptr<HostedSession> session;
    OrderNoticeInbox inbox;
    network::StreamThread host;
    REQUIRE(host.start(StreamClient{}, inbox, [&] {
      session = std::make_shared<HostedSession>(host.context(), port, host);
      session->connect();
    }));
    const auto began = steady_clock::now();
    host.stop([&] {
      session->close();
    });
    CHECK(seconds_since(began) < 1.5);
    CHECK_FALSE(host.running());
    CHECK_FALSE(inbox.given_up());
    session.reset();
  }

  SECTION("a close that never comes is waited for 2 s") {
    network::StreamThread host;
    OrderNoticeInbox inbox;
    net::steady_timer pending(host.context(), std::chrono::hours(1));
    REQUIRE(host.start(StreamClient{}, inbox, [&] {
      pending.async_wait([](beast::error_code) {});
    }));
    const auto began = steady_clock::now();
    host.stop([] {});
    CHECK(seconds_since(began) >= 1.9);
    CHECK(seconds_since(began) < 5);
    CHECK_FALSE(host.running());
  }

  SECTION("a handler that throws gives up and ends the thread") {
    network::StreamThread host;
    OrderNoticeInbox inbox;
    REQUIRE(host.start(StreamClient{}, inbox, [&] {
      net::post(host.context(), [] {
        throw std::runtime_error("handler failed");
      });
    }));
    const auto began = steady_clock::now();
    host.stop([] {});
    CHECK(seconds_since(began) < 1.5);
    CHECK(inbox.given_up());
    CHECK(inbox.reason() == "handler failed");
  }
}
