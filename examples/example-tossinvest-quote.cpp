#include "env_credentials.hpp"

#include <algotradelib/network>
#include <algotradelib/tossinvest>

#include <boost/asio/io_context.hpp>

#include <exception>
#include <iostream>
#include <memory>
#include <string>
#include <utility>

namespace net = boost::asio;

int main(int argc, char* argv[]) {
  const std::string symbol = argc > 1 ? argv[1] : "005930";

  try {
    algotradelib::tossinvest::TossConfig config;
    config.from_json_text(
      env_credentials::login<algotradelib::tossinvest::TossBlockingClient>(false), "environment variables"
    );

    std::cout << "broker: Toss Securities" << "\n";
    std::cout << "symbol: " << symbol << '\n';

    net::io_context ioc;
    const auto tls = algotradelib::network::verified_tls();

    auto client = std::make_shared<algotradelib::tossinvest::TossClient>(ioc.get_executor(), *tls, std::move(config));
    int exit_code = 1;
    client->async_quote(
      {algotradelib::Country::KR, algotradelib::Venue::COMBINED, symbol},
      [&exit_code](algotradelib::Result<algotradelib::QuoteSnapshot> result) {
        if (!result) {
          const auto& error = result.error();
          std::cerr << "quote failed";
          if (!error.broker_code_.empty()) {
            std::cerr << " [" << error.broker_code_ << ']';
          }
          if (!error.request_id_.empty()) {
            std::cerr << " request=" << error.request_id_;
          }
          if (error.http_status_ != 0) {
            std::cerr << " HTTP " << error.http_status_;
          }
          if (!error.message_.empty()) {
            std::cerr << ": " << error.message_;
          }
          std::cerr << '\n';
          return;
        }

        const auto& quote = result.value();
        std::cout
          << quote.instrument_.symbol_ << ' ' << quote.last_price_.str() << ' ' << quote.currency_.str() << '\n';
        exit_code = 0;
      }
    );
    ioc.run();
    return exit_code;
  } catch (const std::exception& exception) {
    std::cerr << "example failed: " << exception.what() << '\n';
    return 1;
  }
}
