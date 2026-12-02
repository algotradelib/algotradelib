#include <algotradelib/src/network/ws_session.hpp>
#include <algotradelib/src/network/wss_session.hpp>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ssl/context.hpp>
#include <catch2/catch_test_macros.hpp>

#include <functional>
#include <memory>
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
  std::string first_;

protected:
  void on_message(std::string_view) override {}
  void on_open() override {
    if (++opened_ == 1 && !first_.empty()) {
      this->send(first_);
    }
  }
  void on_error(std::string_view, beast::error_code) override {
    ++errors_;
  }
  void on_closed() override {
    ++closed_;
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
  explicit LoopbackServer(net::io_context& ioc) : acceptor_(ioc, {net::ip::make_address_v4("127.0.0.1"), 0}) {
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
    session->first_ = std::string(std::size_t{24} << 20, 'x');
    std::string received;
    net::steady_timer drop(ioc);
    server.accepted_ = [&](const std::shared_ptr<Socket>& ws) {
      if (server.held_.size() == 1) {
        drop.expires_after(std::chrono::milliseconds(200));
        drop.async_wait([ws](beast::error_code) {
          beast::get_lowest_layer(*ws).close();
        });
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
}
