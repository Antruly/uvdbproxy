#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <set>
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
  // Stop the background analysis worker (joined; safe to call more than once)
  // before the SQLite store is closed at process shutdown.
  void shutdown();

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
  void route_analysis_day_compare(uvcpp::uvcpp_http_request& req,
                                  uvcpp::uvcpp_http_response& resp);
  void route_analysis_days(uvcpp::uvcpp_http_request& req,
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
  // Background single-worker analytics jobs + stale-while-revalidate snapshots.
  // HTTP handlers never run heavy analytics on the libuv event-loop thread:
  // they enqueue a single-flight job, wait briefly for a cold result, and
  // otherwise return a loading/empty skeleton or a stale snapshot while the
  // worker refreshes in the background.
  enum class BgJobType {
    kAnalysis, kCompare, kDayCompare, kDays, kSqlList, kTimeseries
  };
  struct BgJob {
    BgJobType type = BgJobType::kAnalysis;
    std::string key;
    std::string range;
    SqlQueryFilter filter;
    int top_limit = 10;
    SqlCompareFilter compare_filter;
    std::string target_date;
    std::string baseline_date;
    std::string from_date;
    std::string to_date;
    SqlTimeseriesFilter ts_filter;
    bool ts_id_mode = false;
    std::string ts_inner_key;
  };
  struct BgSnapshot {
    bool valid = false;
    std::string payload;
    uint64_t built_ms = 0;
    std::string as_of;
    int64_t as_of_id = 0;
    std::string last_error;
  };
  struct BgJobError {
    std::string error;
    uint64_t at_ms = 0;
  };
  struct BgFetchResult {
    int status = 200;
    std::string body;
    bool ready = false;
    bool refreshing = false;
    bool stale = false;
  };
  void analysis_worker_loop();
  bool enqueue_bg_job_locked(const BgJob& job, uint64_t now_ms);
  BgFetchResult fetch_bg_result(const BgJob& job, bool force_refresh,
                                uint64_t cold_wait_ms);
  std::string decorate_meta(const std::string& payload, bool ready,
                            bool loading, bool stale, bool refreshing,
                            bool cache_hit, const std::string& as_of,
                            int64_t as_of_id, uint64_t age_ms,
                            const std::string& last_error,
                            bool include_cache_hit) const;
  std::string run_bg_job(const BgJob& job, std::string* error,
                         int64_t* max_id, std::string* as_of);
  std::thread analysis_worker_;
  std::mutex bg_mu_;
  std::condition_variable bg_cv_;
  std::deque<BgJob> bg_queue_;
  std::set<std::string> bg_inflight_;
  std::map<std::string, BgSnapshot> bg_snapshots_;
  std::size_t bg_snapshot_bytes_ = 0;
  std::map<std::string, BgJobError> bg_errors_;
  std::atomic<bool> bg_stop_{false};
  bool bg_started_ = false;
  bool bg_running_ = false;
  uint64_t bg_refresh_ms_ = 5000;
  uint64_t bg_cold_wait_ms_ = 80;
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
