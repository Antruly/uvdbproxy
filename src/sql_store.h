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
  std::string db;  // session current database when the statement ran
  int manual_skip = 0;  // 1 = operator marked this pending row skipped
  std::string tables;  // unit-separator joined table names (internal)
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
};

struct SqlQueryFilter {
  std::string kind;
  std::string status;
  // "" | "lt1" (<1s) | "1" | "2" | "3" | "4" | "5" | "10" (>=N s)
  std::string duration;
  // Same encoding as `duration`, but filters on replica_ms.
  std::string replica_duration;
  std::string q;  // substring match on SQL
  // "" (all) | "single" (0/1 table) | "multi" (>1 table)
  std::string table_scope;
  // Time window: today | 24h | 7d | 30d | 365d | all (empty = no time filter)
  std::string range;
  int limit = 50;
  int offset = 0;
};

struct SqlQueryPage {
  int64_t total = 0;
  int limit = 50;
  int offset = 0;
  std::vector<SqlRecordRow> records;
};

struct SqlAnalysis {
  uint64_t total = 0;
  // success, inconsistent, row_order, error
  uint64_t status_counts[5] = {0, 0, 0, 0, 0};
  // SELECT, UPDATE, INSERT, DELETE, DDL, OTHER
  uint64_t kind_counts[6] = {0, 0, 0, 0, 0, 0};
  uint64_t single_table = 0;
  uint64_t multi_table = 0;
  // <100ms, 100ms-1s, 1-5s, 5-10s, >=10s
  uint64_t duration_buckets[5] = {0, 0, 0, 0, 0};
  uint64_t p50_ms = 0;
  uint64_t p95_ms = 0;
  uint64_t max_ms = 0;
  std::vector<SqlRecordRow> top_slow;
  uint64_t dropped = 0;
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

  bool query(const SqlQueryFilter& filter, SqlQueryPage* out,
             std::string* err);
  bool analyze(const std::string& range, SqlAnalysis* out, std::string* err);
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
  // Masks quoted credentials after IDENTIFIED ... BY / PASSWORD = / PASSWORD(...).
  static std::string sanitize_sql(const std::string& sql);
  // Truncates without splitting a UTF-8 code point.
  static std::string truncate_utf8(const std::string& s, std::size_t max_bytes);

 private:
  void writer_loop();
  void write_batch(const std::vector<SqlRecord>& batch);
  bool ensure_schema(sqlite3* db, std::string* err);
  bool analyze_locked(const std::string& range, SqlAnalysis* out,
                      std::string* err);

  std::string path_;
  sqlite3* write_db_ = nullptr;
  sqlite3* read_db_ = nullptr;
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
  std::size_t max_queue_ = 10000;
};

}  // namespace mdp
