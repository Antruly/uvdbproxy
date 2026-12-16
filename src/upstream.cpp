#include "upstream.h"

#include "compare.h"  // json_quote

#include <mysql/mysql.h>

#include <chrono>
#include <cstdio>
#include <cctype>
#include <cstring>
#include <map>
#include <mutex>

namespace mdp {
namespace {

void apply_connection_options(MYSQL* m, const Config& cfg,
                              const BackendConfig& b) {
  unsigned int ct = static_cast<unsigned int>(cfg.connect_timeout_sec);
  unsigned int rt = static_cast<unsigned int>(
      (cfg.read_background_ms + 999) / 1000 > 0
          ? (cfg.read_background_ms + 999) / 1000
          : 1);
  unsigned int wt = 30;
  mysql_options(m, MYSQL_OPT_CONNECT_TIMEOUT, &ct);
  mysql_options(m, MYSQL_OPT_READ_TIMEOUT, &rt);
  mysql_options(m, MYSQL_OPT_WRITE_TIMEOUT, &wt);
  mysql_options(m, MYSQL_SET_CHARSET_NAME, "utf8mb4");
  // MySQL 8 defaults to caching_sha2_password. Allow libmysqlclient to fetch
  // the server RSA key for the full-auth exchange when downstream TLS is not
  // negotiated (covers MySQL 8.4 where mysql_native_password is disabled).
#if defined(MYSQL_OPT_GET_SERVER_PUBLIC_KEY)
  bool get_server_public_key = true;
  mysql_options(m, MYSQL_OPT_GET_SERVER_PUBLIC_KEY, &get_server_public_key);
#endif
#if defined(MYSQL_OPT_SSL_MODE)
  unsigned int ssl_mode = SSL_MODE_DISABLED;
  if (b.tls_mode == "required") ssl_mode = SSL_MODE_REQUIRED;
  else if (b.tls_mode == "verify_ca") ssl_mode = SSL_MODE_VERIFY_CA;
  else if (b.tls_mode == "verify_identity") ssl_mode = SSL_MODE_VERIFY_IDENTITY;
  mysql_options(m, MYSQL_OPT_SSL_MODE, &ssl_mode);
#if defined(MYSQL_OPT_SSL_CA)
  if (!b.tls_ca.empty()) {
    mysql_options(m, MYSQL_OPT_SSL_CA, b.tls_ca.c_str());
  }
#endif
#elif defined(MYSQL_OPT_SSL_ENFORCE)
  // MariaDB Connector/C (used by the MinGW build) has no MYSQL_OPT_SSL_MODE;
  // map the same four modes onto its enforce/verify options.
  my_bool enforce = (b.tls_mode != "disabled") ? 1 : 0;
  mysql_options(m, MYSQL_OPT_SSL_ENFORCE, &enforce);
#if defined(MYSQL_OPT_SSL_VERIFY_SERVER_CERT)
  my_bool verify = (b.tls_mode == "verify_ca" ||
                    b.tls_mode == "verify_identity")
                       ? 1
                       : 0;
  mysql_options(m, MYSQL_OPT_SSL_VERIFY_SERVER_CERT, &verify);
#endif
#if defined(MYSQL_OPT_SSL_CA)
  if (!b.tls_ca.empty()) {
    mysql_options(m, MYSQL_OPT_SSL_CA, b.tls_ca.c_str());
  }
#endif
#endif
}


namespace {
std::mutex g_primary_mode_mutex;
std::map<std::string, std::string> g_primary_mode_cache;

// Probe the primary's effective session sql_mode. The proxy forwards the same
// SQL to both servers, so the replica must run with the authority's mode;
// otherwise Wodenbase's default ONLY_FULL_GROUP_BY rejects GROUP BY queries
// that the primary MySQL accepts (error 1055).

std::string strip_only_full_group_by(const std::string& mode) {
  std::string out;
  std::size_t start = 0;
  while (start <= mode.size()) {
    std::size_t end = mode.find(',', start);
    if (end == std::string::npos) end = mode.size();
    std::string part = mode.substr(start, end - start);
    const std::size_t a = part.find_first_not_of(" \t");
    const std::size_t b = part.find_last_not_of(" \t");
    if (a != std::string::npos) part = part.substr(a, b - a + 1);
    else part.clear();
    std::string upper = part;
    for (char& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (!part.empty() && upper != "ONLY_FULL_GROUP_BY") {
      if (!out.empty()) out.push_back(',');
      out += part;
    }
    if (end == mode.size()) break;
    start = end + 1;
  }
  return out;
}

bool probe_primary_sql_mode(const Config& cfg, std::string* out) {
  if (!cfg.primary.session_sql_mode.empty()) {
    *out = cfg.primary.session_sql_mode;
    return true;
  }
  const std::string key = cfg.primary.host + ":" +
                          std::to_string(cfg.primary.port) + "/" +
                          cfg.primary.user;
  {
    std::lock_guard<std::mutex> lock(g_primary_mode_mutex);
    auto it = g_primary_mode_cache.find(key);
    if (it != g_primary_mode_cache.end()) {
      *out = it->second;
      return true;
    }
  }
  MYSQL* m = mysql_init(nullptr);
  if (m == nullptr) return false;
  apply_connection_options(m, cfg, cfg.primary);
  const bool connected =
      mysql_real_connect(m, cfg.primary.host.c_str(),
                         cfg.primary.user.c_str(),
                         cfg.primary.password.c_str(), nullptr,
                         static_cast<unsigned int>(cfg.primary.port), nullptr,
                         0) != nullptr;
  bool ok = false;
  if (connected && mysql_set_character_set(m, "utf8mb4") == 0) {
    const char* q = "SELECT @@SESSION.sql_mode";
    if (mysql_real_query(m, q, static_cast<unsigned long>(std::strlen(q))) ==
        0) {
      MYSQL_RES* r = mysql_store_result(m);
      if (r != nullptr) {
        MYSQL_ROW row = mysql_fetch_row(r);
        if (row != nullptr && row[0] != nullptr) {
          *out = row[0];
          ok = true;
        }
        mysql_free_result(r);
      }
    }
  }
  mysql_close(m);
  if (ok) {
    std::lock_guard<std::mutex> lock(g_primary_mode_mutex);
    g_primary_mode_cache[key] = *out;
  }
  return ok;
}
}  // namespace

MYSQL* do_connect(const BackendConfig& b, const Config& cfg,
                  std::string* err, bool multi_statements) {
  MYSQL* m = mysql_init(nullptr);
  if (m == nullptr) {
    *err = "mysql_init failed (out of memory?)";
    return nullptr;
  }
  apply_connection_options(m, cfg, b);
  const char* db = b.db.empty() ? nullptr : b.db.c_str();
  const unsigned long client_flags =
      multi_statements ? CLIENT_MULTI_STATEMENTS : 0;
  const auto connect_started = std::chrono::steady_clock::now();
  const bool connected =
      mysql_real_connect(m, b.host.c_str(), b.user.c_str(), b.password.c_str(),
                         db, static_cast<unsigned int>(b.port), nullptr,
                         client_flags) != nullptr;
  const long long connect_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - connect_started)
          .count();
  if (!connected) {
    char codebuf[24];
    std::snprintf(codebuf, sizeof(codebuf), " (errno %u)", mysql_errno(m));
    *err = std::string("connect to ") + b.host + ":" +
           std::to_string(b.port) + " failed: " + mysql_error(m) + codebuf;
    std::fprintf(stderr,
                 "[proxy] upstream connect %s:%d user=%s failed after %lld ms: %s%s\n",
                 b.host.c_str(), b.port, b.user.c_str(), connect_ms,
                 mysql_error(m), codebuf);
    mysql_close(m);
    return nullptr;
  }
  if (connect_ms >= 300) {
    std::fprintf(stderr,
                 "[proxy] upstream connect %s:%d user=%s ok in %lld ms\n",
                 b.host.c_str(), b.port, b.user.c_str(), connect_ms);
  }
  if (mysql_set_character_set(m, "utf8mb4") != 0) {
    *err = std::string("SET NAMES utf8mb4 failed: ") + mysql_error(m);
    mysql_close(m);
    return nullptr;
  }
  bool set_sql_mode = false;
  std::string session_mode = b.session_sql_mode;
  if (!session_mode.empty()) {
    set_sql_mode = true;
  } else if (b.host == cfg.mirror.host && b.port == cfg.mirror.port &&
             b.user == cfg.mirror.user && b.db == cfg.mirror.db &&
             b.engine == cfg.mirror.engine) {
    // Align replica session sql_mode with the primary authority. This fixes
    // Wodenbase's default ONLY_FULL_GROUP_BY rejecting valid primary queries
    // (MySQL error 1055). If primary probing fails, fall back to MySQL's
    // non-ONLY_FULL_GROUP_BY compatibility mode for Wodenbase.
    std::string probed;
    if (probe_primary_sql_mode(cfg, &probed)) {
      session_mode = b.engine == "wodenbase"
                         ? strip_only_full_group_by(probed)
                         : probed;
      set_sql_mode = true;
    } else if (b.engine == "wodenbase") {
      session_mode =
          "STRICT_TRANS_TABLES,NO_ZERO_IN_DATE,NO_ZERO_DATE,"
          "ERROR_FOR_DIVISION_BY_ZERO,NO_ENGINE_SUBSTITUTION";
      set_sql_mode = true;
    }
  }
  if (set_sql_mode) {
    std::string escaped(session_mode.size() * 2 + 1, '\0');
    const unsigned long n = mysql_real_escape_string(
        m, &escaped[0], session_mode.data(),
        static_cast<unsigned long>(session_mode.size()));
    escaped.resize(n);
    const std::string stmt = "SET SESSION sql_mode='" + escaped + "'";
    if (mysql_real_query(m, stmt.data(), static_cast<unsigned long>(stmt.size())) != 0) {
      *err = std::string("SET SESSION sql_mode failed: ") + mysql_error(m);
      mysql_close(m);
      return nullptr;
    }
    MYSQL_RES* r = mysql_store_result(m);
    if (r != nullptr) mysql_free_result(r);
  }
  return m;
}

ColumnDef field_to_column(const MYSQL_FIELD& f) {
  ColumnDef c;
  c.catalog.assign(f.catalog ? f.catalog : "def");
  c.schema.assign(f.db ? f.db : "");
  c.table.assign(f.table ? f.table : "");
  c.org_table.assign(f.org_table ? f.org_table : "");
  c.name.assign(f.name ? f.name : "");
  c.org_name.assign(f.org_name ? f.org_name : "");
  c.charset = static_cast<uint16_t>(f.charsetnr);
  c.length = static_cast<uint32_t>(f.length);
  c.type = static_cast<uint8_t>(f.type);
  c.flags = static_cast<uint16_t>(f.flags);
  c.decimals = static_cast<uint8_t>(f.decimals);
  return c;
}

}  // namespace

UpstreamConnection::UpstreamConnection() : mysql_(nullptr) {}

UpstreamConnection::~UpstreamConnection() { disconnect(); }

void UpstreamConnection::disconnect() {
  if (mysql_ != nullptr) {
    mysql_close(mysql_);
    mysql_ = nullptr;
  }
  current_db_.clear();
}

bool UpstreamConnection::connect(const BackendConfig& b, const Config& cfg,
                                 std::string* err, bool multi_statements) {
  disconnect();
  cfg_ = cfg;
  backend_ = b;
  multi_statements_ = multi_statements;
  MYSQL* m = do_connect(b, cfg, err, multi_statements);
  if (m == nullptr) return false;
  mysql_ = m;
  current_db_ = b.db;
  const char* ver = mysql_get_server_info(m);
  server_version_.assign(ver ? ver : "");
  return true;
}

bool UpstreamConnection::select_db(const std::string& db, std::string* err) {
  if (mysql_ == nullptr) {
    *err = "not connected";
    return false;
  }
  if (db == current_db_) return true;
  std::string stmt = "USE `";
  for (char c : db) {
    if (c == '`') stmt += "``";
    else stmt += c;
  }
  stmt += "`";
  if (mysql_real_query(mysql_, stmt.data(), stmt.size()) != 0) {
    *err = std::string(mysql_error(mysql_));
    return false;
  }
  if (mysql_field_count(mysql_) != 0) {
    MYSQL_RES* r = mysql_store_result(mysql_);
    if (r) mysql_free_result(r);
  }
  current_db_ = db;
  return true;
}

void UpstreamConnection::close_broken() {
  if (mysql_ != nullptr) {
    mysql_close(mysql_);
    mysql_ = nullptr;
  }
  current_db_.clear();
}

namespace {

bool is_connection_error(int code) {
  // 2003: can't connect / server handshake failed
  // 2006: server has gone away
  // 2013: lost connection during query
  // 2055: lost connection at reading/parsing packets
  return code == 2003 || code == 2006 || code == 2013 || code == 2055;
}

}  // namespace

QueryResult UpstreamConnection::run_on(MYSQL* m, const std::string& sql,
                                       bool store_rows, CancelToken* cancel) {
  QueryResult out;
  if (mysql_real_query(m, sql.data(), static_cast<unsigned long>(sql.size())) !=
      0) {
    const int code = mysql_errno(m);
    out.set_error(code, mysql_sqlstate(m) ? mysql_sqlstate(m) : "HY000",
                  mysql_error(m) ? mysql_error(m) : "unknown upstream error");
    last_error_ = out.error_message;
    // A dead pooled connection must not be reused: otherwise every later
    // write keeps returning the same 2003/2013 without ever reconnecting.
    if (is_connection_error(code)) close_broken();
    return out;
  }
  if (!store_rows) {
    out.ok = true;
    out.affected_rows = static_cast<uint64_t>(mysql_affected_rows(m));
    out.last_insert_id = static_cast<uint64_t>(mysql_insert_id(m));
    return out;
  }

  MYSQL_RES* res = mysql_store_result(m);
  if (res == nullptr) {
    if (mysql_field_count(m) != 0) {
      const int code = mysql_errno(m) ? mysql_errno(m) : 2013;
      out.set_error(code, mysql_sqlstate(m) ? mysql_sqlstate(m) : "HY000",
                    mysql_error(m) ? mysql_error(m) : "store_result failed");
      last_error_ = out.error_message;
      if (is_connection_error(code)) close_broken();
      return out;
    }
    out.ok = true;
    out.affected_rows = static_cast<uint64_t>(mysql_affected_rows(m));
    out.last_insert_id = static_cast<uint64_t>(mysql_insert_id(m));
    return out;
  }

  const unsigned int nf = mysql_num_fields(res);
  MYSQL_FIELD* fields = mysql_fetch_fields(res);
  out.columns.reserve(nf);
  for (unsigned int i = 0; i < nf; ++i) {
    out.columns.push_back(field_to_column(fields[i]));
  }

  MYSQL_ROW row = nullptr;
  while ((row = mysql_fetch_row(res)) != nullptr) {
    if (cancel != nullptr && cancel->requested()) {
      // Abandon the transfer: kill our side of the socket so the server stops
      // writing rows we are not going to use, and report a cancellation as a
      // network-class error. The connection is unusable afterwards.
      mysql_free_result(res);
      kill_native(m);
      out.set_error(1317, "70100", "query interrupted (proxy cancelled)");
      out.ok = false;
      last_error_ = out.error_message;
      close_broken();
      return out;
    }
    unsigned long* lengths = mysql_fetch_lengths(res);
    Row r;
    r.cells.resize(nf);
    for (unsigned int i = 0; i < nf; ++i) {
      if (row[i] == nullptr) {
        r.cells[i].is_null = true;
      } else {
        r.cells[i].is_null = false;
        r.cells[i].value.assign(row[i], lengths[i]);
        out.payload_bytes += lengths[i];
      }
    }
    out.rows.push_back(std::move(r));
  }
  mysql_free_result(res);
  const int fetch_error = mysql_errno(m);
  if (fetch_error != 0 && is_connection_error(fetch_error)) {
    out.set_error(fetch_error, mysql_sqlstate(m) ? mysql_sqlstate(m) : "HY000",
                  mysql_error(m) ? mysql_error(m) : "connection lost while fetching rows");
    last_error_ = out.error_message;
    close_broken();
    return out;
  }
  out.ok = true;
  out.affected_rows = static_cast<uint64_t>(out.rows.size());
  out.last_insert_id = static_cast<uint64_t>(mysql_insert_id(m));
  return out;
}

QueryResult UpstreamConnection::run_query(const std::string& sql,
                                          const std::string& db,
                                          CancelToken* cancel) {
  QueryResult out;
  if (mysql_ == nullptr) {
    out.set_error(2006, "HY000", "upstream not connected");
    return out;
  }
  if (!db.empty() && db != current_db_) {
    std::string derr;
    if (!select_db(db, &derr)) {
      out.set_error(1049, "42000", "USE `" + db + "` failed: " + derr);
      return out;
    }
  }
  out = run_on(mysql_, sql, true, cancel);
  if (mysql_ == nullptr) {
    // Cancellation or a lost connection: the session connection is gone.
    last_error_ = out.error_message;
  }
  return out;
}

QueryResult UpstreamConnection::prepare_metadata(const std::string& sql,
                                                  const std::string& db) {
  QueryResult out;
  if (mysql_ == nullptr) {
    out.set_error(2006, "HY000", "not connected");
    return out;
  }
  if (db != current_db_) {
    std::string err;
    if (!select_db(db, &err)) {
      out.set_error(1049, "42000", err);
      return out;
    }
  }
  MYSQL_STMT* st = mysql_stmt_init(mysql_);
  if (st == nullptr) {
    out.set_error(2008, "HY000", "mysql_stmt_init failed");
    return out;
  }
  if (mysql_stmt_prepare(st, sql.data(), static_cast<unsigned long>(sql.size())) != 0) {
    const int code = mysql_stmt_errno(st);
    out.set_error(static_cast<uint16_t>(code),
                  mysql_stmt_sqlstate(st) ? mysql_stmt_sqlstate(st) : "HY000",
                  mysql_stmt_error(st) ? mysql_stmt_error(st) : "prepare failed");
    mysql_stmt_close(st);
    return out;
  }
  MYSQL_RES* meta = mysql_stmt_result_metadata(st);
  if (meta != nullptr) {
    const unsigned int nf = mysql_num_fields(meta);
    MYSQL_FIELD* fields = mysql_fetch_fields(meta);
    out.columns.reserve(nf);
    for (unsigned int i = 0; i < nf; ++i) {
      out.columns.push_back(field_to_column(fields[i]));
    }
    mysql_free_result(meta);
  }
  mysql_stmt_close(st);
  out.ok = true;
  return out;
}

QueryResult UpstreamConnection::run_batch(
    const std::vector<std::string>& statements, const std::string& db,
    CancelToken* cancel) {
  QueryResult out;
  if (mysql_ == nullptr) {
    out.set_error(2006, "HY000", "not connected");
    return out;
  }
  if (db != current_db_) {
    std::string err;
    if (!select_db(db, &err)) {
      out.set_error(1049, "42000", err);
      return out;
    }
  }
  // Send BEGIN + all statements in one COM_QUERY; then COMMIT separately.
  std::string combined = "BEGIN";
  for (const std::string& raw : statements) {
    std::string stmt = raw;
    while (!stmt.empty() &&
           (stmt.back() == ';' ||
            std::isspace(static_cast<unsigned char>(stmt.back())))) {
      stmt.pop_back();
    }
    combined += "\n;\n";
    combined += stmt;
    combined += "\n";
  }
  if (mysql_real_query(mysql_, combined.data(),
                       static_cast<unsigned long>(combined.size())) != 0) {
    const int code = mysql_errno(mysql_);
    out.set_error(code, mysql_sqlstate(mysql_) ? mysql_sqlstate(mysql_) : "HY000",
                  mysql_error(mysql_) ? mysql_error(mysql_) : "batch failed");
    last_error_ = out.error_message;
    run_query("ROLLBACK", db, nullptr);
    if (is_connection_error(code)) close_broken();
    return out;
  }
  bool ok = true;
  while (true) {
    MYSQL_RES* res = mysql_store_result(mysql_);
    if (res != nullptr) {
      mysql_free_result(res);
    } else if (mysql_field_count(mysql_) != 0) {
      const int code = mysql_errno(mysql_);
      out.set_error(code, mysql_sqlstate(mysql_) ? mysql_sqlstate(mysql_) : "HY000",
                    mysql_error(mysql_) ? mysql_error(mysql_) : "batch result failed");
      last_error_ = out.error_message;
      ok = false;
      if (is_connection_error(code)) close_broken();
      break;
    }
    const int next = mysql_next_result(mysql_);
    if (next > 0) {
      const int code = mysql_errno(mysql_);
      out.set_error(code, mysql_sqlstate(mysql_) ? mysql_sqlstate(mysql_) : "HY000",
                    mysql_error(mysql_) ? mysql_error(mysql_) : "batch statement failed");
      last_error_ = out.error_message;
      ok = false;
      if (is_connection_error(code)) close_broken();
      break;
    }
    if (next < 0) break;
  }
  if (!ok) {
    run_query("ROLLBACK", db, nullptr);
    return out;
  }
  return run_query("COMMIT", db, cancel);
}

QueryResult UpstreamConnection::run_query_isolated(const std::string& sql,
                                                   const std::string& db) {
  std::string err;
  MYSQL* m = do_connect(backend_, cfg_, &err, false);
  QueryResult out;
  if (m == nullptr) {
    out.set_error(2003, "HY000", err);
    return out;
  }
  out = run_on(m, sql, true, nullptr);
  mysql_close(m);
  return out;
}

std::string UpstreamConnection::escape_string(const std::string& in) {
  if (mysql_ == nullptr) return in;
  std::string out(in.size() * 2 + 1, '\0');
  const unsigned long n = mysql_real_escape_string(
      mysql_, &out[0], in.data(), static_cast<unsigned long>(in.size()));
  out.resize(n);
  return out;
}

QueryResult UpstreamConnection::probe(const std::string& sql,
                                      const std::string& db) {
  std::string err;
  MYSQL* m = do_connect(backend_, cfg_, &err, false);
  QueryResult out;
  if (m == nullptr) {
    out.set_error(2003, "HY000", err);
    return out;
  }
  if (!db.empty()) {
    std::string stmt = "USE `";
    for (char c : db) {
      if (c == '`') stmt += "``";
      else stmt += c;
    }
    stmt += "`";
    if (mysql_real_query(m, stmt.data(), stmt.size()) != 0) {
      out.set_error(mysql_errno(m), mysql_sqlstate(m) ? mysql_sqlstate(m) : "HY000",
                    mysql_error(m) ? mysql_error(m) : "USE failed");
      mysql_close(m);
      return out;
    }
    if (mysql_field_count(m) != 0) {
      MYSQL_RES* r = mysql_store_result(m);
      if (r) mysql_free_result(r);
    }
  }
  out = run_on(m, sql, true, nullptr);
  mysql_close(m);
  return out;
}

void UpstreamConnection::kill_native(MYSQL* m) {
  if (m == nullptr) return;
  // Before libmysqlclient 8.0.24 this is mysql_kill(); the 8.0.46 header
  // keeps it as a macro over mysql_real_query("KILL CONNECTION ..."), which
  // is not safe from another thread (the call itself is the blocking read we
  // are escaping). Closing our own side is the portable way to interrupt it.
  // mysql_thread_kill (dbug only) does not exist here, so the socket close in
  // run_on() does the work; this hook exists for future protocol-level kills.
  (void)m;
}

// --- binlog position ------------------------------------------------------

BinlogPosition capture_binlog_position(UpstreamConnection* conn,
                                       const std::string& db) {
  BinlogPosition p;
  struct Attempt {
    const char* sql;
    const char* label;
  };
  const Attempt attempts[] = {
      {"SHOW MASTER STATUS", "SHOW MASTER STATUS"},
      {"SHOW BINARY LOG STATUS", "SHOW BINARY LOG STATUS"},
  };
  std::string last_error;
  for (const Attempt& a : attempts) {
    QueryResult r = conn->probe(a.sql, db);
    if (!r.ok) {
      if (!last_error.empty()) last_error += "; ";
      last_error = std::string(a.label) + ": " + std::to_string(r.error_code) +
                   " " + r.error_message;
      continue;
    }
    if (r.rows.empty()) {
      if (!last_error.empty()) last_error += "; ";
      last_error = std::string(a.label) + ": empty result set";
      continue;
    }
    p.found = true;
    p.statement = a.label;
    for (const Cell& c : r.rows[0].cells) {
      p.file_and_position.push_back(c.is_null ? std::string("NULL") : c.value);
    }
    return p;
  }
  // Fall back to SHOW BINARY LOGS only to report *why* nothing was found; it
  // does not provide a position.
  QueryResult logs = conn->probe("SHOW BINARY LOGS", db);
  if (!logs.ok) {
    if (!last_error.empty()) last_error += "; ";
    last_error += "SHOW BINARY LOGS: " + std::to_string(logs.error_code) + " " +
                  logs.error_message;
  } else {
    if (!last_error.empty()) last_error += "; ";
    last_error += "SHOW BINARY LOGS: succeeded but provides no position";
  }
  p.error = last_error;
  return p;
}

std::string binlog_position_to_json(const BinlogPosition& p) {
  std::string out = "{\"captured\":";
  out += p.found ? "true" : "false";
  if (p.found) {
    out += ",\"statement\":";
    out += json_quote(p.statement);
    out += ",\"file\":";
    out += json_quote(p.file_and_position.empty() ? "" : p.file_and_position[0]);
    out += ",\"position\":";
    if (p.file_and_position.size() > 1) {
      out += json_quote(p.file_and_position[1]);
    } else {
      out += "null";
    }
    out += ",\"raw\":[";
    for (std::size_t i = 0; i < p.file_and_position.size(); ++i) {
      if (i) out += ",";
      out += json_quote(p.file_and_position[i]);
    }
    out += "]";
  } else {
    out += ",\"error\":";
    out += json_quote(p.error.empty() ? "unknown" : p.error);
  }
  out += "}";
  return out;
}

// --- DiffLogger -----------------------------------------------------------

bool DiffLogger::open(const std::string& path, std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  if (out_.is_open()) out_.close();
  path_ = path;
  out_.open(path.c_str(), std::ios::out | std::ios::app | std::ios::binary);
  if (!out_) {
    *err = "cannot open log file " + path;
    return false;
  }
  return true;
}

void DiffLogger::write_line(const std::string& json_line) {
  std::lock_guard<std::mutex> lock(mu_);
  if (!out_.is_open()) return;
  out_ << json_line << '\n';
  out_.flush();  // keep a crash from losing the last difference record
}

bool list_databases(const std::string& host, int port,
                    const std::string& user, const std::string& password,
                    std::vector<std::string>* out, std::string* err) {
  if (out == nullptr) return false;
  out->clear();
  if (host.empty() || user.empty() || port < 1 || port > 65535) {
    *err = "host、port、user 不能为空且端口必须在 1-65535";
    return false;
  }
  MYSQL* m = mysql_init(nullptr);
  if (m == nullptr) {
    *err = "mysql_init failed";
    return false;
  }
  unsigned int timeout = 5;
  mysql_options(m, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
  mysql_options(m, MYSQL_OPT_READ_TIMEOUT, &timeout);
  mysql_options(m, MYSQL_OPT_WRITE_TIMEOUT, &timeout);
  mysql_options(m, MYSQL_SET_CHARSET_NAME, "utf8mb4");
  if (mysql_real_connect(m, host.c_str(), user.c_str(), password.c_str(),
                         nullptr, static_cast<unsigned int>(port), nullptr,
                         0) == nullptr) {
    *err = std::string("连接失败: ") + mysql_error(m);
    mysql_close(m);
    return false;
  }
  if (mysql_query(m, "SHOW DATABASES") != 0) {
    *err = std::string("读取数据库列表失败: ") + mysql_error(m);
    mysql_close(m);
    return false;
  }
  MYSQL_RES* res = mysql_store_result(m);
  if (res == nullptr) {
    *err = std::string("读取数据库列表失败: ") + mysql_error(m);
    mysql_close(m);
    return false;
  }
  MYSQL_ROW row;
  while ((row = mysql_fetch_row(res)) != nullptr) {
    if (row[0] != nullptr) out->push_back(row[0]);
  }
  mysql_free_result(res);
  mysql_close(m);
  return true;
}

}  // namespace mdp
