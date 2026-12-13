#pragma once

#include "./trade.hpp"
#include "./traded_today.hpp"

#include "../core/instrument.hpp"
#include "../strategy/event.hpp"

#include <algotradelib/broker>

#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace algotradelib {
namespace live {

/**
 * @brief A market's regular session as a strategy's window.
 * @param market The market (`BrokerSetup::market`).
 * @return The window.
 */
inline strategy::SessionWindow session_window(const BrokerMarket& market) {
  strategy::SessionWindow window;
  window.open_ = market.open_;
  window.close_ = market.close_;
  window.utc_offset_ = market.utc_offset_;
  window.source_ = "the broker's regular session (library default)";
  return window;
}

/**
 * @brief A broker run's settings from its traits' market: the universe, calendar country, currency, window and route.
 * @tparam Client The broker's blocking client; its `BrokerSetup::market` must be stated.
 * @param symbols The symbols traded.
 * @return The settings; the rest are `RunSettings`'s defaults.
 */
template <typename Client>
RunSettings broker_settings(const std::vector<std::string>& symbols) {
  using Setup = BrokerSetup<BrokerTraits<Client>>;
  static_assert(Setup::market.has_value(), "broker_settings needs the traits' `market`");
  constexpr auto market = *Setup::market;
  RunSettings settings;
  for (const auto& symbol : symbols) {
    settings.universe_.push_back(InstrumentId{market.country_, market.venue_, symbol});
  }
  settings.country_ = market.country_;
  settings.currency_ = Currency(std::string(market.currency_));
  settings.window_ = session_window(market);
  settings.default_route_ = Setup::requires_order_venue ? market.order_venue_ : Venue::UNSPECIFIED;
  return settings;
}

/**
 * @brief The two sessions a run on a broker needs: one trades, one reads market data.
 *
 * They are the same session, except where a demo account reads market data with a real login (KIS): that one is bound
 * to `no_account()` and cannot trade. Without a trading calendar (Kiwoom) market data goes through `TradedToday`.
 * Nothing is sent before a session is used.
 * @tparam Client The broker's blocking client.
 */
template <typename Client>
class BrokerSessions {
public:
  /** @brief The broker's traits. */
  using Traits = BrokerTraits<Client>;
  /** @brief The broker's account. */
  using Account = typename Traits::Account;
  /** @brief The session that trades. */
  using Session = BlockingSession<Client>;
  /** @brief The session market data is read from. */
  using MarketSession = std::conditional_t<BrokerCaps<Client>::has_calendar, Session, TradedToday<Session>>;

  /**
   * @brief Takes the clients.
   * @param trading The account's client.
   * @param market The real login's client, where `BrokerSetup::demo_needs_real_market_data` and the account is a demo;
   *   else null.
   * @throws std::invalid_argument without a trading client, or where `market` is missing, not needed, or a demo's.
   */
  explicit BrokerSessions(std::shared_ptr<Client> trading, std::shared_ptr<Client> market = nullptr)
  : client_(std::move(trading)) {
    if (!client_) {
      throw std::invalid_argument("a broker's sessions need the account's client");
    }
    if constexpr (BrokerSetup<Traits>::demo_needs_real_market_data) {
      if (is_demo_login(client_->config()) != (market != nullptr) || (market && is_demo_login(market->config()))) {
        throw std::invalid_argument("a demo account needs a real login's client for market data, and a real one none");
      }
      if (market) {
        market_.emplace(std::move(market), Traits::no_account());
      }
    } else if (market) {
      throw std::invalid_argument("this broker's market data is read with the account's own login");
    }
  }

  BrokerSessions(const BrokerSessions&) = delete;
  BrokerSessions& operator=(const BrokerSessions&) = delete;

  /**
   * @brief Returns the account's client, for `resolve_account` and the order stream.
   * @return The client.
   */
  const std::shared_ptr<Client>& client() const noexcept {
    return client_;
  }

  /**
   * @brief Binds the trading session to an account, replacing any before it.
   * @param account The account: from the login, or from `resolve_account` where the broker lists its accounts.
   * @param instruments What the run trades; read only without a trading calendar (`TradedToday`).
   */
  void bind(Account account, std::vector<InstrumentId> instruments) {
    traded_.reset();
    trading_.emplace(client_, std::move(account));
    if constexpr (!BrokerCaps<Client>::has_calendar) {
      static_assert(BrokerSetup<Traits>::market.has_value(), "a broker without a calendar must state its `market`");
      constexpr auto market = *BrokerSetup<Traits>::market;
      traded_.emplace(market_ ? *market_ : *trading_, market.country_, session_window(market), std::move(instruments));
    } else {
      static_cast<void>(instruments);
    }
  }

  /**
   * @brief Binds the trading session to the account `resolve_account` names; a broker that lists its accounts is asked.
   * @param configured The login's account; none where the broker lists its accounts.
   * @param number The account number to require; empty for the only one.
   * @param instruments As for `bind`.
   * @return The account, or the refusal; bound only with an account.
   */
  Result<AccountInfo<Client>> bind_resolved(
    std::optional<Account> configured, std::string_view number, std::vector<InstrumentId> instruments
  ) {
    auto resolved = resolve_account(*client_, std::move(configured), number);
    if (resolved) {
      bind(resolved.value().selector_, std::move(instruments));
    }
    return resolved;
  }

  /**
   * @brief Returns the session that trades.
   * @return The session.
   * @throws std::logic_error before `bind`.
   */
  Session& trading() {
    if (!trading_) {
      throw std::logic_error("the account's session is used before it is bound to the account");
    }
    return *trading_;
  }

  /**
   * @brief Returns the session market data is read from.
   * @return The session.
   * @throws std::logic_error before `bind`.
   */
  MarketSession& market() {
    auto& bound = trading();
    if constexpr (BrokerCaps<Client>::has_calendar) {
      return market_ ? *market_ : bound;
    } else {
      return *traded_;
    }
  }

private:
  std::shared_ptr<Client> client_;
  std::optional<Session> trading_;
  std::optional<Session> market_;
  std::optional<TradedToday<Session>> traded_;
};

} // namespace live
} // namespace algotradelib
