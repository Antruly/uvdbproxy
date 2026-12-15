#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace mdp {

struct BackendConfig {
  std::string host = "127.0.0.1";
  int port = 0;
  std::string user;
  std::string password;
  std::string db;
  // Optional session SQL mode applied immediately after connecting. Wodenbase
  // defaults to MySQL 8's ONLY_FULL_GROUP_BY, while the application's MySQL may
  // run with it disabled; [mirror] sql_mode can match the authority.
  std::string session_sql_mode;
};

struct Config {
  std::string config_file;  // file actually read, empty when env/defaults only
  std::string listen_host = "127.0.0.1";
  int listen_port = 3307;
  // Only statements scoped to this database run on both backends. Everything
  // else is answered by MySQL alone.
  std::string target_db;
  std::string web_host = "127.0.0.1";
  int web_port = 3308;  // local dashboard; 0 disables it

  BackendConfig primary;  // MySQL: the authority for every returned result.
  BackendConfig mirror;   // Wodenbase: the system under test.

  std::string log_file = "proxy-diff.jsonl";
  std::string state_file = "proxy-state.json";

  int read_join_ms = 200;         // wait this long for the mirror before answering
  int read_background_ms = 30000; // give up on / report a missing mirror read here
  int write_timeout_ms = 30000;   // mirror write deadline after MySQL succeeded
  bool stop_on_read_mismatch = true;

  // One-shot operator switch: clear a persisted failure on startup. It is not
  // persisted, so the next restart fails closed again unless asked again.
  bool reset_failure = false;

  std::size_t max_result_bytes = 1048576;

  int connect_timeout_sec = 5;
};

// Loads an optional INI config file, then overlays PROXY_* environment
// variables. Environment wins, so a service manager can override one value
// without editing the file. Returns false and fills *err on an invalid
// configuration. Passwords are never included in *err or describe_config().
bool load_config(Config* out, std::string* err, const char* config_path);

// Human-readable description of the effective configuration, with no
// credentials (passwords are simply omitted).
std::string describe_config(const Config& cfg);

}  // namespace mdp
