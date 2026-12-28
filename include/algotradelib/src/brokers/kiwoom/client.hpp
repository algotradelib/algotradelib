#pragma once

#include "./config.hpp"
#include "./errors.hpp"

#include "../../core/instrument.hpp"
#include "../../core/market_data.hpp"
#include "../../core/types.hpp"
#include "../common/adapter.hpp"
#include "../common/krx.hpp"

#include <boost/asio/any_completion_handler.hpp>
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/async_result.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/strand.hpp>

#include <array>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace algotradelib::kiwoom {

/**
 * @brief The Kiwoom account selector, which is empty: no Kiwoom endpoint takes an account number,
 *   since the app key determines the account (`ka00001` reports which).
 */
struct KiwoomAccount {
  /**
   * @brief Compares two selectors (the arguments are not used); always equal, since a Kiwoom
   *   credential drives exactly one account.
   * @return `true`.
   */
  friend bool operator==(const KiwoomAccount&, const KiwoomAccount&) {
    return true;
  }
};

/** @brief One account Kiwoom's `ka00001` reports for the bound credential. */
struct KiwoomAccountInfo {
  /** @brief The account number as Kiwoom reported it, for display. */
  std::string account_number_;
};

/**
 * @brief A Kiwoom order's address: order number and symbol, both of which amendments and
 *   cancellations require.
 *
 * The symbol is the six-digit code, without a tape suffix or `A` prefix.
 */
struct KiwoomOrderRef {
  /** @brief Kiwoom's `ord_no`. */
  std::string order_number_;
  /** @brief Kiwoom's `stk_cd`, which its amendment endpoints require beside the order number. */
  std::string symbol_;
};

/**
 * @brief An amendment or cancellation of a Kiwoom order.
 *
 * Kiwoom amends only quantity, price and trigger price (`kt10002`) and cancels by quantity
 * (`kt10003`); the order type, condition and session cannot change, and an amendment asking to
 * change them is refused.
 */
struct KiwoomAmendment {
  /** @brief The order to amend, which carries the symbol Kiwoom requires beside the order number. */
  KiwoomOrderRef order_;
  /**
   * @brief The venue the order rests on, as listed (Kiwoom's `dmst_stex_tp`): `KRX`, `NXT` or
   *   `COMBINED` (SOR). Required: `UNSPECIFIED` is refused before sending, for a cancellation too.
   */
  Venue venue_{Venue::UNSPECIFIED};
  /**
   * @brief The quantity affected, or zero for everything still resting (Kiwoom evaluates `0` when it
   *   processes the instruction, so it cannot overshoot a partial fill).
   */
  Decimal64 quantity_;
  /** @brief The new price, on a modification; absent on an unpriced basis, and refused on a cancellation. */
  std::optional<Decimal64> price_;
  /**
   * @brief The new trigger price (`mdfy_cond_uv`), for amending a stop-limit (`28`) order; must be
   *   empty on a cancellation, which is otherwise refused.
   */
  std::optional<Decimal64> condition_price_;
};

/**
 * @brief Kiwoom's acknowledgement of an accepted order, amendment or cancellation.
 *
 * Acceptance means Kiwoom recorded the instruction, not that it executed; read the state back through
 * the working-order listing (`ka10075`) or order history (`kt00007`).
 */
struct KiwoomOrderAck {
  /** @brief The normalized acknowledgement, whose `accepted_at_` is local receipt. */
  OrderAck ack_;
  /** @brief The reference a later amendment must address. */
  KiwoomOrderRef order_;
  /**
   * @brief Kiwoom's `base_orig_ord_no` (모주문번호) on an amendment: the order the amendment chain
   *   began with, not necessarily the one addressed.
   */
  std::string base_order_number_;
  /** @brief The quantity Kiwoom echoed on an amendment, `mdfy_qty` or `cncl_qty`. Empty on a placement. */
  std::optional<Decimal64> amended_quantity_;
};

/** @brief One Kiwoom order that is still open to modification or cancellation. */
struct KiwoomOpenOrder {
  /** @brief The order's normalized state. */
  OrderSnapshot order_;
  /** @brief The reference an amendment must address. */
  KiwoomOrderRef order_ref_;
  /** @brief Kiwoom's `orig_ord_no`: which earlier order this one superseded. Lineage, not an address. */
  std::string original_order_number_;
  /** @brief How much Kiwoom says is still unfilled, `oso_qty`, and therefore still amendable. */
  std::optional<Decimal64> amendable_quantity_;
  /**
   * @brief Kiwoom's order-type name on the row (`trde_tp`), verbatim, such as `보통` or `시장가`.
   *
   * Responses give a Korean name rather than the numeric request code, so
   * `OrderSnapshot::shape_code_` is empty on Kiwoom rows.
   */
  std::string shape_name_;
};

/** @brief One page of Kiwoom orders that remain modifiable or cancellable. */
struct KiwoomOpenOrderPage {
  /** @brief The rows on this page. */
  std::vector<KiwoomOpenOrder> orders_;
  /** @brief When the page arrived, on this machine's clock. */
  std::chrono::system_clock::time_point received_at_;
};

/**
 * @brief A Kiwoom order-history query: one date (`kt00007` takes no range, so a multi-day query is
 *   refused).
 */
struct KiwoomHistoryQuery {
  /** @brief The single 주문일자 to list. */
  Date date_;
  /** @brief Restrict to one symbol, which Kiwoom expresses as `stk_cd`. Empty lists every symbol. */
  std::string symbol_;
};

/**
 * @brief Returns today's date in Korea (UTC+9), the date Kiwoom requests are made in.
 * @return The date.
 */
inline Date today_in_seoul() {
  const auto parts = utc_parts(std::chrono::system_clock::now() + std::chrono::hours(9));
  Date date;
  date.year_ = parts.tm_year + 1900;
  date.month_ = parts.tm_mon + 1;
  date.day_ = parts.tm_mday;
  return date;
}

/**
 * @brief Makes the error that refuses a new order or an amendment while
 *   `KiwoomConfig::holdings_position_scope_` is not stated.
 *
 * Without it the library cannot establish what the account holds, so an order could be sized against
 * an empty portfolio. An amendment is refused too, since repricing can make a resting order fill.
 * Cancellations, including `cancel_quantity()`, are never refused. The client applies it to every
 * placement and amendment, however they arrive.
 *
 * @return An `INVALID_ARGUMENT` error (`holdings_scope_unestablished`, not sent) naming the setting.
 */
inline std::optional<BrokerError> unestablished_holdings_scope() {
  return adapter::local_refusal(
    "holdings_scope_unestablished",
    "this library cannot establish what a Kiwoom account holds -- kt00018 names one venue "
    "(dmst_stex_tp: KRX or NXT) and publishes no all-venue value, and whether that filters the "
    "positions or only values them is not stated -- so it will not place a new order, or reprice a "
    "resting one into a fillable price, against a position it cannot read. Cancelling is "
    "unaffected, including cancel_quantity(). To proceed, assert what the parameter means by "
    "setting KiwoomConfig::holdings_position_scope_ to KiwoomPositionScope::VALUATION_ONLY, having "
    "read its documentation -- an assertion that is wrong undercounts the account"
  );
}

/**
 * @brief Refuses an idempotency key, which Kiwoom does not offer (an order carrying
 *   `client_order_id_` is refused before sending).
 * @param order The order.
 * @return An `INVALID_ARGUMENT` error if the order has a client order id, otherwise `std::nullopt`.
 */
inline std::optional<BrokerError> unsupported_client_order_id(const OrderRequest& order) {
  if (!order.client_order_id_) {
    return std::nullopt;
  }
  return adapter::local_refusal(
    "client_order_id_unsupported",
    "Kiwoom publishes no caller-supplied order identifier; its order endpoints accept no such "
    "field and it would be silently dropped"
  );
}

/**
 * @brief Tests whether a trigger price is one Kiwoom can carry (`cond_uv`, `mdfy_cond_uv`).
 * @param trigger The trigger price.
 * @return `true` if it is a positive whole number of won.
 */
inline bool valid_trigger_value(const Decimal64& trigger) {
  return trigger.coefficient() > 0 && trigger.scale() == 0;
}

/**
 * @brief Checks that a trigger price is present exactly when the order type takes one (only
 *   `STOP_LIMIT`, Kiwoom's `28`) and is a positive whole number of won.
 *
 * Its direction relative to the limit is not checked (Kiwoom documents none).
 *
 * @param type The order type.
 * @param trigger The trigger price.
 * @return An `INVALID_ARGUMENT` error, or `std::nullopt`.
 */
inline std::optional<BrokerError> invalid_trigger(OrderType type, const std::optional<Decimal64>& trigger) {
  if (carries_trigger_price(type)) {
    if (!trigger) {
      return adapter::local_refusal(
        "invalid_trigger_price", "a Kiwoom stop-limit order (28) requires a trigger price in cond_uv"
      );
    }
    if (!valid_trigger_value(*trigger)) {
      return adapter::local_refusal(
        "invalid_trigger_price", "a Kiwoom trigger price must be a positive whole number of won"
      );
    }
    return std::nullopt;
  }
  if (trigger) {
    return adapter::local_refusal(
      "invalid_trigger_price",
      "Kiwoom takes a trigger price only on a stop-limit order (28); on this basis it would be "
      "dropped"
    );
  }
  return std::nullopt;
}

/// \cond ATL_KIWOOM_DETAIL
namespace detail {

/**
 * @brief Reads a market-data price or quantity without its `+` or `-`, which is Kiwoom's change direction, not a sign.
 *
 * Nothing if absent, empty or unreadable. For an amount that can be negative use `signed_value`.
 */
inline std::optional<Decimal64> magnitude(const json::object& row, std::string_view key) {
  const auto value = row.if_contains(key);
  if (!value || !value->is_string()) {
    return std::nullopt;
  }
  std::string_view text(value->as_string());
  if (!text.empty() && (text.front() == '+' || text.front() == '-')) {
    text.remove_prefix(1);
  }
  if (text.empty()) {
    return std::nullopt;
  }
  for (const char digit : text) {
    if ((digit < '0' || digit > '9') && digit != '.') {
      return std::nullopt;
    }
  }
  return Decimal64::parse(text);
}

/** @brief Reads a magnitude, or zero if it is absent or unreadable. */
inline Decimal64 magnitude_or_zero(const json::object& row, std::string_view key) {
  const auto value = magnitude(row, key);
  return value ? *value : Decimal64();
}

/**
 * @brief Reads a field whose minus sign is arithmetic (profit and loss, return ratios, `kt00001`/`kt00010` deposits).
 *
 * Kiwoom describes the signed prices of `kt00018` (현재가) in the same words; read those with `magnitude`.
 * Nothing if absent, empty or unreadable.
 */
inline std::optional<Decimal64> signed_value(const json::object& row, std::string_view key) {
  const auto value = row.if_contains(key);
  if (!value || !value->is_string()) {
    return std::nullopt;
  }
  const std::string_view text(value->as_string());
  if (text.empty()) {
    return std::nullopt;
  }
  std::size_t index = (text.front() == '+' || text.front() == '-') ? 1 : 0;
  if (index == text.size()) {
    return std::nullopt;
  }
  for (; index < text.size(); ++index) {
    if ((text[index] < '0' || text[index] > '9') && text[index] != '.') {
      return std::nullopt;
    }
  }
  return Decimal64::parse(text);
}

/**
 * @brief Reads a magnitude that a risk check or a strategy consumes; throws if it is absent or unreadable.
 *
 * `magnitude_or_zero` there would report a garbled holding or order as none.
 */
inline Decimal64 required_magnitude(const json::object& row, std::string_view key) {
  const auto value = magnitude(row, key);
  if (!value) {
    throw std::runtime_error("missing or unreadable numeric field: " + std::string(key));
  }
  return *value;
}

/** @brief Reads a signed field; throws if it is absent or unreadable. */
inline Decimal64 required_signed(const json::object& row, std::string_view key) {
  const auto value = signed_value(row, key);
  if (!value) {
    throw std::runtime_error("missing or unreadable numeric field: " + std::string(key));
  }
  return *value;
}

/** @brief Reads a signed field, or zero if it is absent or unreadable. */
inline Decimal64 signed_or_zero(const json::object& row, std::string_view key) {
  const auto value = signed_value(row, key);
  return value ? *value : Decimal64();
}

/** @brief Reads a string field, or an empty string if it is absent or not a string. */
inline std::string text_field(const json::object& row, std::string_view key) {
  const auto value = row.if_contains(key);
  if (!value || !value->is_string()) {
    return {};
  }
  return std::string(value->as_string());
}

/**
 * @brief Returns the symbol without the `A` prefix of `kt00007` and `kt00018` and without the tape suffix (`_AL`).
 */
inline std::string bare_symbol(std::string_view reported) {
  std::string_view symbol = reported;
  if (symbol.size() > 1 && symbol.front() == 'A') {
    symbol.remove_prefix(1);
  }
  if (const auto underscore = symbol.find('_'); underscore != std::string_view::npos) {
    symbol = symbol.substr(0, underscore);
  }
  return std::string(symbol);
}

/** @brief Reads Kiwoom's `HHmmss` or `HH:mm:ss` clock time as an instant on `date` in Seoul. */
inline std::optional<std::chrono::system_clock::time_point> seoul_timestamp(const Date& date, std::string_view clock) {
  std::string digits;
  for (const char character : clock) {
    if (character >= '0' && character <= '9') {
      digits.push_back(character);
    } else if (character != ':') {
      return std::nullopt;
    }
  }
  if (digits.size() != 6) {
    return std::nullopt;
  }
  if (!is_valid_date(date)) {
    return std::nullopt;
  }
  std::tm parts{};
  parts.tm_year = date.year_ - 1900;
  parts.tm_mon = date.month_ - 1;
  parts.tm_mday = date.day_;
  parts.tm_hour = (digits[0] - '0') * 10 + (digits[1] - '0');
  parts.tm_min = (digits[2] - '0') * 10 + (digits[3] - '0');
  parts.tm_sec = (digits[4] - '0') * 10 + (digits[5] - '0');
  parts.tm_isdst = 0;
  const std::time_t utc = core_detail::utc_to_time(parts) - 9 * 3600;
  return std::chrono::system_clock::from_time_t(utc);
}

/** @brief Reads Kiwoom's `YYYYMMDD` as a calendar date, or nothing if it is not one. */
inline std::optional<Date> compact_date(std::string_view text) {
  return broker_detail::compact_date(text);
}

/** @brief Reads a `YYYYMMDD` field: absent, `null` or empty is not stated; anything but a real date is unreadable. */
inline StatedDate stated_compact_date(const json::object& row, std::string_view key) {
  const auto value = row.if_contains(key);
  if (!value || value->is_null()) {
    return StatedDate{};
  }
  if (!value->is_string()) {
    return StatedDate::unreadable();
  }
  const std::string_view text(value->as_string());
  if (text.empty()) {
    return StatedDate{};
  }
  const auto date = compact_date(text);
  return date ? StatedDate::stated(*date) : StatedDate::unreadable();
}

/** @brief Renders a calendar date as Kiwoom's `YYYYMMDD`. */
inline std::string compact_text(const Date& date) {
  std::string text(8, '0');
  int year = date.year_;
  for (int index = 3; index >= 0; --index) {
    text[static_cast<std::size_t>(index)] = static_cast<char>('0' + year % 10);
    year /= 10;
  }
  text[4] = static_cast<char>('0' + date.month_ / 10);
  text[5] = static_cast<char>('0' + date.month_ % 10);
  text[6] = static_cast<char>('0' + date.day_ / 10);
  text[7] = static_cast<char>('0' + date.day_ % 10);
  return text;
}

} // namespace detail
/// \endcond

/**
 * @brief One row of Kiwoom's order-type table: the numeric request code, the Korean names its
 *   listings report, and the normalized shape.
 *
 * The unfilled and filled listings (`ka10075` 미체결, `ka10076` 체결) and history (`kt00007`, `kt00009`) name some shapes
 * differently (`보통` vs `지정가`), hence two names. These are the documented names; a server may write
 * another (the demo server's history says `보통가`, which `KiwoomClient` reads on the demo only).
 */
struct KiwoomOrderShapeRow {
  /** @brief The numeric `trde_tp` a request carries, or null for a shape this library cannot send. */
  const char* code_;
  /** @brief The name `kt10000`, `ka10075` and `ka10076` use. */
  const char* name_;
  /** @brief The name `kt00007` and `kt00009` use, or null where it is the same as `name_`. */
  const char* alternate_name_;
  /** @brief The normalized price basis. */
  OrderType type_;
  /** @brief The normalized execution condition. */
  TimeInForce time_in_force_;
  /** @brief The normalized session. */
  OrderSession session_;
  /** @brief Whether this adapter may *send* the code, as opposed to reading it. */
  bool requestable_;
};

/**
 * @brief Kiwoom's order-type (`trde_tp`) table, from its API specification.
 *
 * `시간외단일가` (after-hours single price) has no request code: it can be read, not placed. Kiwoom
 * publishes no per-venue restriction, so a venue-specific refusal comes from Kiwoom with its own
 * code.
 */
inline constexpr std::array<KiwoomOrderShapeRow, 21> kOrderShapes{{
  // Each row: code, name, alternate name, type, condition, session, requestable.
  {"0", "보통", "지정가", OrderType::LIMIT, TimeInForce::DAY, OrderSession::REGULAR, true},
  {"3", "시장가", nullptr, OrderType::MARKET, TimeInForce::DAY, OrderSession::REGULAR, true},
  {"5", "조건부지정가", nullptr, OrderType::CONDITIONAL_LIMIT, TimeInForce::DAY, OrderSession::REGULAR, true},
  {"6", "최유리지정가", nullptr, OrderType::BEST_LIMIT, TimeInForce::DAY, OrderSession::REGULAR, true},
  {"7", "최우선지정가", nullptr, OrderType::PRIMARY_LIMIT, TimeInForce::DAY, OrderSession::REGULAR, true},
  {"10", "보통(IOC)", "지정가(IOC)", OrderType::LIMIT, TimeInForce::IMMEDIATE_OR_CANCEL, OrderSession::REGULAR, true},
  {"13", "시장가(IOC)", nullptr, OrderType::MARKET, TimeInForce::IMMEDIATE_OR_CANCEL, OrderSession::REGULAR, true},
  {"16", "최유리(IOC)", nullptr, OrderType::BEST_LIMIT, TimeInForce::IMMEDIATE_OR_CANCEL, OrderSession::REGULAR, true},
  {"20", "보통(FOK)", "지정가(FOK)", OrderType::LIMIT, TimeInForce::FILL_OR_KILL, OrderSession::REGULAR, true},
  {"23", "시장가(FOK)", nullptr, OrderType::MARKET, TimeInForce::FILL_OR_KILL, OrderSession::REGULAR, true},
  {"26", "최유리(FOK)", nullptr, OrderType::BEST_LIMIT, TimeInForce::FILL_OR_KILL, OrderSession::REGULAR, true},
  {"29", "중간가", nullptr, OrderType::MID_PRICE, TimeInForce::DAY, OrderSession::REGULAR, true},
  {"30", "중간가(IOC)", nullptr, OrderType::MID_PRICE, TimeInForce::IMMEDIATE_OR_CANCEL, OrderSession::REGULAR, true},
  {"31", "중간가(FOK)", nullptr, OrderType::MID_PRICE, TimeInForce::FILL_OR_KILL, OrderSession::REGULAR, true},
  {"61", "장시작전시간외", nullptr, OrderType::CLOSING_PRICE, TimeInForce::DAY, OrderSession::PRE_MARKET, true},
  {"81", "장마감후시간외", nullptr, OrderType::CLOSING_PRICE, TimeInForce::DAY, OrderSession::AFTER_HOURS, true},
  {"40", "보통(GTP)", nullptr, OrderType::LIMIT, TimeInForce::DAY, OrderSession::GTP, true},
  {"46", "최유리(GTP)", nullptr, OrderType::BEST_LIMIT, TimeInForce::DAY, OrderSession::GTP, true},
  {"47", "최우선(GTP)", nullptr, OrderType::PRIMARY_LIMIT, TimeInForce::DAY, OrderSession::GTP, true},
  {"28", "스톱지정가", nullptr, OrderType::STOP_LIMIT, TimeInForce::DAY, OrderSession::REGULAR, true},
  {nullptr, "시간외단일가", nullptr, OrderType::LIMIT, TimeInForce::DAY, OrderSession::AFTER_HOURS_AUCTION, false},
}};

/**
 * @brief Finds Kiwoom's order-type code for an order shape.
 * @param type The order type.
 * @param time_in_force The execution condition.
 * @param session The session.
 * @param division Set to the code on success.
 * @return An `INVALID_ARGUMENT` error (before any request) if Kiwoom has no code for the shape or
 *   the code cannot be sent, otherwise `std::nullopt`.
 */
inline std::optional<BrokerError> order_division(
  OrderType type, TimeInForce time_in_force, OrderSession session, std::string& division
) {
  const KiwoomOrderShapeRow* matched = nullptr;
  for (const auto& row : kOrderShapes) {
    if (row.type_ == type && row.time_in_force_ == time_in_force && row.session_ == session) {
      matched = &row;
      break;
    }
  }
  if (matched == nullptr) {
    return adapter::local_refusal(
      "unsupported_order",
      "Kiwoom publishes no order code for this combination of price basis, validity condition and "
      "session"
    );
  }
  if (!matched->requestable_ || matched->code_ == nullptr) {
    const auto why = matched->code_ == nullptr ?
      ": it publishes no order code for that shape at all" :
      ": the code is read on a response and not sent on a request";
    return adapter::local_refusal(
      "unsupported_order",
      std::string("Kiwoom reports ") + matched->name_ + " on an inquiry but this library cannot place one" + why
    );
  }
  division = matched->code_;
  return std::nullopt;
}

/**
 * @brief Looks up an order shape by the Korean name a response gives (either listing's spelling).
 * @param name The name.
 * @return The row, or null if neither column has it (the caller then leaves the shape `UNKNOWN`).
 */
inline const KiwoomOrderShapeRow* shape_by_name(std::string_view name) noexcept {
  for (const auto& row : kOrderShapes) {
    if (name == row.name_) {
      return &row;
    }
    if (row.alternate_name_ != nullptr && name == row.alternate_name_) {
      return &row;
    }
  }
  return nullptr;
}

/**
 * @brief Looks up an order shape by Kiwoom's numeric `trde_tp` code.
 * @param code The code.
 * @return The row, or null if the table has none.
 */
inline const KiwoomOrderShapeRow* shape_by_code(std::string_view code) noexcept {
  for (const auto& row : kOrderShapes) {
    if (row.code_ != nullptr && code == row.code_) {
      return &row;
    }
  }
  return nullptr;
}

/**
 * @brief Returns Kiwoom's `dmst_stex_tp` value for a venue.
 * @param venue The venue.
 * @return The code, or an empty string where none is sent.
 */
inline const char* exchange_code(Venue venue) noexcept {
  switch (venue) {
    case Venue::KRX:
      return "KRX";
    case Venue::NXT:
      return "NXT";
    case Venue::COMBINED:
      return "SOR";
    case Venue::UNSPECIFIED:
      return "";
  }
  return "";
}

/**
 * @brief Returns the venue a Kiwoom order reaches: the one it names (Kiwoom requires one, so an
 *   order naming none is refused before sending).
 * @param asked The order's venue.
 * @return `asked`.
 */
inline constexpr Venue kiwoom_effective_route(Venue asked) noexcept {
  return asked;
}

/**
 * @brief Converts a venue Kiwoom names on a response (`stex_tp`, `dmst_stex_tp`).
 * @param code The value.
 * @return The venue, or `UNSPECIFIED` if unrecognized.
 */
inline Venue normalized_venue(std::string_view code) noexcept {
  if (code == "KRX" || code == "1") {
    return Venue::KRX;
  }
  if (code == "NXT" || code == "2") {
    return Venue::NXT;
  }
  if (code == "SOR" || code == "0") {
    return Venue::COMBINED;
  }
  return Venue::UNSPECIFIED;
}

/**
 * @brief Returns the venue of a working-order row (`ka10075`) from its `stex_tp` and `sor_yn`.
 *
 * `sor_yn` `Y` means `Venue::COMBINED` (SOR) whatever `stex_tp` says; otherwise `stex_tp` decides.
 * How Kiwoom lists a resting SOR order has not been observed.
 *
 * @param stex_tp The row's `stex_tp`.
 * @param sor_yn The row's `sor_yn`.
 * @return The venue.
 */
inline Venue listed_venue(std::string_view stex_tp, std::string_view sor_yn) noexcept {
  if (sor_yn == "Y") {
    return Venue::COMBINED;
  }
  return normalized_venue(stex_tp);
}

/**
 * @brief Reads the side from Kiwoom's free-text `io_tp_nm` (such as `+매수`, `현금매도`,
 *   `매수정정`), by whether it contains 매수 or 매도.
 * @param text The text.
 * @return The side, or `std::nullopt` if neither (the listing being read then fails rather than
 *   default to `BUY`).
 */
inline std::optional<OrderSide> normalized_order_side(std::string_view text) noexcept {
  if (text.find("매수") != std::string_view::npos) {
    return OrderSide::BUY;
  }
  if (text.find("매도") != std::string_view::npos) {
    return OrderSide::SELL;
  }
  return std::nullopt;
}

/**
 * @brief Reads an order status from Kiwoom's Korean word.
 * @param text The word (`ord_stt` or `acpt_tp`).
 * @return `PENDING` for `접수` (received) and `확인` (confirmed), `FILLED` for `체결`, `CANCELED` for
 *   `취소`, and `UNKNOWN` for any other word.
 */
inline OrderStatus normalized_order_status(std::string_view text) noexcept {
  if (text == "접수") {
    return OrderStatus::PENDING;
  }
  if (text == "확인") {
    return OrderStatus::PENDING;
  }
  if (text == "체결") {
    return OrderStatus::FILLED;
  }
  if (text == "취소") {
    return OrderStatus::CANCELED;
  }
  return OrderStatus::UNKNOWN;
}

/**
 * @brief The intervals this client requests a chart for.
 *
 * Kiwoom also serves 3, 5, 10, 15, 30, 45 and 60 minutes through `ka10080`'s `tic_scope`, but their row stamps are not
 * established yet.
 */
inline constexpr BarInterval served_intervals[] = {
  {1, BarUnit::MINUTE},
  {1, BarUnit::DAY},
  {1, BarUnit::WEEK},
  {1, BarUnit::MONTH},
  {1, BarUnit::YEAR},
};

/** @brief A chart endpoint: its `api-id` and the array field it returns its rows in. */
struct Chart {
  /** @brief The `api-id`. */
  const char* api_id_;
  /** @brief The field. */
  const char* rows_field_;
};

/**
 * @brief Returns the chart endpoint for bars of a unit.
 * @param unit The unit of an interval in `served_intervals`.
 * @return The endpoint.
 */
inline constexpr Chart chart_of(BarUnit unit) noexcept {
  switch (unit) {
    case BarUnit::DAY:
      return {"ka10081", "stk_dt_pole_chart_qry"};
    case BarUnit::WEEK:
      return {"ka10082", "stk_stk_pole_chart_qry"};
    case BarUnit::MONTH:
      return {"ka10083", "stk_mth_pole_chart_qry"};
    case BarUnit::YEAR:
      return {"ka10094", "stk_yr_pole_chart_qry"};
    case BarUnit::MINUTE:
      return {"ka10080", "stk_min_pole_chart_qry"};
    case BarUnit::SECOND:
    case BarUnit::HOUR:
      break;
  }
  return {"", ""};
}

/**
 * @brief Refuses a bar interval this client requests no chart for (`served_intervals`).
 * @param interval The interval.
 * @return An `INVALID_ARGUMENT` error (not sent), or `std::nullopt`.
 */
inline std::optional<BrokerError> unsupported_bar_interval(BarInterval interval) {
  if (interval_served(served_intervals, interval)) {
    return std::nullopt;
  }
  return adapter::local_refusal(
    "unsupported_interval", "this Kiwoom client does not request " + bar_interval_name(interval) + " bars"
  );
}

/**
 * @brief Kiwoom's deposit detail (`kt00001`), as reported; `buying_power` reads `spendable_` from it,
 *   and the rest is reachable through `session.client()`.
 */
struct KiwoomDeposit {
  /**
   * @brief What the account can buy paying in full, without credit (`100stk_ord_alow_amt`);
   *   `BuyingPower::cash_` is this, not `orderable_`, which counts collateral.
   */
  Decimal64 spendable_;
  /** @brief `ord_alow_amt` 주문가능금액: orderable *including* what margin and 대용금 allow. */
  Decimal64 orderable_;
  /** @brief `entr` 예수금: the cash deposit. */
  Decimal64 deposit_;
  /** @brief `d2_entra` D+2 추정예수금: the deposit once today's trades settle. */
  Decimal64 settled_deposit_;
  /** @brief `repl_amt` 대용금: securities pledged as collateral, which is not cash. */
  Decimal64 substitute_amount_;
  /** @brief `pymn_alow_amt` 출금가능금액: what may be withdrawn. */
  Decimal64 withdrawable_;
  /** @brief The currency every figure above is in, which is won. */
  Currency currency_;
  /** @brief When the figures arrived, on this machine's clock. */
  std::chrono::system_clock::time_point received_at_;
};

/** @brief One margin tier of Kiwoom's `kt00010` answer: what may be ordered at that 증거금률. */
struct KiwoomMarginTier {
  /** @brief The margin rate the row applies to, as a percentage: 20, 30, 40, 50, 60 or 100. */
  int margin_percent_{0};
  /** @brief Whether this row is the 증거금감면 (reduced-margin) variant of its rate. */
  bool reduced_{false};
  /** @brief The orderable amount at this margin rate (`profa_NNord_alow_amt`), if Kiwoom reported one. */
  std::optional<Decimal64> amount_;
  /** @brief `profa_NNord_alowq`: the orderable quantity at this rate. Empty as for `amount_`. */
  std::optional<Decimal64> quantity_;
};

/**
 * @brief What may be ordered of one instrument, per margin tier (`kt00010`), reachable through
 *   `session.client()`.
 *
 * There is no single affordable quantity: which tier applies depends on the instrument's margin
 * rate, which Kiwoom does not select for you.
 */
struct KiwoomOrderableAmount {
  /**
   * @brief Always seven 증거금률 tiers: 20, 30, 40, 50, 60 and 100 %, then the 60 % 증거금감면 tier
   *   (`reduced_`). A tier's figures are empty where Kiwoom sent none.
   */
  std::vector<KiwoomMarginTier> tiers_;
  /** @brief `ord_alowa` 주문가능현금: the cash available to order with. */
  Decimal64 orderable_cash_;
  /** @brief `wthd_alowa` 인출가능금액. */
  Decimal64 withdrawable_;
  /** @brief `d2entra` D+2 추정예수금. */
  Decimal64 settled_deposit_;
  /** @brief `profa_rdex_aplc_tp`: whether the 증거금감면 tiers are the ones in force (`1`) or not (`0`). */
  bool margin_reduction_applies_{false};
  /** @brief The currency every amount above is in, which is won. */
  Currency currency_;
  /** @brief When the figures arrived, on this machine's clock. */
  std::chrono::system_clock::time_point received_at_;
};

class KiwoomBlockingClient;

/**
 * @brief The asynchronous Kiwoom REST client: market data, account inquiries and orders for domestic
 *   stocks.
 *
 * It requests an access token when first needed, and again after Kiwoom refuses the one it holds;
 * one refresh is shared among concurrent requests, and a refused request is not sent again.
 * Create it with `std::make_shared`. Each completion runs on the handler's associated executor, or on
 * the client's strand if it has none. Before trading, state the holdings settings in `KiwoomConfig`.
 * A blocking wrapper is `KiwoomBlockingClient`.
 */
class KiwoomClient : public std::enable_shared_from_this<KiwoomClient> {
public:
  /** @brief Completion handler for one normalized quote. */
  using QuoteHandler = net::any_completion_handler<void(Result<QuoteSnapshot>)>;
  /** @brief Completion handler for one normalized bar series. */
  using BarsHandler = net::any_completion_handler<void(Result<BarSeries>)>;
  /** @brief Completion handler for one normalized order book. */
  using DepthHandler = net::any_completion_handler<void(Result<DepthSnapshot>)>;
  /** @brief Completion handler for one instrument's price bounds. */
  using PriceLimitsHandler = net::any_completion_handler<void(Result<PriceLimits>)>;
  /** @brief Completion handler for recent executions. */
  using TradesHandler = net::any_completion_handler<void(Result<std::vector<TradePrint>>)>;
  /** @brief Completion handler for one instrument's reference data. */
  using InstrumentHandler = net::any_completion_handler<void(Result<Instrument>)>;
  /** @brief Completion handler for one normalized holdings snapshot. */
  using HoldingsHandler = net::any_completion_handler<void(Result<HoldingsSnapshot>)>;
  /** @brief Completion handler for one normalized buying-power reading. */
  using BuyingPowerHandler = net::any_completion_handler<void(Result<BuyingPower>)>;
  /** @brief Completion handler for Kiwoom's own fuller deposit detail. */
  using DepositHandler = net::any_completion_handler<void(Result<KiwoomDeposit>)>;
  /** @brief Completion handler for Kiwoom's per-margin-tier orderable amounts and quantities. */
  using OrderableHandler = net::any_completion_handler<void(Result<KiwoomOrderableAmount>)>;
  /** @brief Completion handler for the one account the bound credential drives. */
  using AccountsHandler = net::any_completion_handler<void(Result<std::vector<KiwoomAccountInfo>>)>;
  /** @brief Completion handler for one Kiwoom order acknowledgement. */
  using OrderAckHandler = net::any_completion_handler<void(Result<KiwoomOrderAck>)>;
  /** @brief Completion handler for one page of modifiable or cancellable orders. */
  using OpenOrderHandler = net::any_completion_handler<void(Result<KiwoomOpenOrderPage>)>;
  /** @brief Completion handler for one normalized page of order history. */
  using OrderPageHandler = net::any_completion_handler<void(Result<OrderPage>)>;
  /** @brief Internal completion handler for a shared access-token refresh. */
  using TokenHandler = net::any_completion_handler<void(std::optional<BrokerError>)>;

  /** @brief The completion handler type of `async_ensure_token`. */
  using TokenResultHandler = net::any_completion_handler<void(Result<KiwoomRest>)>;

  /**
   * @brief Constructs a client; nothing is sent until the first request.
   * @param executor The executor its strand runs on.
   * @param context The TLS context; borrowed, and must outlive the client.
   * @param config The credentials, environment and holdings settings.
   * @param options HTTP options (set `rate_limit_` to pace requests).
   */
  KiwoomClient(
    net::any_io_executor executor, ssl::context& context, KiwoomConfig config, network::HttpClientOptions options = {}
  )
  : strand_(net::make_strand(std::move(executor))),
    config_(std::move(config)),
    http_(
      std::make_shared<network::AsyncHttpClient>(strand_, context, config_.rest_host(), config_.rest_port(), options)
    ) {}

  /**
   * @brief Requests and normalizes a current quote, from `ka10007` 시세표성정보요청.
   * @tparam CompletionToken An Asio completion token.
   * @param instrument The instrument.
   * @param token The completion token.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_quote(InstrumentId instrument, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<QuoteSnapshot>)>(
      [self = shared_from_this()](auto handler, InstrumentId subject) mutable {
        net::post(self->strand_, [self, subject = std::move(subject), handler = std::move(handler)]() mutable {
          self->start_market_read<QuoteSnapshot>(
            std::move(subject), "ka10007", "/api/dostk/mrkcond", QuoteHandler(std::move(handler)),
            &KiwoomClient::parse_quote
          );
        });
      },
      token, std::move(instrument)
    );
  }

  /**
   * @brief Requests today's upper and lower price bound, from the same `ka10007` response.
   * @tparam CompletionToken An Asio completion token.
   * @param instrument The instrument.
   * @param token The completion token.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_price_limits(InstrumentId instrument, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<PriceLimits>)>(
      [self = shared_from_this()](auto handler, InstrumentId subject) mutable {
        net::post(self->strand_, [self, subject = std::move(subject), handler = std::move(handler)]() mutable {
          self->start_market_read<PriceLimits>(
            std::move(subject), "ka10007", "/api/dostk/mrkcond", PriceLimitsHandler(std::move(handler)),
            &KiwoomClient::parse_price_limits
          );
        });
      },
      token, std::move(instrument)
    );
  }

  /**
   * @brief Requests the resting orders on both sides of the book, from `ka10004` 주식호가요청.
   * @tparam CompletionToken An Asio completion token.
   * @param instrument The instrument.
   * @param token The completion token.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_depth(InstrumentId instrument, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<DepthSnapshot>)>(
      [self = shared_from_this()](auto handler, InstrumentId subject) mutable {
        net::post(self->strand_, [self, subject = std::move(subject), handler = std::move(handler)]() mutable {
          self->start_market_read<DepthSnapshot>(
            std::move(subject), "ka10004", "/api/dostk/mrkcond", DepthHandler(std::move(handler)),
            &KiwoomClient::parse_depth
          );
        });
      },
      token, std::move(instrument)
    );
  }

  /**
   * @brief Requests recent executions, newest first, from `ka10003` 체결정보요청.
   * @tparam CompletionToken An Asio completion token.
   * @param instrument The instrument.
   * @param count The most trades to return.
   * @param token The completion token.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_trades(InstrumentId instrument, int count, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<std::vector<TradePrint>>)>(
      [self = shared_from_this()](auto handler, InstrumentId subject, int wanted) mutable {
        net::post(self->strand_, [self, subject = std::move(subject), wanted, handler = std::move(handler)]() mutable {
          self->start_trades(std::move(subject), wanted, TradesHandler(std::move(handler)));
        });
      },
      token, std::move(instrument), count
    );
  }

  /**
   * @brief Requests static reference data for one instrument, from `ka10100` 종목정보 조회.
   * @tparam CompletionToken An Asio completion token.
   * @param instrument The instrument.
   * @param token The completion token.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_instrument(InstrumentId instrument, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<Instrument>)>(
      [self = shared_from_this()](auto handler, InstrumentId subject) mutable {
        net::post(self->strand_, [self, subject = std::move(subject), handler = std::move(handler)]() mutable {
          self->start_instrument(std::move(subject), InstrumentHandler(std::move(handler)));
        });
      },
      token, std::move(instrument)
    );
  }

  /**
   * @brief Requests bars, following Kiwoom's continuation pages from `before_`'s Korean date (or today).
   *
   * `before_` applies by day only: minute bars later than it on the same date are returned. A short
   * series comes back only when Kiwoom has no more. `next_cursor_` is set when the series is full and
   * Kiwoom said there is more, and never for minute bars. If Kiwoom offers more but its continuation key is blank,
   * a page adds nothing, or 50 pages were read, the request fails (`PROTOCOL`, `incomplete_listing`)
   * instead of returning a partial series. Refused before sending: `count_` of zero or less, or a
   * symbol that is not Korean or malformed.
   *
   * @tparam CompletionToken An Asio completion token.
   * @param query The query.
   * @param token The completion token, called with `Result<BarSeries>`.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_bars(BarQuery query, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<BarSeries>)>(
      [self = shared_from_this()](auto handler, BarQuery wanted) mutable {
        net::post(self->strand_, [self, wanted = std::move(wanted), handler = std::move(handler)]() mutable {
          self->start_bars(std::move(wanted), BarsHandler(std::move(handler)));
        });
      },
      token, std::move(query)
    );
  }

  /**
   * @brief Returns the configuration (the session reads its holdings assertions from it).
   * @return The configuration.
   */
  const KiwoomConfig& config() const noexcept {
    return config_;
  }

  /**
   * @brief Returns the client's strand.
   * @return The strand.
   */
  net::strand<net::any_io_executor> get_executor() const noexcept {
    return strand_;
  }

  /**
   * @brief Requests the holdings `kt00018` lists for `KiwoomConfig::holdings_venue_` (refused before
   *   sending until it is `KRX` or `NXT`); whether that is every holding is what
   *   `KiwoomConfig::holdings_position_scope_` asserts, which this call does not check.
   *
   * The snapshot fails if one symbol appears on two rows or paging stops while Kiwoom offers more. Its
   * `sellable_basis_` follows `KiwoomConfig::holdings_sellable_scope_`.
   *
   * @tparam CompletionToken An Asio completion token.
   * @param account The account (empty).
   * @param token The completion token, called with `Result<HoldingsSnapshot>`.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_holdings(KiwoomAccount account, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<HoldingsSnapshot>)>(
      [self = shared_from_this()](auto handler, KiwoomAccount) mutable {
        net::post(self->strand_, [self, handler = std::move(handler)]() mutable {
          self->start_holdings(HoldingsHandler(std::move(handler)));
        });
      },
      token, account
    );
  }

  /**
   * @brief Requests what the account may spend, from `kt00001` 예수금상세현황요청.
   * @tparam CompletionToken An Asio completion token.
   * @param currency The currency; anything but KRW is refused before sending.
   * @param account The bound account.
   * @param token The completion token.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_buying_power(Currency currency, KiwoomAccount account, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<BuyingPower>)>(
      [self = shared_from_this()](auto handler, Currency wanted, KiwoomAccount) mutable {
        net::post(self->strand_, [self, wanted, handler = std::move(handler)]() mutable {
          self->start_buying_power(wanted, BuyingPowerHandler(std::move(handler)));
        });
      },
      token, currency, account
    );
  }

  /**
   * @brief Requests Kiwoom's own fuller deposit detail, which `async_buying_power` reads one field of.
   * @tparam CompletionToken An Asio completion token.
   * @param token The completion token.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_deposit(CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<KiwoomDeposit>)>(
      [self = shared_from_this()](auto handler) mutable {
        net::post(self->strand_, [self, handler = std::move(handler)]() mutable {
          self->start_deposit(DepositHandler(std::move(handler)));
        });
      },
      token
    );
  }

  /**
   * @brief Requests what may be ordered of one instrument, per margin tier (`kt00010`).
   * @tparam CompletionToken An Asio completion token.
   * @param instrument The instrument.
   * @param side The side.
   * @param price The unit price to evaluate at (`uv`), or empty to send none.
   * @param token The completion token, called with `Result<KiwoomOrderableAmount>`.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_orderable_amount(
    InstrumentId instrument, OrderSide side, std::optional<Decimal64> price, CompletionToken&& token
  ) {
    return net::async_initiate<CompletionToken, void(Result<KiwoomOrderableAmount>)>(
      [self = shared_from_this()](
        auto handler, InstrumentId subject, OrderSide direction, std::optional<Decimal64> limit
      ) mutable {
        net::post(
          self->strand_,
          [self, subject = std::move(subject), direction, limit = std::move(limit),
            handler = std::move(handler)]() mutable {
            self->start_orderable_amount(
              std::move(subject), direction, std::move(limit), OrderableHandler(std::move(handler))
            );
          }
        );
      },
      token, std::move(instrument), side, std::move(price)
    );
  }

  /**
   * @brief Requests the one account the bound credential drives, from `ka00001` 계좌번호조회.
   * @tparam CompletionToken An Asio completion token.
   * @param token The completion token.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_accounts(CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<std::vector<KiwoomAccountInfo>>)>(
      [self = shared_from_this()](auto handler) mutable {
        net::post(self->strand_, [self, handler = std::move(handler)]() mutable {
          self->start_accounts(AccountsHandler(std::move(handler)));
        });
      },
      token
    );
  }

  /**
   * @brief Places an order (`kt10000` buy, `kt10001` sell).
   *
   * The request is never resent. After an error for which `runner::outcome_of` returns
   * `INDETERMINATE` (`BrokerError::reached_broker_` set and a category of `TRANSPORT`, `CANCELLED`
   * or `PROTOCOL`, or `HTTP` with a status of 500 or more), the order may exist. That includes a
   * reply without an order number and an unrecognized failure code Kiwoom declares but does not
   * document (both `PROTOCOL`). Read `async_open_orders` or `async_order_history` before placing
   * again, since Kiwoom has no idempotency key.
   *
   * Some refusals are recognized as refusals, each from its own server only: the demo server's
   * `800033` (not enough to sell), `RC4057` (the market has not opened) and `RC4058` (the market has
   * closed), and the real server's `571445`
   * (no securities balance), are `INVALID_ARGUMENT` with `reached_broker_` set, which
   * `runner::outcome_of` reads as `REJECTED` (`kiwoom_recognized_refusal`). A demo code from the real
   * server, or the real code from the demo server, stays `PROTOCOL`, as does every other refusal this
   * client does not classify further (its documented error codes keep their categories).
   *
   * Refused before sending, among others: an instrument that is not Korean or whose `venue_` is not
   * `COMBINED` (route with `OrderRequest::venue_`); no venue on the order; a client order id; a
   * quantity that is not a positive whole number; a missing, non-positive or fractional price on a
   * priced type, or a price on an unpriced one; a trigger price missing or invalid on `STOP_LIMIT`,
   * or present on another type; a shape Kiwoom has no code for; and any order while
   * `KiwoomConfig::holdings_position_scope_` is not stated.
   *
   * @tparam CompletionToken An Asio completion token.
   * @param account The account (empty).
   * @param order The order.
   * @param token The completion token, called with `Result<KiwoomOrderAck>`.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_place_order(KiwoomAccount account, OrderRequest order, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<KiwoomOrderAck>)>(
      [self = shared_from_this()](auto handler, KiwoomAccount, OrderRequest placed) mutable {
        net::post(self->strand_, [self, placed = std::move(placed), handler = std::move(handler)]() mutable {
          self->start_place_order(std::move(placed), OrderAckHandler(std::move(handler)));
        });
      },
      token, account, std::move(order)
    );
  }

  /**
   * @brief Amends an order's quantity, price or trigger price (`kt10002`).
   *
   * After an error of unknown outcome (see `async_place_order`) the amendment may have been made.
   * Refused before sending, among others: an amendment without a venue, an order number or a
   * symbol; a fractional or negative quantity; a fractional price; an invalid trigger price; and any
   * amendment while `KiwoomConfig::holdings_position_scope_` is not stated.
   *
   * @tparam CompletionToken An Asio completion token.
   * @param account The account (empty).
   * @param amendment The amendment.
   * @param token The completion token, called with `Result<KiwoomOrderAck>`.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_replace_order(KiwoomAccount account, KiwoomAmendment amendment, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<KiwoomOrderAck>)>(
      [self = shared_from_this()](auto handler, KiwoomAccount, KiwoomAmendment change) mutable {
        net::post(self->strand_, [self, change = std::move(change), handler = std::move(handler)]() mutable {
          self->start_amend_order(std::move(change), false, OrderAckHandler(std::move(handler)));
        });
      },
      token, account, std::move(amendment)
    );
  }

  /**
   * @brief Cancels an order, all or part of it (`kt10003`).
   *
   * After an error of unknown outcome (see `async_place_order`) the order may still rest. Refused
   * before sending, among others: a cancellation without a venue, an order number or a symbol; a
   * fractional or negative quantity; or one carrying a price or trigger price.
   *
   * Two refusals are recognized as refusals, each from its own server only: the demo server's
   * `RC4033` (nothing left to amend or cancel) and the real server's `506550` (no quantity left to
   * cancel) are `INVALID_ARGUMENT` with `reached_broker_` set (`kiwoom_recognized_refusal`). Each says
   * the cancellation did nothing, not what became of the order: it may have filled. Either code from
   * the other server stays `PROTOCOL`.
   *
   * @tparam CompletionToken An Asio completion token.
   * @param account The account (empty).
   * @param amendment The order and quantity (zero for all remaining).
   * @param token The completion token, called with `Result<KiwoomOrderAck>`.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_cancel_order(KiwoomAccount account, KiwoomAmendment amendment, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<KiwoomOrderAck>)>(
      [self = shared_from_this()](auto handler, KiwoomAccount, KiwoomAmendment change) mutable {
        net::post(self->strand_, [self, change = std::move(change), handler = std::move(handler)]() mutable {
          self->start_amend_order(std::move(change), true, OrderAckHandler(std::move(handler)));
        });
      },
      token, account, std::move(amendment)
    );
  }

  /**
   * @brief Requests every order still open to amendment, paging `ka10075` 미체결요청.
   * @tparam CompletionToken An Asio completion token.
   * @param account The bound account.
   * @param token The completion token.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_open_orders(KiwoomAccount account, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<KiwoomOpenOrderPage>)>(
      [self = shared_from_this()](auto handler, KiwoomAccount) mutable {
        net::post(self->strand_, [self, handler = std::move(handler)]() mutable {
          self->start_open_orders(OpenOrderHandler(std::move(handler)));
        });
      },
      token, account
    );
  }

  /**
   * @brief Requests one day of order history, paging `kt00007` 계좌별주문체결내역상세요청.
   * @tparam CompletionToken An Asio completion token.
   * @param account The bound account.
   * @param query The query.
   * @param token The completion token.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_order_history(KiwoomAccount account, KiwoomHistoryQuery query, CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<OrderPage>)>(
      [self = shared_from_this()](auto handler, KiwoomAccount, KiwoomHistoryQuery wanted) mutable {
        net::post(self->strand_, [self, wanted = std::move(wanted), handler = std::move(handler)]() mutable {
          self->start_order_history(std::move(wanted), OrderPageHandler(std::move(handler)));
        });
      },
      token, account, std::move(query)
    );
  }

  /**
   * @brief Returns the rate limiter's statistics.
   *
   * Read them on the client's strand or while no request is in progress (between calls on the
   * blocking client).
   *
   * @return The statistics, or null if the client has no rate-limit budget.
   */
  const network::RateLimitStats* rate_limit_stats() const {
    const auto* limiter = http_->rate_limits();
    return limiter ? &limiter->stats() : nullptr;
  }

  /**
   * @brief Returns the access token the client holds, to reuse in another client or a later process
   *   (`adopt_token`).
   *
   * **The token is a bearer credential**: store it as carefully as the key and secret.
   *
   * Read it on the client's strand or before any request; on the blocking client, between calls.
   *
   * @return The token, empty until a request has obtained one.
   */
  KiwoomRest token() const {
    return token_;
  }

  /**
   * @brief Uses a token issued earlier for the same app key and environment instead of requesting
   *   one.
   *
   * When Kiwoom refuses the token a request carried (`return_code` `8005`, or `8010` for a token issued to
   * another address), that request fails with Kiwoom's code and is not sent again, and the client drops the
   * token: the next request asks for a new one, which `token()` then returns. The token does not identify its
   * key, so key stored tokens by environment and app key, and discard one Kiwoom refused. **The token is a
   * bearer credential**: store it as carefully as the key and secret.
   *
   * Call it on the client's strand or before any request; on the blocking client, between calls. A blocking client given a
   * `network::TokenStore` shares its token with other clients and programs without this call.
   *
   * @param token The token.
   * @return `false` (nothing adopted) if the token is empty or expires within five minutes.
   */
  bool adopt_token(KiwoomRest token) {
    if (!token.valid()) {
      return false;
    }
    token_ = std::move(token);
    return true;
  }

  /**
   * @brief Requests an access token unless the held one stays valid for five more minutes, as any request
   *   does first, and reports the token held afterwards.
   * @tparam CompletionToken An Asio completion token.
   * @param token The completion token, called with `Result<KiwoomRest>`: a bearer credential, never to be logged.
   * @return Whatever the completion token returns.
   */
  template <typename CompletionToken>
  auto async_ensure_token(CompletionToken&& token) {
    return net::async_initiate<CompletionToken, void(Result<KiwoomRest>)>(
      [self = shared_from_this()](auto&& handler) mutable {
        auto completion = TokenResultHandler(std::forward<decltype(handler)>(handler));
        net::post(self->strand_, [self, completion = std::move(completion)]() mutable {
          self->request_token(
            TokenHandler([self, completion = std::move(completion)](std::optional<BrokerError> error) mutable {
              self->deliver(
                std::move(completion), error ? Result<KiwoomRest>(std::move(*error)) : Result<KiwoomRest>(self->token_)
              );
            })
          );
        });
      },
      token
    );
  }

  /**
   * @brief Drops the held token: the next request asks for one.
   *
   * Call it on the client's strand or before any request; on the blocking client, between calls.
   */
  void forget_token() {
    token_ = KiwoomRest{};
  }

  /**
   * @brief Closes the client for good: pending requests, and later ones that would send, complete
   *   with `CANCELLED`. A request already being sent has `reached_broker_` set and an unknown outcome.
   *   A request refused before sending is still refused.
   */
  void close() {
    http_->close();
  }

private:
  friend struct KiwoomClientTestAccess;
  friend class KiwoomBlockingClient;

  net::strand<net::any_io_executor> strand_;
  KiwoomConfig config_;
  std::shared_ptr<network::AsyncHttpClient> http_;
  KiwoomRest token_;
  bool refreshing_{false};
  std::deque<TokenHandler> token_waiters_;
  /** @brief Whether a blocking client's token store prepares every token, under the store's lock. */
  bool store_managed_{false};

  /** @brief Most pages one paged inquiry may consume. */
  static constexpr int page_budget_ = 50;

  /** @brief Builds a Kiwoom request: the path, the `api-id` header that names the operation, and the token. */
  network::HttpRequest make_request(
    std::string_view api_id, std::string_view path, std::string body, network::RateLimitGroup group,
    std::string_view next_key = {}
  ) const {
    network::HttpRequest request;
    request.group_ = group;
    request.method_ = http::verb::post;
    request.target_ = std::string(path);
    request.body_ = std::move(body);
    request.headers_ = {
      {"authorization", "Bearer " + token_.access_token_},
      {"api-id", std::string(api_id)},
      {"content-type", "application/json;charset=UTF-8"},
    };
    if (!next_key.empty()) {
      request.headers_.emplace_back("cont-yn", "Y");
      request.headers_.emplace_back("next-key", std::string(next_key));
    }
    return request;
  }

  /**
   * @brief Returns the key of the next page, or nothing if there is none (`cont-yn` is not `Y`).
   *
   * An empty key means another page exists but cannot be asked for: the listing is incomplete.
   */
  static std::optional<std::string> continuation_key(const network::HttpResponse& response) {
    const auto flag = response.base().find("cont-yn");
    if (flag == response.base().end() || flag->value() != "Y") {
      return std::nullopt;
    }
    const auto key = response.base().find("next-key");
    if (key == response.base().end()) {
      return std::string();
    }
    return std::string(key->value());
  }

  /** @brief Runs the handler with a valid token held, requesting one if needed (an error with a token store). */
  void ensure_token(TokenHandler handler) {
    if (store_managed_) {
      if (token_.valid()) {
        std::move(handler)(std::nullopt);
      } else {
        std::move(handler)(network::token_unusable_error());
      }
      return;
    }
    request_token(std::move(handler));
  }

  /** @brief Requests a token unless the held one is valid; concurrent callers wait for one request. */
  void request_token(TokenHandler handler) {
    if (token_.valid()) {
      std::move(handler)(std::nullopt);
      return;
    }
    token_waiters_.push_back(std::move(handler));
    if (refreshing_) {
      return;
    }
    refreshing_ = true;

    network::HttpRequest request;
    request.group_ = network::RateLimitGroup::AUTH;
    request.method_ = http::verb::post;
    request.target_ = "/oauth2/token";
    request.body_ = config_.to_jsonbody();
    request.headers_.emplace_back("content-type", "application/json;charset=UTF-8");
    http_->async_request(std::move(request), [self = shared_from_this()](Result<network::HttpResponse> result) mutable {
      net::post(self->strand_, [self, result = std::move(result)]() mutable {
        self->finish_token(std::move(result));
      });
    });
  }

  /** @brief Parses a token response and releases every waiter, with the failure if there was one. */
  void finish_token(Result<network::HttpResponse> result) {
    refreshing_ = false;
    std::optional<BrokerError> failure;
    if (!result) {
      failure = std::move(result.error());
    } else if (result.value().result_int() < 200 || result.value().result_int() >= 300) {
      failure = kiwoom_http_error(result.value());
      failure->category_ = ErrorCategory::AUTHENTICATION;
    } else {
      BrokerError parse_error;
      auto document = broker_detail::parse_object(result.value(), parse_error);
      if (!document) {
        failure = std::move(parse_error);
      } else if (auto declared = kiwoom_declared_error(*document)) {
        // Kiwoom refuses a token request with HTTP 200 and a nonzero `return_code`.
        failure = std::move(declared);
      } else {
        try {
          token_.from_json(*document);
        } catch (const std::exception& exception) {
          BrokerError error;
          error.category_ = ErrorCategory::AUTHENTICATION;
          error.broker_code_ = "invalid_token_response";
          error.message_ = exception.what();
          failure = std::move(error);
        }
      }
    }

    if (failure) {
      // None of the waiters' own requests was sent.
      failure->reached_broker_ = false;
    }
    auto waiters = std::move(token_waiters_);
    token_waiters_.clear();
    for (auto& waiter : waiters) {
      if (failure) {
        std::move(waiter)(*failure);
      } else {
        std::move(waiter)(std::nullopt);
      }
    }
  }

  /**
   * @brief Returns a non-2xx reply's error by its HTTP status, with Kiwoom's `return_code`, if any, in `broker_code_`.
   *
   * No such reply has been observed. A `RATE_LIMIT` read from the code would turn an order's unknown outcome into a
   * refusal, so the category stays the status's.
   */
  static BrokerError kiwoom_http_error(const network::HttpResponse& response) {
    auto error = broker_detail::http_error(response);
    boost::system::error_code ec;
    const auto document = json::parse(response.body(), ec);
    if (ec || !document.is_object()) {
      return error;
    }
    if (const auto* code = document.as_object().if_contains("return_code")) {
      if (code->is_int64()) {
        error.broker_code_ = std::to_string(code->as_int64());
      } else if (code->is_uint64()) {
        error.broker_code_ = std::to_string(code->as_uint64());
      } else if (code->is_string()) {
        error.broker_code_ = std::string(code->as_string());
      }
    }
    return error;
  }

  /**
   * @brief Sends a request with the access token, and forgets that token if Kiwoom refuses it (`8005`, `8010`).
   *
   * The refused request is not sent again.
   */
  template <typename Handler>
  void send(network::HttpRequest request, Handler handler) {
    std::string authorization;
    for (const auto& [name, value] : request.headers_) {
      if (name == "authorization") {
        authorization = value;
      }
    }
    http_->async_request(
      std::move(request),
      [self = shared_from_this(), authorization = std::move(authorization),
        handler = std::move(handler)](Result<network::HttpResponse> result) mutable {
        if (result && refuses_token(result.value())) {
          // Queued before the handler runs, so the next operation, which starts with a post, finds the token gone.
          net::post(self->strand_, [self, authorization = std::move(authorization)] {
            self->forget_refused_token(authorization);
          });
        }
        std::move(handler)(std::move(result));
      }
    );
  }

  /** @brief Tests whether a reply, of any status, states `return_code` `8005` or `8010`, as a number or as text. */
  static bool refuses_token(const network::HttpResponse& response) {
    const auto& body = response.body();
    if (
      body.find("8005") == std::string::npos && body.find("8010") == std::string::npos &&
      body.find('\\') == std::string::npos
    ) {
      return false;
    }
    boost::system::error_code ec;
    const auto document = json::parse(body, ec);
    if (ec || !document.is_object()) {
      return false;
    }
    const auto* code = document.as_object().if_contains("return_code");
    if (!code) {
      return false;
    }
    const auto refused = [](std::uint64_t value) {
      return value == 8005 || value == 8010;
    };
    return (code->is_int64() && code->as_int64() >= 0 && refused(static_cast<std::uint64_t>(code->as_int64()))) ||
      (code->is_uint64() && refused(code->as_uint64())) ||
      (code->is_string() && (code->as_string() == "8005" || code->as_string() == "8010"));
  }

  /** @brief Forgets the held token if it is the one a refused request carried (its `authorization` value). */
  void forget_refused_token(const std::string& authorization) {
    if (!token_.access_token_.empty() && authorization == "Bearer " + token_.access_token_) {
      token_ = KiwoomRest{};
    }
  }

  /**
   * @brief Returns a reply's JSON object, or the error its transport, HTTP status, JSON or `return_code` states.
   *
   * Only an order reply passes `operation`; without it no refusal is recognized.
   */
  static Result<json::object> document(
    Result<network::HttpResponse> response, KiwoomOrderOperation operation = KiwoomOrderOperation::UNCLASSIFIED,
    bool demo = false
  ) {
    if (!response) {
      return Result<json::object>(std::move(response.error()));
    }
    if (response.value().result_int() < 200 || response.value().result_int() >= 300) {
      return Result<json::object>(kiwoom_http_error(response.value()));
    }
    BrokerError parse_error;
    auto parsed = broker_detail::parse_object(response.value(), parse_error);
    if (!parsed) {
      return Result<json::object>(std::move(parse_error));
    }
    if (auto refused = kiwoom_recognized_refusal(response.value().result_int(), *parsed, operation, demo)) {
      return Result<json::object>(std::move(*refused));
    }
    if (auto declared = kiwoom_declared_error(*parsed)) {
      return Result<json::object>(std::move(*declared));
    }
    return Result<json::object>(std::move(*parsed));
  }

  /** @brief Refuses an instrument this adapter's domestic endpoints cannot address. */
  static std::optional<BrokerError> validate_instrument(const InstrumentId& instrument) {
    if (
      instrument.country_ == Country::KR && broker_detail::valid_symbol(instrument.symbol_) &&
      (instrument.symbol_.size() == 6 || instrument.symbol_.size() == 7)
    ) {
      return std::nullopt;
    }
    return adapter::local_refusal(
      "invalid_instrument",
      "this adapter covers Kiwoom's domestic market, whose instruments are addressed by a six- or "
      "seven-character code"
    );
  }

  /** @brief Builds the `{"stk_cd": ...}` body of a market-data request, with the tape suffix. */
  std::string symbol_body(const InstrumentId& instrument) const {
    json::object body;
    body["stk_cd"] = config_.tape_symbol(instrument.symbol_);
    return json::serialize(body);
  }

  /** @brief Issues one market-data read and hands the response to `parse`. */
  template <typename T, typename Handler, typename Parse>
  void start_market_read(
    InstrumentId instrument, std::string api_id, std::string path, Handler completion, Parse parse
  ) {
    if (auto invalid = validate_instrument(instrument)) {
      deliver(std::move(completion), Result<T>(std::move(*invalid)));
      return;
    }
    ensure_token(TokenHandler(
      [self = shared_from_this(), instrument = std::move(instrument), api_id = std::move(api_id),
        path = std::move(path), completion = std::move(completion),
        parse](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->deliver(std::move(completion), Result<T>(std::move(*token_error)));
          return;
        }
        auto request =
          self->make_request(api_id, path, self->symbol_body(instrument), network::RateLimitGroup::MARKET_DATA);
        self->send(
          std::move(request),
          [self, instrument = std::move(instrument), completion = std::move(completion),
            parse](Result<network::HttpResponse> result) mutable {
            self->deliver(std::move(completion), parse(std::move(instrument), std::move(result)));
          }
        );
      }
    ));
  }

  /** @brief Normalizes `ka10007` into a quote with its top of book. */
  static Result<QuoteSnapshot> parse_quote(InstrumentId instrument, Result<network::HttpResponse> result) {
    auto body = document(std::move(result));
    if (!body) {
      return Result<QuoteSnapshot>(std::move(body.error()));
    }
    try {
      const auto& row = body.value();
      QuoteSnapshot quote;
      quote.instrument_ = std::move(instrument);
      quote.currency_ = Currency::krw();
      const auto last = detail::magnitude(row, "cur_prc");
      if (!last) {
        throw std::runtime_error("missing or unreadable field: cur_prc");
      }
      quote.last_price_ = *last;
      quote.volume_ = detail::magnitude(row, "trde_qty");
      quote.received_at_ = std::chrono::system_clock::now();
      const auto date = detail::compact_date(detail::text_field(row, "date"));
      if (date) {
        quote.exchange_time_ = detail::seoul_timestamp(*date, detail::text_field(row, "tm"));
      }
      TopOfBook top;
      top.ask_price_ = detail::magnitude(row, "sel_1bid");
      top.ask_quantity_ = detail::magnitude(row, "sel_1bid_req");
      top.bid_price_ = detail::magnitude(row, "buy_1bid");
      top.bid_quantity_ = detail::magnitude(row, "buy_1bid_req");
      if (top.ask_price_ || top.bid_price_) {
        quote.top_of_book_ = top;
      }
      return Result<QuoteSnapshot>(std::move(quote));
    } catch (const std::exception& exception) {
      return Result<QuoteSnapshot>(protocol_error("invalid_quote_response", exception));
    }
  }

  /** @brief Normalizes `ka10007`'s price limits; a blank or zero limit is absent. */
  static Result<PriceLimits> parse_price_limits(InstrumentId instrument, Result<network::HttpResponse> result) {
    static_cast<void>(instrument);
    auto body = document(std::move(result));
    if (!body) {
      return Result<PriceLimits>(std::move(body.error()));
    }
    try {
      const auto& row = body.value();
      PriceLimits limits;
      limits.currency_ = Currency::krw();
      limits.upper_ = positive(detail::magnitude(row, "upl_pric"));
      limits.lower_ = positive(detail::magnitude(row, "lst_pric"));
      const auto date = detail::compact_date(detail::text_field(row, "date"));
      if (date) {
        limits.exchange_time_ = detail::seoul_timestamp(*date, detail::text_field(row, "tm"));
      }
      return Result<PriceLimits>(std::move(limits));
    } catch (const std::exception& exception) {
      return Result<PriceLimits>(protocol_error("invalid_price_limit_response", exception));
    }
  }

  /**
   * @brief Normalizes `ka10004` into ten levels a side: `sel_fpr_bid`/`buy_fpr_bid`, then `sel_2th_pre_bid` and so on.
   */
  static Result<DepthSnapshot> parse_depth(InstrumentId instrument, Result<network::HttpResponse> result) {
    auto body = document(std::move(result));
    if (!body) {
      return Result<DepthSnapshot>(std::move(body.error()));
    }
    try {
      const auto& row = body.value();
      DepthSnapshot book;
      book.instrument_ = std::move(instrument);
      book.currency_ = Currency::krw();
      book.received_at_ = std::chrono::system_clock::now();
      book.exchange_time_ = detail::seoul_timestamp(today_in_seoul(), detail::text_field(row, "bid_req_base_tm"));
      append_level(book.asks_, row, "sel_fpr_bid", "sel_fpr_req");
      append_level(book.bids_, row, "buy_fpr_bid", "buy_fpr_req");
      for (int level = 2; level <= 10; ++level) {
        const std::string suffix = std::to_string(level) + "th_pre_";
        append_level(book.asks_, row, "sel_" + suffix + "bid", "sel_" + suffix + "req");
        append_level(book.bids_, row, "buy_" + suffix + "bid", "buy_" + suffix + "req");
      }
      order_depth(book);
      return Result<DepthSnapshot>(std::move(book));
    } catch (const std::exception& exception) {
      return Result<DepthSnapshot>(protocol_error("invalid_depth_response", exception));
    }
  }

  /** @brief Appends one book level, skipping the empty ones Kiwoom pads a thin book with. */
  static void append_level(
    std::vector<DepthLevel>& side, const json::object& row, const std::string& price_key,
    const std::string& quantity_key
  ) {
    const auto price = detail::magnitude(row, price_key);
    const auto quantity = detail::magnitude(row, quantity_key);
    if (!price || price->coefficient() == 0) {
      return;
    }
    DepthLevel level;
    level.price_ = *price;
    level.quantity_ = quantity ? *quantity : Decimal64();
    side.push_back(level);
  }

  /** @brief Returns a decimal only if it is above zero; Kiwoom sends zero for "no value". */
  static std::optional<Decimal64> positive(std::optional<Decimal64> value) {
    if (!value || value->coefficient() <= 0) {
      return std::nullopt;
    }
    return value;
  }

  /** @brief Returns an order's trigger from `key` (`stop_pric`, `cond_uv`), or nothing if it is zero or unreadable. */
  static std::optional<Decimal64> reported_trigger(const json::object& row, std::string_view key) {
    try {
      return positive(detail::magnitude(row, key));
    } catch (const std::exception&) {
      return std::nullopt;
    }
  }

  /** @brief Builds a `PROTOCOL` failure from a parser exception. */
  static BrokerError protocol_error(const char* code, const std::exception& exception) {
    BrokerError error;
    error.category_ = ErrorCategory::PROTOCOL;
    error.broker_code_ = code;
    error.message_ = exception.what();
    return error;
  }

  /** @brief Delivers `result` to `handler` on its executor, else the strand, exactly once. */
  template <typename Handler, typename T>
  void deliver(Handler handler, Result<T> result) {
    if (!result) {
      note_rate_limit(result.error());
    }
    auto executor = net::get_associated_executor(handler, strand_);
    net::dispatch(executor, [handler = std::move(handler), result = std::move(result)]() mutable {
      std::move(handler)(std::move(result));
    });
  }

  /** @brief Holds admission after a rate-limit refusal; the budget is unchanged, since Kiwoom states no allowance. */
  void note_rate_limit(const BrokerError& error) {
    adapter::apply_rate_limit_refusal(http_->rate_limits(), error);
  }

  /** @brief Issues the recent-execution read of at most `count` prints. */
  void start_trades(InstrumentId instrument, int count, TradesHandler completion) {
    using Prints = std::vector<TradePrint>;
    if (count <= 0) {
      auto error =
        adapter::local_refusal("invalid_count", "a recent-execution request must ask for at least one print");
      deliver(std::move(completion), Result<Prints>(std::move(error)));
      return;
    }
    if (auto invalid = validate_instrument(instrument)) {
      deliver(std::move(completion), Result<Prints>(std::move(*invalid)));
      return;
    }
    ensure_token(TokenHandler(
      [self = shared_from_this(), instrument = std::move(instrument), count,
        completion = std::move(completion)](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->deliver(std::move(completion), Result<Prints>(std::move(*token_error)));
          return;
        }
        auto request = self->make_request(
          "ka10003", "/api/dostk/stkinfo", self->symbol_body(instrument), network::RateLimitGroup::MARKET_DATA
        );
        self->send(
          std::move(request),
          [self, count, completion = std::move(completion)](Result<network::HttpResponse> result) mutable {
            self->deliver(std::move(completion), parse_trades(std::move(result), count));
          }
        );
      }
    ));
  }

  /**
   * @brief Normalizes `ka10003`'s recent executions, newest first; a print states no date, so today's in Seoul is used.
   */
  static Result<std::vector<TradePrint>> parse_trades(Result<network::HttpResponse> result, int count) {
    using Prints = std::vector<TradePrint>;
    auto body = document(std::move(result));
    if (!body) {
      return Result<Prints>(std::move(body.error()));
    }
    try {
      const auto rows = body.value().if_contains("cntr_infr");
      if (!rows || !rows->is_array()) {
        throw std::runtime_error("missing array field: cntr_infr");
      }
      const auto today = today_in_seoul();
      Prints prints;
      for (const auto& value : rows->as_array()) {
        if (!value.is_object()) {
          throw std::runtime_error("cntr_infr row is not an object");
        }
        if (static_cast<int>(prints.size()) >= count) {
          break;
        }
        const auto& row = value.as_object();
        const auto price = detail::magnitude(row, "cur_prc");
        const auto quantity = detail::magnitude(row, "cntr_trde_qty");
        if (!price || !quantity) {
          continue;
        }
        TradePrint print;
        print.price_ = *price;
        print.quantity_ = *quantity;
        print.currency_ = Currency::krw();
        print.exchange_time_ = detail::seoul_timestamp(today, detail::text_field(row, "tm"));
        prints.push_back(print);
      }
      return Result<Prints>(std::move(prints));
    } catch (const std::exception& exception) {
      return Result<Prints>(protocol_error("invalid_trades_response", exception));
    }
  }

  /** @brief Issues the reference-data read, which takes the bare symbol. */
  void start_instrument(InstrumentId instrument, InstrumentHandler completion) {
    if (auto invalid = validate_instrument(instrument)) {
      deliver(std::move(completion), Result<Instrument>(std::move(*invalid)));
      return;
    }
    ensure_token(TokenHandler(
      [self = shared_from_this(), instrument = std::move(instrument),
        completion = std::move(completion)](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->deliver(std::move(completion), Result<Instrument>(std::move(*token_error)));
          return;
        }
        json::object body;
        body["stk_cd"] = instrument.symbol_;
        auto request = self->make_request(
          "ka10100", "/api/dostk/stkinfo", json::serialize(body), network::RateLimitGroup::REFERENCE
        );
        self->send(
          std::move(request),
          [self, instrument = std::move(instrument),
            completion = std::move(completion)](Result<network::HttpResponse> result) mutable {
            self->deliver(std::move(completion), parse_instrument(std::move(instrument), std::move(result)));
          }
        );
      }
    ));
  }

  /** @brief Normalizes `ka10100` into reference data. */
  static Result<Instrument> parse_instrument(InstrumentId instrument, Result<network::HttpResponse> result) {
    auto body = document(std::move(result));
    if (!body) {
      return Result<Instrument>(std::move(body.error()));
    }
    try {
      const auto& row = body.value();
      Instrument subject;
      subject.id_ = std::move(instrument);
      subject.name_ = detail::text_field(row, "name");
      subject.currency_ = Currency::krw();
      subject.segment_ = kiwoom_market_segment(detail::text_field(row, "marketCode"));
      subject.type_ = SecurityType::STOCK;
      subject.status_ = kiwoom_status(detail::text_field(row, "auditInfo"));
      subject.shares_outstanding_ = positive(detail::magnitude(row, "listCount"));
      subject.listed_on_ = detail::stated_compact_date(row, "regDay");
      subject.price_rule_ = krx::price_rule_for(subject.type_);
      return Result<Instrument>(std::move(subject));
    } catch (const std::exception& exception) {
      return Result<Instrument>(protocol_error("invalid_instrument_response", exception));
    }
  }

  /** @brief Maps Kiwoom's `marketCode`: `0` is KOSPI, `10` is KOSDAQ, and any other code is kept as it is. */
  static MarketSegment kiwoom_market_segment(std::string_view code) {
    if (code == "0") {
      return market_segment("KOSPI");
    }
    if (code == "10") {
      return market_segment("KOSDAQ");
    }
    return market_segment(code);
  }

  /** @brief Maps `ka10100`'s `auditInfo` (감리구분): `ACTIVE` for each listed phrase, else `UNKNOWN`. */
  static InstrumentStatus kiwoom_status(std::string_view audit) {
    for (
      const std::string_view listed :
      {"정상", "관리종목", "거래정지", "단기과열", "투자주의", "투자경고", "투자주의환기종목"}
    ) {
      if (audit == listed) {
        return InstrumentStatus::ACTIVE;
      }
    }
    return InstrumentStatus::UNKNOWN;
  }

  /** @brief What a paged listing does after one page. */
  enum class PageStep {
    /** @brief Kiwoom offered no further page: the listing is complete. */
    FINISH,
    /** @brief Kiwoom offered another page and this walk may fetch it. */
    CONTINUE,
    /** @brief Kiwoom offered another page and this walk stopped: the listing is incomplete. */
    INCOMPLETE,
  };

  /** @brief One bar request spanning however many Kiwoom pages it needs. */
  struct BarOperation {
    BarQuery query_;
    std::vector<Bar> descending_;
    /** @brief The upper bound of the next page, as a KST calendar date. */
    Date date_{};
    std::string next_key_;
    /** @brief Whether Kiwoom said another page exists, with or without its key. */
    bool more_{false};
    int pages_{0};
    BarsHandler completion_;

    BarOperation(BarQuery query, BarsHandler completion)
    : query_(std::move(query)), completion_(std::move(completion)) {}
  };

  /** @brief Validates a bar request and starts walking Kiwoom's pages. */
  void start_bars(BarQuery query, BarsHandler completion) {
    if (auto invalid = validate_bar_query(query)) {
      deliver(std::move(completion), Result<BarSeries>(std::move(*invalid)));
      return;
    }
    auto operation = std::make_shared<BarOperation>(std::move(query), std::move(completion));
    const auto bound = operation->query_.before_ ? *operation->query_.before_ : std::chrono::system_clock::now();
    operation->date_ = seoul_date_of(bound);
    request_bars(operation);
  }

  /** @brief Refuses a bar request Kiwoom cannot answer, before any I/O. */
  static std::optional<BrokerError> validate_bar_query(const BarQuery& query) {
    if (auto invalid = validate_instrument(query.instrument_)) {
      return invalid;
    }
    if (query.count_ <= 0) {
      return adapter::local_refusal("invalid_count", "a bar request must ask for at least one bar");
    }
    return unsupported_bar_interval(query.interval_);
  }

  /** @brief Issues one page of a bar request. */
  void request_bars(std::shared_ptr<BarOperation> operation) {
    ensure_token(TokenHandler([self = shared_from_this(), operation](std::optional<BrokerError> token_error) mutable {
      if (token_error) {
        self->deliver(std::move(operation->completion_), Result<BarSeries>(std::move(*token_error)));
        return;
      }
      json::object body;
      body["stk_cd"] = self->config_.tape_symbol(operation->query_.instrument_.symbol_);
      if (operation->query_.interval_.unit() == BarUnit::MINUTE) {
        body["tic_scope"] = std::to_string(operation->query_.interval_.count());
      }
      body["upd_stkpc_tp"] = operation->query_.adjusted_ ? "1" : "0";
      body["base_dt"] = detail::compact_text(operation->date_);
      auto request = self->make_request(
        chart_of(operation->query_.interval_.unit()).api_id_, "/api/dostk/chart", json::serialize(body),
        network::RateLimitGroup::MARKET_DATA, operation->next_key_
      );
      self->send(std::move(request), [self, operation](Result<network::HttpResponse> result) mutable {
        net::post(self->strand_, [self, operation, result = std::move(result)]() mutable {
          self->handle_bars_page(operation, std::move(result));
        });
      });
    }));
  }

  /** @brief Accumulates one page of bars and either continues or finishes. */
  void handle_bars_page(const std::shared_ptr<BarOperation>& operation, Result<network::HttpResponse> result) {
    if (!result) {
      deliver(std::move(operation->completion_), Result<BarSeries>(std::move(result.error())));
      return;
    }
    const auto next_key = continuation_key(result.value());
    auto body = document(std::move(result));
    if (!body) {
      deliver(std::move(operation->completion_), Result<BarSeries>(std::move(body.error())));
      return;
    }
    const std::size_t before = operation->descending_.size();
    try {
      const auto rows = body.value().if_contains(chart_of(operation->query_.interval_.unit()).rows_field_);
      if (!rows || !rows->is_array()) {
        throw std::runtime_error(
          std::string("missing array field: ") + chart_of(operation->query_.interval_.unit()).rows_field_
        );
      }
      for (const auto& value : rows->as_array()) {
        if (!value.is_object()) {
          throw std::runtime_error("chart row is not an object");
        }
        operation->descending_.push_back(parse_bar(value.as_object(), operation->query_.interval_));
      }
    } catch (const std::exception& exception) {
      deliver(std::move(operation->completion_), Result<BarSeries>(protocol_error("invalid_bars_response", exception)));
      return;
    }

    switch (advance_bars(*operation, std::move(next_key), before)) {
      case PageStep::FINISH:
        finish_bars(operation);
        return;
      case PageStep::INCOMPLETE:
        deliver(std::move(operation->completion_), Result<BarSeries>(incomplete_listing("bars", operation->pages_)));
        return;
      case PageStep::CONTINUE:
        request_bars(operation);
        return;
    }
  }

  /**
   * @brief Records the page's continuation, then returns what the walk does next.
   *
   * Recorded first, since `compose_bars` reads `more_` for the cursor also when the walk ends here.
   */
  static PageStep advance_bars(BarOperation& operation, std::optional<std::string> next_key, std::size_t before) {
    operation.more_ = next_key.has_value();
    operation.next_key_ = next_key ? std::move(*next_key) : std::string();
    ++operation.pages_;
    const bool grew = operation.descending_.size() > before;
    const bool satisfied = static_cast<int>(operation.descending_.size()) >= operation.query_.count_;
    if (satisfied || !operation.more_) {
      return PageStep::FINISH;
    }
    if (operation.next_key_.empty() || !grew || operation.pages_ >= page_budget_) {
      return PageStep::INCOMPLETE;
    }
    return PageStep::CONTINUE;
  }

  /** @brief Normalizes one chart row: a minute row is stamped by `cntr_tm`, the minute's start, any other by `dt`. */
  static Bar parse_bar(const json::object& row, BarInterval interval) {
    Bar bar;
    if (interval.unit() == BarUnit::MINUTE) {
      const auto stamp = detail::text_field(row, "cntr_tm");
      if (stamp.size() != 14) {
        throw std::runtime_error("invalid minute bar timestamp");
      }
      const auto date = detail::compact_date(std::string_view(stamp).substr(0, 8));
      const auto timestamp = date ? detail::seoul_timestamp(*date, std::string_view(stamp).substr(8)) : std::nullopt;
      if (!timestamp) {
        throw std::runtime_error("invalid minute bar timestamp");
      }
      bar.timestamp_ = *timestamp;
    } else {
      const auto date = detail::compact_date(detail::text_field(row, "dt"));
      const auto timestamp = date ? detail::seoul_timestamp(*date, "000000") : std::nullopt;
      if (!timestamp) {
        throw std::runtime_error("invalid bar date");
      }
      bar.timestamp_ = *timestamp;
    }
    const auto high = detail::magnitude(row, "high_pric");
    const auto low = detail::magnitude(row, "low_pric");
    const auto close = detail::magnitude(row, "cur_prc");
    if (!high || !low || !close) {
      throw std::runtime_error("bar row is missing a price");
    }
    bar.high_ = *high;
    bar.low_ = *low;
    bar.close_ = *close;
    bar.volume_ = detail::required_magnitude(row, "trde_qty");
    bar.open_ = detail::magnitude(row, "open_pric");
    bar.traded_value_ = detail::magnitude(row, "trde_prica");
    return bar;
  }

  /** @brief Returns the series, oldest bar first and trimmed to the requested count. */
  static BarSeries compose_bars(BarOperation& operation) {
    BarSeries series;
    series.instrument_ = operation.query_.instrument_;
    series.interval_ = operation.query_.interval_;
    series.currency_ = Currency::krw();
    series.received_at_ = std::chrono::system_clock::now();
    series.adjusted_ = operation.query_.adjusted_;
    // `ka10080` stamps a minute by its start: a session's first rows are 08:00:00 and 09:00:00.
    series.stamp_ = BarStamp::OPEN;

    auto& rows = operation.descending_;
    if (static_cast<int>(rows.size()) > operation.query_.count_) {
      rows.resize(static_cast<std::size_t>(operation.query_.count_));
    }
    series.bars_.assign(rows.rbegin(), rows.rend());
    // None for minutes: `base_dt` is a date and cannot resume inside a day.
    const bool resumable = operation.query_.interval_.unit() != BarUnit::MINUTE;
    if (!series.bars_.empty() && operation.more_ && resumable) {
      series.next_cursor_ = format_iso8601_utc(series.bars_.front().timestamp_);
    }
    return series;
  }

  /** @brief Composes the series and delivers it. */
  void finish_bars(const std::shared_ptr<BarOperation>& operation) {
    deliver(std::move(operation->completion_), Result<BarSeries>(compose_bars(*operation)));
  }

  /** @brief Returns the KST calendar date an instant falls on. */
  static Date seoul_date_of(std::chrono::system_clock::time_point instant) {
    const auto parts = utc_parts(instant + std::chrono::hours(9));
    Date date;
    date.year_ = parts.tm_year + 1900;
    date.month_ = parts.tm_mon + 1;
    date.day_ = parts.tm_mday;
    return date;
  }

  /** @brief Counts an account listing's page, keeps its continuation key and returns what the walk does next. */
  static PageStep advance_page(std::string& next_key_slot, int& pages, bool grew, std::optional<std::string> next_key) {
    ++pages;
    if (!next_key) {
      return PageStep::FINISH;
    }
    if (next_key->empty() || !grew || pages >= page_budget_) {
      return PageStep::INCOMPLETE;
    }
    next_key_slot = std::move(*next_key);
    return PageStep::CONTINUE;
  }

  /** @brief Returns the failure of a listing that stopped while Kiwoom still offered another page. */
  static BrokerError incomplete_listing(std::string_view what, int pages) {
    return adapter::incomplete_listing(
      std::string("Kiwoom still offered another page of ") + std::string(what) + " after " + std::to_string(pages) +
      " page(s); the listing is incomplete and is refused rather than returned in part"
    );
  }

  /** @brief One holdings request spanning however many `kt00018` pages it needs. */
  struct HoldingsOperation {
    HoldingsSnapshot snapshot_;
    std::string next_key_;
    int pages_{0};
    bool totals_seen_{false};
    HoldingsHandler completion_;

    explicit HoldingsOperation(HoldingsHandler completion) : completion_(std::move(completion)) {}
  };

  /** @brief Validates the configured holdings venue and starts paging. */
  void start_holdings(HoldingsHandler completion) {
    if (auto invalid = validate_holdings_venue()) {
      deliver(std::move(completion), Result<HoldingsSnapshot>(std::move(*invalid)));
      return;
    }
    auto operation = std::make_shared<HoldingsOperation>(std::move(completion));
    request_holdings(operation);
  }

  /** @brief Returns what `kt00018`'s `trde_able_qty` covers under the configured scope; resting sells are deducted. */
  static SellableBasis holdings_sellable_basis(KiwoomSellableScope scope) {
    return SellableBasis{
      scope == KiwoomSellableScope::WHOLE_HOLDING ?
        SellableBasis::Coverage::WHOLE_HOLDING :
        SellableBasis::Coverage::UNESTABLISHED,
      SellableBasis::RestingTreatment::DEDUCT,
      false,
    };
  }

  /** @brief Refuses an order that can open or enlarge a position while the holdings scope is not asserted. */
  static std::optional<BrokerError> holdings_scope_refusal(KiwoomPositionScope scope) {
    if (!kiwoom_position_scope_asserted(scope)) {
      return unestablished_holdings_scope();
    }
    return std::nullopt;
  }

  /** @brief Refuses a holdings venue other than `KRX` or `NXT`, the only ones `kt00018` takes. */
  std::optional<BrokerError> validate_holdings_venue() const {
    if (config_.holdings_venue_ == Venue::KRX || config_.holdings_venue_ == Venue::NXT) {
      return std::nullopt;
    }
    return adapter::local_refusal(
      "holdings_venue_required",
      "Kiwoom's balance inquiry names one venue and publishes no combined value, and whether that "
      "selects which positions are listed or only how they are valued is not stated; set "
      "KiwoomConfig::holdings_venue_ to Venue::KRX or Venue::NXT deliberately, having read its "
      "documentation"
    );
  }

  /** @brief Issues one page of the holdings inquiry. */
  void request_holdings(std::shared_ptr<HoldingsOperation> operation) {
    ensure_token(TokenHandler([self = shared_from_this(), operation](std::optional<BrokerError> token_error) mutable {
      if (token_error) {
        self->deliver(std::move(operation->completion_), Result<HoldingsSnapshot>(std::move(*token_error)));
        return;
      }
      auto request = self->make_request(
        "kt00018", "/api/dostk/acnt", self->holdings_body(), network::RateLimitGroup::ACCOUNT, operation->next_key_
      );
      self->send(std::move(request), [self, operation](Result<network::HttpResponse> result) mutable {
        net::post(self->strand_, [self, operation, result = std::move(result)]() mutable {
          self->handle_holdings_page(operation, std::move(result));
        });
      });
    }));
  }

  /** @brief Builds `kt00018`'s body: one summed listing, from the configured venue. */
  std::string holdings_body() const {
    json::object body;
    // `1` asks for one row per instrument, yet the specification's own example answers with two `A005930` rows.
    body["qry_tp"] = "1";
    body["dmst_stex_tp"] = exchange_code(config_.holdings_venue_);
    return json::serialize(body);
  }

  /** @brief Accumulates one page of holdings and either continues or completes. */
  void handle_holdings_page(const std::shared_ptr<HoldingsOperation>& operation, Result<network::HttpResponse> result) {
    if (!result) {
      deliver(std::move(operation->completion_), Result<HoldingsSnapshot>(std::move(result.error())));
      return;
    }
    const auto next_key = continuation_key(result.value());
    auto body = document(std::move(result));
    if (!body) {
      deliver(std::move(operation->completion_), Result<HoldingsSnapshot>(std::move(body.error())));
      return;
    }
    const std::size_t before = operation->snapshot_.positions_.size();
    try {
      append_holdings_page(operation->snapshot_, operation->totals_seen_, body.value());
    } catch (const std::exception& exception) {
      deliver(
        std::move(operation->completion_),
        Result<HoldingsSnapshot>(protocol_error("invalid_holdings_response", exception))
      );
      return;
    }
    const bool grew = operation->snapshot_.positions_.size() > before;
    switch (advance_page(operation->next_key_, operation->pages_, grew, std::move(next_key))) {
      case PageStep::FINISH:
        operation->snapshot_.received_at_ = std::chrono::system_clock::now();
        operation->snapshot_.sellable_basis_ = holdings_sellable_basis(config_.holdings_sellable_scope_);
        deliver(std::move(operation->completion_), Result<HoldingsSnapshot>(std::move(operation->snapshot_)));
        return;
      case PageStep::INCOMPLETE:
        deliver(
          std::move(operation->completion_), Result<HoldingsSnapshot>(incomplete_listing("holdings", operation->pages_))
        );
        return;
      case PageStep::CONTINUE:
        request_holdings(operation);
        return;
    }
  }

  /**
   * @brief Appends one `kt00018` page's rows and, once, its account totals, which every page repeats.
   *
   * Throws if a symbol appears on two rows: the listing was requested summed (`qry_tp` `1`).
   */
  static void append_holdings_page(HoldingsSnapshot& snapshot, bool& totals_seen, const json::object& page) {
    if (!totals_seen) {
      HoldingsTotals totals;
      totals.currency_ = Currency::krw();
      totals.purchase_value_ = detail::magnitude_or_zero(page, "tot_pur_amt");
      totals.market_value_ = detail::magnitude_or_zero(page, "tot_evlt_amt");
      totals.unrealized_profit_loss_ = detail::signed_or_zero(page, "tot_evlt_pl");
      snapshot.totals_.push_back(totals);
      totals_seen = true;
    }
    const auto rows = page.if_contains("acnt_evlt_remn_indv_tot");
    if (!rows) {
      return;
    }
    if (!rows->is_array()) {
      throw std::runtime_error("acnt_evlt_remn_indv_tot is not an array");
    }
    for (const auto& value : rows->as_array()) {
      if (!value.is_object()) {
        throw std::runtime_error("holdings row is not an object");
      }
      auto position = parse_holding(value.as_object());
      if (duplicate_symbol(snapshot, position.instrument_.symbol_)) {
        throw std::runtime_error(
          "holdings listing reports " + position.instrument_.symbol_ +
          " on more than one row although it was requested summed (qry_tp=1)"
        );
      }
      snapshot.positions_.push_back(std::move(position));
    }
  }

  /** @brief Returns whether `symbol` already has a row in `snapshot`. */
  static bool duplicate_symbol(const HoldingsSnapshot& snapshot, const std::string& symbol) {
    for (const auto& position : snapshot.positions_) {
      if (position.instrument_.symbol_ == symbol) {
        return true;
      }
    }
    return false;
  }

  /** @brief Normalizes one `kt00018` position row. */
  static HoldingPosition parse_holding(const json::object& row) {
    HoldingPosition position;
    position.instrument_.country_ = Country::KR;
    // Not the venue `dmst_stex_tp` named: the identity must match the same instrument's orders and quotes.
    position.instrument_.venue_ = Venue::COMBINED;
    position.instrument_.symbol_ = detail::bare_symbol(detail::text_field(row, "stk_cd"));
    position.name_ = detail::text_field(row, "stk_nm");
    position.quantity_ = detail::required_magnitude(row, "rmnd_qty");
    position.sellable_quantity_ = detail::magnitude(row, "trde_able_qty");
    position.average_purchase_price_ = detail::magnitude_or_zero(row, "pur_pric");
    position.last_price_ = detail::magnitude_or_zero(row, "cur_prc");
    position.purchase_value_ = Money{detail::magnitude_or_zero(row, "pur_amt"), Currency::krw()};
    position.market_value_ = Money{detail::magnitude_or_zero(row, "evlt_amt"), Currency::krw()};
    position.unrealized_profit_loss_ = Money{detail::signed_or_zero(row, "evltv_prft"), Currency::krw()};
    // `prft_rt` is a percentage with a sign; the normalized field is a fraction.
    if (const auto percent = detail::signed_value(row, "prft_rt")) {
      position.unrealized_return_ = broker_detail::percent_to_ratio(detail::text_field(row, "prft_rt"));
    }
    return position;
  }

  /** @brief Issues the deposit inquiry and reduces it to the buying power. */
  void start_buying_power(Currency currency, BuyingPowerHandler completion) {
    if (!(currency == Currency::krw())) {
      auto error = adapter::local_refusal("unsupported_currency", "Kiwoom's domestic deposit inquiry answers in won");
      deliver(std::move(completion), Result<BuyingPower>(std::move(error)));
      return;
    }
    start_deposit(DepositHandler(
      [self = shared_from_this(), completion = std::move(completion)](Result<KiwoomDeposit> result) mutable {
        if (!result) {
          self->deliver(std::move(completion), Result<BuyingPower>(std::move(result.error())));
          return;
        }
        BuyingPower power;
        power.cash_ = Money{result.value().spendable_, result.value().currency_};
        power.received_at_ = result.value().received_at_;
        self->deliver(std::move(completion), Result<BuyingPower>(std::move(power)));
      }
    ));
  }

  /** @brief Issues `kt00001` 예수금상세현황요청. */
  void start_deposit(DepositHandler completion) {
    ensure_token(TokenHandler(
      [self = shared_from_this(), completion = std::move(completion)](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->deliver(std::move(completion), Result<KiwoomDeposit>(std::move(*token_error)));
          return;
        }
        json::object body;
        // `3` (추정조회) includes today's unsettled activity; `2` (일반조회) does not.
        body["qry_tp"] = "3";
        auto request =
          self->make_request("kt00001", "/api/dostk/acnt", json::serialize(body), network::RateLimitGroup::ACCOUNT);
        self->send(
          std::move(request), [self, completion = std::move(completion)](Result<network::HttpResponse> result) mutable {
            self->deliver(std::move(completion), parse_deposit(std::move(result)));
          }
        );
      }
    ));
  }

  /** @brief Normalizes `kt00001` into Kiwoom's own deposit detail. */
  static Result<KiwoomDeposit> parse_deposit(Result<network::HttpResponse> result) {
    auto body = document(std::move(result));
    if (!body) {
      return Result<KiwoomDeposit>(std::move(body.error()));
    }
    try {
      const auto& row = body.value();
      KiwoomDeposit deposit;
      deposit.currency_ = Currency::krw();
      deposit.received_at_ = std::chrono::system_clock::now();
      const auto spendable = detail::signed_value(row, "100stk_ord_alow_amt");
      if (!spendable) {
        throw std::runtime_error("missing or unreadable field: 100stk_ord_alow_amt");
      }
      deposit.spendable_ = *spendable;
      deposit.orderable_ = detail::signed_or_zero(row, "ord_alow_amt");
      deposit.deposit_ = detail::signed_or_zero(row, "entr");
      deposit.settled_deposit_ = detail::signed_or_zero(row, "d2_entra");
      deposit.substitute_amount_ = detail::signed_or_zero(row, "repl_amt");
      deposit.withdrawable_ = detail::signed_or_zero(row, "pymn_alow_amt");
      return Result<KiwoomDeposit>(std::move(deposit));
    } catch (const std::exception& exception) {
      return Result<KiwoomDeposit>(protocol_error("invalid_deposit_response", exception));
    }
  }

  /** @brief Issues `kt00010` 주문인출가능금액요청 for one instrument. */
  void start_orderable_amount(
    InstrumentId instrument, OrderSide side, std::optional<Decimal64> price, OrderableHandler completion
  ) {
    if (auto invalid = validate_instrument(instrument)) {
      deliver(std::move(completion), Result<KiwoomOrderableAmount>(std::move(*invalid)));
      return;
    }
    ensure_token(TokenHandler(
      [self = shared_from_this(), instrument = std::move(instrument), side, price = std::move(price),
        completion = std::move(completion)](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->deliver(std::move(completion), Result<KiwoomOrderableAmount>(std::move(*token_error)));
          return;
        }
        json::object body;
        body["stk_cd"] = instrument.symbol_;
        body["trde_tp"] = side == OrderSide::SELL ? "1" : "2";
        body["uv"] = price ? price->str() : "";
        auto request =
          self->make_request("kt00010", "/api/dostk/acnt", json::serialize(body), network::RateLimitGroup::ACCOUNT);
        self->send(
          std::move(request), [self, completion = std::move(completion)](Result<network::HttpResponse> result) mutable {
            self->deliver(std::move(completion), parse_orderable_amount(std::move(result)));
          }
        );
      }
    ));
  }

  /** @brief Normalizes `kt00010` into the per-margin-tier amounts and quantities. */
  static Result<KiwoomOrderableAmount> parse_orderable_amount(Result<network::HttpResponse> result) {
    auto body = document(std::move(result));
    if (!body) {
      return Result<KiwoomOrderableAmount>(std::move(body.error()));
    }
    try {
      const auto& row = body.value();
      KiwoomOrderableAmount orderable;
      orderable.currency_ = Currency::krw();
      orderable.received_at_ = std::chrono::system_clock::now();
      // A deposit figure can be negative (미수), so the amounts stay signed.
      orderable.orderable_cash_ = detail::signed_or_zero(row, "ord_alowa");
      orderable.withdrawable_ = detail::signed_or_zero(row, "wthd_alowa");
      orderable.settled_deposit_ = detail::signed_or_zero(row, "d2entra");
      orderable.margin_reduction_applies_ = detail::text_field(row, "profa_rdex_aplc_tp") == "1";
      for (const int percent : {20, 30, 40, 50, 60, 100}) {
        KiwoomMarginTier tier;
        tier.margin_percent_ = percent;
        const std::string prefix = "profa_" + std::to_string(percent) + "ord_alow";
        tier.amount_ = detail::signed_value(row, prefix + "_amt");
        tier.quantity_ = detail::magnitude(row, prefix + "q");
        orderable.tiers_.push_back(tier);
      }
      KiwoomMarginTier reduced;
      reduced.margin_percent_ = 60;
      reduced.reduced_ = true;
      reduced.amount_ = detail::signed_value(row, "profa_rdex_60ord_alow_amt");
      reduced.quantity_ = detail::magnitude(row, "profa_rdex_60ord_alowq");
      orderable.tiers_.push_back(reduced);
      return Result<KiwoomOrderableAmount>(std::move(orderable));
    } catch (const std::exception& exception) {
      return Result<KiwoomOrderableAmount>(protocol_error("invalid_orderable_amount_response", exception));
    }
  }

  /** @brief Issues `ka00001` 계좌번호조회, which answers with the one account the credential drives. */
  void start_accounts(AccountsHandler completion) {
    using Accounts = std::vector<KiwoomAccountInfo>;
    ensure_token(TokenHandler(
      [self = shared_from_this(), completion = std::move(completion)](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->deliver(std::move(completion), Result<Accounts>(std::move(*token_error)));
          return;
        }
        auto request = self->make_request("ka00001", "/api/dostk/acnt", "{}", network::RateLimitGroup::ACCOUNT);
        self->send(
          std::move(request), [self, completion = std::move(completion)](Result<network::HttpResponse> result) mutable {
            self->deliver(std::move(completion), parse_accounts(std::move(result)));
          }
        );
      }
    ));
  }

  /** @brief Normalizes `ka00001` into a listing of one account. */
  static Result<std::vector<KiwoomAccountInfo>> parse_accounts(Result<network::HttpResponse> result) {
    using Accounts = std::vector<KiwoomAccountInfo>;
    auto body = document(std::move(result));
    if (!body) {
      return Result<Accounts>(std::move(body.error()));
    }
    try {
      const auto number = detail::text_field(body.value(), "acctNo");
      if (number.empty()) {
        throw std::runtime_error("missing string field: acctNo");
      }
      Accounts accounts;
      accounts.push_back(KiwoomAccountInfo{number});
      return Result<Accounts>(std::move(accounts));
    } catch (const std::exception& exception) {
      return Result<Accounts>(protocol_error("invalid_accounts_response", exception));
    }
  }

  /**
   * @brief Refuses a quantity that is not a whole number of shares above zero.
   *
   * `allow_zero` also takes `0`, Kiwoom's all-remaining quantity on an amendment.
   */
  static std::optional<BrokerError> validate_quantity(const Decimal64& quantity, bool allow_zero = false) {
    const bool positive = quantity.coefficient() > 0;
    if ((positive || (allow_zero && quantity.coefficient() == 0)) && quantity.scale() == 0) {
      return std::nullopt;
    }
    return adapter::local_refusal(
      "invalid_quantity",
      allow_zero ?
        "a Kiwoom amendment quantity must be a whole number of shares, or zero for all remaining" :
        "a Kiwoom order quantity must be a positive whole number of shares"
    );
  }

  /** @brief Returns an error when a price does not match its price basis. */
  static std::optional<BrokerError> validate_price(OrderType type, const std::optional<Decimal64>& price) {
    if (carries_caller_price(type)) {
      if (!price) {
        return adapter::local_refusal("invalid_price", "a Kiwoom order of this price basis requires a price");
      }
      if (price->coefficient() <= 0) {
        return adapter::local_refusal("invalid_price", "a Kiwoom order price must be positive");
      }
      if (price->scale() != 0) {
        return adapter::local_refusal("invalid_price", "a Kiwoom domestic order price must be a whole number of won");
      }
      return std::nullopt;
    }
    if (price) {
      return adapter::local_refusal(
        "invalid_price",
        "Kiwoom takes no price for this basis; a market, best-limit, primary-limit, mid-price or "
        "closing-price order is priced by the book"
      );
    }
    return std::nullopt;
  }

  /** @brief Refuses an order that names no venue: Kiwoom documents no default for `dmst_stex_tp`. */
  static std::optional<BrokerError> validate_venue(Venue venue) {
    if (venue == Venue::KRX || venue == Venue::NXT || venue == Venue::COMBINED) {
      return std::nullopt;
    }
    return adapter::local_refusal(
      "venue_required",
      "Kiwoom requires dmst_stex_tp on every order and documents no default; set "
      "OrderRequest::venue_ to KRX, NXT or COMBINED (Kiwoom's SOR), or, for a strategy runner, "
      "bind it with a default route (live::bind / bind_journaled, SessionExecutor)"
    );
  }

  /** @brief The identity venue this adapter reports every Korean instrument at. */
  static constexpr Venue instrument_venue() {
    return Venue::COMBINED;
  }

  /** @brief Returns an error when an order cannot be represented as a Kiwoom instruction. */
  static std::optional<BrokerError> validate_order(
    KiwoomPositionScope scope, const OrderRequest& order, std::string& division
  ) {
    if (auto error = unsupported_client_order_id(order)) {
      return error;
    }
    if (auto error = broker_detail::unsupported_order_amount(order)) {
      return error;
    }
    if (auto error = validate_instrument(order.instrument_)) {
      return error;
    }
    // Any other identity would not match the order's own holding, and its resting quantity would read as zero.
    if (order.instrument_.venue_ != instrument_venue()) {
      return adapter::local_refusal(
        "invalid_instrument",
        "this adapter identifies a Korean instrument by its combined venue; set "
        "OrderRequest::venue_ to route the order to a particular exchange instead of naming one on "
        "the instrument"
      );
    }
    if (auto error = validate_quantity(order.quantity_)) {
      return error;
    }
    if (auto error = validate_price(order.type_, order.price_)) {
      return error;
    }
    if (auto error = invalid_trigger(order.type_, order.trigger_price_)) {
      return error;
    }
    if (auto error = validate_venue(order.venue_)) {
      return error;
    }
    if (auto error = order_division(order.type_, order.time_in_force_, order.session_, division)) {
      return error;
    }
    // Last, so a malformed order is reported as malformed.
    return holdings_scope_refusal(scope);
  }

  /** @brief Returns an error when an amendment cannot be represented as a Kiwoom instruction. */
  static std::optional<BrokerError> validate_amendment(
    KiwoomPositionScope scope, const KiwoomAmendment& amendment, bool cancel
  ) {
    if (auto error = validate_quantity(amendment.quantity_, true)) {
      return error;
    }
    if (auto error = validate_venue(amendment.venue_)) {
      return error;
    }
    if (amendment.order_.order_number_.empty()) {
      return adapter::local_refusal("invalid_order_reference", "a Kiwoom amendment requires the original order number");
    }
    if (amendment.order_.symbol_.empty()) {
      return adapter::local_refusal(
        "invalid_order_reference",
        "a Kiwoom amendment requires the order's symbol beside its number; both are part of the "
        "reference this adapter issues"
      );
    }
    if (cancel && amendment.price_) {
      return adapter::local_refusal("invalid_price", "Kiwoom's cancellation carries a quantity and no price");
    }
    if (cancel && amendment.condition_price_) {
      return adapter::local_refusal(
        "invalid_condition_price",
        "Kiwoom's cancellation carries a quantity and no trigger price, so it cannot change an "
        "order's stop condition on the way out; cancel the order and place a new one instead"
      );
    }
    if (!cancel && amendment.price_ && amendment.price_->scale() != 0) {
      return adapter::local_refusal("invalid_price", "a Kiwoom domestic order price must be a whole number of won");
    }
    // Only its value: `kt10002` carries no basis, so `to_amendment` decides whether the order takes a trigger.
    if (!cancel && amendment.condition_price_ && !valid_trigger_value(*amendment.condition_price_)) {
      return adapter::local_refusal(
        "invalid_trigger_price", "a Kiwoom trigger price must be a positive whole number of won"
      );
    }
    if (!cancel) {
      // A cancellation is exempt: it only reduces what is resting.
      return holdings_scope_refusal(scope);
    }
    return std::nullopt;
  }

  /** @brief Builds `kt10000`'s or `kt10001`'s request; the side selects the endpoint, not a field. */
  static network::HttpRequest place_order_request(
    const KiwoomClient& client, const OrderRequest& order, std::string_view division
  ) {
    json::object body;
    body["dmst_stex_tp"] = exchange_code(order.venue_);
    body["stk_cd"] = order.instrument_.symbol_;
    body["ord_qty"] = order.quantity_.str();
    body["ord_uv"] = order.price_ ? order.price_->str() : "";
    body["trde_tp"] = std::string(division);
    body["cond_uv"] = order.trigger_price_ ? order.trigger_price_->str() : "";
    return client.make_request(
      order.side_ == OrderSide::BUY ? "kt10000" : "kt10001", "/api/dostk/ordr", json::serialize(body),
      network::RateLimitGroup::TRADING
    );
  }

  /** @brief Builds `kt10002`'s or `kt10003`'s request. */
  static network::HttpRequest amend_order_request(
    const KiwoomClient& client, const KiwoomAmendment& amendment, bool cancel
  ) {
    json::object body;
    body["dmst_stex_tp"] = exchange_code(amendment.venue_);
    body["orig_ord_no"] = amendment.order_.order_number_;
    body["stk_cd"] = amendment.order_.symbol_;
    if (cancel) {
      body["cncl_qty"] = amendment.quantity_.str();
    } else {
      body["mdfy_qty"] = amendment.quantity_.str();
      body["mdfy_uv"] = amendment.price_ ? amendment.price_->str() : "";
      body["mdfy_cond_uv"] = amendment.condition_price_ ? amendment.condition_price_->str() : "";
    }
    return client.make_request(
      cancel ? "kt10003" : "kt10002", "/api/dostk/ordr", json::serialize(body), network::RateLimitGroup::TRADING
    );
  }

  /** @brief Validates and submits a placement. */
  void start_place_order(OrderRequest order, OrderAckHandler completion) {
    std::string division;
    if (auto invalid = validate_order(config_.holdings_position_scope_, order, division)) {
      deliver(std::move(completion), Result<KiwoomOrderAck>(std::move(*invalid)));
      return;
    }
    ensure_token(TokenHandler(
      [self = shared_from_this(), order = std::move(order), division = std::move(division),
        completion = std::move(completion)](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->deliver(std::move(completion), Result<KiwoomOrderAck>(std::move(*token_error)));
          return;
        }
        auto request = place_order_request(*self, order, division);
        const std::string symbol = order.instrument_.symbol_;
        self->send(
          std::move(request),
          [self, symbol, demo = self->config_.is_demo_,
            completion = std::move(completion)](Result<network::HttpResponse> result) mutable {
            self->deliver(
              std::move(completion), parse_order_ack(symbol, std::move(result), KiwoomOrderOperation::PLACE, demo)
            );
          }
        );
      }
    ));
  }

  /** @brief Validates and submits a modification or a cancellation. */
  void start_amend_order(KiwoomAmendment amendment, bool cancel, OrderAckHandler completion) {
    if (auto invalid = validate_amendment(config_.holdings_position_scope_, amendment, cancel)) {
      deliver(std::move(completion), Result<KiwoomOrderAck>(std::move(*invalid)));
      return;
    }
    ensure_token(TokenHandler(
      [self = shared_from_this(), amendment = std::move(amendment), cancel,
        completion = std::move(completion)](std::optional<BrokerError> token_error) mutable {
        if (token_error) {
          self->deliver(std::move(completion), Result<KiwoomOrderAck>(std::move(*token_error)));
          return;
        }
        auto request = amend_order_request(*self, amendment, cancel);
        const std::string symbol = amendment.order_.symbol_;
        const auto operation = cancel ? KiwoomOrderOperation::CANCEL : KiwoomOrderOperation::AMEND;
        self->send(
          std::move(request),
          [self, symbol, operation, demo = self->config_.is_demo_,
            completion = std::move(completion)](Result<network::HttpResponse> result) mutable {
            self->deliver(std::move(completion), parse_order_ack(symbol, std::move(result), operation, demo));
          }
        );
      }
    ));
  }

  /**
   * @brief Normalizes an order response into an acknowledgement; the symbol is the request's, as Kiwoom returns none.
   *
   * `operation` and `demo` describe the request; without them no refusal is recognized.
   */
  static Result<KiwoomOrderAck> parse_order_ack(
    const std::string& symbol, Result<network::HttpResponse> result,
    KiwoomOrderOperation operation = KiwoomOrderOperation::UNCLASSIFIED, bool demo = false
  ) {
    auto body = document(std::move(result), operation, demo);
    if (!body) {
      return Result<KiwoomOrderAck>(std::move(body.error()));
    }
    try {
      const auto& row = body.value();
      const auto number = detail::text_field(row, "ord_no");
      if (number.empty()) {
        throw std::runtime_error("missing string field: ord_no");
      }
      KiwoomOrderAck ack;
      ack.ack_.order_id_ = number;
      ack.ack_.accepted_at_ = std::chrono::system_clock::now();
      ack.order_ = KiwoomOrderRef{number, symbol};
      ack.base_order_number_ = detail::text_field(row, "base_orig_ord_no");
      if (auto quantity = detail::magnitude(row, "mdfy_qty")) {
        ack.amended_quantity_ = *quantity;
      } else if (auto canceled = detail::magnitude(row, "cncl_qty")) {
        ack.amended_quantity_ = *canceled;
      }
      return Result<KiwoomOrderAck>(std::move(ack));
    } catch (const std::exception& exception) {
      return Result<KiwoomOrderAck>(protocol_error("invalid_order_response", exception));
    }
  }

  /** @brief One amendable-order listing spanning however many `ka10075` pages it needs. */
  struct OpenOrderOperation {
    KiwoomOpenOrderPage page_;
    std::string next_key_;
    int pages_{0};
    OpenOrderHandler completion_;

    explicit OpenOrderOperation(OpenOrderHandler completion) : completion_(std::move(completion)) {}
  };

  /** @brief Starts the amendable-order listing. */
  void start_open_orders(OpenOrderHandler completion) {
    auto operation = std::make_shared<OpenOrderOperation>(std::move(completion));
    request_open_orders(operation);
  }

  /** @brief Issues one page of `ka10075` 미체결요청. */
  void request_open_orders(std::shared_ptr<OpenOrderOperation> operation) {
    ensure_token(TokenHandler([self = shared_from_this(), operation](std::optional<BrokerError> token_error) mutable {
      if (token_error) {
        self->deliver(std::move(operation->completion_), Result<KiwoomOpenOrderPage>(std::move(*token_error)));
        return;
      }
      json::object body;
      body["all_stk_tp"] = "0";
      body["trde_tp"] = "0";
      body["stk_cd"] = "";
      // `0` is every venue (통합).
      body["stex_tp"] = "0";
      auto request = self->make_request(
        "ka10075", "/api/dostk/acnt", json::serialize(body), network::RateLimitGroup::ACCOUNT, operation->next_key_
      );
      self->send(std::move(request), [self, operation](Result<network::HttpResponse> result) mutable {
        net::post(self->strand_, [self, operation, result = std::move(result)]() mutable {
          self->handle_open_orders_page(operation, std::move(result));
        });
      });
    }));
  }

  /** @brief Accumulates one page of amendable orders and either continues or completes. */
  void handle_open_orders_page(
    const std::shared_ptr<OpenOrderOperation>& operation, Result<network::HttpResponse> result
  ) {
    if (!result) {
      deliver(std::move(operation->completion_), Result<KiwoomOpenOrderPage>(std::move(result.error())));
      return;
    }
    const auto next_key = continuation_key(result.value());
    auto body = document(std::move(result));
    if (!body) {
      deliver(std::move(operation->completion_), Result<KiwoomOpenOrderPage>(std::move(body.error())));
      return;
    }
    const std::size_t before = operation->page_.orders_.size();
    try {
      const auto rows = body.value().if_contains("oso");
      if (rows != nullptr) {
        if (!rows->is_array()) {
          throw std::runtime_error("oso is not an array");
        }
        for (const auto& value : rows->as_array()) {
          if (!value.is_object()) {
            throw std::runtime_error("oso row is not an object");
          }
          operation->page_.orders_.push_back(parse_open_order(value.as_object()));
        }
      }
    } catch (const std::exception& exception) {
      deliver(
        std::move(operation->completion_),
        Result<KiwoomOpenOrderPage>(protocol_error("invalid_open_orders_response", exception))
      );
      return;
    }
    const bool grew = operation->page_.orders_.size() > before;
    switch (advance_page(operation->next_key_, operation->pages_, grew, std::move(next_key))) {
      case PageStep::FINISH:
        operation->page_.received_at_ = std::chrono::system_clock::now();
        deliver(std::move(operation->completion_), Result<KiwoomOpenOrderPage>(std::move(operation->page_)));
        return;
      case PageStep::INCOMPLETE:
        deliver(
          std::move(operation->completion_),
          Result<KiwoomOpenOrderPage>(incomplete_listing("working orders", operation->pages_))
        );
        return;
      case PageStep::CONTINUE:
        request_open_orders(operation);
        return;
    }
  }

  /** @brief Returns the side a row states; throws, failing the listing, if it names neither 매수 nor 매도. */
  static OrderSide read_side(const std::string& label) {
    if (const auto side = normalized_order_side(label)) {
      return *side;
    }
    throw std::runtime_error(
      "order row states a side this adapter cannot read: '" + label + "'; it names neither 매수 nor 매도"
    );
  }

  /** @brief Normalizes one `ka10075` unfilled row. */
  static KiwoomOpenOrder parse_open_order(const json::object& row) {
    KiwoomOpenOrder open_order;
    const auto number = detail::text_field(row, "ord_no");
    const auto symbol = detail::bare_symbol(detail::text_field(row, "stk_cd"));
    open_order.order_ref_ = KiwoomOrderRef{number, symbol};
    open_order.original_order_number_ = detail::text_field(row, "orig_ord_no");
    open_order.amendable_quantity_ = detail::magnitude(row, "oso_qty");
    open_order.shape_name_ = detail::text_field(row, "trde_tp");

    OrderSnapshot& order = open_order.order_;
    order.order_id_ = number;
    order.instrument_.country_ = Country::KR;
    order.instrument_.venue_ = instrument_venue();
    order.instrument_.symbol_ = symbol;
    order.name_ = detail::text_field(row, "stk_nm");
    order.currency_ = Currency::krw();
    order.side_ = read_side(detail::text_field(row, "io_tp_nm"));
    apply_shape(open_order.shape_name_, order);
    order.status_ = normalized_order_status(detail::text_field(row, "ord_stt"));
    order.venue_ = listed_venue(detail::text_field(row, "stex_tp"), detail::text_field(row, "sor_yn"));
    order.quantity_ = detail::required_magnitude(row, "ord_qty");
    order.price_ = positive(detail::magnitude(row, "ord_pric"));
    order.trigger_price_ = reported_trigger(row, "stop_pric");
    // `tm` has no date, and the demo server has listed the previous day's order after midnight.
    order.ordered_at_ = detail::seoul_timestamp(today_in_seoul(), detail::text_field(row, "tm"));
    order.ordered_date_assumed_ = true;
    order.execution_.filled_quantity_ = detail::required_magnitude(row, "cntr_qty");
    resolve_open_status(open_order.amendable_quantity_, order);
    return open_order;
  }

  /**
   * @brief Reopens an order reported `FILLED` or `CANCELED` while its `oso_qty` is above zero.
   *
   * It becomes `PARTIAL_FILLED` if any of it filled, else `PENDING`. Kiwoom documents only 접수 for `ka10075`'s
   * `ord_stt`, and no such row has been observed.
   */
  static void resolve_open_status(const std::optional<Decimal64>& amendable, OrderSnapshot& order) {
    const bool reported_over = order.status_ == OrderStatus::FILLED || order.status_ == OrderStatus::CANCELED;
    if (!reported_over) {
      return;
    }
    if (!amendable || amendable->coefficient() <= 0) {
      return;
    }
    order.status_ =
      order.execution_.filled_quantity_.coefficient() > 0 ? OrderStatus::PARTIAL_FILLED : OrderStatus::PENDING;
  }

  /**
   * @brief Sets the order's type, condition and session from Kiwoom's Korean label; an unknown label changes nothing.
   *
   * `shape_code_` stays empty: Kiwoom lists a name, not a code.
   */
  static void apply_shape(std::string_view label, OrderSnapshot& order) {
    const auto* row = shape_by_name(label);
    if (row == nullptr) {
      return;
    }
    order.type_ = row->type_;
    order.time_in_force_ = row->time_in_force_;
    order.session_ = row->session_;
  }

  /** @brief What `close_cancelled_originals` needs of a `kt00007` row beyond its normalized snapshot. */
  struct HistoryLink {
    /** @brief The order a completed cancellation row names in `ori_ord`; empty for any other row. */
    std::string cancels_;
    /** @brief Whether the row is an ordinary order (`mdfy_cncl` empty or 일반), not a cancel or a modification. */
    bool plain_{false};
    /** @brief `ord_remnq`, or nothing if absent or unreadable. */
    std::optional<Decimal64> remaining_;
  };

  /** @brief One order-history listing spanning however many `kt00007` pages it needs. */
  struct HistoryOperation {
    KiwoomHistoryQuery query_;
    OrderPage page_;
    /** @brief One per row of `page_.orders_`, for `close_cancelled_originals`. */
    std::vector<HistoryLink> links_;
    std::string next_key_;
    int pages_{0};
    OrderPageHandler completion_;

    HistoryOperation(KiwoomHistoryQuery query, OrderPageHandler completion)
    : query_(std::move(query)), completion_(std::move(completion)) {}
  };

  /** @brief Starts the order-history listing for one calendar date. */
  void start_order_history(KiwoomHistoryQuery query, OrderPageHandler completion) {
    if (!is_valid_date(query.date_)) {
      auto error =
        adapter::local_refusal("invalid_date", "a Kiwoom order-history inquiry requires a valid Gregorian date");
      deliver(std::move(completion), Result<OrderPage>(std::move(error)));
      return;
    }
    auto operation = std::make_shared<HistoryOperation>(std::move(query), std::move(completion));
    request_order_history(operation);
  }

  /** @brief Issues one page of `kt00007` 계좌별주문체결내역상세요청. */
  void request_order_history(std::shared_ptr<HistoryOperation> operation) {
    ensure_token(TokenHandler([self = shared_from_this(), operation](std::optional<BrokerError> token_error) mutable {
      if (token_error) {
        self->deliver(std::move(operation->completion_), Result<OrderPage>(std::move(*token_error)));
        return;
      }
      json::object body;
      body["ord_dt"] = detail::compact_text(operation->query_.date_);
      body["qry_tp"] = "1";
      body["stk_bond_tp"] = "1";
      body["sell_tp"] = "0";
      body["stk_cd"] = operation->query_.symbol_;
      body["fr_ord_no"] = "";
      // `%` is every venue (전체).
      body["dmst_stex_tp"] = "%";
      auto request = self->make_request(
        "kt00007", "/api/dostk/acnt", json::serialize(body), network::RateLimitGroup::ACCOUNT, operation->next_key_
      );
      self->send(std::move(request), [self, operation](Result<network::HttpResponse> result) mutable {
        net::post(self->strand_, [self, operation, result = std::move(result)]() mutable {
          self->handle_order_history_page(operation, std::move(result));
        });
      });
    }));
  }

  /** @brief Accumulates one page of order history and either continues or completes. */
  void handle_order_history_page(
    const std::shared_ptr<HistoryOperation>& operation, Result<network::HttpResponse> result
  ) {
    if (!result) {
      deliver(std::move(operation->completion_), Result<OrderPage>(std::move(result.error())));
      return;
    }
    const auto next_key = continuation_key(result.value());
    auto body = document(std::move(result));
    if (!body) {
      deliver(std::move(operation->completion_), Result<OrderPage>(std::move(body.error())));
      return;
    }
    const std::size_t before = operation->page_.orders_.size();
    try {
      const auto rows = body.value().if_contains("acnt_ord_cntr_prps_dtl");
      if (rows != nullptr) {
        if (!rows->is_array()) {
          throw std::runtime_error("acnt_ord_cntr_prps_dtl is not an array");
        }
        for (const auto& value : rows->as_array()) {
          if (!value.is_object()) {
            throw std::runtime_error("order history row is not an object");
          }
          operation->page_.orders_.push_back(
            parse_history_row(value.as_object(), operation->query_.date_, config_.is_demo_)
          );
          operation->links_.push_back(history_link(value.as_object(), config_.is_demo_));
        }
      }
    } catch (const std::exception& exception) {
      deliver(
        std::move(operation->completion_),
        Result<OrderPage>(protocol_error("invalid_order_history_response", exception))
      );
      return;
    }
    const bool grew = operation->page_.orders_.size() > before;
    switch (advance_page(operation->next_key_, operation->pages_, grew, std::move(next_key))) {
      case PageStep::FINISH:
        operation->page_.received_at_ = std::chrono::system_clock::now();
        operation->page_.next_cursor_.reset();
        // After the last page: a cancellation and its original may be on different pages.
        close_cancelled_originals(operation->page_.orders_, operation->links_);
        deliver(std::move(operation->completion_), Result<OrderPage>(std::move(operation->page_)));
        return;
      case PageStep::INCOMPLETE:
        deliver(
          std::move(operation->completion_), Result<OrderPage>(incomplete_listing("order history", operation->pages_))
        );
        return;
      case PageStep::CONTINUE:
        request_order_history(operation);
        return;
    }
  }

  /**
   * @brief Reads a `kt00007` row's link to the order it cancels.
   *
   * A cancellation is `mdfy_cncl` 취소확인; the demo server writes 취소 with `acpt_tp` 주문완료 instead (observed,
   * undocumented).
   */
  static HistoryLink history_link(const json::object& row, bool demo) {
    HistoryLink link;
    const auto amendment = detail::text_field(row, "mdfy_cncl");
    link.plain_ = amendment.empty() || amendment == "일반";
    link.remaining_ = detail::magnitude(row, "ord_remnq");
    const bool cancellation =
      amendment == "취소확인" || (demo && amendment == "취소" && detail::text_field(row, "acpt_tp") == "주문완료");
    if (cancellation) {
      const auto original = detail::text_field(row, "ori_ord");
      if (original.find_first_not_of('0') != std::string::npos) {
        link.cancels_ = original;
      }
    }
    return link;
  }

  /**
   * @brief Marks an order `CANCELED` when a cancellation row names it, which its own `kt00007` row does not say.
   *
   * Only a single plain row of the same symbol and side, less filled than ordered and with `ord_remnq` zero: a refused
   * or pending cancel leaves a remainder.
   */
  static void close_cancelled_originals(std::vector<OrderSnapshot>& orders, const std::vector<HistoryLink>& links) {
    for (std::size_t cancel = 0; cancel < orders.size() && cancel < links.size(); ++cancel) {
      if (links[cancel].cancels_.empty()) {
        continue;
      }
      std::optional<std::size_t> found;
      bool ambiguous = false;
      for (std::size_t at = 0; at < orders.size() && at < links.size(); ++at) {
        if (orders[at].order_id_ != links[cancel].cancels_) {
          continue;
        }
        ambiguous = ambiguous || found.has_value();
        found = at;
      }
      if (!found || ambiguous) {
        continue;
      }
      auto& original = orders[*found];
      const auto& link = links[*found];
      if (
        !link.plain_ || !link.remaining_ || link.remaining_->coefficient() != 0 ||
        original.instrument_.symbol_ != orders[cancel].instrument_.symbol_ || original.side_ != orders[cancel].side_ ||
        !decimal_less(original.execution_.filled_quantity_, original.quantity_)
      ) {
        continue;
      }
      original.status_ = OrderStatus::CANCELED;
    }
  }

  /** @brief Normalizes one `kt00007` row. */
  static OrderSnapshot parse_history_row(const json::object& row, const Date& date, bool demo = false) {
    OrderSnapshot order;
    order.order_id_ = detail::text_field(row, "ord_no");
    order.instrument_.country_ = Country::KR;
    order.instrument_.venue_ = instrument_venue();
    order.instrument_.symbol_ = detail::bare_symbol(detail::text_field(row, "stk_cd"));
    order.name_ = detail::text_field(row, "stk_nm");
    order.currency_ = Currency::krw();
    order.side_ = read_side(detail::text_field(row, "io_tp_nm"));
    // The demo server writes 보통가 for an ordinary limit order (observed, undocumented).
    const auto label = detail::text_field(row, "trde_tp");
    apply_shape(demo && label == "보통가" ? std::string_view("보통") : std::string_view(label), order);
    order.status_ = history_status(row);
    order.venue_ = normalized_venue(detail::text_field(row, "dmst_stex_tp"));
    order.quantity_ = detail::required_magnitude(row, "ord_qty");
    order.price_ = positive(detail::magnitude(row, "ord_uv"));
    order.trigger_price_ = reported_trigger(row, "cond_uv");
    order.ordered_at_ = detail::seoul_timestamp(date, detail::text_field(row, "ord_tm"));
    order.execution_.filled_quantity_ = detail::required_magnitude(row, "cntr_qty");
    if (const auto average = positive(detail::magnitude(row, "cntr_uv"))) {
      order.execution_.average_filled_price_ = average;
    }
    return order;
  }

  /** @brief Reads a `kt00007` row's state: a confirmed cancel or modification (`mdfy_cncl`), fills, or `acpt_tp`. */
  static OrderStatus history_status(const json::object& row) {
    const auto amendment = detail::text_field(row, "mdfy_cncl");
    if (amendment == "취소확인") {
      return OrderStatus::CANCELED;
    }
    if (amendment == "정정확인") {
      return OrderStatus::REPLACED;
    }
    const auto filled = detail::required_magnitude(row, "cntr_qty");
    const auto remaining = detail::magnitude(row, "ord_remnq");
    if (filled.coefficient() > 0) {
      if (remaining && remaining->coefficient() == 0) {
        return OrderStatus::FILLED;
      }
      return OrderStatus::PARTIAL_FILLED;
    }
    return normalized_order_status(detail::text_field(row, "acpt_tp"));
  }
};

/**
 * @brief A blocking Kiwoom client: each call runs a `KiwoomClient` request on a private event loop
 *   and returns its result. Not thread-safe. Order references work with either client.
 *
 * A call whose loop stops before the request completes returns a `TRANSPORT` error
 * (`event_loop_stopped`).
 *
 * With a token store, clients on one key and environment share one token, in this process or others
 * (`network::TokenStore`); a Kiwoom token is bound to the address that requested it, so share it on one
 * machine only. Every token is then requested under the store's lock before a call, and none during it: a
 * call whose token stops being usable while it runs returns `token_unusable` (`AUTHENTICATION`, not sent),
 * and the next call prepares one. A request authorized just before another program replaced the token can
 * still be refused; it is not sent again. A program stopped after Kiwoom issued a token and before it was
 * stored leaves the old one stored until Kiwoom refuses it.
 */
class KiwoomBlockingClient {
public:
  /**
   * @brief Constructs a client.
   * @param context The TLS context; borrowed, and must outlive the client.
   * @param config The credentials and environment.
   * @param options HTTP options.
   * @param store Where to share the access token (`network::TokenStore`), or null to keep it to this client.
   */
  KiwoomBlockingClient(
    ssl::context& context, KiwoomConfig config, network::HttpClientOptions options = {},
    std::shared_ptr<network::TokenStore> store = nullptr
  )
  : store_(std::move(store)),
    identity_(store_ ? config.token_identity() : std::string()),
    client_(std::make_shared<KiwoomClient>(ioc_.get_executor(), context, std::move(config), options)) {
    client_->store_managed_ = store_ != nullptr;
  }

  /**
   * @brief Returns the current normalized quote or a structured error.
   * @param instrument The instrument.
   * @return The result, or an error.
   */
  Result<QuoteSnapshot> quote(InstrumentId instrument) {
    return run<QuoteSnapshot>(
      [&](auto&& sink) {
        client_->async_quote(std::move(instrument), std::move(sink));
      },
      "quote"
    );
  }

  /**
   * @brief Returns today's upper and lower price bound.
   * @param instrument The instrument.
   * @return The result, or an error.
   */
  Result<PriceLimits> price_limits(InstrumentId instrument) {
    return run<PriceLimits>(
      [&](auto&& sink) {
        client_->async_price_limits(std::move(instrument), std::move(sink));
      },
      "price limits"
    );
  }

  /**
   * @brief Returns the resting orders on both sides of the book.
   * @param instrument The instrument.
   * @return The result, or an error.
   */
  Result<DepthSnapshot> depth(InstrumentId instrument) {
    return run<DepthSnapshot>(
      [&](auto&& sink) {
        client_->async_depth(std::move(instrument), std::move(sink));
      },
      "depth"
    );
  }

  /**
   * @brief Returns recent executions, newest first.
   * @param instrument The instrument.
   * @param count The most trades to return.
   * @return The result, or an error.
   */
  Result<std::vector<TradePrint>> trades(InstrumentId instrument, int count) {
    return run<std::vector<TradePrint>>(
      [&](auto&& sink) {
        client_->async_trades(std::move(instrument), count, std::move(sink));
      },
      "trades"
    );
  }

  /**
   * @brief Returns static reference data for one instrument.
   * @param subject The instrument.
   * @return The result, or an error.
   */
  Result<Instrument> instrument(InstrumentId subject) {
    return run<Instrument>(
      [&](auto&& sink) {
        client_->async_instrument(std::move(subject), std::move(sink));
      },
      "instrument"
    );
  }

  /**
   * @brief Returns bars; see `KiwoomClient::async_bars`.
   * @param query The query.
   * @return The result, or an error.
   */
  Result<BarSeries> bars(BarQuery query) {
    return run<BarSeries>(
      [&](auto&& sink) {
        client_->async_bars(std::move(query), std::move(sink));
      },
      "bars"
    );
  }

  /**
   * @brief Returns the configuration; see `KiwoomClient::config`.
   * @return The configuration.
   */
  const KiwoomConfig& config() const noexcept {
    return client_->config();
  }

  /**
   * @brief Returns the holdings for `KiwoomConfig::holdings_venue_`; see `KiwoomClient::async_holdings`.
   * @param account The account (empty).
   * @return The result, or an error.
   */
  Result<HoldingsSnapshot> holdings(KiwoomAccount account) {
    return run<HoldingsSnapshot>(
      [&](auto&& sink) {
        client_->async_holdings(account, std::move(sink));
      },
      "holdings"
    );
  }

  /**
   * @brief Returns what the bound credential's account may spend.
   * @param currency The currency; anything but KRW is refused before sending.
   * @param account The bound account.
   * @return The result, or an error.
   */
  Result<BuyingPower> buying_power(Currency currency, KiwoomAccount account) {
    return run<BuyingPower>(
      [&](auto&& sink) {
        client_->async_buying_power(currency, account, std::move(sink));
      },
      "buying power"
    );
  }

  /**
   * @brief Returns Kiwoom's own fuller deposit detail.
   * @return The result, or an error.
   */
  Result<KiwoomDeposit> deposit() {
    return run<KiwoomDeposit>(
      [&](auto&& sink) {
        client_->async_deposit(std::move(sink));
      },
      "deposit"
    );
  }

  /**
   * @brief Returns what may be ordered of one instrument, per margin tier.
   * @param instrument The instrument.
   * @param side The side.
   * @param price The unit price to evaluate at (`uv`), or empty to send none.
   * @return The result, or an error.
   */
  Result<KiwoomOrderableAmount> orderable_amount(
    InstrumentId instrument, OrderSide side, std::optional<Decimal64> price = std::nullopt
  ) {
    return run<KiwoomOrderableAmount>(
      [&](auto&& sink) {
        client_->async_orderable_amount(std::move(instrument), side, std::move(price), std::move(sink));
      },
      "orderable amount"
    );
  }

  /**
   * @brief Returns the one account the bound credential drives.
   * @return The result, or an error.
   */
  Result<std::vector<KiwoomAccountInfo>> accounts() {
    return run<std::vector<KiwoomAccountInfo>>(
      [&](auto&& sink) {
        client_->async_accounts(std::move(sink));
      },
      "accounts"
    );
  }

  /**
   * @brief Submits a new order. The outcome can be unknown after an error; see
   *   `KiwoomClient::async_place_order`.
   * @param account The bound account.
   * @param order The order.
   * @return The result, or an error.
   */
  Result<KiwoomOrderAck> place_order(KiwoomAccount account, OrderRequest order) {
    return run<KiwoomOrderAck>(
      [&](auto&& sink) {
        client_->async_place_order(account, std::move(order), std::move(sink));
      },
      "place order"
    );
  }

  /**
   * @brief Modifies an existing order. The outcome can be unknown after an error; see
   *   `KiwoomClient::async_replace_order`.
   * @param account The bound account.
   * @param amendment The amendment.
   * @return The result, or an error.
   */
  Result<KiwoomOrderAck> replace_order(KiwoomAccount account, KiwoomAmendment amendment) {
    return run<KiwoomOrderAck>(
      [&](auto&& sink) {
        client_->async_replace_order(account, std::move(amendment), std::move(sink));
      },
      "replace order"
    );
  }

  /**
   * @brief Cancels an existing order. The outcome can be unknown after an error; see
   *   `KiwoomClient::async_cancel_order`.
   * @param account The bound account.
   * @param amendment The amendment.
   * @return The result, or an error.
   */
  Result<KiwoomOrderAck> cancel_order(KiwoomAccount account, KiwoomAmendment amendment) {
    return run<KiwoomOrderAck>(
      [&](auto&& sink) {
        client_->async_cancel_order(account, std::move(amendment), std::move(sink));
      },
      "cancel order"
    );
  }

  /**
   * @brief Returns every order still open to amendment.
   * @param account The bound account.
   * @return The result, or an error.
   */
  Result<KiwoomOpenOrderPage> open_orders(KiwoomAccount account) {
    return run<KiwoomOpenOrderPage>(
      [&](auto&& sink) {
        client_->async_open_orders(account, std::move(sink));
      },
      "open orders"
    );
  }

  /**
   * @brief Returns one day of order history.
   * @param account The bound account.
   * @param query The query.
   * @return The result, or an error.
   */
  Result<OrderPage> order_history(KiwoomAccount account, KiwoomHistoryQuery query) {
    return run<OrderPage>(
      [&](auto&& sink) {
        client_->async_order_history(account, std::move(query), std::move(sink));
      },
      "order history"
    );
  }

  /** @brief Closes the client for good; see `KiwoomClient::close`. */
  void close() {
    client_->close();
  }

  /**
   * @brief Returns the rate limiter's statistics.
   *
   * Read them on the client's strand or while no request is in progress (between calls on the
   * blocking client).
   *
   * @return The statistics, or null if the client has no rate-limit budget.
   */
  const network::RateLimitStats* rate_limit_stats() const {
    return client_->rate_limit_stats();
  }

  /**
   * @brief Returns the access token; see `KiwoomClient::token`.
   * @return The token, empty until a request has obtained one.
   */
  KiwoomRest token() const {
    return client_->token();
  }

  /**
   * @brief Uses a token issued earlier; see `KiwoomClient::adopt_token`.
   * @param token The token.
   * @return `false` if the token is empty or expires within five minutes.
   */
  bool adopt_token(KiwoomRest token) {
    return client_->adopt_token(std::move(token));
  }

private:
  friend struct KiwoomClientTestAccess;

  /** @brief Runs one call: with a store, prepares the token first and discards one Kiwoom refused during the call. */
  template <typename T, typename Start>
  Result<T> run(Start start, std::string_view operation) {
    return broker_detail::run_with_store<T>(ioc_, store_.get(), identity_, *client_, std::move(start), operation);
  }

  std::shared_ptr<network::TokenStore> store_;
  std::string identity_;
  net::io_context ioc_;
  std::shared_ptr<KiwoomClient> client_;
};

} // namespace algotradelib::kiwoom
