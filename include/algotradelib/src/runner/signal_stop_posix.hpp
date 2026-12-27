#pragma once

#include <csignal>

namespace algotradelib {
namespace runner {

/**
 * @brief Keeps a handler installed after its call; nothing to do on POSIX.
 * @param signal The signal that called it.
 * @param handler The handler.
 */
inline void keep_handler([[maybe_unused]] int signal, [[maybe_unused]] void (*handler)(int)) noexcept {}

namespace signal_stop_detail {

// Ignored: SIGHUP's default disposition would terminate the process.
inline void install_system_signals([[maybe_unused]] void (*handler)(int)) noexcept {
  std::signal(SIGHUP, SIG_IGN);
}

inline void uninstall_system_signals() noexcept {
  std::signal(SIGHUP, SIG_DFL);
}

} // namespace signal_stop_detail
} // namespace runner
} // namespace algotradelib
