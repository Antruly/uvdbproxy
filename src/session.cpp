#include "session.h"

#include <chrono>

#include "crypto.h"

namespace mdp {
namespace {

uint64_t now_ms() {
  using namespace std::chrono;
  return static_cast<uint64_t>(duration_cast<milliseconds>(
                                   steady_clock::now().time_since_epoch())
                                   .count());
}

}  // namespace

std::string SessionStore::hash_token(const std::string& token) {
  return sha256(token);
}

std::string SessionStore::create(const std::string& username) {
  std::string raw;
  if (!random_bytes(32, &raw)) return "";
  const std::string token = base64_encode(raw);
  Entry e;
  e.token_hash = hash_token(token);
  e.username = username;
  e.expires_ms = now_ms() + kSessionTtlMs;
  std::lock_guard<std::mutex> lock(mu_);
  sweep_locked(now_ms());
  // Bound memory even under a login flood: drop the oldest session.
  while (entries_.size() >= kMaxSessions) entries_.pop_front();
  entries_.push_back(std::move(e));
  return token;
}

std::string SessionStore::validate(const std::string& token) {
  if (token.empty()) return "";
  const std::string hash = hash_token(token);
  std::lock_guard<std::mutex> lock(mu_);
  const uint64_t now = now_ms();
  sweep_locked(now);
  for (auto it = entries_.begin(); it != entries_.end(); ++it) {
    if (constant_time_equal(it->token_hash, hash)) {
      if (it->expires_ms <= now) {
        entries_.erase(it);
        return "";
      }
      return it->username;
    }
  }
  return "";
}

void SessionStore::destroy(const std::string& token) {
  if (token.empty()) return;
  const std::string hash = hash_token(token);
  std::lock_guard<std::mutex> lock(mu_);
  for (auto it = entries_.begin(); it != entries_.end(); ++it) {
    if (constant_time_equal(it->token_hash, hash)) {
      entries_.erase(it);
      return;
    }
  }
}

void SessionStore::clear() {
  std::lock_guard<std::mutex> lock(mu_);
  entries_.clear();
}

std::size_t SessionStore::size() {
  std::lock_guard<std::mutex> lock(mu_);
  sweep_locked(now_ms());
  return entries_.size();
}

void SessionStore::sweep_locked(uint64_t now_ms_value) {
  while (!entries_.empty() && entries_.front().expires_ms <= now_ms_value) {
    entries_.pop_front();
  }
}

}  // namespace mdp
