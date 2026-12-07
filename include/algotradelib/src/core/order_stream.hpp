#pragma once

#include "./book_slots.hpp"
#include "./trade_flow.hpp"
#include "./types.hpp"

#include <mutex>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace algotradelib {

/**
 * @brief What a broker's order stream tells the live loop: only that it should read the account now.
 *
 * A notice carries nothing else. The stream's thread calls `notice`, `resync`, `ready` and `gave_up`; the loop's
 * thread calls `pending` and `take`. Every call is thread-safe.
 */
class OrderNoticeInbox {
public:
  /** @brief Records that an order notice arrived; ignored once the stream gave up. */
  void notice() {
    std::lock_guard<std::mutex> lock(mutex_);
    pending_ = !given_up_;
  }

  /** @brief Records a subscription restored after a loss; notices may have been missed, so it counts as one. */
  void resync() {
    notice();
  }

  /**
   * @brief Records whether the subscription is confirmed now.
   * @param confirmed `true` once confirmed, `false` once lost.
   */
  void ready(bool confirmed) {
    std::lock_guard<std::mutex> lock(mutex_);
    ready_ = confirmed;
  }

  /**
   * @brief Records that the stream stopped for the rest of the run, dropping any pending notice; polling goes on as
   *   without a stream.
   * @param reason Why, for a diagnostic (never a secret or a frame).
   */
  void gave_up(std::string reason) {
    std::lock_guard<std::mutex> lock(mutex_);
    ready_ = false;
    pending_ = false;
    if (!given_up_) {
      given_up_ = true;
      reason_ = std::move(reason);
    }
  }

  /**
   * @brief Returns whether a notice arrived since the last `take`.
   * @return `true` if one did.
   */
  bool pending() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pending_;
  }

  /**
   * @brief Clears the pending notice.
   * @return Whether one was pending.
   */
  bool take() {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool was = pending_;
    pending_ = false;
    return was;
  }

  /**
   * @brief Returns whether the subscription is confirmed.
   * @return `true` while confirmed.
   */
  bool is_ready() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ready_;
  }

  /**
   * @brief Returns whether the stream gave up for the run.
   * @return `true` once `gave_up` was called.
   */
  bool given_up() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return given_up_;
  }

  /**
   * @brief Returns the first reason given to `gave_up`.
   * @return The reason, or empty.
   */
  std::string reason() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return reason_;
  }

private:
  mutable std::mutex mutex_;
  bool pending_{false};
  bool ready_{false};
  bool given_up_{false};
  std::string reason_;
};

/**
 * @brief The order stream of a broker without one: a `live::SessionSource` over it polls exactly as before.
 *
 * Its constructor takes and ignores the arguments a stream type is constructed with.
 */
struct NoStream {
  /**
   * @brief Constructs nothing.
   * @tparam Args Whatever a stream type is constructed with.
   */
  template <typename... Args>
  explicit NoStream(const Args&...) noexcept {}
};

namespace order_stream_detail {

template <typename Session, typename = void>
struct Of {
  using type = NoStream;
};

template <typename Session>
struct Of<Session, std::void_t<typename Session::Traits::OrderStream>> {
  using type = typename Session::Traits::OrderStream;
};

} // namespace order_stream_detail

/**
 * @brief The order stream type of a session's broker: `Session::Traits::OrderStream` where both exist, else
 *   `NoStream`.
 *
 * A stream type `S` is constructed as `S(ssl::context&, std::shared_ptr<Client>, const Account&)` and provides
 * `start()` (refusing a client without a rate-limit budget), `stop()` (also from its destructor) and `prepare()` (on
 * the loop's thread, between REST calls; it reads what the stream needs from the client and never waits). A stream
 * with order notices also provides `inbox()` and `static constexpr settle`, the broker's REST lag after a notice (at
 * least 1 s). A stream without them (books only) specializes `stream_order_notices` as `std::false_type` and provides
 * `set_books()`, `books()` and `max_symbols` instead (`is_depth_stream`).
 *
 * @tparam Session The trading session.
 */
template <typename Session>
using order_stream_t = typename order_stream_detail::Of<Session>::type;

/**
 * @brief `true` for any stream type in a source's stream slot, `false` for `NoStream`; whether it carries order
 *   notices is `is_notice_stream`.
 * @tparam Stream The type.
 */
template <typename Stream>
constexpr bool is_order_stream = !std::is_same_v<Stream, NoStream>;

/**
 * @brief Whether a stream type carries order notices (`inbox()` and `settle`): `true` unless specialized.
 *
 * A stream without notices (one that carries only books) specializes it for its exact type as `std::false_type`,
 * beside its declaration, so every reader sees it; a type derived from it is a notice stream again. A wrapper of
 * such a stream forwards it with a partial specialization, `struct stream_order_notices<Wrapper<S>> :
 * stream_order_notices<S> {}`.
 *
 * @tparam Stream The type.
 */
template <typename Stream>
struct stream_order_notices : std::true_type {};

/**
 * @brief `true` for a stream type that carries order notices: a stream (`is_order_stream`) whose
 *   `stream_order_notices` is not specialized as `false`. A live source over it reads the account soon after a notice.
 * @tparam Stream The type.
 */
template <typename Stream>
constexpr bool is_notice_stream = is_order_stream<Stream> && stream_order_notices<Stream>::value;

namespace order_stream_detail {

template <typename Stream, typename = void>
struct CarriesTrades : std::false_type {};

template <typename Stream>
struct CarriesTrades<
  Stream,
  std::void_t<
    decltype(std::declval<Stream&>().flow()),
    decltype(std::declval<Stream&>().set_trades(std::declval<const std::vector<InstrumentId>&>()))
  >
> : std::is_same<decltype(std::declval<Stream&>().flow()), FlowBuckets&> {};

} // namespace order_stream_detail

/**
 * @brief `true` for a stream that carries trades, and order notices where `is_notice_stream`: it provides `FlowBuckets& flow()` and
 *   `set_trades(const std::vector<InstrumentId>&)`, called once before `start()`, whose order numbers the lanes.
 * @tparam Stream The type.
 */
template <typename Stream>
constexpr bool is_trade_stream = order_stream_detail::CarriesTrades<Stream>::value;

namespace order_stream_detail {

template <typename Session, typename = void>
struct TradesOf {
  using type = NoStream;
};

template <typename Session>
struct TradesOf<Session, std::void_t<typename Session::Traits::TradeStream>> {
  using type = typename Session::Traits::TradeStream;
};

} // namespace order_stream_detail

/**
 * @brief The stream type of a session's broker that carries trades, and order notices where `is_notice_stream`:
 *   `Session::Traits::TradeStream` where both exist, else `NoStream`.
 * @tparam Session The trading session.
 */
template <typename Session>
using trade_stream_t = typename order_stream_detail::TradesOf<Session>::type;

namespace order_stream_detail {

template <typename Stream, typename = void>
struct CarriesBooks : std::false_type {};

template <typename Stream>
struct CarriesBooks<
  Stream,
  std::void_t<
    decltype(std::declval<Stream&>().books()),
    decltype(std::declval<Stream&>().set_books(std::declval<const std::vector<InstrumentId>&>()))
  >
> : std::is_same<decltype(std::declval<Stream&>().books()), BookSlots&> {};

} // namespace order_stream_detail

/**
 * @brief `true` for a stream that carries books, and order notices where `is_notice_stream`: it provides `BookSlots& books()` and
 *   `set_books(const std::vector<InstrumentId>&)`, called once before `start()`, whose order numbers the lanes.
 * @tparam Stream The type.
 */
template <typename Stream>
constexpr bool is_depth_stream = order_stream_detail::CarriesBooks<Stream>::value;

namespace order_stream_detail {

template <typename Session, typename = void>
struct BooksOf {
  using type = NoStream;
};

template <typename Session>
struct BooksOf<Session, std::void_t<typename Session::Traits::DepthStream>> {
  using type = typename Session::Traits::DepthStream;
};

} // namespace order_stream_detail

/**
 * @brief The stream type of a session's broker that carries books, and order notices where `is_notice_stream`:
 *   `Session::Traits::DepthStream` where both exist, else `NoStream`.
 * @tparam Session The trading session.
 */
template <typename Session>
using depth_stream_t = typename order_stream_detail::BooksOf<Session>::type;

} // namespace algotradelib
