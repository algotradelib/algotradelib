// Uses each dependency the package carries, so a missing or unlinkable piece fails this build or this run.
#include <algotradelib/algotradelib>
#include <algotradelib/analytics>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/json.hpp>

#include <Eigen/Core>

#include <cmath>
#include <iostream>

int main() {
  // Boost.JSON, the one compiled Boost library the package config names.
  const auto value = boost::json::parse(R"({"ok": 1})");

  // Asio through Boost::json's include directory; on Windows its socket libraries must still link.
  boost::asio::io_context io;
  boost::asio::ip::tcp::socket socket(io);
  socket.open(boost::asio::ip::tcp::v4());
  socket.close();

  // The analytics layer: mean 0.02 over a sample deviation of 0.01.
  algotradelib::math::Vector returns(3);
  returns[0] = 0.01;
  returns[1] = 0.02;
  returns[2] = 0.03;
  const auto sharpe = algotradelib::analytics::sharpe(returns);

  // Eigen, which the package still carries, over the same values.
  using Column = Eigen::Matrix<double, Eigen::Dynamic, 1, Eigen::ColMajor>;
  const Eigen::Map<const Column> mapped(returns.data(), returns.size());

  const bool ok =
    value.at("ok").as_int64() == 1 && std::abs(sharpe - 2.0) < 1e-12 && std::abs(mapped.sum() - 0.06) < 1e-12;
  std::cout << "algotradelib " << ATL_VERSION_STRING << (ok ? ": ok" : ": FAILED") << '\n';
  return ok ? 0 : 1;
}
