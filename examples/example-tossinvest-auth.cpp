#include "env_credentials.hpp"

#include <algotradelib/network>
#include <algotradelib/tossinvest>
#include <iostream>
#include <string>

namespace beast = boost::beast;
namespace http = boost::beast::http;
namespace net = boost::asio;

int main() {
  // Load credentials from environment variables:
  // export TOSS_CLIENT_ID=c_01HXYZABCDEFG123456789
  // export TOSS_CLIENT_SECRET=xxxxxxxx...
  algotradelib::tossinvest::TossConfig cfg;
  try {
    env_credentials::load_toss(cfg);
  } catch (const std::exception& e) {
    std::cerr << "[error] " << e.what() << "\n";
    return 1;
  }

  net::io_context ioc;
  const auto tls = algotradelib::network::verified_tls();
  algotradelib::tossinvest::TossAuth auth(ioc, *tls, cfg);

  std::cout << "Fetching access token ...";
  try {
    (void)auth.accessToken();
    std::cout << " OK" << "\n\n";
  } catch (const std::exception& e) {
    std::cerr << "  FAIL: " << e.what() << "\n\n";
    return 1;
  }

  return 0;
}
