#include "replica_ops.h"

#include <algorithm>
#include <chrono>
#include <thread>
#include <cerrno>
#include <cstdlib>
#include <map>
#include <mutex>
#include <set>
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

bool fetch_table_types(UpstreamConnection& conn, const std::string& db,
                       std::map<std::string, std::string>* out,
                       std::string* err) {
  out->clear();
  QueryResult r = conn.run_query("SHOW FULL TABLES", db, nullptr);
  if (!r.ok) {
    if (r.error_code == 1049) return true;
    *err = error_text(r);
    return false;
  }
  for (const Row& row : r.rows) {
    if (row.cells.size() < 2 || row.cells[0].is_null) continue;
    const std::string name = row.cells[0].value;
    std::string type = row.cells[1].is_null ? "" : row.cells[1].value;
    for (char& c : type) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    (*out)[name] = type;
  }
  return true;
}

bool is_view_type(const std::string& type) {
  return type.find("VIEW") != std::string::npos;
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
  bool skipped_view = false;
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
     << ",\"skipped_view\":" << (e.skipped_view ? "true" : "false")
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
  bool skipped_view = false;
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
     << ",\"skipped_view\":" << (e.skipped_view ? "true" : "false")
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
  std::map<std::string, std::string> ptypes;
  if (!fetch_table_types(primary, source_db(cfg), &ptypes, &err)) {
    ptypes.clear();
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
    const auto tit = ptypes.find(ptables[i]);
    const std::string ttype = tit == ptypes.end() ? std::string("BASE TABLE") : tit->second;
    os << "{\"name\":" << json_quote(ptables[i])
       << ",\"primary\":true"
       << ",\"replica\":" << (contains(rtables, ptables[i]) ? "true" : "false")
       << ",\"type\":" << json_quote(ttype)
       << ",\"view\":" << (is_view_type(ttype) ? "true" : "false")
       << "}";
  }
  os << "]}";
  *body = os.str();
  return 200;
}

int replica_handle_recompare(const Config& cfg, DiffLogger* logger,
                             const std::string& requested_table,
                             std::string* body) {
  std::vector<std::string> tables;
  if (!requested_table.empty()) tables.push_back(requested_table);
  return replica_handle_recompare_tables_ex(cfg, logger, tables, body, nullptr);
}

int replica_handle_recompare_ex(const Config& cfg, DiffLogger* logger,
                                const std::string& requested_table,
                                std::string* body,
                                const ReplicaCompareControl* control) {
  std::vector<std::string> tables;
  if (!requested_table.empty()) tables.push_back(requested_table);
  return replica_handle_recompare_tables_ex(cfg, logger, tables, body, control);
}

int replica_handle_recompare_tables_ex(const Config& cfg, DiffLogger* logger,
                                       const std::vector<std::string>& requested_tables,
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
  std::map<std::string, std::string> ptypes;
  if (!fetch_table_types(primary, source_db(cfg), &ptypes, &err)) {
    ptypes.clear();
  }
  bool replica_connected = connect_replica(cfg, &replica, &err);
  std::vector<std::string> rtables;
  if (replica_connected &&
      !fetch_tables(replica, dest_db(cfg), &rtables, &err)) {
    replica_connected = false;
  }

  std::vector<std::string> targets;
  if (!requested_tables.empty()) {
    for (const std::string& requested_table : requested_tables) {
      if (!contains(ptables, requested_table)) {
        if (requested_tables.size() == 1) {
          CompareEntry e;
          e.table = requested_table;
          e.primary_exists = false;
          e.error = "table not found on primary";
          audit(logger, "recompare", requested_table, 0, "error", e.error);
          *body = "{\"ok\":true,\"tables\":[" + compare_entry_json(e) + "]}";
          return 200;
        }
        *body = "{\"ok\":false,\"error\":" +
                json_quote("table not found on primary: " + requested_table) + "}";
        return 400;
      }
      targets.push_back(requested_table);
    }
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
    const auto ttype_it = ptypes.find(table);
    if (ttype_it != ptypes.end() && is_view_type(ttype_it->second)) {
      // Views are skipped entirely: no view-definition SQL, no row reads and
      // no view data comparison.
      e.table = table;
      e.primary_exists = true;
      e.replica_exists = contains(rtables, table);
      e.equal = true;
      e.rows_equal = true;
      e.skipped_view = true;
      audit(logger, "recompare", table, 0, "skipped_view", "view skipped");
    } else if (!replica_connected) {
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

namespace {

std::string normalize_ddl(std::string ddl) {
  // AUTO_INCREMENT=N is a storage detail, not a schema difference.
  std::size_t pos = 0;
  while ((pos = ddl.find(" AUTO_INCREMENT=", pos)) != std::string::npos) {
    std::size_t end = pos + 1;
    while (end < ddl.size() && ddl[end] != ' ' && ddl[end] != '\n' &&
           ddl[end] != '\r') {
      ++end;
    }
    ddl.erase(pos, end - pos);
  }
  std::string out;
  out.reserve(ddl.size());
  bool space = false;
  for (char c : ddl) {
    if (c == '\r') continue;
    if (c == ' ' || c == '\t' || c == '\n') {
      if (!space) out.push_back(' ');
      space = true;
    } else {
      out.push_back(c);
      space = false;
    }
  }
  return out;
}

bool fetch_create_table(UpstreamConnection& conn, const std::string& db,
                        const std::string& table, std::string* ddl,
                        uint16_t* error_code, std::string* err) {
  QueryResult r = conn.run_query("SHOW CREATE TABLE " + quote_ident(table),
                                 db, nullptr);
  if (!r.ok) {
    if (error_code) *error_code = r.error_code;
    if (err) *err = error_text(r);
    return false;
  }
  if (r.rows.empty() || r.rows[0].cells.size() < 2 ||
      r.rows[0].cells[1].is_null) {
    if (error_code) *error_code = 0;
    if (err) *err = "SHOW CREATE TABLE returned no DDL";
    return false;
  }
  *ddl = r.rows[0].cells[1].value;
  return true;
}

std::string schema_signature(UpstreamConnection& conn, const std::string& db,
                             const std::string& table, std::string* err) {
  std::ostringstream os;
  QueryResult cols = conn.run_query("SHOW COLUMNS FROM " + quote_ident(table),
                                    db, nullptr);
  if (!cols.ok) { *err = error_text(cols); return ""; }
  for (const Row& row : cols.rows) {
    for (const Cell& c : row.cells) {
      if (c.is_null) os << "NULL";
      else os << c.value;
      os << "\x1f";
    }
    os << "\x1e";
  }
  QueryResult idx = conn.run_query("SHOW INDEX FROM " + quote_ident(table),
                                   db, nullptr);
  if (!idx.ok) { *err = error_text(idx); return ""; }
  std::vector<std::string> lines;
  for (const Row& row : idx.rows) {
    std::string line;
    for (const Cell& c : row.cells) {
      if (c.is_null) line += "NULL";
      else line += c.value;
      line += "\x1f";
    }
    lines.push_back(line);
  }
  std::sort(lines.begin(), lines.end());
  for (const std::string& line : lines) os << line << "\x1e";
  return os.str();
}

bool fetch_primary_key_columns(UpstreamConnection& conn, const std::string& db,
                               const std::string& table,
                               std::vector<std::string>* keys,
                               std::string* err) {
  keys->clear();
  QueryResult r = conn.run_query(
      "SHOW KEYS FROM " + quote_ident(table) + " WHERE Key_name='PRIMARY'", db,
      nullptr);
  if (!r.ok) { *err = error_text(r); return false; }
  int col_idx = -1;
  for (std::size_t i = 0; i < r.columns.size(); ++i) {
    if (r.columns[i].name == "Column_name") col_idx = static_cast<int>(i);
  }
  if (col_idx < 0) {
    for (const Row& row : r.rows) {
      if (row.cells.size() > 4 && !row.cells[4].is_null)
        keys->push_back(row.cells[4].value);
    }
    return true;
  }
  for (const Row& row : r.rows) {
    if (static_cast<std::size_t>(col_idx) < row.cells.size() &&
        !row.cells[col_idx].is_null) {
      keys->push_back(row.cells[col_idx].value);
    }
  }
  return true;
}

std::string row_key(const Row& row, const std::vector<std::size_t>& idx) {
  std::string key;
  for (std::size_t i : idx) {
    if (i >= row.cells.size() || row.cells[i].is_null) {
      key += "N;";
    } else {
      key += "V";
      key += std::to_string(row.cells[i].value.size());
      key += ":";
      key += row.cells[i].value;
      key += ";";
    }
  }
  return key;
}

std::string sql_literal(UpstreamConnection& dst, const Cell& c) {
  if (c.is_null) return "NULL";
  return "'" + dst.escape_string(c.value) + "'";
}

std::string diff_entry_json(const std::string& table, const std::string& action,
                            uint64_t inserted, uint64_t updated,
                            uint64_t deleted, bool structure_changed,
                            const std::string& error) {
  std::ostringstream os;
  os << "{\"table\":" << json_quote(table) << ",\"action\":" << json_quote(action)
     << ",\"inserted\":" << inserted << ",\"updated\":" << updated
     << ",\"deleted\":" << deleted
     << ",\"structure_changed\":" << (structure_changed ? "true" : "false")
     << ",\"ok\":" << (error.empty() ? "true" : "false")
     << ",\"error\":" << nullable(error) << "}";
  return os.str();
}

bool exec_sql(UpstreamConnection& conn, const std::string& sql,
              const std::string& db, std::string* err) {
  QueryResult r = conn.run_query(sql, db, nullptr);
  if (!r.ok) {
    *err = error_text(r);
    return false;
  }
  return true;
}

bool copy_rows_all(UpstreamConnection& primary, UpstreamConnection& replica,
                   const std::string& sdb, const std::string& ddb,
                   const std::string& table, uint64_t* copied,
                   std::string* err) {
  QueryResult rows = primary.run_query("SELECT * FROM " + quote_ident(table),
                                       sdb, nullptr);
  if (!rows.ok) { *err = "primary SELECT failed: " + error_text(rows); return false; }
  if (rows.rows.empty()) { *copied = 0; return true; }
  std::vector<std::string> cols;
  for (const ColumnDef& c : rows.columns) cols.push_back(c.name);
  if (cols.empty()) { *err = "SELECT returned no columns"; return false; }
  std::string col_list;
  for (std::size_t i = 0; i < cols.size(); ++i) {
    if (i) col_list += ",";
    col_list += quote_ident(cols[i]);
  }
  const std::string prefix = "INSERT INTO " + quote_ident(ddb) + "." +
                             quote_ident(table) + " (" + col_list + ") VALUES (";
  if (!exec_sql(replica, "BEGIN", ddb, err)) return false;
  uint64_t n = 0;
  for (const Row& row : rows.rows) {
    std::string sql = prefix;
    for (std::size_t i = 0; i < cols.size(); ++i) {
      if (i) sql += ",";
      const Cell empty;
      sql += sql_literal(replica, i < row.cells.size() ? row.cells[i] : empty);
    }
    sql += ")";
    if (!exec_sql(replica, sql, ddb, err)) {
      std::string ignored;
      exec_sql(replica, "ROLLBACK", ddb, &ignored);
      return false;
    }
    ++n;
    if (n % 200 == 0) {
      if (!exec_sql(replica, "COMMIT", ddb, err)) return false;
      if (!exec_sql(replica, "BEGIN", ddb, err)) return false;
    }
  }
  if (!exec_sql(replica, "COMMIT", ddb, err)) return false;
  *copied = n;
  return true;
}

bool sync_rows_diff(UpstreamConnection& primary, UpstreamConnection& replica,
                    const std::string& sdb, const std::string& ddb,
                    const std::string& table, uint64_t* inserted,
                    uint64_t* updated, uint64_t* deleted, std::string* err) {
  *inserted = *updated = *deleted = 0;
  QueryResult cols_q = primary.run_query("SHOW COLUMNS FROM " + quote_ident(table),
                                         sdb, nullptr);
  if (!cols_q.ok) { *err = error_text(cols_q); return false; }
  std::vector<std::string> cols;
  for (const Row& row : cols_q.rows) {
    if (!row.cells.empty() && !row.cells[0].is_null) cols.push_back(row.cells[0].value);
  }
  if (cols.empty()) { *err = "table has no columns"; return false; }
  std::vector<std::string> keys;
  if (!fetch_primary_key_columns(primary, sdb, table, &keys, err)) return false;
  QueryResult prows = primary.run_query("SELECT * FROM " + quote_ident(table), sdb, nullptr);
  if (!prows.ok) { *err = "primary SELECT failed: " + error_text(prows); return false; }
  QueryResult rrows = replica.run_query("SELECT * FROM " + quote_ident(table), ddb, nullptr);
  if (!rrows.ok) { *err = "replica SELECT failed: " + error_text(rrows); return false; }

  std::string col_list;
  for (std::size_t i = 0; i < cols.size(); ++i) {
    if (i) col_list += ",";
    col_list += quote_ident(cols[i]);
  }
  const std::string qualified = quote_ident(ddb) + "." + quote_ident(table);
  if (keys.empty()) {
    // No primary key: compare whole rows; replace all rows without dropping
    // the table when any row differs.
    std::vector<std::string> ps, rs;
    for (const Row& r : prows.rows) {
      std::string sig;
      for (const Cell& c : r.cells) {
        sig += c.is_null ? "N;" : ("V" + std::to_string(c.value.size()) + ":" + c.value + ";");
      }
      ps.push_back(sig);
    }
    for (const Row& r : rrows.rows) {
      std::string sig;
      for (const Cell& c : r.cells) {
        sig += c.is_null ? "N;" : ("V" + std::to_string(c.value.size()) + ":" + c.value + ";");
      }
      rs.push_back(sig);
    }
    std::sort(ps.begin(), ps.end());
    std::sort(rs.begin(), rs.end());
    if (ps == rs) return true;
    if (!exec_sql(replica, "BEGIN", ddb, err)) return false;
    if (!exec_sql(replica, "DELETE FROM " + qualified, ddb, err)) {
      std::string ignored; exec_sql(replica, "ROLLBACK", ddb, &ignored); return false;
    }
    const std::string prefix = "INSERT INTO " + qualified + " (" + col_list + ") VALUES (";
    for (const Row& row : prows.rows) {
      std::string sql = prefix;
      for (std::size_t i = 0; i < cols.size(); ++i) {
        if (i) sql += ",";
        const Cell empty;
        sql += sql_literal(replica, i < row.cells.size() ? row.cells[i] : empty);
      }
      sql += ")";
      if (!exec_sql(replica, sql, ddb, err)) {
        std::string ignored; exec_sql(replica, "ROLLBACK", ddb, &ignored); return false;
      }
    }
    if (!exec_sql(replica, "COMMIT", ddb, err)) return false;
    *deleted = rrows.rows.size();
    *inserted = prows.rows.size();
    return true;
  }

  std::vector<std::size_t> key_idx;
  for (const std::string& k : keys) {
    std::size_t idx = cols.size();
    for (std::size_t i = 0; i < cols.size(); ++i) if (cols[i] == k) { idx = i; break; }
    if (idx == cols.size()) { *err = "primary key column not found: " + k; return false; }
    key_idx.push_back(idx);
  }
  std::map<std::string, Row> rmap;
  for (const Row& r : rrows.rows) rmap[row_key(r, key_idx)] = r;
  std::set<std::string> seen;
  std::vector<std::string> stmts;
  for (const Row& r : prows.rows) {
    const std::string k = row_key(r, key_idx);
    seen.insert(k);
    auto it = rmap.find(k);
    if (it == rmap.end()) {
      std::string sql = "INSERT INTO " + qualified + " (" + col_list + ") VALUES (";
      for (std::size_t i = 0; i < cols.size(); ++i) {
        if (i) sql += ",";
        const Cell empty;
        sql += sql_literal(replica, i < r.cells.size() ? r.cells[i] : empty);
      }
      sql += ")";
      stmts.push_back(sql);
      ++(*inserted);
      continue;
    }
    bool same = r.cells.size() == it->second.cells.size();
    if (same) {
      for (std::size_t i = 0; i < r.cells.size(); ++i) {
        if (r.cells[i].is_null != it->second.cells[i].is_null ||
            (!r.cells[i].is_null && r.cells[i].value != it->second.cells[i].value)) {
          same = false; break;
        }
      }
    }
    if (same) continue;
    std::string sql = "UPDATE " + qualified + " SET ";
    bool first = true;
    for (std::size_t i = 0; i < cols.size(); ++i) {
      if (std::find(key_idx.begin(), key_idx.end(), i) != key_idx.end()) continue;
      if (!first) sql += ",";
      first = false;
      const Cell empty;
      sql += quote_ident(cols[i]) + "=" + sql_literal(replica, i < r.cells.size() ? r.cells[i] : empty);
    }
    if (first) continue;
    sql += " WHERE ";
    for (std::size_t j = 0; j < key_idx.size(); ++j) {
      if (j) sql += " AND ";
      const std::size_t i = key_idx[j];
      const Cell empty;
      sql += quote_ident(cols[i]) + "=" + sql_literal(replica, i < r.cells.size() ? r.cells[i] : empty);
    }
    stmts.push_back(sql);
    ++(*updated);
  }
  for (const auto& kv : rmap) {
    if (seen.find(kv.first) != seen.end()) continue;
    const Row& r = kv.second;
    std::string sql = "DELETE FROM " + qualified + " WHERE ";
    for (std::size_t j = 0; j < key_idx.size(); ++j) {
      if (j) sql += " AND ";
      const std::size_t i = key_idx[j];
      const Cell empty;
      sql += quote_ident(cols[i]) + "=" + sql_literal(replica, i < r.cells.size() ? r.cells[i] : empty);
    }
    stmts.push_back(sql);
    ++(*deleted);
  }
  if (stmts.empty()) return true;
  if (!exec_sql(replica, "BEGIN", ddb, err)) return false;
  for (const std::string& sql : stmts) {
    if (!exec_sql(replica, sql, ddb, err)) {
      std::string ignored; exec_sql(replica, "ROLLBACK", ddb, &ignored);
      return false;
    }
  }
  if (!exec_sql(replica, "COMMIT", ddb, err)) return false;
  return true;
}

struct SyncPlan {
  std::string table;
  std::string action = "unchanged";
  bool skipped_view = false;
  bool structure_changed = false;
  uint64_t primary_rows = 0;
  uint64_t replica_rows = 0;
  uint64_t inserted = 0;
  uint64_t updated = 0;
  uint64_t deleted = 0;
  std::vector<std::string> statements;
  std::string error;
};

std::string qualified_table(const Config& cfg, const std::string& table) {
  return quote_ident(dest_db(cfg)) + "." + quote_ident(table);
}

std::string make_insert_sql(UpstreamConnection& replica,
                            const std::string& qualified,
                            const std::vector<std::string>& cols,
                            const Row& row) {
  std::string sql = "INSERT INTO " + qualified + " (";
  for (std::size_t i = 0; i < cols.size(); ++i) {
    if (i) sql += ",";
    sql += quote_ident(cols[i]);
  }
  sql += ") VALUES (";
  for (std::size_t i = 0; i < cols.size(); ++i) {
    if (i) sql += ",";
    const Cell empty;
    sql += sql_literal(replica, i < row.cells.size() ? row.cells[i] : empty);
  }
  sql += ")";
  return sql;
}

SyncPlan build_sync_plan(UpstreamConnection& primary,
                         UpstreamConnection& replica, const Config& cfg,
                         const std::string& table, bool collect_sql) {
  SyncPlan plan;
  plan.table = table;
  const std::string sdb = source_db(cfg);
  const std::string ddb = dest_db(cfg);
  const std::string qualified = qualified_table(cfg, table);
  std::string err;

  std::string pddl;
  if (!fetch_create_table(primary, sdb, table, &pddl, nullptr, &err)) {
    plan.error = "primary SHOW CREATE TABLE failed: " + err;
    return plan;
  }

  std::string rddl;
  uint16_t rcode = 0;
  std::string rerr;
  bool has_replica = fetch_create_table(replica, ddb, table, &rddl, &rcode, &rerr);
  if (!has_replica) {
    if (rcode == 1146 || rerr.find("1146") != std::string::npos) {
      rerr.clear();
    } else {
      plan.error = "replica SHOW CREATE TABLE failed: " + rerr;
      return plan;
    }
  }

  QueryResult cols_q = primary.run_query("SHOW COLUMNS FROM " + quote_ident(table),
                                         sdb, nullptr);
  if (!cols_q.ok) {
    plan.error = "primary SHOW COLUMNS failed: " + error_text(cols_q);
    return plan;
  }
  std::vector<std::string> cols;
  for (const Row& row : cols_q.rows) {
    if (!row.cells.empty() && !row.cells[0].is_null)
      cols.push_back(row.cells[0].value);
  }
  if (cols.empty()) {
    plan.error = "table has no columns";
    return plan;
  }

  bool structure_same = false;
  if (has_replica) {
    std::string serr;
    const std::string p_sig = schema_signature(primary, sdb, table, &serr);
    const std::string r_sig = schema_signature(replica, ddb, table, &serr);
    structure_same = !p_sig.empty() && p_sig == r_sig;
  }
  QueryResult pcount;
  if (fetch_count(primary, sdb, table, &plan.primary_rows, &err)) {
    // count fetched
  } else {
    plan.error = "primary: " + err;
    return plan;
  }
  if (has_replica) {
    uint64_t n = 0;
    if (fetch_count(replica, ddb, table, &n, &err)) plan.replica_rows = n;
  }

  if (!has_replica || !structure_same) {
    plan.structure_changed = has_replica;
    plan.action = has_replica ? "structure_recreated" : "created";
    QueryResult prows;
    if (!run_sql(primary, "SELECT * FROM " + quote_ident(table), sdb, &prows,
                 &err)) {
      plan.error = "primary SELECT failed: " + err;
      return plan;
    }
    plan.primary_rows = prows.rows.size();
    plan.inserted = prows.rows.size();
    if (collect_sql) {
      if (has_replica) plan.statements.push_back("DROP TABLE IF EXISTS " + qualified);
      plan.statements.push_back(pddl);
      for (const Row& row : prows.rows) {
        plan.statements.push_back(make_insert_sql(replica, qualified, cols, row));
      }
    }
    return plan;
  }

  QueryResult prows;
  QueryResult rrows;
  if (!run_sql(primary, "SELECT * FROM " + quote_ident(table), sdb, &prows,
               &err)) {
    plan.error = "primary SELECT failed: " + err;
    return plan;
  }
  if (!run_sql(replica, "SELECT * FROM " + quote_ident(table), ddb, &rrows,
               &err)) {
    plan.error = "replica SELECT failed: " + err;
    return plan;
  }
  plan.primary_rows = prows.rows.size();
  plan.replica_rows = rrows.rows.size();
  std::vector<std::string> ps;
  std::vector<std::string> rs;
  for (const Row& r : prows.rows) ps.push_back(row_signature(r));
  for (const Row& r : rrows.rows) rs.push_back(row_signature(r));
  std::sort(ps.begin(), ps.end());
  std::sort(rs.begin(), rs.end());
  if (ps == rs) return plan;

  std::vector<std::string> keys;
  if (!fetch_primary_key_columns(primary, sdb, table, &keys, &err)) {
    plan.error = "primary key lookup failed: " + err;
    return plan;
  }
  if (keys.empty()) {
    plan.inserted = prows.rows.size();
    plan.deleted = rrows.rows.size();
    plan.action = "rows_synced";
    if (collect_sql) {
      plan.statements.push_back("DELETE FROM " + qualified);
      for (const Row& row : prows.rows) {
        plan.statements.push_back(make_insert_sql(replica, qualified, cols, row));
      }
    }
    return plan;
  }
  std::vector<std::size_t> key_idx;
  for (const std::string& k : keys) {
    std::size_t idx = cols.size();
    for (std::size_t i = 0; i < cols.size(); ++i) {
      if (cols[i] == k) { idx = i; break; }
    }
    if (idx == cols.size()) {
      plan.error = "primary key column not found: " + k;
      return plan;
    }
    key_idx.push_back(idx);
  }
  std::map<std::string, Row> rmap;
  for (const Row& r : rrows.rows) rmap[row_key(r, key_idx)] = r;
  std::set<std::string> seen;
  for (const Row& r : prows.rows) {
    const std::string k = row_key(r, key_idx);
    seen.insert(k);
    auto it = rmap.find(k);
    if (it == rmap.end()) {
      plan.statements.push_back(make_insert_sql(replica, qualified, cols, r));
      ++plan.inserted;
      continue;
    }
    bool same = r.cells.size() == it->second.cells.size();
    if (same) {
      for (std::size_t i = 0; i < r.cells.size(); ++i) {
        if (r.cells[i].is_null != it->second.cells[i].is_null ||
            (!r.cells[i].is_null && r.cells[i].value != it->second.cells[i].value)) {
          same = false;
          break;
        }
      }
    }
    if (same) continue;
    // A primary row exists but differs; treat as update with key predicate.
    std::string sql = "UPDATE " + qualified + " SET ";
    bool first = true;
    for (std::size_t i = 0; i < cols.size(); ++i) {
      if (std::find(key_idx.begin(), key_idx.end(), i) != key_idx.end()) continue;
      if (!first) sql += ",";
      first = false;
      const Cell empty;
      sql += quote_ident(cols[i]) + "=" +
             sql_literal(replica, i < r.cells.size() ? r.cells[i] : empty);
    }
    if (first) continue;
    sql += " WHERE ";
    for (std::size_t j = 0; j < key_idx.size(); ++j) {
      if (j) sql += " AND ";
      const std::size_t i = key_idx[j];
      const Cell empty;
      sql += quote_ident(cols[i]) + "=" +
             sql_literal(replica, i < r.cells.size() ? r.cells[i] : empty);
    }
    plan.statements.push_back(sql);
    ++plan.updated;
  }
  for (const auto& kv : rmap) {
    if (seen.find(kv.first) != seen.end()) continue;
    const Row& r = kv.second;
    std::string sql = "DELETE FROM " + qualified + " WHERE ";
    for (std::size_t j = 0; j < key_idx.size(); ++j) {
      if (j) sql += " AND ";
      const std::size_t i = key_idx[j];
      const Cell empty;
      sql += quote_ident(cols[i]) + "=" +
             sql_literal(replica, i < r.cells.size() ? r.cells[i] : empty);
    }
    plan.statements.push_back(sql);
    ++plan.deleted;
  }
  plan.action = "rows_synced";
  return plan;
}

std::string sync_plan_json(const SyncPlan& p, std::size_t max_statements) {
  std::ostringstream os;
  os << "{\"table\":" << json_quote(p.table)
     << ",\"action\":" << json_quote(p.action)
     << ",\"skipped_view\":" << (p.skipped_view ? "true" : "false")
     << ",\"structure_changed\":" << (p.structure_changed ? "true" : "false")
     << ",\"primary_rows\":" << p.primary_rows
     << ",\"replica_rows\":" << p.replica_rows
     << ",\"inserted\":" << p.inserted
     << ",\"updated\":" << p.updated
     << ",\"deleted\":" << p.deleted
     << ",\"diff_rows\":" << (p.inserted + p.updated + p.deleted)
     << ",\"sql_count\":" << p.statements.size()
     << ",\"sql\":[";
  const std::size_t n = max_statements == 0
                            ? p.statements.size()
                            : std::min(max_statements, p.statements.size());
  for (std::size_t i = 0; i < n; ++i) {
    if (i) os << ",";
    os << json_quote(p.statements[i]);
  }
  os << "],\"error\":" << (p.error.empty() ? "null" : json_quote(p.error))
     << "}";
  return os.str();
}

}  // namespace

int replica_handle_diffsync(const Config& cfg, DiffLogger* logger,
                            const std::string& requested_table, bool all,
                            std::string* body,
                            const ReplicaCompareControl* control) {
  std::vector<std::string> tables;
  if (!requested_table.empty()) tables.push_back(requested_table);
  return replica_handle_diffsync_tables(cfg, logger, tables, all, body, control);
}

int replica_handle_diffsync_tables(const Config& cfg, DiffLogger* logger,
                                   const std::vector<std::string>& tables,
                                   bool all, std::string* body,
                                   const ReplicaCompareControl* control) {
  std::lock_guard<std::mutex> lock(g_replica_ops_mu);
  if (replica_same_target(cfg)) {
    *body = "{\"ok\":false,\"error\":\"拒绝同步：主库和从库指向同一个 host:port 和数据库\"}";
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
  const std::string sdb = source_db(cfg);
  const std::string ddb = dest_db(cfg);
  std::vector<std::string> ptables;
  if (!fetch_tables(primary, sdb, &ptables, &err)) {
    *body = "{\"ok\":false,\"error\":" +
            json_quote("primary SHOW TABLES failed: " + err) + "}";
    return 500;
  }
  std::map<std::string, std::string> ptypes;
  if (!fetch_table_types(primary, sdb, &ptypes, &err)) ptypes.clear();
  std::vector<std::string> targets;
  if (all || tables.empty()) {
    targets = ptables;
  } else {
    for (const std::string& table : tables) {
      if (!contains(ptables, table)) {
        *body = "{\"ok\":false,\"error\":" +
                json_quote("table not found on primary: " + table) + "}";
        return 400;
      }
      targets.push_back(table);
    }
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
      cancelled = true; break;
    }
    if (control && control->paused) {
      while (control->paused->load() &&
             !(control->cancelled && control->cancelled->load())) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
      if (control->cancelled && control->cancelled->load()) {
        cancelled = true; break;
      }
    }
    if (control && control->on_progress) {
      control->on_progress("table_start", done, total, table, "");
    }
    std::string action = "unchanged";
    uint64_t inserted = 0, updated = 0, deleted = 0;
    bool structure_changed = false;
    std::string terr;
    std::string pddl, rddl;
    uint16_t rcode = 0;
    const auto ttype_it = ptypes.find(table);
    if (ttype_it != ptypes.end() && is_view_type(ttype_it->second)) {
      // Views cannot be written with row DML; they are namespace objects,
      // not synced tables (MySQL error 1288 otherwise).
      action = "skipped_view";
    } else if (!fetch_create_table(primary, sdb, table, &pddl, nullptr, &terr)) {
      action = "error";
    } else {
      bool has_replica = fetch_create_table(replica, ddb, table, &rddl, &rcode, &terr);
      bool structure_same = false;
      if (has_replica) {
        std::string p_sig = schema_signature(primary, sdb, table, &terr);
        std::string r_sig = schema_signature(replica, ddb, table, &terr);
        structure_same = !p_sig.empty() && p_sig == r_sig;
      } else if (rcode == 1146 || err.find("1146") != std::string::npos) {
        has_replica = false;
        terr.clear();
      } else if (rcode != 1146) {
        // Treat a missing-table error as absent; other errors are real.
        if (terr.find("1146") == std::string::npos) {
          action = "error";
        } else {
          terr.clear();
        }
      }
      if (action != "error") {
        if (!has_replica || !structure_same) {
          structure_changed = has_replica;
          action = has_replica ? "structure_recreated" : "created";
          if (has_replica && !exec_sql(replica, "DROP TABLE IF EXISTS " + quote_ident(ddb) + "." + quote_ident(table), ddb, &terr)) {
            action = "error";
          } else if (!exec_sql(replica, pddl, ddb, &terr)) {
            action = "error";
          } else if (!copy_rows_all(primary, replica, sdb, ddb, table, &inserted, &terr)) {
            action = "error";
          }
        } else {
          if (!sync_rows_diff(primary, replica, sdb, ddb, table, &inserted, &updated, &deleted, &terr)) {
            action = "error";
          } else if (inserted == 0 && updated == 0 && deleted == 0) {
            action = "unchanged";
          } else {
            action = "rows_synced";
          }
        }
      }
    }
    audit(logger, "diffsync", table, inserted + updated + deleted,
          action, terr);
    if (!first) os << ",";
    first = false;
    const std::string entry = diff_entry_json(table, action, inserted, updated,
                                              deleted, structure_changed, terr);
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

int replica_handle_table_detail(const Config& cfg, const std::string& table,
                                std::string* body) {
  if (table.empty()) {
    *body = "{\"ok\":false,\"error\":\"table 不能为空\"}";
    return 400;
  }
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
  if (!contains(ptables, table)) {
    *body = "{\"ok\":false,\"error\":\"table not found on primary\"}";
    return 404;
  }
  std::map<std::string, std::string> ptypes;
  fetch_table_types(primary, source_db(cfg), &ptypes, &err);
  SyncPlan plan;
  plan.table = table;
  auto tit = ptypes.find(table);
  if (tit != ptypes.end() && is_view_type(tit->second)) {
    plan.skipped_view = true;
    plan.action = "skipped_view";
  } else {
    if (!connect_replica(cfg, &replica, &err)) {
      *body = "{\"ok\":false,\"error\":" + json_quote(err) + "}";
      return 500;
    }
    plan = build_sync_plan(primary, replica, cfg, table, true);
  }
  if (!plan.error.empty()) {
    *body = "{\"ok\":false,\"table\":" + json_quote(table) +
            ",\"error\":" + json_quote(plan.error) +
            ",\"detail\":" + sync_plan_json(plan, 200) + "}";
    return 200;
  }
  *body = "{\"ok\":true,\"detail\":" + sync_plan_json(plan, 200) + "}";
  return 200;
}

int replica_handle_export_sql(const Config& cfg,
                              const std::vector<std::string>& tables, bool all,
                              std::string* body) {
  std::lock_guard<std::mutex> lock(g_replica_ops_mu);
  UpstreamConnection primary;
  UpstreamConnection replica;
  std::string err;
  if (!connect_primary(cfg, &primary, &err) ||
      !connect_replica(cfg, &replica, &err)) {
    *body = "{\"ok\":false,\"error\":" + json_quote(err) + "}";
    return 500;
  }
  const std::string sdb = source_db(cfg);
  std::vector<std::string> ptables;
  if (!fetch_tables(primary, sdb, &ptables, &err)) {
    *body = "{\"ok\":false,\"error\":" +
            json_quote("primary SHOW TABLES failed: " + err) + "}";
    return 500;
  }
  std::map<std::string, std::string> ptypes;
  fetch_table_types(primary, sdb, &ptypes, &err);
  std::vector<std::string> targets;
  if (all || tables.empty()) {
    targets = ptables;
  } else {
    for (const std::string& t : tables) {
      if (!contains(ptables, t)) {
        *body = "{\"ok\":false,\"error\":" +
                json_quote("table not found on primary: " + t) + "}";
        return 400;
      }
      targets.push_back(t);
    }
  }
  std::ostringstream script;
  script << "-- uvdbproxy sync SQL generated at " << iso8601_now() << "\n";
  script << "-- primary db: " << sdb << "  replica db: " << dest_db(cfg) << "\n";
  script << "-- tables: " << targets.size() << "\n\n";
  script << "SET FOREIGN_KEY_CHECKS=0;\n\n";
  std::ostringstream summary;
  summary << "[";
  bool first_summary = true;
  uint64_t total_statements = 0;
  bool any_failed = false;
  for (const std::string& table : targets) {
    SyncPlan plan;
    plan.table = table;
    auto tit = ptypes.find(table);
    if (tit != ptypes.end() && is_view_type(tit->second)) {
      plan.skipped_view = true;
      plan.action = "skipped_view";
    } else {
      plan = build_sync_plan(primary, replica, cfg, table, true);
    }
    script << "-- table: " << table << " (action=" << plan.action
           << ", primary_rows=" << plan.primary_rows
           << ", replica_rows=" << plan.replica_rows
           << ", inserted=" << plan.inserted
           << ", updated=" << plan.updated
           << ", deleted=" << plan.deleted << ")\n";
    if (!plan.error.empty()) {
      any_failed = true;
      script << "-- ERROR: " << plan.error << "\n\n";
    } else if (plan.skipped_view) {
      script << "-- VIEW skipped (views are not synced)\n\n";
    } else if (plan.statements.empty()) {
      script << "-- no changes needed\n\n";
    } else {
      for (const std::string& stmt : plan.statements) {
        script << stmt << ";\n";
        ++total_statements;
      }
      script << "\n";
    }
    if (!first_summary) summary << ",";
    first_summary = false;
    summary << sync_plan_json(plan, 0);
  }
  summary << "]";
  script << "SET FOREIGN_KEY_CHECKS=1;\n";
  std::string stamp = iso8601_now();
  for (char& c : stamp) {
    if (c == ':' || c == '-' || c == '.' || c == 'T' || c == 'Z') c = '_';
  }
  std::ostringstream os;
  os << "{\"ok\":" << (any_failed ? "false" : "true")
     << ",\"filename\":" << json_quote("uvdbproxy-sync-" + stamp + ".sql")
     << ",\"statement_count\":" << total_statements
     << ",\"sql\":" << json_quote(script.str())
     << ",\"tables\":" << summary.str() << "}";
  *body = os.str();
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
  std::map<std::string, std::string> ptypes;
  if (!fetch_table_types(primary, source_db(cfg), &ptypes, &err)) ptypes.clear();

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
    ResyncEntry e;
    const auto tit = ptypes.find(t);
    if (tit != ptypes.end() && is_view_type(tit->second)) {
      e.table = t;
      e.ok = true;
      e.skipped_view = true;
      audit(logger, "resync", t, 0, "skipped_view", "view skipped");
    } else {
      e = resync_table(primary, replica, cfg, t);
      if (!e.ok) all_ok = false;
      audit(logger, "resync", t, e.rows_copied, e.ok ? "ok" : "error",
            e.error);
    }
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
