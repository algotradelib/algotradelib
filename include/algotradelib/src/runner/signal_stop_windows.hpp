#pragma once

#include <chrono>
#include <csignal>
#include <thread>

namespace algotradelib {
namespace runner {

/**
 * @brief Keeps a handler installed after its call, and waits after a Ctrl-Break or a closed window.
 * @param signal The signal that called it.
 * @param handler The handler.
 */
inline void keep_handler(int signal, void (*handler)(int)) noexcept {
  // Windows forgets a handler each time it calls it.
  std::signal(signal, handler);
  if (signal == SIGBREAK) {
    // After a closed window, Windows ends the process when this returns.
    std::this_thread::sleep_for(std::chrono::seconds(5));
  }
}

namespace signal_stop_detail {

inline void install_system_signals(void (*handler)(int)) noexcept {
  std::signal(SIGBREAK, handler);
}

inline void uninstall_system_signals() noexcept {
  std::signal(SIGBREAK, SIG_DFL);
}

} // namespace signal_stop_detail
} // namespace runner
} // namespace algotradelib
