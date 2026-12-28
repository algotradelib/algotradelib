#pragma once

#include "../core/broker_traits.hpp"
#include "../core/order_stream.hpp"
#include "./wss_session.hpp"

#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>

#include <chrono>
#include <condition_variable>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace algotradelib {
namespace network {

/**
 * @brief The thread a broker's order stream runs its `io_context` on.
 *
 * Hold it as the stream's last member, so it stops and is destroyed before anything its handlers use; the inbox,
 * and the trades and books if any, given to `start` must outlive it. The stream's own `stop()` drops its session after this `stop`, so the session
 * is not destroyed after the context. Its destructor stops it without waiting for a close.
 */
class StreamThread {
public:
  /** @brief Constructs a thread host that runs nothing yet. */
  StreamThread() = default;
  StreamThread(const StreamThread&) = delete;
  StreamThread& operator=(const StreamThread&) = delete;

  /** @brief Stops the context and joins the thread, without waiting for a close. */
  ~StreamThread() {
    halt();
  }

  /**
   * @brief Returns the context the stream's session runs on.
   * @return The context.
   */
  boost::asio::io_context& context() noexcept {
    return context_;
  }

  /**
   * @brief Returns whether the thread was started and not yet joined.
   * @return `true` while it runs.
   */
  bool running() const noexcept {
    return thread_.joinable();
  }

  /**
   * @brief Runs `setup` on the calling thread (create the session, `connect()`), then starts the thread, once.
   *
   * Refuses a client without a rate-limit budget (`BrokerTraits<Client>::rate_limit_stats` null), so the reads a
   * notice triggers are paced like every poll. A refusal, or an exception from `setup`, the launch or a handler on
   * the thread (which then ends), is reported to `inbox.gave_up`.
   *
   * @tparam Client The broker client.
   * @tparam Setup A callable taking nothing.
   * @param client The trading client the stream is bound to.
   * @param inbox The stream's inbox.
   * @param setup What to do before the thread starts.
   * @return Whether the thread runs.
   */
  template <typename Client, typename Setup>
  bool start(const Client& client, OrderNoticeInbox& inbox, Setup&& setup) {
    return start(client, inbox, nullptr, std::forward<Setup>(setup));
  }

  /**
   * @brief As `start` above, for a stream that also carries trades: it starts while the notices or the trades are
   *   live, and a refusal or failure is reported to both (to `trades` with a fixed reason).
   *
   * @tparam Client The broker client.
   * @tparam Setup A callable taking nothing.
   * @param client The trading client the stream is bound to.
   * @param inbox The stream's inbox.
   * @param trades The stream's trade buckets, or null for none; must outlive the thread.
   * @param setup What to do before the thread starts.
   * @return Whether the thread runs.
   */
  template <typename Client, typename Setup>
  bool start(const Client& client, OrderNoticeInbox& inbox, FlowBuckets* trades, Setup&& setup) {
    return start(client, inbox, trades, nullptr, std::forward<Setup>(setup));
  }

  /**
   * @brief As `start` above, for a stream that also carries trades, books or both: it starts while the notices or any non-null part is live, and a refusal or failure is reported to each.
   *
   * A client without a rate-limit budget gives the inbox and the books that reason, and the trades the fixed one.
   * An exception from `setup`, the launch or a handler gives the inbox its message, and the trades and the books a fixed reason.
   *
   * @tparam Client The broker client.
   * @tparam Setup A callable taking nothing.
   * @param client The trading client the stream is bound to.
   * @param inbox The stream's inbox; may have given up already when a part is live.
   * @param trades The stream's trade buckets, or null for none; must outlive the thread.
   * @param books The stream's books, or null for none; must outlive the thread.
   * @param setup What to do before the thread starts.
   * @return Whether the thread runs.
   */
  template <typename Client, typename Setup>
  bool start(const Client& client, OrderNoticeInbox& inbox, FlowBuckets* trades, BookSlots* books, Setup&& setup) {
    if (
      started_ ||
      (inbox.given_up() && (trades == nullptr || trades->given_up()) && (books == nullptr || books->given_up()))
    ) {
      return running();
    }
    started_ = true;
    static constexpr const char* failed = "the stream's thread failed or could not start";
    const auto give_up = [&inbox, trades, books](std::string reason) {
      inbox.gave_up(std::move(reason));
      if (trades != nullptr) {
        trades->give_up(failed);
      }
      if (books != nullptr) {
        books->give_up(failed);
      }
    };
    if (BrokerTraits<Client>::rate_limit_stats(client) == nullptr) {
      static constexpr const char* unpaced =
        "the client has no rate-limit budget, so the reads a notice triggers could not be paced";
      inbox.gave_up(unpaced);
      if (trades != nullptr) {
        trades->give_up(failed);
      }
      if (books != nullptr) {
        books->give_up(unpaced);
      }
      return false;
    }
    try {
      setup();
      work_.emplace(context_.get_executor());
      thread_ = std::thread([this, give_up] {
        try {
          context_.run();
        } catch (const std::exception& error) {
          give_up(error.what());
        } catch (...) {
          give_up("the order stream's thread failed");
        }
        {
          std::lock_guard<std::mutex> lock(mutex_);
          ended_ = true;
        }
        closed_signal_.notify_all();
      });
    } catch (const std::exception& error) {
      work_.reset();
      give_up(error.what());
    } catch (...) {
      work_.reset();
      give_up("the order stream failed to start");
    }
    return running();
  }

  /** @brief Says the session has closed; call it from the session's `on_closed`, on the stream's thread. */
  void closed() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      closed_ = true;
    }
    closed_signal_.notify_all();
  }

  /**
   * @brief Calls `close` (which asks the session to close), waits at most 2 s for `closed()`, then stops the
   *   context and joins the thread. Not from the stream's own thread.
   *
   * The context's destructor still joins Asio's resolver thread, which waits for a DNS lookup blocked in the
   * system: stop the stream after the run's closing pass, journal and report.
   *
   * @tparam Close A callable taking nothing.
   * @param close What asks the session to close.
   */
  template <typename Close>
  void stop(Close&& close) {
    if (!thread_.joinable()) {
      return;
    }
    try {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        closed_ = false;
      }
      close();
      std::unique_lock<std::mutex> lock(mutex_);
      closed_signal_.wait_for(lock, std::chrono::seconds(2), [this] {
        return closed_ || ended_;
      });
    } catch (...) {
      // The context is stopped below either way.
    }
    halt();
  }

private:
  /** @brief Stops the context and joins the thread, if it runs. */
  void halt() {
    if (thread_.joinable()) {
      work_.reset();
      context_.stop();
      thread_.join();
    }
  }

  boost::asio::io_context context_;
  std::optional<boost::asio::executor_work_guard<boost::asio::io_context::executor_type>> work_;
  std::mutex mutex_;
  std::condition_variable closed_signal_;
  /** @brief Whether a close came since `stop` began. */
  bool closed_{false};
  /** @brief Whether the thread has ended. */
  bool ended_{false};
  bool started_{false};
  /** @brief Declared last, so it is joined before the other members are destroyed. */
  std::thread thread_;
};

/**
 * @brief The transport options of an order stream: path `target`, 8 reconnects with backoff 1-30 s, 15 s to the
 *   subscription's confirmation, 64 KiB frames, and no write carried across a reconnect.
 * @param target The path.
 * @return The options.
 */
inline WssSessionOptions order_stream_options(std::string target) {
  WssSessionOptions options;
  options.target_ = std::move(target);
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

/**
 * @brief The connection of an order stream that carries notices only: it keeps the connection alive, says when the
 *   subscription is confirmed or lost, and gives up for the run at the reconnect cap.
 *
 * Runs on the stream's thread and never touches the client; it logs nothing.
 */
class OrderStreamSession : public WssSession {
public:
  /**
   * @brief Constructs the session; nothing connects until `connect()`.
   * @param ioc The stream thread's context.
   * @param tls The TLS context; borrowed.
   * @param host The host.
   * @param port The port.
   * @param options The transport options (`order_stream_options`).
   * @param inbox The stream's inbox; must outlive the session's handlers.
   * @param thread The stream's thread host, told when the session has closed.
   * @param cap_reason The give-up reason at the reconnect cap.
   */
  OrderStreamSession(
    net::io_context& ioc, ssl::context& tls, std::string host, std::string port, WssSessionOptions options,
    OrderNoticeInbox& inbox, StreamThread& thread, std::string cap_reason
  )
  : WssSession(ioc, tls, std::move(host), std::move(port), std::move(options)),
    inbox_(&inbox),
    thread_(&thread),
    cap_reason_(std::move(cap_reason)) {}

protected:
  /** @brief Pings after 30 s of silence and fails the read after 60 s, then `subscribe()`. */
  void on_open() override {
    auto timeout = websocket::stream_base::timeout::suggested(beast::role_type::client);
    timeout.idle_timeout = std::chrono::seconds(60);
    timeout.keep_alive_pings = true;
    conn_->ws_.set_option(timeout);
    subscribe();
  }

  /** @brief Sends what asks for the order messages. */
  virtual void subscribe() = 0;

  /** @brief The subscription is confirmed: the connection is open and ready, a resync from the second time on. */
  void subscribed() {
    confirm_open();
    inbox_->ready(true);
    if (subscribed_) {
      inbox_->resync();
    }
    subscribed_ = true;
  }

  /** @brief Marks the subscription lost (the arguments are not used). */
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
    inbox_->gave_up(cap_reason_);
  }

  /** @brief The stream's inbox. */
  OrderNoticeInbox* inbox_;

private:
  StreamThread* thread_;
  std::string cap_reason_;
  bool subscribed_{false};
};

/**
 * @brief An order stream that carries notices only: the inbox, the session and the thread it runs on.
 *
 * `Derived` gives `settle` and a `session(net::io_context&, ssl::context&, const Client&, OrderNoticeInbox&,
 * StreamThread&)` returning a `std::shared_ptr<WssSession>`, called in `start()` on the loop's thread.
 *
 * @tparam Derived The broker's stream.
 * @tparam Client The broker's client.
 * @tparam Account The broker's account.
 */
template <typename Derived, typename Client, typename Account>
class SessionOrderStream {
public:
  /**
   * @brief Constructs a stream that connects nothing until `start()`.
   * @param context The TLS context; borrowed, must outlive the stream and not change after `start()`.
   * @param client The trading client the stream is bound to.
   * @param account The bound account (not used: the keys are the account).
   */
  SessionOrderStream(ssl::context& context, std::shared_ptr<Client> client, const Account& account)
  : context_(context), client_(std::move(client)) {
    static_cast<void>(account);
  }

  SessionOrderStream(const SessionOrderStream&) = delete;
  SessionOrderStream& operator=(const SessionOrderStream&) = delete;

  /** @brief Stops the stream. */
  ~SessionOrderStream() {
    stop();
  }

  /** @brief Connects on the stream's thread, once; refuses (gives up) without a client or a paced one. */
  void start() {
    if (!client_) {
      inbox_.gave_up("the order stream has no client");
      return;
    }
    thread_.start(*client_, inbox_, [this] {
      session_ = Derived::session(thread_.context(), context_, *client_, inbox_, thread_);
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
  std::shared_ptr<Client> client_;
  OrderNoticeInbox inbox_;
  std::shared_ptr<WssSession> session_;
  /** @brief Declared last, so it is joined before the other members are destroyed. */
  StreamThread thread_;
};

} // namespace network
} // namespace algotradelib
