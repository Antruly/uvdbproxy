#include "manual_analysis.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <thread>
#include <vector>

#include "compare.h"
#include "system_metrics.h"
#include "upstream.h"

namespace mdp {

namespace {

std::string lower_copy(std::string s) {
  for (char& c : s) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return s;
}

std::string trim_copy(const std::string& s) {
  std::size_t a = 0, b = s.size();
  while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return s.substr(a, b - a);
}

std::string utc_now_iso() {
  const std::time_t now = std::time(nullptr);
  std::tm tm{};
#ifdef _WIN32
  gmtime_s(&tm, &now);
#else
  gmtime_r(&now, &tm);
#endif
  char buf[40];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                tm.tm_min, tm.tm_sec);
  return std::string(buf);
}

std::string jq_local(const std::string& value) {
  std::string out = "\"";
  for (unsigned char c : value) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out.push_back(static_cast<char>(c));
        }
    }
  }
  out += "\"";
  return out;
}

std::string num2(double v) {
  if (!std::isfinite(v)) v = 0.0;
  std::ostringstream os;
  os.setf(std::ios::fixed);
  os << std::setprecision(2) << v;
  return os.str();
}

uint64_t elapsed_ms(std::chrono::steady_clock::time_point t0) {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t0)
          .count());
}

struct RawSnap {
  ProcMetrics primary;
  ProcMetrics replica;
  SystemMetrics system;
  std::chrono::steady_clock::time_point at;
};

}  // namespace

struct ManualAnalysis::Sample {
  uint64_t t_ms = 0;
  double primary_rss_mb = 0;
  double replica_rss_mb = 0;
  double primary_cpu_pct = 0;
  double replica_cpu_pct = 0;
  double system_used_mb = 0;
  double system_total_mb = 0;
  double system_cpu_pct = 0;
};

struct ManualAnalysis::Job {
  std::mutex mu;
  std::string id;
  std::string sql;
  std::string mode;
  std::string db;
  bool read_only = false;
  bool confirmed_write = false;
  int64_t source_id = 0;
  std::string ts;
  bool running = true;
  int64_t run_id = -1;
  std::string error;
  std::string result_json;
  std::vector<Sample> samples;
  std::chrono::steady_clock::time_point started;
};

ManualAnalysis::~ManualAnalysis() {
  // Jobs run on detached workers; give an in-flight job a short chance to
  // finish before the owning Dashboard (and its SQLite store) goes away.
  for (int i = 0; i < 100; ++i) {
    bool any_running = false;
    {
      std::lock_guard<std::mutex> lock(mu_);
      for (const auto& kv : jobs_) {
        std::lock_guard<std::mutex> jl(kv.second->mu);
        if (kv.second->running) { any_running = true; break; }
      }
    }
    if (!any_running) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
}

bool ManualAnalysis::IsReadOnlySql(const std::string& sql) {
  std::size_t p = 0;
  const std::string& s = sql;
  while (p < s.size()) {
    if (std::isspace(static_cast<unsigned char>(s[p]))) {
      ++p;
      continue;
    }
    if (s[p] == '#' || (s[p] == '-' && p + 1 < s.size() && s[p + 1] == '-')) {
      while (p < s.size() && s[p] != '\n') ++p;
      continue;
    }
    if (s[p] == '/' && p + 1 < s.size() && s[p + 1] == '*') {
      p += 2;
      while (p + 1 < s.size() && !(s[p] == '*' && s[p + 1] == '/')) ++p;
      if (p + 1 >= s.size()) return false;
      p += 2;
      continue;
    }
    break;
  }
  std::string word;
  while (p < s.size()) {
    const unsigned char c = static_cast<unsigned char>(s[p]);
    if (std::isalnum(c) || c == '_') {
      word.push_back(static_cast<char>(std::toupper(c)));
      ++p;
    } else {
      break;
    }
  }
  if (word != "SELECT" && word != "SHOW" && word != "DESCRIBE" &&
      word != "DESC" && word != "EXPLAIN") {
    return false;
  }
  if (!is_single_statement(sql)) return false;
  const std::vector<std::string> parts = split_statements(sql);
  if (parts.size() > 1) return false;
  const std::string low = lower_copy(sql);
  if (low.find("into outfile") != std::string::npos ||
      low.find("into dumpfile") != std::string::npos ||
      low.find("for update") != std::string::npos ||
      low.find("for share") != std::string::npos ||
      low.find("lock in share mode") != std::string::npos) {
    return false;
  }
  return true;
}

bool ManualAnalysis::start(const Config& cfg, const ManualSqlRequest& req,
                           std::string* job_id, bool* needs_confirm,
                           std::string* err) {
  if (job_id != nullptr) job_id->clear();
  if (needs_confirm != nullptr) *needs_confirm = false;
  if (err != nullptr) err->clear();
  std::string sql = trim_copy(req.sql);
  if (sql.empty()) {
    if (err != nullptr) *err = "SQL 不能为空";
    return false;
  }
  if (!is_single_statement(sql) || split_statements(sql).size() > 1) {
    if (err != nullptr) *err = "手动执行只支持单条 SQL 语句";
    return false;
  }
  const std::string mode = req.mode == "replay" ? "replay" : "custom";
  const bool read_only = IsReadOnlySql(sql);
  if (mode == "replay" && !read_only) {
    if (err != nullptr) *err = "历史回放只支持只读 SQL（SELECT / SHOW / DESCRIBE / EXPLAIN）";
    return false;
  }
  if (mode == "custom" && !read_only && !req.confirm) {
    if (needs_confirm != nullptr) *needs_confirm = true;
    if (err != nullptr) *err = "非只读 SQL 可能修改数据库，请二次确认后执行";
    return false;
  }
  std::shared_ptr<Job> job = std::make_shared<Job>();
  job->sql = sql;
  job->mode = mode;
  job->db = req.db;
  job->read_only = read_only;
  job->confirmed_write = !read_only && req.confirm;
  job->source_id = req.source_id;
  job->ts = utc_now_iso();
  job->started = std::chrono::steady_clock::now();
  {
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto& kv : jobs_) {
      std::lock_guard<std::mutex> jl(kv.second->mu);
      if (kv.second->running) {
        if (err != nullptr) *err = "已有手动分析任务正在运行，请等待完成";
        return false;
      }
    }
    if (jobs_.size() >= 64) {
      for (auto it = jobs_.begin(); it != jobs_.end() && jobs_.size() >= 64;) {
        bool running = false;
        {
          std::lock_guard<std::mutex> jl(it->second->mu);
          running = it->second->running;
        }
        if (running) {
          ++it;
        } else {
          it = jobs_.erase(it);
        }
      }
    }
    const std::string id = std::to_string(std::time(nullptr)) + "-" + std::to_string(++seq_);
    job->id = id;
    jobs_[id] = job;
    if (job_id != nullptr) *job_id = id;
  }
  Config snapshot = cfg;
  std::thread([this, job, snapshot]() { run_job(job, snapshot); }).detach();
  return true;
}

void ManualAnalysis::run_job(std::shared_ptr<Job> job, Config cfg) {
  const std::string primary_db =
      !job->db.empty() ? job->db
                       : (!cfg.primary.db.empty() ? cfg.primary.db : cfg.target_db);
  const std::string replica_db =
      !job->db.empty() ? job->db
                       : (!cfg.mirror.db.empty() ? cfg.mirror.db
                                                 : (!cfg.target_db.empty()
                                                        ? cfg.target_db
                                                        : cfg.primary.db));
  UpstreamConnection primary_conn;
  UpstreamConnection replica_conn;
  std::string p_connect_err, r_connect_err;
  const bool p_connected =
      primary_conn.connect(cfg.primary, cfg, &p_connect_err, false);
  const bool r_connected =
      replica_conn.connect(cfg.mirror, cfg, &r_connect_err, false);

  const bool p_local = IsLocalHost(cfg.primary.host);
  const bool r_local = IsLocalHost(cfg.mirror.host);
  const int primary_pid = p_local ? FindListenPid(cfg.primary.port) : 0;
  const int replica_pid = r_local ? FindListenPid(cfg.mirror.port) : 0;
  std::string metrics_note;
  if (!p_local) metrics_note = "主库为远程地址，未采集本机进程/系统指标；";
  else if (primary_pid == 0) metrics_note += "未能定位主库监听进程 PID；";
  if (!r_local) metrics_note += "从库为远程地址，未采集本机进程/系统指标；";
  else if (replica_pid == 0) metrics_note += "未能定位从库监听进程 PID；";

  auto take_raw = [&]() -> RawSnap {
    RawSnap s;
    s.primary = ReadProcMetrics(primary_pid);
    s.replica = ReadProcMetrics(replica_pid);
    s.system = ReadSystemMetrics();
    s.at = std::chrono::steady_clock::now();
    return s;
  };
  auto sample_from = [&](const RawSnap& base, const RawSnap& prev, const RawSnap& cur,
                         uint64_t t_ms, const Sample& prev_pub) -> Sample {
    Sample s;
    (void)base;
    s.t_ms = t_ms;
    s.primary_rss_mb = cur.primary.ok
                           ? static_cast<double>(cur.primary.rss_bytes) / 1048576.0
                           : 0.0;
    s.replica_rss_mb = cur.replica.ok
                           ? static_cast<double>(cur.replica.rss_bytes) / 1048576.0
                           : 0.0;
    const double dt = std::chrono::duration_cast<std::chrono::duration<double>>(
                          cur.at - prev.at)
                          .count();
    if (dt > 0.001) {
      if (prev.primary.ok && cur.primary.ok && cur.primary.ticks_per_sec > 0 &&
          cur.primary.cpu_ticks >= prev.primary.cpu_ticks) {
        s.primary_cpu_pct =
            static_cast<double>(cur.primary.cpu_ticks - prev.primary.cpu_ticks) /
            static_cast<double>(cur.primary.ticks_per_sec) / dt * 100.0;
      }
      if (prev.replica.ok && cur.replica.ok && cur.replica.ticks_per_sec > 0 &&
          cur.replica.cpu_ticks >= prev.replica.cpu_ticks) {
        s.replica_cpu_pct =
            static_cast<double>(cur.replica.cpu_ticks - prev.replica.cpu_ticks) /
            static_cast<double>(cur.replica.ticks_per_sec) / dt * 100.0;
      }
      if (prev.system.ok && cur.system.ok && cur.system.total_ticks > prev.system.total_ticks) {
        const double d_total = static_cast<double>(cur.system.total_ticks - prev.system.total_ticks);
        const double d_busy = static_cast<double>(cur.system.busy_ticks - prev.system.busy_ticks);
        s.system_cpu_pct = d_total > 0 ? std::max(0.0, d_busy) / d_total * 100.0 : 0.0;
      }
    }
    (void)prev_pub;
    if (cur.system.ok) {
      s.system_total_mb = static_cast<double>(cur.system.total_mem_bytes) / 1048576.0;
      const uint64_t used = cur.system.total_mem_bytes > cur.system.avail_mem_bytes
                                ? cur.system.total_mem_bytes - cur.system.avail_mem_bytes
                                : 0;
      s.system_used_mb = static_cast<double>(used) / 1048576.0;
    }
    return s;
  };

  RawSnap base = take_raw();
  Sample prev_pub;
  std::vector<Sample> samples;
  {
    Sample s0;
    s0.t_ms = 0;
    s0.primary_rss_mb = base.primary.ok ? static_cast<double>(base.primary.rss_bytes) / 1048576.0 : 0.0;
    s0.replica_rss_mb = base.replica.ok ? static_cast<double>(base.replica.rss_bytes) / 1048576.0 : 0.0;
    if (base.system.ok) {
      s0.system_total_mb = static_cast<double>(base.system.total_mem_bytes) / 1048576.0;
      const uint64_t used = base.system.total_mem_bytes > base.system.avail_mem_bytes
                                ? base.system.total_mem_bytes - base.system.avail_mem_bytes
                                : 0;
      s0.system_used_mb = static_cast<double>(used) / 1048576.0;
    }
    samples.push_back(s0);
    prev_pub = s0;
    std::lock_guard<std::mutex> lock(job->mu);
    job->samples = samples;
  }

  struct SideResult {
    QueryResult result;
    uint64_t ms = 0;
    std::string connect_error;
    std::shared_ptr<CancelToken> cancel;
  };
  SideResult p_res, r_res;
  p_res.connect_error = p_connect_err;
  r_res.connect_error = r_connect_err;
  CancelToken p_cancel_token, r_cancel_token;
  std::atomic<bool> p_done(false), r_done(false);
  std::thread pt, rt;
  if (p_connected) {
    pt = std::thread([&]() {
      auto t0 = std::chrono::steady_clock::now();
      p_res.result = primary_conn.run_query(job->sql, primary_db, &p_cancel_token);
      p_res.ms = static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now() - t0)
              .count());
      p_done.store(true);
    });
  } else {
    p_res.result.set_error(2003, "HY000", p_connect_err);
    p_done.store(true);
  }
  if (r_connected) {
    rt = std::thread([&]() {
      auto t0 = std::chrono::steady_clock::now();
      r_res.result = replica_conn.run_query(job->sql, replica_db, &r_cancel_token);
      r_res.ms = static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now() - t0)
              .count());
      r_done.store(true);
    });
  } else {
    r_res.result.set_error(2003, "HY000", r_connect_err);
    r_done.store(true);
  }

  RawSnap prev_raw = base;
  bool timed_out = false;
  while (!(p_done.load() && r_done.load())) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    RawSnap cur = take_raw();
    Sample s = sample_from(base, prev_raw, cur, elapsed_ms(job->started), prev_pub);
    samples.push_back(s);
    prev_pub = s;
    prev_raw = cur;
    {
      std::lock_guard<std::mutex> lock(job->mu);
      job->samples = samples;
    }
    if (elapsed_ms(job->started) > 120000) {
      timed_out = true;
      p_cancel_token.request();
      r_cancel_token.request();
    }
    if (timed_out) break;
  }
  if (p_done.load() && r_done.load()) {
    RawSnap cur = take_raw();
    Sample s = sample_from(base, prev_raw, cur, elapsed_ms(job->started), prev_pub);
    samples.push_back(s);
    prev_pub = s;
  }
  if (pt.joinable()) pt.join();
  if (rt.joinable()) rt.join();

  // Peaks relative to baseline.
  double p_mem_peak = 0, r_mem_peak = 0, p_cpu_peak = 0, r_cpu_peak = 0;
  double sys_used_peak = 0;
  const double p_base = base.primary.ok ? static_cast<double>(base.primary.rss_bytes) / 1048576.0 : 0.0;
  const double r_base = base.replica.ok ? static_cast<double>(base.replica.rss_bytes) / 1048576.0 : 0.0;
  for (const Sample& s : samples) {
    p_mem_peak = std::max(p_mem_peak, s.primary_rss_mb - p_base);
    r_mem_peak = std::max(r_mem_peak, s.replica_rss_mb - r_base);
    p_cpu_peak = std::max(p_cpu_peak, s.primary_cpu_pct);
    r_cpu_peak = std::max(r_cpu_peak, s.replica_cpu_pct);
    sys_used_peak = std::max(sys_used_peak, s.system_used_mb);
  }

  const bool p_ok = p_res.result.ok;
  const bool r_ok = r_res.result.ok;
  std::string compare_note;
  bool rows_equal = false;
  if (timed_out) {
    compare_note = "执行超时（120s），已请求取消";
  } else if (!p_ok || !r_ok) {
    compare_note = std::string("主库：") + (p_ok ? "成功" : p_res.result.error_message) +
                   "；从库：" + (r_ok ? "成功" : r_res.result.error_message);
  } else if (p_res.result.has_result_set() || r_res.result.has_result_set()) {
    const ComparisonResult cmp =
        compare_results(p_res.result, r_res.result, sql_has_order_by(job->sql));
    rows_equal = cmp.equal;
    if (cmp.equal) compare_note = "结果一致";
    else if (cmp.reason == "row_order") compare_note = "结果集相同但行顺序不同";
    else if (!cmp.reason.empty()) compare_note = "结果不一致：" + cmp.reason;
    else compare_note = "结果不一致";
  } else {
    rows_equal = p_res.result.affected_rows == r_res.result.affected_rows ||
                 update_affected_rows_equivalent(
                     p_res.result, r_res.result, job->sql);
    if (rows_equal &&
        p_res.result.affected_rows != r_res.result.affected_rows) {
      compare_note = "影响行数差异按幂等 UPDATE 语义视为一致（主库 0 行变更，从库 " +
                     std::to_string(r_res.result.affected_rows) + " 行变更）";
    } else {
      compare_note = rows_equal
                         ? "影响行数一致"
                         : ("影响行数不同：主库 " +
                            std::to_string(p_res.result.affected_rows) +
                            " / 从库 " +
                            std::to_string(r_res.result.affected_rows));
    }
  }

  auto fmt_sample_list = [&]() {
    std::ostringstream os;
    os << "[";
    for (std::size_t i = 0; i < samples.size(); ++i) {
      if (i) os << ",";
      const Sample& s = samples[i];
      os << "{\"t_ms\":" << s.t_ms
         << ",\"primary_rss_mb\":" << num2(s.primary_rss_mb)
         << ",\"replica_rss_mb\":" << num2(s.replica_rss_mb)
         << ",\"primary_cpu_pct\":" << num2(s.primary_cpu_pct)
         << ",\"replica_cpu_pct\":" << num2(s.replica_cpu_pct)
         << ",\"system_used_mb\":" << num2(s.system_used_mb)
         << ",\"system_total_mb\":" << num2(s.system_total_mb)
         << ",\"system_cpu_pct\":" << num2(s.system_cpu_pct) << "}";
    }
    os << "]";
    return os.str();
  };
  const std::string samples_json = fmt_sample_list();

  std::ostringstream out;
  out << "{\"ok\":true,\"job_id\":" << jq_local(job->id)
      << ",\"ts\":" << jq_local(job->ts)
      << ",\"mode\":" << jq_local(job->mode)
      << ",\"sql\":" << jq_local(job->sql)
      << ",\"db\":" << jq_local(primary_db)
      << ",\"read_only\":" << (job->read_only ? "true" : "false")
      << ",\"confirmed_write\":" << (job->confirmed_write ? "true" : "false")
      << ",\"source_id\":" << job->source_id
      << ",\"primary\":{\"ok\":" << (p_ok ? "true" : "false")
      << ",\"ms\":" << p_res.ms
      << ",\"row_count\":" << p_res.result.rows.size()
      << ",\"affected_rows\":" << p_res.result.affected_rows
      << ",\"pid\":" << primary_pid
      << ",\"error\":" << jq_local(p_ok ? "" : p_res.result.error_message) << "}"
      << ",\"replica\":{\"ok\":" << (r_ok ? "true" : "false")
      << ",\"ms\":" << r_res.ms
      << ",\"row_count\":" << r_res.result.rows.size()
      << ",\"affected_rows\":" << r_res.result.affected_rows
      << ",\"pid\":" << replica_pid
      << ",\"error\":" << jq_local(r_ok ? "" : r_res.result.error_message) << "}"
      << ",\"rows_equal\":" << (rows_equal ? "true" : "false")
      << ",\"compare_note\":" << jq_local(compare_note)
      << ",\"metrics_note\":" << jq_local(trim_copy(metrics_note))
      << ",\"samples\":" << samples_json
      << ",\"peak\":{\"primary_mem_delta_mb\":" << num2(p_mem_peak)
      << ",\"replica_mem_delta_mb\":" << num2(r_mem_peak)
      << ",\"primary_cpu_pct\":" << num2(p_cpu_peak)
      << ",\"replica_cpu_pct\":" << num2(r_cpu_peak)
      << ",\"system_used_mb\":" << num2(sys_used_peak) << "}}";
  const std::string result_json = out.str();

  ManualSqlRun run;
  run.ts = job->ts;
  run.mode = job->mode;
  run.source_id = job->source_id;
  run.sql = job->sql;
  run.read_only = job->read_only;
  run.confirmed_write = job->confirmed_write;
  run.db = primary_db;
  run.primary_ok = p_ok;
  run.primary_ms = p_res.ms;
  run.replica_ok = r_ok;
  run.replica_ms = r_res.ms;
  run.rows_equal = rows_equal;
  run.summary = compare_note;
  run.error = !p_ok ? p_res.result.error_message
                    : (!r_ok ? r_res.result.error_message : std::string());
  run.primary_pid = primary_pid;
  run.replica_pid = replica_pid;
  run.result_json = result_json;
  std::string save_err;
  if (store_ != nullptr && store_->insert_manual_run(&run, &save_err)) {
    // run_id is appended by status_json; keep result_json immutable.
  } else if (!save_err.empty()) {
    metrics_note += " 保存记录失败：" + save_err + "；";
  }

  {
    std::lock_guard<std::mutex> lock(job->mu);
    job->running = false;
    job->error = run.error;
    job->run_id = run.id;
    job->result_json = result_json;
    job->samples = samples;
  }
}

std::string ManualAnalysis::status_json(const std::string& job_id) {
  std::shared_ptr<Job> job;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = jobs_.find(job_id);
    if (it == jobs_.end()) {
      return "{\"ok\":false,\"error\":\"手动分析任务不存在或已过期\"}";
    }
    job = it->second;
  }
  std::lock_guard<std::mutex> jl(job->mu);
  std::ostringstream os;
  os << "{\"ok\":true,\"job_id\":" << jq_local(job->id)
     << ",\"running\":" << (job->running ? "true" : "false")
     << ",\"mode\":" << jq_local(job->mode)
     << ",\"read_only\":" << (job->read_only ? "true" : "false")
     << ",\"sql\":" << jq_local(job->sql)
     << ",\"run_id\":" << job->run_id
     << ",\"elapsed_ms\":" << elapsed_ms(job->started)
     << ",\"samples\":[";
  for (std::size_t i = 0; i < job->samples.size(); ++i) {
    if (i) os << ",";
    const Sample& s = job->samples[i];
    os << "{\"t_ms\":" << s.t_ms
       << ",\"primary_rss_mb\":" << num2(s.primary_rss_mb)
       << ",\"replica_rss_mb\":" << num2(s.replica_rss_mb)
       << ",\"primary_cpu_pct\":" << num2(s.primary_cpu_pct)
       << ",\"replica_cpu_pct\":" << num2(s.replica_cpu_pct)
       << ",\"system_used_mb\":" << num2(s.system_used_mb)
       << ",\"system_total_mb\":" << num2(s.system_total_mb)
       << ",\"system_cpu_pct\":" << num2(s.system_cpu_pct) << "}";
  }
  os << "]";
  if (!job->running) {
    os << ",\"result\":" << (job->result_json.empty() ? "null" : job->result_json);
  } else {
    os << ",\"result\":null";
  }
  os << "}";
  return os.str();
}

}  // namespace mdp
