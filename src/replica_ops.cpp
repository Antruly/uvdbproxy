#include "replica_ops.h"

#include <algorithm>
#include <chrono>
#include <thread>
#include <cerrno>
#include <cstdlib>
#include <mutex>
#include <sstream>
#include <vector>

#include "compare.h"  // json_quote, iso8601_now

namespace mdp {
namespace {

// Serialize resync/recompare across concurrent admin requests so two resyncs
// cannot drop and reload the same table at once.
std::mutex g_replica_ops_mu;

std::string quote_ident(const std::string& name) {
  std::string out = "`";
  for (char c : name) {
    if (c == '`') out += "``";
    else out.push_back(c);
  }
  out += "`";
  return out;
}

std::string nullable(const std::string& value) {
  return value.empty() ? "null" : json_quote(value);
}

std::string error_text(const QueryResult& r) {
  return "MySQL error " + std::to_string(r.error_code) + ": " +
         r.error_message;
}

bool run_sql(UpstreamConnection& conn, const std::string& sql,
             const std::string& db, QueryResult* out, std::string* err) {
  QueryResult r = conn.run_query(sql, db, nullptr);
  if (!r.ok) {
    *err = error_text(r);
    return false;
  }
  if (out != nullptr) *out = std::move(r);
  return true;
}

// Source database for reads on the primary and destination database for
// operations on the replica. Empty mirror.db falls back to the target db.
std::string source_db(const Config& cfg) {
  if (!cfg.target_db.empty()) return cfg.target_db;
  if (!cfg.primary.db.empty()) return cfg.primary.db;
  return cfg.mirror.db;
}

std::string dest_db(const Config& cfg) {
  if (!cfg.mirror.db.empty()) return cfg.mirror.db;
  if (!cfg.target_db.empty()) return cfg.target_db;
  return cfg.primary.db;
}

bool connect_primary(const Config& cfg, UpstreamConnection* conn,
                     std::string* err) {
  std::string e;
  if (!conn->connect(cfg.primary, cfg, &e)) {
    *err = "primary connect failed: " + e;
    return false;
  }
  return true;
}

bool connect_replica(const Config& cfg, UpstreamConnection* conn,
                     std::string* err) {
  std::string e;
  if (!conn->connect(cfg.mirror, cfg, &e)) {
    *err = "replica connect failed: " + e;
    return false;
  }
  return true;
}

// SHOW TABLES on `conn`. A missing database (error 1049) is reported as an
// empty table list rather than an error so a newly-created replica database
// can still be filled by resync.
bool fetch_tables(UpstreamConnection& conn, const std::string& db,
                  std::vector<std::string>* tables, std::string* err) {
  tables->clear();
  QueryResult r = conn.run_query("SHOW TABLES", db, nullptr);
  if (!r.ok) {
    if (r.error_code == 1049) return true;
    *err = error_text(r);
    return false;
  }
  for (const Row& row : r.rows) {
    if (!row.cells.empty() && !row.cells[0].is_null) {
      tables->push_back(row.cells[0].value);
    }
  }
  return true;
}

bool contains(const std::vector<std::string>& items, const std::string& value) {
  return std::find(items.begin(), items.end(), value) != items.end();
}

uint64_t parse_u64(const std::string& text) {
  errno = 0;
  char* end = nullptr;
  const unsigned long long v = std::strtoull(text.c_str(), &end, 10);
  if (errno != 0 || end == text.c_str()) return 0;
  return static_cast<uint64_t>(v);
}

bool fetch_count(UpstreamConnection& conn, const std::string& db,
                 const std::string& table, uint64_t* rows, std::string* err) {
  QueryResult r;
  const std::string sql = "SELECT COUNT(*) FROM " + quote_ident(table);
  if (!run_sql(conn, sql, db, &r, err)) return false;
  if (r.rows.empty() || r.rows[0].cells.empty() ||
      r.rows[0].cells[0].is_null) {
    *err = "COUNT(*) returned no value";
    return false;
  }
  *rows = parse_u64(r.rows[0].cells[0].value);
  return true;
}

struct ChecksumResult {
  bool available = false;
  std::string value;
  std::string error;
};

ChecksumResult fetch_checksum(UpstreamConnection& conn, const std::string& db,
                              const std::string& table) {
  ChecksumResult out;
  QueryResult r = conn.run_query("CHECKSUM TABLE " + quote_ident(table), db,
                                 nullptr);
  if (!r.ok) {
    out.error = error_text(r);
    return out;
  }
  if (r.rows.empty() || r.rows[0].cells.size() < 2 ||
      r.rows[0].cells[1].is_null) {
    // CHECKSUM TABLE reports NULL for tables/engines it cannot checksum.
    out.error = "CHECKSUM TABLE returned no checksum";
    return out;
  }
  out.available = true;
  out.value = r.rows[0].cells[1].value;
  return out;
}

struct CompareEntry {
  std::string table;
  bool primary_exists = true;
  bool replica_exists = false;
  bool equal = false;
  uint64_t primary_rows = 0;
  uint64_t replica_rows = 0;
  bool checksum_available = false;
  bool rows_equal = false;
  std::string primary_checksum;
  std::string replica_checksum;
  std::string checksum_note;
  uint64_t first_mismatch_row = 0;
  std::string error;
};

bool fetch_all_rows(UpstreamConnection& conn, const std::string& db,
                    const std::string& table, QueryResult* out,
                    std::string* err) {
  return run_sql(conn, "SELECT * FROM " + quote_ident(table), db, out, err);
}

// Length-prefixed canonical encoding of one row. Unlike CHECKSUM TABLE, this
// compares only the data values and does not depend on a storage engine's
// checksum implementation (MySQL and Wodenbase produce different checksums
// for identical rows, so checksum equality is not a cross-engine contract).
std::string row_signature(const Row& row) {
  std::string out;
  out.reserve(row.cells.size() * 16);
  for (const Cell& c : row.cells) {
    if (c.is_null) {
      out += "N;";
    } else {
      out += "V";
      out += std::to_string(c.value.size());
      out += ":";
      out += c.value;
      out += ";";
    }
  }
  return out;
}

CompareEntry compare_table(UpstreamConnection& primary,
                           UpstreamConnection& replica, const Config& cfg,
                           const std::string& table, bool replica_exists) {
  CompareEntry e;
  e.table = table;
  e.replica_exists = replica_exists;
  const std::string sdb = source_db(cfg);
  const std::string ddb = dest_db(cfg);

  std::string err;
  if (!fetch_count(primary, sdb, table, &e.primary_rows, &err)) {
    e.error = "primary: " + err;
    return e;
  }
  const ChecksumResult pcs = fetch_checksum(primary, sdb, table);
  if (pcs.available) e.primary_checksum = pcs.value;

  if (!replica_exists) {
    e.equal = false;
    if (!pcs.available && !pcs.error.empty()) e.checksum_note = "primary: " + pcs.error;
    return e;
  }

  if (!fetch_count(replica, ddb, table, &e.replica_rows, &err)) {
    // A missing table on the replica is a reported difference, not a 500.
    if (err.find("1146") != std::string::npos) {
      e.replica_exists = false;
      e.equal = false;
      return e;
    }
    e.error = "replica: " + err;
    return e;
  }
  const ChecksumResult rcs = fetch_checksum(replica, ddb, table);
  if (rcs.available) e.replica_checksum = rcs.value;

  e.checksum_available = pcs.available && rcs.available;

  // Compare actual row values, not CHECKSUM TABLE: different MySQL-protocol
  // engines (for example MySQL vs Wodenbase) checksum identical rows
  // differently. Sorting the canonical signatures makes the comparison
  // independent of row order and of the storage engine.
  QueryResult prows;
  QueryResult rrows;
  if (!fetch_all_rows(primary, sdb, table, &prows, &err)) {
    e.error = "primary SELECT failed: " + err;
    return e;
  }
  if (!fetch_all_rows(replica, ddb, table, &rrows, &err)) {
    if (err.find("1146") != std::string::npos) {
      e.replica_exists = false;
      e.equal = false;
      return e;
    }
    e.error = "replica SELECT failed: " + err;
    return e;
  }
  std::vector<std::string> psigs;
  std::vector<std::string> rsigs;
  psigs.reserve(prows.rows.size());
  rsigs.reserve(rrows.rows.size());
  for (const Row& r : prows.rows) psigs.push_back(row_signature(r));
  for (const Row& r : rrows.rows) rsigs.push_back(row_signature(r));
  std::sort(psigs.begin(), psigs.end());
  std::sort(rsigs.begin(), rsigs.end());
  e.rows_equal = psigs == rsigs;
  e.equal = e.rows_equal;
  if (pcs.available && rcs.available) {
    if (pcs.value != rcs.value && e.rows_equal) {
      e.checksum_note = "checksums differ between engines; row values equal";
    } else if (pcs.value != rcs.value) {
      e.checksum_note = "checksums differ and row values differ";
    }
  } else {
    e.checksum_note = "checksum unavailable; rows compared";
  }
  // Locate the first differing row (by row number, not identity) for a useful
  // bug report. Both lists are sorted, so this is only a hint, not a key.
  if (!e.rows_equal) {
    const std::size_t n = std::min(psigs.size(), rsigs.size());
    for (std::size_t i = 0; i < n; ++i) {
      if (psigs[i] != rsigs[i]) {
        e.first_mismatch_row = static_cast<uint64_t>(i);
        break;
      }
    }
  }
  return e;
}

std::string compare_entry_json(const CompareEntry& e) {
  std::ostringstream os;
  os << "{\"table\":" << json_quote(e.table)
     << ",\"primary_exists\":" << (e.primary_exists ? "true" : "false")
     << ",\"replica_exists\":" << (e.replica_exists ? "true" : "false")
     << ",\"equal\":" << (e.equal ? "true" : "false")
     << ",\"primary_rows\":" << e.primary_rows
     << ",\"replica_rows\":" << e.replica_rows
     << ",\"primary_checksum\":"
     << (e.primary_checksum.empty() ? "null" : json_quote(e.primary_checksum))
     << ",\"replica_checksum\":"
     << (e.replica_checksum.empty() ? "null" : json_quote(e.replica_checksum))
     << ",\"checksum_available\":"
     << (e.checksum_available ? "true" : "false")
     << ",\"rows_equal\":" << (e.rows_equal ? "true" : "false")
     << ",\"first_mismatch_row\":" << e.first_mismatch_row
     << ",\"checksum_note\":" << nullable(e.checksum_note)
     << ",\"error\":" << nullable(e.error) << "}";
  return os.str();
}

void audit(DiffLogger* logger, const std::string& action, const std::string& table,
           uint64_t rows, const std::string& result, const std::string& error) {
  if (logger == nullptr) return;
  std::ostringstream os;
  os << "{\"ts\":" << json_quote(iso8601_now())
     << ",\"kind\":\"replica_audit\""
     << ",\"action\":" << json_quote(action)
     << ",\"table\":" << json_quote(table)
     << ",\"rows\":" << rows
     << ",\"result\":" << json_quote(result)
     << ",\"error\":" << nullable(error) << "}";
  logger->write_line(os.str());
}

// True when the raw column bytes must be sent as a hex literal instead of an
// escaped string. Numeric/temporal columns also carry the binary charset (63)
// but are fine as normal string literals; only string/blob/bit types need the
// byte-exact hex form.
bool is_binary_column(const ColumnDef& c) {
  const bool binary_charset = c.charset == 63;
  const bool binary_flag = (c.flags & 128u) != 0;  // BINARY_FLAG
  if (!binary_charset && !binary_flag) return false;
  switch (c.type) {
    case 249:  // TINY_BLOB
    case 250:  // MEDIUM_BLOB
    case 251:  // LONG_BLOB
    case 252:  // BLOB
    case 253:  // VAR_STRING
    case 254:  // STRING
    case 16:   // BIT
      return true;
    default:
      return false;
  }
}

std::string hex_literal(const std::string& bytes) {
  static const char* kHex = "0123456789ABCDEF";
  std::string out = "X'";
  out.reserve(bytes.size() * 2 + 3);
  for (unsigned char c : bytes) {
    out.push_back(kHex[c >> 4]);
    out.push_back(kHex[c & 0x0f]);
  }
  out.push_back('\'');
  return out;
}

// Formats one cell as a SQL literal on the replica connection. NULL stays
// NULL; binary-ish columns use X'..' so arbitrary bytes round-trip exactly;
// everything else is escaped with mysql_real_escape_string.
std::string cell_literal(const Cell& cell,
                         const std::vector<ColumnDef>& columns, std::size_t col,
                         UpstreamConnection& replica) {
  if (cell.is_null) return "NULL";
  if (col < columns.size() && is_binary_column(columns[col])) {
    return hex_literal(cell.value);
  }
  return "'" + replica.escape_string(cell.value) + "'";
}

struct ResyncEntry {
  std::string table;
  bool ok = false;
  uint64_t rows_copied = 0;
  bool has_compare = false;
  CompareEntry compare;
  std::string error;
};

ResyncEntry resync_table(UpstreamConnection& primary,
                         UpstreamConnection& replica, const Config& cfg,
                         const std::string& table) {
  ResyncEntry entry;
  entry.table = table;
  const std::string sdb = source_db(cfg);
  const std::string ddb = dest_db(cfg);
  const std::string quoted = quote_ident(table);
  std::string err;

  // 1. Read the authoritative DDL and rows from the primary. Nothing below
  // writes to the primary connection.
  QueryResult show;
  if (!run_sql(primary, "SHOW CREATE TABLE " + quoted, sdb, &show, &err)) {
    entry.error = "primary SHOW CREATE TABLE failed: " + err;
    return entry;
  }
  if (show.rows.empty() || show.rows[0].cells.size() < 2 ||
      show.rows[0].cells[1].is_null || show.rows[0].cells[1].value.empty()) {
    entry.error = "primary SHOW CREATE TABLE returned no DDL";
    return entry;
  }
  const std::string create_sql = show.rows[0].cells[1].value;

  QueryResult data;
  if (!run_sql(primary, "SELECT * FROM " + quoted, sdb, &data, &err)) {
    entry.error = "primary SELECT failed: " + err;
    return entry;
  }

  // 2. Recreate the table on the replica with foreign key checks suspended so
  // drop/create order across tables does not matter.
  bool fk_disabled = false;
  auto restore_fk = [&]() {
    if (!fk_disabled) return;
    std::string restore_err;
    if (!run_sql(replica, "SET FOREIGN_KEY_CHECKS=1", ddb, nullptr,
                 &restore_err)) {
      if (entry.error.empty()) {
        entry.error = "restore FOREIGN_KEY_CHECKS failed: " + restore_err;
      }
    }
    fk_disabled = false;
  };
  auto rollback = [&]() {
    std::string rollback_err;
    run_sql(replica, "ROLLBACK", ddb, nullptr, &rollback_err);
  };

  if (!run_sql(replica, "SET FOREIGN_KEY_CHECKS=0", ddb, nullptr, &err)) {
    entry.error = "replica SET FOREIGN_KEY_CHECKS=0 failed: " + err;
    return entry;
  }
  fk_disabled = true;
  if (!run_sql(replica, "DROP TABLE IF EXISTS " + quoted, ddb, nullptr,
               &err)) {
    entry.error = "replica DROP TABLE failed: " + err;
    restore_fk();
    return entry;
  }
  if (!run_sql(replica, create_sql, ddb, nullptr, &err)) {
    entry.error = "replica CREATE TABLE failed: " + err;
    restore_fk();
    return entry;
  }
  if (!run_sql(replica, "START TRANSACTION", ddb, nullptr, &err)) {
    entry.error = "replica START TRANSACTION failed: " + err;
    restore_fk();
    return entry;
  }

  // 3. Insert rows in bounded batches. Each batch is one multi-row INSERT.
  const std::size_t kBatchRows = 200;
  uint64_t copied = 0;
  const std::size_t ncols = data.columns.size();
  for (std::size_t start = 0; start < data.rows.size();
       start += kBatchRows) {
    const std::size_t end =
        std::min(data.rows.size(), start + kBatchRows);
    std::string sql = "INSERT INTO " + quoted + " VALUES ";
    for (std::size_t r = start; r < end; ++r) {
      if (r != start) sql += ",";
      sql += "(";
      const Row& row = data.rows[r];
      for (std::size_t c = 0; c < ncols; ++c) {
        if (c) sql += ",";
        if (c < row.cells.size()) {
          sql += cell_literal(row.cells[c], data.columns, c, replica);
        } else {
          sql += "NULL";
        }
      }
      sql += ")";
    }
    if (!run_sql(replica, sql, ddb, nullptr, &err)) {
      rollback();
      restore_fk();
      entry.error = "replica INSERT failed: " + err;
      return entry;
    }
    copied += end - start;
  }
  if (!run_sql(replica, "COMMIT", ddb, nullptr, &err)) {
    rollback();
    restore_fk();
    entry.error = "replica COMMIT failed: " + err;
    return entry;
  }
  entry.rows_copied = copied;
  restore_fk();

  // 4. Re-compare against the primary and report the result.
  entry.compare = compare_table(primary, replica, cfg, table, true);
  entry.has_compare = true;
  entry.ok = entry.error.empty() && entry.compare.error.empty() &&
             entry.compare.equal;
  if (!entry.ok && entry.error.empty()) {
    entry.error = entry.compare.error.empty()
                      ? std::string("post-resync compare reports a difference")
                      : entry.compare.error;
  }
  return entry;
}

std::string resync_entry_json(const ResyncEntry& e) {
  std::ostringstream os;
  os << "{\"table\":" << json_quote(e.table)
     << ",\"ok\":" << (e.ok ? "true" : "false")
     << ",\"rows_copied\":" << e.rows_copied
     << ",\"compare\":"
     << (e.has_compare ? compare_entry_json(e.compare) : std::string("null"))
     << ",\"error\":" << nullable(e.error) << "}";
  return os.str();
}

}  // namespace

bool replica_same_target(const Config& cfg) {
  if (cfg.primary.host != cfg.mirror.host) return false;
  if (cfg.primary.port != cfg.mirror.port) return false;
  const std::string pdb =
      cfg.primary.db.empty() ? cfg.target_db : cfg.primary.db;
  const std::string mdb =
      cfg.mirror.db.empty() ? cfg.target_db : cfg.mirror.db;
  return pdb == mdb;
}

int replica_handle_tables(const Config& cfg, std::string* body) {
  std::lock_guard<std::mutex> lock(g_replica_ops_mu);
  UpstreamConnection primary;
  UpstreamConnection replica;
  std::string err;
  if (!connect_primary(cfg, &primary, &err) ||
      !connect_replica(cfg, &replica, &err)) {
    *body = "{\"ok\":false,\"error\":" + json_quote(err) + "}";
    return 500;
  }
  std::vector<std::string> ptables;
  if (!fetch_tables(primary, source_db(cfg), &ptables, &err)) {
    *body = "{\"ok\":false,\"error\":" +
            json_quote("primary SHOW TABLES failed: " + err) + "}";
    return 500;
  }
  std::vector<std::string> rtables;
  if (!fetch_tables(replica, dest_db(cfg), &rtables, &err)) {
    *body = "{\"ok\":false,\"error\":" +
            json_quote("replica SHOW TABLES failed: " + err) + "}";
    return 500;
  }
  std::ostringstream os;
  os << "{\"ok\":true,\"tables\":[";
  for (std::size_t i = 0; i < ptables.size(); ++i) {
    if (i) os << ",";
    os << "{\"name\":" << json_quote(ptables[i])
       << ",\"primary\":true"
       << ",\"replica\":" << (contains(rtables, ptables[i]) ? "true" : "false")
       << "}";
  }
  os << "]}";
  *body = os.str();
  return 200;
}

int replica_handle_recompare(const Config& cfg, DiffLogger* logger,
                             const std::string& requested_table,
                             std::string* body) {
  return replica_handle_recompare_ex(cfg, logger, requested_table, body,
                                     nullptr);
}

int replica_handle_recompare_ex(const Config& cfg, DiffLogger* logger,
                                const std::string& requested_table,
                                std::string* body,
                                const ReplicaCompareControl* control) {
  std::lock_guard<std::mutex> lock(g_replica_ops_mu);
  UpstreamConnection primary;
  UpstreamConnection replica;
  std::string err;
  if (!connect_primary(cfg, &primary, &err)) {
    *body = "{\"ok\":false,\"error\":" + json_quote(err) + "}";
    return 500;
  }
  std::vector<std::string> ptables;
  if (!fetch_tables(primary, source_db(cfg), &ptables, &err)) {
    *body = "{\"ok\":false,\"error\":" +
            json_quote("primary SHOW TABLES failed: " + err) + "}";
    return 500;
  }
  bool replica_connected = connect_replica(cfg, &replica, &err);
  std::vector<std::string> rtables;
  if (replica_connected &&
      !fetch_tables(replica, dest_db(cfg), &rtables, &err)) {
    replica_connected = false;
  }

  std::vector<std::string> targets;
  if (!requested_table.empty()) {
    if (!contains(ptables, requested_table)) {
      CompareEntry e;
      e.table = requested_table;
      e.primary_exists = false;
      e.error = "table not found on primary";
      audit(logger, "recompare", requested_table, 0, "error", e.error);
      *body = "{\"ok\":true,\"tables\":[" + compare_entry_json(e) + "]}";
      return 200;
    }
    targets.push_back(requested_table);
  } else {
    targets = ptables;
  }

  const int total = static_cast<int>(targets.size());
  if (control && control->on_progress) {
    control->on_progress("start", 0, total, "", "");
  }
  std::ostringstream os;
  os << "{\"ok\":true,\"tables\":[";
  bool first = true;
  int done = 0;
  bool cancelled = false;
  for (const std::string& table : targets) {
    if (control && control->cancelled && control->cancelled->load()) {
      cancelled = true;
      break;
    }
    if (control && control->paused) {
      while (control->paused->load() &&
             !(control->cancelled && control->cancelled->load())) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
      if (control->cancelled && control->cancelled->load()) {
        cancelled = true;
        break;
      }
    }
    if (control && control->on_progress) {
      control->on_progress("table_start", done, total, table, "");
    }
    CompareEntry e;
    if (!replica_connected) {
      e.table = table;
      e.error = "replica connect failed: " + err;
      audit(logger, "recompare", table, 0, "error", e.error);
    } else {
      e = compare_table(primary, replica, cfg, table,
                        contains(rtables, table));
      const std::string result = !e.error.empty()
                                     ? "error"
                                     : (e.equal ? "equal" : "different");
      audit(logger, "recompare", table, e.primary_rows, result, e.error);
    }
    if (!first) os << ",";
    first = false;
    const std::string entry = compare_entry_json(e);
    os << entry;
    ++done;
    if (control && control->on_progress) {
      control->on_progress("table_done", done, total, table, entry);
    }
  }
  os << "]}";
  if (cancelled) {
    std::string out = os.str();
    out.replace(0, std::string("{\"ok\":true").size(), "{\"ok\":false");
    out.insert(out.size() - 1, ",\"cancelled\":true");
    *body = out;
    if (control && control->on_progress) {
      control->on_progress("cancelled", done, total, "", "");
    }
    return 200;
  }
  *body = os.str();
  if (control && control->on_progress) {
    control->on_progress("done", done, total, "", "");
  }
  return 200;
}

int replica_handle_resync(const Config& cfg, DiffLogger* logger,
                          const std::string& table, bool all,
                          std::string* body) {
  std::lock_guard<std::mutex> lock(g_replica_ops_mu);
  if (replica_same_target(cfg)) {
    const std::string msg =
        "拒绝重新同步：主库和从库指向同一个 host:port 和数据库，"
        "DROP/重建会删除主库数据";
    audit(logger, "resync", all ? "*" : table, 0, "refused",
          "same target primary/replica");
    *body = "{\"ok\":false,\"error\":" + json_quote(msg) + "}";
    return 400;
  }

  std::string err;
  UpstreamConnection primary;
  UpstreamConnection replica;
  if (!connect_primary(cfg, &primary, &err) ||
      !connect_replica(cfg, &replica, &err)) {
    *body = "{\"ok\":false,\"error\":" + json_quote(err) + "}";
    return 500;
  }
  std::vector<std::string> ptables;
  if (!fetch_tables(primary, source_db(cfg), &ptables, &err)) {
    *body = "{\"ok\":false,\"error\":" +
            json_quote("primary SHOW TABLES failed: " + err) + "}";
    return 500;
  }

  std::vector<std::string> targets;
  if (all) {
    targets = ptables;
  } else {
    if (!contains(ptables, table)) {
      // The requested name never reaches any SQL statement: only names from
      // the primary's SHOW TABLES result are ever interpolated.
      audit(logger, "resync", table, 0, "error",
            "table not found on primary");
      *body =
          "{\"ok\":false,\"error\":\"table not found on primary\"}";
      return 400;
    }
    targets.push_back(table);
  }

  std::ostringstream os;
  os << "{\"ok\":true,\"tables\":[";
  bool first = true;
  bool all_ok = true;
  for (const std::string& t : targets) {
    ResyncEntry e = resync_table(primary, replica, cfg, t);
    if (!e.ok) all_ok = false;
    audit(logger, "resync", t, e.rows_copied, e.ok ? "ok" : "error",
          e.error);
    if (!first) os << ",";
    first = false;
    os << resync_entry_json(e);
  }
  os << "]}";
  std::string out = os.str();
  if (!all_ok) {
    // Keep per-table results; flip the top-level flag.
    out.replace(0, std::string("{\"ok\":true").size(), "{\"ok\":false");
  }
  *body = out;
  return 200;
}

}  // namespace mdp
