#include "binlog_log.h"

#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <set>
#include <sstream>

#include "compare.h"  // iso8601_now, json_quote
#include "fsutil.h"
#include "json.h"

namespace mdp {
namespace {

const std::size_t kMaxLogMessageBytes = 8192;
const std::size_t kMaxDetailBytes = 65536;
const std::size_t kQueueCap = 8192;

std::string trim_copy(const std::string& s) {
  std::size_t b = 0;
  while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  std::size_t e = s.size();
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return s.substr(b, e - b);
}

bool exec_sql(sqlite3* db, const char* sql, std::string* err = nullptr) {
  char* msg = nullptr;
  const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &msg);
  if (rc != SQLITE_OK) {
    if (err != nullptr) *err = msg != nullptr ? msg : sqlite3_errmsg(db);
    if (msg != nullptr) sqlite3_free(msg);
    return false;
  }
  return true;
}

std::string utc_prefix(std::time_t secs) {
  std::tm tm_utc{};
#ifdef _WIN32
  gmtime_s(&tm_utc, &secs);
#else
  gmtime_r(&secs, &tm_utc);
#endif
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d",
                tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec);
  return std::string(buf);
}

// Same local-midnight semantics as sql_records: `today` starts at 00:00 in the
// server's local timezone, converted to the UTC ISO prefix used by ts.
std::string local_day_start_utc() {
  const std::time_t now = std::time(nullptr);
  std::tm local{};
#ifdef _WIN32
  localtime_s(&local, &now);
#else
  localtime_r(&now, &local);
#endif
  local.tm_hour = 0;
  local.tm_min = 0;
  local.tm_sec = 0;
  local.tm_isdst = -1;
  const std::time_t start = std::mktime(&local);
  if (start == static_cast<std::time_t>(-1)) {
    return utc_prefix(now).substr(0, 10) + "T00:00:00";
  }
  return utc_prefix(start);
}

bool time_range_bound(const std::string& range, std::string* bound) {
  bound->clear();
  if (range.empty() || range == "all") return false;
  const std::time_t now = std::time(nullptr);
  if (range == "today") {
    *bound = local_day_start_utc();
  } else if (range == "24h") {
    *bound = utc_prefix(now - 86400);
  } else if (range == "7d") {
    *bound = utc_prefix(now - 7 * 86400);
  } else if (range == "30d") {
    *bound = utc_prefix(now - 30 * 86400);
  } else if (range == "365d") {
    *bound = utc_prefix(now - 365 * 86400);
  } else {
    return false;
  }
  return true;
}

std::string truncate_utf8_simple(std::string s, std::size_t max_bytes) {
  if (s.size() <= max_bytes) return s;
  s.resize(max_bytes);
  // Avoid leaving a decomposed multi-byte sequence at the end.
  while (!s.empty() &&
         (static_cast<unsigned char>(s.back()) & 0xC0) == 0x80) {
    s.pop_back();
  }
  if (!s.empty() && (static_cast<unsigned char>(s.back()) & 0x80) != 0) {
    s.pop_back();
  }
  return s;
}

bool is_hex_digit(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
         (c >= 'A' && c <= 'F');
}

bool is_uuid_at(const std::string& s, std::size_t pos) {
  if (pos + 36 > s.size()) return false;
  for (std::size_t i = 0; i < 36; ++i) {
    const char c = s[pos + i];
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (c != '-') return false;
    } else if (!is_hex_digit(c)) {
      return false;
    }
  }
  return true;
}

bool normalize_uuid(const std::string& s, std::string* out) {
  if (s.size() != 36 || !is_uuid_at(s, 0)) return false;
  *out = s;
  for (char& c : *out) {
    if (c >= 'A' && c <= 'F') c = static_cast<char>(c - 'A' + 'a');
  }
  return true;
}

using Interval = std::pair<uint64_t, uint64_t>;

bool parse_gtid_set(const std::string& set,
                    std::map<std::string, std::vector<Interval>>* out) {
  out->clear();
  std::size_t pos = 0;
  const std::string trimmed = trim_copy(set);
  if (trimmed.empty()) return true;
  while (pos <= trimmed.size()) {
    std::size_t comma = trimmed.find(',', pos);
    if (comma == std::string::npos) comma = trimmed.size();
    const std::string part = trim_copy(trimmed.substr(pos, comma - pos));
    if (!part.empty()) {
      std::size_t colon = part.find(':');
      if (colon == std::string::npos) return false;
      std::string uuid;
      if (!normalize_uuid(part.substr(0, colon), &uuid)) return false;
      auto& ivs = (*out)[uuid];
      std::size_t ip = colon + 1;
      while (ip <= part.size()) {
        std::size_t nxt = part.find(':', ip);
        if (nxt == std::string::npos) nxt = part.size();
        const std::string iv_text = trim_copy(part.substr(ip, nxt - ip));
        if (!iv_text.empty()) {
          uint64_t lo = 0, hi = 0;
          const std::size_t dash = iv_text.find('-');
          const std::string a =
              dash == std::string::npos ? iv_text : iv_text.substr(0, dash);
          const std::string b = dash == std::string::npos
                                    ? iv_text
                                    : iv_text.substr(dash + 1);
          if (a.empty() || b.empty()) return false;
          for (char c : a) {
            if (!std::isdigit(static_cast<unsigned char>(c))) return false;
          }
          for (char c : b) {
            if (!std::isdigit(static_cast<unsigned char>(c))) return false;
          }
          lo = std::strtoull(a.c_str(), nullptr, 10);
          hi = std::strtoull(b.c_str(), nullptr, 10);
          if (lo == 0 || hi < lo) return false;
          ivs.emplace_back(lo, hi);
        }
        if (nxt == part.size()) break;
        ip = nxt + 1;
      }
    }
    if (comma == trimmed.size()) break;
    pos = comma + 1;
  }
  return true;
}

void merge_intervals(std::vector<Interval>* ivs) {
  if (ivs->empty()) return;
  std::sort(ivs->begin(), ivs->end());
  std::vector<Interval> merged;
  for (const auto& iv : *ivs) {
    if (merged.empty() || iv.first > merged.back().second + 1) {
      merged.push_back(iv);
    } else if (iv.second > merged.back().second) {
      merged.back().second = iv.second;
    }
  }
  *ivs = merged;
}

void bind_text(sqlite3_stmt* st, int idx, const std::string& v) {
  sqlite3_bind_text(st, idx, v.c_str(), static_cast<int>(v.size()),
                    SQLITE_TRANSIENT);
}

std::string column_text(sqlite3_stmt* st, int col) {
  const unsigned char* t = sqlite3_column_text(st, col);
  if (t == nullptr) return "";
  return std::string(reinterpret_cast<const char*>(t),
                     static_cast<std::size_t>(sqlite3_column_bytes(st, col)));
}

}  // namespace

std::string normalize_binlog_error_message(const std::string& raw) {
  std::string out;
  out.reserve(raw.size());
  const std::size_t n = raw.size();
  std::size_t i = 0;
  auto append_space = [&out]() {
    if (!out.empty() && out.back() != ' ') out.push_back(' ');
  };
  while (i < n) {
    const char c = raw[i];
    if (c == '\'' || c == '"') {
      const char quote = c;
      out.push_back(quote);
      out.push_back('?');
      out.push_back(quote);
      ++i;
      while (i < n) {
        if (raw[i] == '\\' && i + 1 < n && quote == '\'') {
          i += 2;
          continue;
        }
        if (raw[i] == quote) {
          if (i + 1 < n && raw[i + 1] == quote) {
            i += 2;
            continue;
          }
          ++i;
          break;
        }
        ++i;
      }
      continue;
    }
    if (c == '0' && i + 2 < n && (raw[i + 1] == 'x' || raw[i + 1] == 'X') &&
        is_hex_digit(raw[i + 2])) {
      i += 2;
      while (i < n && is_hex_digit(raw[i])) ++i;
      out.push_back('?');
      continue;
    }
    if (std::isdigit(static_cast<unsigned char>(c))) {
      while (i < n) {
        if (std::isdigit(static_cast<unsigned char>(raw[i]))) {
          ++i;
        } else if (raw[i] == '.' && i + 1 < n &&
                   std::isdigit(static_cast<unsigned char>(raw[i + 1]))) {
          ++i;
        } else {
          break;
        }
      }
      out.push_back('?');
      continue;
    }
    if (std::isspace(static_cast<unsigned char>(c))) {
      append_space();
      ++i;
      continue;
    }
    out.push_back(c);
    ++i;
  }
  return trim_copy(out);
}

std::string binlog_error_signature(const std::string& thread, int errno_code,
                                   const std::string& raw) {
  std::string th = trim_copy(thread);
  return th + "|" + std::to_string(errno_code) + "|" +
         normalize_binlog_error_message(raw);
}

bool valid_binlog_gtid(const std::string& gtid) {
  const std::string s = trim_copy(gtid);
  const std::size_t colon = s.find(':');
  if (colon == std::string::npos) return false;
  std::string uuid;
  if (!normalize_uuid(s.substr(0, colon), &uuid)) return false;
  const std::string seq = s.substr(colon + 1);
  if (seq.empty()) return false;
  for (char c : seq) {
    if (!std::isdigit(static_cast<unsigned char>(c))) return false;
  }
  errno = 0;
  char* end = nullptr;
  const unsigned long long v = std::strtoull(seq.c_str(), &end, 10);
  return errno == 0 && end != seq.c_str() && *end == '\0' && v > 0;
}

std::string extract_gtid_from_text(const std::string& text) {
  for (std::size_t i = 0; i + 38 <= text.size(); ++i) {
    if (!is_uuid_at(text, i)) continue;
    if (text[i + 36] != ':') continue;
    std::size_t j = i + 37;
    if (j >= text.size() || !std::isdigit(static_cast<unsigned char>(text[j]))) {
      continue;
    }
    while (j < text.size() &&
           std::isdigit(static_cast<unsigned char>(text[j]))) {
      ++j;
    }
    const std::string candidate = text.substr(i, j - i);
    if (valid_binlog_gtid(candidate)) return candidate;
  }
  return "";
}

std::string first_missing_gtid(const std::string& retrieved,
                               const std::string& executed) {
  std::map<std::string, std::vector<Interval>> ret;
  std::map<std::string, std::vector<Interval>> exe;
  if (!parse_gtid_set(retrieved, &ret)) return "";
  if (!parse_gtid_set(executed, &exe)) return "";
  // Use a stable UUID order (retrieved set iteration is sorted).
  for (auto& kv : ret) {
    auto& r_ivs = kv.second;
    auto& e_ivs = exe[kv.first];
    merge_intervals(&r_ivs);
    merge_intervals(&e_ivs);
    for (const auto& riv : r_ivs) {
      uint64_t cur = riv.first;
      for (const auto& eiv : e_ivs) {
        if (eiv.second < cur) continue;
        if (eiv.first > riv.second) break;
        if (eiv.first > cur) break;
        if (eiv.second >= cur) {
          if (eiv.second == UINT64_MAX) {
            cur = UINT64_MAX;
            break;
          }
          cur = eiv.second + 1;
          if (cur > riv.second) break;
        }
      }
      if (cur <= riv.second) {
        return kv.first + ":" + std::to_string(cur);
      }
    }
  }
  return "";
}

std::string binlog_log_record_to_json(const BinlogLogRow& row) {
  const BinlogLogRecord& r = row.record;
  std::ostringstream os;
  os << "{\"id\":" << row.id << ",\"ts\":" << json_quote(r.ts)
     << ",\"level\":" << json_quote(r.level)
     << ",\"kind\":" << json_quote(r.kind)
     << ",\"thread\":" << json_quote(r.thread)
     << ",\"errno\":" << r.errno_code
     << ",\"message\":" << json_quote(r.message)
     << ",\"detail_json\":" << json_quote(r.detail_json);
  const std::string trimmed_detail = trim_copy(r.detail_json);
  JsonValue parsed_detail;
  std::string detail_err;
  if (!trimmed_detail.empty() &&
      json_parse(trimmed_detail, &parsed_detail, &detail_err)) {
    os << ",\"detail\":" << trimmed_detail;
  } else {
    os << ",\"detail\":null";
  }
  os << ",\"binlog_file\":" << json_quote(r.binlog_file)
     << ",\"binlog_pos\":" << r.binlog_pos
     << ",\"source_log_file\":" << json_quote(r.source_log_file)
     << ",\"source_log_pos\":" << r.source_log_pos
     << ",\"exec_log_pos\":" << r.exec_log_pos;
  if (r.has_delay) {
    os << ",\"delay_seconds\":" << r.delay_seconds;
  } else {
    os << ",\"delay_seconds\":null";
  }
  os << "}";
  return os.str();
}

BinlogLogStore::BinlogLogStore() = default;
BinlogLogStore::~BinlogLogStore() { close(); }

bool BinlogLogStore::open(const std::string& path, std::string* err) {
  if (open_.load()) return true;
  sqlite3* db = nullptr;
  const int rc = sqlite3_open_v2(
      path.c_str(), &db,
      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
      nullptr);
  if (rc != SQLITE_OK) {
    if (err != nullptr) {
      *err = db != nullptr ? sqlite3_errmsg(db) : "sqlite3_open_v2 failed";
    }
    if (db != nullptr) sqlite3_close(db);
    return false;
  }
  sqlite3_busy_timeout(db, 3000);
#ifndef _WIN32
  std::string mode_err;
  set_file_mode(path, 0600, &mode_err);
#endif
  exec_sql(db, "PRAGMA journal_mode=WAL");
  exec_sql(db, "PRAGMA synchronous=NORMAL");
  const char* schema =
      "CREATE TABLE IF NOT EXISTS binlog_logs ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT,"
      "ts TEXT NOT NULL,"
      "level TEXT NOT NULL,"
      "kind TEXT NOT NULL,"
      "thread TEXT NOT NULL DEFAULT '',"
      "errno INTEGER NOT NULL DEFAULT 0,"
      "message TEXT NOT NULL DEFAULT '',"
      "detail_json TEXT NOT NULL DEFAULT '{}',"
      "binlog_file TEXT NOT NULL DEFAULT '',"
      "binlog_pos INTEGER NOT NULL DEFAULT 0,"
      "source_log_file TEXT NOT NULL DEFAULT '',"
      "source_log_pos INTEGER NOT NULL DEFAULT 0,"
      "exec_log_pos INTEGER NOT NULL DEFAULT 0,"
      "delay_seconds INTEGER"
      ");"
      "CREATE INDEX IF NOT EXISTS idx_binlog_logs_ts ON binlog_logs(ts);"
      "CREATE INDEX IF NOT EXISTS idx_binlog_logs_level ON binlog_logs(level);"
      "CREATE INDEX IF NOT EXISTS idx_binlog_logs_kind ON binlog_logs(kind);"
      "CREATE INDEX IF NOT EXISTS idx_binlog_logs_errno ON binlog_logs(errno);"
      "CREATE INDEX IF NOT EXISTS idx_binlog_logs_thread ON binlog_logs(thread);"
      "CREATE INDEX IF NOT EXISTS idx_binlog_logs_kind_ts "
      "ON binlog_logs(kind, ts);";
  std::string schema_err;
  if (!exec_sql(db, schema, &schema_err)) {
    if (err != nullptr) *err = schema_err;
    sqlite3_close(db);
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(mu_);
    stop_ = false;
    enqueued_ = 0;
    written_ = 0;
    queue_.clear();
  }
  path_ = path;
  db_ = db;
  open_.store(true);
  writer_ = std::thread([this]() { writer_loop(); });
  return true;
}

void BinlogLogStore::close() {
  if (!open_.exchange(false)) return;
  {
    std::lock_guard<std::mutex> lock(mu_);
    stop_ = true;
  }
  cv_.notify_all();
  if (writer_.joinable()) writer_.join();
  sqlite3* db = static_cast<sqlite3*>(db_);
  db_ = nullptr;
  if (db != nullptr) sqlite3_close(db);
}

void BinlogLogStore::append(const BinlogLogRecord& rec) {
  if (!open_.load()) return;
  BinlogLogRecord r = rec;
  if (r.ts.empty()) r.ts = iso8601_now();
  if (r.message.size() > kMaxLogMessageBytes) {
    r.message = truncate_utf8_simple(r.message, kMaxLogMessageBytes);
  }
  if (r.detail_json.size() > kMaxDetailBytes) {
    r.detail_json = truncate_utf8_simple(r.detail_json, kMaxDetailBytes);
  }
  bool notify = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (queue_.size() >= kQueueCap) {
      // Keep failure evidence: evict the oldest info-level monitor row first.
      bool evicted = false;
      for (auto it = queue_.begin(); it != queue_.end(); ++it) {
        if (it->kind == "monitor" && it->level == "info") {
          queue_.erase(it);
          dropped_.fetch_add(1);
          evicted = true;
          break;
        }
      }
      if (!evicted) {
        if (r.kind == "monitor" && r.level == "info") {
          dropped_.fetch_add(1);
          return;
        }
        queue_.pop_front();
        dropped_.fetch_add(1);
      }
    }
    queue_.push_back(std::move(r));
    ++enqueued_;
    notify = true;
  }
  if (notify) cv_.notify_one();
}

void BinlogLogStore::flush() {
  if (!open_.load()) return;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(3);
  std::unique_lock<std::mutex> lock(mu_);
  done_cv_.wait_until(lock, deadline,
                      [this]() { return written_ >= enqueued_; });
}

void BinlogLogStore::writer_loop() {
  while (true) {
    std::vector<BinlogLogRecord> batch;
    {
      std::unique_lock<std::mutex> lock(mu_);
      cv_.wait(lock, [this]() { return stop_ || !queue_.empty(); });
      if (stop_ && queue_.empty()) break;
      while (!queue_.empty() && batch.size() < 128) {
        batch.push_back(std::move(queue_.front()));
        queue_.pop_front();
      }
    }
    if (!batch.empty()) write_batch(batch);
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (stop_ && queue_.empty()) break;
    }
  }
  // Drain anything queued while stop was being set.
  for (;;) {
    std::vector<BinlogLogRecord> batch;
    {
      std::lock_guard<std::mutex> lock(mu_);
      while (!queue_.empty() && batch.size() < 128) {
        batch.push_back(std::move(queue_.front()));
        queue_.pop_front();
      }
      if (batch.empty()) break;
    }
    write_batch(batch);
  }
}

void BinlogLogStore::write_batch(const std::vector<BinlogLogRecord>& batch) {
  sqlite3* db = static_cast<sqlite3*>(db_);
  if (db == nullptr || batch.empty()) return;
  std::string err;
  if (!exec_sql(db, "BEGIN IMMEDIATE", &err)) {
    dropped_.fetch_add(batch.size());
  } else {
    static const char* kInsert =
        "INSERT INTO binlog_logs (ts, level, kind, thread, errno, message, "
        "detail_json, binlog_file, binlog_pos, source_log_file, "
        "source_log_pos, exec_log_pos, delay_seconds) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)";
    sqlite3_stmt* st = nullptr;
    bool ok = sqlite3_prepare_v2(db, kInsert, -1, &st, nullptr) == SQLITE_OK;
    if (ok) {
      for (const BinlogLogRecord& r : batch) {
        sqlite3_reset(st);
        sqlite3_clear_bindings(st);
        bind_text(st, 1, r.ts);
        bind_text(st, 2, r.level);
        bind_text(st, 3, r.kind);
        bind_text(st, 4, r.thread);
        sqlite3_bind_int(st, 5, r.errno_code);
        bind_text(st, 6, r.message);
        bind_text(st, 7, r.detail_json);
        bind_text(st, 8, r.binlog_file);
        sqlite3_bind_int64(st, 9, static_cast<sqlite3_int64>(r.binlog_pos));
        bind_text(st, 10, r.source_log_file);
        sqlite3_bind_int64(st, 11, static_cast<sqlite3_int64>(r.source_log_pos));
        sqlite3_bind_int64(st, 12, static_cast<sqlite3_int64>(r.exec_log_pos));
        if (r.has_delay) {
          sqlite3_bind_int64(st, 13, static_cast<sqlite3_int64>(r.delay_seconds));
        } else {
          sqlite3_bind_null(st, 13);
        }
        if (sqlite3_step(st) != SQLITE_DONE) {
          ok = false;
          break;
        }
      }
      sqlite3_finalize(st);
    }
    if (ok) {
      exec_sql(db, "COMMIT", &err);
    } else {
      exec_sql(db, "ROLLBACK");
      dropped_.fetch_add(batch.size());
    }
  }
  static uint64_t writes_since_prune = 0;
  writes_since_prune += batch.size();
  if (writes_since_prune >= 512) {
    writes_since_prune = 0;
    prune_locked(db);
  }
  {
    std::lock_guard<std::mutex> lock(mu_);
    written_ += batch.size();
  }
  done_cv_.notify_all();
}

void BinlogLogStore::prune_locked(void* db_ptr) {
  sqlite3* db = static_cast<sqlite3*>(db_ptr);
  if (db == nullptr) return;
  // Retention: keep all monitor info rows for 30 days and cap them at 200k
  // rows; error/warn/action/config/alert rows are never pruned.
  const std::time_t cutoff = std::time(nullptr) - 30 * 86400;
  const std::string cutoff_iso = utc_prefix(cutoff);
  sqlite3_stmt* st = nullptr;
  if (sqlite3_prepare_v2(
          db,
          "DELETE FROM binlog_logs WHERE id IN ("
          "SELECT id FROM binlog_logs WHERE kind='monitor' AND level='info' "
          "AND ts < ? LIMIT 5000)",
          -1, &st, nullptr) == SQLITE_OK) {
    bind_text(st, 1, cutoff_iso);
    sqlite3_step(st);
    sqlite3_finalize(st);
  }
  if (sqlite3_prepare_v2(
          db,
          "DELETE FROM binlog_logs WHERE id IN ("
          "SELECT id FROM binlog_logs WHERE kind='monitor' AND level='info' "
          "ORDER BY id DESC LIMIT -1 OFFSET 200000)",
          -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_step(st);
    sqlite3_finalize(st);
  }
}

bool BinlogLogStore::query(const BinlogLogFilter& filter, BinlogLogPage* out,
                           std::string* err) {
  if (out == nullptr) return false;
  if (!open_.load()) {
    if (err != nullptr) *err = "binlog log store is not open";
    return false;
  }
  flush();
  int limit = filter.limit_override > 0 ? filter.limit_override : filter.page_size;
  if (limit <= 0) limit = 50;
  if (limit > 100000) limit = 100000;
  int page = filter.page > 0 ? filter.page : 1;
  int offset = (filter.limit_override > 0) ? 0 : (page - 1) * limit;
  if (offset < 0) offset = 0;

  sqlite3* db = nullptr;
  const int rc = sqlite3_open_v2(path_.c_str(), &db,
                                 SQLITE_OPEN_READONLY | SQLITE_OPEN_FULLMUTEX,
                                 nullptr);
  if (rc != SQLITE_OK) {
    if (err != nullptr) {
      *err = db != nullptr ? sqlite3_errmsg(db) : "sqlite3_open_v2 failed";
    }
    if (db != nullptr) sqlite3_close(db);
    return false;
  }
  sqlite3_busy_timeout(db, 3000);

  std::string where;
  std::vector<std::string> args;
  auto add = [&where, &args](const std::string& cond, const std::string& arg) {
    if (!where.empty()) where += " AND ";
    where += cond;
    args.push_back(arg);
  };
  auto add_int = [&where](const std::string& cond) {
    if (!where.empty()) where += " AND ";
    where += cond;
  };
  std::string bound;
  if (time_range_bound(filter.range, &bound)) add("ts >= ?", bound);
  if (!filter.level.empty()) add("level = ?", filter.level);
  if (!filter.kind.empty()) add("kind = ?", filter.kind);
  if (!filter.thread.empty()) add("thread = ?", filter.thread);
  if (filter.has_errno) add_int("errno = " + std::to_string(filter.errno_code));
  if (!filter.q.empty()) {
    const std::string like = "%" + filter.q + "%";
    const std::string cond =
        "(message LIKE ? OR detail_json LIKE ? OR binlog_file LIKE ? OR "
        "source_log_file LIKE ? OR CAST(binlog_pos AS TEXT) LIKE ? OR "
        "CAST(source_log_pos AS TEXT) LIKE ? OR "
        "CAST(exec_log_pos AS TEXT) LIKE ? OR CAST(errno AS TEXT) LIKE ?)";
    if (!where.empty()) where += " AND ";
    where += cond;
    for (int i = 0; i < 8; ++i) args.push_back(like);
  }
  std::string err_msg;
  {
    const std::string count_sql = "SELECT COUNT(*) FROM binlog_logs" +
                                  (where.empty() ? std::string()
                                                 : " WHERE " + where);
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, count_sql.c_str(), -1, &st, nullptr) !=
        SQLITE_OK) {
      err_msg = sqlite3_errmsg(db);
    } else {
      for (std::size_t i = 0; i < args.size(); ++i) {
        bind_text(st, static_cast<int>(i + 1), args[i]);
      }
      if (sqlite3_step(st) == SQLITE_ROW) {
        out->total = sqlite3_column_int64(st, 0);
      } else {
        err_msg = sqlite3_errmsg(db);
      }
      sqlite3_finalize(st);
    }
  }
  if (!err_msg.empty()) {
    if (err != nullptr) *err = err_msg;
    sqlite3_close(db);
    return false;
  }
  const std::string select_sql =
      "SELECT id, ts, level, kind, thread, errno, message, detail_json, "
      "binlog_file, binlog_pos, source_log_file, source_log_pos, "
      "exec_log_pos, delay_seconds FROM binlog_logs" +
      (where.empty() ? std::string() : " WHERE " + where) +
      " ORDER BY ts DESC, id DESC LIMIT ? OFFSET ?";
  sqlite3_stmt* st = nullptr;
  if (sqlite3_prepare_v2(db, select_sql.c_str(), -1, &st, nullptr) !=
      SQLITE_OK) {
    if (err != nullptr) *err = sqlite3_errmsg(db);
    sqlite3_close(db);
    return false;
  }
  int bind_idx = 1;
  for (const auto& a : args) bind_text(st, bind_idx++, a);
  sqlite3_bind_int(st, bind_idx++, limit);
  sqlite3_bind_int(st, bind_idx++, offset);
  out->page = page;
  out->page_size = limit;
  out->records.clear();
  while (sqlite3_step(st) == SQLITE_ROW) {
    BinlogLogRow row;
    row.id = sqlite3_column_int64(st, 0);
    row.record.ts = column_text(st, 1);
    row.record.level = column_text(st, 2);
    row.record.kind = column_text(st, 3);
    row.record.thread = column_text(st, 4);
    row.record.errno_code = sqlite3_column_int(st, 5);
    row.record.message = column_text(st, 6);
    row.record.detail_json = column_text(st, 7);
    row.record.binlog_file = column_text(st, 8);
    row.record.binlog_pos = sqlite3_column_int64(st, 9);
    row.record.source_log_file = column_text(st, 10);
    row.record.source_log_pos = sqlite3_column_int64(st, 11);
    row.record.exec_log_pos = sqlite3_column_int64(st, 12);
    row.record.has_delay = sqlite3_column_type(st, 13) != SQLITE_NULL;
    if (row.record.has_delay) {
      row.record.delay_seconds = sqlite3_column_int64(st, 13);
    }
    out->records.push_back(std::move(row));
  }
  sqlite3_finalize(st);
  sqlite3_close(db);
  return true;
}

}  // namespace mdp
