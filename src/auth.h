#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace mdp {

// Admin password hashing parameters. 210000 PBKDF2-HMAC-SHA256 iterations is
// the 0.2.0 floor; stored files keep their own count so a future increase
// still verifies existing credentials.
constexpr uint32_t kAdminMinIterations = 210000;

// Minimum lengths (Unicode code points) enforced by setup.
constexpr std::size_t kAdminPasswordMinLength = 12;
constexpr std::size_t kProxyPasswordMinLength = 8;

constexpr std::size_t kMaxUsernameLength = 64;

struct AdminCredential {
  std::string username;
  std::string salt;       // raw bytes (16)
  std::string hash;       // raw PBKDF2 output (32)
  uint32_t iterations = kAdminMinIterations;
};

struct ProxyUser {
  std::string username;
  std::string native_password_hash;  // raw 20-byte SHA1(SHA1(password))
  std::string upstream_user;         // which configured upstream account
};

// DATA_DIR/auth.json. Created by setup, read at startup and after setup.
// Every mutation goes through this object so the 0600/atomic-file rules and
// the "setup runs once" rule are enforced in one place.
class AuthStore {
 public:
  explicit AuthStore(std::string data_dir);

  // Loads auth.json. An absent file is a normal "not initialized" state
  // (returns true, initialized() false). A malformed file, an unreadable
  // file, or one with permissions wider than 0600 is an error: 0.2.0 fails
  // closed rather than guessing.
  bool load(std::string* err);

  bool initialized() const;

  // Creates auth.json. Fails when an admin already exists or when the
  // supplied credentials do not meet the length rules. Returns a user-facing
  // error message on failure.
  bool create(const std::string& admin_username,
              const std::string& admin_password,
              const std::string& proxy_username,
              const std::string& proxy_password,
              const std::string& upstream_user, std::string* err);

  // Verifies an admin login. Returns true only on a full match; a missing
  // admin never succeeds. `user_out` tells the caller who matched so failure
  // logs can distinguish "unknown user" without leaking whether the password
  // was close.
  bool verify_admin(const std::string& username, const std::string& password);

  // Looks up a proxy user by name. Returns nullptr when absent. The returned
  // pointer is only valid while the store is not reloaded; callers copy what
  // they need.
  bool find_proxy_user(const std::string& username, ProxyUser* out) const;

  // Every configured proxy user name, for /api/status (never hashes).
  std::vector<std::string> proxy_usernames() const;

  bool has_proxy_users() const;

  const std::string& path() const { return path_; }

 private:
  bool persist_locked(std::string* err);
  static bool validate_username(const std::string& name, std::string* err);

  mutable std::mutex mu_;
  std::string data_dir_;
  std::string path_;
  bool initialized_ = false;
  AdminCredential admin_;
  std::vector<ProxyUser> proxy_users_;
};

// Shared validation so the dashboard can reject bad input before hashing.
// Returns an empty string when acceptable, else a user-facing (Chinese)
// message. `min_codepoints` applies to the password length.
std::string validate_admin_username(const std::string& name);
std::string validate_admin_password(const std::string& password);
std::string validate_proxy_username(const std::string& name);
std::string validate_proxy_password(const std::string& password);

}  // namespace mdp
