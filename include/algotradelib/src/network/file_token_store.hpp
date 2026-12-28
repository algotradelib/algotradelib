#pragma once

#include "../runner/file_lock.hpp"
#include "./folders.hpp"
#include "./token_store.hpp"

#include <boost/json.hpp>

#include <cerrno>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>

namespace algotradelib {
namespace network {

/**
 * @brief A `TokenStore` in a private folder: one token file and one lock file per identity.
 *
 * The folder and its missing parents are created (mode `0700`). For identity `ID` the store
 * keeps `ID.token` (JSON: the token and its expiry in nanoseconds since the epoch, replaced by writing
 * `ID.tmp`, flushing it and renaming it) and `ID.lock` (an `flock` lock, never removed). The folder and every
 * file must be owned by the user running the program and give no permission to group or others; a store
 * that finds otherwise refuses and leaves the file as it was. A symbolic link at the folder's path or at a
 * file's is not followed. The lock is closed on `exec`. A token file that is not well formed reads as no
 * token.
 * Windows checks neither the owner nor the permissions.
 *
 * Keep the folder on a local disk: `flock` over a network file system is unreliable. A lock held when the
 * process forks without `exec` is held by the child too, until the child closes the descriptor or exits.
 * The token is a bearer credential; the folder is as sensitive as the app secret.
 */
class FileTokenStore : public TokenStore {
public:
  /**
   * @brief Constructs a store; nothing is created or opened until the first call.
   * @param folder The folder.
   * @param lock_wait How long `lock` waits for another holder before it fails.
   */
  explicit FileTokenStore(std::string folder, std::chrono::milliseconds lock_wait = std::chrono::seconds(30))
  : folder_(std::move(folder)), lock_wait_(lock_wait) {}

  /**
   * @brief Takes the identity's lock, opening its lock file anew, so two callers in one process exclude each
   *   other as two processes do.
   * @param identity The identity.
   * @return The held lock, or the store's error (`lock not obtained in time` after the wait).
   */
  Result<std::unique_ptr<Lock>> lock(const std::string& identity) override {
    if (auto error = check_folder(identity)) {
      return *error;
    }
    const auto path = file(identity, ".lock");
    if (const char* fault = private_fault(path, std::filesystem::file_type::regular)) {
      return file_error(fault);
    }
    auto held = std::make_unique<HeldLock>(path.string());
    const auto acquire = [this, &held] {
      return held->file_.acquire(lock_wait_, std::chrono::milliseconds(10), std::false_type(), std::true_type());
    };
    using Outcome = runner::FileLock<>::Outcome;
    auto outcome = acquire();
    if (outcome == Outcome::OPEN_FAILED && held->file_.error_number() == ENOENT) {
      // A concurrent create that answers no-such-file is retried once.
      outcome = acquire();
    }
    if (outcome == Outcome::OPEN_FAILED) {
      return file_error("could not be opened");
    }
    if (outcome != Outcome::HELD) {
      return token_store_error(
        outcome == Outcome::BUSY ?
          "token store: lock not obtained in time" :
          "token store: the lock file could not be locked"
      );
    }
    return Result<std::unique_ptr<Lock>>(std::move(held));
  }

  /**
   * @brief Reads the identity's token file.
   * @param identity The identity.
   * @return The token; nothing if there is no file or it is not well formed; or the store's error.
   */
  Result<std::optional<StoredToken>> load(const std::string& identity) override {
    std::optional<StoredToken> stored;
    if (auto error = read_token(identity, stored)) {
      return *error;
    }
    return stored;
  }

  /**
   * @brief Replaces the identity's token file, unless the stored token expires later.
   * @param identity The identity.
   * @param token The token.
   * @return The store's error, or nothing; the old file is left as it was on failure.
   */
  std::optional<BrokerError> publish(const std::string& identity, const StoredToken& token) override {
    std::optional<StoredToken> stored;
    if (auto error = read_token(identity, stored)) {
      return error;
    }
    if (stored && stored->expires_at_ > token.expires_at_) {
      return std::nullopt;
    }
    return write_token(identity, token);
  }

  /**
   * @brief Removes the identity's token file if it holds the given token.
   * @param identity The identity.
   * @param access_token The token.
   * @return The store's error, or nothing.
   */
  std::optional<BrokerError> discard(const std::string& identity, const std::string& access_token) override {
    std::optional<StoredToken> stored;
    if (auto error = read_token(identity, stored)) {
      return error;
    }
    if (!stored || stored->access_token_ != access_token) {
      return std::nullopt;
    }
    return remove(identity);
  }

  /**
   * @brief Removes the identity's token file; its lock file stays.
   * @param identity The identity.
   * @return The store's error, or nothing.
   */
  std::optional<BrokerError> remove(const std::string& identity) override {
    if (auto error = check_folder(identity)) {
      return error;
    }
    std::error_code ec;
    std::filesystem::remove(file(identity, ".token"), ec);
    if (ec) {
      return token_store_error("token store: the token file could not be removed");
    }
    return std::nullopt;
  }

private:
  /** @brief The largest token file read. */
  static constexpr std::streamoff MAXIMUM_TOKEN_FILE = 64 * 1024;

  /** @brief A held lock, with its file opened anew. */
  struct HeldLock : Lock {
    explicit HeldLock(std::string path) : file_(std::move(path)) {}

    runner::FileLock<> file_;
  };

  std::filesystem::path file(const std::string& identity, const char* extension) const {
    return std::filesystem::path(folder_) / (identity + extension);
  }

  static BrokerError file_error(const std::string& fault) {
    return token_store_error("token store: a file " + fault);
  }

  std::optional<BrokerError> check_folder(const std::string& identity) const {
    if (!names_private_file(identity)) {
      return token_store_error("token store: the identity cannot name a file");
    }
    if (const char* fault = prepare_private_folder(folder_)) {
      return token_store_error(std::string("token store: the folder ") + fault);
    }
    return std::nullopt;
  }

  std::optional<BrokerError> read_token(const std::string& identity, std::optional<StoredToken>& stored) const {
    if (auto error = check_folder(identity)) {
      return error;
    }
    std::optional<std::string> text;
    if (const char* fault = read_private_file(file(identity, ".token"), MAXIMUM_TOKEN_FILE, text)) {
      return file_error(fault);
    }
    if (text) {
      stored = parse(*text);
    }
    return std::nullopt;
  }

  /** @brief Reads a token file's text; nothing unless it is a JSON object with a nonempty token and an expiry. */
  static std::optional<StoredToken> parse(const std::string& text) {
    boost::system::error_code ec;
    const auto document = boost::json::parse(text, ec);
    if (ec || !document.is_object()) {
      return std::nullopt;
    }
    const auto* token = document.as_object().if_contains("access_token");
    const auto* expiry = document.as_object().if_contains("expires_at_ns");
    if (!token || !token->is_string() || token->as_string().empty() || !expiry || !expiry->is_int64()) {
      return std::nullopt;
    }
    const auto since_epoch = std::chrono::nanoseconds(expiry->as_int64());
    return StoredToken{
      std::string(token->as_string()),
      std::chrono::system_clock::time_point(
        std::chrono::duration_cast<std::chrono::system_clock::duration>(since_epoch)
      ),
    };
  }

  std::optional<BrokerError> write_token(const std::string& identity, const StoredToken& token) const {
    boost::json::object document;
    document["access_token"] = token.access_token_;
    document["expires_at_ns"] =
      std::chrono::duration_cast<std::chrono::nanoseconds>(token.expires_at_.time_since_epoch()).count();

    const auto temporary = file(identity, ".tmp");
    // A writer killed before its rename left this file; the lock is held, so nobody else writes it.
    std::error_code ec;
    if (std::filesystem::is_regular_file(temporary, ec)) {
      std::filesystem::remove(temporary, ec);
    }
    if (write_private_file(temporary, boost::json::serialize(document)) == 0) {
      std::filesystem::rename(temporary, file(identity, ".token"), ec);
      if (!ec) {
        return std::nullopt;
      }
      std::filesystem::remove(temporary, ec);
    }
    return token_store_error("token store: the token file could not be written");
  }

  std::string folder_;
  std::chrono::milliseconds lock_wait_;
};

} // namespace network
} // namespace algotradelib
