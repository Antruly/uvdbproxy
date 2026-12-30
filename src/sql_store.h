#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <sqlite3.h>

namespace mdp {

// One statement that passed through the proxy, as stored in sql-timing.sqlite3.
struct SqlRecord {
  std::string ts;  // ISO8601 UTC
  uint64_t connection_id = 0;
  std::string kind;  // SELECT/UPDATE/INSERT/DELETE/DDL/OTHER
  std::string sql;
  int table_count = 0;  // 0/1 single, >1 multi
  std::string status;   // success/inconsistent/row_order/error
  uint64_t mysql_ms = 0;
  uint64_t replica_ms = 0;
  uint64_t affected_rows = 0;
  std::string error;
  std::string replica_engine;
  // Which upstream actually returned the client result: "primary" or "replica"
  // (empty for older rows / unset).
  std::string served_by;
  // Configured read policy snapshot when the command started: primary/replica/race
  // (empty for older rows / non-read statements).
  std::string read_mode;
  std::string db;  // session current database when the statement ran
  int manual_skip = 0;  // 1 = operator marked this pending row skipped
  std::string tables;  // unit-separator joined table names (internal)
  // Replica execution attempt summary. replica_attempts is 0 when the
  // statement never reached the replica, 1 for a single attempt and 2 for
  // the once-only connection retry. replica_success_attempt is the 1-based
  // attempt number that returned a successful replica result (0 if none).
  // replica_first_error preserves the failure reason of attempt #1 when the
  // proxy retried and the second attempt succeeded (or also failed).
  int replica_attempts = 0;
  int replica_success_attempt = 0;
  std::string replica_first_error;
};

struct TableSyncState {
  std::string table;
  std::string state;  // unknown | consistent | inconsistent | synced | error | syncing
  std::string detail;
  std::string updated_ts;
  std::string payload;  // JSON snapshot from compare/diff sync
};

struct SqlRecordRow {
  int64_t id = 0;
  SqlRecord record;
  // Populated when group_sql is enabled: total rows in this SQL template
  // group and the normalized template fingerprint used to expand it.
  uint64_t group_count = 0;
  std::string group_key;
  uint64_t group_min_ms = 0;
  uint64_t group_max_ms = 0;
  uint64_t group_avg_ms = 0;
};

struct SqlQueryFilter {
  std::string kind;
  std::string status;
  // "" (all) | "primary" | "replica"
  std::string served_by;
  // "" | "lt1" (<1s) | "1" | "2" | "3" | "4" | "5" | "10" (>=N s)
  std::string duration;
  // Same encoding as `duration`, but filters on replica_ms.
  std::string replica_duration;
  std::string q;  // substring match on SQL
  // Exact SQL template fingerprint (used to expand a grouped row).
  std::string group_key;
  // Collapse rows with the same SQL template into one group row.
  bool group_sql = false;
  // "" (all) | "single" (0/1 table) | "multi" (>1 table)
  std::string table_scope;
  // Time window: today | yesterday | 24h | 7d | 30d | 365d | all
  // (empty = no time filter). today/yesterday use local-day boundaries.
  std::string range;
  // Optional local-server-timezone calendar day (YYYY-MM-DD). When set it
  // overrides `range` and selects [date 00:00, next day 00:00) local time.
  std::string date;
  // Optional explicit UTC time window [time_from_utc, time_to_utc); used by
  // day-compare and callers that already resolved local-day boundaries.
  std::string time_from_utc;
  std::string time_to_utc;
  // Latency filter. latency_side chooses mysql_ms (default / "primary") or
  // "replica" (replica_ms). latency_bucket is a symbolic tier such as
  // lt10ms, lt50ms, lt100ms, ms100_500, ms500_1s, ge100ms, ge500ms,
  // ge1000ms; min_ms/max_ms
  // are inclusive explicit bounds (0 = unset) applied to the same metric.
  std::string latency_side;
  std::string latency_bucket;
  uint64_t min_ms = 0;
  uint64_t max_ms = 0;
  int limit = 50;
  int offset = 0;
  // Analysis-only: per SQL-template row cap (0 = unlimited).
  int per_sql_limit = 0;
};

struct SqlQueryPage {
  int64_t total = 0;
  int limit = 50;
  int offset = 0;
  bool group_sql = false;
  std::vector<SqlRecordRow> records;
};

struct SqlAnalysis {
  uint64_t total = 0;
  uint64_t sum_ms = 0;
  // success, inconsistent, row_order, error, skipped, tolerated
  uint64_t status_counts[6] = {0, 0, 0, 0, 0, 0};
  // SELECT, UPDATE, INSERT, DELETE, DDL, OTHER
  uint64_t kind_counts[6] = {0, 0, 0, 0, 0, 0};
  uint64_t single_table = 0;
  uint64_t multi_table = 0;
  // Legacy 5 buckets: <100ms, 100ms-1s, 1-5s, 5-10s, >=10s
  uint64_t duration_buckets[5] = {0, 0, 0, 0, 0};
  // Fine buckets: <100ms, 100-500ms, 500ms-1s, 1-5s, 5-10s, >=10s
  uint64_t duration_buckets_fine[6] = {0, 0, 0, 0, 0, 0};
  uint64_t p50_ms = 0;
  uint64_t p95_ms = 0;
  uint64_t max_ms = 0;
  std::vector<SqlRecordRow> top_slow;
  uint64_t dropped = 0;
  // Replica-side basic analysis, same shape but measured with replica_ms.
  uint64_t replica_total = 0;
  uint64_t replica_sum_ms = 0;
  uint64_t replica_status_counts[6] = {0, 0, 0, 0, 0, 0};
  uint64_t replica_kind_counts[6] = {0, 0, 0, 0, 0, 0};
  uint64_t replica_single_table = 0;
  uint64_t replica_multi_table = 0;
  uint64_t replica_duration_buckets[5] = {0, 0, 0, 0, 0};
  uint64_t replica_duration_buckets_fine[6] = {0, 0, 0, 0, 0, 0};
  bool top_slow_estimated = false;
  bool replica_top_slow_estimated = false;
  uint64_t replica_p50_ms = 0;
  uint64_t replica_p95_ms = 0;
  uint64_t replica_max_ms = 0;
  std::vector<SqlRecordRow> replica_top_slow;
};

struct SqlCompareFilter {
  std::string range;
  // Optional local calendar day (YYYY-MM-DD); overrides `range` when set.
  std::string date;
  std::string kind;
  std::string status;
  std::string q;
  double min_pct = 0.0;
  uint64_t min_diff_ms = 0;
  uint64_t min_ms = 0;      // latency basis lower bound (0 = unset)
  uint64_t max_ms = 0;      // latency basis upper bound (0 = unset)
  std::string faster;       // "" | "primary" (primary faster) | "replica"
  std::string latency_basis;  // "slow" | "fast" | "primary" | "replica"
  int per_sql_limit = 0;      // 0 = unlimited; else max rows per SQL fingerprint
  bool group_sql = false;     // collapse matching rows into one row per fingerprint
  std::string group_key;      // expand exactly this fingerprint (with group_sql=false)
  std::vector<int64_t> ids;   // optional explicit record ids
  int limit = 100;
  int offset = 0;
};

struct SqlCompareRow {
  int64_t id = 0;
  SqlRecord record;
  uint64_t diff_ms = 0;
  uint64_t faster_ms = 0;
  uint64_t slower_ms = 0;
  double pct = 0.0;
  std::string faster_side;  // primary | replica
  // Populated when grouping is enabled.
  uint64_t group_count = 0;
  std::string group_key;
  uint64_t group_max_diff_ms = 0;
  double group_avg_diff_ms = 0.0;
};

struct SqlComparePage {
  int64_t total = 0;
  std::vector<SqlCompareRow> rows;
};

struct SqlTimeseriesFilter {
  std::string range;
  // Optional local calendar day (YYYY-MM-DD); overrides `range` when set.
  std::string date;
  std::vector<std::string> kinds;  // empty = all
  std::string status;              // "" or one/comma-separated statuses
  std::string q;
  std::string metric = "mysql_ms"; // mysql_ms | replica_ms | diff_ms
  bool id_mode = false;
  uint64_t bucket = 1;             // seconds (time mode) or id span
  uint64_t min_ms = 0;
  uint64_t max_ms = 0;
  // Optional time-axis zoom window (Unix seconds, inclusive) applied in
  // time mode in addition to `range`.
  int64_t from_sec = 0;
  int64_t to_sec = 0;
};

// Per-local-day aggregate used by GET /api/analysis/days.
struct SqlDaySummary {
  std::string date;
  uint64_t total = 0;
  uint64_t sum_ms = 0;
  uint64_t p50_ms = 0;
  uint64_t p95_ms = 0;
  uint64_t max_ms = 0;
  uint64_t replica_sum_ms = 0;
  uint64_t replica_p50_ms = 0;
  uint64_t replica_p95_ms = 0;
  uint64_t replica_max_ms = 0;
  uint64_t duration_buckets_fine[6] = {0, 0, 0, 0, 0, 0};
  uint64_t replica_duration_buckets_fine[6] = {0, 0, 0, 0, 0, 0};
  uint64_t status_counts[6] = {0, 0, 0, 0, 0, 0};
};

struct SqlTimeseriesAggRow {
  int64_t bucket = 0;
  std::string kind;
  uint64_t count = 0;
  double sum_ms = 0.0;
  uint64_t max_ms = 0;
};

// Rows selected for the analytics export bundle (full SQL retained).
struct SqlAnalysisExportRows {
  std::vector<SqlRecordRow> recent_records;
  std::vector<SqlRecordRow> replica_slowest;
  std::vector<SqlRecordRow> replica_slower_than_primary;
  std::vector<SqlRecordRow> problem_status;
  int64_t total_records = 0;
  int64_t total_replica_slowest = 0;
  int64_t total_replica_slower_than_primary = 0;
  int64_t total_problem_status = 0;
};

struct ManualSqlRun {
  int64_t id = 0;
  std::string ts;
  std::string mode;
  int64_t source_id = 0;
  std::string sql;
  bool read_only = false;
  bool confirmed_write = false;
  std::string db;
  bool primary_ok = false;
  uint64_t primary_ms = 0;
  bool replica_ok = false;
  uint64_t replica_ms = 0;
  bool rows_equal = false;
  std::string summary;
  std::string error;
  int primary_pid = 0;
  int replica_pid = 0;
  std::string result_json;
};

// SQLite-backed statement store. enqueue() never blocks on disk I/O: records
// go into a bounded in-memory queue drained by one background writer thread
// that batches inserts inside transactions. When the queue is full the oldest
// entry is dropped and the dropped counter is incremented.
class SqlStore {
 public:
  explicit SqlStore(std::size_t max_queue = 10000);
  ~SqlStore();

  SqlStore(const SqlStore&) = delete;
  SqlStore& operator=(const SqlStore&) = delete;

  bool open(const std::string& path, std::string* err);
  void close();
  bool is_open() const { return open_.load(); }

  void enqueue(SqlRecord rec);
  // Wait until all records enqueued so far have been flushed to SQLite.
  void flush();
  uint64_t dropped_count() const { return dropped_.load(); }
  // Largest rowid committed by this store's background writer (cheap atomic;
  // lets the dashboard detect new records without touching SQLite on the
  // HTTP event-loop thread).
  int64_t written_max_id() const { return written_max_id_.load(); }

  bool query(const SqlQueryFilter& filter, SqlQueryPage* out,
             std::string* err);
  bool analyze(const std::string& range, SqlAnalysis* out, std::string* err,
               int per_sql_limit = 0, bool group_sql = false);
  // One-pass-per-metric inclusive local-day summaries for [from_date,to_date].
  // Dates are "YYYY-MM-DD" in the server's local timezone; every date in the
  // range gets an entry (all-zero when there are no matching rows).
  bool analyze_days(const std::string& from_date, const std::string& to_date,
                    std::vector<SqlDaySummary>* out, std::string* err);
  bool analyze_filtered(const SqlQueryFilter& filter, SqlAnalysis* out,
                        std::string* err, int top_limit = 10,
                        bool include_top_slow = true);
  // Abort a heavy analysis query when its progress deadline expires. A value
  // <= 0 restores the default (8000 ms).
  void set_analysis_timeout_ms(int ms);
  int analysis_timeout_ms() const;
  // Ask an in-flight analysis on the dedicated analysis connection to abort
  // (used during orderly shutdown). The next analyze_filtered() call clears it.
  void cancel_analysis();
  int64_t max_record_id();
  // Resolve a public range name to UTC ISO bounds. today/yesterday yield both
  // lower (inclusive) and upper (exclusive) local-day bounds; rolling ranges
  // (24h/7d/30d/365d) yield only a lower bound; all/empty yields none.
  static bool time_range_bounds(const std::string& range, std::string* lower,
                                std::string* upper);
  // Local-server-timezone day boundaries shifted by day_offset from today.
  // Dates/labels are "YYYY-MM-DD"; bounds are UTC ISO strings (no suffix,
  // matching sql_records.ts lexicographic comparisons).
  static bool local_date_bounds_utc(int day_offset, std::string* lower,
                                    std::string* upper, std::string* date_out);
  static bool local_date_bounds_for_date(const std::string& date,
                                         std::string* lower,
                                         std::string* upper,
                                         std::string* date_out);
  // Parses a symbolic latency tier into inclusive min_ms/max_ms bounds
  // (0 means unset). Returns false for an unknown token.
  static bool parse_latency_bucket(const std::string& value, uint64_t* min_ms,
                                   uint64_t* max_ms);
  // Comparison rows where both primary and replica executed and timings are
  // positive. `after_id` is used by incremental UI caches.
  bool compare_query(const SqlCompareFilter& filter, int64_t after_id,
                     int max_rows, SqlComparePage* out, std::string* err);
  // Grouped latency aggregates (bucket,kind -> count/sum/max). `after_id`
  // supports incremental bucket updates; max_id is the snapshot upper bound.
  bool timeseries_query(const SqlTimeseriesFilter& filter, int64_t after_id,
                        std::vector<SqlTimeseriesAggRow>* out,
                        int64_t* max_id, std::string* err);
  bool timeseries_samples(const SqlTimeseriesFilter& filter, int64_t bucket,
                          int limit, std::vector<SqlRecordRow>* out,
                          std::string* err);
  // Selects the SQL records needed for the analysis export bundle: recent
  // records (capped), Wodenbase slowest, replica-slower-than-primary and
  // problem statuses (error/inconsistent/row_order/tolerated), plus totals
  // so the caller can report truncation.
  bool export_analysis_rows(const std::string& range, int record_limit,
                            int top_limit, SqlAnalysisExportRows* out,
                            std::string* err);
  bool export_analysis_rows_filtered(const SqlQueryFilter& filter,
                                     int record_limit, int top_limit,
                                     SqlAnalysisExportRows* out,
                                     std::string* err);
  // Separate manual execution/replay history table.
  bool insert_manual_run(ManualSqlRun* run, std::string* err);
  bool list_manual_runs(const std::string& range, int limit, int offset,
                        std::vector<ManualSqlRun>* out, int64_t* total,
                        std::string* err);
  // Same as list_manual_runs, but a non-empty local date (YYYY-MM-DD)
  // overrides `range` and selects that calendar day.
  bool list_manual_runs_dated(const std::string& range, const std::string& date,
                              int limit, int offset,
                              std::vector<ManualSqlRun>* out, int64_t* total,
                              std::string* err);
  bool get_manual_run(int64_t id, ManualSqlRun* out, std::string* err);
  // Backlog of statements that reached MySQL while the replica was locked or
  // failed. All statement kinds are included so replay can run in exact order:
  // SELECTs, writes, transaction control and OTHER statements.
  bool list_skipped(std::vector<SqlRecordRow>* out, std::string* err);
  // Cursor-paged variant for draining an arbitrarily large backlog.
  bool list_skipped_page(int64_t after_id, int limit,
                         std::vector<SqlRecordRow>* out, std::string* err);
  bool count_skipped(int64_t* count, std::string* err);
  // Mark one pending row as manually skipped. The row stays in SQL history
  // (status=skipped + a manual-skip note) but is excluded from pending lists,
  // counts and future retry passes.
  bool mark_manual_skip(int64_t id, bool* changed, std::string* err);
  bool is_manual_skip(int64_t id, bool* out, std::string* err);
  // Auto-skip a statement that carries no data semantics (e.g. unsupported SET
  // session setting): keep it in history as skipped, mark manual_skip=1 so it
  // never blocks pending/retry, and store the reason.
  bool mark_auto_skip(int64_t id, uint64_t replica_ms,
                      const std::string& reason, std::string* err);
  // 清除错误状态并继续：不修改历史 SQL 记录，只标记“当前时间点”为新的
  // 待执行/判断起点；起点之前的未执行 SQL 全部忽略，之后的新 SQL 才进入
  // 待执行列表、重试与追平判定。返回被忽略的旧待执行条数和标记时间。
  bool set_pending_cutoff_now(int64_t* ignored, std::string* cutoff_ts,
                              std::string* err);
  // Current pending/ignore cutoff timestamp (empty when never cleared).
  bool pending_cutoff(std::string* cutoff_ts, std::string* err);
  // First healthy start: create the judging marker only if absent; later
  // starts/restarts keep the existing marker until 忽略错误 updates it.
  bool ensure_pending_marker(std::string* cutoff_ts, bool* created,
                             std::string* err);
  bool update_record_outcome(int64_t id, const std::string& status,
                             uint64_t replica_ms, const std::string& error,
                             std::string* err);
  // Persistent per-table compare/sync status shown on the replica page.
  bool set_table_state(const std::string& table, const std::string& state,
                       const std::string& detail, const std::string& payload,
                       std::string* err);
  bool list_table_states(std::vector<TableSyncState>* out, std::string* err);

  static const std::size_t kMaxSqlBytes = 65536;
  static const std::size_t kMaxErrorBytes = 1024;

  static std::string classify_kind(const std::string& sql);
  static int count_tables(const std::string& sql);
  static std::vector<std::string> table_names(const std::string& sql);
  // Normalizes a statement into a SQL-template fingerprint (literals -> ?,
  // whitespace/comments collapsed, keywords/identifiers lower-cased) so the
  // analytics UI can cap repeated statements with different query values.
  static std::string sql_fingerprint(const std::string& sql);
  // Masks quoted credentials after IDENTIFIED ... BY / PASSWORD = / PASSWORD(...).
  static std::string sanitize_sql(const std::string& sql);
  // Truncates without splitting a UTF-8 code point.
  static std::string truncate_utf8(const std::string& s, std::size_t max_bytes);

 private:
  void writer_loop();
  void write_batch(const std::vector<SqlRecord>& batch);
  bool ensure_schema(sqlite3* db, std::string* err);
  bool analyze_locked(sqlite3* db, const SqlQueryFilter& filter,
                      SqlAnalysis* out, std::string* err, int top_limit,
                      bool include_top_slow, int timeout_ms);

  std::string path_;
  sqlite3* write_db_ = nullptr;
  sqlite3* read_db_ = nullptr;
  // Dedicated read connection for heavy analysis so /api/sql list queries
  // (read_db_/read_mu_) are not blocked behind a multi-second analysis scan.
  sqlite3* analysis_db_ = nullptr;
  std::mutex analysis_mu_;
  std::atomic<int> analysis_timeout_ms_{8000};
  std::atomic<bool> analysis_cancel_{false};
  std::mutex read_mu_;
  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<SqlRecord> queue_;
  std::thread writer_;
  bool stop_ = false;
  std::atomic<bool> open_{false};
  std::atomic<uint64_t> dropped_{0};
  std::atomic<uint64_t> enqueued_{0};
  std::atomic<uint64_t> written_{0};
  std::atomic<int64_t> written_max_id_{0};
  std::size_t max_queue_ = 10000;
};

}  // namespace mdp
