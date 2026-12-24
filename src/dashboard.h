#pragma once

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <web/uvcpp_http_server.h>
#include <handle/uvcpp_timer.h>
#include <web/uvcpp_ws_server.h>

#include "auth.h"
#include "binlog_log.h"
#include "config.h"
#include "json.h"
#include "manual_analysis.h"
#include "proxy.h"
#include "session.h"

namespace mdp {

// A tiny local dashboard served from the proxy process. All state-changing
// routes require an admin session; the only unauthenticated endpoints are
// /healthz, /setup + /api/setup (first run only), and /login + /api/login.
class Dashboard {
 public:
  explicit Dashboard(ProxyContext* ctx);
  ~Dashboard();

  Dashboard(const Dashboard&) = delete;
  Dashboard& operator=(const Dashboard&) = delete;

  bool start(const Config& cfg, std::string* err);

  // Number of live admin sessions. Exposed for tests and status.
  std::size_t session_count();

 private:
  // --- response helpers ------------------------------------------------
  void send_json(uvcpp::uvcpp_http_response& resp, int status,
                 const std::string& body, const std::string& extra_headers);
  void send_html(uvcpp::uvcpp_http_response& resp, int status,
                 const std::string& body);
  void redirect(uvcpp::uvcpp_http_response& resp, const std::string& location);
  void unauthorized(uvcpp::uvcpp_http_response& resp, bool api);

  // --- auth helpers ----------------------------------------------------
  std::string cookie_token(uvcpp::uvcpp_http_request& req) const;
  bool session_ok(uvcpp::uvcpp_http_request& req, std::string* user);
  // Origin / Host check for state-changing requests. Returns "" when allowed,
  // otherwise the rejection reason for logging.
  std::string origin_rejection(uvcpp::uvcpp_http_request& req) const;
  // Reads and parses the JSON body. Fills *out and returns true, or answers
  // 400 and returns false.
  bool parse_body(uvcpp::uvcpp_http_request& req,
                  uvcpp::uvcpp_http_response& resp, JsonValue* out);

  // --- routes ----------------------------------------------------------
  void route_index(uvcpp::uvcpp_http_request& req,
                   uvcpp::uvcpp_http_response& resp);
  void route_setup_page(uvcpp::uvcpp_http_request& req,
                        uvcpp::uvcpp_http_response& resp);
  void route_setup(uvcpp::uvcpp_http_request& req,
                   uvcpp::uvcpp_http_response& resp);
  void route_login_page(uvcpp::uvcpp_http_request& req,
                        uvcpp::uvcpp_http_response& resp);
  void route_login(uvcpp::uvcpp_http_request& req,
                   uvcpp::uvcpp_http_response& resp);
  void route_logout(uvcpp::uvcpp_http_request& req,
                    uvcpp::uvcpp_http_response& resp);
  void route_healthz(uvcpp::uvcpp_http_request& req,
                     uvcpp::uvcpp_http_response& resp);
  void route_status(uvcpp::uvcpp_http_request& req,
                    uvcpp::uvcpp_http_response& resp);
  std::string build_status_json();
  std::string build_logs_json(int limit);
  void ws_start();
  void ws_broadcast();
  void ws_send_update(uvcpp::uvcpp_ws_connection* conn);
  void route_config_get(uvcpp::uvcpp_http_request& req,
                        uvcpp::uvcpp_http_response& resp);
  void route_config_put(uvcpp::uvcpp_http_request& req,
                        uvcpp::uvcpp_http_response& resp);
  void route_users_list(uvcpp::uvcpp_http_request& req,
                        uvcpp::uvcpp_http_response& resp);
  void route_users_add(uvcpp::uvcpp_http_request& req,
                       uvcpp::uvcpp_http_response& resp);
  void route_users_update(uvcpp::uvcpp_http_request& req,
                          uvcpp::uvcpp_http_response& resp);
  void route_users_delete(uvcpp::uvcpp_http_request& req,
                          uvcpp::uvcpp_http_response& resp);
  void route_db_test(uvcpp::uvcpp_http_request& req,
                     uvcpp::uvcpp_http_response& resp);
  void route_logs(uvcpp::uvcpp_http_request& req,
                  uvcpp::uvcpp_http_response& resp);
  void route_failure(uvcpp::uvcpp_http_request& req,
                     uvcpp::uvcpp_http_response& resp);
  void route_pause(uvcpp::uvcpp_http_request& req,
                   uvcpp::uvcpp_http_response& resp);
  void route_mirror_resume(uvcpp::uvcpp_http_request& req,
                           uvcpp::uvcpp_http_response& resp);
  void route_resume(uvcpp::uvcpp_http_request& req,
                    uvcpp::uvcpp_http_response& resp);
  int64_t ignore_pending_for_resume(std::string* cutoff_ts, std::string* err);
  void route_mismatch_continue(uvcpp::uvcpp_http_request& req,
                               uvcpp::uvcpp_http_response& resp);
  void route_mismatch_stop(uvcpp::uvcpp_http_request& req,
                           uvcpp::uvcpp_http_response& resp);
  void route_mirror_test(uvcpp::uvcpp_http_request& req,
                         uvcpp::uvcpp_http_response& resp);
  void route_replica_tables(uvcpp::uvcpp_http_request& req,
                            uvcpp::uvcpp_http_response& resp);
  void route_replica_states(uvcpp::uvcpp_http_request& req,
                            uvcpp::uvcpp_http_response& resp);
  void route_replica_table_detail(uvcpp::uvcpp_http_request& req,
                                  uvcpp::uvcpp_http_response& resp);
  void route_replica_export_sql(uvcpp::uvcpp_http_request& req,
                                uvcpp::uvcpp_http_response& resp);
  void persist_table_state(const std::string& kind,
                           const std::string& entry_json);
  void route_replica_recompare(uvcpp::uvcpp_http_request& req,
                               uvcpp::uvcpp_http_response& resp);
  void route_replica_compare_start(uvcpp::uvcpp_http_request& req,
                                   uvcpp::uvcpp_http_response& resp);
  void route_replica_compare_status(uvcpp::uvcpp_http_request& req,
                                    uvcpp::uvcpp_http_response& resp);
  void route_replica_compare_pause(uvcpp::uvcpp_http_request& req,
                                   uvcpp::uvcpp_http_response& resp);
  void route_replica_compare_stop(uvcpp::uvcpp_http_request& req,
                                  uvcpp::uvcpp_http_response& resp);
  void route_replica_diffsync_start(uvcpp::uvcpp_http_request& req,
                                    uvcpp::uvcpp_http_response& resp);
  void route_replica_retry_backlog(uvcpp::uvcpp_http_request& req,
                                   uvcpp::uvcpp_http_response& resp);
  void route_replica_retry_status(uvcpp::uvcpp_http_request& req,
                                  uvcpp::uvcpp_http_response& resp);
  void route_replica_pending(uvcpp::uvcpp_http_request& req,
                             uvcpp::uvcpp_http_response& resp);
  void route_replica_skip(uvcpp::uvcpp_http_request& req,
                          uvcpp::uvcpp_http_response& resp);
  void route_replica_resync(uvcpp::uvcpp_http_request& req,
                            uvcpp::uvcpp_http_response& resp);
  void route_replica_diffsync(uvcpp::uvcpp_http_request& req,
                              uvcpp::uvcpp_http_response& resp);
  void route_sql(uvcpp::uvcpp_http_request& req,
                 uvcpp::uvcpp_http_response& resp);
  void route_analysis(uvcpp::uvcpp_http_request& req,
                      uvcpp::uvcpp_http_response& resp);
  void route_analysis_compare(uvcpp::uvcpp_http_request& req,
                              uvcpp::uvcpp_http_response& resp);
  void route_analysis_compare_export(uvcpp::uvcpp_http_request& req,
                                     uvcpp::uvcpp_http_response& resp);
  void route_analysis_export(uvcpp::uvcpp_http_request& req,
                             uvcpp::uvcpp_http_response& resp);
  void route_analysis_timeseries(uvcpp::uvcpp_http_request& req,
                                 uvcpp::uvcpp_http_response& resp);
  void route_analysis_timeseries_samples(uvcpp::uvcpp_http_request& req,
                                         uvcpp::uvcpp_http_response& resp);
  void route_analysis_manual_start(uvcpp::uvcpp_http_request& req,
                                   uvcpp::uvcpp_http_response& resp);
  void route_analysis_manual_status(uvcpp::uvcpp_http_request& req,
                                    uvcpp::uvcpp_http_response& resp);
  void route_analysis_manual_runs(uvcpp::uvcpp_http_request& req,
                                  uvcpp::uvcpp_http_response& resp);
  void route_sql_export(uvcpp::uvcpp_http_request& req,
                        uvcpp::uvcpp_http_response& resp);
  void route_binlog_status(uvcpp::uvcpp_http_request& req,
                           uvcpp::uvcpp_http_response& resp);
  void route_binlog_logs(uvcpp::uvcpp_http_request& req,
                         uvcpp::uvcpp_http_response& resp,
                         bool csv);
  bool parse_binlog_log_filter(uvcpp::uvcpp_http_request& req,
                               BinlogLogFilter* filter, std::string* err);
  void route_binlog_start(uvcpp::uvcpp_http_request& req,
                          uvcpp::uvcpp_http_response& resp);
  void route_binlog_stop(uvcpp::uvcpp_http_request& req,
                         uvcpp::uvcpp_http_response& resp);
  void route_binlog_skip_error(uvcpp::uvcpp_http_request& req,
                               uvcpp::uvcpp_http_response& resp);
  void route_binlog_ignore(uvcpp::uvcpp_http_request& req,
                           uvcpp::uvcpp_http_response& resp);
  void route_binlog_clear_ignore(uvcpp::uvcpp_http_request& req,
                                 uvcpp::uvcpp_http_response& resp);
  void route_binlog_fetch_primary(uvcpp::uvcpp_http_request& req,
                                  uvcpp::uvcpp_http_response& resp);
  void route_binlog_config(uvcpp::uvcpp_http_request& req,
                           uvcpp::uvcpp_http_response& resp);

  // --- session store ----------------------------------------------------
  AuthStore* auth_;
  Config cfg_;
  ProxyContext* ctx_;
  SessionStore sessions_;
  uvcpp::uvcpp_http_server* server_ = nullptr;
  std::thread thread_;
  bool started_ = false;
  // The host the console was reached on, and the configured bind host. Used
  // by the Host-header check to reject cross-site requests.
  std::string bound_web_host_;
  int bound_web_port_ = 0;
  std::unique_ptr<uvcpp::uvcpp_ws_server> ws_server_;
  std::unique_ptr<uvcpp::uvcpp_timer> ws_timer_;
  bool ws_timer_active_ = false;
  std::vector<uvcpp::uvcpp_ws_connection*> ws_clients_;
  // Async replica comparison job state (single job at a time).
  std::mutex compare_mu_;
  std::atomic<bool> compare_paused_{false};
  std::atomic<bool> compare_cancel_{false};
  bool compare_active_ = false;
  std::string compare_phase_ = "idle";
  std::string compare_current_;
  int compare_total_ = 0;
  int compare_done_ = 0;
  std::vector<std::string> compare_entries_;
  std::string compare_final_body_;
  std::string compare_error_;
  std::string compare_kind_ = "compare";
  std::vector<std::string> compare_logs_;
  std::string build_compare_json();
  // Replay of writes recorded as skipped while the replica was locked.
  std::atomic<bool> backlog_retry_running_{false};
  std::mutex backlog_mu_;
  std::string backlog_message_;
  int backlog_replayed_ = 0;
  int backlog_reads_skipped_ = 0;
  int backlog_failed_ = 0;
  int64_t backlog_current_id_ = 0;
  std::string backlog_current_sql_;
  std::string backlog_current_kind_;
  std::string backlog_current_db_;
  uint64_t backlog_current_conn_ = 0;
  int64_t backlog_total_ = 0;
  int64_t backlog_remaining_ = 0;
  // Small in-memory analytics response cache; invalidated when MAX(sql_records.id)
  // changes or a TTL expires. The timeseries cache merges new rows incrementally.
  struct ResponseCacheEntry {
    int64_t max_id = 0;
    uint64_t built_ms = 0;
    std::string json;
  };
  struct TsAgg {
    uint64_t count = 0;
    long double sum_ms = 0;
    uint64_t max_ms = 0;
  };
  struct TsCacheEntry {
    int64_t max_id = 0;
    uint64_t built_ms = 0;
    bool primed = false;
    std::map<int64_t, std::map<std::string, TsAgg>> buckets;
    std::string json;
  };
  ManualAnalysis manual_;
  std::mutex analysis_cache_mu_;
  std::map<std::string, ResponseCacheEntry> response_cache_;
  std::map<std::string, TsCacheEntry> timeseries_cache_;
};

}  // namespace mdp
