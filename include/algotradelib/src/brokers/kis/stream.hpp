#pragma once

#include "./client.hpp"

#include "../../core/order_stream.hpp"
#include "../../network/http_client.hpp"
#include "../../network/order_stream_base.hpp"
#include "../../network/ws_session.hpp"

#include <boost/json.hpp>

#include <algorithm>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace algotradelib {
namespace kis {

/** @brief What a frame on KIS's order-notice connection is, as far as the stream needs to know. */
enum class KisFrame {
  /** @brief Anything else. */
  OTHER,
  /** @brief An order notice (`0|` or `1|`, then the subscribed `tr_id`); its fields are not read. */
  NOTICE,
  /** @brief KIS's heartbeat, echoed unchanged. */
  PINGPONG,
  /** @brief The subscription's acknowledgement (`OPSP0000`). */
  SUBSCRIBED,
  /** @brief A refusal that ends the stream for the run: a wrong HTS ID (`OPSP0017`). */
  BAD_HTS_ID,
  /** @brief A refusal that ends the stream for the run: another notice connection holds the app key (`OPSP8996`). */
  KEY_IN_USE,
  /** @brief Any other refusal (`rt_cd` not `0`). */
  REFUSED,
};

/**
 * @brief Classifies one frame received on KIS's order-notice connection.
 * @param frame The frame.
 * @param tr_id The subscribed notice `tr_id` (`H0STCNI0`, or `H0STCNI9` on demo).
 * @return What it is.
 */
inline KisFrame classify_frame(std::string_view frame, std::string_view tr_id) {
  if (frame.size() > 2 && (frame[0] == '0' || frame[0] == '1') && frame[1] == '|') {
    const auto rest = frame.substr(2);
    const bool ours = rest.size() > tr_id.size() && rest.substr(0, tr_id.size()) == tr_id && rest[tr_id.size()] == '|';
    return ours ? KisFrame::NOTICE : KisFrame::OTHER;
  }
  boost::system::error_code error;
  const auto value = json::parse(frame, error);
  const auto* doc = !error ? value.if_object() : nullptr;
  if (!doc) {
    return KisFrame::OTHER;
  }
  const auto text = [](const json::object* object, std::string_view key) {
    const auto* field = object ? object->if_contains(key) : nullptr;
    return field && field->is_string() ? std::string_view(field->get_string()) : std::string_view();
  };
  const auto* header = doc->contains("header") ? doc->at("header").if_object() : nullptr;
  const auto* body = doc->contains("body") ? doc->at("body").if_object() : nullptr;
  if (text(header, "tr_id") == "PINGPONG") {
    return KisFrame::PINGPONG;
  }
  // A refusal's header carries tr_id "(null)", so the code alone decides.
  const auto code = text(body, "msg_cd");
  if (code == "OPSP0017") {
    return KisFrame::BAD_HTS_ID;
  }
  if (code == "OPSP8996") {
    return KisFrame::KEY_IN_USE;
  }
  const auto result = text(body, "rt_cd");
  if (result == "0" && code == "OPSP0000" && text(header, "tr_id") == tr_id) {
    return KisFrame::SUBSCRIBED;
  }
  return !result.empty() && result != "0" ? KisFrame::REFUSED : KisFrame::OTHER;
}

/**
 * @brief Reads an approval-key reply: a 2xx status and a key of 1-1024 printable ASCII characters, or nothing.
 * @param status The HTTP status.
 * @param body The reply body (never kept or reported).
 * @return The key, or nothing for any other reply.
 */
inline std::optional<KisWebsocket> approval_key_from(int status, std::string_view body) {
  if (status < 200 || status >= 300) {
    return std::nullopt;
  }
  boost::system::error_code error;
  const auto value = json::parse(body, error);
  const auto* doc = !error ? value.if_object() : nullptr;
  const auto* field = doc ? doc->if_contains("approval_key") : nullptr;
  if (!field || !field->is_string()) {
    return std::nullopt;
  }
  const std::string_view key = field->get_string();
  const bool printable = std::all_of(key.begin(), key.end(), [](char c) {
    return c > ' ' && c < 0x7f;
  });
  if (key.empty() || key.size() > 1024 || !printable) {
    return std::nullopt;
  }
  KisWebsocket parsed;
  parsed.from_json(*doc);
  return parsed;
}

/**
 * @brief KIS's order-notice connection: subscribes with the HTS ID on every connect and tells the inbox only that an
 *   order notice arrived.
 *
 * Runs on a `network::StreamThread`; `open_with` connects with the first approval key, `use_key` sets a later one. `OPSP0017` and
 * `OPSP8996` give up for the run; any other refusal, and a subscription unacknowledged for 15 s, reconnect (2-30 s,
 * at most 5 in a row). A restored subscription counts as a notice (`resync`).
 */
class KisNoticeSession : public network::WsSession {
public:
  /**
   * @brief Constructs the session; nothing connects until `connect()`.
   * @param ioc The stream thread's context.
   * @param host The WebSocket host.
   * @param port The WebSocket port.
   * @param tr_id The notice `tr_id` to subscribe.
   * @param hts_id The HTS ID (`tr_key`).
   * @param inbox Where notices go; must outlive the session's handlers.
   * @param thread The host told when the session has closed; must outlive the session's handlers.
   */
  KisNoticeSession(
    net::io_context& ioc, std::string host, std::string port, std::string tr_id, std::string hts_id,
    OrderNoticeInbox& inbox, network::StreamThread& thread
  )
  : WsSession(ioc, std::move(host), std::move(port), options()),
    tr_id_(std::move(tr_id)),
    hts_id_(std::move(hts_id)),
    inbox_(&inbox),
    thread_(&thread) {}

  /**
   * @brief Sets the approval key and connects, unless `shut()` came first; from any thread.
   * @param key The approval key.
   */
  void open_with(std::string key) {
    net::post(strand_, [self = shared_notice(), key = std::move(key)] {
      if (self->shut_) {
        return;
      }
      self->key_ = key;
      self->connect();
    });
  }

  /**
   * @brief Sets the approval key the next subscription uses; from any thread.
   * @param key The approval key.
   */
  void use_key(std::string key) {
    net::post(strand_, [self = shared_notice(), key = std::move(key)] {
      self->key_ = key;
    });
  }

  /** @brief Closes for good: a later `open_with` connects nothing; from any thread. */
  void shut() {
    net::post(strand_, [self = shared_notice()] {
      self->shut_ = true;
      self->close();
    });
  }

  /**
   * @brief Returns the transport options: path `/tryitout`, reconnects 2-30 s and at most 5 in a row, a 15 s
   *   subscription deadline, 64 KiB frames, 4 queued writes, cleared on disconnect.
   * @return The options.
   */
  static network::WebSocketSessionOptions options() {
    network::WebSocketSessionOptions options;
    options.target_ = "/tryitout";
    options.automatic_reconnect_ = true;
    options.reconnect_initial_ = std::chrono::seconds(2);
    options.reconnect_max_ = std::chrono::seconds(30);
    options.max_reconnect_attempts_ = 5;
    options.subscribe_deadline_ = std::chrono::seconds(15);
    options.max_message_size_ = 64 * 1024;
    options.max_queued_writes_ = 4;
    options.clear_writes_on_disconnect_ = true;
    return options;
  }

protected:
  /** @brief Subscribes the notices with the HTS ID. */
  void on_open() override {
    json::object header{{"approval_key", key_}, {"custtype", "P"}, {"tr_type", "1"}, {"content-type", "utf-8"}};
    json::object input{{"tr_id", tr_id_}, {"tr_key", hts_id_}};
    send(
      json::serialize(json::object{{"header", std::move(header)}, {"body", json::object{{"input", std::move(input)}}}})
    );
  }

  /**
   * @brief Raises a notice, echoes a heartbeat, confirms or refuses the subscription.
   * @param message The frame.
   */
  void on_message(std::string_view message) override {
    switch (classify_frame(message, tr_id_)) {
      case KisFrame::NOTICE:
        inbox_->notice();
        break;
      case KisFrame::PINGPONG:
        send(std::string(message));
        break;
      case KisFrame::SUBSCRIBED:
        confirm_open();
        inbox_->ready(true);
        if (subscribed_before_) {
          inbox_->resync();
        }
        subscribed_before_ = true;
        break;
      case KisFrame::BAD_HTS_ID:
        give_up("KIS refused the HTS ID for order notices (OPSP0017)");
        break;
      case KisFrame::KEY_IN_USE:
        give_up("another connection already receives this app key's order notices (OPSP8996)");
        break;
      case KisFrame::REFUSED:
        fail("subscribe", net::error::connection_refused);
        break;
      case KisFrame::OTHER:
        break;
    }
  }

  /**
   * @brief Marks the subscription lost.
   * @param stage The stage.
   * @param error The error.
   */
  void on_error(std::string_view stage, beast::error_code error) override {
    boost::ignore_unused(stage, error);
    inbox_->ready(false);
  }

  /** @brief Marks the subscription lost and tells the host. */
  void on_closed() override {
    inbox_->ready(false);
    thread_->closed();
  }

  /** @brief Gives up after the reconnect cap. */
  void on_gave_up() override {
    inbox_->gave_up("the KIS order stream reconnected 5 times without holding a subscription");
  }

private:
  std::shared_ptr<KisNoticeSession> shared_notice() {
    return std::static_pointer_cast<KisNoticeSession>(shared_from_this());
  }

  // A terminal refusal: polling goes on. The close is queued on the strand before the next read is started, so the
  // EOF KIS sends next arms no reconnect.
  void give_up(const char* reason) {
    inbox_->gave_up(reason);
    close();
  }

  std::string tr_id_;
  std::string hts_id_;
  std::string key_;
  OrderNoticeInbox* inbox_;
  network::StreamThread* thread_;
  bool subscribed_before_{false};
  // Set by `shut()`, on the strand.
  bool shut_{false};
};

/**
 * @brief KIS's order-notice stream (`H0STCNI0`, demo `H0STCNI9`) for `live::SessionSource`: a notice makes the loop
 *   read the account soon; nothing in it is read or kept.
 *
 * Inert without an HTS ID (`KisConfig::hts_id_`): `start()` gives up at once, with no thread and no request. The
 * first `prepare()` starts the approval-key request on the stream's thread and returns; the key is requested again
 * only once it is a day old, and a failed request gives up. It is outside the client's pacing, one per key. Every
 * reconnect subscribes with the key. KIS keeps one notice connection
 * per app key, so a second program streaming on the same key is refused and this stream gives up.
 *
 * @tparam Client The blocking KIS client (it provides `config()` and `rate_limit_stats()`).
 */
template <typename Client>
class KisOrderStream {
public:
  /** @brief How long after a notice the REST reads are expected to show it. */
  static constexpr std::chrono::seconds settle{1};

  /**
   * @brief Constructs the stream; nothing starts until `start()`.
   * @param tls The TLS context for the approval request; borrowed, and must outlive the stream.
   * @param client The trading client; only the loop's thread reads it.
   * @param account The account (notices are per HTS ID, so it is not used).
   */
  KisOrderStream(ssl::context& tls, std::shared_ptr<Client> client, const KisAccount& account)
  : tls_(&tls), client_(std::move(client)) {
    boost::ignore_unused(account);
  }

  KisOrderStream(const KisOrderStream&) = delete;
  KisOrderStream& operator=(const KisOrderStream&) = delete;

  /** @brief Stops the stream. */
  ~KisOrderStream() {
    stop();
  }

  /** @brief Starts the thread over a paced client with an HTS ID; it connects once `prepare()` has a key. */
  void start() {
    const auto& config = client_->config();
    if (config.hts_id_.empty()) {
      inbox_.gave_up("no HTS ID (KIS_HTS_ID or \"hts_id\"), so no KIS order stream");
      return;
    }
    host_.start(*client_, inbox_, [&] {
      session_ = std::make_shared<KisNoticeSession>(
        host_.context(), config.ws_host(), config.ws_port(), config.is_demo_ ? "H0STCNI9" : "H0STCNI0", config.hts_id_,
        inbox_, host_
      );
    });
  }

  /**
   * @brief On the loop's thread, without waiting: starts an approval-key request on the stream's thread when the
   *   running stream has no key, or one a day old, and none is in flight.
   */
  void prepare() {
    if (!host_.running() || inbox_.given_up()) {
      return;
    }
    {
      std::lock_guard<std::mutex> lock(key_mutex_);
      if (requesting_ || key_.valid()) {
        return;
      }
      requesting_ = true;
    }
    const auto& config = client_->config();
    network::HttpClientOptions options;
    options.timeout_ = std::chrono::seconds(10);
    http_ = std::make_shared<network::AsyncHttpClient>(
      host_.context().get_executor(), *tls_, config.rest_host(), config.rest_port(), options
    );
    network::HttpRequest request;
    request.method_ = http::verb::post;
    request.target_ = "/oauth2/Approval";
    request.body_ = config.ws_to_jsonbody();
    request.headers_ = {{"content-type", "utf-8"}};
    http_->async_request(std::move(request), [this](Result<network::HttpResponse> reply) {
      use_reply(reply ? approval_key_from(reply.value().result_int(), reply.value().body()) : std::nullopt);
    });
  }

  /** @brief Closes the connection (waiting at most 2 s) and joins the thread. */
  void stop() {
    host_.stop([this] {
      if (session_) {
        session_->shut();
      }
    });
    session_.reset();
    http_.reset();
  }

  /**
   * @brief Returns the stream's inbox.
   * @return The inbox.
   */
  OrderNoticeInbox& inbox() noexcept {
    return inbox_;
  }

private:
  // On the stream's thread: subscribes with a new key, connecting the first time; without one, gives up.
  void use_reply(std::optional<KisWebsocket> key) {
    if (!key) {
      inbox_.gave_up("the KIS approval-key request failed, so no KIS order stream");
      session_->shut();
      return;
    }
    // On the session's strand, so a reply after `stop()` began connects nothing.
    if (!connect_requested_) {
      connect_requested_ = true;
      session_->open_with(key->approval_key_);
    } else {
      session_->use_key(key->approval_key_);
    }
    std::lock_guard<std::mutex> lock(key_mutex_);
    key_ = std::move(*key);
    requesting_ = false;
  }

  ssl::context* tls_;
  std::shared_ptr<Client> client_;
  OrderNoticeInbox inbox_;
  std::mutex key_mutex_;
  // The approval key and whether a request is in flight, under `key_mutex_`.
  KisWebsocket key_;
  bool requesting_{false};
  std::shared_ptr<KisNoticeSession> session_;
  // The approval request's client, on the stream's context; set on the loop's thread.
  std::shared_ptr<network::AsyncHttpClient> http_;
  // On the stream's thread only.
  bool connect_requested_{false};
  // Last: stopped and destroyed first.
  network::StreamThread host_;
};

} // namespace kis
} // namespace algotradelib
