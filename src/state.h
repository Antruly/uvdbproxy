#pragma once

#include <cstdint>
#include <mutex>
#include <string>

#include "config.h"
#include "upstream.h"

namespace mdp {

// The persistent FAILED latch. It lives in PROXY_STATE_FILE so a restart does
// not silently re-enable a Wodenbase that is known to be out of sync. Only an
// explicit PROXY_RESET_FAILURE=1 at startup (or deleting the file) clears it;
// nothing at runtime un-fails it.
class FailureState {
 public:
  // Loads the state file if it exists. Applies PROXY_RESET_FAILURE: a reset
  // request rewrites the file with failed=false. Returns false only on an I/O
  // error (a malformed/absent file means "no failure").
  bool init(const Config& cfg, std::string* err);

  // True while statements must go to MySQL only.
  bool failed() const;
  // Why and when it stopped, for startup diagnostics and the stopped record.
  std::string stopped_at() const;
  std::string reason() const;
  std::string last_sql() const;

  // Records a failure and atomically rewrites the file. `reason` describes
  // the kind (read_diff / wodenbase_missing / write_failed).
  bool fail(const std::string& reason, const std::string& last_sql,
            const BinlogPosition& mysql_pos,
            const BinlogPosition& mirror_pos, std::string* err);

  // Operator action: clear the latch and persist failed=false. New target
  // statements will be mirrored again after ProxyContext enables the mirror.
  bool clear(std::string* err);

  // The JSON body to embed in a `stopped` record.
  std::string stopped_json() const;

  const std::string& path() const { return path_; }

 private:
  bool write_locked(std::string* err);

  mutable std::mutex mu_;
  bool failed_ = false;
  std::string path_;
  std::string stopped_at_;
  std::string reason_;
  std::string last_sql_;
  std::string mysql_position_json_;
  std::string mirror_position_json_;
};

}  // namespace mdp
