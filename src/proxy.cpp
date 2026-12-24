#include "proxy.h"

#include "binlog_sync.h"

#include <handle/uvcpp_loop.h>
#include <handle/uvcpp_timer.h>
#include <net/uvcpp_net_read.h>
#include <net/uvcpp_tcp_client.h>
#include <net/uvcpp_tcp_server.h>
#include <req/uvcpp_work.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

#include "compare.h"
#include "crypto.h"
#include "fsutil.h"
#include "insert_rewrite.h"
#include "on_update.h"
#include "prepared.h"

namespace mdp {
namespace {

std::mutex g_log_mu;
// The replica engine for every JSONL record. It can be updated at runtime when
// config is saved live, so guard reads/writes and store a stable string.
std::mutex g_replica_engine_mu;
std::string g_replica_engine = "mysql";

std::string replica_engine_copy() {
  std::lock_guard<std::mutex> lock(g_replica_engine_mu);
  return g_replica_engine;
}

void set_replica_engine(const std::string& engine) {
  std::lock_guard<std::mutex> lock(g_replica_engine_mu);
  g_replica_engine = engine;
}

uint64_t now_ms() {
  using namespace std::chrono;
  return static_cast<uint64_t>(duration_cast<milliseconds>(
                                   steady_clock::now().time_since_epoch())
                                   .count());
}

uint32_t derive_connection_key(uint64_t connection_id) {
  uint32_t v = static_cast<uint32_t>(connection_id * 2654435761u) ^ 0x9e3779b9u;
  return v == 0 ? 1u : v;
}

std::string lower_sql_copy(const std::string& in) {
  std::string s = in;
  for (char& c : s) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return s;
}

bool is_dml_keyword(const std::string& kw) {
  return kw == "INSERT" || kw == "UPDATE" || kw == "DELETE" ||
         kw == "REPLACE";
}

bool is_ddl_keyword(const std::string& kw) {
  return kw == "CREATE" || kw == "ALTER" || kw == "DROP" ||
         kw == "TRUNCATE" || kw == "RENAME";
}

// Non-data primary-only statements that implicitly end an open transaction on
// MySQL (MySQL 8.0 "Statements That Cause an Implicit Commit").
bool is_primary_only_implicit_commit(const std::string& kw,
                                     const std::string& lower) {
  if (is_ddl_keyword(kw)) return lower.find("temporary") == std::string::npos;
  if (kw == "LOCK" || kw == "UNLOCK" || kw == "ANALYZE" ||
      kw == "OPTIMIZE" || kw == "REPAIR" || kw == "CHECK" ||
      kw == "FLUSH" || kw == "RESET" || kw == "GRANT" || kw == "REVOKE" ||
      kw == "INSTALL" || kw == "UNINSTALL" || kw == "CACHE") {
    return true;
  }
  if (kw == "LOAD" &&
      lower.find("load index into cache") != std::string::npos) {
    return true;
  }
  if (kw == "SET" &&
      lower.compare(0, 12, "set password") == 0) {
    return true;
  }
  return false;
}

constexpr std::size_t kTxBufferMaxBytes = 16u * 1024u * 1024u;
constexpr std::size_t kTxBufferMaxStatements = 10000u;

// Recognizes SET [SESSION] autocommit = 0/1/ON/OFF; returns -1 if not that kind.
int parse_autocommit_setting(const std::string& lower_sql) {
  if (lower_sql.compare(0, 3, "set") != 0) return -1;
  if (lower_sql.find("global") != std::string::npos ||
      lower_sql.find("persist") != std::string::npos) {
    return -1;  // SET GLOBAL/PERSIST autocommit is not this session
  }
  const std::size_t pos = lower_sql.find("autocommit");
  if (pos == std::string::npos) return -1;
  const std::size_t eq = lower_sql.find('=', pos);
  if (eq == std::string::npos) return -1;
  std::string v = lower_sql.substr(eq + 1);
  const std::size_t begin = v.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) return -1;
  v.erase(0, begin);
  std::size_t end = v.find_first_of(";,\t\r\n ");
  if (end != std::string::npos) v = v.substr(0, end);
  if (v == "0" || v == "off") return 0;
  if (v == "1" || v == "on") return 1;
  return -1;
}

// Number of protocol packets append_query_response() emits for one result.
// Used to carry the packet sequence across a split multi-statement batch.
std::size_t query_response_packet_count(const QueryResult& r) {
  if (!r.ok || r.columns.empty()) return 1;
  return r.columns.size() + r.rows.size() + 3;
}

std::string build_scramble(uint64_t /*connection_id*/) {
  // The scramble is the server-side nonce in mysql_native_password. It must be
  // unpredictable per connection; a value derived from the (sequential)
  // connection id would let an observer precompute or replay auth tokens.
  std::string random;
  if (!random_bytes(20, &random)) return std::string();
  for (char& c : random) {
    c = static_cast<char>(0x21 + (static_cast<unsigned char>(c) % 94));
  }
  return random;
}

// Owns a heap uvcpp_timer. uvcpp_timer's destructor is empty and uvcpp_handle
// clears handle->data before the close callback, so the wrapper must be
// released from a closure registered at close time.
struct TimerOwner {
  uvcpp::uvcpp_timer* timer = nullptr;
};

void release_timer(TimerOwner* owner) {
  if (owner == nullptr) return;
  uvcpp::uvcpp_timer* t = owner->timer;
  owner->timer = nullptr;
  delete owner;
  delete t;
}

bool backend_equal(const BackendConfig& a, const BackendConfig& b) {
  return a.alias == b.alias && a.host == b.host && a.port == b.port &&
         a.user == b.user && a.password == b.password && a.db == b.db &&
         a.engine == b.engine &&
         a.session_sql_mode == b.session_sql_mode &&
         a.tls_mode == b.tls_mode && a.tls_ca == b.tls_ca;
}

// True when only read_mode differs. Switching read_mode live must not reset
// upstream connections, current_db or open transactions in existing sessions.
bool only_read_mode_changed(const Config& a, const Config& b) {
  // proxy_enabled / stop_on_read_mismatch / reset_failure are runtime state
  // mirrored atomically outside cfg_; their stale saved values must not make a
  // read_mode-only switch look like a connection-changing config update.
  return a.config_file == b.config_file && a.data_dir == b.data_dir &&
         a.mode == b.mode && a.allow_remote == b.allow_remote &&
         a.listen_host == b.listen_host && a.listen_port == b.listen_port &&
         a.target_db == b.target_db && a.sql_mode == b.sql_mode &&
         a.web_host == b.web_host && a.web_port == b.web_port &&
         backend_equal(a.primary, b.primary) &&
         backend_equal(a.mirror, b.mirror) && a.log_file == b.log_file &&
         a.state_file == b.state_file && a.read_join_ms == b.read_join_ms &&
         a.read_background_ms == b.read_background_ms &&
         a.write_timeout_ms == b.write_timeout_ms &&
         a.max_result_bytes == b.max_result_bytes &&
         a.connect_timeout_sec == b.connect_timeout_sec;
}

bool mirror_connection_failure(const WorkItem& item) {
  if (!item.mirror) return false;
  if (item.connect_failed) return true;
  return !item.result.ok && is_connection_failure_code(item.result.error_code);
}

bool is_traced_dml_keyword(const std::string& keyword) {
  return keyword == "INSERT" || keyword == "UPDATE" ||
         keyword == "DELETE" || keyword == "REPLACE";
}

// Compact error text for one failed mirror attempt, stored on the SQL record
// as replica_first_error when the first attempt failed (typically before the
// once-only replica connection retry).
std::string attempt_trace_error(const UpstreamAttemptTrace& trace) {
  if (trace.ok) return std::string();
  std::string message = trace.error_message;
  if (message.empty() && trace.connect_failed) message = trace.connect_error;
  if (trace.error_code != 0) {
    if (message.empty()) return std::to_string(trace.error_code);
    return std::to_string(trace.error_code) + ": " + message;
  }
  if (!message.empty()) return message;
  if (trace.connect_failed) return "connect failed";
  return "unknown error";
}

void enqueue_work(uvcpp::uvcpp_loop* loop, WorkItem* item) {
  uvcpp::uvcpp_work* w = new uvcpp::uvcpp_work();
  w->set_data(item);
  w->queue_work(
      loop,
      [](uvcpp::uvcpp_work* self) {
        WorkItem* it = static_cast<WorkItem*>(self->get_data());
        if (it == nullptr) return;
        if (it->op == WorkItem::Op::kCallback) return;
        struct WorkElapsedGuard {
          WorkItem* item;
          uint64_t started;
          ~WorkElapsedGuard() { item->elapsed_ms = now_ms() - started; }
        } elapsed_guard{it, now_ms()};
        if (it->op == WorkItem::Op::kBinlog) {
          UpstreamConnection c;
          std::string err;
          if (!c.connect(it->backend, it->config, &err)) {
            it->result.set_error(2003, "HY000", "connect failed: " + err);
            it->connect_failed = true;
            return;
          }
          return;
        }
        auto run_attempt = [&]() {
          const uint64_t attempt_started = now_ms();
          bool freshly_connected = false;
          struct AttemptTraceGuard {
            WorkItem* item;
            uint64_t started;
            const bool* fresh;
            ~AttemptTraceGuard() {
              if (!item->mirror) return;
              UpstreamAttemptTrace trace;
              trace.freshly_connected = *fresh;
              trace.connect_failed = item->connect_failed;
              trace.connect_error = item->connect_error;
              trace.ok = item->result.ok;
              trace.error_code = item->result.error_code;
              trace.sqlstate = item->result.sqlstate;
              trace.error_message = item->result.error_message;
              trace.affected_rows = item->result.affected_rows;
              trace.last_insert_id = item->result.last_insert_id;
              trace.info = item->result.info;
              trace.elapsed_ms = now_ms() - started;
              item->attempt_traces.push_back(std::move(trace));
            }
          } trace_guard{it, attempt_started, &freshly_connected};
          if (!it->conn) it->conn.reset(new UpstreamConnection());
          if (it->conn->connected() && it->multi_statements &&
              !it->conn->multi_enabled()) {
            // The pooled write connection was opened without multi-statements;
            // reconnect once so a batch can use one round trip.
            it->conn->disconnect();
          }
          if (!it->conn->connected()) {
            if (!it->conn->connect(it->backend, it->config, &it->connect_error,
                                   it->multi_statements)) {
              it->connect_failed = true;
              it->result.set_error(2003, "HY000", it->connect_error);
              return;
            }
            freshly_connected = true;
          }
          if (freshly_connected && !it->session_sql_mode_sql.empty()) {
            it->result =
                it->conn->run_query(it->session_sql_mode_sql, it->db, nullptr);
            if (!it->result.ok) return;
          }
          if (!it->pre_sql.empty()) {
            QueryResult pre = it->conn->run_query(it->pre_sql, it->db, nullptr);
            if (!pre.ok) {
              it->result = std::move(pre);
              return;
            }
            it->pre_sql_ok = true;
          }
          if (it->prepare_only) {
            it->result = it->conn->prepare_metadata(it->sql, it->db);
            return;
          }
          if (it->outbox != nullptr && !it->outbox_sqls.empty() &&
              !it->outbox_tx_id.empty()) {
            std::string oerr;
            if (!it->outbox->prepare(it->outbox_tx_id, it->outbox_db,
                                     it->outbox_sqls, &oerr)) {
              it->result.set_error(
                  1105, "HY000",
                  "outbox prepare failed: " + oerr);
              return;
            }
          }
          if (!it->batch_sql.empty()) {
            it->result = it->conn->run_batch(
                it->batch_sql, it->db,
                it->cancel ? it->cancel.get() : nullptr);
          } else {
            it->result = it->conn->run_query(
                it->sql, it->db,
                it->cancel ? it->cancel.get() : nullptr);
          }
          if (it->outbox != nullptr && !it->outbox_tx_id.empty()) {
            std::string oerr;
            if (it->result.ok) {
              if (!it->outbox->mark_committed(it->outbox_tx_id, &oerr)) {
                std::fprintf(stderr,
                             "[outbox] mark_committed %s failed: %s\n",
                             it->outbox_tx_id.c_str(), oerr.c_str());
              }
            } else if (!it->outbox_ddl) {
              it->outbox->discard(it->outbox_tx_id, &oerr);
            } else {
              std::fprintf(stderr,
                           "[outbox] DDL transaction %s failed on primary; "
                           "leaving prepared record\n",
                           it->outbox_tx_id.c_str());
            }
          }
          if (!it->batch_sql.empty()) {
            // Replay result is checked as a batch, not affected-row-by-row.
          } else if (it->rewrite_on_update && it->result.ok &&
              it->result.affected_rows > 0) {
            std::string rewritten;
            std::string rewrite_err;
            if (build_on_update_update_sql(*it->conn, it->config, it->sql,
                                           it->db, &rewritten, &rewrite_err)) {
              it->mirror_sql = rewritten;
            } else if (!rewrite_err.empty()) {
              std::fprintf(stderr,
                           "[proxy] ON UPDATE rewrite skipped: %.200s\n",
                           rewrite_err.c_str());
            }
          }
          if (it->rewrite_insert && it->result.ok &&
              it->result.affected_rows > 0) {
            std::string rewritten;
            std::string rewrite_err;
            if (build_auto_increment_insert_sql(*it->conn, it->config, it->sql,
                                                it->db, it->result.last_insert_id,
                                                it->result.affected_rows,
                                                &rewritten, &rewrite_err)) {
              it->mirror_sql = rewritten;
            } else if (!rewrite_err.empty()) {
              std::fprintf(stderr,
                           "[proxy] AUTO_INCREMENT rewrite skipped: %.200s\n",
                           rewrite_err.c_str());
            }
          }
        };
        run_attempt();
        // A lost/unavailable replica connection is transient (replica restart,
        // handshake timeout, server gone away): retry the same statement once
        // on a fresh connection before the normal failure path can latch the
        // replica. SQL-level errors (1062/1146/...) are never retried.
        if (it->retry_connection && !(it->cancel && it->cancel->requested()) &&
            mirror_connection_failure(*it)) {
          it->conn.reset();
          it->result = QueryResult();
          it->connect_failed = false;
          it->connect_error.clear();
          it->pre_sql_ok = false;
          it->mirror_sql.clear();
          run_attempt();
        }
      },
      [](uvcpp::uvcpp_work* self, int status) {
        (void)status;
        WorkItem* it = static_cast<WorkItem*>(self->get_data());
        // invoke_completion clears the slot before calling back, so deleting
        // the request object here is safe.
        delete self;
        if (it == nullptr) return;
        if (it->op == WorkItem::Op::kCallback) {
          auto fn = std::move(it->callback);
          delete it;
          if (fn) fn();
          return;
        }
        if (it->op == WorkItem::Op::kBinlog) {
          if (it->owner != nullptr) {
            it->owner->on_binlog_captured(it->owner, it->failure,
                                          it->connection_id, it->binlog,
                                          it->mirror);
          }
          delete it;
          return;
        }
        ClientSession* s = it->session;
        if (s != nullptr && it->alive && it->alive->alive.load()) {
          s->on_work_done(it);  // deletes `it`
        } else {
          delete it;
        }
      });
}

std::string status_json(const QueryResult& r) {
  std::string out = "{\"status\":";
  out += r.ok ? "\"ok\"" : "\"error\"";
  out += ",\"rows\":";
  out += std::to_string(r.rows.size());
  out += ",\"columns\":";
  out += std::to_string(r.columns.size());
  out += ",\"affected_rows\":";
  out += std::to_string(r.affected_rows);
  if (!r.ok) {
    out += ",\"error_code\":";
    out += std::to_string(r.error_code);
    out += ",\"sqlstate\":";
    out += json_quote(r.sqlstate);
    out += ",\"error\":";
    out += json_quote(r.error_message);
  }
  out += "}";
  return out;
}

std::string first_diff_json(const ComparisonResult* cmp) {
  if (cmp == nullptr) return "null";
  std::string out = "{\"has_diff\":";
  out += cmp->has_first_diff ? "true" : "false";
  out += ",\"reason\":";
  out += json_quote(cmp->reason);
  out += ",\"order_by_present\":";
  out += cmp->order_by_present ? "true" : "false";
  out += ",\"order_only\":";
  out += cmp->order_only ? "true" : "false";
  if (cmp->has_first_diff) {
    out += ",\"row\":";
    out += std::to_string(cmp->first_diff_row);
    out += ",\"col\":";
    out += std::to_string(cmp->first_diff_col);
    if (!cmp->cell_diffs.empty()) {
      const CellDiff& d = cmp->cell_diffs[0];
      out += ",\"mysql\":";
      out += d.primary_null ? "null" : json_quote(d.primary);
      out += ",\"wodenbase\":";
      out += d.mirror_null ? "null" : json_quote(d.mirror);
    }
  }
  out += ",\"column_diffs\":[";
  for (std::size_t i = 0; i < cmp->column_diffs.size(); ++i) {
    const ColumnDiff& d = cmp->column_diffs[i];
    if (i) out += ",";
    out += "{\"index\":";
    out += std::to_string(d.index);
    out += ",\"mysql_name\":";
    out += json_quote(d.primary_name);
    out += ",\"wodenbase_name\":";
    out += json_quote(d.mirror_name);
    out += ",\"mysql_type\":";
    out += std::to_string(d.primary_type);
    out += ",\"wodenbase_type\":";
    out += std::to_string(d.mirror_type);
    out += "}";
  }
  out += "],\"cell_diffs\":[";
  for (std::size_t i = 0; i < cmp->cell_diffs.size(); ++i) {
    const CellDiff& d = cmp->cell_diffs[i];
    if (i) out += ",";
    out += "{\"row\":";
    out += std::to_string(d.row);
    out += ",\"col\":";
    out += std::to_string(d.col);
    out += ",\"mysql\":";
    out += d.primary_null ? "null" : json_quote(d.primary);
    out += ",\"wodenbase\":";
    out += d.mirror_null ? "null" : json_quote(d.mirror);
    out += "}";
  }
  out += "],\"truncated\":";
  out += cmp->diff_truncated ? "true" : "false";
  out += "}";
  return out;
}

std::string query_error_text(const QueryResult& r, const std::string& note) {
  if (!r.ok) {
    std::string out;
    if (r.error_code != 0) out = std::to_string(r.error_code) + ": ";
    out += !r.error_message.empty() ? r.error_message : note;
    if (out.empty()) out = "error";
    return out;
  }
  return note.empty() ? "error" : note;
}

std::string record_head(const std::string& kind, uint64_t connection_id,
                        const std::string& sql) {
  std::string out = "{\"ts\":";
  out += json_quote(iso8601_now());
  out += ",\"kind\":";
  out += json_quote(kind);
  out += ",\"replica_engine\":";
  out += json_quote(replica_engine_copy());
  out += ",\"connection_id\":";
  out += std::to_string(connection_id);
  out += ",\"sql\":";
  out += json_quote(sql);
  out += ",\"same\":false";
  return out;
}

}  // namespace

// ---------------------------------------------------------------------------
// Record builders
// ---------------------------------------------------------------------------

std::string build_diff_record(const std::string& kind, uint64_t connection_id,
                              const std::string& sql,
                              const QueryResult& primary, uint64_t primary_ms,
                              const QueryResult& mirror, uint64_t mirror_ms,
                              const ComparisonResult* cmp,
                              const CaptureLimits& limits,
                              const std::string& mirror_note) {
  std::string out = record_head(kind, connection_id, sql);
  out += ",\"mysql\":";
  out += status_json(primary);
  out += ",\"mysql_elapsed_ms\":";
  out += std::to_string(primary_ms);
  out += ",\"wodenbase\":";
  out += status_json(mirror);
  out += ",\"wodenbase_elapsed_ms\":";
  out += std::to_string(mirror_ms);
  if (!mirror_note.empty()) {
    out += ",\"wodenbase_note\":";
    out += json_quote(mirror_note);
  }
  out += ",\"first_diff\":";
  out += first_diff_json(cmp);
  out += ",\"mysql_result\":";
  out += capture_to_json(capture_result(primary, limits));
  out += ",\"wodenbase_result\":";
  out += capture_to_json(capture_result(mirror, limits));
  out += "}";
  return out;
}

std::string build_write_failed_record(uint64_t connection_id,
                                      const std::string& sql,
                                      const QueryResult& primary,
                                      uint64_t primary_ms,
                                      const QueryResult& mirror,
                                      uint64_t mirror_ms,
                                      const std::string& mirror_note,
                                      const std::string& detail) {
  std::string out = record_head("write_failed", connection_id, sql);
  out += ",\"mysql\":";
  out += status_json(primary);
  out += ",\"mysql_elapsed_ms\":";
  out += std::to_string(primary_ms);
  out += ",\"wodenbase\":";
  out += status_json(mirror);
  out += ",\"wodenbase_elapsed_ms\":";
  out += std::to_string(mirror_ms);
  if (!mirror_note.empty()) {
    out += ",\"wodenbase_note\":";
    out += json_quote(mirror_note);
  }
  if (!detail.empty()) {
    out += ",\"detail\":";
    out += json_quote(detail);
  }
  out += "}";
  return out;
}

std::string attempt_trace_array_json(
    const std::vector<UpstreamAttemptTrace>& attempts) {
  std::string out = "[";
  for (std::size_t i = 0; i < attempts.size(); ++i) {
    const UpstreamAttemptTrace& a = attempts[i];
    if (i) out += ",";
    out += "{\"attempt\":" + std::to_string(i + 1);
    out += ",\"freshly_connected\":";
    out += a.freshly_connected ? "true" : "false";
    out += ",\"connect_failed\":";
    out += a.connect_failed ? "true" : "false";
    out += ",\"connect_error\":" + json_quote(a.connect_error);
    out += ",\"status\":";
    out += a.ok ? "\"ok\"" : "\"error\"";
    if (!a.ok) {
      out += ",\"error_code\":" + std::to_string(a.error_code);
      out += ",\"sqlstate\":" + json_quote(a.sqlstate);
      out += ",\"error\":" + json_quote(a.error_message);
    }
    out += ",\"affected_rows\":" + std::to_string(a.affected_rows);
    out += ",\"last_insert_id\":" + std::to_string(a.last_insert_id);
    if (!a.info.empty()) out += ",\"info\":" + json_quote(a.info);
    out += ",\"elapsed_ms\":" + std::to_string(a.elapsed_ms);
    out += "}";
  }
  out += "]";
  return out;
}

std::string build_write_trace_record(
    const std::string& stage, uint64_t connection_id,
    const std::string& sql_kind, const std::string& db,
    const std::string& sql, const std::string& mirror_sql,
    const QueryResult& primary, uint64_t primary_ms,
    const std::vector<UpstreamAttemptTrace>& attempts,
    const QueryResult* mirror, uint64_t mirror_ms,
    const std::string& note, const std::string& outcome) {
  std::string out = record_head("write_trace", connection_id, sql);
  out += ",\"stage\":" + json_quote(stage);
  out += ",\"sql_kind\":" + json_quote(sql_kind);
  out += ",\"db\":" + json_quote(db);
  if (!mirror_sql.empty() && mirror_sql != sql) {
    out += ",\"mirror_sql\":" + json_quote(mirror_sql);
  }
  out += ",\"client_reply\":";
  out += (stage == "primary_done" && outcome == "primary_error")
             ? "\"error\""
             : "\"ok\"";
  out += ",\"mysql\":" + status_json(primary);
  out += ",\"mysql_elapsed_ms\":" + std::to_string(primary_ms);
  out += ",\"mirror_attempts\":" + attempt_trace_array_json(attempts);
  out += ",\"mirror_retried\":";
  out += attempts.size() > 1 ? "true" : "false";
  if (mirror != nullptr) {
    out += ",\"wodenbase\":" + status_json(*mirror);
    out += ",\"wodenbase_elapsed_ms\":" + std::to_string(mirror_ms);
  }
  if (!note.empty()) out += ",\"note\":" + json_quote(note);
  out += ",\"outcome\":" + json_quote(outcome);
  out += "}";
  return out;
}

// ---------------------------------------------------------------------------
// ProxyContext
// ---------------------------------------------------------------------------

ProxyContext::ProxyContext(const Config& cfg, DiffLogger* logger,
                           FailureState* state, AuthStore* auth,
                           SqlStore* sql_store, TxOutbox* tx_outbox)
    : cfg_(cfg),
      logger_(logger),
      state_(state),
      auth_(auth),
      sql_store_(sql_store),
      tx_outbox_(tx_outbox) {
  stop_on_mismatch_.store(cfg.stop_on_read_mismatch);
  mirror_enabled_.store(cfg.proxy_enabled);
  // Log records carry the replica engine so an experimental backend is
  // visible in the SQL log too, not just in /api/status.
  set_replica_engine(cfg_.mirror.engine);
}

Config ProxyContext::cfg() const {
  std::lock_guard<std::mutex> lock(cfg_mu_);
  return cfg_;
}

void ProxyContext::apply_config(const Config& cfg) {
  bool read_mode_only = false;
  {
    std::lock_guard<std::mutex> lock(cfg_mu_);
    read_mode_only = only_read_mode_changed(cfg_, cfg) &&
                     cfg_.read_mode != cfg.read_mode;
    cfg_ = cfg;
  }
  // Keep the binlog sync monitor on the same upstream/settings snapshot when
  // configuration is applied live, not only at process startup.
  if (binlog_sync_ != nullptr) binlog_sync_->update_config(cfg);
  stop_on_mismatch_.store(cfg.stop_on_read_mismatch);
  set_replica_engine(cfg.mirror.engine);
  // A read_mode-only switch is picked up by each command from cfg(); it must
  // not reset upstream connections, current_db or open transactions.
  if (read_mode_only) return;
  const std::vector<ClientSession*> copy = sessions_;
  for (ClientSession* s : copy) {
    if (s != nullptr && !s->closed()) s->on_config_updated();
  }
}

ProxyContext::~ProxyContext() {}

bool ProxyContext::is_loopback_peer(const std::string& ip) const {
  return is_loopback_host(ip);
}

void ProxyContext::remove_session(ClientSession* s) {
  sessions_.erase(std::remove(sessions_.begin(), sessions_.end(), s),
                  sessions_.end());
}

void ProxyContext::abort_all_mirror() {
  const std::vector<ClientSession*> copy = sessions_;
  for (ClientSession* s : copy) {
    if (s != nullptr && !s->closed()) s->abort_mirror();
  }
}

bool ProxyContext::replica_locked() const {
  return failure_pending_.load() ||
         (state_ != nullptr && state_->failed());
}

bool ProxyContext::wodenbase_failed() const {
  return !mirror_enabled_.load() || replica_locked();
}

bool ProxyContext::binlog_mode() const {
  return cfg().mode == "binlog_test";
}

bool ProxyContext::replica_read_allowed() const {
  if (!mirror_enabled_.load()) return false;
  // binlog_test never latches: a persisted FailureState from mirror_test must
  // not block read timing after switching modes.
  if (binlog_mode()) return true;
  return !replica_locked();
}

void ProxyContext::set_mirror_enabled(bool enabled) {
  mirror_enabled_.store(enabled);
}

bool ProxyContext::resume_mirror(std::string* err) {
  if (state_ != nullptr) {
    if (!state_->clear(err)) return false;
  }
  failure_pending_.store(false);
  failure_generation_.fetch_add(1);
  mirror_enabled_.store(true);
  return true;
}

void ProxyContext::post_to_loop(std::function<void()> fn) {
  if (loop_ == nullptr) {
    if (fn) fn();
    return;
  }
  WorkItem* item = new WorkItem();
  item->op = WorkItem::Op::kCallback;
  item->callback = std::move(fn);
  enqueue_work(loop_, item);
}

void ProxyContext::request_shutdown() {
  shutting_down_.store(true);
  if (loop_ != nullptr) loop_->stop();
}

void ProxyContext::begin_failure(const std::string& reason,
                                 uint64_t connection_id,
                                 const std::string& sql) {
  bool expected = false;
  if (!failure_pending_.compare_exchange_strong(expected, true)) return;
  std::shared_ptr<FailureCapture> cap(new FailureCapture());
  cap->generation = failure_generation_.fetch_add(1) + 1;
  cap->reason = reason;
  cap->connection_id = connection_id;
  cap->sql = sql;
  cap->started = iso8601_now();
  // No further mirror work may start once this returns.
  abort_all_mirror();
  const Config cfg = this->cfg();

  auto spawn = [&](bool mirror) {
    WorkItem* it = new WorkItem();
    it->op = WorkItem::Op::kBinlog;
    it->owner = this;
    it->mirror = mirror;
    it->connection_id = connection_id;
    it->backend = mirror ? cfg.mirror : cfg.primary;
    it->config = cfg;
    it->db = mirror
                 ? (cfg.mirror.db.empty() ? cfg.primary.db : cfg.mirror.db)
                 : cfg.primary.db;
    // The capture must outlive both workers; it is held by the context.
    {
      std::lock_guard<std::mutex> lock(pending_mu_);
      pending_captures_.push_back(cap);
    }
    it->failure = cap.get();
    enqueue_work(loop_, it);
  };
  spawn(false);
  spawn(true);
  std::fprintf(stderr,
               "[proxy] 从库 failure (%s) on connection %llu; latching "
               "FAILED and capturing binlog positions\n",
               reason.c_str(),
               static_cast<unsigned long long>(connection_id));
}

void ProxyContext::on_binlog_captured(ProxyContext* owner, FailureCapture* cap,
                                      uint64_t connection_id,
                                      BinlogPosition pos, bool mirror) {
  (void)owner;
  if (cap == nullptr) return;
  bool ready = false;
  {
    std::lock_guard<std::mutex> lock(cap->mu);
    if (mirror) {
      cap->mirror = pos;
    } else {
      cap->mysql = pos;
    }
    ++cap->captured;
    ready = cap->captured >= 2;
  }
  if (!ready) return;
  // A capture that belongs to a failure already cleared by the operator must
  // not write FAILED back into the state file / re-lock the replica branch.
  if (failure_pending_.load() &&
      cap->generation == failure_generation_.load()) {
    finalize_failure(cap);
  }
  {
    std::lock_guard<std::mutex> lock(pending_mu_);
    for (auto it = pending_captures_.begin(); it != pending_captures_.end();
         ++it) {
      if (it->get() == cap) {
        pending_captures_.erase(it);
        break;
      }
    }
  }
  (void)connection_id;
}

void ProxyContext::finalize_failure(FailureCapture* cap) {
  std::string err;
  if (state_ != nullptr) {
    state_->fail(cap->reason, cap->sql, cap->mysql, cap->mirror, &err);
  }
  std::string body = record_head("stopped", cap->connection_id, cap->sql);
  body += ",\"reason\":";
  body += json_quote(cap->reason);
  body += ",\"stopped_at\":";
  body += json_quote(cap->started);
  body += ",\"mysql\":{\"binlog\":";
  body += binlog_position_to_json(cap->mysql);
  body += "},\"wodenbase\":{\"binlog\":";
  body += binlog_position_to_json(cap->mirror);
  body += "},\"state_file\":";
  body += json_quote(state_ ? state_->path() : std::string());
  if (!err.empty()) {
    body += ",\"state_write_error\":";
    body += json_quote(err);
  }
  body += "}";
  if (logger_ != nullptr) {
    std::lock_guard<std::mutex> lock(g_log_mu);
    logger_->write_line(body);
  }
  if (!err.empty()) {
    std::fprintf(stderr, "[proxy] state file write failed: %s\n", err.c_str());
  } else {
    std::fprintf(stderr,
                 "[proxy] FAILED latched in %s: every statement is MySQL-only "
                 "until restarted with PROXY_RESET_FAILURE=1\n",
                 state_ ? state_->path().c_str() : "(none)");
  }
}

// ---------------------------------------------------------------------------
// ClientSession
// ---------------------------------------------------------------------------

ClientSession::ClientSession(ProxyContext* ctx, uvcpp::uvcpp_tcp_client* client,
                             uint64_t connection_id)
    : ctx_(ctx),
      client_(client),
      connection_id_(connection_id),
      alive_(std::make_shared<SessionToken>()) {
  current_db_ = ctx_->cfg().primary.db;
  connection_key_ = derive_connection_key(connection_id_);
  primary_.backend = ctx_->cfg().primary;
  mirror_.backend = ctx_->cfg().mirror;
  // Use the authenticated proxy user's mapped upstream account, falling back
  // to the configured primary user. The password always comes from the
  // configuration: the auth file never stores upstream secrets.
  primary_.backend.user = ctx_->cfg().primary.user;
  mirror_.backend.user = ctx_->cfg().mirror.user;
  primary_.conn.reset(new UpstreamConnection());
  mirror_.conn.reset(new UpstreamConnection());
}

ClientSession::~ClientSession() {
  alive_->alive.store(false);
  stop_timers();
}

void ClientSession::attach() {
  uvcpp::uvcpp_tcp_client* c = client_;
  ClientSession* self = this;
  c->add_close_observer([self]() { self->on_closed(); });
  c->read_start_events(
      [self](uvcpp::uvcpp_tcp_client&, const uvcpp::net_read_result& r) {
        if (self->closed_ || self->tore_down_) return;
        if (r.is_data()) {
          self->on_data(r.data, r.size);
        } else {
          // The close observer performs the teardown; here we only stop
          // accepting input.
          self->quit_requested_ = true;
        }
      });

  // The peer address decides whether the no-auth fallback may be used, so
  // capture it before the first handshake response is parsed. The address is
  // a numeric literal (libuv resolves it), which is what is_loopback_host
  // expects.
  if (peer_ip_.empty() && c != nullptr) {
    std::string ip;
    int port = 0;
    c->getPeerAddrs(ip, port);
    peer_ip_ = ip;
  }

  PacketOut hs;
  scramble_ = build_scramble(connection_id_);
  build_handshake_v10(&hs, static_cast<uint32_t>(connection_id_ & 0xffffffffu),
                      ctx_->server_version(), scramble_, kServerCapabilities,
                      45);
  write_frame(0, hs);
  ctx_->stats().connections++;
}

void ClientSession::on_data(const char* data, size_t len) {
  if (closed_ || tore_down_) return;
  input_.append(data, len);
  process_input();
}

void ClientSession::on_closed() {
  if (tore_down_) return;
  if (authenticated_ && (in_command_ || write_in_flight_)) {
    std::string body = "{\"ts\":";
    body += json_quote(iso8601_now());
    body += ",\"kind\":\"client_closed\"";
    body += ",\"replica_engine\":";
    body += json_quote(replica_engine_copy());
    body += ",\"connection_id\":";
    body += std::to_string(connection_id_);
    body += ",\"sql_kind\":";
    body += json_quote(SqlStore::classify_kind(cmd_.sql));
    body += ",\"db\":";
    body += json_quote(current_db_);
    body += ",\"in_command\":";
    body += in_command_ ? "true" : "false";
    body += ",\"waiting_mysql\":";
    body += waiting_mysql_ ? "true" : "false";
    body += ",\"write_link_busy\":";
    body += write_link_busy_ ? "true" : "false";
    body += ",\"sql\":";
    body += json_quote(cmd_.sql);
    body += "}";
    log_json(body);
  }
  tore_down_ = true;
  closed_ = true;
  alive_->alive.store(false);
  stop_timers();
  abort_mirror();
  ctx_->remove_session(this);
}

void ClientSession::abort_mirror() {
  for (auto& job : mirror_queue_) {
    job->aborted = true;
    if (job->route != MirrorJob::Route::kCompare) {
      if (job->cancel) job->cancel->request();
      continue;
    }
    emit_job_record(job, "error", 0, "cancelled");
  }
  mirror_queue_.clear();
  for (auto& job : pending_reads_) {
    job->aborted = true;
    if (job->route == MirrorJob::Route::kTimingOnly) {
      emit_job_record(job, "success",
                      job->have_result ? job->elapsed_ms : 0,
                      "从库计时失败：cancelled", "primary");
    } else {
      emit_job_record(job, "error", job->elapsed_ms, "cancelled");
    }
  }
  pending_reads_.clear();
  if (active_job_) {
    active_job_->aborted = true;
    if (active_job_->route == MirrorJob::Route::kCompare) {
      emit_job_record(active_job_, "error",
                      now_ms() > active_job_->started_ms
                          ? now_ms() - active_job_->started_ms
                          : 0,
                      "cancelled");
    } else if (active_job_->route == MirrorJob::Route::kTimingOnly) {
      emit_job_record(active_job_, "success",
                      active_job_->have_result ? active_job_->elapsed_ms : 0,
                      "从库计时失败：cancelled", "primary");
    }
    if (active_job_->cancel) active_job_->cancel->request();
  }
  // Replica/race direct reads never latch; if the replica side was abandoned
  // while the command is still waiting, fall back to (or wait for) primary.
  if (!closed_ && !tore_down_) abandon_direct_replica_route("从库已锁定");
  // A foreground read waiting on the join window is answered from MySQL now.
  // When this abort was triggered from that read's own answer path (the
  // immediate-diff case in on_mirror_done / on_timer), that caller sends the
  // result itself; mark the job answered so it cannot send a second response.
  if (in_command_ && read_job_ && read_job_->answer_pending) {
    arm_timer(0, 0);
    if (read_job_->route == MirrorJob::Route::kTimingOnly) {
      emit_job_record(read_job_, "success",
                      read_job_->have_result ? read_job_->elapsed_ms : 0,
                      "从库计时失败：cancelled", "primary");
    } else {
      emit_job_record(read_job_, "error",
                      now_ms() > read_job_->started_ms
                          ? now_ms() - read_job_->started_ms
                          : 0,
                      "cancelled");
    }
    read_job_->answer_pending = false;
    read_job_->abandoned = true;
    if (!read_job_->answered) {
      read_job_->answered = true;
      send_result(read_job_->answer_seq, primary_result_);
    }
    read_job_.reset();
    finish_command();
  }
  // Race records waiting on an abandoned branch must still be written. Use
  // the observed elapsed time for the branch that never completed.
  finalize_pending_race_records(now_ms());
}

void ClientSession::abandon_direct_replica_route(const std::string& why) {
  if (closed_ || tore_down_) return;
  auto cancel_job = [this](const std::shared_ptr<MirrorJob>& job) {
    if (!job) return;
    job->aborted = true;
    if (job->cancel) job->cancel->request();
    mirror_queue_.erase(
        std::remove(mirror_queue_.begin(), mirror_queue_.end(), job),
        mirror_queue_.end());
  };
  if (read_route_ == ReadRoute::kReplica && replica_read_job_) {
    auto job = replica_read_job_;
    replica_read_job_.reset();
    cancel_job(job);
    if (in_command_ && !replica_fallback_) {
      start_primary_fallback("从库已锁定，已改为主库返回");
    }
    return;
  }
  if (read_route_ == ReadRoute::kRace && race_read_job_) {
    auto job = race_read_job_;
    race_read_job_.reset();
    if (job) {
      const uint64_t now = now_ms();
      race_replica_ms_ = now > job->started_ms ? now - job->started_ms : 0;
    }
    cancel_job(job);
    if (!in_command_ || race_answered_) return;
    race_replica_done_ = true;
    race_replica_ok_ = false;
    race_replica_error_ = why;
    if (race_primary_done_) {
      if (race_primary_ok_) {
        finish_race_answer(race_primary_result_, "primary",
                           race_primary_ms_, 0, "主库返回");
      } else {
        finish_race_answer(race_primary_result_, "primary",
                           race_primary_ms_, 0,
                           query_error_text(race_primary_result_, "mysql error"));
      }
    }
  }
}

void ClientSession::maybe_abandon_direct_on_lock() {
  if (closed_ || tore_down_) return;
  if (read_route_ == ReadRoute::kReplica && replica_read_job_ &&
      !replica_fallback_) {
    abandon_direct_replica_route("从库已锁定");
  } else if (read_route_ == ReadRoute::kRace && race_read_job_) {
    abandon_direct_replica_route("从库已锁定");
  }
}

void ClientSession::on_config_updated() {
  if (closed_ || tore_down_) return;
  const Config cfg = ctx_->cfg();
  primary_.backend = cfg.primary;
  mirror_.backend = cfg.mirror;
  primary_.backend.user = cfg.primary.user;
  mirror_.backend.user = cfg.mirror.user;
  if (!cfg.primary.db.empty()) current_db_ = cfg.primary.db;
  if (!in_command_ && !read_link_busy_ && !write_link_busy_ &&
      !race_primary_inflight_) {
    primary_.conn.reset(new UpstreamConnection());
    mirror_.conn.reset(new UpstreamConnection());
    mirror_read_.conn.reset(new UpstreamConnection());
    mirror_tx_open_ = false;
    config_refresh_pending_ = false;
  } else {
    // Apply the new backend snapshot on the next command boundary; in-flight
    // primary/mirror work finishes with the config it started with.
    config_refresh_pending_ = true;
  }
}

void ClientSession::close_socket() {
  if (socket_closing_) return;
  socket_closing_ = true;
  if (client_ != nullptr) {
    uvcpp::uvcpp_tcp_client* c = client_;
    std::shared_ptr<SessionToken> alive = alive_;
    c->close([alive]() { (void)alive; });
  }
}

void ClientSession::process_input() {
  std::size_t offset = 0;
  for (;;) {
    std::string payload;
    uint8_t seq = 0;
    const int rc = take_packet(input_, &offset, &payload, &seq);
    if (rc == 0) break;
    if (rc < 0) {
      PacketOut pkt;
      build_err(&pkt, 1152, "08S01", "Malformed packet from client");
      write_frame(static_cast<uint8_t>(seq + 1), pkt);
      input_.clear();
      close_socket();
      return;
    }
    if (!handshake_done_) {
      handle_handshake_response(payload, static_cast<uint8_t>(seq + 1));
      if (closed_ || socket_closing_) return;
    } else {
      handle_packet(payload, static_cast<uint8_t>(seq + 1));
      if (closed_ || socket_closing_) return;
    }
    if (quit_requested_) break;
  }
  if (offset > 0) input_.erase(0, offset);
  pump();
}

void ClientSession::handle_packet(const std::string& payload,
                                  uint8_t answer_seq) {
  if (quit_requested_) return;
  if (payload.empty()) {
    write_err(answer_seq, 1064, "42000", "Empty command packet");
    return;
  }
  handle_command(static_cast<uint8_t>(payload[0]), payload.substr(1),
                 answer_seq);
}

void ClientSession::deny_auth(uint8_t seq, const char* log_reason) {
  // ER_ACCESS_DENIED_ERROR with the same text MySQL uses for a wrong password.
  // Unknown user, wrong password and a missing proxy account all return this
  // exact message so the response does not confirm which accounts exist.
  PacketOut pkt;
  build_err(&pkt, 1045, "28000",
            "Access denied for user (using password: YES)");
  write_frame(seq, pkt);
  std::fprintf(stderr,
               "[proxy] connection %llu rejected at handshake: %s\n",
               static_cast<unsigned long long>(connection_id_),
               log_reason != nullptr ? log_reason : "authentication failed");
  close_socket();
}

void ClientSession::handle_handshake_response(const std::string& payload,
                                              uint8_t seq) {
  // The handshake response is the client's first command packet; `seq` is its
  // sequence number plus one, which is exactly what the answer must use.
  // Anything this parser rejects is reported as ER_HANDSHAKE_ERROR (1043) and
  // the socket is closed.
  // A switch answer is a bare auth response: it has no capability block and no
  // username, so the first packet's identity is reused.
  if (auth_switch_sent_) {
    const std::string response = payload;
    bool allowed = false;
    if (ctx_->auth_ready() && ctx_->auth() != nullptr) {
      ProxyUser user;
      if (ctx_->auth()->find_proxy_user(pending_username_, &user) &&
          verify_mysql_native_password(user.native_password_hash, scramble_,
                                       response)) {
        allowed = true;
        authenticated_ = true;
        authenticated_user_ = pending_username_;
        allow_ddl_ = user.allow_ddl;
      }
    }
    if (!allowed) {
      deny_auth(seq, ctx_->auth_ready()
                        ? "bad proxy credentials after auth switch"
                        : "no proxy credentials configured");
      return;
    }
    capabilities_ = pending_capabilities_ & kServerCapabilities;
    if (!pending_database_.empty()) current_db_ = pending_database_;
    handshake_done_ = true;
    PacketOut ok;
    build_ok(&ok, 0, 0, kServerStatusAutocommit);
    write_frame(seq, ok);
    return;
  }

  HandshakeResponse hs;
  std::string perr;
  if (!parse_handshake_response(payload, &hs, &perr)) {
    PacketOut pkt;
    build_err(&pkt, 1043, "08S01", "Malformed handshake response");
    write_frame(seq, pkt);
    std::fprintf(stderr,
                 "[proxy] connection %llu sent a malformed handshake (%s)\n",
                 static_cast<unsigned long long>(connection_id_),
                 perr.c_str());
    close_socket();
    return;
  }

  if (hs.ssl_requested) {
    PacketOut pkt;
    build_err(&pkt, 1043, "08S01",
              "TLS is not supported by this proxy; connect without SSL");
    write_frame(seq, pkt);
    close_socket();
    return;
  }

  capabilities_ = hs.capabilities & kServerCapabilities;

  // 0.2.45 only speaks mysql_native_password. A client that asks for another
  // plugin (caching_sha2_password from a MySQL 8 CLI is the common case) is
  // told to switch. The client then answers with a bare auth response under
  // mysql_native_password, handled by the branch above.
  if (!hs.plugin_name.empty() && hs.plugin_name != "mysql_native_password") {
    pending_username_ = hs.username;
    pending_database_ = hs.database;
    pending_capabilities_ = hs.capabilities;
    auth_switch_sent_ = true;
    scramble_ = build_scramble(connection_id_ ^ 0x5bd1e995ULL);
    PacketOut sw;
    sw.u8(0xfe);  // AuthSwitchRequest
    sw.nul_string("mysql_native_password");
    std::string scramble = scramble_;
    scramble.push_back('\0');
    sw.bytes(scramble.data(), scramble.size());
    write_frame(seq, sw);
    return;
  }

  // Username is safe to log; credentials never are.
  if (!hs.username.empty()) {
    std::fprintf(stderr, "[proxy] connection %llu handshake from user '%.64s'\n",
                 static_cast<unsigned long long>(connection_id_),
                 hs.username.c_str());
  }

  bool allowed = false;
  if (ctx_->auth_ready()) {
    ProxyUser user;
    // An empty auth response means an empty password was sent. The setup rules
    // require at least 8 characters for proxy passwords, so this can never
    // match a configured account.
    if (ctx_->auth() != nullptr &&
        ctx_->auth()->find_proxy_user(hs.username, &user) &&
        verify_mysql_native_password(user.native_password_hash, scramble_,
                                     hs.auth_response)) {
      allowed = true;
      authenticated_ = true;
      authenticated_user_ = hs.username;
      allow_ddl_ = user.allow_ddl;
    }
  }

  if (!allowed) {
    deny_auth(seq, ctx_->auth_ready() ? "bad proxy credentials"
                                      : "no proxy credentials configured");
    return;
  }

  if (!hs.database.empty()) current_db_ = hs.database;
  handshake_done_ = true;

  PacketOut ok;
  build_ok(&ok, 0, 0, kServerStatusAutocommit);
  write_frame(seq, ok);
}

void ClientSession::handle_command(uint8_t cmd, const std::string& payload,
                                   uint8_t answer_seq) {
  switch (cmd) {
    case kComQuit: {
      quit_requested_ = true;
      QueuedCommand q;
      q.kind = QueuedCommand::Kind::kQuit;
      q.seq = answer_seq;
      enqueue(q);
      return;
    }
    case kComPing: {
      QueuedCommand q;
      q.kind = QueuedCommand::Kind::kPing;
      q.seq = answer_seq;
      enqueue(q);
      return;
    }
    case kComInitDb: {
      QueuedCommand q;
      q.kind = QueuedCommand::Kind::kInitDb;
      q.sql = payload;
      q.seq = answer_seq;
      enqueue(q);
      return;
    }
    case kComQuery: {
      const std::vector<std::string> parts = split_statements(payload);
      if (parts.size() > 1) {
        multi_seq_ = answer_seq;
        for (std::size_t i = 0; i < parts.size(); ++i) {
          QueuedCommand q;
          q.kind = QueuedCommand::Kind::kQuery;
          q.sql = parts[i];
          q.seq = answer_seq;
          q.multi = true;
          q.multi_more = (i + 1 < parts.size());
          enqueue(q);
        }
        return;
      }
      QueuedCommand q;
      q.kind = QueuedCommand::Kind::kQuery;
      q.sql = payload;
      q.seq = answer_seq;
      enqueue(q);
      return;
    }
    case kComFieldList:
      ctx_->stats().unsupported++;
      write_err(answer_seq, 1235, "42000",
                "COM_FIELD_LIST is not supported by uvdbproxy 0.2.45; use "
                "SHOW COLUMNS FROM ...");
      return;
    case kComStmtPrepare: {
      uint16_t params = 0;
      if (!count_prepared_params(payload, &params)) {
        write_err(answer_seq, 1064, "42000", "malformed prepared statement");
        return;
      }
      PreparedStmt st;
      st.sql = payload;
      st.num_params = params;
      st.long_data.resize(params);
      st.long_set.assign(params, false);
      const uint32_t id = next_stmt_id_++;
      prepared_[id] = st;
      QueuedCommand q;
      q.kind = QueuedCommand::Kind::kPrepare;
      q.sql = payload;
      q.seq = answer_seq;
      q.stmt_id = id;
      q.num_params = params;
      enqueue(q);
      return;
    }
    case kComStmtExecute: {
      if (payload.size() < 4) {
        write_err(answer_seq, 1210, "HY000", "malformed COM_STMT_EXECUTE");
        return;
      }
      const uint32_t id = static_cast<uint32_t>(
          static_cast<unsigned char>(payload[0])) |
          (static_cast<uint32_t>(static_cast<unsigned char>(payload[1])) << 8) |
          (static_cast<uint32_t>(static_cast<unsigned char>(payload[2])) << 16) |
          (static_cast<uint32_t>(static_cast<unsigned char>(payload[3])) << 24);
      auto it = prepared_.find(id);
      if (it == prepared_.end()) {
        write_err(answer_seq, 1243, "HY000",
                  "Unknown prepared statement handler given to mysqld_stmt_execute");
        return;
      }
      std::string rewritten, perr;
      if (!build_prepared_execute_sql(it->second.sql, payload,
                                      it->second.num_params,
                                      &it->second.last_types,
                                      &it->second.long_data,
                                      &it->second.long_set, &rewritten, &perr)) {
        ctx_->stats().unsupported++;
        write_err(answer_seq, 1210, "HY000",
                  "Incorrect arguments to EXECUTE: " + perr);
        return;
      }
      for (std::size_t i = 0; i < it->second.long_set.size(); ++i) {
        it->second.long_data[i].clear();
        it->second.long_set[i] = false;
      }
      QueuedCommand q;
      q.kind = QueuedCommand::Kind::kQuery;
      q.sql = rewritten;
      q.seq = answer_seq;
      q.binary_result = true;
      enqueue(q);
      return;
    }
    case kComStmtSendLongData: {
      if (payload.size() < 6) return;  // protocol says no response
      const uint32_t id = static_cast<uint32_t>(
          static_cast<unsigned char>(payload[0])) |
          (static_cast<uint32_t>(static_cast<unsigned char>(payload[1])) << 8) |
          (static_cast<uint32_t>(static_cast<unsigned char>(payload[2])) << 16) |
          (static_cast<uint32_t>(static_cast<unsigned char>(payload[3])) << 24);
      const uint16_t param = static_cast<uint16_t>(
          static_cast<unsigned char>(payload[4]) |
          (static_cast<uint16_t>(static_cast<unsigned char>(payload[5])) << 8));
      auto it = prepared_.find(id);
      if (it == prepared_.end() || param >= it->second.num_params) return;
      it->second.long_data[param].append(payload.data() + 6, payload.size() - 6);
      it->second.long_set[param] = true;
      return;
    }
    case kComStmtClose: {
      if (payload.size() >= 4) {
        const uint32_t id = static_cast<uint32_t>(
            static_cast<unsigned char>(payload[0])) |
            (static_cast<uint32_t>(static_cast<unsigned char>(payload[1])) << 8) |
            (static_cast<uint32_t>(static_cast<unsigned char>(payload[2])) << 16) |
            (static_cast<uint32_t>(static_cast<unsigned char>(payload[3])) << 24);
        prepared_.erase(id);
      }
      return;
    }
    case kComStmtReset: {
      if (payload.size() >= 4) {
        const uint32_t id = static_cast<uint32_t>(
            static_cast<unsigned char>(payload[0])) |
            (static_cast<uint32_t>(static_cast<unsigned char>(payload[1])) << 8) |
            (static_cast<uint32_t>(static_cast<unsigned char>(payload[2])) << 16) |
            (static_cast<uint32_t>(static_cast<unsigned char>(payload[3])) << 24);
        auto it = prepared_.find(id);
        if (it != prepared_.end()) {
          for (std::size_t i = 0; i < it->second.long_data.size(); ++i) {
            it->second.long_data[i].clear();
            it->second.long_set[i] = false;
          }
        }
      }
      write_ok(answer_seq, QueryResult());
      return;
    }
    case kComStmtFetch:
      ctx_->stats().unsupported++;
      write_err(answer_seq, 1235, "42000",
                "COM_STMT_FETCH (server cursors) is not supported by uvdbproxy 0.2.45");
      return;
    case kComSetOption:
      // Used for multi-statement toggles. Answer OK without enabling anything:
      // the proxy never sends more than one result set.
      write_ok(answer_seq, QueryResult());
      return;
    case kComResetConnection:
      write_ok(answer_seq, QueryResult());
      return;
    case kComChangeUser:
      ctx_->stats().unsupported++;
      write_err(answer_seq, 1235, "42000",
                "COM_CHANGE_USER is not supported by uvdbproxy 0.2.45");
      return;
    case kComStatistics:
    case kComProcessInfo:
    case kComProcessKill:
    case kComRefresh:
    case kComDebug:
    case kComBinlogDump:
    case kComConnect:
      ctx_->stats().unsupported++;
      write_err(answer_seq, 1235, "42000",
                "this command is not supported by uvdbproxy 0.2.45 "
                "(supported: COM_QUERY, COM_INIT_DB, COM_PING, COM_QUIT)");
      return;
    default: {
      ctx_->stats().unsupported++;
      char msg[96];
      std::snprintf(msg, sizeof(msg),
                    "unknown command byte 0x%02x is not supported by "
                    "uvdbproxy",
                    static_cast<unsigned>(cmd));
      write_err(answer_seq, 1047, "08S01", msg);
      return;
    }
  }
}

// --- command pipeline -----------------------------------------------------

void ClientSession::enqueue(QueuedCommand cmd) {
  queue_.push_back(std::move(cmd));
  pump();
}

void ClientSession::pump() {
  if (closed_ || tore_down_ || socket_closing_ || in_command_) return;
  // When a race was answered by the replica, keep the session's next command
  // queued until the in-flight primary branch completes and returns primary_.conn.
  if (race_primary_inflight_ && race_answered_) return;
  // A transactional race uses the replica write connection for its replica
  // branch; keep the next command queued until that branch returns the
  // connection (even when the primary already answered the client).
  if (tx_race_mirror_inflight_ || tx_race_latch_pending_) return;
  if (queue_.empty()) return;
  start_command();
}

void ClientSession::start_command() {
  if (queue_.empty() || in_command_ || closed_) return;
  if (config_refresh_pending_) {
    const Config cfg = ctx_->cfg();
    primary_.backend = cfg.primary;
    mirror_.backend = cfg.mirror;
    primary_.backend.user = cfg.primary.user;
    mirror_.backend.user = cfg.mirror.user;
    if (!cfg.primary.db.empty()) current_db_ = cfg.primary.db;
    primary_.conn.reset(new UpstreamConnection());
    if (!read_link_busy_) mirror_read_.conn.reset(new UpstreamConnection());
    if (!write_link_busy_) mirror_.conn.reset(new UpstreamConnection());
    config_refresh_pending_ = false;
  }
  cmd_ = queue_.front();
  queue_.pop_front();
  if (cmd_.multi) cmd_.seq = multi_seq_;
  in_command_ = true;
  auto current_allow_ddl = [this]() {
    bool allow = allow_ddl_;
    if (ctx_->auth() != nullptr) {
      ProxyUser u;
      if (ctx_->auth()->find_proxy_user(authenticated_user_, &u)) {
        allow = u.allow_ddl;
      }
    }
    return allow;
  };
  cmd_start_ms_ = now_ms();
  const bool binlog_test = ctx_->binlog_mode();
  // binlog_test always returns primary results and records read_mode=primary;
  // configured replica/race is accepted but ignored for routing.
  cmd_read_mode_ = binlog_test ? "primary" : ctx_->cfg().read_mode;
  cmd_backlog_track_ =
      !binlog_test &&
      (cmd_.kind == QueuedCommand::Kind::kQuery ||
       cmd_.kind == QueuedCommand::Kind::kInitDb) &&
      ctx_->replica_locked();
  cmd_backlog_emitted_ = false;
  cmd_primary_success_ = false;
  cmd_backlog_sql_ = cmd_.kind == QueuedCommand::Kind::kInitDb
                         ? "USE `" + cmd_.sql + "`"
                         : cmd_.sql;
  cmd_backlog_elapsed_ = 0;
  cmd_backlog_affected_ = 0;
  primary_result_ = QueryResult();
  write_primary_ = QueryResult();
  primary_read_ms_ = 0;
  write_primary_ms_ = 0;
  pending_mirror_sql_.clear();
  pending_outbox_tx_id_.clear();
  pending_outbox_db_.clear();
  pending_outbox_sqls_.clear();
  pending_outbox_ddl_ = false;
  completed_outbox_tx_id_.clear();
  cmd_is_tx_read_ = false;
  read_job_.reset();
  write_job_.reset();
  read_route_ = ReadRoute::kPrimary;
  replica_read_job_.reset();
  race_read_job_.reset();
  replica_fallback_ = false;
  replica_fallback_note_.clear();
  replica_fallback_attempts_ = 0;
  replica_fallback_success_attempt_ = 0;
  replica_fallback_first_error_.clear();
  replica_fallback_ms_ = 0;
  race_primary_done_ = false;
  race_primary_ok_ = false;
  race_primary_result_ = QueryResult();
  race_primary_ms_ = 0;
  race_primary_token_ = 0;
  race_replica_done_ = false;
  race_replica_ok_ = false;
  race_replica_result_ = QueryResult();
  race_replica_ms_ = 0;
  race_replica_error_.clear();
  race_replica_attempts_ = 0;
  race_replica_success_attempt_ = 0;
  race_replica_first_error_.clear();
  race_replica_token_ = 0;
  race_answered_ = false;
  tx_race_mirror_inflight_ = false;
  tx_race_latch_pending_ = false;

  switch (cmd_.kind) {
    case QueuedCommand::Kind::kPing:
      write_ok(cmd_.seq, QueryResult());
      finish_command();
      return;
    case QueuedCommand::Kind::kQuit:
      quit_requested_ = true;
      finish_command();
      close_socket();
      return;
    case QueuedCommand::Kind::kInitDb:
      cmd_class_.kind = StatementKind::kPrimaryOnly;
      cmd_class_.first_keyword = "USE";
      cmd_is_read_ = false;
      start_mysql("USE `" + cmd_.sql + "`");
      return;
    case QueuedCommand::Kind::kPrepare: {
      cmd_class_.kind = StatementKind::kPrimaryOnly;
      cmd_class_.first_keyword = "PREPARE";
      cmd_is_read_ = false;
      const ClassifiedStatement pc = classify_sql(cmd_.sql);
      if (is_ddl_keyword(pc.first_keyword) && !current_allow_ddl()) {
        const std::string msg =
            "DDL is not allowed for proxy user '" + authenticated_user_ + "'";
        emit_sql_record(cmd_.sql, "error", 0, 0, 0, msg);
        write_err(cmd_.seq, 1142, "42000", msg);
        finish_command();
        return;
      }
      start_mysql_prepare(cmd_.sql, cmd_.stmt_id, cmd_.num_params);
      return;
    }
    case QueuedCommand::Kind::kQuery:
      break;
  }

  cmd_class_ = classify_sql(cmd_.sql);
  cmd_route_ = route_statement(cmd_.sql, current_db_, ctx_->cfg().target_db);
  cmd_is_read_ = cmd_class_.kind == StatementKind::kRead;
  binary_result_ = cmd_.binary_result;
  cmd_sets_session_sql_mode_ = is_session_sql_mode_set(cmd_.sql);
  if (cmd_sets_session_sql_mode_) {
    // A client connection commonly sets SESSION sql_mode at startup. Mirror it
    // to the replica session and remember it for every newly opened upstream
    // connection of this client session.
    cmd_route_.dual = true;
    cmd_route_.reason = "SET sql_mode mirrored to replica";
  }
  if (binlog_test && !cmd_is_read_) {
    // binlog_test never writes the replica: every non-read statement (DML,
    // DDL, transaction control, SET, USE, stored proc/admin) runs only on the
    // Wodenbase primary. The session still tracks transaction state so later
    // reads know they are inside a transaction.
    cmd_route_.dual = false;
    cmd_route_.reason = "binlog_test 模式不写从库（仅主库执行）";
  }

  // MySQL clients commonly send SET NAMES utf8mb4 as the very first command.
  // Every upstream connection is already opened with utf8mb4, so acknowledge
  // this exact session setting locally instead of waiting for a fresh primary
  // connection/auth handshake before the client connection is usable.
  {
    std::string norm;
    norm.reserve(cmd_.sql.size());
    bool in_space = false;
    for (char c : cmd_.sql) {
      if (std::isspace(static_cast<unsigned char>(c))) {
        if (!in_space && !norm.empty()) norm.push_back(' ');
        in_space = true;
      } else {
        norm.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
        in_space = false;
      }
    }
    while (!norm.empty() && norm.back() == ' ') norm.pop_back();
    if (norm == "SET NAMES UTF8MB4" || norm == "SET NAMES 'UTF8MB4'" ||
        norm == "SET NAMES \"UTF8MB4\"") {
      cmd_primary_success_ = true;
      emit_sql_record(cmd_.sql, "success", 0, 0, 0, std::string());
      write_ok(cmd_.seq, QueryResult());
      finish_command();
      return;
    }
  }

  const std::string& first_kw = cmd_class_.first_keyword;
  if (is_ddl_keyword(first_kw) && !current_allow_ddl()) {
    const std::string msg =
        "DDL is not allowed for proxy user '" + authenticated_user_ + "'";
    emit_sql_record(cmd_.sql, "error", 0, 0, 0, msg);
    write_err(cmd_.seq, 1142, "42000", msg);
    finish_command();
    return;
  }
  const bool tx_start = first_kw == "BEGIN" ||
                        (first_kw == "START" &&
                         cmd_.sql.find("TRANSACTION") != std::string::npos);
  // ROLLBACK TO SAVEPOINT is not a transaction end; treat savepoints as
  // primary-only and keep the flag until the real COMMIT/ROLLBACK.
  std::string lower_sql = cmd_.sql;
  for (char& c : lower_sql) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  const bool rollback_to = lower_sql.find("rollback to") != std::string::npos;
  const bool tx_end = (first_kw == "COMMIT" && !rollback_to) ||
                      (first_kw == "ROLLBACK" && !rollback_to);
  // Transaction control is handled by the session-level write buffer (or
  // primary-only for engines that do not support savepoints/autocommit=0).
  // Reads inside a transaction or autocommit=0 are answered from the primary.
  if (tx_start || tx_end || rollback_to || first_kw == "SAVEPOINT" ||
      first_kw == "RELEASE") {
    cmd_route_.dual = false;
    cmd_route_.reason = "transaction control buffered";
  }
  if (!binlog_test && cmd_is_read_ && cmd_route_.dual &&
      (in_transaction_ || tx_buffer_mode_ || autocommit_off_)) {
    // Reads inside a transaction are mirrored live on the replica write
    // connection (same transaction snapshot). In read_mode=race the two
    // branches run concurrently and the first successful one answers; the
    // other branch stays in flight only to fill the deferred SQL record.
    cmd_is_tx_read_ = true;
  }

  if (!binlog_test && tx_buffer_mode_ && !cmd_is_read_ &&
      is_dml_keyword(first_kw) &&
      (tx_buffer_.size() >= kTxBufferMaxStatements ||
       tx_buffer_bytes_ + cmd_.sql.size() > kTxBufferMaxBytes)) {
    const std::string msg =
        "uvdbproxy transaction buffer limit exceeded (16 MiB / 10000 statements); "
        "issue ROLLBACK or COMMIT and retry";
    emit_sql_record(cmd_.sql, "error", 0, 0, 0, msg);
    write_err(cmd_.seq, 1105, "HY000", msg);
    finish_command();
    return;
  }
  if (cmd_is_read_) {
    if (cmd_is_tx_read_) {
      if (!ctx_->wodenbase_failed() && cmd_route_.dual) {
        if (cmd_read_mode_ == "race") {
          read_route_ = ReadRoute::kRace;
          start_tx_read_race_mirror();
        } else if (cmd_read_mode_ == "replica") {
          read_route_ = ReadRoute::kReplica;
          start_tx_read_replica_mirror();
          return;
        }
      }
    } else if (ctx_->replica_read_allowed() && cmd_route_.dual) {
      // Only target-database reads are mirrored. SHOW DATABASES, SHOW
      // VARIABLES, SELECT 1 and other global statements are answered by MySQL.
      const std::string read_mode = ctx_->cfg().read_mode;
      if (binlog_test) {
        // binlog_test: run the read on Wodenbase and concurrently on the
        // dedicated MySQL read connection for timing only. The replica result
        // is never compared, logged as a diff, or returned to the client.
        read_job_ = std::make_shared<MirrorJob>();
        read_job_->kind = MirrorJob::Kind::kRead;
        read_job_->route = MirrorJob::Route::kTimingOnly;
        read_job_->token = ++token_seq_;
        read_job_->sql = cmd_.sql;
        read_job_->has_order_by = sql_has_order_by(cmd_.sql);
        read_job_->answer_seq = cmd_.seq;
        read_job_->cancel = std::make_shared<CancelToken>();
        read_job_->started_ms = now_ms();
        read_job_->sql_kind = SqlStore::classify_kind(cmd_.sql);
        read_job_->table_count = SqlStore::count_tables(cmd_.sql);
        read_job_->replica_engine = ctx_->cfg().mirror.engine;
        read_job_->read_mode = "primary";
        start_mirror(read_job_);
      } else if (read_mode == "replica") {
        read_route_ = ReadRoute::kReplica;
        start_replica_read();
        return;
      } else if (read_mode == "race") {
        read_route_ = ReadRoute::kRace;
        start_race_replica_read();
      } else {
        read_job_ = std::make_shared<MirrorJob>();
        read_job_->kind = MirrorJob::Kind::kRead;
        read_job_->route = MirrorJob::Route::kCompare;
        read_job_->token = ++token_seq_;
        read_job_->sql = cmd_.sql;
        read_job_->has_order_by = sql_has_order_by(cmd_.sql);
        read_job_->answer_seq = cmd_.seq;
        read_job_->cancel = std::make_shared<CancelToken>();
        read_job_->started_ms = now_ms();
        read_job_->sql_kind = SqlStore::classify_kind(cmd_.sql);
        read_job_->table_count = SqlStore::count_tables(cmd_.sql);
        read_job_->replica_engine = ctx_->cfg().mirror.engine;
        start_mirror(read_job_);
      }
    }
  }
  if (!binlog_test && ctx_->tx_outbox() != nullptr &&
      !ctx_->wodenbase_failed() && tx_buffer_mode_ && !tx_buffer_.empty()) {
    const int ac_for_outbox = parse_autocommit_setting(lower_sql);
    const bool outbox_commit = first_kw == "COMMIT" && !rollback_to;
    const bool outbox_ac1 = ac_for_outbox == 1 && autocommit_off_;
    const bool outbox_ddl = is_ddl_keyword(first_kw) &&
                            lower_sql.find("temporary") == std::string::npos;
    if (outbox_commit || outbox_ac1 || outbox_ddl) {
      pending_outbox_sqls_ = tx_buffer_;
      if (outbox_ddl && cmd_route_.dual) {
        pending_outbox_sqls_.push_back(cmd_.sql);
      }
      pending_outbox_ddl_ = outbox_ddl;
      pending_outbox_tx_id_ =
          std::to_string(connection_id_) + "-" + std::to_string(now_ms()) +
          "-" + std::to_string(++token_seq_);
      pending_outbox_db_ =
          current_db_.empty() ? ctx_->cfg().target_db : current_db_;
    }
  }
  start_mysql(cmd_.sql);
  if (read_route_ == ReadRoute::kRace) {
    race_primary_inflight_ = true;
    race_primary_token_ = mysql_token_;
  }
}

void ClientSession::start_mysql(const std::string& sql) {
  WorkItem* item = new WorkItem();
  item->op = WorkItem::Op::kQuery;
  item->mirror = false;
  if (primary_.conn) item->conn = std::move(primary_.conn);
  item->backend = primary_.backend;
  item->config = ctx_->cfg();
  item->sql = sql;
  item->db = current_db_;
  if (has_session_sql_mode_) item->session_sql_mode_sql = session_sql_mode_sql_;
  item->outbox = ctx_->binlog_mode() ? nullptr : ctx_->tx_outbox();
  item->outbox_tx_id = pending_outbox_tx_id_;
  item->outbox_db = pending_outbox_db_;
  item->outbox_sqls = pending_outbox_sqls_;
  item->outbox_ddl = pending_outbox_ddl_;
  item->rewrite_on_update =
      !cmd_is_read_ && cmd_route_.dual && cmd_class_.first_keyword == "UPDATE";
  item->rewrite_insert =
      !cmd_is_read_ && cmd_route_.dual && cmd_class_.first_keyword == "INSERT";
  item->session = this;
  item->alive = alive_;
  item->token = ++token_seq_;
  waiting_mysql_ = true;
  mysql_token_ = item->token;
  enqueue_work(ctx_->loop(), item);
}

void ClientSession::start_mysql_prepare(const std::string& sql,
                                        uint32_t stmt_id,
                                        uint16_t num_params) {
  WorkItem* item = new WorkItem();
  item->op = WorkItem::Op::kQuery;
  item->mirror = false;
  item->prepare_only = true;
  item->prepare_stmt_id = stmt_id;
  item->prepare_params = num_params;
  if (primary_.conn) item->conn = std::move(primary_.conn);
  item->backend = primary_.backend;
  item->config = ctx_->cfg();
  item->sql = sql;
  item->db = current_db_;
  if (has_session_sql_mode_) item->session_sql_mode_sql = session_sql_mode_sql_;
  item->session = this;
  item->alive = alive_;
  item->token = ++token_seq_;
  waiting_mysql_ = true;
  mysql_token_ = item->token;
  enqueue_work(ctx_->loop(), item);
}

void ClientSession::start_replica_read() {
  replica_read_job_ = std::make_shared<MirrorJob>();
  std::shared_ptr<MirrorJob> job = replica_read_job_;
  job->kind = MirrorJob::Kind::kRead;
  job->route = MirrorJob::Route::kReplicaRead;
  job->token = ++token_seq_;
  job->sql = cmd_.sql;
  job->has_order_by = sql_has_order_by(cmd_.sql);
  job->answer_seq = cmd_.seq;
  job->cancel = std::make_shared<CancelToken>();
  job->started_ms = now_ms();
  job->sql_kind = SqlStore::classify_kind(cmd_.sql);
  job->table_count = SqlStore::count_tables(cmd_.sql);
  job->replica_engine = ctx_->cfg().mirror.engine;
  start_mirror(job);
}

void ClientSession::start_race_replica_read() {
  race_read_job_ = std::make_shared<MirrorJob>();
  std::shared_ptr<MirrorJob> job = race_read_job_;
  job->kind = MirrorJob::Kind::kRead;
  job->route = MirrorJob::Route::kRaceReplica;
  job->token = ++token_seq_;
  job->sql = cmd_.sql;
  job->has_order_by = sql_has_order_by(cmd_.sql);
  job->answer_seq = cmd_.seq;
  job->cancel = std::make_shared<CancelToken>();
  job->started_ms = now_ms();
  job->sql_kind = SqlStore::classify_kind(cmd_.sql);
  job->table_count = SqlStore::count_tables(cmd_.sql);
  job->replica_engine = ctx_->cfg().mirror.engine;
  race_replica_token_ = job->token;
  start_mirror(job);
}

void ClientSession::start_primary_fallback(const std::string& note) {
  if (closed_ || tore_down_ || replica_fallback_) return;
  replica_fallback_ = true;
  replica_fallback_note_ = note;
  start_mysql(cmd_.sql);
}

void ClientSession::emit_race_record(const PendingRaceRecord& rec) {
  emit_sql_record(rec.sql, rec.status, rec.mysql_ms, rec.replica_ms,
                  rec.affected_rows, rec.error, rec.db, true, rec.served_by,
                  rec.replica_attempts, rec.replica_success_attempt,
                  rec.replica_first_error, rec.read_mode);
}

PendingRaceRecord* ClientSession::find_pending_race_by_replica(uint64_t token) {
  if (token == 0) return nullptr;
  for (auto& rec : pending_race_records_) {
    if (rec.replica_token == token) return &rec;
  }
  return nullptr;
}

PendingRaceRecord* ClientSession::find_pending_race_by_primary(uint64_t token) {
  if (token == 0) return nullptr;
  for (auto& rec : pending_race_records_) {
    if (rec.primary_token == token) return &rec;
  }
  return nullptr;
}

void ClientSession::finalize_pending_race_records(uint64_t now) {
  if (pending_race_records_.empty()) return;
  std::vector<PendingRaceRecord> records;
  records.swap(pending_race_records_);
  for (PendingRaceRecord& rec : records) {
    const uint64_t elapsed = now > rec.started_ms ? now - rec.started_ms : 0;
    if (!rec.has_primary_ms) {
      rec.mysql_ms = elapsed;
      rec.has_primary_ms = true;
    }
    if (!rec.has_replica_ms) {
      rec.replica_ms = elapsed;
      rec.has_replica_ms = true;
    }
    emit_race_record(rec);
  }
}

void ClientSession::finish_race_answer(const QueryResult& result,
                                       const std::string& served_by,
                                       uint64_t mysql_ms, uint64_t replica_ms,
                                       const std::string& note) {
  (void)mysql_ms;
  (void)replica_ms;
  if (race_answered_) return;
  race_answered_ = true;
  const bool ok = result.ok;
  const std::string error =
      ok ? note : (note.empty() ? query_error_text(result, "mysql error") : note);
  PendingRaceRecord rec;
  rec.sql = cmd_.sql;
  rec.db = current_db_;
  rec.primary_token = race_primary_token_;
  rec.replica_token = race_replica_token_;
  rec.started_ms = cmd_start_ms_;
  rec.has_primary_ms = race_primary_done_;
  rec.has_replica_ms = race_replica_done_;
  rec.mysql_ms = race_primary_done_ ? race_primary_ms_ : 0;
  rec.replica_ms = race_replica_done_ ? race_replica_ms_ : 0;
  rec.status = ok ? "success" : "error";
  rec.affected_rows = result.affected_rows;
  rec.error = error;
  rec.served_by = served_by;
  rec.replica_attempts = race_replica_attempts_;
  rec.replica_success_attempt = race_replica_success_attempt_;
  rec.replica_first_error = race_replica_first_error_;
  rec.read_mode = cmd_read_mode_;
  if (rec.has_primary_ms && rec.has_replica_ms) {
    emit_race_record(rec);
  } else {
    pending_race_records_.push_back(std::move(rec));
  }
  if (ok) {
    send_result(cmd_.seq, result);
  } else {
    write_err(cmd_.seq, static_cast<uint16_t>(result.error_code),
              result.sqlstate, result.error_message);
  }
  finish_command();
}

void ClientSession::on_race_primary_done(const QueryResult& result,
                                         uint64_t elapsed_ms,
                                         bool connect_failed) {
  race_primary_inflight_ = false;
  race_primary_done_ = true;
  race_primary_ok_ = result.ok;
  race_primary_result_ = result;
  race_primary_ms_ = elapsed_ms;
  if (race_answered_) return;
  if (result.ok) {
    // Primary succeeded: answer now. Keep race_read_job_ alive so a still
    // running replica branch can fill replica_ms on the pending SQL record.
    finish_race_answer(result, "primary", elapsed_ms,
                       race_replica_done_ ? race_replica_ms_ : 0, "主库先返回");
    return;
  }
  if (race_replica_done_) {
    // Replica already failed too: return the primary error (authority).
    const std::string err =
        query_error_text(result, connect_failed ? "connect_failed"
                                                : "mysql error");
    finish_race_answer(result, "primary", elapsed_ms, race_replica_ms_, err);
    return;
  }
  // Primary failed while the replica is still running: wait for the replica
  // thread; it will either succeed or produce the primary-authority error.
}

void ClientSession::on_race_replica_done(const std::shared_ptr<MirrorJob>& job,
                                         const QueryResult& result,
                                         const std::string& note,
                                         bool connect_failed,
                                         uint64_t worker_ms) {
  if (!job) return;
  // A primary winner may have already answered this race; its SQL record is
  // waiting in pending_race_records_ for this replica job's real duration.
  if (PendingRaceRecord* pending =
          find_pending_race_by_replica(job->token)) {
    pending->has_replica_ms = true;
    pending->replica_ms = worker_ms;
    pending->replica_attempts = job->replica_attempts;
    pending->replica_success_attempt = job->replica_success_attempt;
    pending->replica_first_error = job->replica_first_error;
    if (pending->has_primary_ms) {
      const PendingRaceRecord rec = *pending;
      for (auto it = pending_race_records_.begin();
           it != pending_race_records_.end(); ++it) {
        if (it->replica_token == job->token) {
          pending_race_records_.erase(it);
          break;
        }
      }
      emit_race_record(rec);
    }
  }
  const bool is_current = (job == race_read_job_);
  if (is_current) {
    race_replica_attempts_ = job->replica_attempts;
    race_replica_success_attempt_ = job->replica_success_attempt;
    race_replica_first_error_ = job->replica_first_error;
    race_read_job_.reset();
  }
  if (!is_current) return;
  if (closed_ || tore_down_ || race_answered_) return;
  if (!in_command_ || read_route_ != ReadRoute::kRace) return;
  bool ok = result.ok;
  std::string detail;
  if (ctx_->wodenbase_failed()) {
    ok = false;
    detail = "从库已锁定";
  } else if (connect_failed || note == "connect_failed" ||
             (!result.ok && is_connection_failure_code(result.error_code))) {
    ok = false;
    detail = result.error_message.empty()
                 ? (note.empty() ? "从库连接失败" : note)
                 : std::to_string(result.error_code) + ": " + result.error_message;
  } else if (note == "cancelled") {
    ok = false;
    detail = "从库读取已取消";
  } else if (!result.ok) {
    ok = false;
    detail = query_error_text(result, "replica error");
  }
  race_replica_done_ = true;
  race_replica_ok_ = ok;
  race_replica_ms_ = worker_ms;
  race_replica_result_ = result;
  race_replica_error_ = detail;
  if (ok) {
    finish_race_answer(result, "replica", 0, worker_ms, "从库返回");
    return;
  }
  if (race_primary_done_) {
    if (race_primary_ok_) {
      finish_race_answer(race_primary_result_, "primary", race_primary_ms_,
                         worker_ms, "主库返回");
    } else {
      finish_race_answer(
          race_primary_result_, "primary", race_primary_ms_, worker_ms,
          query_error_text(race_primary_result_, "mysql error"));
    }
  }
  // Otherwise primary is still running; its completion answers success/error.
}

void ClientSession::on_replica_read_done(
    const std::shared_ptr<MirrorJob>& job, const QueryResult& result,
    const std::string& note, bool connect_failed, uint64_t worker_ms) {
  if (!job || job != replica_read_job_) return;
  replica_read_job_.reset();
  if (closed_ || tore_down_ || !in_command_ ||
      read_route_ != ReadRoute::kReplica || replica_fallback_) {
    return;
  }
  replica_fallback_attempts_ = job->replica_attempts;
  replica_fallback_success_attempt_ = job->replica_success_attempt;
  replica_fallback_first_error_ = job->replica_first_error;
  replica_fallback_ms_ = worker_ms;
  if (ctx_->wodenbase_failed()) {
    start_primary_fallback("从库已锁定，已改为主库返回");
    return;
  }
  if (note == "cancelled") {
    start_primary_fallback("从库读取已取消，已回退主库");
    return;
  }
  if (connect_failed || note == "connect_failed" ||
      (!result.ok && is_connection_failure_code(result.error_code))) {
    std::string detail;
    if (!result.error_message.empty()) {
      detail = std::to_string(result.error_code) + ": " + result.error_message;
    } else {
      detail = note.empty() ? "connection failed" : note;
    }
    start_primary_fallback("从库连接失败，已回退主库：" + detail);
    return;
  }
  if (!result.ok) {
    emit_sql_record(cmd_.sql, "error", 0, worker_ms, result.affected_rows,
                    query_error_text(result, "replica error"), std::string(),
                    false, "replica", job->replica_attempts,
                    job->replica_success_attempt, job->replica_first_error);
    write_err(cmd_.seq, static_cast<uint16_t>(result.error_code),
              result.sqlstate, result.error_message);
    finish_command();
    return;
  }
  emit_sql_record(cmd_.sql, "success", 0, worker_ms, result.affected_rows,
                  "从库返回", std::string(), false, "replica",
                  job->replica_attempts, job->replica_success_attempt,
                  job->replica_first_error);
  send_result(cmd_.seq, result);
  finish_command();
}

void ClientSession::finish_command() {
  if (!in_command_) return;  // already finished; do not run the next command twice
  if (cmd_backlog_track_ && cmd_primary_success_ && !cmd_backlog_emitted_) {
    cmd_backlog_emitted_ = true;
    emit_sql_record(cmd_backlog_sql_.empty() ? cmd_.sql : cmd_backlog_sql_,
                    "skipped", cmd_backlog_elapsed_, 0, cmd_backlog_affected_,
                    "从库未执行：已进入待执行队列，等待恢复重试",
                    std::string(), true);
  }
  in_command_ = false;
  pump();
}

// --- MySQL completion -----------------------------------------------------

void ClientSession::on_work_done(WorkItem* item) {
  if (item->op == WorkItem::Op::kQuery && item->mirror) {
    on_mirror_done(item);
    return;
  }
  on_mysql_done(item);
}

void ClientSession::on_mysql_done(WorkItem* item) {
  std::unique_ptr<UpstreamConnection> conn = std::move(item->conn);
  QueryResult result = std::move(item->result);
  const bool connect_failed = item->connect_failed;
  const uint64_t token = item->token;
  const bool was_init_db = cmd_.kind == QueuedCommand::Kind::kInitDb;
  const bool was_prepare = item->prepare_only;
  pending_mirror_sql_ = item->mirror_sql;
  completed_outbox_tx_id_ = item->outbox_tx_id;
  delete item;

  if (conn && conn->connected()) {
    primary_.conn = std::move(conn);
  } else {
    primary_.conn.reset(new UpstreamConnection());
  }
  if (token != mysql_token_ || !waiting_mysql_) {
    // A completion for a command that was already answered (failure latch).
    return;
  }
  waiting_mysql_ = false;
  const uint64_t elapsed = now_ms() - cmd_start_ms_;

  // Race answered by the replica while this primary branch was still running:
  // reclaim the connection above, emit nothing and unblock the next command.
  if (cmd_is_read_ && read_route_ == ReadRoute::kRace && race_answered_ &&
      race_primary_inflight_ && token == race_primary_token_) {
    race_primary_inflight_ = false;
    race_primary_done_ = true;
    race_primary_ok_ = result.ok;
    race_primary_result_ = result;
    race_primary_ms_ = elapsed;
    if (PendingRaceRecord* pending = find_pending_race_by_primary(token)) {
      pending->has_primary_ms = true;
      pending->mysql_ms = elapsed;
      if (pending->has_replica_ms) {
        const PendingRaceRecord rec = *pending;
        for (auto it = pending_race_records_.begin();
             it != pending_race_records_.end(); ++it) {
          if (it->primary_token == token) {
            pending_race_records_.erase(it);
            break;
          }
        }
        emit_race_record(rec);
      }
    }
    pump();
    return;
  }

  if (connect_failed && result.ok) {
    result.set_error(2003, "HY000", "MySQL is not connected");
  }
  cmd_primary_success_ = result.ok;
  cmd_backlog_elapsed_ = elapsed;
  cmd_backlog_affected_ = result.affected_rows;
  if (!pending_mirror_sql_.empty()) cmd_backlog_sql_ = pending_mirror_sql_;

  if (was_prepare) {
    if (!result.ok) {
      prepared_.erase(cmd_.stmt_id);
      emit_sql_record(cmd_.sql, "error", elapsed, 0, 0,
                      query_error_text(result, "error"));
      write_err(cmd_.seq, static_cast<uint16_t>(result.error_code),
                result.sqlstate, result.error_message);
    } else {
      if (ctx_->binlog_mode()) {
        emit_sql_record(cmd_.sql, "success", elapsed, 0, 0,
                        "binlog_test 模式不写从库（仅主库执行）", std::string(),
                        false, "primary", 0, 0, std::string(), "primary");
      }
      send_prepare_ok(cmd_.seq, cmd_.stmt_id, cmd_.num_params, result.columns);
    }
    finish_command();
    return;
  }

  if (was_init_db) {
    const std::string use_sql = "USE `" + cmd_.sql + "`";
    const bool binlog_test = ctx_->binlog_mode();
    const std::string write_note =
        binlog_test ? "binlog_test 模式不写从库（仅主库执行）" : std::string();
    if (!result.ok) {
      emit_sql_record(use_sql, "error", elapsed, 0, result.affected_rows,
                      query_error_text(result, "error"));
      write_err(cmd_.seq, static_cast<uint16_t>(result.error_code),
                result.sqlstate, result.error_message);
      finish_command();
      return;
    }
    emit_sql_record(use_sql, "success", elapsed, 0, result.affected_rows,
                    write_note, std::string(), false, "primary", 0, 0,
                    std::string(), binlog_test ? "primary" : cmd_read_mode_);
    current_db_ = cmd_.sql;
    write_ok(cmd_.seq, result);
    finish_command();
    return;
  }

  if (cmd_class_.first_keyword == "USE" && result.ok) {
    std::string use_db;
    if (sql_use_database(cmd_.sql, &use_db)) current_db_ = use_db;
  }
  // Track explicit transaction boundaries after the primary has answered.
  // A failed BEGIN/START does not open a transaction; COMMIT/ROLLBACK always
  // end it (even if primary returns an error such as "no transaction").
  const std::string& done_kw = cmd_class_.first_keyword;
  std::string done_lower = cmd_.sql;
  for (char& c : done_lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  const bool done_rollback_to = done_lower.find("rollback to") != std::string::npos;
  const bool done_tx_start = done_kw == "BEGIN" ||
                             (done_kw == "START" &&
                              done_lower.find("transaction") != std::string::npos);
  const bool done_tx_end = (done_kw == "COMMIT" && !done_rollback_to) ||
                           (done_kw == "ROLLBACK" && !done_rollback_to);
  if (done_tx_start) {
    if (result.ok) in_transaction_ = true;
  } else if (done_tx_end) {
    in_transaction_ = false;
  }

  if (cmd_is_read_) {
    primary_result_ = result;
    primary_read_ms_ = elapsed;
    if (read_route_ == ReadRoute::kRace) {
      on_race_primary_done(result, elapsed, connect_failed);
      return;
    }
    on_read_mysql_done();
    return;
  }
  write_primary_ = result;
  write_primary_ms_ = elapsed;
  on_write_mysql_done();
}

void ClientSession::on_read_mysql_done() {
  if (replica_fallback_) {
    const std::string note = replica_fallback_note_;
    replica_fallback_ = false;
    replica_fallback_note_.clear();
    const bool ok = primary_result_.ok;
    std::string error = note;
    if (!ok) {
      if (!error.empty()) error += "；";
      error += "主库执行失败：" + query_error_text(primary_result_, "mysql error");
    }
    emit_sql_record(cmd_.sql, ok ? "success" : "error", primary_read_ms_,
                    replica_fallback_ms_, primary_result_.affected_rows, error,
                    std::string(), false, "primary",
                    replica_fallback_attempts_,
                    replica_fallback_success_attempt_,
                    replica_fallback_first_error_, cmd_read_mode_);
    if (ok) {
      send_result(cmd_.seq, primary_result_);
    } else {
      write_err(cmd_.seq, static_cast<uint16_t>(primary_result_.error_code),
                primary_result_.sqlstate, primary_result_.error_message);
    }
    finish_command();
    return;
  }
  if (!primary_result_.ok) {
    // MySQL is the authority; its error is the answer and 从库 is not
    // compared. Stop the mirror job that was started in parallel.
    const std::string err = query_error_text(primary_result_, "mysql error");
    if (read_job_) {
      read_job_->primary = primary_result_;
      read_job_->primary_ms = primary_read_ms_;
      emit_job_record(read_job_, "error",
                      read_job_->have_result ? read_job_->elapsed_ms : 0,
                      err);
      read_job_->abandoned = true;
      read_job_->aborted = true;
      if (read_job_->cancel) read_job_->cancel->request();
      read_job_.reset();
    } else {
      emit_sql_record(cmd_.sql, "error", primary_read_ms_, 0,
                      primary_result_.affected_rows, err);
    }
    write_err(cmd_.seq, static_cast<uint16_t>(primary_result_.error_code),
              primary_result_.sqlstate, primary_result_.error_message);
    finish_command();
    return;
  }
  if (cmd_is_tx_read_ && !ctx_->wodenbase_failed() && !ctx_->binlog_mode()) {
    start_tx_read_mirror();
    return;
  }
  if (!read_job_) {
    if (ctx_->binlog_mode()) {
      // binlog_test ignores persisted latch state; mirror_enabled=false is an
      // explicit proxy-off mode and skips replica timing.
      std::string note;
      if (!ctx_->mirror_enabled()) {
        note = "代理已关闭（仅主库直连）";
      } else if (!cmd_route_.dual) {
        note = "binlog_test 模式仅主库计时" +
               (cmd_route_.reason.empty() ? std::string()
                                          : "（" + cmd_route_.reason + "）");
      }
      emit_sql_record(cmd_.sql, "success", primary_read_ms_, 0,
                      primary_result_.affected_rows, note, std::string(), false,
                      "primary", 0, 0, std::string(), "primary");
      send_result(cmd_.seq, primary_result_);
      finish_command();
      return;
    }
    // Failed mode (or mirror disabled): MySQL is the only backend.
    const bool locked = ctx_->replica_locked();
    const bool skipped = locked && cmd_route_.dual;
    std::string note;
    if (skipped) {
      note = "从库未执行：读取不进入积压重试（非并发执行，无比对意义）";
    } else if (!ctx_->mirror_enabled()) {
      note = "代理已关闭（仅主库直连），未同步从库";
    } else if (!cmd_route_.dual) {
      note = "未镜像：仅主库执行" +
             (cmd_route_.reason.empty() ? std::string() : "（" + cmd_route_.reason + "）");
    }
    emit_sql_record(
        cmd_.sql, skipped ? "skipped" : "success", primary_read_ms_, 0,
        primary_result_.affected_rows, note);
    send_result(cmd_.seq, primary_result_);
    finish_command();
    return;
  }

  // The authority result is captured into the job *before* any comparison, so
  // compare_results() can never see a default-constructed empty primary.
  read_job_->primary = primary_result_;
  read_job_->primary_ms = primary_read_ms_;
  read_job_->background_deadline_ms =
      read_job_->started_ms +
      static_cast<uint64_t>(ctx_->cfg().read_background_ms);

  if (read_job_->have_result) {
    // 从库 finished while MySQL was still running.
    evaluate_read(read_job_);
    // evaluate_read() may have latched; only this path answers here because
    // answer_pending is still false, but keep the single-send invariant.
    if (!read_job_->answered) {
      read_job_->answered = true;
      send_result(cmd_.seq, primary_result_);
    }
    read_job_.reset();
    finish_command();
    return;
  }
  if (read_job_->aborted) {
    if (read_job_->route == MirrorJob::Route::kTimingOnly) {
      emit_job_record(
          read_job_, "success",
          read_job_->have_result ? read_job_->elapsed_ms : 0,
          "从库计时失败：" +
              (read_job_->note.empty() ? std::string("cancelled")
                                       : read_job_->note),
          "primary");
    } else {
      emit_job_record(read_job_, "error", 0, "aborted");
    }
    send_result(cmd_.seq, primary_result_);
    read_job_.reset();
    finish_command();
    return;
  }
  // Give 从库 up to PROXY_READ_JOIN_MS to finish; then answer from MySQL
  // and keep waiting in the background.
  read_job_->answer_pending = true;
  arm_timer(0, static_cast<uint64_t>(ctx_->cfg().read_join_ms));
}

void ClientSession::on_write_mysql_done() {
  if (ctx_->binlog_mode()) {
    // binlog_test: every non-read statement was sent to primary only. The
    // MySQL replica is synchronized externally by binlog; the proxy must never
    // write to it, never mirror transactions, never use the outbox/backlog and
    // never latch. Keep lightweight session transaction state for read routing.
    const std::string& kw = cmd_class_.first_keyword;
    std::string lower = lower_sql_copy(cmd_.sql);
    const bool rollback_to = lower.find("rollback to") != std::string::npos;
    const bool tx_start = kw == "BEGIN" ||
                          (kw == "START" &&
                           lower.find("transaction") != std::string::npos);
    const bool tx_end = (kw == "COMMIT" && !rollback_to) ||
                        (kw == "ROLLBACK" && !rollback_to);
    const bool chain_tx =
        tx_end && lower.find("and chain") != std::string::npos &&
        lower.find("and no chain") == std::string::npos;
    mirror_tx_open_ = false;
    tx_buffer_.clear();
    tx_buffer_bytes_ = 0;
    tx_savepoints_.clear();
    if (!write_primary_.ok) {
      const uint16_t ec = write_primary_.error_code;
      const bool fatal_conn =
          ec == 2003 || ec == 2006 || ec == 2013 || ec == 2055;
      const bool deadlock = ec == 1213;
      const bool failed_implicit_commit =
          ec != 1064 &&
          is_primary_only_implicit_commit(kw, lower) &&
          (in_transaction_ || tx_buffer_mode_ || autocommit_off_);
      if (failed_implicit_commit) {
        in_transaction_ = false;
        if (!autocommit_off_) tx_buffer_mode_ = false;
      } else if (deadlock || fatal_conn || tx_end) {
        in_transaction_ = false;
        if (fatal_conn) {
          autocommit_off_ = false;
          tx_buffer_mode_ = false;
        } else if (!autocommit_off_) {
          tx_buffer_mode_ = false;
        }
      }
    } else {
      if (cmd_sets_session_sql_mode_) {
        has_session_sql_mode_ = true;
        session_sql_mode_sql_ = cmd_.sql;
        if (read_link_busy_) {
          mirror_read_reset_pending_ = true;
        } else {
          mirror_read_.conn.reset();
        }
      }
      const int ac = parse_autocommit_setting(lower);
      if (tx_start) {
        in_transaction_ = true;
        tx_buffer_mode_ = true;
      } else if (tx_end) {
        if (chain_tx) {
          in_transaction_ = true;
          tx_buffer_mode_ = true;
        } else {
          in_transaction_ = false;
          if (!autocommit_off_) tx_buffer_mode_ = false;
        }
      } else if (ac == 0) {
        autocommit_off_ = true;
        tx_buffer_mode_ = true;
      } else if (ac == 1) {
        if (autocommit_off_) {
          autocommit_off_ = false;
          tx_buffer_mode_ = false;
          in_transaction_ = false;
        }
      } else if (is_primary_only_implicit_commit(kw, lower)) {
        in_transaction_ = false;
        if (!autocommit_off_) tx_buffer_mode_ = false;
      }
    }
    const std::string note =
        ctx_->mirror_enabled()
            ? std::string("binlog_test 模式不写从库（仅主库执行）")
            : std::string("代理已关闭（仅主库直连），未同步从库");
    if (!write_primary_.ok) {
      emit_sql_record(cmd_.sql, "error", write_primary_ms_, 0,
                      write_primary_.affected_rows,
                      query_error_text(write_primary_, "mysql error") + "；" +
                          note,
                      std::string(), true, "primary", 0, 0, std::string(),
                      "primary");
      write_err(cmd_.seq, static_cast<uint16_t>(write_primary_.error_code),
                write_primary_.sqlstate, write_primary_.error_message);
    } else {
      ctx_->stats().primary_only++;
      emit_sql_record(cmd_.sql, "success", write_primary_ms_, 0,
                      write_primary_.affected_rows, note, std::string(), true,
                      "primary", 0, 0, std::string(), "primary");
      send_result(cmd_.seq, write_primary_);
    }
    finish_command();
    return;
  }
  if (!write_primary_.ok) {
    // MySQL failed: 从库 must not see the statement. If the error itself ended
    // the primary transaction (deadlock 1213 / lost connection) or this was a
    // failed COMMIT/ROLLBACK, drop the replica transaction connection so an
    // uncommitted mirror transaction can never outlive the primary's.
    const uint16_t ec = write_primary_.error_code;
    const bool fatal_conn =
        ec == 2003 || ec == 2006 || ec == 2013 || ec == 2055;
    const bool deadlock = ec == 1213;
    const std::string failed_lower = lower_sql_copy(cmd_.sql);
    const bool failed_rollback_to =
        failed_lower.find("rollback to") != std::string::npos;
    const bool tx_end_failed =
        cmd_class_.first_keyword == "COMMIT" ||
        (cmd_class_.first_keyword == "ROLLBACK" && !failed_rollback_to);
    // MySQL implicitly commits an open transaction before executing a valid
    // non-TEMPORARY DDL / admin statement (LOCK TABLES, FLUSH, ...), even if
    // it later fails (table already exists / doesn't exist, etc.). Syntax
    // errors (1064) fail in the parser before that implicit commit and leave
    // the transaction open.
    const bool failed_implicit_commit =
        ec != 1064 &&
        is_primary_only_implicit_commit(cmd_class_.first_keyword,
                                        failed_lower) &&
        (mirror_tx_open_ || !tx_buffer_.empty() || in_transaction_ ||
         tx_buffer_mode_);
    if (failed_implicit_commit) {
      const bool need_commit_mirror =
          mirror_tx_open_ && !ctx_->wodenbase_failed();
      const bool drop_failed_mirror =
          mirror_tx_open_ && ctx_->wodenbase_failed();
      std::vector<std::string> buffered_tx;
      if (ctx_->wodenbase_failed() && !tx_buffer_.empty()) {
        buffered_tx.swap(tx_buffer_);
      } else {
        tx_buffer_.clear();
      }
      tx_buffer_bytes_ = 0;
      tx_savepoints_.clear();
      mirror_tx_open_ = false;
      in_transaction_ = false;
      if (!autocommit_off_) tx_buffer_mode_ = false;
      if (drop_failed_mirror) mirror_.conn.reset(new UpstreamConnection());
      if (!buffered_tx.empty()) emit_skipped_batch(buffered_tx);
      if (need_commit_mirror) {
        if (start_tx_error_commit_mirror()) return;
      }
    } else if (mirror_tx_open_ || !tx_buffer_.empty() || in_transaction_ ||
               tx_buffer_mode_) {
      if (deadlock || fatal_conn || tx_end_failed) {
        mirror_.conn.reset(new UpstreamConnection());
        mirror_tx_open_ = false;
        tx_buffer_.clear();
        tx_buffer_bytes_ = 0;
        tx_savepoints_.clear();
        if (fatal_conn) {
          autocommit_off_ = false;
          tx_buffer_mode_ = false;
          in_transaction_ = false;
        } else if (deadlock) {
          in_transaction_ = false;
          if (!autocommit_off_) tx_buffer_mode_ = false;
        } else {  // failed COMMIT/ROLLBACK ended or invalidated the transaction
          in_transaction_ = false;
          if (!autocommit_off_) tx_buffer_mode_ = false;
        }
      }
    }
    if (is_traced_dml_keyword(cmd_class_.first_keyword)) {
      log_json(build_write_trace_record(
          "primary_done", connection_id_, cmd_class_.first_keyword, current_db_,
          cmd_.sql, std::string(), write_primary_, write_primary_ms_, {},
          nullptr, 0, std::string(), "primary_error"));
    }
    emit_sql_record(cmd_.sql, "error", write_primary_ms_, 0,
                    write_primary_.affected_rows,
                    query_error_text(write_primary_, "mysql error"));
    write_err(cmd_.seq, static_cast<uint16_t>(write_primary_.error_code),
              write_primary_.sqlstate, write_primary_.error_message);
    finish_command();
    return;
  }
  if (cmd_sets_session_sql_mode_) {
    has_session_sql_mode_ = true;
    session_sql_mode_sql_ = cmd_.sql;
    // The separate mirror read connection must pick up the new mode.
    if (read_link_busy_) {
      mirror_read_reset_pending_ = true;
    } else {
      mirror_read_.conn.reset();
    }
  }
  const std::string& out_kw = cmd_class_.first_keyword;
  std::string out_lower = lower_sql_copy(cmd_.sql);
  const bool out_rollback_to =
      out_lower.find("rollback to") != std::string::npos;
  const bool out_tx_start =
      out_kw == "BEGIN" ||
      (out_kw == "START" && out_lower.find("transaction") != std::string::npos);
  const bool out_commit = out_kw == "COMMIT" && !out_rollback_to;
  const bool out_rollback = out_kw == "ROLLBACK" && !out_rollback_to;
  const bool out_chain_tx =
      (out_commit || out_rollback) &&
      out_lower.find("and chain") != std::string::npos &&
      out_lower.find("and no chain") == std::string::npos;
  const bool out_savepoint = out_kw == "SAVEPOINT";
  const bool out_release = out_kw == "RELEASE";
  const int ac = parse_autocommit_setting(out_lower);
  bool tx_ddl_ends = false;

  // SET autocommit=0/1: primary-only. Transaction statements are mirrored
  // live on the replica write connection; the replica BEGIN is opened lazily
  // before the first transactional statement.
  if (ac == 0) {
    if (!autocommit_off_) {
      const bool tx_active = in_transaction_ || tx_buffer_mode_ ||
                             mirror_tx_open_ || !tx_buffer_.empty();
      autocommit_off_ = true;
      if (!tx_active) {
        tx_buffer_mode_ = true;
        tx_buffer_.clear();
        tx_buffer_bytes_ = 0;
        tx_savepoints_.clear();
        mirror_tx_open_ = false;
        in_transaction_ = false;
      } else {
        // MySQL SET autocommit=0 does not commit an already-open transaction;
        // keep the live mirror transaction and buffered writes intact.
        tx_buffer_mode_ = true;
      }
    }
    emit_sql_record(cmd_.sql, "success", write_primary_ms_, 0,
                    write_primary_.affected_rows,
                    "未镜像：会话事务设置（从库事务随首条事务内语句同步开启）");
    send_result(cmd_.seq, write_primary_);
    finish_command();
    return;
  }
  if (ac == 1 && !autocommit_off_ &&
      (in_transaction_ || tx_buffer_mode_)) {
    // autocommit is already 1: SET autocommit=1 is a no-op in MySQL and does
    // NOT end an explicit BEGIN/START TRANSACTION transaction. Keep mirror tx.
    emit_sql_record(cmd_.sql, "success", write_primary_ms_, 0,
                    write_primary_.affected_rows,
                    "未镜像：会话事务设置（autocommit 已为 1，当前事务保持开启）");
    send_result(cmd_.seq, write_primary_);
    finish_command();
    return;
  }
  if (ac == 1 && (autocommit_off_ || in_transaction_ || tx_buffer_mode_)) {
    // Changing autocommit 0 -> 1 implicitly commits any open transaction.
    const bool had_mirror_tx = mirror_tx_open_;
    const bool was_failed = ctx_->wodenbase_failed();
    std::vector<std::string> buffered_tx;
    const bool had_buffer = !tx_buffer_.empty();
    autocommit_off_ = false;
    tx_buffer_mode_ = false;
    in_transaction_ = false;
    tx_savepoints_.clear();
    if (was_failed && had_buffer) buffered_tx.swap(tx_buffer_);
    else tx_buffer_.clear();
    tx_buffer_bytes_ = 0;
    if (had_mirror_tx && !was_failed) {
      mirror_tx_open_ = false;
      if (start_tx_control_mirror("COMMIT", false, true)) return;
    }
    if (!buffered_tx.empty()) emit_skipped_batch(buffered_tx);
    if (was_failed && had_mirror_tx) {
      mirror_.conn.reset(new UpstreamConnection());
      mirror_tx_open_ = false;
    }
    std::string note;
    if (was_failed && had_buffer)
      note = "事务在从库已锁定，提交未同步到从库";
    else if (!had_mirror_tx)
      note = "未镜像：会话事务设置（无需要提交的从库事务）";
    emit_sql_record(cmd_.sql, "success", write_primary_ms_, 0,
                    write_primary_.affected_rows, note);
    send_result(cmd_.seq, write_primary_);
    finish_command();
    return;
  }
  if (out_tx_start) {
    // A new explicit transaction. MySQL implicitly commits any previous one.
    const bool was_failed = ctx_->wodenbase_failed();
    const bool need_commit_mirror = mirror_tx_open_ && !was_failed;
    std::vector<std::string> buffered_tx;
    if (was_failed && !tx_buffer_.empty()) buffered_tx.swap(tx_buffer_);
    else tx_buffer_.clear();
    tx_buffer_bytes_ = 0;
    tx_savepoints_.clear();
    in_transaction_ = true;
    tx_buffer_mode_ = true;
    if (need_commit_mirror) {
      mirror_tx_open_ = false;
      if (start_tx_control_mirror("COMMIT", false, true)) return;
    }
    if (mirror_tx_open_ && was_failed) {
      mirror_.conn.reset(new UpstreamConnection());
    }
    mirror_tx_open_ = false;
    if (!buffered_tx.empty()) emit_skipped_batch(buffered_tx);
    emit_sql_record(cmd_.sql, "success", write_primary_ms_, 0,
                    write_primary_.affected_rows,
                    "未镜像：事务控制（从库事务随首条事务内语句同步开启）");
    send_result(cmd_.seq, write_primary_);
    finish_command();
    return;
  }
  if ((out_savepoint || out_rollback_to || out_release) &&
      (in_transaction_ || tx_buffer_mode_ || autocommit_off_)) {
    if (!ctx_->wodenbase_failed()) {
      // Savepoints/rollback-to are executed on the replica transaction so
      // its state follows MySQL exactly. A failure locks the replica branch.
      if (start_tx_control_mirror(cmd_.sql, true, false)) return;
    }
    emit_sql_record(cmd_.sql, "success", write_primary_ms_, 0,
                    write_primary_.affected_rows,
                    "未镜像：从库事务已锁定，保存点/回滚操作未执行");
    send_result(cmd_.seq, write_primary_);
    finish_command();
    return;
  }
  if (out_commit) {
    const bool had_mirror_tx = mirror_tx_open_;
    const bool was_failed = ctx_->wodenbase_failed();
    std::vector<std::string> buffered_tx;
    const bool had_buffer = !tx_buffer_.empty();
    if (out_chain_tx) {
      // COMMIT AND CHAIN starts a new transaction immediately on MySQL; the
      // replica's new BEGIN stays lazy until the next transactional statement.
      tx_buffer_mode_ = true;
      in_transaction_ = true;
    } else if (!autocommit_off_) {
      tx_buffer_mode_ = false;
      in_transaction_ = false;
    }
    tx_savepoints_.clear();
    if (was_failed && had_buffer) buffered_tx.swap(tx_buffer_);
    else tx_buffer_.clear();
    tx_buffer_bytes_ = 0;
    if (had_mirror_tx && !was_failed) {
      mirror_tx_open_ = false;
      if (start_tx_control_mirror("COMMIT", false, true)) return;
    }
    if (!buffered_tx.empty()) emit_skipped_batch(buffered_tx);
    if (was_failed && had_mirror_tx) {
      mirror_.conn.reset(new UpstreamConnection());
      mirror_tx_open_ = false;
    }
    std::string note;
    if (was_failed && had_buffer)
      note = "事务在从库已锁定，提交未同步到从库";
    else if (!had_mirror_tx)
      note = "未镜像：无进行中的从库事务";
    emit_sql_record(cmd_.sql, "success", write_primary_ms_, 0,
                    write_primary_.affected_rows, note);
    send_result(cmd_.seq, write_primary_);
    finish_command();
    return;
  }
  if (out_rollback) {
    const bool had_mirror_tx = mirror_tx_open_;
    const bool was_failed = ctx_->wodenbase_failed();
    tx_buffer_.clear();
    tx_buffer_bytes_ = 0;
    tx_savepoints_.clear();
    if (out_chain_tx) {
      tx_buffer_mode_ = true;
      in_transaction_ = true;
    } else if (!autocommit_off_) {
      tx_buffer_mode_ = false;
      in_transaction_ = false;
    }
    if (had_mirror_tx && !was_failed) {
      mirror_tx_open_ = false;
      if (start_tx_control_mirror("ROLLBACK", false, true)) return;
    }
    if (was_failed && had_mirror_tx) {
      mirror_.conn.reset(new UpstreamConnection());
      mirror_tx_open_ = false;
    }
    emit_sql_record(cmd_.sql, "success", write_primary_ms_, 0,
                    write_primary_.affected_rows,
                    had_mirror_tx && was_failed
                        ? "从库事务已锁定，回滚未同步到从库"
                        : "");
    send_result(cmd_.seq, write_primary_);
    finish_command();
    return;
  }
  if (!cmd_route_.dual &&
      is_primary_only_implicit_commit(out_kw, out_lower) &&
      (in_transaction_ || tx_buffer_mode_ || mirror_tx_open_ ||
       autocommit_off_)) {
    const bool had_mirror_tx = mirror_tx_open_;
    const bool was_failed = ctx_->wodenbase_failed();
    std::vector<std::string> buffered_tx;
    if (!tx_buffer_.empty()) buffered_tx.swap(tx_buffer_);
    tx_buffer_bytes_ = 0;
    tx_savepoints_.clear();
    in_transaction_ = false;
    if (!autocommit_off_) tx_buffer_mode_ = false;
    mirror_tx_open_ = false;
    if (had_mirror_tx && !was_failed) {
      const std::string note =
          "未镜像：仅主库执行" +
          (cmd_route_.reason.empty() ? std::string()
                                     : "（" + cmd_route_.reason + "）") +
          "；主库事务已隐式提交，从库事务已同步提交";
      if (start_primary_only_commit_mirror(std::move(buffered_tx), note)) {
        return;
      }
    }
    if (was_failed && had_mirror_tx) {
      mirror_.conn.reset(new UpstreamConnection());
    }
    if (was_failed && !buffered_tx.empty()) emit_skipped_batch(buffered_tx);
    emit_sql_record(cmd_.sql, "success", write_primary_ms_, 0,
                    write_primary_.affected_rows,
                    "未镜像：仅主库执行" +
                        (cmd_route_.reason.empty()
                             ? std::string()
                             : "（" + cmd_route_.reason + "）") +
                        "；主库事务已隐式提交");
    send_result(cmd_.seq, write_primary_);
    finish_command();
    return;
  }
  const bool is_tx_ddl =
      is_ddl_keyword(out_kw) &&
      out_lower.find("temporary") == std::string::npos &&
      (in_transaction_ || tx_buffer_mode_ || autocommit_off_);
  std::vector<std::string> tx_ddl_prior;
  if (is_tx_ddl) {
    // DDL implicitly commits the primary transaction. Mirror the DDL on the
    // same replica write connection; it autocommits/ends its transaction.
    if (!autocommit_off_) {
      tx_buffer_mode_ = false;
      in_transaction_ = false;
    }
    tx_savepoints_.clear();
    tx_ddl_prior.swap(tx_buffer_);
    tx_buffer_bytes_ = 0;
    if (ctx_->wodenbase_failed() && !tx_ddl_prior.empty()) {
      emit_skipped_batch(tx_ddl_prior);
      tx_ddl_prior.clear();
    }
    tx_ddl_ends = true;
  }
  if (!is_tx_ddl && is_dml_keyword(out_kw) && cmd_route_.dual &&
      !ctx_->wodenbase_failed() &&
      (in_transaction_ || tx_buffer_mode_ || autocommit_off_)) {
    // Live transaction mirroring: execute this DML immediately on the replica
    // write connection inside the mirrored transaction; keep a copy in
    // tx_buffer_ for durable outbox preparation at COMMIT/DDL.
    std::string effective =
        pending_mirror_sql_.empty() ? cmd_.sql : pending_mirror_sql_;
    tx_buffer_bytes_ += effective.size();
    tx_buffer_.push_back(effective);
    // fall through to the normal synchronous mirror-write path below
  }

  if (!cmd_route_.dual) {
    ctx_->stats().primary_only++;
    log_primary_only(cmd_.sql, cmd_route_.reason);
    if (is_traced_dml_keyword(out_kw)) {
      log_json(build_write_trace_record(
          "primary_done", connection_id_, out_kw, current_db_, cmd_.sql,
          std::string(), write_primary_, write_primary_ms_, {}, nullptr, 0,
          cmd_route_.reason, "primary_only"));
    }
    emit_sql_record(cmd_.sql, "success", write_primary_ms_, 0,
                    write_primary_.affected_rows,
                    "未镜像：仅主库执行" +
                        (cmd_route_.reason.empty() ? std::string()
                                                   : "（" + cmd_route_.reason + "）"));
    send_result(cmd_.seq, write_primary_);
    finish_command();
    return;
  }
  if (ctx_->wodenbase_failed()) {
    const std::string backlog_sql =
        pending_mirror_sql_.empty() ? cmd_.sql : pending_mirror_sql_;
    pending_mirror_sql_.clear();
    if (is_traced_dml_keyword(out_kw)) {
      log_json(build_write_trace_record(
          "primary_done", connection_id_, out_kw, current_db_, backlog_sql,
          std::string(), write_primary_, write_primary_ms_, {}, nullptr, 0,
          std::string(), ctx_->replica_locked() ? "skipped_locked"
                                                 : "mirror_disabled"));
    }
    if (ctx_->replica_locked()) {
      emit_sql_record(backlog_sql, "skipped", write_primary_ms_, 0,
                      write_primary_.affected_rows,
                      "从库未执行：已进入积压，可在数据比对页「重试积压并继续」补同步");
    } else {
      emit_sql_record(backlog_sql, "success", write_primary_ms_, 0,
                      write_primary_.affected_rows,
                      "代理已关闭（仅主库直连），未同步从库");
    }
    send_result(cmd_.seq, write_primary_);
    finish_command();
    return;
  }
  write_job_ = std::make_shared<MirrorJob>();
  write_job_->kind = MirrorJob::Kind::kWrite;
  write_job_->token = ++token_seq_;
  write_job_->sql =
      pending_mirror_sql_.empty() ? cmd_.sql : pending_mirror_sql_;
  pending_mirror_sql_.clear();
  write_job_->primary = write_primary_;
  write_job_->primary_ms = write_primary_ms_;
  write_job_->answer_seq = cmd_.seq;
  write_job_->cancel = std::make_shared<CancelToken>();
  write_job_->started_ms = now_ms();
  write_job_->sql_kind = SqlStore::classify_kind(cmd_.sql);
  write_job_->table_count = SqlStore::count_tables(cmd_.sql);
  write_job_->replica_engine = ctx_->cfg().mirror.engine;
  if (tx_ddl_ends) {
    write_job_->tx_close_after = true;
    write_job_->tx_buffer_prior = std::move(tx_ddl_prior);
  } else if (!mirror_tx_open_ &&
             (in_transaction_ || tx_buffer_mode_ || autocommit_off_) &&
             is_dml_keyword(out_kw)) {
    write_job_->pre_sql = "BEGIN";
  }
  if (!completed_outbox_tx_id_.empty()) {
    replay_outbox_tx_id_ = completed_outbox_tx_id_;
    completed_outbox_tx_id_.clear();
  }
  arm_timer(2, static_cast<uint64_t>(ctx_->cfg().write_timeout_ms));
  start_mirror(write_job_);
}

void ClientSession::start_tx_read_mirror() {
  write_primary_ = primary_result_;
  write_primary_ms_ = primary_read_ms_;
  write_job_ = std::make_shared<MirrorJob>();
  write_job_->kind = MirrorJob::Kind::kWrite;
  write_job_->tx_read = true;
  write_job_->token = ++token_seq_;
  write_job_->sql = cmd_.sql;
  write_job_->primary = primary_result_;
  write_job_->primary_ms = primary_read_ms_;
  write_job_->answer_seq = cmd_.seq;
  write_job_->cancel = std::make_shared<CancelToken>();
  write_job_->started_ms = now_ms();
  write_job_->sql_kind = SqlStore::classify_kind(cmd_.sql);
  write_job_->table_count = SqlStore::count_tables(cmd_.sql);
  write_job_->replica_engine = ctx_->cfg().mirror.engine;
  if (!mirror_tx_open_) write_job_->pre_sql = "BEGIN";
  arm_timer(2, static_cast<uint64_t>(ctx_->cfg().write_timeout_ms));
  start_mirror(write_job_);
}

void ClientSession::start_tx_read_race_mirror() {
  write_job_ = std::make_shared<MirrorJob>();
  write_job_->kind = MirrorJob::Kind::kWrite;
  write_job_->tx_read = true;
  write_job_->tx_read_race = true;
  write_job_->token = ++token_seq_;
  write_job_->sql = cmd_.sql;
  write_job_->answer_seq = cmd_.seq;
  write_job_->cancel = std::make_shared<CancelToken>();
  write_job_->started_ms = now_ms();
  write_job_->sql_kind = SqlStore::classify_kind(cmd_.sql);
  write_job_->table_count = SqlStore::count_tables(cmd_.sql);
  write_job_->replica_engine = ctx_->cfg().mirror.engine;
  if (!mirror_tx_open_) write_job_->pre_sql = "BEGIN";
  // Reuse the race bookkeeping: the replica branch is this write-link job,
  // while the primary branch is started by the normal start_mysql() call.
  race_read_job_ = write_job_;
  race_replica_token_ = write_job_->token;
  tx_race_mirror_inflight_ = true;
  write_link_busy_ = true;
  arm_timer(2, static_cast<uint64_t>(ctx_->cfg().write_timeout_ms));
  start_mirror(write_job_);
}

void ClientSession::start_tx_read_replica_mirror() {
  write_job_ = std::make_shared<MirrorJob>();
  write_job_->kind = MirrorJob::Kind::kWrite;
  write_job_->tx_read = true;
  write_job_->tx_read_replica = true;
  write_job_->token = ++token_seq_;
  write_job_->sql = cmd_.sql;
  write_job_->answer_seq = cmd_.seq;
  write_job_->cancel = std::make_shared<CancelToken>();
  write_job_->started_ms = now_ms();
  write_job_->sql_kind = SqlStore::classify_kind(cmd_.sql);
  write_job_->table_count = SqlStore::count_tables(cmd_.sql);
  write_job_->replica_engine = ctx_->cfg().mirror.engine;
  if (!mirror_tx_open_) write_job_->pre_sql = "BEGIN";
  write_link_busy_ = true;
  arm_timer(2, static_cast<uint64_t>(ctx_->cfg().write_timeout_ms));
  start_mirror(write_job_);
}

bool ClientSession::start_tx_control_mirror(const std::string& exec_sql,
                                            bool pre_begin, bool close_after) {
  if (!write_primary_.ok) return false;
  write_job_ = std::make_shared<MirrorJob>();
  write_job_->kind = MirrorJob::Kind::kWrite;
  write_job_->tx_control = true;
  write_job_->tx_close_after = close_after;
  write_job_->exec_sql = exec_sql;
  if (pre_begin && !mirror_tx_open_) write_job_->pre_sql = "BEGIN";
  write_job_->token = ++token_seq_;
  write_job_->sql = cmd_.sql;
  write_job_->primary = write_primary_;
  write_job_->primary_ms = write_primary_ms_;
  write_job_->answer_seq = cmd_.seq;
  write_job_->cancel = std::make_shared<CancelToken>();
  write_job_->started_ms = now_ms();
  write_job_->sql_kind = SqlStore::classify_kind(cmd_.sql);
  write_job_->table_count = 0;
  write_job_->replica_engine = ctx_->cfg().mirror.engine;
  replay_outbox_tx_id_ = completed_outbox_tx_id_;
  completed_outbox_tx_id_.clear();
  arm_timer(2, static_cast<uint64_t>(ctx_->cfg().write_timeout_ms));
  start_mirror(write_job_);
  return true;
}

bool ClientSession::start_tx_error_commit_mirror() {
  if (ctx_->wodenbase_failed()) return false;
  write_job_ = std::make_shared<MirrorJob>();
  write_job_->kind = MirrorJob::Kind::kWrite;
  write_job_->tx_control = true;
  write_job_->primary_failed_reply = true;
  write_job_->tx_close_after = true;
  write_job_->exec_sql = "COMMIT";
  write_job_->token = ++token_seq_;
  write_job_->sql = cmd_.sql;
  write_job_->primary = write_primary_;
  write_job_->primary_ms = write_primary_ms_;
  write_job_->answer_seq = cmd_.seq;
  write_job_->cancel = std::make_shared<CancelToken>();
  write_job_->started_ms = now_ms();
  write_job_->sql_kind = SqlStore::classify_kind(cmd_.sql);
  write_job_->table_count = 0;
  write_job_->replica_engine = ctx_->cfg().mirror.engine;
  replay_outbox_tx_id_ = completed_outbox_tx_id_;
  completed_outbox_tx_id_.clear();
  arm_timer(2, static_cast<uint64_t>(ctx_->cfg().write_timeout_ms));
  start_mirror(write_job_);
  return true;
}

bool ClientSession::start_primary_only_commit_mirror(
    std::vector<std::string> prior, const std::string& note) {
  if (ctx_->wodenbase_failed()) return false;
  write_job_ = std::make_shared<MirrorJob>();
  write_job_->kind = MirrorJob::Kind::kWrite;
  write_job_->tx_control = true;
  write_job_->primary_only_reply = true;
  write_job_->primary_only_note = note;
  write_job_->tx_close_after = true;
  write_job_->exec_sql = "COMMIT";
  write_job_->tx_buffer_prior = std::move(prior);
  write_job_->token = ++token_seq_;
  write_job_->sql = cmd_.sql;
  write_job_->primary = write_primary_;
  write_job_->primary_ms = write_primary_ms_;
  write_job_->answer_seq = cmd_.seq;
  write_job_->cancel = std::make_shared<CancelToken>();
  write_job_->started_ms = now_ms();
  write_job_->sql_kind = SqlStore::classify_kind(cmd_.sql);
  write_job_->table_count = SqlStore::count_tables(cmd_.sql);
  write_job_->replica_engine = ctx_->cfg().mirror.engine;
  replay_outbox_tx_id_ = completed_outbox_tx_id_;
  completed_outbox_tx_id_.clear();
  arm_timer(2, static_cast<uint64_t>(ctx_->cfg().write_timeout_ms));
  start_mirror(write_job_);
  return true;
}

void ClientSession::start_tx_buffer_replay(const std::string& label) {
  std::vector<std::string> batch;
  batch.swap(tx_buffer_);
  tx_buffer_bytes_ = 0;
  replay_outbox_tx_id_ = completed_outbox_tx_id_;
  completed_outbox_tx_id_.clear();
  if (batch.empty()) {
    send_result(cmd_.seq, write_primary_);
    finish_command();
    return;
  }
  write_job_ = std::make_shared<MirrorJob>();
  write_job_->kind = MirrorJob::Kind::kWrite;
  write_job_->batch = true;
  write_job_->batch_sqls = std::move(batch);
  write_job_->token = ++token_seq_;
  write_job_->sql = label + " (" + std::to_string(write_job_->batch_sqls.size()) +
                    " statements)";
  write_job_->primary = write_primary_;
  write_job_->primary_ms = write_primary_ms_;
  write_job_->answer_seq = cmd_.seq;
  write_job_->cancel = std::make_shared<CancelToken>();
  write_job_->started_ms = now_ms();
  write_job_->sql_kind = "COMMIT";
  write_job_->table_count = 0;
  write_job_->replica_engine = ctx_->cfg().mirror.engine;
  arm_timer(2, static_cast<uint64_t>(ctx_->cfg().write_timeout_ms));
  start_mirror(write_job_);
}

// --- mirror scheduling ----------------------------------------------------

void ClientSession::start_mirror(const std::shared_ptr<MirrorJob>& job) {
  if (job && job->read_mode.empty()) job->read_mode = cmd_read_mode_;
  const bool replica_blocked = ctx_->binlog_mode()
                                   ? !ctx_->mirror_enabled()
                                   : ctx_->wodenbase_failed();
  if (replica_blocked || job->aborted) {
    job->aborted = true;
    emit_job_record(job, "error", 0, "aborted");
    if (job->kind == MirrorJob::Kind::kRead && job->answer_pending) {
      send_result(job->answer_seq, job->primary);
      job->answer_pending = false;
      finish_command();
    } else if (job->kind == MirrorJob::Kind::kWrite) {
      send_result(job->answer_seq, write_primary_);
      finish_command();
    }
    return;
  }
  if (job->kind == MirrorJob::Kind::kWrite) {
    // Writes use their own connection so a slow background read cannot consume
    // the write deadline. Commands are serialised, so at most one is in flight.
    WorkItem* item = new WorkItem();
    item->op = WorkItem::Op::kQuery;
    item->mirror = true;
    item->write_link = true;
    item->retry_connection =
        job->pre_sql.empty() && !job->tx_read && !job->tx_control &&
        !job->batch && !job->tx_close_after &&
        job->tx_buffer_prior.empty() &&
        !job->primary_only_reply &&
        !job->primary_failed_reply && !mirror_tx_open_ &&
        !in_transaction_ && !tx_buffer_mode_ && !autocommit_off_;
    if (mirror_.conn) item->conn = std::move(mirror_.conn);
    item->backend = mirror_.backend;
    item->config = ctx_->cfg();
    item->trace_write = is_traced_dml_keyword(job->sql_kind);
    item->sql = job->exec_sql.empty() ? job->sql : job->exec_sql;
    item->pre_sql = job->pre_sql;
    item->db = current_db_;
    if (has_session_sql_mode_) item->session_sql_mode_sql = session_sql_mode_sql_;
    item->batch_sql = job->batch_sqls;
    item->multi_statements = job->batch;
    item->session = this;
    item->alive = alive_;
    item->token = job->token;
    item->cancel = job->cancel;
    write_job_item_token_ = job->token;
    enqueue_work(ctx_->loop(), item);
    return;
  }
  mirror_queue_.push_back(job);
  pump_mirror();
}

void ClientSession::pump_mirror() {
  const bool replica_blocked = ctx_->binlog_mode()
                                   ? !ctx_->mirror_enabled()
                                   : ctx_->wodenbase_failed();
  if (replica_blocked) {
    if (!ctx_->binlog_mode()) maybe_abandon_direct_on_lock();
    return;
  }
  if (read_link_busy_ || mirror_queue_.empty()) return;
  std::shared_ptr<MirrorJob> job = mirror_queue_.front();
  mirror_queue_.pop_front();
  if (job->aborted) return;
  read_link_busy_ = true;
  active_job_ = job;
  WorkItem* item = new WorkItem();
  item->op = WorkItem::Op::kQuery;
  item->mirror = true;
  item->write_link = false;
  item->retry_connection = !job->tx_read;
  if (mirror_read_.conn) {
    item->conn = std::move(mirror_read_.conn);
  } else {
    // Never borrow the write connection for a read: it may be inside an
    // explicit transaction and must keep its session state (temporary tables,
    // user variables) stable for the mirror write stream.
    item->conn.reset(new UpstreamConnection());
  }
  item->backend = mirror_.backend;
  item->config = ctx_->cfg();
  item->sql = job->sql;
  item->db = current_db_;
  if (has_session_sql_mode_) item->session_sql_mode_sql = session_sql_mode_sql_;
  item->session = this;
  item->alive = alive_;
  item->token = job->token;
  item->cancel = job->cancel;
  enqueue_work(ctx_->loop(), item);
}

void ClientSession::on_mirror_done(WorkItem* item) {
  const uint64_t token = item->token;
  const bool write_link = item->write_link;
  std::unique_ptr<UpstreamConnection> conn = std::move(item->conn);
  QueryResult result = std::move(item->result);
  const bool connect_failed = item->connect_failed;
  const uint64_t worker_ms = item->elapsed_ms;
  const bool pre_sql_ok = item->pre_sql_ok;
  const bool trace_write = item->trace_write;
  std::vector<UpstreamAttemptTrace> attempt_traces =
      std::move(item->attempt_traces);
  const int replica_attempts = static_cast<int>(attempt_traces.size());
  const int replica_success_attempt =
      (result.ok && replica_attempts > 0) ? replica_attempts : 0;
  const std::string replica_first_error =
      (!attempt_traces.empty() && !attempt_traces[0].ok)
          ? attempt_trace_error(attempt_traces[0])
          : std::string();
  const std::string trace_sql = item->sql;
  const std::string trace_db = item->db;
  const std::string note = item->cancel && item->cancel->requested()
                               ? "cancelled"
                               : (connect_failed ? "connect_failed" : "");
  delete item;

  if (write_link) {
    write_link_busy_ = false;
    // Keep the replica write connection between statements. Transaction
    // mirroring (BEGIN/writes/COMMIT or ROLLBACK) requires the same session;
    // dropping it here would autocommit every statement. A timed-out job drops
    // the connection so a half-open replica transaction cannot leak forward.
    const bool timed_out = write_job_ && write_job_->token == token &&
                           write_job_->abandoned;
    if (conn && conn->connected() && !timed_out) {
      mirror_.conn = std::move(conn);
    } else {
      mirror_.conn.reset();
      mirror_tx_open_ = false;
    }
    if (write_job_ && write_job_->token == token) {
      write_job_->replica_attempts = replica_attempts;
      write_job_->replica_success_attempt = replica_success_attempt;
      write_job_->replica_first_error = replica_first_error;
      if (trace_write) {
        const std::string outcome =
            !result.ok ? std::string("mirror_error")
                       : (note.empty() ? std::string("mirror_ok")
                                       : "mirror_" + note);
        log_json(build_write_trace_record(
            "mirror_done", connection_id_,
            write_job_->sql_kind.empty() ? SqlStore::classify_kind(cmd_.sql)
                                         : write_job_->sql_kind,
            trace_db, cmd_.sql, trace_sql, write_primary_, write_primary_ms_,
            attempt_traces, &result, worker_ms, note, outcome));
      }
      write_job_->elapsed_ms = worker_ms;
      write_job_->pre_sql_ok = pre_sql_ok;
      if (pre_sql_ok) mirror_tx_open_ = true;
      write_job_->note = note;
      if (!write_job_->abandoned) {
        after_write_mirror_result(result, note);
      }
      return;
    }
    // A write job that timed out earlier: the connection is kept above.
    return;
  }

  read_link_busy_ = false;
  std::shared_ptr<MirrorJob> job = active_job_;
  active_job_.reset();

  // Reclaim the connection for the read link whenever it is still usable.
  if (job) {
    // (job is the running read; token identifies it)
  }
  if (!job || job->token != token) {
    // Completion for a job already abandoned; hand the connection back
    // unless a session sql_mode change invalidated it.
    if (conn && conn->connected() && !mirror_read_reset_pending_) {
      mirror_read_.conn = std::move(conn);
    } else if (mirror_read_reset_pending_) {
      mirror_read_.conn.reset();
      mirror_read_reset_pending_ = false;
    }
    pump_mirror();
    return;
  }
  if (conn && conn->connected() && !mirror_read_reset_pending_) {
    mirror_read_.conn = std::move(conn);
  } else {
    mirror_read_reset_pending_ = false;
    mirror_read_.conn.reset(new UpstreamConnection());
  }
  job->have_result = true;
  job->result = result;
  job->note = note;
  job->elapsed_ms = worker_ms;
  job->replica_attempts = replica_attempts;
  job->replica_success_attempt = replica_success_attempt;
  job->replica_first_error = replica_first_error;

  if (job->route == MirrorJob::Route::kReplicaRead) {
    on_replica_read_done(job, result, note, connect_failed, worker_ms);
    pump_mirror();
    return;
  }
  if (job->route == MirrorJob::Route::kRaceReplica) {
    on_race_replica_done(job, result, note, connect_failed, worker_ms);
    pump_mirror();
    return;
  }

  if (job->aborted) {
    pump_mirror();
    return;
  }

  if (read_job_ == job) {
    if (!job->answer_pending) {
      // MySQL has not finished yet; on_read_mysql_done() will evaluate.
      pump_mirror();
      return;
    }
    // The mirror finished inside the join window: compare, then answer.
    arm_timer(0, 0);  // disarm join only; a background timer may be pending
    evaluate_read(job);
    // evaluate_read() may have latched on a mismatch. begin_failure() ->
    // abort_mirror() then answers this command and sets `answered`; sending
    // again here would put a second result set on the wire.
    if (!job->answered) {
      job->answered = true;
      send_result(job->answer_seq, job->primary);
      job->answer_pending = false;
      read_job_.reset();
      finish_command();
    }
    pump_mirror();
    return;
  }

  // A background read whose client was answered at the join deadline.
  for (auto it = pending_reads_.begin(); it != pending_reads_.end(); ++it) {
    if (*it == job) {
      pending_reads_.erase(it);
      break;
    }
  }
  if (!job->abandoned) evaluate_read(job);
  schedule_background_timer();
  pump_mirror();
}

void ClientSession::after_write_mirror_result(const QueryResult& result,
                                              const std::string& note) {
  arm_timer(2, 0);  // disarm write only
  const uint64_t elapsed = write_job_->elapsed_ms;
  auto emit_write_record = [&](const std::string& sql,
                               const std::string& status, uint64_t mysql_ms,
                               uint64_t replica_ms, uint64_t affected_rows,
                               const std::string& error,
                               const std::string& db_override = std::string(),
                               bool force = false) {
    emit_sql_record(sql, status, mysql_ms, replica_ms, affected_rows, error,
                    db_override, force, std::string("primary"),
                    write_job_->replica_attempts,
                    write_job_->replica_success_attempt,
                    write_job_->replica_first_error);
  };
  auto emit_prior_skipped = [&]() {
    for (const std::string& s : write_job_->tx_buffer_prior) {
      emit_sql_record(s, "skipped", elapsed, 0,
                      write_primary_.affected_rows,
                      "从库事务内语句已进入待执行队列，等待恢复重试",
                      std::string(), true);
    }
  };
  auto finish_tx_flags_on_success = [&]() {
    if (write_job_->tx_close_after) {
      mirror_tx_open_ = false;
    } else if (write_job_->pre_sql_ok) {
      mirror_tx_open_ = true;
    }
  };
  if (write_job_->tx_read && write_job_->tx_read_race) {
    write_job_->record_emitted = true;
    tx_race_mirror_inflight_ = false;
    const bool conn_failed =
        note == "connect_failed" ||
        (!result.ok && is_connection_failure_code(result.error_code));
    if (conn_failed) {
      // The replica transaction connection is gone. Mark the branch for
      // latching, but defer begin_failure() until the race answer/pending
      // record has been settled so abort_mirror() cannot cut it short.
      mirror_tx_open_ = false;
      tx_race_latch_pending_ = true;
      QueryResult p = race_primary_done_ ? race_primary_result_ : QueryResult();
      const uint64_t pms = race_primary_done_ ? race_primary_ms_ : 0;
      log_json(build_write_failed_record(
          connection_id_, cmd_.sql, p, pms, result, elapsed,
          note.empty() ? "connect_failed" : note, std::string()));
      ctx_->stats().writes_failed++;
    }
    on_race_replica_done(write_job_, result, note, conn_failed, elapsed);
    if (tx_race_latch_pending_) {
      tx_race_latch_pending_ = false;
      latch("write_failed", cmd_.sql);
    }
    pump();
    return;
  }
  if (write_job_->tx_read && write_job_->tx_read_replica) {
    write_job_->record_emitted = true;
    const bool conn_failed =
        note == "connect_failed" ||
        (!result.ok && is_connection_failure_code(result.error_code));
    const bool timed_out = note == "cancelled";
    auto fallback_to_primary = [&](const std::string& why) {
      mirror_tx_open_ = false;
      replica_fallback_ms_ = elapsed;
      replica_fallback_attempts_ = write_job_->replica_attempts;
      replica_fallback_success_attempt_ =
          write_job_->replica_success_attempt;
      replica_fallback_first_error_ =
          write_job_->replica_first_error;
      start_primary_fallback(why);
    };
    if (ctx_->wodenbase_failed()) {
      mirror_.conn.reset(new UpstreamConnection());
      fallback_to_primary("从库已锁定，已改为主库返回");
      return;
    }
    if (result.ok && note.empty()) {
      emit_sql_record(cmd_.sql, "success", 0, elapsed,
                      result.affected_rows, "从库返回", current_db_, true,
                      "replica", write_job_->replica_attempts,
                      write_job_->replica_success_attempt,
                      write_job_->replica_first_error, cmd_read_mode_);
      send_result(cmd_.seq, result);
      finish_command();
      return;
    }
    if (conn_failed || timed_out) {
      latch("write_failed", cmd_.sql);
      fallback_to_primary("从库事务内读取失败，已改为主库返回");
      return;
    }
    // SQL-level read error on the replica transaction: return it to the
    // caller (mirror tx stays open; a failed SELECT does not abort it).
    emit_sql_record(cmd_.sql, "error", 0, elapsed, 0,
                    query_error_text(result, note.empty() ? "replica error"
                                                          : note),
                    current_db_, true, "replica",
                    write_job_->replica_attempts,
                    write_job_->replica_success_attempt,
                    write_job_->replica_first_error, cmd_read_mode_);
    write_err(cmd_.seq, static_cast<uint16_t>(result.error_code),
              result.sqlstate, result.error_message);
    finish_command();
    return;
  }
  if (write_job_->primary_only_reply) {
    write_job_->record_emitted = true;
    if (!result.ok || (!note.empty() && note != "cancelled")) {
      emit_prior_skipped();
      const std::string merr =
          query_error_text(result, note.empty() ? "error" : note);
      emit_write_record(cmd_.sql, "success", write_primary_ms_, elapsed,
                        write_primary_.affected_rows,
                        write_job_->primary_only_note +
                            "；从库事务隐式提交失败，已锁定从库: " + merr);
      latch("write_failed", cmd_.sql);
      send_result(cmd_.seq, write_primary_);
      finish_command();
      return;
    }
    finish_tx_flags_on_success();
    if (ctx_->tx_outbox() != nullptr && !replay_outbox_tx_id_.empty()) {
      std::string oerr;
      if (!ctx_->tx_outbox()->mark_applied(replay_outbox_tx_id_, &oerr)) {
        std::fprintf(stderr, "[outbox] mark_applied %s failed: %s\n",
                     replay_outbox_tx_id_.c_str(), oerr.c_str());
      }
    }
    replay_outbox_tx_id_.clear();
    ctx_->stats().primary_only++;
    emit_write_record(cmd_.sql, "success", write_primary_ms_, elapsed,
                      write_primary_.affected_rows,
                      write_job_->primary_only_note);
    send_result(cmd_.seq, write_primary_);
    finish_command();
    return;
  }
  if (write_job_->primary_failed_reply) {
    write_job_->record_emitted = true;
    const std::string perr = query_error_text(write_primary_, "mysql error");
    if (!result.ok || (!note.empty() && note != "cancelled")) {
      const std::string merr =
          query_error_text(result, note.empty() ? "error" : note);
      emit_write_record(cmd_.sql, "error", write_primary_ms_, elapsed,
                        write_primary_.affected_rows,
                        perr + "；从库事务提交失败，已锁定从库: " + merr);
      latch("write_failed", cmd_.sql);
      send_result(cmd_.seq, write_primary_);
      finish_command();
      return;
    }
    finish_tx_flags_on_success();
    if (ctx_->tx_outbox() != nullptr && !replay_outbox_tx_id_.empty()) {
      std::string oerr;
      if (!ctx_->tx_outbox()->mark_applied(replay_outbox_tx_id_, &oerr)) {
        std::fprintf(stderr, "[outbox] mark_applied %s failed: %s\n",
                     replay_outbox_tx_id_.c_str(), oerr.c_str());
      }
    }
    replay_outbox_tx_id_.clear();
    emit_write_record(cmd_.sql, "error", write_primary_ms_, elapsed,
                      write_primary_.affected_rows,
                      perr + "（主库事务已隐式提交，从库已同步提交）");
    send_result(cmd_.seq, write_primary_);
    finish_command();
    return;
  }
  if (write_job_->tx_read) {
    // Transactional SELECT: executed on the replica write connection inside
    // the mirrored transaction, compared against MySQL's result.
    if (write_job_->pre_sql_ok) mirror_tx_open_ = true;
    if ((!note.empty() && note != "cancelled") || !result.ok) {
      QueryResult failed = result;
      std::string err_note = note.empty() ? "error" : note;
      if (failed.ok)
        failed.set_error(0, "HY000", "从库事务内读取失败: " + err_note);
      emit_job_record(write_job_, "error", elapsed,
                      query_error_text(failed, err_note));
      ctx_->stats().reads_missing++;
      const uint16_t tec = result.error_code;
      // Only a lost replica connection breaks the open mirror transaction;
      // SQL-level read errors leave the mirror transaction intact. On loss,
      // lock the branch and keep tx_buffer_ so COMMIT can enqueue the backlog.
      if (!result.ok && (tec == 2003 || tec == 2006 || tec == 2013 ||
                         tec == 2055 || tec == 2008)) {
        mirror_tx_open_ = false;
        report_write_failure(result, elapsed, err_note, std::string());
        latch("write_failed", cmd_.sql);
      }
      send_result(cmd_.seq, write_primary_);
      finish_command();
      return;
    }
    ComparisonResult cmp =
        compare_results(write_job_->primary, result, sql_has_order_by(write_job_->sql));
    if (cmp.equal) {
      emit_job_record(write_job_, "success", elapsed, std::string());
      ctx_->stats().reads_equal++;
      ctx_->stats().equal_read_mysql_ms += write_primary_ms_;
      ctx_->stats().equal_read_mirror_ms += elapsed;
      send_result(cmd_.seq, write_primary_);
      finish_command();
      return;
    }
    std::string diff_detail = cmp.reason;
    if (cmp.reason != "row_order" && !cmp.cell_diffs.empty()) {
      const CellDiff& d = cmp.cell_diffs.front();
      std::string col = "列#" + std::to_string(d.col);
      if (d.col < write_job_->primary.columns.size() &&
          !write_job_->primary.columns[d.col].name.empty()) {
        col = write_job_->primary.columns[d.col].name;
      }
      auto clip = [](const std::string& v) {
        return v.size() > 120 ? v.substr(0, 120) + "..." : v;
      };
      diff_detail += " · 列 " + col + " 主库=" +
                     (d.primary_null ? std::string("NULL") : "'" + clip(d.primary) + "'") +
                     " 从库=" +
                     (d.mirror_null ? std::string("NULL") : "'" + clip(d.mirror) + "'") +
                     " · 行 " + std::to_string(d.row + 1);
    }
    emit_job_record(write_job_,
                    cmp.reason == "row_order" ? "row_order" : "inconsistent",
                    elapsed,
                    cmp.reason == "row_order" ? std::string() : diff_detail);
    CaptureLimits limits;
    limits.max_bytes = ctx_->cfg().max_result_bytes;
    log_json(build_diff_record("read_diff", connection_id_, write_job_->sql,
                               write_job_->primary, write_primary_ms_, result,
                               elapsed, &cmp, limits, std::string()));
    if (cmp.reason != "row_order") ctx_->stats().reads_diff++;
    if (ctx_->stop_on_mismatch() && cmp.reason != "row_order") {
      latch("read_diff", write_job_->sql);
    }
    send_result(cmd_.seq, write_primary_);
    finish_command();
    return;
  }
  // 非写入数据类 SQL（典型是 SET 会话设置）即使从库执行失败/超时/不一致，
  // 也不影响库内数据一致性：忽略失败继续主流程，不能锁死从库代理。
  auto ignored_non_data_write = [&](const std::string& reason) -> bool {
    if (write_job_->tx_control || write_job_->batch) return false;
    const ClassifiedStatement write_cls = classify_sql(write_job_->sql);
    if (write_cls.first_keyword != "SET" &&
        write_cls.kind == StatementKind::kWrite) {
      return false;
    }
    emit_job_record(write_job_, "success", elapsed, reason);
    emit_write_record(write_job_->sql, "success", write_primary_ms_, elapsed,
                      write_primary_.affected_rows, reason, std::string(), true);
    ctx_->stats().primary_only++;
    send_result(cmd_.seq, write_primary_);
    finish_command();
    return true;
  };
  if (!note.empty() && note != "cancelled") {
    if (ignored_non_data_write("非写入数据操作 SQL 在从库执行失败，不影响数据，已忽略: " +
                               note)) {
      return;
    }
    QueryResult failed = result;
    if (failed.ok) {
      failed.set_error(0, "HY000", note);
    }
    emit_job_record(write_job_, "error", elapsed,
                    query_error_text(failed, note));
    report_write_failure(failed, elapsed, note, std::string());
    if (write_job_->batch) {
      for (const std::string& s : write_job_->batch_sqls) {
        emit_write_record(s, "skipped", elapsed, 0,
                          write_primary_.affected_rows,
                          "从库首次执行失败，已进入待执行队列，等待恢复重试",
                          std::string(), true);
      }
    } else {
      emit_prior_skipped();
      emit_write_record(write_job_->sql, "skipped", elapsed, 0,
                        write_primary_.affected_rows,
                        "从库首次执行失败，已进入待执行队列，等待恢复重试",
                        std::string(), true);
    }
    latch("write_failed", cmd_.sql);
    send_result(cmd_.seq, write_primary_);
    finish_command();
    return;
  }
  if (!result.ok) {
    const std::string err_note = note.empty() ? "error" : note;
    if (ignored_non_data_write(
            "非写入数据操作 SQL 从库执行失败，不影响数据，已忽略: " +
            query_error_text(result, err_note))) {
      return;
    }
    emit_job_record(write_job_, "error", elapsed,
                    query_error_text(result, err_note));
    report_write_failure(result, elapsed, note.empty() ? "error" : note,
                         std::string());
    if (write_job_->batch) {
      for (const std::string& s : write_job_->batch_sqls) {
        emit_write_record(s, "skipped", elapsed, 0,
                          write_primary_.affected_rows,
                          "从库首次执行失败，已进入待执行队列，等待恢复重试",
                          std::string(), true);
      }
    } else {
      emit_prior_skipped();
      emit_write_record(write_job_->sql, "skipped", elapsed, 0,
                        write_primary_.affected_rows,
                        "从库首次执行失败，已进入待执行队列，等待恢复重试",
                        std::string(), true);
    }
    latch("write_failed", cmd_.sql);
    send_result(cmd_.seq, write_primary_);
    finish_command();
    return;
  }
  if (write_job_->batch) {
    emit_job_record(write_job_, "success", elapsed, std::string());
    if (ctx_->tx_outbox() != nullptr && !replay_outbox_tx_id_.empty()) {
      std::string oerr;
      if (!ctx_->tx_outbox()->mark_applied(replay_outbox_tx_id_, &oerr)) {
        std::fprintf(stderr, "[outbox] mark_applied %s failed: %s\n",
                     replay_outbox_tx_id_.c_str(), oerr.c_str());
      }
    }
    replay_outbox_tx_id_.clear();
    ctx_->stats().writes_equal++;
    finish_tx_flags_on_success();
    send_result(cmd_.seq, write_primary_);
    finish_command();
    return;
  }
  if (write_job_->tx_control) {
    emit_job_record(write_job_, "success", elapsed, std::string());
    if (ctx_->tx_outbox() != nullptr && !replay_outbox_tx_id_.empty()) {
      std::string oerr;
      if (!ctx_->tx_outbox()->mark_applied(replay_outbox_tx_id_, &oerr)) {
        std::fprintf(stderr, "[outbox] mark_applied %s failed: %s\n",
                     replay_outbox_tx_id_.c_str(), oerr.c_str());
      }
    }
    replay_outbox_tx_id_.clear();
    ctx_->stats().writes_equal++;
    finish_tx_flags_on_success();
    send_result(cmd_.seq, write_primary_);
    finish_command();
    return;
  }
  const bool tolerated_affected =
      update_affected_rows_equivalent(write_primary_, result, write_job_->sql);
  const std::string why =
      tolerated_affected
          ? std::string()
          : compare_write(write_primary_, result, write_job_->sql);
  if (why.empty()) {
    if (tolerated_affected) {
      std::string note =
          "幂等 UPDATE 受影响行数差异已忽略（未锁库，不中断从库）：mysql=" +
          std::to_string(write_primary_.affected_rows) + ", wodenbase=" +
          std::to_string(result.affected_rows);
      if (!write_primary_.info.empty()) note += "；主库 " + write_primary_.info;
      if (!result.info.empty()) note += "；从库 " + result.info;
      emit_job_record(write_job_, "tolerated", elapsed, note);
    } else {
      emit_job_record(write_job_, "success", elapsed, std::string());
    }
    ctx_->stats().writes_equal++;
    finish_tx_flags_on_success();
    if (ctx_->tx_outbox() != nullptr && !replay_outbox_tx_id_.empty()) {
      std::string oerr;
      if (!ctx_->tx_outbox()->mark_applied(replay_outbox_tx_id_, &oerr)) {
        std::fprintf(stderr, "[outbox] mark_applied %s failed: %s\n",
                     replay_outbox_tx_id_.c_str(), oerr.c_str());
      }
    }
    replay_outbox_tx_id_.clear();
    send_result(cmd_.seq, write_primary_);
    finish_command();
    return;
  }
  std::string detail = why;
  if (why == "affected_rows") {
    detail += " (mysql=" + std::to_string(write_primary_.affected_rows) +
              ", wodenbase=" + std::to_string(result.affected_rows) + ")";
    if (!write_primary_.info.empty()) detail += "；主库 " + write_primary_.info;
    if (!result.info.empty()) detail += "；从库 " + result.info;
  }
  if (ignored_non_data_write(
          "非写入数据操作 SQL 在从库结果不一致，不影响数据，已忽略: " + detail)) {
    return;
  }
  emit_job_record(write_job_, "inconsistent", elapsed, detail);
  report_write_failure(result, elapsed, "affected_rows_mismatch", detail);
  emit_prior_skipped();
  emit_write_record(write_job_->sql, "skipped", elapsed, 0,
                    write_primary_.affected_rows,
                    "从库执行成功但结果与主库不一致，已进入待执行队列，等待恢复重试：" + detail,
                    std::string(), true);
  latch("write_failed", cmd_.sql);
  send_result(cmd_.seq, write_primary_);
  finish_command();
}

// --- evaluation and reports ----------------------------------------------

void ClientSession::evaluate_read(const std::shared_ptr<MirrorJob>& job) {
  if (job->route == MirrorJob::Route::kTimingOnly) {
    // binlog_test timing only: no comparison, no diff log, no latch. The
    // primary result was already (or is about to be) returned to the client;
    // record the real primary and replica durations in one success row.
    const bool have = job->have_result;
    const uint64_t replica_ms = have ? job->elapsed_ms : 0;
    const bool replica_failed =
        !have || !job->result.ok || job->note == "connect_failed" ||
        job->note == "cancelled";
    std::string note;
    if (replica_failed) {
      std::string detail;
      if (!have) {
        detail = job->note.empty() ? std::string("no replica result")
                                   : job->note;
      } else if (job->note == "cancelled") {
        detail = "cancelled";
      } else {
        detail = query_error_text(
            job->result,
            job->note.empty() ? std::string("replica error") : job->note);
      }
      note = "从库计时失败：" + detail;
    }
    emit_job_record(job, "success", replica_ms, note, "primary");
    return;
  }
  if (job->aborted) {
    emit_job_record(job, "error", job->elapsed_ms, "cancelled");
    return;
  }
  // Defensive: an internal empty primary (never populated) must not be treated
  // as a legitimate result. It is a proxy bug, not a 从库 difference.
  if (job->primary.columns.empty() && job->primary.rows.empty() &&
      !job->primary.has_result_set()) {
    std::fprintf(stderr,
                 "[proxy] internal: read job %llu has no captured MySQL result; "
                 "skipping comparison\n",
                 static_cast<unsigned long long>(job->token));
    emit_job_record(job, "error", job->elapsed_ms, "missing primary result");
    return;
  }
  const QueryResult& mirror = job->result;
  const uint64_t mirror_ms = job->elapsed_ms;
  if (mirror.ok) {
    ComparisonResult cmp =
        compare_results(job->primary, mirror, job->has_order_by);
    if (cmp.equal) {
      emit_job_record(job, "success", mirror_ms, std::string());
      ctx_->stats().reads_equal++;
      ctx_->stats().equal_read_mysql_ms += job->primary_ms;
      ctx_->stats().equal_read_mirror_ms += mirror_ms;
      return;
    }
    std::string diff_detail = cmp.reason;
    if (cmp.reason != "row_order" && !cmp.cell_diffs.empty()) {
      const CellDiff& d = cmp.cell_diffs.front();
      std::string col = "列#" + std::to_string(d.col);
      if (d.col < job->primary.columns.size() &&
          !job->primary.columns[d.col].name.empty()) {
        col = job->primary.columns[d.col].name;
      }
      auto clip = [](const std::string& v) {
        return v.size() > 120 ? v.substr(0, 120) + "..." : v;
      };
      diff_detail += " · 列 " + col + " 主库=" +
                     (d.primary_null ? std::string("NULL") : "'" + clip(d.primary) + "'") +
                     " 从库=" +
                     (d.mirror_null ? std::string("NULL") : "'" + clip(d.mirror) + "'") +
                     " · 行 " + std::to_string(d.row + 1);
    } else if (cmp.reason != "row_order" && !cmp.column_diffs.empty()) {
      const ColumnDiff& d = cmp.column_diffs.front();
      diff_detail += " · 列 " + d.primary_name + " 类型 " +
                     std::to_string(d.primary_type) + " vs " +
                     std::to_string(d.mirror_type);
    }
    emit_job_record(job,
                    cmp.reason == "row_order" ? "row_order" : "inconsistent",
                    mirror_ms,
                    cmp.reason == "row_order" ? std::string() : diff_detail);
    CaptureLimits limits;
    limits.max_bytes = ctx_->cfg().max_result_bytes;
    log_json(build_diff_record("read_diff", connection_id_, job->sql,
                               job->primary, job->primary_ms, mirror,
                               mirror_ms, &cmp, limits, std::string()));
    if (cmp.reason != "row_order") ctx_->stats().reads_diff++;
    // A pure row permutation is logged as row_order, but it is not a data
    // mismatch: SQL does not define the order inside an ORDER BY tie group.
    // Keep the latch for cell/row_count/column differences only.
    if (ctx_->stop_on_mismatch() && cmp.reason != "row_order") {
      emit_sql_record(job->sql, "skipped", job->primary_ms, 0,
                      job->primary.affected_rows,
                      "读取不一致触发锁定，已进入待执行队列，等待恢复重试：" +
                          diff_detail,
                      std::string(), true);
      latch("read_diff", job->sql);
    }
    return;
  }
  QueryResult shown = mirror;
  if ((shown.error_code == 0 && job->note == "cancelled")) {
    shown.set_error(3024, "HY000", "从库 read did not finish");
  }
  emit_job_record(job, "error", mirror_ms,
                  query_error_text(shown, job->note.empty() ? "error"
                                                            : job->note));
  CaptureLimits limits;
  limits.max_bytes = ctx_->cfg().max_result_bytes;
  log_json(build_diff_record("wodenbase_missing", connection_id_, job->sql,
                             job->primary, job->primary_ms, shown, mirror_ms,
                             nullptr, limits,
                             job->note.empty() ? "error" : job->note));
  ctx_->stats().reads_missing++;
}

void ClientSession::report_write_failure(const QueryResult& mirror,
                                         uint64_t mirror_ms,
                                         const std::string& note,
                                         const std::string& detail) {
  log_json(build_write_failed_record(connection_id_, cmd_.sql, write_primary_,
                                     write_primary_ms_, mirror, mirror_ms, note,
                                     detail));
  ctx_->stats().writes_failed++;
}

void ClientSession::latch(const std::string& reason, const std::string& sql) {
  // Any open replica transaction is no longer trustworthy once the mirror
  // branch locks; drop the connection so the server rolls it back.
  if (!write_link_busy_) {
    mirror_.conn.reset(new UpstreamConnection());
  }
  mirror_tx_open_ = false;
  ctx_->begin_failure(reason, connection_id_, sql);
}

// --- timers ---------------------------------------------------------------

void ClientSession::arm_timer(int which, uint64_t after_ms) {
  uvcpp::uvcpp_timer** slot = (which == 0)   ? &join_timer_
                              : (which == 1) ? &background_timer_
                                             : &write_timer_;
  const char* tag = (which == 0)   ? "join"
                    : (which == 1) ? "background"
                                   : "write";
  if (*slot != nullptr) {
    uvcpp::uvcpp_timer* old = *slot;
    TimerOwner* owner = static_cast<TimerOwner*>(timer_owners_[which]);
    *slot = nullptr;
    timer_owners_[which] = nullptr;
    old->stop();
    if (owner) release_timer(owner);  // stopped timers have no pending close
  }
  if (ctx_->loop() == nullptr || after_ms == 0) return;
  TimerOwner* owner = new TimerOwner();
  owner->timer = new uvcpp::uvcpp_timer(ctx_->loop());
  owner->timer->init();
  *slot = owner->timer;
  timer_owners_[which] = owner;
  ClientSession* self = this;
  std::string tag_str(tag);
  uvcpp::uvcpp_timer* t = owner->timer;
  t->start(
      [self, which, t, owner, tag_str](uvcpp::uvcpp_timer*) {
        t->stop();
        if (self->timer_owners_[which] == owner) {
          self->timer_owners_[which] = nullptr;
        }
        if (which == 0) self->join_timer_ = nullptr;
        else if (which == 1) self->background_timer_ = nullptr;
        else self->write_timer_ = nullptr;
        t->close([owner](uvcpp::uvcpp_handle*) { release_timer(owner); });
        if (!self->closed_ && !self->tore_down_) self->on_timer(tag_str);
      },
      after_ms, 0);
}

void ClientSession::stop_timers() {
  uvcpp::uvcpp_timer** slots[3] = {&join_timer_, &background_timer_,
                                   &write_timer_};
  for (int i = 0; i < 3; ++i) {
    uvcpp::uvcpp_timer* t = *slots[i];
    TimerOwner* owner = static_cast<TimerOwner*>(timer_owners_[i]);
    *slots[i] = nullptr;
    timer_owners_[i] = nullptr;
    if (t != nullptr) {
      t->stop();
      if (owner) {
        t->close([owner](uvcpp::uvcpp_handle*) { release_timer(owner); });
      }
    } else if (owner) {
      release_timer(owner);
    }
  }
}

void ClientSession::schedule_background_timer() {
  // Re-arm the background deadline for the oldest pending read; each job has
  // its own deadline so a later query cannot extend an earlier one.
  if (pending_reads_.empty()) {
    if (background_timer_ != nullptr) {
      uvcpp::uvcpp_timer* t = background_timer_;
      TimerOwner* owner = static_cast<TimerOwner*>(timer_owners_[1]);
      background_timer_ = nullptr;
      timer_owners_[1] = nullptr;
      t->stop();
      if (owner) t->close([owner](uvcpp::uvcpp_handle*) { release_timer(owner); });
    }
    return;
  }
  const uint64_t now = now_ms();
  uint64_t soonest = pending_reads_.front()->background_deadline_ms;
  for (const auto& j : pending_reads_) {
    if (j->background_deadline_ms < soonest) soonest = j->background_deadline_ms;
  }
  uint64_t delay = soonest > now ? soonest - now : 1;
  arm_timer(1, delay);
}

void ClientSession::report_background_timeout(
    const std::shared_ptr<MirrorJob>& job) {
  if (job->abandoned) return;
  job->abandoned = true;
  if (job->route == MirrorJob::Route::kTimingOnly) {
    // Replica timing timed out: primary already answered the client and stays
    // authoritative. Record observed elapsed with a failure note, never latch.
    const uint64_t elapsed =
        now_ms() > job->started_ms ? now_ms() - job->started_ms : 0;
    emit_job_record(
        job, "success", elapsed,
        "从库计时失败：no replica result within PROXY_READ_BACKGROUND_MS",
        "primary");
    if (job->cancel) job->cancel->request();
    return;
  }
  emit_job_record(job, "error", now_ms() - job->started_ms,
                  "no replica result within PROXY_READ_BACKGROUND_MS");
  if (job->cancel) job->cancel->request();
  QueryResult missing;
  missing.set_error(3024, "HY000",
                    "no 从库 result within PROXY_READ_BACKGROUND_MS");
  CaptureLimits limits;
  limits.max_bytes = ctx_->cfg().max_result_bytes;
  log_json(build_diff_record("wodenbase_missing", connection_id_, job->sql,
                             job->primary, job->primary_ms, missing,
                             now_ms() - job->started_ms, nullptr, limits,
                             "background_timeout"));
  ctx_->stats().reads_missing++;
  // A timeout is reported but does not latch: the product latches on a proven
  // mismatch or a write failure, not on a slow mirror.
}

void ClientSession::on_timer(const std::string& tag) {
  if (tag == "join") {
    if (!read_job_ || !read_job_->answer_pending) return;
    if (read_job_->have_result) {
      evaluate_read(read_job_);
    } else {
      // Answer MySQL now; keep waiting for 从库 in the background.
      const uint64_t deadline =
          read_job_->started_ms +
          static_cast<uint64_t>(ctx_->cfg().read_background_ms);
      if (now_ms() >= deadline) {
        report_background_timeout(read_job_);
      } else {
        read_job_->background_deadline_ms = deadline;
        pending_reads_.push_back(read_job_);
        schedule_background_timer();
      }
    }
    // evaluate_read() may have latched. begin_failure() -> abort_mirror() then
    // answers this command (answered=true), resets read_job_ and finishes it;
    // sending again here would put a second result set on the wire.
    if (read_job_) {
      if (!read_job_->answered) {
        read_job_->answered = true;
        const uint8_t seq = read_job_->answer_seq;
        send_result(seq, primary_result_);
      }
      read_job_.reset();
      finish_command();
    }
    return;
  }
  if (tag == "background") {
    const uint64_t now = now_ms();
    std::deque<std::shared_ptr<MirrorJob>> still;
    for (auto& job : pending_reads_) {
      if (job->have_result) continue;  // should have been removed already
      if (now >= job->background_deadline_ms) {
        report_background_timeout(job);
        if (job->cancel) job->cancel->request();
      } else {
        still.push_back(job);
      }
    }
    pending_reads_.swap(still);
    schedule_background_timer();
    return;
  }
  if (tag == "write") {
    if (!write_job_ || write_job_->abandoned) return;
    write_job_->abandoned = true;
    if (write_job_->cancel) write_job_->cancel->request();
    const uint64_t elapsed = now_ms() - write_job_->started_ms;
    if (write_job_->tx_read && write_job_->tx_read_race) {
      // The replica branch of a transactional race timed out. Settle the
      // race (or leave the primary branch to answer if it is still running),
      // then lock the replica branch because its transaction state is gone.
      write_job_->record_emitted = true;
      write_link_busy_ = false;
      tx_race_mirror_inflight_ = false;
      tx_race_latch_pending_ = true;
      QueryResult timeout;
      timeout.set_error(3024, "HY000",
                        "从库事务内读取超时，已锁定从库");
      mirror_tx_open_ = false;
      QueryResult p = race_primary_done_ ? race_primary_result_ : QueryResult();
      const uint64_t pms = race_primary_done_ ? race_primary_ms_ : 0;
      log_json(build_write_failed_record(connection_id_, cmd_.sql, p, pms,
                                         timeout, elapsed, "timeout",
                                         std::string()));
      ctx_->stats().writes_failed++;
      on_race_replica_done(write_job_, timeout, "timeout", false, elapsed);
      if (tx_race_latch_pending_) {
        tx_race_latch_pending_ = false;
        latch("write_failed", cmd_.sql);
      }
      pump();
      return;
    }
    if (write_job_->tx_read && write_job_->tx_read_replica) {
      // Replica-only transactional read timed out: drop the transaction
      // connection, lock the replica and answer from the primary fallback.
      write_job_->record_emitted = true;
      write_link_busy_ = false;
      QueryResult timeout;
      timeout.set_error(3024, "HY000",
                        "从库事务内读取超时，已锁定从库");
      mirror_tx_open_ = false;
      latch("write_failed", cmd_.sql);
      replica_fallback_ms_ = elapsed;
      replica_fallback_attempts_ = write_job_->replica_attempts;
      replica_fallback_success_attempt_ =
          write_job_->replica_success_attempt;
      replica_fallback_first_error_ =
          write_job_->replica_first_error;
      start_primary_fallback("从库事务内读取超时，已改为主库返回");
      return;
    }
    emit_job_record(write_job_, "error", elapsed,
                    "replica write did not finish within "
                    "PROXY_WRITE_TIMEOUT_MS");
    if (write_job_->tx_read) {
      // A timed-out replica transaction read leaves the mirror transaction
      // state unknown; drop the connection, lock the branch and keep
      // tx_buffer_ for the ordered backlog when the client commits.
      QueryResult timeout;
      timeout.set_error(3024, "HY000",
                        "从库事务内读取超时，已锁定从库");
      mirror_tx_open_ = false;
      report_write_failure(timeout, elapsed, "timeout", std::string());
      latch("write_failed", cmd_.sql);
      send_result(cmd_.seq, write_primary_);
      finish_command();
      return;
    }
    QueryResult timeout;
    timeout.set_error(3024, "HY000",
                      "从库 write did not finish within "
                      "PROXY_WRITE_TIMEOUT_MS");
    report_write_failure(timeout, elapsed, "timeout", std::string());
    if (write_job_->batch) {
      for (const std::string& s : write_job_->batch_sqls) {
        emit_sql_record(s, "skipped", elapsed, 0,
                        write_job_->primary.affected_rows,
                        "从库写入超时触发锁定，已进入待执行队列，等待恢复重试",
                        std::string(), true);
      }
    } else {
      for (const std::string& s : write_job_->tx_buffer_prior) {
        emit_sql_record(s, "skipped", elapsed, 0,
                        write_job_->primary.affected_rows,
                        "从库事务内语句已进入待执行队列，等待恢复重试",
                        std::string(), true);
      }
      emit_sql_record(write_job_->sql, "skipped", elapsed, 0,
                      write_job_->primary.affected_rows,
                      "从库写入超时触发锁定，已进入待执行队列，等待恢复重试",
                      std::string(), true);
    }
    latch("write_failed", cmd_.sql);
    send_result(cmd_.seq, write_primary_);
    finish_command();
    return;
  }
}

// --- output ---------------------------------------------------------------

void ClientSession::send_bytes(const std::string& bytes) {
  if (bytes.empty()) return;
  output_.append(bytes);
  write_next();
}

void ClientSession::write_next() {
  if (write_in_flight_ || output_.empty() || client_ == nullptr) return;
  if (closed_ || tore_down_ || socket_closing_) return;
  write_in_flight_ = true;
  std::string* buf = new std::string();
  buf->swap(output_);
  uvcpp::uvcpp_tcp_client* c = client_;
  ClientSession* self = this;
  std::shared_ptr<SessionToken> alive = alive_;
  const int rc = c->write(buf->data(), buf->size(),
                          [self, buf, alive](int status) {
                            delete buf;
                            if (!alive->alive.load()) return;
                            self->write_in_flight_ = false;
                            if (status != 0) {
                              self->close_socket();
                              return;
                            }
                            self->write_next();
                          });
  if (rc != 0) {
    delete buf;
    write_in_flight_ = false;
    close_socket();
  }
}

void ClientSession::send_prepare_ok(uint8_t seq, uint32_t stmt_id,
                                    uint16_t num_params,
                                    const std::vector<ColumnDef>& columns) {
  std::string out;
  uint8_t s = seq;
  PacketOut pkt;
  pkt.u8(0x00);
  pkt.u32le(stmt_id);
  pkt.u16le(static_cast<uint16_t>(columns.size()));
  pkt.u16le(num_params);
  pkt.u8(0);
  pkt.u16le(0);
  frame_packet(s++, pkt, &out, nullptr);
  if (num_params > 0) {
    for (uint16_t i = 0; i < num_params; ++i) {
      ColumnDef c;
      c.name = "?";
      c.org_name = "?";
      c.type = 253;  // VAR_STRING; clients bind by their own types
      c.charset = 63;  // binary
      c.length = 0;
      build_column_def(&pkt, c);
      frame_packet(s++, pkt, &out, nullptr);
    }
    build_eof(&pkt, 0, kServerStatusAutocommit);
    frame_packet(s++, pkt, &out, nullptr);
  }
  if (!columns.empty()) {
    for (const ColumnDef& col : columns) {
      build_column_def(&pkt, col);
      frame_packet(s++, pkt, &out, nullptr);
    }
    build_eof(&pkt, 0, kServerStatusAutocommit);
    frame_packet(s++, pkt, &out, nullptr);
  }
  send_bytes(out);
}

void ClientSession::write_frame(uint8_t seq, PacketOut& pkt) {
  std::string framed;
  if (!frame_packet(seq, pkt, &framed, nullptr)) {
    PacketOut e;
    build_err(&e, 1153, "08S01",
              "response exceeds the 16 MiB single-packet limit");
    std::string ef;
    frame_packet(seq, e, &ef, nullptr);
    send_bytes(ef);
    return;
  }
  send_bytes(framed);
}

void ClientSession::send_result(uint8_t seq, const QueryResult& r) {
  QueryResult adjusted = r;
  if (cmd_.multi && cmd_.multi_more) {
    adjusted.status_flags |= kServerStatusMoreResultsExists;
  }
  std::string framed;
  const bool ok = binary_result_ && !adjusted.columns.empty()
                      ? append_binary_query_response(adjusted, seq, &framed)
                      : append_query_response(adjusted, seq, &framed);
  if (!ok) {
    write_err(seq, 1153, "08S01",
              "response exceeds the 16 MiB single-packet limit");
    return;
  }
  send_bytes(framed);
  if (cmd_.multi) {
    multi_seq_ = static_cast<uint8_t>(
        seq + query_response_packet_count(adjusted));
  }
}

void ClientSession::write_ok(uint8_t seq, const QueryResult& source) {
  PacketOut pkt;
  build_ok(&pkt, source.affected_rows, source.last_insert_id,
           source.status_flags);
  write_frame(seq, pkt);
}

void ClientSession::write_err(uint8_t seq, uint16_t code,
                              const std::string& state,
                              const std::string& message) {
  PacketOut pkt;
  build_err(&pkt, code, state, message);
  write_frame(seq, pkt);
  // An error ends a multi-statement COM_QUERY; MySQL would not execute the
  // remaining statements either. Drop the rest of that batch so the client
  // does not receive orphaned result sets.
  if (cmd_.multi) {
    while (!queue_.empty() && queue_.front().multi) queue_.pop_front();
  }
}

void ClientSession::emit_sql_record(const std::string& sql,
                                    const std::string& status,
                                    uint64_t mysql_ms, uint64_t replica_ms,
                                    uint64_t affected_rows,
                                    const std::string& error,
                                    const std::string& db_override,
                                    bool force,
                                    const std::string& served_by,
                                    int replica_attempts,
                                    int replica_success_attempt,
                                    const std::string& replica_first_error,
                                    const std::string& read_mode) {
  if (!force && cmd_backlog_track_ && cmd_primary_success_ &&
      (status == "success" || status == "skipped")) {
    // The command started while the replica was locked. Its normal per-branch
    // record is replaced by exactly one ordered backlog row emitted in
    // finish_command(); avoid double records and keep arrival order.
    return;
  }
  SqlStore* store = ctx_->sql_store();
  if (store == nullptr || !store->is_open()) return;
  SqlRecord rec;
  rec.ts = iso8601_now();
  rec.connection_id = connection_id_;
  rec.kind = SqlStore::classify_kind(sql);
  rec.sql = sql;
  rec.table_count = SqlStore::count_tables(sql);
  rec.status = status;
  rec.mysql_ms = mysql_ms;
  rec.replica_ms = replica_ms;
  rec.affected_rows = affected_rows;
  rec.error = error;
  rec.replica_engine = ctx_->cfg().mirror.engine;
  rec.served_by = served_by;
  rec.replica_attempts = replica_attempts;
  rec.replica_success_attempt = replica_success_attempt;
  rec.replica_first_error = replica_first_error;
  rec.read_mode = read_mode.empty() ? cmd_read_mode_ : read_mode;
  rec.db = db_override.empty() ? current_db_ : db_override;
  {
    const std::vector<std::string> names = SqlStore::table_names(sql);
    for (std::size_t i = 0; i < names.size(); ++i) {
      if (i) rec.tables.push_back('\x1f');
      rec.tables += names[i];
    }
  }
  store->enqueue(std::move(rec));
}

void ClientSession::emit_skipped_batch(
    const std::vector<std::string>& sqls) {
  const bool locked = ctx_->replica_locked();
  for (const std::string& sql : sqls) {
    emit_sql_record(
        sql, locked ? "skipped" : "success", 0, 0, 0,
        locked ? "从库未执行：事务缓冲内的写入已进入待执行队列，可重试补同步"
               : "代理已关闭（仅主库直连），未同步从库",
        std::string(), true);
  }
}

void ClientSession::emit_job_record(const std::shared_ptr<MirrorJob>& job,
                                    const std::string& status,
                                    uint64_t replica_ms,
                                    const std::string& error,
                                    const std::string& served_by) {
  if (!job || job->record_emitted) return;
  job->record_emitted = true;
  SqlStore* store = ctx_->sql_store();
  if (store == nullptr || !store->is_open()) return;
  SqlRecord rec;
  rec.ts = iso8601_now();
  rec.connection_id = connection_id_;
  rec.kind = job->sql_kind.empty() ? SqlStore::classify_kind(job->sql)
                                   : job->sql_kind;
  rec.sql = job->sql;
  rec.table_count = job->table_count;
  rec.status = status;
  rec.mysql_ms = job->primary_ms;
  rec.replica_ms = replica_ms;
  rec.affected_rows = job->primary.affected_rows;
  rec.error = error;
  rec.replica_engine = job->replica_engine.empty()
                           ? ctx_->cfg().mirror.engine
                           : job->replica_engine;
  rec.served_by = served_by;
  rec.replica_attempts = job->replica_attempts;
  rec.replica_success_attempt = job->replica_success_attempt;
  rec.replica_first_error = job->replica_first_error;
  rec.read_mode = job->read_mode.empty() ? cmd_read_mode_ : job->read_mode;
  rec.db = current_db_;
  {
    const std::vector<std::string> names = SqlStore::table_names(job->sql);
    for (std::size_t i = 0; i < names.size(); ++i) {
      if (i) rec.tables.push_back('\x1f');
      rec.tables += names[i];
    }
  }
  store->enqueue(std::move(rec));
}

void ClientSession::log_json(const std::string& body) {
  if (ctx_->logger() == nullptr) return;
  std::lock_guard<std::mutex> lock(g_log_mu);
  ctx_->logger()->write_line(body);
}

void ClientSession::log_primary_only(const std::string& sql,
                                     const std::string& why) {
  for (const auto& seen : noted_primary_only_) {
    if (seen == sql) return;
  }
  noted_primary_only_.push_back(sql);
  std::fprintf(stderr, "[proxy] MySQL-only statement (%s): %.200s\n",
               why.empty() ? "primary-only" : why.c_str(), sql.c_str());
}

}  // namespace mdp
