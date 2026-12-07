#pragma once

#include "./client.hpp"

#include "../../core/book_slots.hpp"
#include "../../core/order_stream.hpp"
#include "../../network/http_client.hpp"
#include "../../network/order_stream_base.hpp"
#include "../../network/ws_session.hpp"

#include <boost/json.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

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

/** @brief The fields that route a JSON reply on KIS's stream; each is empty when absent, empty or `(null)`. */
struct KisReply {
  /** @brief The header's `tr_id`. */
  std::string tr_id_;
  /** @brief The header's `tr_key`. */
  std::string tr_key_;
  /** @brief The body's `rt_cd`, `0` for success. */
  std::string rt_cd_;
  /** @brief The body's `msg_cd`. */
  std::string msg_cd_;
};

/**
 * @brief Reads a JSON reply on KIS's stream once.
 * @param frame The frame.
 * @return Its routing fields, or nothing when it is not a JSON object.
 */
inline std::optional<KisReply> read_reply(std::string_view frame) {
  boost::system::error_code error;
  const auto value = json::parse(frame, error);
  const auto* doc = !error ? value.if_object() : nullptr;
  if (!doc) {
    return std::nullopt;
  }
  const auto part = [doc](std::string_view key) {
    const auto* field = doc->if_contains(key);
    return field ? field->if_object() : nullptr;
  };
  const auto text = [](const json::object* object, std::string_view key) {
    const auto* field = object ? object->if_contains(key) : nullptr;
    const auto read = field && field->is_string() ? std::string_view(field->get_string()) : std::string_view();
    return read == "(null)" ? std::string() : std::string(read);
  };
  const auto* header = part("header");
  const auto* body = part("body");
  KisReply reply;
  reply.tr_id_ = text(header, "tr_id");
  reply.tr_key_ = text(header, "tr_key");
  reply.rt_cd_ = text(body, "rt_cd");
  reply.msg_cd_ = text(body, "msg_cd");
  return reply;
}

/** @brief KIS's domestic real-time book `tr_id` (실시간호가, KRX), the same on real and demo. */
inline constexpr std::string_view book_tr_id = "H0STASP0";

namespace stream_detail {

// One `H0STASP0` record, `width` fields from `record`, or nothing when it does not read: a symbol, a `BSOP_HOUR`
// of six digits on the KST date `day` (`YYYYMMDD`), and ten levels a side whose fields parse.
inline std::optional<DepthSnapshot> read_book_record(
  const std::string_view* record, std::string_view day, std::chrono::system_clock::time_point received
) {
  const auto symbol = record[0];
  const auto hour = record[1];
  const auto phase = record[2];
  const bool digits = std::all_of(hour.begin(), hour.end(), [](char c) {
    return c >= '0' && c <= '9';
  });
  const auto exchange = digits ? detail::korea_timestamp(day, hour) : std::nullopt;
  if (symbol.empty() || !exchange) {
    return std::nullopt;
  }
  DepthSnapshot book;
  book.instrument_.country_ = Country::KR;
  book.instrument_.venue_ = Venue::KRX;
  book.instrument_.symbol_ = std::string(symbol);
  book.currency_ = Currency::krw();
  book.exchange_time_ = exchange;
  book.received_at_ = received;
  // Fields 4-13 are the asks, 14-23 the bids, 24-33 the ask sizes and 34-43 the bid sizes (1-based).
  for (std::size_t level = 0; level < 10; ++level) {
    if (auto ask = detail::depth_level(record[3 + level], record[23 + level])) {
      book.asks_.push_back(*ask);
    }
    if (auto bid = detail::depth_level(record[13 + level], record[33 + level])) {
      book.bids_.push_back(*bid);
    }
  }
  order_depth(book);
  // A phase other than 0 is an expected book (A after the close, B before the open, C a VI, D the after-hours
  // single price); inside KRX's auction windows a book is marked whatever its phase says.
  book.indicative_ =
    (!phase.empty() && phase != "0") || krx::in_auction_window(*exchange) || krx::in_auction_window(received);
  // A book stamped before a call window and delivered late serves no bar past the window's opening.
  book.valid_until_ = krx::next_auction_start(std::min(*exchange, received));
  return book;
}

} // namespace stream_detail

/**
 * @brief Reads an `H0STASP0` frame: `0|H0STASP0|<count>|<fields>`, `count` records of equal width joined by `^`.
 *
 * Reads fields 1-43 of each record (`MKSC_SHRN_ISCD`, `BSOP_HOUR`, `HOUR_CLS_CODE`, ten ask and bid prices, then
 * their sizes). A record under 43 fields, without a symbol, with a `BSOP_HOUR` that is not a time, or with a field
 * that does not parse is rejected; an empty or zero price is no level. Each book carries `venue_` `KRX`, KRW, the
 * `BSOP_HOUR` on the KST date of `received` as `exchange_time_`, and `indicative_` for a `HOUR_CLS_CODE` other than
 * `0` or either instant inside `krx::in_auction_window`. Never throws itself.
 *
 * @tparam Emit A callable taking `(std::string_view symbol, std::optional<DepthSnapshot> book)`.
 * @param frame The frame.
 * @param received When it arrived, on this machine's clock.
 * @param emit Called for each record in wire order: the book, or nothing for a rejected record, with the record's
 *   symbol (empty when it has none).
 * @return `false` for a rejected frame (`1|`, a count of zero or unreadable, or fields not divisible by it), with
 *   nothing emitted.
 */
template <typename Emit>
bool read_books(std::string_view frame, std::chrono::system_clock::time_point received, Emit&& emit) {
  constexpr std::string_view prefix = "0|H0STASP0|";
  if (frame.substr(0, prefix.size()) != prefix) {
    return false;
  }
  const auto rest = frame.substr(prefix.size());
  const auto bar = rest.find('|');
  if (bar == std::string_view::npos) {
    return false;
  }
  std::size_t count = 0;
  const auto counted = std::from_chars(rest.data(), rest.data() + bar, count);
  if (counted.ec != std::errc() || counted.ptr != rest.data() + bar || count == 0) {
    return false;
  }
  std::vector<std::string_view> fields;
  char day[9];
  try {
    for (auto data = rest.substr(bar + 1);;) {
      const auto caret = data.find('^');
      fields.push_back(data.substr(0, caret));
      if (caret == std::string_view::npos) {
        break;
      }
      data.remove_prefix(caret + 1);
    }
    Date date{};
    std::string ignored;
    detail::korea_calendar(received, date, ignored);
    std::snprintf(day, sizeof(day), "%04d%02u%02u", date.year_, date.month_, date.day_);
  } catch (...) {
    return false;
  }
  if (fields.size() % count != 0) {
    return false;
  }
  const auto width = fields.size() / count;
  for (std::size_t index = 0; index < count; ++index) {
    const auto* record = fields.data() + index * width;
    std::optional<DepthSnapshot> book;
    if (width >= 43) {
      try {
        book = stream_detail::read_book_record(record, std::string_view(day, 8), received);
      } catch (...) {
        book.reset();
      }
    }
    emit(record[0], std::move(book));
  }
  return true;
}

namespace stream_detail {

/**
 * @brief The books `KisDepthStream` subscribes on the notice connection: the lanes, their distinct symbols in
 *   subscription order, and the store.
 *
 * Its subscription state is the session's, on the strand; `live` and `give_up` go through `BookSlots`' locks, so
 * the loop's thread may call them.
 */
class KisBookTape {
public:
  /**
   * @brief Takes the lanes (lane `i` is `universe[i]`) and the store; call before the stream starts.
   * @param universe The instruments, already checked by `KisDepthStream::accepts`.
   * @param books The store; must outlive the tape.
   */
  void assign(const std::vector<InstrumentId>& universe, BookSlots& books) {
    books_ = &books;
    instruments_ = universe;
    lanes_.clear();
    symbols_.clear();
    for (std::size_t lane = 0; lane < universe.size(); ++lane) {
      instruments_[lane].venue_ = Venue::KRX;
      lanes_.push_back({universe[lane].symbol_, lane});
      if (std::find(symbols_.begin(), symbols_.end(), universe[lane].symbol_) == symbols_.end()) {
        symbols_.push_back(universe[lane].symbol_);
      }
    }
    std::sort(lanes_.begin(), lanes_.end());
  }

  /**
   * @brief Returns the store.
   * @return The store, or null before `assign`.
   */
  BookSlots* books() const noexcept {
    return books_;
  }

  /**
   * @brief Returns whether the books are live: assigned and not given up.
   * @return `true` while books are subscribed and taken.
   */
  bool live() const {
    return books_ != nullptr && !books_->given_up();
  }

  /**
   * @brief Returns whether a connection subscribes books.
   * @return `true` while live with a symbol.
   */
  bool subscribes() const {
    return live() && !symbols_.empty();
  }

  /**
   * @brief Returns how many distinct symbols are subscribed.
   * @return The count.
   */
  std::size_t count() const noexcept {
    return symbols_.size();
  }

  /**
   * @brief Returns a subscribed symbol.
   * @param index Its place in subscription order, below `count()`.
   * @return The symbol.
   */
  const std::string& symbol(std::size_t index) const {
    return symbols_[index];
  }

  /**
   * @brief The subscription request for a symbol.
   * @param index Its place in subscription order, below `count()`.
   * @param key The approval key.
   * @return The request.
   */
  std::string request(std::size_t index, const std::string& key) const {
    json::object header{{"approval_key", key}, {"custtype", "P"}, {"tr_type", "1"}, {"content-type", "utf-8"}};
    json::object input{{"tr_id", book_tr_id}, {"tr_key", symbols_[index]}};
    return json::serialize(
      json::object{{"header", std::move(header)}, {"body", json::object{{"input", std::move(input)}}}}
    );
  }

  /**
   * @brief Records a symbol's acknowledgement on each of its lanes.
   * @param index Its place in subscription order, below `count()`.
   */
  void acknowledged(std::size_t index) {
    const auto& code = symbols_[index];
    for (auto lane = first(code); lane != lanes_.end() && lane->first == code; ++lane) {
      books_->acknowledged(lane->second);
    }
  }

  /**
   * @brief Puts each valid record of an `H0STASP0` frame to every lane of its symbol, in wire order; a record of an
   *   unsubscribed symbol is ignored. Never throws.
   *
   * A rejected record empties its symbol's lanes, or every lane when it has no symbol, and a rejected frame every
   * lane, until each lane's next book. The books are put and emptied at the store's clock, read when it takes them
   * (`publish_at_` in its place).
   *
   * @param frame The frame.
   * @param received When it arrived, on this machine's clock: each book's `received_at_`.
   */
  void take(std::string_view frame, std::chrono::system_clock::time_point received) {
    if (books_ == nullptr) {
      return;
    }
    const bool taken = read_books(frame, received, [this](std::string_view code, std::optional<DepthSnapshot> book) {
      try {
        if (!book) {
          drop(code);
          return;
        }
        for (auto lane = first(code); lane != lanes_.end() && lane->first == code; ++lane) {
          DepthSnapshot copy = *book;
          copy.instrument_ = instruments_[lane->second];
          if (publish_at_ != nullptr) {
            books_->put(lane->second, std::move(copy), *publish_at_);
          } else {
            books_->put(lane->second, std::move(copy));
          }
        }
      } catch (...) {
        // A copy that could not be made is a book not put: none of the symbol's lanes keeps the book it replaces, even
        // one already given the new book; the notices' thread goes on.
        try {
          drop(code);
        } catch (...) {
        }
      }
    });
    if (!taken) {
      try {
        drop({});
      } catch (...) {
      }
    }
  }

  /**
   * @brief Gives the books up for the run.
   * @param reason A string literal.
   */
  void give_up(const char* reason) {
    if (books_ != nullptr) {
      books_->give_up(reason);
    }
  }

  /** @brief How long a book subscription after the connection's first waits for its reply before the books give up. */
  std::chrono::milliseconds deadline_{std::chrono::seconds(15)};

  /** @brief For tests: when set, the instant books are put and emptied at, in place of the store's clock. */
  const std::chrono::system_clock::time_point* publish_at_{nullptr};

private:
  // Empties the lanes of `code`, or every lane for an empty one, until each one's next book.
  void drop(std::string_view code) {
    if (code.empty()) {
      if (publish_at_ != nullptr) {
        books_->dropped(*publish_at_);
      } else {
        books_->dropped();
      }
      return;
    }
    for (auto lane = first(code); lane != lanes_.end() && lane->first == code; ++lane) {
      if (publish_at_ != nullptr) {
        books_->dropped(lane->second, *publish_at_);
      } else {
        books_->dropped(lane->second);
      }
    }
  }

  std::vector<std::pair<std::string, std::size_t>>::const_iterator first(std::string_view code) const {
    return std::lower_bound(lanes_.begin(), lanes_.end(), code, [](const auto& entry, std::string_view key) {
      return std::string_view(entry.first) < key;
    });
  }

  BookSlots* books_{nullptr};
  // Each lane's instrument as its books carry it (`venue_` KRX), its code and number sorted by code, and the
  // distinct codes in subscription order.
  std::vector<InstrumentId> instruments_;
  std::vector<std::pair<std::string, std::size_t>> lanes_;
  std::vector<std::string> symbols_;
};

} // namespace stream_detail

/**
 * @brief KIS's order-notice connection: subscribes with the HTS ID on every connect and tells the inbox only that an
 *   order notice arrived.
 *
 * Runs on a `network::StreamThread`; `open_with` connects with the first approval key, `use_key` sets a later one. `OPSP0017` and
 * `OPSP8996` give up for the run; any other refusal, and a subscription unacknowledged for 15 s, reconnect (2-30 s,
 * at most 5 in a row). A restored subscription counts as a notice (`resync`).
 *
 * With a `KisBookTape`, each connection subscribes one request at a time, the next on the previous one's
 * acknowledgement: the notices while they are live, then each book symbol (`H0STASP0`). The connection's first
 * request has the 15 s subscription deadline above; each later book request has `KisBookTape::deadline_`. A refused
 * or unanswered book gives up the books alone: the connection stays for live notices, and closes for good when
 * nothing else is live. `OPSP0017` gives up the notices and, with books live, reconnects for them; `OPSP8996`
 * gives up both. Notice frames reach the inbox and book frames the tape whatever else has given up. A disconnect
 * reconnects and subscribes every live part again.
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
   * @param books The books to subscribe after the notices, or null for none; must outlive the session's handlers.
   */
  KisNoticeSession(
    net::io_context& ioc, std::string host, std::string port, std::string tr_id, std::string hts_id,
    OrderNoticeInbox& inbox, network::StreamThread& thread, stream_detail::KisBookTape* books = nullptr
  )
  : WsSession(ioc, std::move(host), std::move(port), options(books != nullptr)),
    tr_id_(std::move(tr_id)),
    hts_id_(std::move(hts_id)),
    inbox_(&inbox),
    thread_(&thread),
    books_(books),
    book_deadline_(strand_) {}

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
      if (self->books_ != nullptr) {
        self->ended();
      }
      self->close();
    });
  }

  /**
   * @brief Returns the transport options: path `/tryitout`, reconnects 2-30 s and at most 5 in a row, a 15 s
   *   subscription deadline, 64 KiB frames (1 MiB with books), 4 queued writes, cleared on disconnect.
   * @param books Whether the session carries books.
   * @return The options.
   */
  static network::WebSocketSessionOptions options(bool books = false) {
    network::WebSocketSessionOptions options;
    options.target_ = "/tryitout";
    options.automatic_reconnect_ = true;
    options.reconnect_initial_ = std::chrono::seconds(2);
    options.reconnect_max_ = std::chrono::seconds(30);
    options.max_reconnect_attempts_ = 5;
    options.subscribe_deadline_ = std::chrono::seconds(15);
    options.max_message_size_ = books ? 1024 * 1024 : 64 * 1024;
    options.max_queued_writes_ = 4;
    options.clear_writes_on_disconnect_ = true;
    return options;
  }

protected:
  /** @brief Subscribes the notices with the HTS ID, or with books and the notices given up, the first book. */
  void on_open() override {
    if (books_ != nullptr) {
      open_parts();
      return;
    }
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
    if (books_ != nullptr) {
      route(message);
      return;
    }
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
   * @brief Marks the subscription lost; with books, a refused send (`"send"`) tears nothing down and changes nothing.
   * @param stage The stage.
   * @param error The error.
   */
  void on_error(std::string_view stage, beast::error_code error) override {
    boost::ignore_unused(stage, error);
    if (books_ != nullptr && stage == "send") {
      return;
    }
    inbox_->ready(false);
    if (books_ != nullptr) {
      ended();
    }
  }

  /** @brief Marks the subscription lost and tells the host. */
  void on_closed() override {
    inbox_->ready(false);
    if (books_ != nullptr) {
      ended();
    }
    thread_->closed();
  }

  /** @brief Gives up after the reconnect cap. */
  void on_gave_up() override {
    inbox_->gave_up("the KIS order stream reconnected 5 times without holding a subscription");
    if (books_ != nullptr) {
      books_->give_up("the KIS stream reconnected 5 times without holding a subscription");
    }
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

  // With books: the notices first while they are live, else the first book (under the connection's deadline).
  void open_parts() {
    pending_ = Pending::NONE;
    book_ = 0;
    // Before the first book of this connection: every lane waits for its acknowledgement and its next book.
    if (books_->books() != nullptr) {
      books_->books()->lost();
    }
    if (!inbox_->given_up()) {
      json::object header{{"approval_key", key_}, {"custtype", "P"}, {"tr_type", "1"}, {"content-type", "utf-8"}};
      json::object input{{"tr_id", tr_id_}, {"tr_key", hts_id_}};
      send(
        json::serialize(
          json::object{{"header", std::move(header)}, {"body", json::object{{"input", std::move(input)}}}}
        )
      );
      pending_ = Pending::NOTICE;
      return;
    }
    if (!books_->subscribes()) {
      close();
      return;
    }
    request_book();
  }

  // Whether a frame's fields after `0|` or `1|` start with the book TR as a whole field.
  static bool is_book_frame(std::string_view rest) noexcept {
    return rest.substr(0, book_tr_id.size()) == book_tr_id &&
      (rest.size() == book_tr_id.size() || rest[book_tr_id.size()] == '|');
  }

  // With books: notice frames to the inbox, book frames to the tape, replies by the request they answer.
  void route(std::string_view message) {
    if (message.size() > 2 && (message[0] == '0' || message[0] == '1') && message[1] == '|') {
      if (classify_frame(message, tr_id_) == KisFrame::NOTICE) {
        inbox_->notice();
      } else if (is_book_frame(message.substr(2)) && books_->live()) {
        // A frame that does not read (one cut after its TR, say) empties every lane.
        books_->take(message, std::chrono::system_clock::now());
      }
      return;
    }
    const auto reply = read_reply(message);
    if (!reply) {
      return;
    }
    if (reply->tr_id_ == "PINGPONG") {
      send(std::string(message));
      return;
    }
    // Connection-wide, whatever is pending.
    if (reply->msg_cd_ == "OPSP8996") {
      inbox_->gave_up("another connection already receives this app key's order notices (OPSP8996)");
      books_->give_up("another connection already receives this app key's stream (OPSP8996)");
      ended();
      close();
      return;
    }
    if (reply->msg_cd_ == "OPSP0017") {
      inbox_->gave_up("KIS refused the HTS ID for order notices (OPSP0017)");
      if (books_->subscribes()) {
        fail("subscribe", net::error::connection_refused);
      } else {
        ended();
        close();
      }
      return;
    }
    if (reply->rt_cd_ == "0") {
      acknowledge(*reply);
      return;
    }
    if (reply->rt_cd_.empty() || pending_ == Pending::NONE) {
      return;
    }
    // A refusal answers the request in flight unless a field it names belongs to another.
    const bool notice = pending_ == Pending::NOTICE;
    const std::string_view tr = notice ? std::string_view(tr_id_) : book_tr_id;
    const std::string_view key = notice ? std::string_view(hts_id_) : std::string_view(books_->symbol(book_));
    if ((!reply->tr_id_.empty() && reply->tr_id_ != tr) || (!reply->tr_key_.empty() && reply->tr_key_ != key)) {
      return;
    }
    if (notice) {
      fail("subscribe", net::error::connection_refused);
      return;
    }
    give_up_books("KIS refused a book subscription");
  }

  // A success for the request in flight: the notices' as today, a book's on each of its lanes; then the next book.
  void acknowledge(const KisReply& reply) {
    if (reply.msg_cd_ != "OPSP0000") {
      return;
    }
    if (pending_ == Pending::NOTICE && reply.tr_id_ == tr_id_) {
      pending_ = Pending::NONE;
      confirm_open();
      inbox_->ready(true);
      if (subscribed_before_) {
        inbox_->resync();
      }
      subscribed_before_ = true;
      next_book();
    } else if (pending_ == Pending::BOOK && reply.tr_id_ == book_tr_id && reply.tr_key_ == books_->symbol(book_)) {
      pending_ = Pending::NONE;
      book_deadline_.cancel();
      books_->acknowledged(book_);
      confirm_open();
      ++book_;
      next_book();
    }
  }

  // Subscribes the next book symbol, if the books are live and one is left.
  void next_book() {
    if (books_->subscribes() && book_ < books_->count()) {
      request_book();
    }
  }

  // Sends the subscription of book `book_`; once the connection is confirmed, its silence past the tape's deadline
  // gives up the books.
  void request_book() {
    send(books_->request(book_, key_));
    pending_ = Pending::BOOK;
    if (!conn_ || !conn_->confirmed_) {
      return;
    }
    book_deadline_.expires_after(books_->deadline_);
    book_deadline_.async_wait([self = shared_notice(), conn = conn_, index = book_](beast::error_code error) {
      if (!error && conn == self->conn_ && self->pending_ == Pending::BOOK && self->book_ == index) {
        self->give_up_books("KIS did not answer a book subscription");
      }
    });
  }

  // The books' terminal step: no later connection subscribes them; with the notices given up too, nothing is live
  // and the session closes for good.
  void give_up_books(const char* reason) {
    pending_ = Pending::NONE;
    book_deadline_.cancel();
    books_->give_up(reason);
    if (inbox_->given_up()) {
      close();
    }
  }

  // A connection ended or is closing: nothing is in flight, so a late reply or the deadline acts on nothing, and
  // every lane has no top until its next acknowledgement and book.
  void ended() {
    pending_ = Pending::NONE;
    book_deadline_.cancel();
    if (books_->books() != nullptr) {
      books_->books()->lost();
    }
  }

  // The reply awaited with books: none, the notices', or book `book_`'s.
  enum class Pending { NONE, NOTICE, BOOK };

  std::string tr_id_;
  std::string hts_id_;
  std::string key_;
  OrderNoticeInbox* inbox_;
  network::StreamThread* thread_;
  stream_detail::KisBookTape* books_;
  net::steady_timer book_deadline_;
  Pending pending_{Pending::NONE};
  // The book symbol in flight, or the next one, in subscription order.
  std::size_t book_{0};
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

  /**
   * @brief Starts the thread over a paced client with an HTS ID, or without one while books are live; it connects
   *   once `prepare()` has a key.
   */
  void start() {
    const auto& config = client_->config();
    if (config.hts_id_.empty()) {
      inbox_.gave_up("no HTS ID (KIS_HTS_ID or \"hts_id\"), so no KIS order stream");
      if (tape_ == nullptr || !tape_->live()) {
        return;
      }
    }
    host_.start(*client_, inbox_, nullptr, tape_ != nullptr ? tape_->books() : nullptr, [&] {
      session_ = std::make_shared<KisNoticeSession>(
        host_.context(), config.ws_host(), config.ws_port(), config.is_demo_ ? "H0STCNI9" : "H0STCNI0", config.hts_id_,
        inbox_, host_, tape_
      );
    });
  }

  /**
   * @brief On the loop's thread, without waiting: starts an approval-key request on the stream's thread when the
   *   running stream has no key, or one a day old, and none is in flight.
   */
  void prepare() {
    if (!host_.running() || (inbox_.given_up() && (tape_ == nullptr || !tape_->live()))) {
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

protected:
  /** @brief The books the session subscribes after the notices; null for an order stream. */
  stream_detail::KisBookTape* tape_{nullptr};

private:
  // On the stream's thread: subscribes with a new key, connecting the first time; without one, gives up.
  void use_reply(std::optional<KisWebsocket> key) {
    if (!key) {
      inbox_.gave_up("the KIS approval-key request failed, so no KIS order stream");
      if (tape_ != nullptr) {
        tape_->give_up("the KIS approval-key request failed");
      }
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

/**
 * @brief KIS's order stream with books (`BrokerTraits<KisBlockingClient>::DepthStream`): after the order notices,
 *   `H0STASP0` (실시간호가, KRX) for each lane's symbol on the same connection, read into `books()`.
 *
 * KIS keeps one stream connection per app key, so the books ride the notices' (see `KisNoticeSession` for the
 * subscriptions). Each book is KRX's ten levels a side with `venue_` `KRX`, whatever venue the lane names; one
 * marked by KIS as an expected book, or stamped or received inside KRX's auction windows, is `indicative_`. A book
 * failure gives up the books, never the notices. Without an HTS ID the books still run, with the notices given up.
 * See `order_stream_t` and `is_depth_stream` for the contract. It is not a `KisOrderStream` to its users (the
 * inheritance is private), so it is never destroyed as one.
 *
 * @tparam Client The blocking KIS client (it provides `config()` and `rate_limit_stats()`).
 */
template <typename Client>
class KisDepthStream : private KisOrderStream<Client> {
  using Base = KisOrderStream<Client>;

public:
  using Base::inbox;
  using Base::prepare;
  using Base::settle;
  using Base::start;
  using Base::stop;

  /**
   * @brief The most distinct symbols subscribed on one connection: KIS refused a 42nd subscription on demo, the
   *   notices' counted among them (observed for trades; provisional for books).
   */
  static constexpr std::size_t max_symbols = 40;

  /**
   * @brief Constructs the stream; nothing starts until `start()`.
   * @param tls The TLS context for the approval request; borrowed, and must outlive the stream.
   * @param client The trading client; only the loop's thread reads it.
   * @param account The account (notices are per HTS ID, so it is not used).
   */
  KisDepthStream(ssl::context& tls, std::shared_ptr<Client> client, const KisAccount& account)
  : Base(tls, std::move(client), account) {
    this->tape_ = &book_tape_;
  }

  /** @brief Stops the stream before the books are destroyed. */
  ~KisDepthStream() {
    this->stop();
  }

  /**
   * @brief Returns whether a lane can be streamed: a Korean instrument addressed by a KIS domestic product number
   *   (six letters and digits, or seven for an ETN).
   * @param instrument The instrument.
   * @return `true` when `set_books` accepts it.
   */
  static bool accepts(const InstrumentId& instrument) {
    return instrument.country_ == Country::KR && detail::valid_domestic_symbol(instrument.symbol_);
  }

  /**
   * @brief Takes the lanes (lane `i` is `universe[i]`; lanes of one symbol share its subscription); call once, before
   *   `start()`. The books give up instead, and nothing is subscribed, with no symbols, a lane `accepts` refuses, or
   *   more distinct symbols than `max_symbols`.
   * @param universe The instruments.
   */
  void set_books(const std::vector<InstrumentId>& universe) {
    const char* refusal = nullptr;
    if (universe.empty()) {
      refusal = "the KIS book stream has no symbols";
    } else if (!std::all_of(universe.begin(), universe.end(), &KisDepthStream::accepts)) {
      refusal = "a lane is not a KIS domestic product number";
    } else if (distinct(universe) > max_symbols) {
      refusal = "more symbols than KIS streams on one connection";
    }
    const std::vector<InstrumentId> none;
    const auto& lanes = refusal != nullptr ? none : universe;
    books_.set_lanes(lanes.size());
    book_tape_.assign(lanes, books_);
    if (refusal != nullptr) {
      book_tape_.give_up(refusal);
    }
  }

  /**
   * @brief Returns the books' store.
   * @return The store.
   */
  BookSlots& books() noexcept {
    return books_;
  }

private:
  static std::size_t distinct(const std::vector<InstrumentId>& universe) {
    std::vector<std::string_view> symbols;
    symbols.reserve(universe.size());
    for (const auto& instrument : universe) {
      symbols.emplace_back(instrument.symbol_);
    }
    std::sort(symbols.begin(), symbols.end());
    return static_cast<std::size_t>(std::unique(symbols.begin(), symbols.end()) - symbols.begin());
  }

  BookSlots books_;
  stream_detail::KisBookTape book_tape_;
};

} // namespace kis
} // namespace algotradelib
