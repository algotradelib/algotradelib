#pragma once

#include <cstdio>
#include <memory>

namespace algotradelib {
namespace runner {
namespace journal_detail {

/** Closes a stream when its owner is destroyed. */
struct StreamCloser {
  void operator()(std::FILE* stream) const noexcept {
    std::fclose(stream);
  }
};

/** An open stream and its owner. */
using Stream = std::unique_ptr<std::FILE, StreamCloser>;

/** What `open_writer` opens a file for. */
enum class WriterMode {
  APPEND,
  READ_AND_APPEND,
};

/** Why `open_writer` gave no stream. */
enum class WriterFault {
  HELD_ELSEWHERE,
  NOT_OPENED,
  NOT_LOCKED,
  NO_STREAM,
};

/** What `open_writer` answers: a stream that holds the file against other writers, or why there is none. */
struct Writer {
  Stream stream_;
  /** @brief Why there is no stream; set, like `error_`, only without one. */
  WriterFault fault_{WriterFault::NOT_OPENED};
  int error_{0};
};

} // namespace journal_detail
} // namespace runner
} // namespace algotradelib

#if defined(_WIN32)
#include "./files_windows.hpp"
#else
#include "./files_posix.hpp"
#endif

namespace algotradelib {
namespace runner {
namespace journal_detail {

/**
 * Pushes a stream's buffered bytes out of the process and asks the kernel to write them: `fflush`,
 * then `sync_to_disk`. See the comment above `sync_to_disk`.
 */
inline bool flush_to_disk(std::FILE* handle) noexcept {
  return std::fflush(handle) == 0 && sync_to_disk(handle);
}

} // namespace journal_detail
} // namespace runner
} // namespace algotradelib
