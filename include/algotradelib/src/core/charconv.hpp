#pragma once

// From 1.93, Boost.JSON's source calls Boost.Charconv, a compiled library. This writes every format as scientific.
// https://github.com/boostorg/json/issues/1233
#include <boost/version.hpp>

#if BOOST_VERSION >= 109300

// Declared with no library to link and no DLL import, which a function defined here cannot have.
#ifndef BOOST_CHARCONV_NO_LIB
#define BOOST_CHARCONV_NO_LIB
#endif
#include <boost/charconv/config.hpp>
#undef BOOST_CHARCONV_DECL
#define BOOST_CHARCONV_DECL
#include <boost/charconv/to_chars.hpp>

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <iomanip>
#include <locale>
#include <sstream>
#include <system_error>

namespace boost::charconv {

inline to_chars_result to_chars(char* first, char* last, double value, chars_format) noexcept {
// The second is 0 below macOS 13.3, whose library lacks it for a double.
#if defined(__cpp_lib_to_chars) || _LIBCPP_AVAILABILITY_HAS_TO_CHARS_FLOATING_POINT
  const auto written = std::to_chars(first, last, value, std::chars_format::scientific);
  return {written.ptr, written.ec};
#else
  std::ostringstream out;
  out.imbue(std::locale::classic());
  out << std::scientific << std::setprecision(16) << value;
  const auto text = out.str();
  if (last - first < static_cast<std::ptrdiff_t>(text.size())) {
    return {last, std::errc::value_too_large};
  }
  return {std::copy(text.begin(), text.end(), first), std::errc()};
#endif
}

} // namespace boost::charconv

#endif
