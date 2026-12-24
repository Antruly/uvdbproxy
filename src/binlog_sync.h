#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "binlog_log.h"
#include "config.h"

namespace mdp {

struct BinlogSourceApplyRequest {
  std::string user;
  std::string password;
  bool keep_existing_password = false;
  std::string log_file;
  long long log_pos = 4;
  bool start = true;
  bool has_monitor_interval = false;
  int monitor_interval_ms = 2000;
  bool has_delay_alert = false;
  int delay_alert_s = 10;
};

struct BinlogSourceApplyResult {
  bool change_ok = false;
  bool started = false;
  bool replication_error = false;
  std::string error;          // sanitized, never contains password
  std::string gtid_mode;
  std::string io_error;
  std::string sql_error;
  int io_errno = 0;
  int sql_errno = 0;
};

// Background replication monitor + replica control for mode=binlog_test.
// Owns the persistent binlog-logs.sqlite3 store and a monitor thread. All
// primary/replica network work is serialized by op_mu_ so a control action
// never races a scheduled scan; snapshot reads use state_mu_ only.
class BinlogSync {
 public:
  explicit BinlogSync(const Config& initial_cfg);
  ~BinlogSync();

  BinlogSync(const BinlogSync&) = delete;
  BinlogSync& operator=(const BinlogSync&) = delete;

  bool init(std::string* err);
  void start();
  void stop();

  void update_config(const Config& cfg);
  Config config() const;

  BinlogLogStore* log_store() { return &log_store_; }
  const std::string& log_store_path() const { return log_store_.path(); }
  bool log_store_open() const { return log_store_.is_open(); }

  // Full snapshot JSON object (includes "ok":true and flat/nested fields).
  std::string snapshot_json() const;
  bool has_scan() const;

  // Control API results are complete JSON objects ({ok,...}).
  std::string start_sync();
  std::string stop_sync();
  std::string skip_error(int count);
  std::string ignore_same_error(bool enabled);
  std::string clear_ignore();
  std::string fetch_primary();
  // Applies CHANGE REPLICATION SOURCE TO on the replica; persists the source
  // fields to proxy.ini on success. Does not mutate ProxyContext's Config.
  std::string configure_source(const BinlogSourceApplyRequest& req,
                               Config* new_cfg_out);

  void refresh_now();

  // Pure-ish helper exposed for tests: validate/handle source config inputs.
  static bool validate_source_input(const std::string& user,
                                    const std::string& log_file,
                                    long long log_pos, std::string* err);

 private:
  struct IgnoreRule {
    bool enabled = false;
    std::string thread;
    int errno_code = 0;
    std::string signature;
    std::string raw_message;
    std::string created_ts;
  };

  struct Snapshot {
    bool has_scan = false;
    std::string scan_ts;
    uint64_t scan_ms = 0;
    std::string mode = "mirror_test";
    bool enabled = false;
    bool manual_stop = false;
    bool alert = false;
    std::string alert_level = "ok";  // ok|warn|error
    std::vector<std::string> alert_reasons;
    // primary
    bool primary_conn_ok = false;
    bool primary_binlog_ok = false;
    bool primary_ok = false;
    uint64_t primary_ms = 0;
    int primary_errno = 0;
    int primary_binlog_errno = 0;
    std::string primary_error;
    std::string primary_binlog_error;
    std::string primary_binlog_file;
    int64_t primary_binlog_pos = 0;
    std::string primary_binlog_pos_text;
    std::string primary_binlog_statement;
    // replica connection / channel
    bool replica_conn_ok = false;
    bool replica_ok = false;
    uint64_t replica_ms = 0;
    int replica_errno = 0;
    std::string replica_error;
    bool channel_found = false;
    std::string channel_name;
    std::string source_host;
    int source_port = 0;
    std::string source_user;
    std::string source_uuid;
    std::string source_log_file;
    int64_t read_source_log_pos = 0;
    std::string relay_source_log_file;
    int64_t exec_source_log_pos = 0;
    std::string io_running;
    std::string sql_running;
    std::string sql_running_state;
    bool io_ok = false;
    bool sql_ok = false;
    bool delay_known = false;
    int64_t delay_seconds = 0;
    int last_io_errno = 0;
    int last_sql_errno = 0;
    std::string last_io_error;
    std::string last_sql_error;
    std::string coordinator_sql_error;
    std::string worker_error;
    std::string worker_service_state;
    std::string failed_gtid;
    std::string auto_position;
    std::string gtid_mode;
    std::string executed_gtid_set;
    std::string retrieved_gtid_set;
    bool log_gap_known = false;
    int64_t log_gap_bytes = 0;
  };

  struct ReplicaStatus {
    bool ok = false;
    int errno_code = 0;
    std::string error;
    bool found = false;
    std::string channel_name;
    std::string source_host;
    int source_port = 0;
    std::string source_user;
    std::string source_uuid;
    std::string source_log_file;
    int64_t read_source_log_pos = 0;
    std::string relay_source_log_file;
    int64_t exec_source_log_pos = 0;
    std::string io_running;
    std::string sql_running;
    std::string sql_running_state;
    bool delay_known = false;
    int64_t delay_seconds = 0;
    int last_io_errno = 0;
    int last_sql_errno = 0;
    std::string last_io_error;
    std::string last_sql_error;
    std::string coordinator_sql_error;
    std::string worker_error;
    std::string worker_service_state;
    std::string failed_gtid;
    std::string auto_position;
    std::string source_uuid_status;
    std::string executed_gtid_set;
    std::string retrieved_gtid_set;
  };

  struct SkipOutcome {
    bool ok = false;
    bool skipped = false;
    int skipped_count = 0;
    int errno_code = 0;
    std::string error;
    std::string message;
    std::string method;  // gtid | skip_counter | none
    std::string gtid;
  };

  Config config_locked() const;
  void monitor_loop();
  void scan_locked(const Config& cfg, bool* auto_skip_match);
  void scan_replica_locked(const Config& cfg, Snapshot* s);
  void scan_primary_locked(const Config& cfg, Snapshot* s);
  void maybe_auto_skip_locked(const Config& cfg);
  SkipOutcome skip_error_locked(const Config& cfg, int count, bool automatic);
  BinlogSourceApplyResult apply_replication_source_locked(
      const Config& cfg, const std::string& user, const std::string& password,
      const std::string& log_file, long long log_pos, bool start);
  std::string snapshot_json_locked() const;
  std::string snapshot_to_json(const Snapshot& s, const Config& cfg,
                               const IgnoreRule& rule, int auto_total,
                               int auto_consecutive, bool auto_paused,
                               const std::string& pause_reason) const;
  std::string sanitize(const Config& cfg, std::string text) const;
  void append_log(const Config& cfg, BinlogLogRecord rec);
  void record_action_log(const Config& cfg, const std::string& kind,
                         const std::string& level, const std::string& thread,
                         int errno_code, const std::string& message,
                         const std::string& detail_json,
                         const Snapshot* snap);
  std::string resolve_config_path(const Config& cfg) const;

  BinlogLogStore log_store_;
  mutable std::mutex cfg_mu_;
  Config cfg_;
  std::thread monitor_thread_;
  std::atomic<bool> stop_{false};
  std::atomic<bool> started_{false};
  std::mutex wake_mu_;
  std::condition_variable wake_cv_;
  bool wake_ = false;

  mutable std::recursive_mutex op_mu_;
  mutable std::mutex state_mu_;
  Snapshot snapshot_;
  IgnoreRule ignore_rule_;
  int auto_skipped_total_ = 0;
  int auto_skip_consecutive_ = 0;
  bool auto_skip_paused_ = false;
  std::string auto_skip_pause_reason_;
  std::string pause_alert_logged_for_;
};

}  // namespace mdp
