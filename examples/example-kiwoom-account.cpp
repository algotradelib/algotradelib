// Shows which account a Kiwoom credential drives, what it holds, and what it may spend.
//
// Kiwoom takes no account number on any request -- the application key *is* the account -- so
// `ka00001` is the only way to check the credential points where you meant. The session binds an
// empty selector for the same reason.

#include "kiwoom_credentials.hpp"

#include <algotradelib/kiwoom>
#include <algotradelib/network>

#include <exception>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace {

/** @brief Masks all but the last four characters, so the output can be shared. */
std::string mask_account_number(std::string_view account_number) {
  if (account_number.size() <= 4) {
    return std::string(account_number.size(), '*');
  }
  return std::string(account_number.size() - 4, '*') + std::string(account_number.substr(account_number.size() - 4));
}

} // namespace

int main(int argc, char** argv) {
  using algotradelib::BlockingSession;
  using algotradelib::BrokerCaps;
  using algotradelib::kiwoom::KiwoomBlockingClient;

  try {
    // `--credentials DIR [--kiwoom-account LABEL] [--real]`, else the environment (kiwoom_credentials.hpp).
    const auto directory = kis_credentials::take_directory(argc, argv);
    const auto label = kiwoom_credentials::take_label(argc, argv);
    const bool demo = !kis_credentials::take_real(argc, argv);
    kiwoom_credentials::refuse_unknown_flags(argc, argv);
    algotradelib::kiwoom::KiwoomConfig config;
    kiwoom_credentials::load(directory, label, demo, config, std::cout);
    // Kiwoom's balance inquiry names one venue and publishes no combined value, so the caller states it.
    config.holdings_venue_ = algotradelib::Venue::KRX;
    // With both holdings scopes unstated, `session.holdings()` refuses, and so does an order that opens a position.

    const auto tls = algotradelib::network::verified_tls();

    BlockingSession<KiwoomBlockingClient> session(
      std::make_shared<KiwoomBlockingClient>(*tls, std::move(config), kiwoom_credentials::paced_options()),
      algotradelib::kiwoom::KiwoomAccount{}
    );

    static_assert(
      BrokerCaps<KiwoomBlockingClient>::has_account_discovery, "Kiwoom publishes the account its credential drives"
    );
    const auto accounts = session.accounts();
    if (!accounts) {
      std::cerr << "account listing failed: " << accounts.error().message_ << '\n';
      return 1;
    }
    for (const auto& account : accounts.value()) {
      std::cout << "account: " << mask_account_number(account.display_number_) << '\n';
    }

    // `session.holdings()` refuses here: Kiwoom does not say whether kt00018's venue filters positions or values them.
    // To find out, compare this inquiry for KRX and for NXT on a quiet account: evidence, not proof.
    const auto holdings = session.client().holdings(algotradelib::kiwoom::KiwoomAccount{});
    if (!holdings) {
      std::cerr << "holdings failed: " << holdings.error().message_ << '\n';
      return 1;
    }
    std::cout << "holdings as Kiwoom reported them for one venue:\n";
    for (const auto& position : holdings.value().positions_) {
      std::cout << position.instrument_.symbol_ << ' ' << position.name_ << ' ' << position.quantity_.str();
      if (position.sellable_quantity_) {
        std::cout << " (sellable " << position.sellable_quantity_->str() << ')';
      }
      std::cout << '\n';
    }

    const auto budget = session.buying_power(algotradelib::Currency::krw());
    if (!budget) {
      std::cerr << "buying power failed: " << budget.error().message_ << '\n';
      return 1;
    }
    // Kiwoom's 주문가능금액 is larger, with margin and 대용금 included: read it from `client().deposit()`.
    std::cout
      << "spendable: " << budget.value().cash_.amount_.str() << ' ' << budget.value().cash_.currency_.str() << '\n';
    return 0;
  } catch (const std::exception& exception) {
    std::cerr << "example failed: " << exception.what() << '\n';
    return 1;
  }
}
