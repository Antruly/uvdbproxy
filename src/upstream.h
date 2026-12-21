#pragma once

#include <atomic>
#include <cstdint>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <mysql/mysql.h>

#include "config.h"
#include "mysql_proto.h"

// The client header defines MYSQL as an opaque handle; keep it included here
// so UpstreamConnection can own a pointer without a fragile local typedef.
#define MDP_HAVE_MYSQL_HEADER 1

namespace mdp {

// Tests an upstream MySQL-compatible endpoint with the supplied host/port/
// user/password without selecting a database, then lists databases visible to
// that account. Passwords must never be included in *err or logs.
bool list_databases(const std::string& host, int port,
                    const std::string& user, const std::string& password,
                    std::vector<std::string>* out, std::string* err);


// True when a MySQL client/server error code represents a lost or unavailable
// connection rather than a SQL-level rejection. Used for retrying mirror
// statements once before latching the replica branch.
inline bool is_connection_failure_code(int code) {
  // 2003: can't connect / server handshake failed
  // 2006: server has gone away
  // 2013: lost connection during query
  // 2055: lost connection at reading/parsing packets
  return code == 2003 || code == 2006 || code == 2013 || code == 2055;
}

// Cooperative cancellation for a blocking libmysqlclient call. The loop thread
// calls request() when a statement no longer needs its result (mirror read past
// the deadline, write timeout); the worker notices `requested()` between rows
// and closes the connection from the caller's side, which makes the blocking
// read return with a network error instead of waiting for the server.
class CancelToken {
 public:
  void request() { flag_.store(true, std::memory_order_release); }
  bool requested() const { return flag_.load(std::memory_order_acquire); }

 private:
  std::atomic<bool> flag_{false};
};

// A blocking libmysqlclient connection. One per upstream role per client
// session; callers run it on a uvcpp_work thread, never on the loop.
class UpstreamConnection {
 public:
  UpstreamConnection();
  ~UpstreamConnection();

  UpstreamConnection(const UpstreamConnection&) = delete;
  UpstreamConnection& operator=(const UpstreamConnection&) = delete;

  // Connects to `b`. Returns false with *err set (never includes the password).
  bool connect(const BackendConfig& b, const Config& cfg, std::string* err,
               bool multi_statements = false);
  void disconnect();
  bool connected() const { return mysql_ != nullptr; }
  bool multi_enabled() const { return multi_statements_; }

  // Runs `sql`, selecting `db` for the statement if non-empty and different
  // from the connection's current database. Blocking. If *cancel is set, the
  // result is abandoned as soon as the token flips.
  QueryResult run_query(const std::string& sql, const std::string& db,
                        CancelToken* cancel);
  // Runs a batch inside BEGIN/COMMIT using one multi-statement round trip for
  // the body (connection must have been opened with multi_statements=true).
  QueryResult run_batch(const std::vector<std::string>& statements,
                        const std::string& db, CancelToken* cancel);
  // Prepares sql on the current connection only to obtain result-set column
  // metadata; the statement is closed immediately and never executed.
  QueryResult prepare_metadata(const std::string& sql, const std::string& db);
  // Runs `sql` on a separate connection with autocommit off and rolls back.
  // Used only to test that a cancellation path works; not used by the proxy.
  QueryResult run_query_isolated(const std::string& sql,
                                 const std::string& db);

  // Escapes a string for use inside a single-quoted MySQL string literal on
  // this connection (uses the connection's character set). Only valid while
  // connected; returns the input unchanged otherwise.
  std::string escape_string(const std::string& in);

  // Executes a bare command (e.g. "SHOW MASTER STATUS") on a short-lived
  // side connection so binlog capture never disturbs the session connection.
  QueryResult probe(const std::string& sql, const std::string& db);

  const std::string& current_db() const { return current_db_; }
  void set_current_db(const std::string& db) { current_db_ = db; }
  const std::string& server_version() const { return server_version_; }
  const std::string& last_error() const { return last_error_; }

 private:
  bool select_db(const std::string& db, std::string* err);
  QueryResult run_on(MYSQL* m, const std::string& sql, bool store_rows,
                     CancelToken* cancel);
  void close_broken();
  static void kill_native(MYSQL* m);

  bool multi_statements_ = false;
  MYSQL* mysql_;  // opaque MYSQL* kept out of the header's C++ surface
  Config cfg_;
  BackendConfig backend_;
  std::string current_db_;
  std::string server_version_;
  std::string last_error_;
};

// Position capture for a "stopped" record. Never invents a position: on
// failure it records the exact error returned by the server.
struct BinlogPosition {
  bool found = false;
  std::string statement;      // the statement that succeeded, if any
  std::vector<std::string> file_and_position;  // raw values, in column order
  std::string error;           // exact upstream error when not found
};

BinlogPosition capture_binlog_position(UpstreamConnection* conn,
                                       const std::string& db);

std::string binlog_position_to_json(const BinlogPosition& p);

// Append-only JSONL logger. One record per line, written with O_APPEND, and
// credentials are never part of a record by construction.
class DiffLogger {
 public:
  bool open(const std::string& path, std::string* err);
  void write_line(const std::string& json_line);
  const std::string& path() const { return path_; }

 private:
  std::mutex mu_;
  std::string path_;
  std::ofstream out_;
};

}  // namespace mdp
