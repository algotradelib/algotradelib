#pragma once

#include <cstdio>

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

namespace algotradelib {
namespace runner {
namespace journal_detail {

/**
 * Asks the kernel to write a file's bytes to the disk; `flush_to_disk` first pushes a stream's buffered
 * bytes out of the process.
 *
 * Two steps, because they close different windows and only the second one closes the one that
 * matters. `fflush` moves bytes out of the C library's buffer; if the process is killed after that,
 * the data still reaches the disk, because the kernel owns it. `fsync` waits for the kernel to
 * write it; if the *machine* loses power after that, the data is still there.
 *
 * **What this does not promise**, stated because the name suggests otherwise: on macOS, `fsync`
 * returns once the data reaches the drive, not once the drive has committed it to stable media.
 * `fcntl(F_FULLFSYNC)` is the stronger call and costs an order of magnitude more. The threat this
 * journal exists for is a *killed process* — `SIGKILL`, a crash, a supervisor restart — and `fflush`
 * alone already survives that. `fsync` is here to extend the guarantee to a kernel panic or a power
 * loss on every platform where it means that, and the gap on macOS is a real one an operator should
 * know about rather than a bug to be surprised by.
 */
inline bool sync_to_disk(std::FILE* handle) noexcept {
#if defined(_WIN32)
  return ::_commit(::_fileno(handle)) == 0;
#else
  return ::fsync(::fileno(handle)) == 0;
#endif
}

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
