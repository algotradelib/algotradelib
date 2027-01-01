#pragma once

#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>

#include <io.h>
#include <share.h>
#include <winerror.h>

namespace algotradelib {
namespace runner {
namespace journal_detail {

/** Asks the system to write a file's bytes to the disk. */
inline bool sync_to_disk(std::FILE* handle) noexcept {
  return ::_commit(::_fileno(handle)) == 0;
}

/** Windows has no call that puts a new file's name on the disk. */
inline bool sync_folder(const std::filesystem::path&) noexcept {
  return true;
}

/** Shortens a file to `size` bytes. */
inline bool cut_file(std::FILE* handle, std::size_t size) noexcept {
  return ::_chsize_s(::_fileno(handle), static_cast<long long>(size)) == 0;
}

/** Stands for a file's state: none is ever read or equal to another, so each replay reads the whole file. */
struct FileStamp {
  long long size_{0};

  bool operator==(const FileStamp&) const noexcept {
    return false;
  }
};

inline std::optional<FileStamp> file_stamp(const std::filesystem::path&) noexcept {
  return std::nullopt;
}

inline std::optional<FileStamp> file_stamp(std::FILE*) noexcept {
  return std::nullopt;
}

inline std::optional<FileStamp> read_from(const std::filesystem::path&, std::size_t, std::string&) noexcept {
  return std::nullopt;
}

/** Opens a file for reading. */
inline Stream open_reader(const std::filesystem::path& path) noexcept {
  return Stream(::_wfopen(path.c_str(), L"rb"));
}

/** Opens a file for one writer, creating it if absent; no other can open it for writing until it is closed. */
inline Writer open_writer(const std::filesystem::path& path, WriterMode mode) noexcept {
  Writer writer;
  writer.stream_.reset(::_wfsopen(path.c_str(), mode == WriterMode::READ_AND_APPEND ? L"a+bN" : L"abN", _SH_DENYWR));
  if (writer.stream_ == nullptr) {
    writer.fault_ = _doserrno == ERROR_SHARING_VIOLATION ? WriterFault::HELD_ELSEWHERE : WriterFault::NOT_OPENED;
    writer.error_ = errno;
  }
  return writer;
}

} // namespace journal_detail
} // namespace runner
} // namespace algotradelib
