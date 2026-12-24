#include "binlog_sync.h"

#include <mysql/mysql.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <map>
#include <sstream>
#include <thread>

#include "compare.h"  // iso8601_now, json_quote
#include "upstream.h"

namespace mdp {
namespace {

std::string lower_copy(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}

std::string trim_copy(const std::string& s) {
  std::size_t b = 0;
  while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  std::size_t e = s.size();
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return s.substr(b, e - b);
}

std::string bool_json(bool v) { return v ? "true" : "false"; }

std::string nullable_str(const std::string& s) {
  return s.empty() ? "null" : json_quote(s);
}

bool parse_i64(const std::string& s, int64_t* out) {
  const std::string t = trim_copy(s);
  if (t.empty()) return false;
  errno = 0;
  char* end = nullptr;
  const long long v = std::strtoll(t.c_str(), &end, 10);
  if (errno != 0 || end == t.c_str() || *end != '\0') return false;
  *out = static_cast<int64_t>(v);
  return true;
}

int parse_int_or(const std::string& s, int def) {
  int64_t v = 0;
  if (!parse_i64(s, &v)) return def;
  if (v > 2147483647LL) return def;
  if (v < -2147483648LL) return def;
  return static_cast<int>(v);
}

std::string fmt_mysql_err(int code, const std::string& msg) {
  std::ostringstream os;
  os << "[" << code << "] " << msg;
  return os.str();
}

struct RawCell {
  bool is_null = false;
  std::string value;
};

struct RawResult {
  bool ok = false;
  int errno_code = 0;
  std::string error;
  std::vector<std::string> columns;
  std::vector<std::vector<RawCell>> rows;
};

bool raw_exec(MYSQL* m, const std::string& sql, int* errno_code,
              std::string* error) {
  if (mysql_real_query(m, sql.data(), static_cast<unsigned long>(sql.size())) !=
      0) {
    if (errno_code != nullptr) *errno_code = mysql_errno(m);
    if (error != nullptr) {
      *error = mysql_error(m) != nullptr ? mysql_error(m) : "query failed";
    }
    return false;
  }
  MYSQL_RES* res = mysql_store_result(m);
  if (res != nullptr) mysql_free_result(res);
  return true;
}

bool raw_query(MYSQL* m, const std::string& sql, RawResult* out) {
  RawResult r;
  if (m == nullptr) {
    r.error = "not connected";
    r.errno_code = 2006;
    *out = r;
    return false;
  }
  if (mysql_real_query(m, sql.data(), static_cast<unsigned long>(sql.size())) !=
      0) {
    r.errno_code = mysql_errno(m);
    r.error = mysql_error(m) != nullptr ? mysql_error(m) : "query failed";
    *out = r;
    return false;
  }
  MYSQL_RES* res = mysql_store_result(m);
  if (res == nullptr) {
    if (mysql_field_count(m) != 0) {
      r.errno_code = mysql_errno(m);
      r.error = mysql_error(m) != nullptr ? mysql_error(m)
                                         : "store_result failed";
      *out = r;
      return false;
    }
    r.ok = true;
    *out = r;
    return true;
  }
  const unsigned int nf = mysql_num_fields(res);
  MYSQL_FIELD* fields = mysql_fetch_fields(res);
  r.columns.reserve(nf);
  for (unsigned int i = 0; i < nf; ++i) {
    r.columns.emplace_back(fields[i].name != nullptr ? fields[i].name : "");
  }
  MYSQL_ROW row = nullptr;
  while ((row = mysql_fetch_row(res)) != nullptr) {
    unsigned long* lengths = mysql_fetch_lengths(res);
    std::vector<RawCell> cells;
    cells.reserve(nf);
    for (unsigned int i = 0; i < nf; ++i) {
      RawCell c;
      if (row[i] == nullptr) {
        c.is_null = true;
      } else {
        c.value.assign(row[i], lengths[i]);
      }
      cells.push_back(std::move(c));
    }
    r.rows.push_back(std::move(cells));
  }
  mysql_free_result(res);
  r.ok = true;
  *out = r;
  return true;
}

MYSQL* raw_connect(const BackendConfig& b, const Config& cfg,
                   int timeout_sec, std::string* err, int* err_code) {
  if (err_code != nullptr) *err_code = 0;
  MYSQL* m = mysql_init(nullptr);
  if (m == nullptr) {
    if (err != nullptr) *err = "mysql_init failed";
    if (err_code != nullptr) *err_code = 2008;
    return nullptr;
  }
  const unsigned int ct = static_cast<unsigned int>(timeout_sec);
  const unsigned int rt = static_cast<unsigned int>(timeout_sec + 1);
  const unsigned int wt = static_cast<unsigned int>(timeout_sec + 1);
  mysql_options(m, MYSQL_OPT_CONNECT_TIMEOUT, &ct);
  mysql_options(m, MYSQL_OPT_READ_TIMEOUT, &rt);
  mysql_options(m, MYSQL_OPT_WRITE_TIMEOUT, &wt);
  mysql_options(m, MYSQL_SET_CHARSET_NAME, "utf8mb4");
#if defined(MYSQL_OPT_GET_SERVER_PUBLIC_KEY)
  bool get_key = true;
  mysql_options(m, MYSQL_OPT_GET_SERVER_PUBLIC_KEY, &get_key);
#endif
#if defined(MYSQL_OPT_SSL_MODE)
  unsigned int ssl_mode = SSL_MODE_DISABLED;
  if (b.tls_mode == "required") ssl_mode = SSL_MODE_REQUIRED;
  else if (b.tls_mode == "verify_ca") ssl_mode = SSL_MODE_VERIFY_CA;
  else if (b.tls_mode == "verify_identity") ssl_mode = SSL_MODE_VERIFY_IDENTITY;
  mysql_options(m, MYSQL_OPT_SSL_MODE, &ssl_mode);
#if defined(MYSQL_OPT_SSL_CA)
  if (!b.tls_ca.empty()) mysql_options(m, MYSQL_OPT_SSL_CA, b.tls_ca.c_str());
#endif
#endif
  (void)cfg;
  if (mysql_real_connect(m, b.host.c_str(), b.user.c_str(),
                         b.password.c_str(), nullptr,
                         static_cast<unsigned int>(b.port), nullptr, 0) ==
      nullptr) {
    if (err_code != nullptr) *err_code = mysql_errno(m);
    if (err != nullptr) {
      *err = mysql_error(m) != nullptr ? mysql_error(m) : "connect failed";
    }
    mysql_close(m);
    return nullptr;
  }
  mysql_set_character_set(m, "utf8mb4");
  return m;
}

std::string escape_raw(MYSQL* m, const std::string& in) {
  if (m == nullptr) return in;
  std::string out(in.size() * 2 + 1, '\0');
  const unsigned long n = mysql_real_escape_string(
      m, &out[0], in.data(), static_cast<unsigned long>(in.size()));
  out.resize(n);
  return out;
}

struct StatusRow {
  std::map<std::string, std::string> values;
  std::map<std::string, bool> nulls;
  std::string get(std::initializer_list<const char*> names) const {
    for (const char* n : names) {
      const std::string key = lower_copy(n);
      auto it = values.find(key);
      if (it == values.end()) continue;
      auto nit = nulls.find(key);
      if (nit != nulls.end() && nit->second) return "";
      return it->second;
    }
    return "";
  }
  bool is_null(std::initializer_list<const char*> names) const {
    for (const char* n : names) {
      const std::string key = lower_copy(n);
      auto nit = nulls.find(key);
      if (nit != nulls.end() && nit->second) return true;
      if (values.find(key) != values.end()) return false;
    }
    return true;
  }
};

void fill_status_row(const RawResult& res, StatusRow* out) {
  out->values.clear();
  out->nulls.clear();
  if (res.rows.empty()) return;
  // Prefer the default channel row (empty/NULL Channel_Name), else the first.
  std::size_t pick = 0;
  for (std::size_t i = 0; i < res.rows.size(); ++i) {
    for (std::size_t c = 0; c < res.columns.size() && c < res.rows[i].size();
         ++c) {
      if (lower_copy(res.columns[c]) == "channel_name") {
        const RawCell& cell = res.rows[i][c];
        if (cell.is_null || cell.value.empty()) {
          pick = i;
          goto chosen;
        }
      }
    }
  }
chosen:
  const std::vector<RawCell>& row = res.rows[pick];
  for (std::size_t c = 0; c < res.columns.size() && c < row.size(); ++c) {
    const std::string key = lower_copy(res.columns[c]);
    out->nulls[key] = row[c].is_null;
    out->values[key] = row[c].value;
  }
}

bool query_replica_status(MYSQL* m, RawResult* used_result, StatusRow* row,
                          int* err_code, std::string* error) {
  RawResult res;
  if (!raw_query(m, "SHOW REPLICA STATUS", &res)) {
    if (res.errno_code == 1064) {
      if (!raw_query(m, "SHOW SLAVE STATUS", &res)) {
        if (err_code != nullptr) *err_code = res.errno_code;
        if (error != nullptr) *error = res.error;
        return false;
      }
    } else {
      if (err_code != nullptr) *err_code = res.errno_code;
      if (error != nullptr) *error = res.error;
      return false;
    }
  }
  if (used_result != nullptr) *used_result = res;
  fill_status_row(res, row);
  return true;
}

void query_gtid_mode(MYSQL* m, std::string* gtid_mode) {
  RawResult r;
  if (!raw_query(m, "SELECT @@GLOBAL.gtid_mode", &r) || r.rows.empty() ||
      r.rows[0].empty() || r.rows[0][0].is_null) {
    return;
  }
  *gtid_mode = trim_copy(r.rows[0][0].value);
}

struct PerfErrors {
  std::string worker_error;
  int worker_errno = 0;
  std::string worker_service_state;
  std::string worker_gtid;
  std::string coordinator_error;
  int coordinator_errno = 0;
  std::string coordinator_gtid;
};

void query_perf_errors(MYSQL* m, const std::string& channel,
                       const std::string& retrieved, const std::string& executed,
                       PerfErrors* out) {
  *out = PerfErrors();
  // Parallel appliers report the real SQL error on a worker, while SHOW
  // REPLICA STATUS may only carry generic coordinator text.
  RawResult wr;
  if (raw_query(m,
                "SELECT CHANNEL_NAME, WORKER_ID, SERVICE_STATE, "
                "LAST_ERROR_NUMBER, LAST_ERROR_MESSAGE, "
                "LAST_APPLIED_TRANSACTION, APPLYING_TRANSACTION "
                "FROM performance_schema.replication_applier_status_by_worker",
                &wr) &&
      wr.ok) {
    std::vector<std::string> col_lo;
    for (const auto& c : wr.columns) col_lo.push_back(lower_copy(c));
    auto idx = [&col_lo](const char* name) -> int {
      const std::string k = lower_copy(name);
      for (std::size_t i = 0; i < col_lo.size(); ++i) {
        if (col_lo[i] == k) return static_cast<int>(i);
      }
      return -1;
    };
    const int i_chan = idx("CHANNEL_NAME");
    const int i_id = idx("WORKER_ID");
    const int i_state = idx("SERVICE_STATE");
    const int i_errno = idx("LAST_ERROR_NUMBER");
    const int i_msg = idx("LAST_ERROR_MESSAGE");
    const int i_applying = idx("APPLYING_TRANSACTION");
    for (const auto& row : wr.rows) {
      auto cell = [&row](int i) -> std::string {
        if (i < 0 || static_cast<std::size_t>(i) >= row.size() ||
            row[static_cast<std::size_t>(i)].is_null) {
          return "";
        }
        return row[static_cast<std::size_t>(i)].value;
      };
      const std::string row_chan = cell(i_chan);
      if (!channel.empty() && !row_chan.empty() && row_chan != channel) {
        continue;
      }
      const int en = parse_int_or(cell(i_errno), 0);
      const std::string msg = cell(i_msg);
      if (en != 0 || !msg.empty()) {
        if (out->worker_errno == 0 && en != 0) out->worker_errno = en;
        if (!msg.empty()) {
          if (!out->worker_error.empty()) out->worker_error += "; ";
          std::string mline = msg;
          const std::string wid = cell(i_id);
          if (!wid.empty() && msg.find("Worker ") == std::string::npos) {
            mline = "Worker " + wid + ": " + msg;
          }
          out->worker_error += mline;
          const std::string g = extract_gtid_from_text(msg);
          if (!g.empty()) out->worker_gtid = g;
        }
        const std::string st = cell(i_state);
        if (!st.empty()) {
          if (!out->worker_service_state.empty()) {
            out->worker_service_state += ",";
          }
          out->worker_service_state += st;
        }
      }
      if (out->worker_gtid.empty()) {
        const std::string app = trim_copy(cell(i_applying));
        if (valid_binlog_gtid(app)) out->worker_gtid = app;
      }
    }
  }
  RawResult cr;
  if (raw_query(
          m,
          "SELECT CHANNEL_NAME, LAST_ERROR_NUMBER, LAST_ERROR_MESSAGE, "
          "LAST_PROCESSED_TRANSACTION, PROCESSING_TRANSACTION "
          "FROM performance_schema.replication_applier_status_by_coordinator",
          &cr) &&
      cr.ok) {
    std::vector<std::string> col_lo;
    for (const auto& c : cr.columns) col_lo.push_back(lower_copy(c));
    auto idx = [&col_lo](const char* name) -> int {
      const std::string k = lower_copy(name);
      for (std::size_t i = 0; i < col_lo.size(); ++i) {
        if (col_lo[i] == k) return static_cast<int>(i);
      }
      return -1;
    };
    const int i_chan = idx("CHANNEL_NAME");
    const int i_errno = idx("LAST_ERROR_NUMBER");
    const int i_msg = idx("LAST_ERROR_MESSAGE");
    const int i_last = idx("LAST_PROCESSED_TRANSACTION");
    const int i_proc = idx("PROCESSING_TRANSACTION");
    for (const auto& row : cr.rows) {
      auto cell = [&row](int i) -> std::string {
        if (i < 0 || static_cast<std::size_t>(i) >= row.size() ||
            row[static_cast<std::size_t>(i)].is_null) {
          return "";
        }
        return row[static_cast<std::size_t>(i)].value;
      };
      const std::string row_chan = cell(i_chan);
      if (!channel.empty() && !row_chan.empty() && row_chan != channel) {
        continue;
      }
      const int en = parse_int_or(cell(i_errno), 0);
      const std::string msg = cell(i_msg);
      if (en != 0 || !msg.empty()) {
        if (out->coordinator_errno == 0 && en != 0) out->coordinator_errno = en;
        if (!msg.empty()) {
          if (!out->coordinator_error.empty()) out->coordinator_error += "; ";
          out->coordinator_error += msg;
        }
      }
      const std::string proc = trim_copy(cell(i_proc));
      if (out->coordinator_gtid.empty() && valid_binlog_gtid(proc)) {
        out->coordinator_gtid = proc;
      }
      if (out->coordinator_gtid.empty()) {
        const std::string last = trim_copy(cell(i_last));
        if (valid_binlog_gtid(last)) out->coordinator_gtid = last;
      }
    }
  }
  // A failed GTID is the first transaction present in Retrieved but not in
  // Executed; prefer worker-reported GTID when available.
  const std::string missing = first_missing_gtid(retrieved, executed);
  if (!out->worker_gtid.empty()) {
    // keep worker GTID
  } else if (!missing.empty()) {
    out->worker_gtid = missing;
  } else if (!out->coordinator_gtid.empty()) {
    out->worker_gtid = out->coordinator_gtid;
  }
}

std::string sanitize_password_in(const std::string& text,
                                 const std::vector<std::string>& secrets) {
  std::string out = text;
  for (const auto& secret : secrets) {
    if (secret.empty()) continue;
    std::size_t pos = 0;
    while ((pos = out.find(secret, pos)) != std::string::npos) {
      out.replace(pos, secret.size(), "******");
      pos += 6;
    }
  }
  return out;
}

}  // namespace

BinlogSync::BinlogSync(const Config& initial_cfg) : cfg_(initial_cfg) {}

BinlogSync::~BinlogSync() {
  stop();
  log_store_.close();
}

bool BinlogSync::init(std::string* err) {
  const Config c = config();
  const std::string path = c.data_dir + "/binlog-logs.sqlite3";
  return log_store_.open(path, err);
}

void BinlogSync::start() {
  if (started_.exchange(true)) return;
  stop_.store(false);
  monitor_thread_ = std::thread([this]() { monitor_loop(); });
}

void BinlogSync::stop() {
  if (!started_.exchange(false)) {
    if (monitor_thread_.joinable()) monitor_thread_.join();
    return;
  }
  stop_.store(true);
  {
    std::lock_guard<std::mutex> lock(wake_mu_);
    wake_ = true;
  }
  wake_cv_.notify_all();
  if (monitor_thread_.joinable()) monitor_thread_.join();
}

void BinlogSync::update_config(const Config& cfg) {
  {
    std::lock_guard<std::mutex> lock(cfg_mu_);
    cfg_ = cfg;
  }
  {
    std::lock_guard<std::mutex> lock(wake_mu_);
    wake_ = true;
  }
  wake_cv_.notify_all();
}

Config BinlogSync::config() const {
  std::lock_guard<std::mutex> lock(cfg_mu_);
  return cfg_;
}

Config BinlogSync::config_locked() const {
  std::lock_guard<std::mutex> lock(cfg_mu_);
  return cfg_;
}

std::string BinlogSync::sanitize(const Config& cfg, std::string text) const {
  std::vector<std::string> secrets;
  if (!cfg.primary.password.empty()) secrets.push_back(cfg.primary.password);
  if (!cfg.mirror.password.empty()) secrets.push_back(cfg.mirror.password);
  if (!cfg.binlog_source_password.empty()) {
    secrets.push_back(cfg.binlog_source_password);
  }
  return sanitize_password_in(text, secrets);
}

void BinlogSync::append_log(const Config& cfg, BinlogLogRecord rec) {
  rec.message = sanitize(cfg, rec.message);
  rec.detail_json = sanitize(cfg, rec.detail_json);
  if (rec.ts.empty()) rec.ts = iso8601_now();
  log_store_.append(rec);
}

bool BinlogSync::validate_source_input(const std::string& user,
                                       const std::string& log_file,
                                       long long log_pos, std::string* err) {
  if (trim_copy(user).empty()) {
    if (err != nullptr) *err = "同步用户不能为空";
    return false;
  }
  if (log_file.empty()) {
    if (err != nullptr) *err = "binlog 文件名称不能为空";
    return false;
  }
  if (!valid_binlog_source_log_file(log_file)) {
    if (err != nullptr) {
      *err = "binlog 文件名称只能包含字母、数字、点、下划线和连字符 [A-Za-z0-9._-]";
    }
    return false;
  }
  if (log_pos < 4) {
    if (err != nullptr) *err = "binlog 位置点数必须是大于等于 4 的整数";
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// Monitoring
// ---------------------------------------------------------------------------

void BinlogSync::monitor_loop() {
  while (!stop_.load()) {
    Config cfg = config();
    if (cfg.mode == "binlog_test") {
      bool auto_skip_match = false;
      {
        std::lock_guard<std::recursive_mutex> op(op_mu_);
        scan_locked(cfg, &auto_skip_match);
        if (auto_skip_match && !stop_.load()) {
          maybe_auto_skip_locked(cfg);
        }
      }
    }
    int wait_ms = 1000;
    if (cfg.mode == "binlog_test") {
      wait_ms = cfg.binlog_monitor_interval_ms;
      if (wait_ms < 500) wait_ms = 500;
      if (wait_ms > 60000) wait_ms = 60000;
    }
    std::unique_lock<std::mutex> lk(wake_mu_);
    wake_cv_.wait_for(lk, std::chrono::milliseconds(wait_ms),
                      [this]() { return stop_.load() || wake_; });
    wake_ = false;
  }
}

void BinlogSync::refresh_now() {
  const Config cfg = config();
  if (cfg.mode != "binlog_test") return;
  std::lock_guard<std::recursive_mutex> op(op_mu_);
  scan_locked(cfg, nullptr);
}

void BinlogSync::scan_primary_locked(const Config& cfg, Snapshot* s) {
  Config short_cfg = cfg;
  short_cfg.connect_timeout_sec = 2;
  short_cfg.read_background_ms = 3000;
  short_cfg.write_timeout_ms = 3000;
  UpstreamConnection conn;
  std::string err;
  BackendConfig primary_probe = cfg.primary;
  primary_probe.db.clear();  // binlog checks do not require target_db to exist
  const auto t0 = std::chrono::steady_clock::now();
  const bool connected = conn.connect(primary_probe, short_cfg, &err, false);
  if (!connected) {
    s->primary_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0)
            .count());
    s->primary_conn_ok = false;
    s->primary_ok = false;
    // UpstreamConnection::connect formats (errno N); keep the exact text.
    s->primary_error = sanitize(cfg, "主库连接失败: " + err);
    const std::size_t ep = err.rfind("(errno ");
    if (ep != std::string::npos) {
      s->primary_errno = parse_int_or(
          err.substr(ep + 7, err.find(')', ep + 7) - (ep + 7)), 0);
    }
    return;
  }
  QueryResult qr = conn.run_query("SELECT 1", "", nullptr);
  s->primary_ms = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t0)
          .count());
  if (!qr.ok) {
    s->primary_conn_ok = false;
    s->primary_ok = false;
    s->primary_errno = qr.error_code;
    s->primary_error = sanitize(
        cfg, "主库 SELECT 1 失败: " +
                 fmt_mysql_err(qr.error_code, qr.error_message));
    conn.disconnect();
    return;
  }
  s->primary_conn_ok = true;
  BinlogPosition pos = capture_binlog_position(&conn, "");
  conn.disconnect();
  if (pos.found) {
    s->primary_binlog_ok = true;
    s->primary_ok = true;
    s->primary_binlog_statement = pos.statement;
    if (!pos.file_and_position.empty()) {
      s->primary_binlog_file = pos.file_and_position[0];
    }
    if (pos.file_and_position.size() > 1) {
      s->primary_binlog_pos_text = pos.file_and_position[1];
      int64_t v = 0;
      if (parse_i64(s->primary_binlog_pos_text, &v) && v >= 0) {
        s->primary_binlog_pos = v;
      } else {
        s->primary_binlog_pos_text.clear();
      }
    }
  } else {
    s->primary_binlog_ok = false;
    s->primary_ok = false;
    const std::string raw =
        pos.error.empty() ? "SHOW MASTER STATUS 返回空结果" : pos.error;
    const std::string low = lower_copy(raw);
    if (low.find("empty result") != std::string::npos ||
        low.find("not using binary logging") != std::string::npos ||
        low.find("binary logging") != std::string::npos ||
        low.find("unknown") != std::string::npos) {
      s->primary_binlog_error = sanitize(
          cfg, "主库未开启 binlog/无法获取 binlog 位点: " + raw);
    } else {
      s->primary_binlog_error =
          sanitize(cfg, "获取主库 binlog 位点失败: " + raw);
    }
    s->primary_error = s->primary_binlog_error;
  }
}

void BinlogSync::scan_replica_locked(const Config& cfg, Snapshot* s) {
  int err_code = 0;
  std::string err;
  const auto t0 = std::chrono::steady_clock::now();
  MYSQL* m = raw_connect(cfg.mirror, cfg, 2, &err, &err_code);
  if (m == nullptr) {
    s->replica_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0)
            .count());
    s->replica_conn_ok = false;
    s->replica_ok = false;
    s->replica_errno = err_code;
    s->replica_error = sanitize(
        cfg, "从库连接失败: " + fmt_mysql_err(err_code, err));
    return;
  }
  RawResult ping;
  const bool ping_ok = raw_query(m, "SELECT 1", &ping);
  s->replica_ms = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t0)
          .count());
  if (!ping_ok) {
    s->replica_conn_ok = false;
    s->replica_ok = false;
    s->replica_errno = ping.errno_code;
    s->replica_error = sanitize(
        cfg, "从库 SELECT 1 失败: " +
                 fmt_mysql_err(ping.errno_code, ping.error));
    mysql_close(m);
    return;
  }
  s->replica_conn_ok = true;
  RawResult status_res;
  StatusRow row;
  int st_errno = 0;
  std::string st_err;
  if (!query_replica_status(m, &status_res, &row, &st_errno, &st_err)) {
    s->replica_ok = false;
    s->replica_errno = st_errno;
    s->replica_error = sanitize(
        cfg, "查询复制状态失败: " + fmt_mysql_err(st_errno, st_err));
    mysql_close(m);
    return;
  }
  query_gtid_mode(m, &s->gtid_mode);
  if (status_res.rows.empty()) {
    s->channel_found = false;
    s->replica_ok = false;
    s->replica_error = "从库未配置复制通道";
    mysql_close(m);
    return;
  }
  s->channel_found = true;
  s->replica_ok = true;
  s->replica_error.clear();
  s->channel_name = row.get({"Channel_Name"});
  s->source_host = row.get({"Source_Host", "Master_Host"});
  s->source_port = parse_int_or(row.get({"Source_Port", "Master_Port"}), 0);
  s->source_user = row.get({"Source_User", "Master_User"});
  s->source_uuid = row.get({"Source_UUID"});
  s->source_log_file = row.get({"Source_Log_File", "Master_Log_File"});
  {
    int64_t v = 0;
    if (parse_i64(row.get({"Read_Source_Log_Pos", "Read_Master_Log_Pos"}),
                  &v)) {
      s->read_source_log_pos = v;
    }
    if (parse_i64(row.get({"Exec_Source_Log_Pos", "Exec_Master_Log_Pos"}), &v)) {
      s->exec_source_log_pos = v;
    }
  }
  s->relay_source_log_file =
      row.get({"Relay_Source_Log_File", "Relay_Master_Log_File"});
  s->io_running = row.get({"Replica_IO_Running", "Slave_IO_Running"});
  s->sql_running = row.get({"Replica_SQL_Running", "Slave_SQL_Running"});
  s->sql_running_state =
      row.get({"Replica_SQL_Running_State", "Slave_SQL_Running_State"});
  s->io_ok = lower_copy(s->io_running) == "yes";
  s->sql_ok = lower_copy(s->sql_running) == "yes";
  const std::string delay_raw =
      row.get({"Seconds_Behind_Source", "Seconds_Behind_Master"});
  if (!row.is_null({"Seconds_Behind_Source", "Seconds_Behind_Master"}) &&
      !delay_raw.empty()) {
    int64_t d = 0;
    if (parse_i64(delay_raw, &d)) {
      s->delay_known = true;
      s->delay_seconds = d;
    }
  }
  s->last_io_errno = parse_int_or(row.get({"Last_IO_Errno"}), 0);
  s->last_io_error = row.get({"Last_IO_Error"});
  s->last_sql_errno = parse_int_or(row.get({"Last_SQL_Errno"}), 0);
  s->last_sql_error = row.get({"Last_SQL_Error"});
  s->coordinator_sql_error = s->last_sql_error;
  s->auto_position = row.get({"Auto_Position"});
  s->executed_gtid_set = row.get({"Executed_Gtid_Set"});
  s->retrieved_gtid_set = row.get({"Retrieved_Gtid_Set"});

  if (s->last_sql_errno != 0 || !s->sql_ok ||
      !s->last_sql_error.empty()) {
    PerfErrors pe;
    query_perf_errors(m, s->channel_name, s->retrieved_gtid_set,
                      s->executed_gtid_set, &pe);
    s->worker_error = pe.worker_error;
    s->worker_service_state = pe.worker_service_state;
    if (pe.worker_errno != 0 && s->last_sql_errno == 0) {
      s->last_sql_errno = pe.worker_errno;
    }
    if (!pe.worker_error.empty()) {
      // Replace generic coordinator text with the real worker error.
      s->last_sql_error = pe.worker_error;
    }
    if (!pe.worker_gtid.empty()) {
      s->failed_gtid = pe.worker_gtid;
    }
    if (s->failed_gtid.empty()) {
      const std::string missing =
          first_missing_gtid(s->retrieved_gtid_set, s->executed_gtid_set);
      if (!missing.empty()) s->failed_gtid = missing;
    }
    if (s->failed_gtid.empty()) {
      const std::string g = extract_gtid_from_text(s->last_sql_error);
      if (!g.empty()) s->failed_gtid = g;
    }
    if (s->failed_gtid.empty() && !pe.coordinator_gtid.empty()) {
      s->failed_gtid = pe.coordinator_gtid;
    }
  }
  s->last_io_error = sanitize(cfg, s->last_io_error);
  s->last_sql_error = sanitize(cfg, s->last_sql_error);
  s->coordinator_sql_error = sanitize(cfg, s->coordinator_sql_error);
  s->worker_error = sanitize(cfg, s->worker_error);
  mysql_close(m);
}

void BinlogSync::scan_locked(const Config& cfg, bool* auto_skip_match) {
  if (auto_skip_match != nullptr) *auto_skip_match = false;
  const std::string scan_started = iso8601_now();
  const auto scan_t0 = std::chrono::steady_clock::now();
  Snapshot s;
  s.mode = cfg.mode;
  s.enabled = cfg.mode == "binlog_test";
  {
    std::lock_guard<std::mutex> lock(state_mu_);
    s.manual_stop = snapshot_.manual_stop;
  }
  if (cfg.mode == "binlog_test") {
    scan_primary_locked(cfg, &s);
    scan_replica_locked(cfg, &s);
  }
  s.scan_ts = iso8601_now();
  s.scan_ms = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - scan_t0)
          .count());
  (void)scan_started;

  // Log gap when both sides are on the same binlog file.
  if (s.primary_binlog_ok && s.channel_found &&
      !s.primary_binlog_file.empty() &&
      s.primary_binlog_file == s.source_log_file) {
    const int64_t diff = s.primary_binlog_pos - s.exec_source_log_pos;
    s.log_gap_known = true;
    s.log_gap_bytes = diff > 0 ? diff : 0;
  }

  Snapshot prev;
  bool prev_has = false;
  bool pause_triggered = false;
  std::string pause_reason_now;
  bool auto_paused_now = false;
  std::string auto_pause_reason_now;
  bool rule_match = false;
  bool sql_error_now = false;
  int sql_errno_now = s.last_sql_errno;
  std::string sql_error_text_now = s.last_sql_error;
  std::string sig_now;
  if (!s.worker_error.empty() && sql_error_text_now != s.worker_error) {
    sql_error_text_now = s.worker_error;
    if (sql_errno_now == 0) sql_errno_now = s.last_sql_errno;
  }
  sql_error_now = s.channel_found &&
                  (s.last_sql_errno != 0 || !s.last_sql_error.empty());
  if (sql_error_now) {
    sig_now = binlog_error_signature("SQL", sql_errno_now, sql_error_text_now);
  }

  {
    std::lock_guard<std::mutex> lock(state_mu_);
    prev = snapshot_;
    prev_has = snapshot_.has_scan;
    if (cfg.mode == "binlog_test") {
      if (sql_error_now) {
        if (!ignore_rule_.enabled || ignore_rule_.errno_code != sql_errno_now ||
            ignore_rule_.signature != sig_now) {
          auto_skip_consecutive_ = 0;
          auto_skip_paused_ = false;
          auto_skip_pause_reason_.clear();
          pause_alert_logged_for_.clear();
        } else if (!auto_skip_paused_ &&
                   auto_skip_consecutive_ >= 20) {
          auto_skip_paused_ = true;
          auto_skip_pause_reason_ =
              "相同错误已自动跳过 " +
              std::to_string(auto_skip_consecutive_) +
              " 次仍未恢复，已暂停自动跳过，请人工处理";
          pause_triggered = true;
          pause_reason_now = auto_skip_pause_reason_;
          if (pause_alert_logged_for_ != auto_skip_pause_reason_) {
            pause_alert_logged_for_ = auto_skip_pause_reason_;
          } else {
            pause_triggered = false;
          }
        } else if (ignore_rule_.enabled &&
                   ignore_rule_.errno_code == sql_errno_now &&
                   ignore_rule_.signature == sig_now &&
                   !auto_skip_paused_) {
          rule_match = auto_skip_consecutive_ < 20;
        }
      } else {
        auto_skip_consecutive_ = 0;
        auto_skip_paused_ = false;
        auto_skip_pause_reason_.clear();
        pause_alert_logged_for_.clear();
      }
    }
    s.manual_stop = snapshot_.manual_stop;
    auto_paused_now = auto_skip_paused_;
    auto_pause_reason_now = auto_skip_pause_reason_;
  }

  // Alert reasons. Manual stop suppresses thread/delay alerts, but real
  // connection/binlog/status failures still surface.
  std::vector<std::string> reasons;
  if (cfg.mode == "binlog_test") {
    if (!s.primary_conn_ok) {
      reasons.push_back(s.primary_error.empty() ? "主库连接失败"
                                                 : s.primary_error);
    } else if (!s.primary_binlog_ok) {
      reasons.push_back(s.primary_binlog_error.empty()
                            ? "主库未开启 binlog/无法获取 binlog 位点"
                            : s.primary_binlog_error);
    }
    if (!s.replica_conn_ok) {
      reasons.push_back(s.replica_error.empty() ? "从库连接失败"
                                                 : s.replica_error);
    } else if (!s.replica_ok) {
      reasons.push_back(s.replica_error.empty() ? "从库复制状态异常"
                                                 : s.replica_error);
    }
    if (s.channel_found) {
      if (!s.manual_stop) {
        if (!s.io_ok) {
          std::string msg = "IO 线程已停止";
          const bool io_err =
              s.last_io_errno != 0 || !s.last_io_error.empty();
          if (lower_copy(s.io_running) == "connecting" && !io_err) {
            msg = "IO 线程连接中";
          } else if (!s.io_running.empty() &&
                     lower_copy(s.io_running) != "no" &&
                     lower_copy(s.io_running) != "connecting") {
            msg = "IO 线程未运行(" + s.io_running + ")";
          }
          if (io_err) {
            msg += ": " + fmt_mysql_err(s.last_io_errno, s.last_io_error);
          } else if (!s.io_running.empty()) {
            msg += " (状态 " + s.io_running + ")";
          }
          reasons.push_back(msg);
        } else if (s.last_io_errno != 0) {
          reasons.push_back("IO 线程错误: " +
                            fmt_mysql_err(s.last_io_errno, s.last_io_error));
        }
        if (!s.sql_ok) {
          std::string msg = "SQL 线程已停止";
          if (!s.sql_running.empty() &&
              lower_copy(s.sql_running) != "no") {
            msg = "SQL 线程未运行(" + s.sql_running + ")";
          }
          if (s.last_sql_errno != 0 || !s.last_sql_error.empty()) {
            msg += ": " + fmt_mysql_err(s.last_sql_errno, s.last_sql_error);
          } else if (!s.sql_running.empty()) {
            msg += " (状态 " + s.sql_running + ")";
          }
          if (!s.failed_gtid.empty()) {
            msg += " [GTID " + s.failed_gtid + "]";
          }
          reasons.push_back(msg);
        } else if (s.last_sql_errno != 0) {
          reasons.push_back("SQL 线程错误: " +
                            fmt_mysql_err(s.last_sql_errno, s.last_sql_error));
        }
        if (cfg.binlog_delay_alert_s > 0 && s.delay_known &&
            s.delay_seconds > cfg.binlog_delay_alert_s) {
          reasons.push_back("复制延迟 " + std::to_string(s.delay_seconds) +
                            "s 超过阈值 " +
                            std::to_string(cfg.binlog_delay_alert_s) + "s");
        }
      }
    }
    if (auto_paused_now && !auto_pause_reason_now.empty()) {
      reasons.push_back(auto_pause_reason_now);
    }
  }
  s.alert_reasons = reasons;
  s.alert = !reasons.empty();
  if (s.alert) {
    bool only_delay =
        reasons.size() == 1 &&
        reasons[0].rfind("复制延迟", 0) == 0;
    s.alert_level = only_delay ? "warn" : "error";
  } else if (s.manual_stop) {
    s.alert_level = "warn";
  } else {
    s.alert_level = "ok";
  }
  std::string summary;
  if (s.alert) {
    for (std::size_t i = 0; i < reasons.size(); ++i) {
      if (i) summary += "；";
      summary += reasons[i];
    }
  } else if (s.manual_stop) {
    summary = "已手动停止同步";
  } else {
    summary = "同步正常";
  }

  s.has_scan = true;
  {
    std::lock_guard<std::mutex> lock(state_mu_);
    s.manual_stop = snapshot_.manual_stop;
    snapshot_ = s;
  }

  // Structured monitor row for every scan.
  {
    BinlogLogRecord rec;
    rec.ts = s.scan_ts;
    rec.level = s.alert ? "error" : (s.manual_stop ? "warn" : "info");
    rec.kind = "monitor";
    rec.thread = "control";
    rec.errno_code = 0;
    if (s.channel_found && s.last_sql_errno != 0) {
      rec.thread = "sql";
      rec.errno_code = s.last_sql_errno;
    } else if (s.channel_found && s.last_io_errno != 0) {
      rec.thread = "io";
      rec.errno_code = s.last_io_errno;
    } else if (!s.primary_conn_ok) {
      rec.thread = "primary";
      rec.errno_code = s.primary_errno;
    } else if (!s.primary_binlog_ok) {
      rec.thread = "primary";
      rec.errno_code = s.primary_binlog_errno;
    } else if (!s.replica_conn_ok || !s.replica_ok) {
      rec.thread = "replica";
      rec.errno_code = s.replica_errno;
    }
    if (s.alert) {
      rec.message = "同步异常: " + summary;
    } else if (s.manual_stop) {
      rec.message = "已手动停止: IO=" + s.io_running + " SQL=" +
                    s.sql_running + " 延迟=" +
                    (s.delay_known ? std::to_string(s.delay_seconds) + "s"
                                   : std::string("?"));
    } else {
      rec.message = "同步正常: 主库 " + std::to_string(s.primary_ms) +
                    "ms 从库 " + std::to_string(s.replica_ms) + "ms IO=" +
                    s.io_running + " SQL=" + s.sql_running + " 延迟=" +
                    (s.delay_known ? std::to_string(s.delay_seconds) + "s"
                                   : std::string("?"));
    }
    rec.message += " 主库位点=" +
                   (s.primary_binlog_file.empty()
                        ? std::string("-")
                        : s.primary_binlog_file + ":" +
                              std::to_string(s.primary_binlog_pos)) +
                   " 从库读取=" +
                   (s.source_log_file.empty()
                        ? std::string("-")
                        : s.source_log_file + ":" +
                              std::to_string(s.read_source_log_pos)) +
                   " 执行位点=" + std::to_string(s.exec_source_log_pos);
    if (s.alert && (s.last_io_errno != 0 || s.last_sql_errno != 0)) {
      rec.message += " Last_IO_Errno=" + std::to_string(s.last_io_errno) +
                     " Last_IO_Error=" + s.last_io_error +
                     " Last_SQL_Errno=" + std::to_string(s.last_sql_errno) +
                     " Last_SQL_Error=" + s.last_sql_error;
    }
    rec.binlog_file = s.primary_binlog_file;
    rec.binlog_pos = s.primary_binlog_pos;
    rec.source_log_file = s.source_log_file;
    rec.source_log_pos = s.read_source_log_pos;
    rec.exec_log_pos = s.exec_source_log_pos;
    rec.has_delay = s.delay_known;
    rec.delay_seconds = s.delay_seconds;
    rec.detail_json = snapshot_json_locked();
    append_log(cfg, rec);
  }

  // Alert raise / clear transitions.
  if (cfg.mode == "binlog_test") {
    const bool prev_alert = prev_has && prev.alert;
    if (!prev_alert && s.alert) {
      BinlogLogRecord rec;
      rec.ts = s.scan_ts;
      rec.level = "error";
      rec.kind = "alert";
      rec.thread = "control";
      rec.errno_code = s.last_sql_errno != 0
                           ? s.last_sql_errno
                           : (s.last_io_errno != 0 ? s.last_io_errno : 0);
      rec.message = "同步告警: " + summary;
      rec.binlog_file = s.primary_binlog_file;
      rec.binlog_pos = s.primary_binlog_pos;
      rec.source_log_file = s.source_log_file;
      rec.source_log_pos = s.read_source_log_pos;
      rec.exec_log_pos = s.exec_source_log_pos;
      rec.has_delay = s.delay_known;
      rec.delay_seconds = s.delay_seconds;
      rec.detail_json = snapshot_json_locked();
      append_log(cfg, rec);
    } else if (prev_alert && !s.alert) {
      BinlogLogRecord rec;
      rec.ts = s.scan_ts;
      rec.level = "info";
      rec.kind = "recovery";
      rec.thread = "control";
      rec.message = s.manual_stop ? "同步告警已清除（已手动停止）"
                                  : "同步恢复正常";
      rec.binlog_file = s.primary_binlog_file;
      rec.binlog_pos = s.primary_binlog_pos;
      rec.source_log_file = s.source_log_file;
      rec.source_log_pos = s.read_source_log_pos;
      rec.exec_log_pos = s.exec_source_log_pos;
      rec.has_delay = s.delay_known;
      rec.delay_seconds = s.delay_seconds;
      rec.detail_json = snapshot_json_locked();
      append_log(cfg, rec);
    }
    // Connection failure transitions with exact errors.
    if (!s.primary_conn_ok && (!prev_has || prev.primary_conn_ok)) {
      BinlogLogRecord rec;
      rec.ts = s.scan_ts;
      rec.level = "error";
      rec.kind = "connection";
      rec.thread = "primary";
      rec.errno_code = s.primary_errno;
      rec.message = s.primary_error;
      rec.detail_json = snapshot_json_locked();
      append_log(cfg, rec);
    }
    if (s.primary_conn_ok && !s.primary_binlog_ok &&
        (!prev_has || prev.primary_binlog_ok)) {
      BinlogLogRecord rec;
      rec.ts = s.scan_ts;
      rec.level = "error";
      rec.kind = "connection";
      rec.thread = "primary";
      rec.message = s.primary_binlog_error;
      rec.binlog_file = s.primary_binlog_file;
      rec.binlog_pos = s.primary_binlog_pos;
      rec.detail_json = snapshot_json_locked();
      append_log(cfg, rec);
    }
    if (!s.replica_conn_ok && (!prev_has || prev.replica_conn_ok)) {
      BinlogLogRecord rec;
      rec.ts = s.scan_ts;
      rec.level = "error";
      rec.kind = "connection";
      rec.thread = "replica";
      rec.errno_code = s.replica_errno;
      rec.message = s.replica_error;
      rec.detail_json = snapshot_json_locked();
      append_log(cfg, rec);
    }
    if (s.replica_conn_ok && !s.replica_ok &&
        (!prev_has || prev.replica_ok)) {
      BinlogLogRecord rec;
      rec.ts = s.scan_ts;
      rec.level = "error";
      rec.kind = "connection";
      rec.thread = "replica";
      rec.message = s.replica_error.empty() ? "从库未配置复制通道"
                                             : s.replica_error;
      rec.detail_json = snapshot_json_locked();
      append_log(cfg, rec);
    }
    if (pause_triggered && !pause_reason_now.empty()) {
      BinlogLogRecord rec;
      rec.ts = s.scan_ts;
      rec.level = "error";
      rec.kind = "alert";
      rec.thread = "control";
      rec.message = pause_reason_now;
      rec.detail_json = snapshot_json_locked();
      append_log(cfg, rec);
    }
    // Repeated abnormal scan capture as replication kind too (compact) so
    // filtering kind=replication finds failures with exact error/positions.
    if (s.alert && !s.manual_stop) {
      BinlogLogRecord rec;
      rec.ts = s.scan_ts;
      rec.level = "error";
      rec.kind = "replication";
      if (s.last_sql_errno != 0) {
        rec.thread = "sql";
        rec.errno_code = s.last_sql_errno;
      } else if (s.last_io_errno != 0) {
        rec.thread = "io";
        rec.errno_code = s.last_io_errno;
      } else {
        rec.thread = "control";
        rec.errno_code = 0;
      }
      rec.message = summary;
      rec.binlog_file = s.primary_binlog_file;
      rec.binlog_pos = s.primary_binlog_pos;
      rec.source_log_file = s.source_log_file;
      rec.source_log_pos = s.read_source_log_pos;
      rec.exec_log_pos = s.exec_source_log_pos;
      rec.has_delay = s.delay_known;
      rec.delay_seconds = s.delay_seconds;
      rec.detail_json = snapshot_json_locked();
      append_log(cfg, rec);
    }
  }

  if (auto_skip_match != nullptr) *auto_skip_match = rule_match;
}

void BinlogSync::maybe_auto_skip_locked(const Config& cfg) {
  // One attempt per monitor iteration (rate-limited to one scan interval).
  {
    std::lock_guard<std::mutex> lock(state_mu_);
    if (!ignore_rule_.enabled || auto_skip_paused_) return;
  }
  SkipOutcome outcome = skip_error_locked(cfg, 1, true);
  // Persist counters and refresh snapshot fields.
  {
    std::lock_guard<std::mutex> lock(state_mu_);
    if (outcome.ok) {
      ++auto_skipped_total_;
      ++auto_skip_consecutive_;
    } else {
      auto_skip_paused_ = true;
      auto_skip_pause_reason_ =
          "自动跳过失败: " + (outcome.error.empty() ? "未知错误" : outcome.error);
      pause_alert_logged_for_ = auto_skip_pause_reason_;
    }
  }
  BinlogLogRecord rec;
  rec.ts = iso8601_now();
  rec.level = outcome.ok ? "info" : "error";
  rec.kind = "action";
  rec.thread = "sql";
  rec.errno_code = outcome.errno_code;
  rec.message = outcome.ok
                    ? ("自动跳过相同错误成功: " + outcome.message)
                    : ("自动跳过相同错误失败: " + outcome.error);
  rec.detail_json = snapshot_json_locked();
  append_log(cfg, rec);
  if (!outcome.ok) {
    BinlogLogRecord arec;
    arec.ts = rec.ts;
    arec.level = "error";
    arec.kind = "alert";
    arec.thread = "control";
    arec.message = auto_skip_pause_reason_;
    arec.detail_json = snapshot_json_locked();
    append_log(cfg, arec);
  }
}

void BinlogSync::record_action_log(const Config& cfg, const std::string& kind,
                                   const std::string& level,
                                   const std::string& thread, int errno_code,
                                   const std::string& message,
                                   const std::string& detail_json,
                                   const Snapshot* snap) {
  BinlogLogRecord rec;
  rec.ts = iso8601_now();
  rec.kind = kind;
  rec.level = level;
  rec.thread = thread;
  rec.errno_code = errno_code;
  rec.message = message;
  rec.detail_json = detail_json.empty() ? snapshot_json_locked() : detail_json;
  if (snap != nullptr) {
    rec.binlog_file = snap->primary_binlog_file;
    rec.binlog_pos = snap->primary_binlog_pos;
    rec.source_log_file = snap->source_log_file;
    rec.source_log_pos = snap->read_source_log_pos;
    rec.exec_log_pos = snap->exec_source_log_pos;
    rec.has_delay = snap->delay_known;
    rec.delay_seconds = snap->delay_seconds;
  }
  append_log(cfg, rec);
}

// ---------------------------------------------------------------------------
// Snapshot JSON
// ---------------------------------------------------------------------------

std::string BinlogSync::snapshot_to_json(const Snapshot& s, const Config& cfg,
                                         const IgnoreRule& rule,
                                         int auto_total, int auto_consecutive,
                                         bool auto_paused,
                                         const std::string& pause_reason) const {
  std::ostringstream os;
  os << "{\"ok\":true";
  os << ",\"mode\":" << json_quote(cfg.mode);
  os << ",\"enabled\":" << bool_json(cfg.mode == "binlog_test");
  os << ",\"manual_stop\":" << bool_json(s.manual_stop);
  os << ",\"stopped\":" << bool_json(s.manual_stop);
  os << ",\"alert\":" << bool_json(s.alert);
  os << ",\"abnormal\":" << bool_json(s.alert);
  os << ",\"alert_level\":" << json_quote(s.alert_level);
  os << ",\"alert_reasons\":[";
  for (std::size_t i = 0; i < s.alert_reasons.size(); ++i) {
    if (i) os << ",";
    os << json_quote(s.alert_reasons[i]);
  }
  os << "]";
  std::string summary;
  if (s.alert) {
    for (std::size_t i = 0; i < s.alert_reasons.size(); ++i) {
      if (i) summary += "；";
      summary += s.alert_reasons[i];
    }
  } else if (s.manual_stop) {
    summary = "已手动停止同步";
  } else if (!s.has_scan && cfg.mode != "binlog_test") {
    summary = "当前不是 binlog_test 模式";
  } else if (!s.has_scan) {
    summary = "等待首次扫描";
  } else {
    summary = "同步正常";
  }
  os << ",\"reason\":" << nullable_str(summary);
  os << ",\"summary\":" << nullable_str(summary);
  os << ",\"status\":"
     << json_quote(cfg.mode != "binlog_test"
                       ? "disabled"
                       : (s.alert ? "alert"
                                  : (s.manual_stop ? "stopped"
                                                   : (s.has_scan ? "ok"
                                                                 : "pending"))));
  os << ",\"scan_ts\":" << nullable_str(s.scan_ts);
  os << ",\"last_scan_ts\":" << nullable_str(s.scan_ts);
  os << ",\"scan_ms\":" << s.scan_ms;
  os << ",\"has_scan\":" << bool_json(s.has_scan);

  // --- flat primary fields ---
  os << ",\"primary_ok\":" << bool_json(s.primary_ok);
  os << ",\"primary_conn_ok\":" << bool_json(s.primary_conn_ok);
  os << ",\"primary_binlog_ok\":" << bool_json(s.primary_binlog_ok);
  os << ",\"primary_ms\":" << s.primary_ms;
  os << ",\"primary_error\":" << nullable_str(s.primary_error);
  os << ",\"primary_errno\":" << s.primary_errno;
  os << ",\"primary_binlog_error\":" << nullable_str(s.primary_binlog_error);
  os << ",\"primary_binlog_file\":" << nullable_str(s.primary_binlog_file);
  os << ",\"primary_binlog_pos\":" << s.primary_binlog_pos;
  os << ",\"primary_binlog_pos_text\":"
     << nullable_str(s.primary_binlog_pos_text);
  os << ",\"primary_binlog_statement\":"
     << nullable_str(s.primary_binlog_statement);
  os << ",\"primary_file\":" << nullable_str(s.primary_binlog_file);
  os << ",\"primary_pos\":" << s.primary_binlog_pos;
  os << ",\"primary_binlog_position\":"
     << json_quote(s.primary_binlog_file.empty()
                       ? ""
                       : s.primary_binlog_file + ":" +
                             std::to_string(s.primary_binlog_pos));

  // --- flat replica fields ---
  os << ",\"replica_ok\":" << bool_json(s.replica_ok);
  os << ",\"replica_conn_ok\":" << bool_json(s.replica_conn_ok);
  os << ",\"replica_ms\":" << s.replica_ms;
  os << ",\"replica_error\":" << nullable_str(s.replica_error);
  os << ",\"replica_errno\":" << s.replica_errno;
  os << ",\"channel_found\":" << bool_json(s.channel_found);
  os << ",\"channel_name\":" << nullable_str(s.channel_name);
  os << ",\"source_host\":" << nullable_str(s.source_host);
  os << ",\"source_port\":" << s.source_port;
  os << ",\"source_user\":" << nullable_str(s.source_user);
  os << ",\"source_uuid\":" << nullable_str(s.source_uuid);
  os << ",\"source_log_file\":" << nullable_str(s.source_log_file);
  os << ",\"replica_source_log_file\":" << nullable_str(s.source_log_file);
  os << ",\"read_source_log_pos\":" << s.read_source_log_pos;
  os << ",\"replica_read_pos\":" << s.read_source_log_pos;
  os << ",\"relay_source_log_file\":"
     << nullable_str(s.relay_source_log_file);
  os << ",\"exec_source_log_pos\":" << s.exec_source_log_pos;
  os << ",\"replica_exec_pos\":" << s.exec_source_log_pos;
  os << ",\"io_running\":" << json_quote(s.io_running);
  os << ",\"sql_running\":" << json_quote(s.sql_running);
  os << ",\"replica_io_running\":" << json_quote(s.io_running);
  os << ",\"replica_sql_running\":" << json_quote(s.sql_running);
  os << ",\"io_ok\":" << bool_json(s.io_ok);
  os << ",\"sql_ok\":" << bool_json(s.sql_ok);
  os << ",\"io_running_bool\":" << bool_json(s.io_ok);
  os << ",\"sql_running_bool\":" << bool_json(s.sql_ok);
  os << ",\"sql_running_state\":" << nullable_str(s.sql_running_state);
  if (s.delay_known) {
    os << ",\"delay_seconds\":" << s.delay_seconds;
    os << ",\"seconds_behind_source\":" << s.delay_seconds;
  } else {
    os << ",\"delay_seconds\":null";
    os << ",\"seconds_behind_source\":null";
  }
  os << ",\"delay_known\":" << bool_json(s.delay_known);
  os << ",\"last_io_errno\":" << s.last_io_errno;
  os << ",\"last_io_error\":" << nullable_str(s.last_io_error);
  os << ",\"last_sql_errno\":" << s.last_sql_errno;
  os << ",\"last_sql_error\":" << nullable_str(s.last_sql_error);
  os << ",\"coordinator_sql_error\":"
     << nullable_str(s.coordinator_sql_error);
  os << ",\"worker_error\":" << nullable_str(s.worker_error);
  os << ",\"worker_service_state\":"
     << nullable_str(s.worker_service_state);
  os << ",\"failed_gtid\":" << nullable_str(s.failed_gtid);
  os << ",\"auto_position\":" << nullable_str(s.auto_position);
  os << ",\"gtid_mode\":" << nullable_str(s.gtid_mode);
  os << ",\"executed_gtid_set\":" << nullable_str(s.executed_gtid_set);
  os << ",\"retrieved_gtid_set\":" << nullable_str(s.retrieved_gtid_set);
  if (s.log_gap_known) {
    os << ",\"log_gap_bytes\":" << s.log_gap_bytes;
  } else {
    os << ",\"log_gap_bytes\":null";
  }

  // --- nested primary ---
  os << ",\"primary\":{\"ok\":" << bool_json(s.primary_ok)
     << ",\"conn_ok\":" << bool_json(s.primary_conn_ok)
     << ",\"binlog_ok\":" << bool_json(s.primary_binlog_ok)
     << ",\"ms\":" << s.primary_ms
     << ",\"error\":" << nullable_str(s.primary_error)
     << ",\"host\":" << json_quote(cfg.primary.host)
     << ",\"port\":" << cfg.primary.port
     << ",\"user\":" << json_quote(cfg.primary.user)
     << ",\"engine\":" << json_quote(cfg.primary.engine)
     << ",\"alias\":" << json_quote(cfg.primary.alias)
     << ",\"binlog\":{\"ok\":" << bool_json(s.primary_binlog_ok)
     << ",\"file\":" << nullable_str(s.primary_binlog_file)
     << ",\"position\":" << s.primary_binlog_pos
     << ",\"statement\":" << nullable_str(s.primary_binlog_statement)
     << ",\"error\":" << nullable_str(s.primary_binlog_error) << "}}";

  // --- nested replica ---
  os << ",\"replica\":{\"ok\":" << bool_json(s.replica_ok)
     << ",\"conn_ok\":" << bool_json(s.replica_conn_ok)
     << ",\"ms\":" << s.replica_ms
     << ",\"error\":" << nullable_str(s.replica_error)
     << ",\"errno\":" << s.replica_errno
     << ",\"host\":" << json_quote(cfg.mirror.host)
     << ",\"port\":" << cfg.mirror.port
     << ",\"user\":" << json_quote(cfg.mirror.user)
     << ",\"engine\":" << json_quote(cfg.mirror.engine)
     << ",\"alias\":" << json_quote(cfg.mirror.alias)
     << ",\"channel_found\":" << bool_json(s.channel_found)
     << ",\"channel_name\":" << nullable_str(s.channel_name)
     << ",\"source_host\":" << nullable_str(s.source_host)
     << ",\"source_port\":" << s.source_port
     << ",\"source_user\":" << nullable_str(s.source_user)
     << ",\"source_log_file\":" << nullable_str(s.source_log_file)
     << ",\"read_source_log_pos\":" << s.read_source_log_pos
     << ",\"exec_source_log_pos\":" << s.exec_source_log_pos
     << ",\"relay_source_log_file\":"
     << nullable_str(s.relay_source_log_file)
     << ",\"io_running\":" << json_quote(s.io_running)
     << ",\"sql_running\":" << json_quote(s.sql_running)
     << ",\"sql_running_state\":" << nullable_str(s.sql_running_state)
     << ",\"delay_seconds\":"
     << (s.delay_known ? std::to_string(s.delay_seconds)
                       : std::string("null"))
     << ",\"last_io_errno\":" << s.last_io_errno
     << ",\"last_io_error\":" << nullable_str(s.last_io_error)
     << ",\"last_sql_errno\":" << s.last_sql_errno
     << ",\"last_sql_error\":" << nullable_str(s.last_sql_error)
     << ",\"worker_error\":" << nullable_str(s.worker_error)
     << ",\"failed_gtid\":" << nullable_str(s.failed_gtid)
     << ",\"gtid_mode\":" << nullable_str(s.gtid_mode)
     << ",\"auto_position\":" << nullable_str(s.auto_position) << "}";

  // --- config without password ---
  os << ",\"config\":{\"source_user\":"
     << json_quote(cfg.binlog_source_user)
     << ",\"source_host\":" << json_quote(cfg.primary.host)
     << ",\"source_port\":" << cfg.primary.port
     << ",\"source_log_file\":"
     << json_quote(cfg.binlog_source_log_file)
     << ",\"source_log_pos\":" << cfg.binlog_source_log_pos
     << ",\"source_password\":"
     << json_quote(cfg.binlog_source_password.empty() ? "" : "********")
     << ",\"source_password_set\":"
     << bool_json(!cfg.binlog_source_password.empty())
     << ",\"monitor_interval_ms\":" << cfg.binlog_monitor_interval_ms
     << ",\"delay_alert_s\":" << cfg.binlog_delay_alert_s << "}";
  // Also expose the key config knobs flat for simple consumers/tests.
  // Note: top-level source_log_file/source_log_pos above are the replica's
  // current replication status; configured start values live under config and
  // binlog_source_* below.
  os << ",\"binlog_source_user\":" << json_quote(cfg.binlog_source_user);
  os << ",\"binlog_source_log_file\":"
     << json_quote(cfg.binlog_source_log_file);
  os << ",\"binlog_source_log_pos\":" << cfg.binlog_source_log_pos;
  os << ",\"configured_log_file\":"
     << json_quote(cfg.binlog_source_log_file);
  os << ",\"configured_log_pos\":" << cfg.binlog_source_log_pos;
  os << ",\"source_password_set\":"
     << bool_json(!cfg.binlog_source_password.empty());
  os << ",\"monitor_interval_ms\":" << cfg.binlog_monitor_interval_ms;
  os << ",\"delay_alert_s\":" << cfg.binlog_delay_alert_s;

  // --- ignored error / auto-skip state ---
  if (rule.enabled) {
    std::ostringstream rule_json;
    rule_json << "{\"enabled\":true,\"thread\":" << json_quote(rule.thread)
              << ",\"errno\":" << rule.errno_code
              << ",\"signature\":" << json_quote(rule.signature)
              << ",\"message\":" << json_quote(rule.raw_message)
              << ",\"raw_example\":" << json_quote(rule.raw_message)
              << ",\"created_ts\":" << json_quote(rule.created_ts) << "}";
    os << ",\"ignored\":" << rule_json.str();
    os << ",\"ignore_rule\":" << rule_json.str();
  } else {
    os << ",\"ignored\":null,\"ignore_rule\":null";
  }
  os << ",\"ignored_enabled\":" << bool_json(rule.enabled);
  os << ",\"auto_skipped_count\":" << auto_total;
  os << ",\"auto_skip_consecutive\":" << auto_consecutive;
  os << ",\"auto_skip_paused\":" << bool_json(auto_paused);
  os << ",\"auto_skip_pause_reason\":" << nullable_str(pause_reason);
  os << ",\"last_error_signature\":"
     << nullable_str((rule.enabled && auto_consecutive > 0)
                         ? rule.signature
                         : std::string());
  os << ",\"logs_store\":{\"available\":"
     << bool_json(log_store_.is_open()) << ",\"path\":"
     << json_quote(log_store_.path()) << "}";
  os << "}";
  return os.str();
}

std::string BinlogSync::snapshot_json_locked() const {
  Snapshot s;
  IgnoreRule rule;
  int total = 0, consec = 0;
  bool paused = false;
  std::string pause_reason;
  {
    std::lock_guard<std::mutex> lock(state_mu_);
    s = snapshot_;
    rule = ignore_rule_;
    total = auto_skipped_total_;
    consec = auto_skip_consecutive_;
    paused = auto_skip_paused_;
    pause_reason = auto_skip_pause_reason_;
  }
  const Config cfg = config();
  return snapshot_to_json(s, cfg, rule, total, consec, paused, pause_reason);
}

std::string BinlogSync::snapshot_json() const {
  return snapshot_json_locked();
}

bool BinlogSync::has_scan() const {
  std::lock_guard<std::mutex> lock(state_mu_);
  return snapshot_.has_scan;
}

// ---------------------------------------------------------------------------
// Replica control helpers
// ---------------------------------------------------------------------------

std::string BinlogSync::resolve_config_path(const Config& cfg) const {
  if (!cfg.config_file.empty()) return cfg.config_file;
  const char* env = std::getenv("PROXY_CONFIG");
  if (env != nullptr && env[0] != '\0') return env;
  if (!cfg.data_dir.empty()) return cfg.data_dir + "/proxy.ini";
  return "proxy.ini";
}

namespace {

struct CommandResult {
  bool ok = false;
  int errno_code = 0;
  std::string error;
};

CommandResult run_replica_command(MYSQL* m, const std::string& primary_sql,
                                  const std::string& fallback_sql) {
  CommandResult r;
  if (raw_exec(m, primary_sql, &r.errno_code, &r.error)) {
    r.ok = true;
    return r;
  }
  if (r.errno_code == 1064 && !fallback_sql.empty()) {
    CommandResult r2;
    if (raw_exec(m, fallback_sql, &r2.errno_code, &r2.error)) {
      r2.ok = true;
      return r2;
    }
    return r2;
  }
  return r;
}

void poll_replica_status(MYSQL* m, int max_ms, StatusRow* out_row,
                         bool* ok, int* err_code, std::string* err) {
  *ok = false;
  const auto started = std::chrono::steady_clock::now();
  const auto deadline = started + std::chrono::milliseconds(max_ms);
  while (true) {
    RawResult res;
    StatusRow row;
    int ec = 0;
    std::string em;
    if (query_replica_status(m, &res, &row, &ec, &em)) {
      *out_row = row;
      *ok = true;
      const std::string io = row.get({"Replica_IO_Running", "Slave_IO_Running"});
      const std::string sql = row.get({"Replica_SQL_Running", "Slave_SQL_Running"});
      const int ioe = parse_int_or(row.get({"Last_IO_Errno"}), 0);
      const int sqle = parse_int_or(row.get({"Last_SQL_Errno"}), 0);
      const auto now = std::chrono::steady_clock::now();
      const auto elapsed =
          std::chrono::duration_cast<std::chrono::milliseconds>(now - started)
              .count();
      if ((lower_copy(io) == "yes" && lower_copy(sql) == "yes" && ioe == 0 &&
           sqle == 0) ||
          ((ioe != 0 || sqle != 0) && elapsed >= 300) || now >= deadline) {
        return;
      }
    } else {
      *err_code = ec;
      *err = em;
    }
    if (std::chrono::steady_clock::now() >= deadline) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
}

}  // namespace

BinlogSync::SkipOutcome BinlogSync::skip_error_locked(const Config& cfg,
                                                       int count,
                                                       bool automatic) {
  (void)automatic;
  SkipOutcome out;
  Snapshot snap;
  {
    std::lock_guard<std::mutex> lock(state_mu_);
    snap = snapshot_;
  }
  if (!snap.has_scan) {
    scan_locked(cfg, nullptr);
    std::lock_guard<std::mutex> lock(state_mu_);
    snap = snapshot_;
  }
  if (!snap.channel_found) {
    out.error = snap.replica_error.empty() ? "从库未配置复制通道"
                                           : snap.replica_error;
    out.errno_code = snap.last_sql_errno;
    return out;
  }
  const bool io_bad = !snap.io_ok && !snap.io_running.empty();
  const bool sql_has_error = snap.last_sql_errno != 0 ||
                             !snap.last_sql_error.empty();
  if (snap.last_sql_errno == 0 && snap.sql_ok) {
    out.error = "当前没有 SQL 复制错误可跳过";
    return out;
  }
  if (!sql_has_error && (snap.last_io_errno != 0 || io_bad)) {
    out.error = "当前为 IO/连接错误，跳过事件无法修复 IO 线程错误，请先检查主库连接与复制账号权限: " +
                fmt_mysql_err(snap.last_io_errno, snap.last_io_error);
    out.errno_code = snap.last_io_errno;
    return out;
  }
  if (!sql_has_error) {
    out.error = "当前没有 SQL 复制错误可跳过";
    return out;
  }
  out.errno_code = snap.last_sql_errno;

  int err_code = 0;
  std::string err;
  MYSQL* m = raw_connect(cfg.mirror, cfg, 2, &err, &err_code);
  if (m == nullptr) {
    out.error = sanitize(
        cfg, "连接从库失败: " + fmt_mysql_err(err_code, err));
    return out;
  }
  auto close_m = [&]() {
    if (m != nullptr) {
      mysql_close(m);
      m = nullptr;
    }
  };
  std::string gtid_mode;
  query_gtid_mode(m, &gtid_mode);
  if (gtid_mode.empty()) gtid_mode = snap.gtid_mode;
  const bool gtid_on = lower_copy(gtid_mode) == "on";
  out.method = gtid_on ? "gtid" : "skip_counter";

  bool was_sql_running = lower_copy(snap.sql_running) == "yes";
  auto restore_running = [&]() {
    if (!was_sql_running) return;
    CommandResult r = run_replica_command(
        m, "START REPLICA SQL_THREAD", "START SLAVE SQL_THREAD");
    (void)r;
  };

  if (gtid_on) {
    int done = 0;
    for (int i = 0; i < count; ++i) {
      Snapshot cur;
      {
        std::lock_guard<std::mutex> lock(state_mu_);
        cur = snapshot_;
      }
      std::string gtid = cur.failed_gtid;
      if (!valid_binlog_gtid(gtid)) {
        gtid = first_missing_gtid(cur.retrieved_gtid_set,
                                  cur.executed_gtid_set);
      }
      if (!valid_binlog_gtid(gtid)) {
        gtid = extract_gtid_from_text(cur.last_sql_error);
      }
      if (!valid_binlog_gtid(gtid)) {
        out.error =
            "无法确定失败事务的 GTID，不能跳过错误（需要 GTID 格式 uuid:seq）";
        restore_running();
        close_m();
        scan_locked(cfg, nullptr);
        return out;
      }
      out.gtid = gtid;
      const bool running_now = lower_copy(cur.sql_running) == "yes";
      if (running_now) {
        CommandResult stop_r = run_replica_command(
            m, "STOP REPLICA SQL_THREAD", "STOP SLAVE SQL_THREAD");
        if (!stop_r.ok) {
          out.error = sanitize(
              cfg, "停止 SQL 线程失败: " +
                       fmt_mysql_err(stop_r.errno_code, stop_r.error));
          close_m();
          scan_locked(cfg, nullptr);
          return out;
        }
      }
      const std::string esc = escape_raw(m, gtid);
      bool gtid_next_set = false;
      auto reset_gtid_next = [&]() {
        CommandResult rr;
        rr = run_replica_command(m, "SET GTID_NEXT='AUTOMATIC'",
                                 "SET GTID_NEXT = 'AUTOMATIC'");
        if (!rr.ok) {
          // Retry directly once; an invalid session must not poison the next
          // connection either.
          raw_exec(m, "SET GTID_NEXT='AUTOMATIC'", nullptr, nullptr);
        }
      };
      CommandResult r = run_replica_command(
          m, "SET GTID_NEXT='" + esc + "'", "SET GTID_NEXT='" + esc + "'");
      if (!r.ok) {
        out.error = sanitize(
            cfg, "设置 GTID_NEXT 失败: " +
                     fmt_mysql_err(r.errno_code, r.error));
        reset_gtid_next();
        restore_running();
        close_m();
        scan_locked(cfg, nullptr);
        return out;
      }
      gtid_next_set = true;
      CommandResult rb = run_replica_command(m, "BEGIN", "BEGIN");
      if (!rb.ok) {
        out.error = sanitize(
            cfg, "注入空事务 BEGIN 失败: " +
                     fmt_mysql_err(rb.errno_code, rb.error));
        if (gtid_next_set) reset_gtid_next();
        restore_running();
        close_m();
        scan_locked(cfg, nullptr);
        return out;
      }
      CommandResult rc = run_replica_command(m, "COMMIT", "COMMIT");
      if (!rc.ok) {
        out.error = sanitize(
            cfg, "注入空事务 COMMIT 失败: " +
                     fmt_mysql_err(rc.errno_code, rc.error));
        if (gtid_next_set) reset_gtid_next();
        restore_running();
        close_m();
        scan_locked(cfg, nullptr);
        return out;
      }
      if (gtid_next_set) reset_gtid_next();
      CommandResult rs = run_replica_command(
          m, "START REPLICA SQL_THREAD", "START SLAVE SQL_THREAD");
      if (!rs.ok) {
        out.error = sanitize(
            cfg, "启动 SQL 线程失败: " +
                     fmt_mysql_err(rs.errno_code, rs.error));
        restore_running();
        close_m();
        scan_locked(cfg, nullptr);
        return out;
      }
      StatusRow polled;
      bool poll_ok = false;
      int pe = 0;
      std::string pem;
      poll_replica_status(m, 1000, &polled, &poll_ok, &pe, &pem);
      ++done;
      if (i + 1 >= count) break;
      // Refresh state for the next skip (count > 1).
      close_m();
      scan_locked(cfg, nullptr);
      Snapshot next;
      {
        std::lock_guard<std::mutex> lock(state_mu_);
        next = snapshot_;
      }
      if (next.last_sql_errno == 0 && lower_copy(next.sql_running) == "yes" &&
          next.last_sql_error.empty()) {
        break;
      }
      m = raw_connect(cfg.mirror, cfg, 2, &err, &err_code);
      if (m == nullptr) {
        out.error = sanitize(
            cfg, "重新连接从库失败: " + fmt_mysql_err(err_code, err));
        close_m();
        scan_locked(cfg, nullptr);
        return out;
      }
    }
    close_m();
    scan_locked(cfg, nullptr);
    out.ok = true;
    out.skipped = done > 0;
    out.skipped_count = done;
    out.message = "已跳过 " + std::to_string(done) +
                  " 个 SQL 复制错误事务（GTID 模式: 注入空事务 " +
                  (out.gtid.empty() ? std::string("?") : out.gtid) + "）";
    return out;
  }

  // Non-GTID mode: SET GLOBAL SQL_SLAVE_SKIP_COUNTER requires SQL thread
  // stopped (and is ignored under GTID, which is handled above).
  if (was_sql_running) {
    CommandResult stop_r = run_replica_command(
        m, "STOP REPLICA SQL_THREAD", "STOP SLAVE SQL_THREAD");
    if (!stop_r.ok) {
      out.error = sanitize(
          cfg, "停止 SQL 线程失败: " +
                   fmt_mysql_err(stop_r.errno_code, stop_r.error));
      close_m();
      scan_locked(cfg, nullptr);
      return out;
    }
  }
  const std::string skip_sql =
      "SET GLOBAL SQL_SLAVE_SKIP_COUNTER = " + std::to_string(count);
  CommandResult skip_r;
  if (!raw_exec(m, skip_sql, &skip_r.errno_code, &skip_r.error)) {
    out.error = sanitize(
        cfg, "设置 SQL_SLAVE_SKIP_COUNTER 失败: " +
                 fmt_mysql_err(skip_r.errno_code, skip_r.error));
    restore_running();
    close_m();
    scan_locked(cfg, nullptr);
    return out;
  }
  CommandResult start_r = run_replica_command(
      m, "START REPLICA SQL_THREAD", "START SLAVE SQL_THREAD");
  if (!start_r.ok) {
    out.error = sanitize(
        cfg, "启动 SQL 线程失败: " +
                 fmt_mysql_err(start_r.errno_code, start_r.error));
    restore_running();
    close_m();
    scan_locked(cfg, nullptr);
    return out;
  }
  StatusRow polled;
  bool poll_ok = false;
  int pe = 0;
  std::string pem;
  poll_replica_status(m, 1000, &polled, &poll_ok, &pe, &pem);
  close_m();
  scan_locked(cfg, nullptr);
  out.ok = true;
  out.skipped = true;
  out.skipped_count = count;
  out.message = "已跳过 " + std::to_string(count) +
                " 个 SQL 复制错误事件（SQL_SLAVE_SKIP_COUNTER）";
  return out;
}

std::string BinlogSync::skip_error(int count) {
  const Config cfg = config();
  if (cfg.mode != "binlog_test") {
    return "{\"ok\":false,\"error\":\"当前不是 mode=binlog_test，无法控制 binlog 同步\"}";
  }
  if (count < 1 || count > 100000) {
    return "{\"ok\":false,\"error\":\"count 必须是 1..100000 的整数\"}";
  }
  std::lock_guard<std::recursive_mutex> op(op_mu_);
  SkipOutcome out = skip_error_locked(cfg, count, false);
  {
    std::lock_guard<std::mutex> lock(state_mu_);
    if (out.ok) {
      auto_skip_consecutive_ = 0;
      auto_skip_paused_ = false;
      auto_skip_pause_reason_.clear();
      pause_alert_logged_for_.clear();
    }
  }
  Snapshot snap;
  {
    std::lock_guard<std::mutex> lock(state_mu_);
    snap = snapshot_;
  }
  std::ostringstream detail;
  detail << "{\"action\":\"skip_error\",\"count\":" << count
         << ",\"method\":" << json_quote(out.method)
         << ",\"gtid\":" << nullable_str(out.gtid)
         << ",\"skipped_count\":" << out.skipped_count
         << ",\"ok\":" << bool_json(out.ok)
         << ",\"message\":" << json_quote(out.message)
         << ",\"error\":" << nullable_str(out.error) << "}";
  record_action_log(cfg, "action", out.ok ? "info" : "error", "sql",
                    out.errno_code,
                    out.ok ? ("跳过错误: " + out.message)
                           : ("跳过错误失败: " + out.error),
                    detail.str(), &snap);
  std::ostringstream os;
  os << "{\"ok\":" << bool_json(out.ok)
     << ",\"message\":" << json_quote(out.message)
     << ",\"error\":" << nullable_str(out.error)
     << ",\"count\":" << count
     << ",\"skipped\":" << bool_json(out.skipped)
     << ",\"skipped_count\":" << out.skipped_count
     << ",\"method\":" << json_quote(out.method)
     << ",\"gtid\":" << nullable_str(out.gtid)
     << ",\"snapshot\":" << snapshot_json_locked() << "}";
  return os.str();
}

std::string BinlogSync::ignore_same_error(bool enabled) {
  const Config cfg = config();
  if (!enabled) return clear_ignore();
  if (cfg.mode != "binlog_test") {
    return "{\"ok\":false,\"error\":\"当前不是 mode=binlog_test，无法控制 binlog 同步\"}";
  }
  std::lock_guard<std::recursive_mutex> op(op_mu_);
  Snapshot snap;
  {
    std::lock_guard<std::mutex> lock(state_mu_);
    snap = snapshot_;
  }
  if (!snap.channel_found) {
    return "{\"ok\":false,\"error\":\"从库未配置复制通道，无法忽略复制错误\"}";
  }
  const bool sql_has_error =
      snap.last_sql_errno != 0 || !snap.last_sql_error.empty();
  if (snap.last_sql_errno == 0 && snap.sql_ok) {
    return "{\"ok\":false,\"error\":\"当前没有 SQL 复制错误可忽略\"}";
  }
  if (!sql_has_error) {
    if (snap.last_io_errno != 0 || !snap.io_ok) {
      return "{\"ok\":false,\"error\":\"当前只有 IO/连接错误，忽略相同错误仅适用于 SQL 复制错误，请先修复主库连接/复制账号\"}";
    }
    return "{\"ok\":false,\"error\":\"当前没有 SQL 复制错误可忽略\"}";
  }
  const std::string raw = snap.last_sql_error.empty()
                              ? ("SQL error " + std::to_string(snap.last_sql_errno))
                              : snap.last_sql_error;
  IgnoreRule rule;
  rule.enabled = true;
  rule.thread = "SQL";
  rule.errno_code = snap.last_sql_errno;
  rule.signature = binlog_error_signature("SQL", rule.errno_code, raw);
  rule.raw_message = raw;
  rule.created_ts = iso8601_now();
  {
    std::lock_guard<std::mutex> lock(state_mu_);
    ignore_rule_ = rule;
    auto_skipped_total_ = 0;
    auto_skip_consecutive_ = 0;
    auto_skip_paused_ = false;
    auto_skip_pause_reason_.clear();
    pause_alert_logged_for_.clear();
  }
  std::ostringstream detail;
  detail << "{\"action\":\"ignore_same_error\",\"thread\":\"SQL\",\"errno\":"
         << rule.errno_code << ",\"signature\":" << json_quote(rule.signature)
         << ",\"raw_example\":" << json_quote(rule.raw_message)
         << ",\"ok\":true}";
  record_action_log(cfg, "action", "info", "control", rule.errno_code,
                    "启用忽略相同错误: errno=" +
                        std::to_string(rule.errno_code) + " signature=" +
                        rule.signature,
                    detail.str(), &snap);
  std::ostringstream os;
  os << "{\"ok\":true,\"message\":\"已启用忽略相同 SQL 错误（仅内存规则，重启后清除）\""
     << ",\"ignored\":{\"enabled\":true,\"thread\":\"SQL\",\"errno\":"
     << rule.errno_code << ",\"signature\":" << json_quote(rule.signature)
     << ",\"message\":" << json_quote(rule.raw_message)
     << ",\"raw_example\":" << json_quote(rule.raw_message)
     << ",\"created_ts\":" << json_quote(rule.created_ts) << "}"
     << ",\"snapshot\":" << snapshot_json_locked() << "}";
  return os.str();
}

std::string BinlogSync::clear_ignore() {
  const Config cfg = config();
  if (cfg.mode != "binlog_test") {
    return "{\"ok\":false,\"error\":\"当前不是 mode=binlog_test，无法控制 binlog 同步\"}";
  }
  std::lock_guard<std::recursive_mutex> op(op_mu_);
  Snapshot snap;
  {
    std::lock_guard<std::mutex> lock(state_mu_);
    ignore_rule_ = IgnoreRule();
    auto_skipped_total_ = 0;
    auto_skip_consecutive_ = 0;
    auto_skip_paused_ = false;
    auto_skip_pause_reason_.clear();
    pause_alert_logged_for_.clear();
    snap = snapshot_;
  }
  record_action_log(cfg, "action", "info", "control", 0,
                    "取消忽略相同错误并重置自动跳过计数",
                    "{\"action\":\"clear_ignore\",\"ok\":true}", &snap);
  std::ostringstream os;
  os << "{\"ok\":true,\"message\":\"已取消忽略相同错误并重置自动跳过计数\""
     << ",\"ignored\":null,\"snapshot\":" << snapshot_json_locked() << "}";
  return os.str();
}

std::string BinlogSync::start_sync() {
  const Config cfg = config();
  if (cfg.mode != "binlog_test") {
    return "{\"ok\":false,\"error\":\"当前不是 mode=binlog_test，无法控制 binlog 同步\"}";
  }
  std::lock_guard<std::recursive_mutex> op(op_mu_);
  int err_code = 0;
  std::string err;
  MYSQL* m = raw_connect(cfg.mirror, cfg, 2, &err, &err_code);
  bool ok = false;
  std::string error_msg;
  if (m == nullptr) {
    error_msg = "连接从库失败: " + fmt_mysql_err(err_code, err);
  } else {
    CommandResult r = run_replica_command(m, "START REPLICA", "START SLAVE");
    if (!r.ok) {
      error_msg = "启动复制失败: " + fmt_mysql_err(r.errno_code, r.error);
    } else {
      ok = true;
    }
    if (ok) {
      StatusRow polled;
      bool poll_ok = false;
      int pe = 0;
      std::string pem;
      poll_replica_status(m, 1000, &polled, &poll_ok, &pe, &pem);
    }
    mysql_close(m);
  }
  if (ok) {
    std::lock_guard<std::mutex> lock(state_mu_);
    snapshot_.manual_stop = false;
  }
  scan_locked(cfg, nullptr);
  Snapshot snap;
  {
    std::lock_guard<std::mutex> lock(state_mu_);
    snap = snapshot_;
  }
  error_msg = sanitize(cfg, error_msg);
  record_action_log(cfg, "action", ok ? "info" : "error", "control",
                    ok ? 0 : err_code,
                    ok ? "开启/继续同步（START REPLICA）成功"
                       : ("开启/继续同步失败: " + error_msg),
                    "{\"action\":\"start\"}", &snap);
  std::ostringstream os;
  os << "{\"ok\":" << bool_json(ok)
     << ",\"message\":"
     << json_quote(ok ? "已执行 START REPLICA" : std::string("启动失败"))
     << ",\"error\":" << nullable_str(error_msg)
     << ",\"manual_stop\":" << bool_json(false)
     << ",\"alert\":" << bool_json(snap.alert)
     << ",\"reason\":" << nullable_str(snap.alert_reasons.empty()
                                           ? (snap.manual_stop ? "已手动停止同步"
                                                               : std::string())
                                           : snap.alert_reasons[0])
     << ",\"snapshot\":" << snapshot_json_locked() << "}";
  return os.str();
}

std::string BinlogSync::stop_sync() {
  const Config cfg = config();
  if (cfg.mode != "binlog_test") {
    return "{\"ok\":false,\"error\":\"当前不是 mode=binlog_test，无法控制 binlog 同步\"}";
  }
  std::lock_guard<std::recursive_mutex> op(op_mu_);
  int err_code = 0;
  std::string err;
  MYSQL* m = raw_connect(cfg.mirror, cfg, 2, &err, &err_code);
  bool ok = false;
  std::string error_msg;
  if (m == nullptr) {
    error_msg = "连接从库失败: " + fmt_mysql_err(err_code, err);
  } else {
    CommandResult r = run_replica_command(m, "STOP REPLICA", "STOP SLAVE");
    if (!r.ok) {
      error_msg = "停止复制失败: " + fmt_mysql_err(r.errno_code, r.error);
    } else {
      ok = true;
      StatusRow polled;
      bool poll_ok = false;
      int pe = 0;
      std::string pem;
      poll_replica_status(m, 500, &polled, &poll_ok, &pe, &pem);
    }
    mysql_close(m);
  }
  if (ok) {
    std::lock_guard<std::mutex> lock(state_mu_);
    snapshot_.manual_stop = true;
  }
  scan_locked(cfg, nullptr);
  Snapshot snap;
  {
    std::lock_guard<std::mutex> lock(state_mu_);
    snap = snapshot_;
  }
  error_msg = sanitize(cfg, error_msg);
  record_action_log(cfg, "action", ok ? "info" : "error", "control",
                    ok ? 0 : err_code,
                    ok ? "停止同步（STOP REPLICA）成功，manual_stop=true"
                       : ("停止同步失败: " + error_msg),
                    "{\"action\":\"stop\"}", &snap);
  std::ostringstream os;
  os << "{\"ok\":" << bool_json(ok)
     << ",\"message\":"
     << json_quote(ok ? "已停止同步（不会自动恢复，请点击开始/继续同步）"
                      : std::string("停止失败"))
     << ",\"error\":" << nullable_str(error_msg)
     << ",\"manual_stop\":" << bool_json(ok)
     << ",\"alert\":" << bool_json(snap.alert)
     << ",\"snapshot\":" << snapshot_json_locked() << "}";
  return os.str();
}

std::string BinlogSync::fetch_primary() {
  const Config cfg = config();
  std::lock_guard<std::recursive_mutex> op(op_mu_);
  Config short_cfg = cfg;
  short_cfg.connect_timeout_sec = 2;
  short_cfg.read_background_ms = 3000;
  short_cfg.write_timeout_ms = 3000;
  UpstreamConnection conn;
  std::string err;
  BackendConfig primary_probe = cfg.primary;
  primary_probe.db.clear();
  const bool connected = conn.connect(primary_probe, short_cfg, &err, false);
  std::string file, pos_text, statement, error;
  long long pos_num = 0;
  bool ok = false;
  int err_code = 0;
  if (!connected) {
    const std::size_t ep = err.rfind("(errno ");
    if (ep != std::string::npos) {
      err_code = parse_int_or(
          err.substr(ep + 7, err.find(')', ep + 7) - (ep + 7)), 0);
    }
    error = sanitize(cfg, "主库连接失败: " + err);
  } else {
    BinlogPosition bp = capture_binlog_position(&conn, "");
    conn.disconnect();
    if (bp.found) {
      ok = true;
      if (!bp.file_and_position.empty()) file = bp.file_and_position[0];
      if (bp.file_and_position.size() > 1) pos_text = bp.file_and_position[1];
      statement = bp.statement;
      int64_t v = 0;
      if (parse_i64(pos_text, &v)) pos_num = static_cast<long long>(v);
      if (pos_num < 0) pos_num = 0;
    } else {
      error = sanitize(cfg, "获取主库 binlog 位点失败: " +
                               (bp.error.empty() ? "empty result" : bp.error));
      const std::string low = lower_copy(error);
      if (low.find("empty result") != std::string::npos ||
          low.find("not using binary logging") != std::string::npos ||
          low.find("binary logging") != std::string::npos) {
        error = sanitize(cfg, "主库未开启 binlog/无法获取 binlog 位点: " +
                                  (bp.error.empty() ? "empty result"
                                                    : bp.error));
      }
    }
  }
  Snapshot snap;
  {
    std::lock_guard<std::mutex> lock(state_mu_);
    snap = snapshot_;
  }
  std::ostringstream detail;
  detail << "{\"action\":\"fetch_primary\",\"file\":" << json_quote(file)
         << ",\"position\":" << pos_num << ",\"statement\":"
         << nullable_str(statement) << ",\"ok\":" << bool_json(ok)
         << ",\"error\":" << nullable_str(error) << "}";
  record_action_log(cfg, "action", ok ? "info" : "error", "control",
                    ok ? 0 : err_code,
                    ok ? ("从主库获取 binlog 位点: " + file + ":" + pos_text)
                       : error,
                    detail.str(), &snap);
  std::ostringstream os;
  os << "{\"ok\":" << bool_json(ok)
     << ",\"file\":" << json_quote(file)
     << ",\"position\":" << pos_num
     << ",\"position_text\":" << json_quote(pos_text)
     << ",\"raw_position\":" << json_quote(pos_text)
     << ",\"statement\":" << nullable_str(statement)
     << ",\"error\":" << nullable_str(error)
     << ",\"message\":"
     << json_quote(ok ? ("已获取主库 binlog 位点 " + file + ":" + pos_text)
                      : std::string("获取失败"))
     << "}";
  return os.str();
}

BinlogSourceApplyResult BinlogSync::apply_replication_source_locked(
    const Config& cfg, const std::string& user, const std::string& password,
    const std::string& log_file, long long log_pos, bool start) {
  BinlogSourceApplyResult res;
  int err_code = 0;
  std::string err;
  MYSQL* m = raw_connect(cfg.mirror, cfg, 2, &err, &err_code);
  if (m == nullptr) {
    res.error = sanitize(
        cfg, "连接从库失败: " + fmt_mysql_err(err_code, err));
    return res;
  }
  auto finish = [&]() {
    if (m != nullptr) {
      mysql_close(m);
      m = nullptr;
    }
  };
  query_gtid_mode(m, &res.gtid_mode);
  if (lower_copy(res.gtid_mode) != "on") {
    res.error = sanitize(
        cfg,
        "从库 gtid_mode=" + (res.gtid_mode.empty() ? std::string("<未知>")
                                                    : res.gtid_mode) +
            "，无法复制启用了 GTID 的 Wodenbase 主库（WB_LOG_BIN=ON 时 "
            "gtid_mode=ON）；请先在从库设置 gtid_mode=ON、"
            "enforce_gtid_consistency=ON 并重启 MySQL 后再应用同步配置");
    finish();
    return res;
  }
  // Capture whether replication was running before we stop it, so a failed
  // CHANGE can restore the previous channel state.
  RawResult probe_res;
  StatusRow before;
  int pe = 0;
  std::string pem;
  bool was_running = false;
  if (query_replica_status(m, &probe_res, &before, &pe, &pem)) {
    const std::string io =
        before.get({"Replica_IO_Running", "Slave_IO_Running"});
    const std::string sq = before.get({"Replica_SQL_Running", "Slave_SQL_Running"});
    was_running = lower_copy(io) == "yes" || lower_copy(sq) == "yes";
  }
  auto restore_start = [&]() {
    if (!was_running) return;
    run_replica_command(m, "START REPLICA", "START SLAVE");
  };
  CommandResult stop_r =
      run_replica_command(m, "STOP REPLICA", "STOP SLAVE");
  if (!stop_r.ok) {
    const std::string low = lower_copy(stop_r.error);
    if (low.find("not running") == std::string::npos &&
        stop_r.errno_code != 3081) {
      res.error = sanitize(
          cfg, "停止从库复制失败: " +
                   fmt_mysql_err(stop_r.errno_code, stop_r.error));
      finish();
      return res;
    }
  }
  const std::string host = escape_raw(m, cfg.primary.host);
  const std::string euser = escape_raw(m, user);
  const std::string epass = escape_raw(m, password);
  const std::string efile = escape_raw(m, log_file);
  const std::string base =
      "CHANGE REPLICATION SOURCE TO SOURCE_HOST='" + host +
      "', SOURCE_PORT=" + std::to_string(cfg.primary.port) +
      ", SOURCE_USER='" + euser + "', SOURCE_PASSWORD='" + epass +
      "', SOURCE_LOG_FILE='" + efile + "', SOURCE_LOG_POS=" +
      std::to_string(log_pos) + ", SOURCE_AUTO_POSITION=0";
  const std::string base_legacy =
      "CHANGE MASTER TO MASTER_HOST='" + host +
      "', MASTER_PORT=" + std::to_string(cfg.primary.port) +
      ", MASTER_USER='" + euser + "', MASTER_PASSWORD='" + epass +
      "', MASTER_LOG_FILE='" + efile + "', MASTER_LOG_POS=" +
      std::to_string(log_pos) + ", MASTER_AUTO_POSITION=0";
  struct Attempt {
    std::string sql;
    const char* label;
  };
  std::vector<Attempt> attempts = {
      {base + ", GET_SOURCE_PUBLIC_KEY=1", "CHANGE REPLICATION SOURCE TO"},
      {base, "CHANGE REPLICATION SOURCE TO"},
      {base_legacy + ", GET_MASTER_PUBLIC_KEY=1", "CHANGE MASTER TO"},
      {base_legacy, "CHANGE MASTER TO"},
  };
  int last_errno = 0;
  std::string last_error;
  std::string last_label;
  bool change_ok = false;
  for (const auto& a : attempts) {
    int ec = 0;
    std::string em;
    if (raw_exec(m, a.sql, &ec, &em)) {
      change_ok = true;
      res.change_ok = true;
      break;
    }
    last_errno = ec;
    last_error = em;
    last_label = a.label;
    if (ec != 1064) break;
  }
  if (!change_ok) {
    res.error = sanitize(
        cfg, std::string("修改复制源失败（") + last_label + "）: " +
                 fmt_mysql_err(last_errno, last_error));
    restore_start();
    finish();
    return res;
  }
  if (!start) {
    finish();
    return res;
  }
  CommandResult sr = run_replica_command(m, "START REPLICA", "START SLAVE");
  if (!sr.ok) {
    res.replication_error = true;
    res.error = sanitize(
        cfg, "启动复制失败: " + fmt_mysql_err(sr.errno_code, sr.error));
    finish();
    return res;
  }
  res.started = true;
  StatusRow polled;
  bool poll_ok = false;
  int poll_errno = 0;
  std::string poll_err;
  poll_replica_status(m, 1000, &polled, &poll_ok, &poll_errno, &poll_err);
  if (poll_ok) {
    res.io_errno = parse_int_or(polled.get({"Last_IO_Errno"}), 0);
    res.io_error = polled.get({"Last_IO_Error"});
    res.sql_errno = parse_int_or(polled.get({"Last_SQL_Errno"}), 0);
    res.sql_error = polled.get({"Last_SQL_Error"});
    const std::string io =
        polled.get({"Replica_IO_Running", "Slave_IO_Running"});
    const std::string sq =
        polled.get({"Replica_SQL_Running", "Slave_SQL_Running"});
    if (res.io_errno != 0 || res.sql_errno != 0) {
      res.replication_error = true;
      if (res.io_errno != 0) {
        res.error = sanitize(
            cfg, "IO 线程错误: " +
                     fmt_mysql_err(res.io_errno, res.io_error));
      }
      if (res.sql_errno != 0) {
        if (!res.error.empty()) res.error += "; ";
        res.error += sanitize(
            cfg, "SQL 线程错误: " +
                     fmt_mysql_err(res.sql_errno, res.sql_error));
      }
    } else if (lower_copy(io) != "yes" || lower_copy(sq) != "yes") {
      // Give a clear reason even when MySQL has not populated an errno yet.
      if (lower_copy(io) != "yes") {
        res.replication_error = true;
        res.error = "IO 线程未运行: " + io;
        if (!polled.get({"Last_IO_Error"}).empty()) {
          res.error += " " + polled.get({"Last_IO_Error"});
        }
      }
      if (lower_copy(sq) != "yes") {
        res.replication_error = true;
        if (!res.error.empty()) res.error += "; ";
        res.error += "SQL 线程未运行: " + sq;
        if (!polled.get({"Last_SQL_Error"}).empty()) {
          res.error += " " + polled.get({"Last_SQL_Error"});
        }
      }
      res.error = sanitize(cfg, res.error);
    }
  }
  finish();
  return res;
}

std::string BinlogSync::configure_source(const BinlogSourceApplyRequest& req,
                                         Config* new_cfg_out) {
  const Config cfg = config();
  if (new_cfg_out != nullptr) *new_cfg_out = cfg;
  auto fail = [&](const std::string& err, const std::string& code) -> std::string {
    std::ostringstream detail;
    detail << "{\"action\":\"config\",\"user\":" << json_quote(trim_copy(req.user))
           << ",\"log_file\":" << json_quote(req.log_file)
           << ",\"log_pos\":" << req.log_pos
           << ",\"password\":\"******\",\"password_set\":"
           << bool_json(!req.password.empty() || req.keep_existing_password)
           << ",\"start\":" << bool_json(req.start)
           << ",\"ok\":false,\"error\":" << json_quote(err) << "}";
    record_action_log(cfg, "config", "error", "control", 0,
                      "应用同步配置失败: " + err, detail.str(), nullptr);
    std::ostringstream os;
    os << "{\"ok\":false,\"error\":" << json_quote(err)
       << ",\"error_code\":" << json_quote(code)
       << ",\"saved\":false,\"snapshot\":" << snapshot_json_locked() << "}";
    return os.str();
  };
  std::string user = trim_copy(req.user);
  std::string log_file = trim_copy(req.log_file);
  std::string verr;
  if (!validate_source_input(user, log_file, req.log_pos, &verr)) {
    return fail(verr, "validation");
  }
  if (cfg.mode != "binlog_test") {
    return fail("仅 mode=binlog_test 支持配置 binlog 同步源", "mode");
  }
  if (req.has_monitor_interval &&
      (req.monitor_interval_ms < 500 || req.monitor_interval_ms > 60000)) {
    return fail("binlog_monitor_interval_ms 必须在 500..60000 之间",
                "validation");
  }
  if (req.has_delay_alert &&
      (req.delay_alert_s < 0 || req.delay_alert_s > 86400)) {
    return fail("binlog_delay_alert_s 必须在 0..86400 之间", "validation");
  }
  std::string password = req.password;
  if (password.empty() && !cfg.binlog_source_password.empty()) {
    password = cfg.binlog_source_password;
  }
  if (password.size() > 4096) {
    return fail("同步密码过长", "validation");
  }

  std::lock_guard<std::recursive_mutex> op(op_mu_);
  BinlogSourceApplyResult r = apply_replication_source_locked(
      cfg, user, password, log_file, req.log_pos, req.start);
  if (!r.change_ok) {
    std::string msg = r.error.empty() ? "修改复制源失败" : r.error;
    if (!r.gtid_mode.empty() && lower_copy(r.gtid_mode) != "on") {
      msg = r.error;
    }
    // Log failure; never expose the password.
    std::ostringstream detail;
    detail << "{\"action\":\"config\",\"user\":" << json_quote(user)
           << ",\"log_file\":" << json_quote(log_file)
           << ",\"log_pos\":" << req.log_pos
           << ",\"password\":\"******\",\"password_set\":"
           << bool_json(!password.empty())
           << ",\"start\":" << bool_json(req.start)
           << ",\"gtid_mode\":" << nullable_str(r.gtid_mode)
           << ",\"ok\":false,\"error\":" << json_quote(msg) << "}";
    record_action_log(cfg, "config", "error", "control", 0,
                      "应用同步配置失败: " + msg, detail.str(), nullptr);
    std::ostringstream os;
    os << "{\"ok\":false,\"error\":" << json_quote(msg)
       << ",\"gtid_mode\":" << nullable_str(r.gtid_mode)
       << ",\"saved\":false,\"snapshot\":" << snapshot_json_locked() << "}";
    return os.str();
  }

  // CHANGE succeeded: persist the source fields.
  std::string path = resolve_config_path(cfg);
  std::map<std::string, std::string> flat;
  flat["PROXY_BINLOG_SOURCE_USER"] = user;
  flat["PROXY_BINLOG_SOURCE_PASSWORD"] = password;
  flat["PROXY_BINLOG_SOURCE_LOG_FILE"] = log_file;
  flat["PROXY_BINLOG_SOURCE_LOG_POS"] = std::to_string(req.log_pos);
  if (req.has_monitor_interval) {
    flat["PROXY_BINLOG_MONITOR_INTERVAL_MS"] =
        std::to_string(req.monitor_interval_ms);
  }
  if (req.has_delay_alert) {
    flat["PROXY_BINLOG_DELAY_ALERT_S"] = std::to_string(req.delay_alert_s);
  }
  std::string save_err;
  const bool saved = update_config_file(path, flat, &save_err);
  if (!saved) {
    std::string msg = "复制源已修改并启动，但保存配置文件失败: " + save_err;
    std::ostringstream detail;
    detail << "{\"action\":\"config\",\"user\":" << json_quote(user)
           << ",\"log_file\":" << json_quote(log_file)
           << ",\"log_pos\":" << req.log_pos
           << ",\"password\":\"******\",\"ok\":false,\"error\":"
           << json_quote(msg) << "}";
    record_action_log(cfg, "config", "error", "control", 0,
                      "应用同步配置保存失败: " + msg, detail.str(), nullptr);
    std::ostringstream os;
    os << "{\"ok\":false,\"error\":" << json_quote(msg)
       << ",\"saved\":false,\"snapshot\":" << snapshot_json_locked() << "}";
    return os.str();
  }
  Config updated = cfg;
  updated.binlog_source_user = user;
  updated.binlog_source_password = password;
  updated.binlog_source_log_file = log_file;
  updated.binlog_source_log_pos = req.log_pos;
  if (req.has_monitor_interval) {
    updated.binlog_monitor_interval_ms = req.monitor_interval_ms;
  }
  if (req.has_delay_alert) {
    updated.binlog_delay_alert_s = req.delay_alert_s;
  }
  updated.field_sources["binlog_source_user"] = "file";
  updated.field_sources["binlog_source_password"] = "file";
  updated.field_sources["binlog_source_log_file"] = "file";
  updated.field_sources["binlog_source_log_pos"] = "file";
  if (req.has_monitor_interval) {
    updated.field_sources["binlog_monitor_interval_ms"] = "file";
  }
  if (req.has_delay_alert) {
    updated.field_sources["binlog_delay_alert_s"] = "file";
  }
  {
    std::lock_guard<std::mutex> lock(cfg_mu_);
    cfg_ = updated;
  }
  if (new_cfg_out != nullptr) *new_cfg_out = updated;
  {
    std::lock_guard<std::mutex> lock(state_mu_);
    if (r.started || req.start) snapshot_.manual_stop = false;
  }
  scan_locked(updated, nullptr);
  // If replication immediately failed (e.g. wrong password -> IO 1045),
  // report ok=false with the exact reason while keeping the saved config.
  Snapshot post_scan;
  {
    std::lock_guard<std::mutex> lock(state_mu_);
    post_scan = snapshot_;
  }
  const bool immediate_error =
      r.replication_error || !post_scan.channel_found ||
      post_scan.last_io_errno != 0 || post_scan.last_sql_errno != 0 ||
      (req.start && post_scan.channel_found &&
       (!post_scan.io_ok || !post_scan.sql_ok));
  if (immediate_error) {
    // Prefer worker-level detail from the fresh scan when available.
    Snapshot snap;
    {
      std::lock_guard<std::mutex> lock(state_mu_);
      snap = snapshot_;
    }
    std::string reason;
    if (snap.last_io_errno != 0) {
      reason = "IO 线程错误: " +
               fmt_mysql_err(snap.last_io_errno, snap.last_io_error);
    } else if (!snap.io_ok && snap.channel_found) {
      reason = "IO 线程未运行: " + snap.io_running;
      if (!snap.last_io_error.empty()) reason += " " + snap.last_io_error;
    }
    if (snap.last_sql_errno != 0) {
      if (!reason.empty()) reason += "; ";
      reason += "SQL 线程错误: " +
                fmt_mysql_err(snap.last_sql_errno, snap.last_sql_error);
    } else if (!snap.sql_ok && snap.channel_found) {
      if (!reason.empty()) reason += "; ";
      reason += "SQL 线程未运行: " + snap.sql_running;
    }
    if (reason.empty()) reason = !r.error.empty()
                                      ? r.error
                                      : (snap.alert_reasons.empty()
                                             ? std::string("复制启动异常")
                                             : snap.alert_reasons[0]);
    reason = sanitize(updated, reason);
    std::ostringstream detail;
    detail << "{\"action\":\"config\",\"user\":" << json_quote(user)
           << ",\"log_file\":" << json_quote(log_file)
           << ",\"log_pos\":" << req.log_pos
           << ",\"password\":\"******\",\"password_set\":"
           << bool_json(!password.empty()) << ",\"start\":"
           << bool_json(req.start) << ",\"saved\":true,\"ok\":false,"
           << "\"error\":" << json_quote(reason)
           << ",\"io_errno\":" << snap.last_io_errno
           << ",\"sql_errno\":" << snap.last_sql_errno << "}";
    record_action_log(updated, "config", "error", "control",
                      snap.last_sql_errno != 0 ? snap.last_sql_errno
                                               : snap.last_io_errno,
                      "应用同步配置已保存并应用，但复制启动异常: " + reason,
                      detail.str(), &snap);
    std::ostringstream os;
    os << "{\"ok\":false,\"error\":" << json_quote(reason)
       << ",\"saved\":true,\"file\":" << json_quote(log_file)
       << ",\"position\":" << req.log_pos
       << ",\"snapshot\":" << snapshot_json_locked() << "}";
    return os.str();
  }
  std::ostringstream detail;
  detail << "{\"action\":\"config\",\"user\":" << json_quote(user)
         << ",\"log_file\":" << json_quote(log_file)
         << ",\"log_pos\":" << req.log_pos
         << ",\"password\":\"******\",\"password_set\":"
         << bool_json(!password.empty()) << ",\"start\":"
         << bool_json(req.start) << ",\"saved\":true,\"ok\":true,"
         << "\"source_host\":" << json_quote(cfg.primary.host)
         << ",\"source_port\":" << cfg.primary.port
         << ",\"gtid_mode\":" << nullable_str(r.gtid_mode) << "}";
  record_action_log(updated, "config", "info", "control", 0,
                    "应用同步配置成功: user=" + user + " file=" + log_file +
                        " pos=" + std::to_string(req.log_pos) +
                        (req.start ? " 并启动复制" : " (未启动)"),
                    detail.str(), &post_scan);
  std::ostringstream os;
  os << "{\"ok\":true,\"message\":\"同步配置已保存并应用\""
     << ",\"saved\":true,\"file\":" << json_quote(log_file)
     << ",\"position\":" << req.log_pos
     << ",\"source_host\":" << json_quote(cfg.primary.host)
     << ",\"source_port\":" << cfg.primary.port
     << ",\"gtid_mode\":" << nullable_str(r.gtid_mode)
     << ",\"snapshot\":" << snapshot_json_locked() << "}";
  return os.str();
}

}  // namespace mdp
