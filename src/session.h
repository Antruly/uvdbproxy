#pragma once

#include <cstdint>
#include <deque>
#include <mutex>
#include <string>

namespace mdp {

// In-memory admin sessions. The cookie carries an opaque 256-bit token; the
// store keeps only SHA-256 of it, so a memory disclosure does not hand out
// live cookies. Sessions die with the process (0.2.37 has no persistence) and
// after 12 hours.
class SessionStore {
 public:
  static constexpr uint64_t kSessionTtlMs = 12ull * 60 * 60 * 1000;
  static constexpr std::size_t kMaxSessions = 1024;

  // Creates a session for `username` and returns the cookie value. Returns an
  // empty string only when the OS CSPRNG is unavailable.
  std::string create(const std::string& username);

  // Returns the owning user name, or "" when the token is unknown/expired.
  // Expired entries are removed on lookup.
  std::string validate(const std::string& token);

  // Removes one session. Safe to call with an unknown token.
  void destroy(const std::string& token);

  // Removes every session (used when the auth file changes in a future
  // version; kept small on purpose).
  void clear();

  std::size_t size();

 private:
  struct Entry {
    std::string token_hash;  // SHA-256 of the cookie value
    std::string username;
    uint64_t expires_ms = 0;
  };

  static std::string hash_token(const std::string& token);
  void sweep_locked(uint64_t now_ms);

  std::mutex mu_;
  std::deque<Entry> entries_;
};

}  // namespace mdp
