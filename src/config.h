#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace mdp {

struct BackendConfig {
  std::string alias;  // user-facing remark/name (optional)
  std::string host = "127.0.0.1";
  int port = 0;
  std::string user;
  std::string password;
  std::string db;
  // Database engine, chosen explicitly. mirror_test accepts mysql for the
  // primary and mysql/mariadb/wodenbase for the replica; binlog_test requires
  // wodenbase primary and mysql replica. Nothing is inferred.
  std::string engine = "mysql";
  // Optional session SQL mode applied immediately after connecting. 从库
  // defaults to MySQL 8's ONLY_FULL_GROUP_BY, while the application's MySQL may
  // run with it disabled; [mirror] sql_mode can match the authority.
  std::string session_sql_mode;
  // Upstream TLS mode: disabled (default), required, verify_ca, verify_identity.
  std::string tls_mode = "disabled";
  std::string tls_ca;  // optional CA bundle for verify modes
};

struct Config {
  std::string config_file;  // file actually read, empty when env/defaults only
  std::string data_dir;     // auth.json and, by default, runtime state live here
  std::string mode = "mirror_test";
  // Read routing policy: primary (default: primary returns, replica compares),
  // replica (target-db reads from replica with primary fallback), or race
  // (both sides read; first successful result returns).
  std::string read_mode = "primary";
  // Non-loopback listen/web addresses need this explicit opt-in. Never
  // defaulted to true, and never inferred from the address itself.
  bool allow_remote = false;
  std::string listen_host = "127.0.0.1";
  int listen_port = 3307;
  // Only statements scoped to this database run on both backends. Everything
  // else is answered by MySQL alone.
  std::string target_db;
  // Optional proxy-wide session sql_mode (comma-separated flags). When empty,
  // primary connections keep the server default and the replica probes and
  // copies the primary session sql_mode. When set, it is applied to both
  // upstream connections; per-backend sql_mode still overrides it.
  std::string sql_mode;
  std::string web_host = "127.0.0.1";
  int web_port = 3308;  // local dashboard; 0 disables it

  BackendConfig primary;  // MySQL: the authority for every returned result.
  BackendConfig mirror;   // replica / system under test (INI section [mirror])

  std::string log_file = "proxy-diff.jsonl";
  std::string state_file = "proxy-state.json";

  int read_join_ms = 200;         // wait this long for the mirror before answering
  int read_background_ms = 30000; // give up on / report a missing mirror read here
  int write_timeout_ms = 30000;   // mirror write deadline after MySQL succeeded

  // binlog_test replication monitoring and source configuration. The source
  // host/port are the primary backend's host/port; only the replication
  // account and starting file/position are configured separately.
  std::string binlog_source_user;
  std::string binlog_source_password;
  std::string binlog_source_log_file;
  long long binlog_source_log_pos = 4;
  int binlog_monitor_interval_ms = 2000;  // 500..60000
  int binlog_delay_alert_s = 10;          // 0 disables delay alert; 0..86400
  // 差异时停止：默认关闭；关闭时读差异只记录不锁从库支路，开启后才因读差异锁定。
  bool stop_on_read_mismatch = false;
  // Persisted main-page 开始代理/关闭代理 state. First install defaults off so
  // the operator explicitly starts mirroring after configuring primary/replica.
  bool proxy_enabled = false;

  // One-shot operator switch: clear a persisted failure on startup. It is not
  // persisted, so the next restart fails closed again unless asked again.
  bool reset_failure = false;

  std::size_t max_result_bytes = 1048576;

  int connect_timeout_sec = 5;

  // Where each effective value came from: "cli", "env", "file" or "default".
  // Keys are the logical names used by GET /api/config. Never contains values.
  std::map<std::string, std::string> field_sources;
};

// Command-line values. A field is applied only when its has_* flag is set, so
// load_config keeps its old signature/behaviour when none are given.
struct ConfigOverrides {
  bool has_data_dir = false;
  std::string data_dir;
  bool has_listen_host = false;
  std::string listen_host;
  bool has_listen_port = false;
  int listen_port = 0;
  bool has_web_host = false;
  std::string web_host;
  bool has_web_port = false;
  int web_port = 0;
  bool has_mode = false;
  std::string mode;
  bool has_allow_remote = false;
  bool allow_remote = false;
  bool has_read_mode = false;
  std::string read_mode;
};

// Normalizes a comma-separated sql_mode list (trim, uppercase, dedupe).
bool normalize_sql_mode_value(const std::string& in, std::string* out,
                              std::string* err);

// binlog_test replication source helpers. The file name must be non-empty and
// contain only [A-Za-z0-9._-] (never a path). Password values are never
// included in errors or describe_config().
bool valid_binlog_source_log_file(const std::string& file);

// Validates read_mode: only primary | replica | race (case-insensitive).
bool normalize_read_mode(const std::string& in, std::string* out,
                         std::string* err);

// Loads an optional INI config file, then overlays PROXY_* environment
// variables, then the command-line overrides. Returns false and fills *err on
// an invalid configuration. Passwords are never included in *err or
// describe_config().
bool load_config(Config* out, std::string* err, const char* config_path,
                 const ConfigOverrides& cli = ConfigOverrides());

// Human-readable description of the effective configuration, with no
// credentials (passwords are simply omitted).
std::string describe_config(const Config& cfg);

// Validates listener/upstream topology: primary and replica must not point
// at the same host+port, the proxy/web listener ports must differ, and an
// upstream must not point back at this service's local listen/web port.
bool validate_topology(const Config& cfg, std::string* err);

// Startup guard shared by main() and the tests. Returns an empty string when
// `cfg` may start, otherwise the exact operator-facing error. `auth_ready`
// reports whether admin/proxy credentials exist in the data directory.
std::string validate_startup(const Config& cfg, bool auth_ready);

// True when any listen/web address is non-loopback. The caller prints
// remote_warning() when this is true and startup is allowed.
bool has_remote_listen(const Config& cfg);
std::string remote_warning(const Config& cfg);

// True when the replica engine is not fully validated.
bool engine_is_experimental(const std::string& engine);

// Applies flat PROXY_* key/value updates to the INI file at `path`, preserving
// unrelated lines and comments, and writes it atomically with mode 0600.
// Keys are the same names environment variables use. The file is created when
// absent. Returns false with *err on validation or I/O failure.
bool update_config_file(const std::string& path,
                        const std::map<std::string, std::string>& flat_values,
                        std::string* err);

// Creates the parent directory of `path` when it does not exist.
bool ensure_directory_parent(const std::string& path, std::string* err);

}  // namespace mdp
