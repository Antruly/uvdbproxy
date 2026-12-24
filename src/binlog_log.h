#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace mdp {

// Normalizes a replication error message for matching repeated errors of the
// same class: trims/collapses whitespace and replaces quoted strings, numbers
// and 0x hex literals with "?" so changing row ids / GTIDs / positions collapse
// to the same signature.
std::string normalize_binlog_error_message(const std::string& raw);
std::string binlog_error_signature(const std::string& thread, int errno_code,
                                   const std::string& raw);

// Replication GTID helpers. A failed GTID is "<uuid>:<sequence>" (UUID with
// 8-4-4-4-12 hex digits). first_missing_gtid compares a retrieved GTID set
// with an executed set and returns the first unapplied "<uuid>:<seq>".
bool valid_binlog_gtid(const std::string& gtid);
std::string extract_gtid_from_text(const std::string& text);
std::string first_missing_gtid(const std::string& retrieved,
                               const std::string& executed);

struct BinlogLogRecord {
  std::string ts;
  std::string level = "info";   // info | warn | error
  std::string kind = "monitor"; // monitor|alert|recovery|action|connection|replication|config
  std::string thread;           // primary | replica | sql | io | control
  int errno_code = 0;
  std::string message;
  std::string detail_json = "{}";
  std::string binlog_file;
  int64_t binlog_pos = 0;
  std::string source_log_file;
  int64_t source_log_pos = 0;
  int64_t exec_log_pos = 0;
  bool has_delay = false;
  int64_t delay_seconds = 0;
};

struct BinlogLogFilter {
  std::string range = "today";  // today|24h|7d|30d|365d|all
  std::string level;
  std::string kind;
  std::string thread;
  bool has_errno = false;
  int errno_code = 0;
  std::string q;
  int page = 1;
  int page_size = 50;
  int limit_override = 0;  // export: cap rows, 0 = page_size
};

struct BinlogLogRow {
  int64_t id = 0;
  BinlogLogRecord record;
};

struct BinlogLogPage {
  int64_t total = 0;
  int page = 1;
  int page_size = 50;
  std::vector<BinlogLogRow> records;
};

std::string binlog_log_record_to_json(const BinlogLogRow& row);

// Persistent binlog synchronization log (binlog-logs.sqlite3). Monitor and
// control threads append through a bounded non-blocking queue; a single
// writer thread commits batches with WAL so neither the proxy loop nor an
// HTTP request blocks on disk. Failures/actions are never dropped by retention
// pruning (only old info-level monitor scan rows are capped).
class BinlogLogStore {
 public:
  BinlogLogStore();
  ~BinlogLogStore();

  BinlogLogStore(const BinlogLogStore&) = delete;
  BinlogLogStore& operator=(const BinlogLogStore&) = delete;

  bool open(const std::string& path, std::string* err);
  void close();
  bool is_open() const { return open_.load(); }
  const std::string& path() const { return path_; }

  void append(const BinlogLogRecord& rec);
  void flush();
  uint64_t dropped() const { return dropped_.load(); }

  bool query(const BinlogLogFilter& filter, BinlogLogPage* out,
             std::string* err);

 private:
  void writer_loop();
  void write_batch(const std::vector<BinlogLogRecord>& batch);
  void prune_locked(void* db);

  std::atomic<bool> open_{false};
  std::string path_;
  void* db_ = nullptr;
  std::thread writer_;
  std::mutex mu_;
  std::condition_variable cv_;
  std::condition_variable done_cv_;
  std::deque<BinlogLogRecord> queue_;
  bool stop_ = false;
  uint64_t enqueued_ = 0;
  uint64_t written_ = 0;
  std::atomic<uint64_t> dropped_{0};
};

}  // namespace mdp
