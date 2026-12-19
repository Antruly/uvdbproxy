#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "mysql_proto.h"

namespace mdp {

// How a statement is routed.
enum class StatementKind {
  // Dual-executed: the authority result is returned, the mirror is compared
  // asynchronously (SELECT / SHOW / DESCRIBE / DESC / EXPLAIN / WITH ... SELECT).
  kRead,
  // Executed on MySQL first, mirrored on 从库 synchronously within the
  // write deadline (INSERT / UPDATE / DELETE / REPLACE / DDL / SET / ...).
  kWrite,
  // Commands that only make sense for one side or that this proxy refuses to
  // route generically (COMMIT/ROLLBACK/SET autocommit...). Forwarded to MySQL
  // only and logged, never mirrored.
  kPrimaryOnly,
};

struct ClassifiedStatement {
  StatementKind kind = StatementKind::kPrimaryOnly;
  std::string first_keyword;  // upper-cased leading keyword
  // Why a statement ended up kPrimaryOnly when it is not obviously harmless.
  std::string note;
};

// Whitespace/comment-aware classification. Anything not positively identified
// as a read or a mirrorable write is primary-only -- the safe default for a
// diagnostic proxy.
ClassifiedStatement classify_sql(const std::string& sql);

// Decides whether a statement is scoped to `target_db` and therefore should be
// dual-executed. Everything else (SHOW DATABASES, SHOW VARIABLES, SELECT 1,
// statements that touch another schema, SET, transaction control, ...) is
// answered by MySQL alone. `current_db` is the session's selected schema.
struct StatementRoute {
  bool dual = false;
  std::string reason;
};
// True for a single session-level sql_mode assignment:
// SET [SESSION|LOCAL] sql_mode = ... / SET @@[session.]sql_mode = ...
// GLOBAL/PERSIST assignments and multi-assignment SETs return false.
bool is_session_sql_mode_set(const std::string& sql);

StatementRoute route_statement(const std::string& sql,
                               const std::string& current_db,
                               const std::string& target_db);

// Extracts the database name from a `USE <db>` statement (quoted or bare).
bool sql_use_database(const std::string& sql, std::string* db);

// True when the statement text contains a top-level ORDER BY (outside of
// strings/comments/parentheses). Used only to describe order differences.
bool sql_has_order_by(const std::string& sql);

// True when `sql` is exactly one statement (no trailing `;` + more SQL).
// Multi-statement payloads are refused rather than silently replayed.
bool is_single_statement(const std::string& sql);

// Splits a COM_QUERY payload into top-level statements. Semicolons inside
// strings, quoted identifiers and comments are ignored; empty trailing
// statements are dropped. Returns one entry for ordinary single statements.
std::vector<std::string> split_statements(const std::string& sql);

// Splits off the first SQL statement from a COM_QUERY payload. Returns the
// statement text without a trailing semicolon and tells whether a non-empty
// second statement follows. The CLI appends `;` to everything, so a single
// trailing semicolon is normal and accepted.
std::string strip_trailing_semicolon(const std::string& sql,
                                     bool* had_more);

// Per-cell / per-result capture budget for the JSONL record. Comparison itself
// always looks at every cell; only what gets *written* is bounded.
struct CaptureLimits {
  std::size_t max_bytes = 1048576;    // total captured cell payload per result
  std::size_t max_rows = 500;         // hard row cap regardless of bytes
  std::size_t max_cell_bytes = 4096;  // each cell is clipped to this
};

struct CellDiff {
  std::size_t row = 0;
  std::size_t col = 0;
  bool primary_null = false;
  bool mirror_null = false;
  std::string primary;  // captured (clipped) values, empty when null
  std::string mirror;
  bool primary_truncated = false;
  bool mirror_truncated = false;
};

struct ColumnDiff {
  std::size_t index = 0;
  std::string primary_name;
  std::string mirror_name;
  int primary_type = -1;
  int mirror_type = -1;
  unsigned primary_flags = 0;
  unsigned mirror_flags = 0;
};

struct ComparisonResult {
  bool equal = false;
  bool order_only = false;    // same multiset, different order, no ORDER BY
  bool order_by_present = false;
  // "column_count" | "column_metadata" | "row_count" | "cell" | "row_order" |
  // "primary_error" | "mirror_error" | "undefined"
  std::string reason;
  std::size_t first_diff_row = 0;
  std::size_t first_diff_col = 0;
  bool has_first_diff = false;

  std::size_t primary_rows = 0;
  std::size_t mirror_rows = 0;
  std::size_t primary_cols = 0;
  std::size_t mirror_cols = 0;
  std::size_t cells_compared = 0;

  std::vector<ColumnDiff> column_diffs;
  std::vector<CellDiff> cell_diffs;
  bool diff_truncated = false;
};

// Compares two successful results: column count, column name/type/flags, row
// count, every cell in order. `has_order_by` only affects how a pure
// reordering is described (row_order vs cell).
ComparisonResult compare_results(const QueryResult& primary,
                                 const QueryResult& mirror, bool has_order_by,
                                 std::size_t max_diff_items = 25,
                                 std::size_t max_cell_bytes = 512);

// True for the one benign cross-engine affected-rows difference: an UPDATE
// that matched at least one row on the primary with no changed values
// (MySQL reports 0 changed rows) while the replica reports >0 changed/matched
// rows. The replica row is updated to the same target values, so this must
// not latch the replica branch. A primary UPDATE that matched no row at all
// (Rows matched: 0) is NOT tolerated.
bool update_affected_rows_equivalent(const QueryResult& primary,
                                     const QueryResult& mirror,
                                     const std::string& sql);

// Compares only the affected-row count of two successful write results.
// Returns "" when they agree (including the benign idempotent-UPDATE case),
// else a short reason.
std::string compare_write(const QueryResult& primary,
                          const QueryResult& mirror,
                          const std::string& sql = std::string());

// Human name for a MySQL field type byte ("INT", "VARCHAR", "NEWDECIMAL").
std::string type_name(uint8_t type);

// --- JSON helpers ---------------------------------------------------------

// Escapes a byte string into a valid JSON string literal (quotes included).
// Invalid UTF-8 bytes are replaced with U+FFFD.
std::string json_quote(const std::string& s);

// A cell as a JSON value: null, a string when valid UTF-8, or an object with
// base64 when binary/truncated.
std::string json_cell_value(const Cell& c, std::size_t max_cell_bytes);

// Bounded capture of a result set for the log record.
struct ResultCapture {
  std::vector<std::string> columns;
  std::vector<std::string> types;
  std::vector<std::string> rows_json;  // each one already a "[...]" array
  std::size_t rows_total = 0;
  std::size_t rows_captured = 0;
  std::size_t cols = 0;
  bool truncated = false;
  std::size_t captured_bytes = 0;
};

ResultCapture capture_result(const QueryResult& r, const CaptureLimits& limits);

// {"columns":[...],"types":[...],"rows":[...],"rows_total":N,
//  "rows_captured":N,"truncated":bool}
std::string capture_to_json(const ResultCapture& cap);

std::string base64_encode(const std::string& in);

// ISO-8601 UTC timestamp with milliseconds, e.g. 2026-12-13T02:30:00.123Z.
std::string iso8601_now();

// Seconds-resolution ISO-8601 UTC timestamp.
std::string iso8601_now_seconds();

}  // namespace mdp
