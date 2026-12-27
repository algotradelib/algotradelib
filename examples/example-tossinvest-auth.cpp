#include "env_credentials.hpp"

#include <algotradelib/network>
#include <algotradelib/tossinvest>
#include <iostream>
#include <string>

namespace beast = boost::beast;
namespace http = boost::beast::http;
namespace net = boost::asio;

int main() {
  // Load credentials from environment variables; the client ID is the API key:
  // export TOSS_API_KEY=c_01HXYZABCDEFG123456789
  // export TOSS_SECRET_KEY=xxxxxxxx...
  algotradelib::tossinvest::TossConfig cfg;
  try {
    cfg.from_json_text(
      env_credentials::login<algotradelib::tossinvest::TossBlockingClient>(false), "environment variables"
    );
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
