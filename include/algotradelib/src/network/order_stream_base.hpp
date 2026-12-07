#pragma once

#include "../core/broker_traits.hpp"
#include "../core/order_stream.hpp"

#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>

#include <chrono>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <optional>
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
   * @brief As `start` above, for a stream that also carries trades, books or both: it starts while the notices or
   *   any non-null part is live, and a refusal or failure is reported to each.
   *
   * A client without a rate-limit budget gives the inbox and the books that reason, and the trades the fixed one; an
   * exception from `setup`, the launch or a handler gives the inbox its message, and the trades and the books a fixed
   * reason.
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
  // Stops the context and joins the thread, if it runs.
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
  // A close since `stop` began, and the thread's end.
  bool closed_{false};
  bool ended_{false};
  bool started_{false};
  // Last, so it is joined before anything above is destroyed.
  std::thread thread_;
};

} // namespace network
} // namespace algotradelib
