#include "tx_outbox.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <utility>

#include "config.h"
#include "fsutil.h"
#include "upstream.h"

namespace mdp {
namespace {

std::string sqlite_err(sqlite3* db, const std::string& prefix) {
  return prefix + ": " + (db != nullptr ? sqlite3_errmsg(db) : "sqlite error");
}


}  // namespace

TxOutbox::~TxOutbox() { close(); }

bool TxOutbox::exec_locked(const char* sql, std::string* err) {
  char* msg = nullptr;
  const int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &msg);
  if (rc != SQLITE_OK) {
    if (err != nullptr) {
      *err = msg != nullptr ? msg : sqlite3_errmsg(db_);
    }
    if (msg != nullptr) sqlite3_free(msg);
    return false;
  }
  return true;
}

bool TxOutbox::open(const std::string& path, std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  if (db_ != nullptr) return true;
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
  db_ = db;
  if (!exec_locked("PRAGMA journal_mode=WAL", err) ||
      !exec_locked("PRAGMA synchronous=NORMAL", err)) {
    sqlite3_close(db);
    db_ = nullptr;
    return false;
  }
  static const char* kSchema =
      "CREATE TABLE IF NOT EXISTS tx_outbox ("
      "tx_id TEXT PRIMARY KEY,"
      "state TEXT NOT NULL,"
      "db TEXT NOT NULL,"
      "created_ms INTEGER NOT NULL"
      ");"
      "CREATE TABLE IF NOT EXISTS tx_outbox_stmts ("
      "tx_id TEXT NOT NULL,"
      "seq INTEGER NOT NULL,"
      "sql TEXT NOT NULL,"
      "PRIMARY KEY (tx_id, seq)"
      ");"
      "CREATE INDEX IF NOT EXISTS idx_tx_outbox_state ON tx_outbox(state);";
  if (!exec_locked(kSchema, err)) {
    sqlite3_close(db);
    db_ = nullptr;
    return false;
  }
  return true;
}

void TxOutbox::close() {
  std::lock_guard<std::mutex> lock(mu_);
  if (db_ != nullptr) {
    sqlite3_close(db_);
    db_ = nullptr;
  }
}

bool TxOutbox::prepare(const std::string& tx_id, const std::string& db,
                       const std::vector<std::string>& statements,
                       std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  if (db_ == nullptr) {
    if (err != nullptr) *err = "outbox is not open";
    return false;
  }
  if (!exec_locked("BEGIN IMMEDIATE", err)) return false;
  sqlite3_stmt* ins_tx = nullptr;
  sqlite3_stmt* ins_stmt = nullptr;
  bool ok = sqlite3_prepare_v2(
                db_,
                "INSERT OR REPLACE INTO tx_outbox(tx_id,state,db,created_ms)"
                " VALUES(?, 'prepared', ?, ?)",
                -1, &ins_tx, nullptr) == SQLITE_OK &&
            sqlite3_prepare_v2(
                db_,
                "INSERT INTO tx_outbox_stmts(tx_id,seq,sql) VALUES(?,?,?)",
                -1, &ins_stmt, nullptr) == SQLITE_OK;
  if (ok) {
    sqlite3_bind_text(ins_tx, 1, tx_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(ins_tx, 2, db.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(ins_tx, 3,
                       static_cast<sqlite3_int64>(
                           std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count()));
    if (sqlite3_step(ins_tx) != SQLITE_DONE) {
      ok = false;
      if (err != nullptr) *err = sqlite_err(db_, "insert tx_outbox");
    }
  } else if (err != nullptr) {
    *err = sqlite_err(db_, "prepare tx_outbox insert");
  }
  if (ins_tx != nullptr) sqlite3_finalize(ins_tx);
  if (ok) {
    // A retried tx_id must not keep stale statements.
    sqlite3_stmt* del = nullptr;
    if (sqlite3_prepare_v2(db_,
                           "DELETE FROM tx_outbox_stmts WHERE tx_id=?",
                           -1, &del, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(del, 1, tx_id.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_step(del);
    }
    if (del != nullptr) sqlite3_finalize(del);
    for (std::size_t i = 0; i < statements.size(); ++i) {
      sqlite3_reset(ins_stmt);
      sqlite3_clear_bindings(ins_stmt);
      sqlite3_bind_text(ins_stmt, 1, tx_id.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_int64(ins_stmt, 2, static_cast<sqlite3_int64>(i));
      sqlite3_bind_text(ins_stmt, 3, statements[i].c_str(), -1, SQLITE_TRANSIENT);
      if (sqlite3_step(ins_stmt) != SQLITE_DONE) {
        ok = false;
        if (err != nullptr) *err = sqlite_err(db_, "insert tx_outbox_stmts");
        break;
      }
    }
  }
  if (ins_stmt != nullptr) sqlite3_finalize(ins_stmt);
  if (!ok) {
    sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    return false;
  }
  if (!exec_locked("COMMIT", err)) {
    sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    return false;
  }
  return true;
}

bool TxOutbox::mark_committed(const std::string& tx_id, std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  if (db_ == nullptr) return false;
  sqlite3_stmt* st = nullptr;
  if (sqlite3_prepare_v2(db_,
                         "UPDATE tx_outbox SET state='committed' "
                         "WHERE tx_id=? AND state IN ('prepared','committed')",
                         -1, &st, nullptr) != SQLITE_OK) {
    if (err != nullptr) *err = sqlite_err(db_, "prepare mark_committed");
    return false;
  }
  sqlite3_bind_text(st, 1, tx_id.c_str(), -1, SQLITE_TRANSIENT);
  const int rc = sqlite3_step(st);
  sqlite3_finalize(st);
  if (rc != SQLITE_DONE) {
    if (err != nullptr) *err = sqlite_err(db_, "mark_committed");
    return false;
  }
  if (sqlite3_changes(db_) == 0) {
    if (err != nullptr) *err = "outbox transaction not found";
    return false;
  }
  return true;
}

bool TxOutbox::mark_applied(const std::string& tx_id, std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  if (db_ == nullptr) return false;
  if (!exec_locked("BEGIN IMMEDIATE", err)) return false;
  sqlite3_stmt* d1 = nullptr;
  sqlite3_stmt* d2 = nullptr;
  bool ok = sqlite3_prepare_v2(db_, "DELETE FROM tx_outbox_stmts WHERE tx_id=?",
                               -1, &d1, nullptr) == SQLITE_OK &&
            sqlite3_prepare_v2(db_, "DELETE FROM tx_outbox WHERE tx_id=?",
                               -1, &d2, nullptr) == SQLITE_OK;
  if (ok) {
    sqlite3_bind_text(d1, 1, tx_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(d2, 1, tx_id.c_str(), -1, SQLITE_TRANSIENT);
    ok = sqlite3_step(d1) == SQLITE_DONE && sqlite3_step(d2) == SQLITE_DONE;
    if (!ok && err != nullptr) *err = sqlite_err(db_, "mark_applied");
  } else if (err != nullptr) {
    *err = sqlite_err(db_, "prepare mark_applied");
  }
  if (d1 != nullptr) sqlite3_finalize(d1);
  if (d2 != nullptr) sqlite3_finalize(d2);
  if (!ok) {
    sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    return false;
  }
  if (!exec_locked("COMMIT", err)) {
    sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    return false;
  }
  return true;
}

bool TxOutbox::discard(const std::string& tx_id, std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  if (db_ == nullptr) return false;
  if (!exec_locked("BEGIN IMMEDIATE", err)) return false;
  sqlite3_stmt* d1 = nullptr;
  sqlite3_stmt* d2 = nullptr;
  bool ok = sqlite3_prepare_v2(db_, "DELETE FROM tx_outbox_stmts WHERE tx_id=?",
                               -1, &d1, nullptr) == SQLITE_OK &&
            sqlite3_prepare_v2(db_, "DELETE FROM tx_outbox WHERE tx_id=?",
                               -1, &d2, nullptr) == SQLITE_OK;
  if (ok) {
    sqlite3_bind_text(d1, 1, tx_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(d2, 1, tx_id.c_str(), -1, SQLITE_TRANSIENT);
    ok = sqlite3_step(d1) == SQLITE_DONE && sqlite3_step(d2) == SQLITE_DONE;
  }
  if (d1 != nullptr) sqlite3_finalize(d1);
  if (d2 != nullptr) sqlite3_finalize(d2);
  if (!ok) {
    sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    return false;
  }
  if (!exec_locked("COMMIT", err)) {
    sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    return false;
  }
  return true;
}

bool TxOutbox::clear_all(std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  if (db_ == nullptr) return false;
  if (!exec_locked("BEGIN IMMEDIATE", err)) return false;
  const bool ok = exec_locked("DELETE FROM tx_outbox_stmts", err) &&
                  exec_locked("DELETE FROM tx_outbox", err);
  if (!ok) {
    sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    return false;
  }
  if (!exec_locked("COMMIT", err)) {
    sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    return false;
  }
  return true;
}

bool TxOutbox::load_pending(std::vector<TxOutboxRecord>* out, std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  if (out == nullptr) return false;
  out->clear();
  if (db_ == nullptr) {
    if (err != nullptr) *err = "outbox is not open";
    return false;
  }
  sqlite3_stmt* q = nullptr;
  if (sqlite3_prepare_v2(
          db_,
          "SELECT tx_id,state,db FROM tx_outbox "
          "ORDER BY rowid",
          -1, &q, nullptr) != SQLITE_OK) {
    if (err != nullptr) *err = sqlite_err(db_, "load_pending");
    return false;
  }
  while (true) {
    const int rc = sqlite3_step(q);
    if (rc == SQLITE_DONE) break;
    if (rc != SQLITE_ROW) {
      if (err != nullptr) *err = sqlite_err(db_, "load_pending step");
      sqlite3_finalize(q);
      return false;
    }
    TxOutboxRecord rec;
    const unsigned char* t = sqlite3_column_text(q, 0);
    const unsigned char* s = sqlite3_column_text(q, 1);
    const unsigned char* d = sqlite3_column_text(q, 2);
    rec.tx_id = t ? reinterpret_cast<const char*>(t) : "";
    rec.state = s ? reinterpret_cast<const char*>(s) : "";
    rec.db = d ? reinterpret_cast<const char*>(d) : "";
    out->push_back(std::move(rec));
  }
  sqlite3_finalize(q);
  for (auto& rec : *out) {
    sqlite3_stmt* qs = nullptr;
    if (sqlite3_prepare_v2(db_,
                           "SELECT sql FROM tx_outbox_stmts "
                           "WHERE tx_id=? ORDER BY seq",
                           -1, &qs, nullptr) != SQLITE_OK) {
      if (err != nullptr) *err = sqlite_err(db_, "load_pending stmts");
      return false;
    }
    sqlite3_bind_text(qs, 1, rec.tx_id.c_str(), -1, SQLITE_TRANSIENT);
    while (sqlite3_step(qs) == SQLITE_ROW) {
      const unsigned char* txt = sqlite3_column_text(qs, 0);
      rec.statements.push_back(txt ? reinterpret_cast<const char*>(txt) : "");
    }
    sqlite3_finalize(qs);
  }
  return true;
}

int recover_tx_outbox(TxOutbox* outbox, const Config& cfg) {
  if (outbox == nullptr || !outbox->is_open()) return 0;
  std::vector<TxOutboxRecord> records;
  std::string err;
  if (!outbox->load_pending(&records, &err)) {
    std::fprintf(stderr, "[outbox] load_pending failed: %s\n", err.c_str());
    return -1;
  }
  int recovered = 0;
  int unresolved = 0;
  for (const auto& rec : records) {
    if (rec.state == "prepared") {
      std::fprintf(stderr,
                   "[outbox] ambiguous prepared transaction %s (crash between "
                   "primary COMMIT and committed marker); manual resync may be "
                   "required\n",
                   rec.tx_id.c_str());
      ++unresolved;
      continue;
    }
    if (rec.state != "committed") {
      ++unresolved;
      continue;
    }
    UpstreamConnection conn;
    std::string cerr;
    if (!conn.connect(cfg.mirror, cfg, &cerr)) {
      std::fprintf(stderr, "[outbox] reconnect failed for %s: %s\n",
                   rec.tx_id.c_str(), cerr.c_str());
      ++unresolved;
      continue;
    }
    QueryResult res = conn.run_query("BEGIN", rec.db, nullptr);
    bool ok = res.ok;
    for (const auto& stmt : rec.statements) {
      if (!ok) break;
      res = conn.run_query(stmt, rec.db, nullptr);
      ok = res.ok;
    }
    if (ok) {
      res = conn.run_query("COMMIT", rec.db, nullptr);
      ok = res.ok;
    } else {
      conn.run_query("ROLLBACK", rec.db, nullptr);
    }
    if (ok) {
      std::string merr;
      if (outbox->mark_applied(rec.tx_id, &merr)) {
        ++recovered;
      } else {
        std::fprintf(stderr, "[outbox] mark_applied %s failed: %s\n",
                     rec.tx_id.c_str(), merr.c_str());
        ++unresolved;
      }
    } else {
      std::fprintf(stderr, "[outbox] replay %s failed: %s\n", rec.tx_id.c_str(),
                   res.error_message.c_str());
      ++unresolved;
    }
  }
  if (!records.empty()) {
    std::fprintf(stderr,
                 "[outbox] startup recovery: %zu pending, %d replayed, %d "
                 "unresolved\n",
                 records.size(), recovered, unresolved);
  }
  return unresolved;
}

}  // namespace mdp
