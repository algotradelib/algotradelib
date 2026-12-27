#include "kiwoom_credentials.hpp"

#include <algotradelib/kiwoom>
#include <algotradelib/network>
#include <iostream>

namespace net = boost::asio;

int main(int argc, char** argv) {
  // Credentials from one file per key (kiwoom_credentials.hpp):
  //   example-kiwoom-auth --credentials DIR [--kiwoom-account kr]   reads DIR/kiwoom/demo-kr.json
  // or, without a directory, from environment variables:
  //   export KIWOOM_DEMO_API_KEY=AxserEsdcredca.....
  //   export KIWOOM_DEMO_SECRET_KEY=SEefdcwcforehDre2fdvc....
  // `--real` reads the real login: real-<label>.json, or KIWOOM_API_KEY and KIWOOM_SECRET_KEY.
  algotradelib::kiwoom::KiwoomConfig cfg;
  try {
    const auto directory = kis_credentials::take_directory(argc, argv);
    const auto label = kiwoom_credentials::take_label(argc, argv);
    const bool demo = !kis_credentials::take_real(argc, argv);
    kiwoom_credentials::refuse_unknown_flags(argc, argv);
    kiwoom_credentials::load(directory, label, demo, cfg, std::cout);
  } catch (const std::exception& e) {
    std::cerr << "[error] " << e.what() << "\n";
    return 1;
  }

  std::cout << "env      : " << (cfg.is_demo_ ? "demo (paper)" : "real") << "\n";
  std::cout << "REST     : " << cfg.rest_host() << "\n";

  net::io_context ioc;
  const auto tls = algotradelib::network::verified_tls();
  algotradelib::kiwoom::KiwoomAuth auth(ioc, *tls, cfg);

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
