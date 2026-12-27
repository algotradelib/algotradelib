#include "kis_credentials.hpp"

#include <algotradelib/kis>
#include <algotradelib/network>
#include <iostream>
#include <string>

namespace beast = boost::beast;
namespace http = boost::beast::http;
namespace net = boost::asio;

int main(int argc, char* argv[]) {
  // Credentials from `--credentials DIR` or ATL_CREDENTIALS_DIR (kis_credentials.hpp), else from
  // environment variables:
  // export KIS_DEMO_API_KEY=PSxxxxxxxxxxxxxxxx
  // export KIS_DEMO_SECRET_KEY=xxxxxxxx...
  // `--real` reads the real login: KIS_API_KEY and KIS_SECRET_KEY, or the directory's real.json.
  algotradelib::kis::KisConfig cfg;
  try {
    const auto directory = kis_credentials::take_directory(argc, argv);
    const bool demo = !kis_credentials::take_real(argc, argv);
    kis_credentials::load(directory, demo, cfg, nullptr, std::cout);
  } catch (const std::exception& e) {
    std::cerr << "[error] " << e.what() << "\n";
    return 1;
  }

  std::cout << "env      : " << (cfg.is_demo_ ? "demo (paper)" : "real") << "\n";
  std::cout << "REST     : " << cfg.rest_host() << ":" << cfg.rest_port() << "\n";
  std::cout << "WS       : " << cfg.ws_host() << ":" << cfg.ws_port() << "\n\n";

  net::io_context ioc;
  const auto tls = algotradelib::network::verified_tls();
  algotradelib::kis::KisAuth auth(ioc, *tls, cfg);

  std::cout << "Fetching access token ...";
  try {
    (void)auth.accessToken();
    std::cout << " OK" << "\n\n";
  } catch (const std::exception& e) {
    std::cerr << "  FAIL: " << e.what() << "\n\n";
    return 1;
  }

  std::cout << "Fetching WS approval key ...";
  try {
    (void)auth.accessWebsocket();
    std::cout << " OK" << "\n\n";
  } catch (const std::exception& e) {
    std::cerr << "  FAIL: " << e.what() << "\n\n";
    return 1;
  }

  return 0;
}
