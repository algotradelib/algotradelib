#pragma once

#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>

namespace algotradelib::broker_detail {

/**
 * @brief Reads a credential file whole.
 * @param filename The file.
 * @param broker The broker's name in the error message.
 * @return The file's text.
 * @throws std::runtime_error if the file cannot be opened.
 */
inline std::string read_credential_file(const std::string& filename, std::string_view broker) {
  std::ifstream ifs(filename);
  if (!ifs.is_open()) {
    throw std::runtime_error("Cannot open " + std::string(broker) + " credential file: " + filename);
  }
  return std::string(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>{});
}

} // namespace algotradelib::broker_detail
