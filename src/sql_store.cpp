#include "sql_store.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <ctime>
#include <map>
#include <set>
#include <sstream>
#include <vector>

#include "compare.h"
#include "fsutil.h"

namespace mdp {
namespace {

const char* const kStatusNames[5] = {"success", "inconsistent", "row_order",
                                     "error", "skipped"};
const char* const kKindNames[6] = {"SELECT", "UPDATE", "INSERT",
                                   "DELETE", "DDL",    "OTHER"};

int status_index(const std::string& s) {
  for (int i = 0; i < 5; ++i) {
    if (s == kStatusNames[i]) return i;
  }
  return -1;
}

int kind_index(const std::string& s) {
  for (int i = 0; i < 6; ++i) {
    if (s == kKindNames[i]) return i;
  }
  return -1;
}

void bind_text(sqlite3_stmt* stmt, int idx, const std::string& value) {
  sqlite3_bind_text(stmt, idx, value.data(), static_cast<int>(value.size()),
                    SQLITE_TRANSIENT);
}

std::string column_text(sqlite3_stmt* stmt, int idx) {
  const unsigned char* p = sqlite3_column_text(stmt, idx);
  if (p == nullptr) return std::string();
  return std::string(reinterpret_cast<const char*>(p),
                     static_cast<std::size_t>(sqlite3_column_bytes(stmt, idx)));
}

bool load_pending_cutoff(sqlite3* db, std::string* ts, int64_t* id,
                         std::string* err) {
  if (ts != nullptr) ts->clear();
  if (id != nullptr) *id = 0;
  auto read_meta = [&](const char* key, std::string* out) -> bool {
    if (out != nullptr) out->clear();
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT value FROM sql_meta WHERE key=?", -1,
                           &st, nullptr) != SQLITE_OK) {
      if (err != nullptr) *err = sqlite3_errmsg(db);
      return false;
    }
    sqlite3_bind_text(st, 1, key, -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) {
      const unsigned char* p = sqlite3_column_text(st, 0);
      if (p != nullptr && out != nullptr) {
        *out = reinterpret_cast<const char*>(p);
      }
    }
    sqlite3_finalize(st);
    return true;
  };
  std::string id_str;
  if (!read_meta("pending_cutoff_ts", ts)) return false;
  if (!read_meta("pending_cutoff_id", &id_str)) return false;
  if (id != nullptr && !id_str.empty()) {
    *id = static_cast<int64_t>(std::strtoll(id_str.c_str(), nullptr, 10));
  }
  return true;
}

bool exec_sql(sqlite3* db, const char* sql, std::string* err) {
  char* msg = nullptr;
  const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &msg);
  if (rc != SQLITE_OK) {
    if (err != nullptr) {
      *err = msg != nullptr ? msg : sqlite3_errmsg(db);
    }
    if (msg != nullptr) sqlite3_free(msg);
    return false;
  }
  return true;
}

std::string utc_date_prefix(std::time_t secs) {
  std::tm tm_utc;
#ifdef _WIN32
  gmtime_s(&tm_utc, &secs);
#else
  gmtime_r(&secs, &tm_utc);
#endif
  char buf[80];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d",
                tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec);
  return std::string(buf);
}

// Start of the current day in the server's local timezone, converted back to
// the UTC ISO prefix used by sql_records.ts. Using UTC midnight here would
// exclude local 00:00-08:00 records on CST/UTC+8 hosts.
std::string local_day_start_utc() {
  const std::time_t now = std::time(nullptr);
  std::tm local;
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
    return utc_date_prefix(now).substr(0, 10) + "T00:00:00";
  }
  return utc_date_prefix(start);
}

}  // namespace

// ---------------------------------------------------------------------------
// SQL classification helpers
// ---------------------------------------------------------------------------

namespace {

struct LeanToken {
  enum class Kind { Word, Dot, Comma, LParen, RParen, Symbol };
  Kind kind = Kind::Symbol;
  std::string text;
  std::string keyword;  // upper-cased for Word
};

std::vector<LeanToken> lex_sql(const std::string& s) {
  std::vector<LeanToken> out;
  std::size_t i = 0;
  auto is_ident = [](char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_' ||
           c == '$';
  };
  while (i < s.size()) {
    const char c = s[i];
    if (std::isspace(static_cast<unsigned char>(c))) {
      ++i;
      continue;
    }
    if (c == '-' && i + 1 < s.size() && s[i + 1] == '-' &&
        (i + 2 >= s.size() ||
         std::isspace(static_cast<unsigned char>(s[i + 2])))) {
      while (i < s.size() && s[i] != '\n') ++i;
      continue;
    }
    if (c == '#') {
      while (i < s.size() && s[i] != '\n') ++i;
      continue;
    }
    if (c == '/' && i + 1 < s.size() && s[i + 1] == '*') {
      const std::size_t end = s.find("*/", i + 2);
      i = end == std::string::npos ? s.size() : end + 2;
      continue;
    }
    if (c == '\'' || c == '"') {
      const char quote = c;
      ++i;
      while (i < s.size()) {
        if (s[i] == '\\' && quote == '\'') {
          i += 2;
          continue;
        }
        if (s[i] == quote) {
          if (i + 1 < s.size() && s[i + 1] == quote) {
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
    if (c == '`') {
      ++i;
      std::string word;
      while (i < s.size()) {
        if (s[i] == '`') {
          if (i + 1 < s.size() && s[i + 1] == '`') {
            word.push_back('`');
            i += 2;
            continue;
          }
          ++i;
          break;
        }
        word.push_back(s[i++]);
      }
      std::string kw = word;
      for (char& ch : kw) {
        ch = static_cast<char>(
            std::toupper(static_cast<unsigned char>(ch)));
      }
      LeanToken t;
      t.kind = LeanToken::Kind::Word;
      t.text = word;
      t.keyword = kw;
      out.push_back(t);
      continue;
    }
    if (is_ident(c)) {
      const std::size_t start = i;
      while (i < s.size() && is_ident(s[i])) ++i;
      LeanToken t;
      t.kind = LeanToken::Kind::Word;
      t.text = s.substr(start, i - start);
      t.keyword = t.text;
      for (char& ch : t.keyword) {
        ch = static_cast<char>(
            std::toupper(static_cast<unsigned char>(ch)));
      }
      out.push_back(t);
      continue;
    }
    if (c == '.') {
      LeanToken t;
      t.kind = LeanToken::Kind::Dot;
      t.text = ".";
      out.push_back(t);
    } else if (c == ',') {
      LeanToken t;
      t.kind = LeanToken::Kind::Comma;
      t.text = ",";
      out.push_back(t);
    } else if (c == '(') {
      LeanToken t;
      t.kind = LeanToken::Kind::LParen;
      t.text = "(";
      out.push_back(t);
    } else if (c == ')') {
      LeanToken t;
      t.kind = LeanToken::Kind::RParen;
      t.text = ")";
      out.push_back(t);
    } else {
      LeanToken t;
      t.kind = LeanToken::Kind::Symbol;
      t.text = std::string(1, c);
      out.push_back(t);
    }
    ++i;
  }
  return out;
}

bool is_clause_end(const std::string& kw) {
  static const char* const kEnd[] = {
      "WHERE", "GROUP", "ORDER", "HAVING", "LIMIT", "OFFSET", "UNION",
      "EXCEPT", "INTERSECT", "FOR", "LOCK", "WINDOW", "INTO", "VALUES",
      "SET", "ON", "USING", "SELECT", "VALUE", "RETURNING", "DUPLICATE"};
  for (const char* k : kEnd) {
    if (kw == k) return true;
  }
  return false;
}

bool is_join_word(const std::string& kw) {
  return kw == "JOIN" || kw == "INNER" || kw == "LEFT" || kw == "RIGHT" ||
         kw == "FULL" || kw == "CROSS" || kw == "NATURAL" ||
         kw == "STRAIGHT_JOIN";
}

// Reads a possibly schema-qualified table name starting at token index *i.
// Advances past the name. Returns "" when the token is not an identifier.
std::string read_table_name(const std::vector<LeanToken>& tokens,
                            std::size_t* i) {
  if (*i >= tokens.size() || tokens[*i].kind != LeanToken::Kind::Word) {
    return std::string();
  }
  std::string name = tokens[*i].text;
  ++*i;
  while (*i + 1 < tokens.size() &&
         tokens[*i].kind == LeanToken::Kind::Dot &&
         tokens[*i + 1].kind == LeanToken::Kind::Word) {
    name = tokens[*i + 1].text;
    *i += 2;
  }
  return name;
}

// Skips an optional `AS alias` / `alias` after a table name.
void skip_alias(const std::vector<LeanToken>& tokens, std::size_t* i) {
  if (*i >= tokens.size() || tokens[*i].kind != LeanToken::Kind::Word) return;
  if (tokens[*i].keyword == "AS") {
    ++*i;
    if (*i < tokens.size() && tokens[*i].kind == LeanToken::Kind::Word) ++*i;
    return;
  }
  if (is_clause_end(tokens[*i].keyword) || is_join_word(tokens[*i].keyword)) {
    return;
  }
  ++*i;
}

}  // namespace

std::string SqlStore::classify_kind(const std::string& sql) {
  // Skip leading whitespace and comments.
  std::size_t i = 0;
  while (i < sql.size()) {
    while (i < sql.size() &&
           std::isspace(static_cast<unsigned char>(sql[i]))) {
      ++i;
    }
    if (i + 1 < sql.size() && sql[i] == '-' && sql[i + 1] == '-' &&
        (i + 2 >= sql.size() ||
         std::isspace(static_cast<unsigned char>(sql[i + 2])))) {
      while (i < sql.size() && sql[i] != '\n') ++i;
      continue;
    }
    if (i < sql.size() && sql[i] == '#') {
      while (i < sql.size() && sql[i] != '\n') ++i;
      continue;
    }
    if (i + 1 < sql.size() && sql[i] == '/' && sql[i + 1] == '*') {
      const std::size_t end = sql.find("*/", i + 2);
      i = end == std::string::npos ? sql.size() : end + 2;
      continue;
    }
    break;
  }
  // `(` prefix would be rare; skip it here.
  while (i < sql.size() && sql[i] == '(') ++i;
  std::size_t start = i;
  while (i < sql.size() &&
         (std::isalnum(static_cast<unsigned char>(sql[i])) ||
          sql[i] == '_')) {
    ++i;
  }
  std::string kw = sql.substr(start, i - start);
  for (char& c : kw) {
    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  }
  if (kw == "SELECT" || kw == "WITH" || kw == "SHOW" || kw == "DESCRIBE" ||
      kw == "DESC" || kw == "EXPLAIN") {
    return "SELECT";
  }
  if (kw == "UPDATE") return "UPDATE";
  if (kw == "INSERT" || kw == "REPLACE") return "INSERT";
  if (kw == "DELETE") return "DELETE";
  if (kw == "CREATE" || kw == "ALTER" || kw == "DROP" || kw == "TRUNCATE" ||
      kw == "RENAME") {
    return "DDL";
  }
  return "OTHER";
}

std::string SqlStore::sql_fingerprint(const std::string& sql) {
  std::string out;
  out.reserve(sql.size());
  auto is_ident = [](char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$';
  };
  auto push_space = [&]() {
    if (!out.empty() && out.back() != ' ') out.push_back(' ');
  };
  const std::size_t n = sql.size();
  std::size_t i = 0;
  while (i < n) {
    const char c = sql[i];
    if (std::isspace(static_cast<unsigned char>(c))) {
      push_space();
      ++i;
      continue;
    }
    if (c == '-' && i + 1 < n && sql[i + 1] == '-' &&
        (i + 2 >= n || std::isspace(static_cast<unsigned char>(sql[i + 2])))) {
      while (i < n && sql[i] != '\n') ++i;
      push_space();
      continue;
    }
    if (c == '#') {
      while (i < n && sql[i] != '\n') ++i;
      push_space();
      continue;
    }
    if (c == '/' && i + 1 < n && sql[i + 1] == '*') {
      const std::size_t end = sql.find("*/", i + 2);
      i = end == std::string::npos ? n : end + 2;
      push_space();
      continue;
    }
    if (c == '\'' || c == '"') {
      const char quote = c;
      ++i;
      while (i < n) {
        if (sql[i] == '\\' && quote == '\'') {
          i += 2;
          continue;
        }
        if (sql[i] == quote) {
          if (i + 1 < n && sql[i + 1] == quote) {
            i += 2;
            continue;
          }
          ++i;
          break;
        }
        ++i;
      }
      out.push_back('?');
      continue;
    }
    if (c == '`') {
      ++i;
      out.push_back('`');
      while (i < n) {
        if (sql[i] == '`') {
          if (i + 1 < n && sql[i + 1] == '`') {
            out += "``";
            i += 2;
            continue;
          }
          ++i;
          break;
        }
        out.push_back(static_cast<char>(
            std::tolower(static_cast<unsigned char>(sql[i]))));
        ++i;
      }
      out.push_back('`');
      continue;
    }
    if (c == '?') {
      out.push_back('?');
      ++i;
      continue;
    }
    if (std::isdigit(static_cast<unsigned char>(c)) ||
        (c == '.' && i + 1 < n &&
         std::isdigit(static_cast<unsigned char>(sql[i + 1])))) {
      if (c == '0' && i + 1 < n &&
          (sql[i + 1] == 'x' || sql[i + 1] == 'X' || sql[i + 1] == 'b' ||
           sql[i + 1] == 'B')) {
        i += 2;
        while (i < n && (std::isxdigit(static_cast<unsigned char>(sql[i])) ||
                         sql[i] == '_')) {
          ++i;
        }
      } else {
        while (i < n &&
               (std::isdigit(static_cast<unsigned char>(sql[i])) ||
                sql[i] == '_')) {
          ++i;
        }
        if (i < n && sql[i] == '.') {
          ++i;
          while (i < n &&
                 (std::isdigit(static_cast<unsigned char>(sql[i])) ||
                  sql[i] == '_')) {
            ++i;
          }
        }
        if (i < n && (sql[i] == 'e' || sql[i] == 'E')) {
          std::size_t j = i + 1;
          if (j < n && (sql[j] == '+' || sql[j] == '-')) ++j;
          if (j < n && std::isdigit(static_cast<unsigned char>(sql[j]))) {
            i = j + 1;
            while (i < n &&
                   std::isdigit(static_cast<unsigned char>(sql[i]))) {
              ++i;
            }
          }
        }
      }
      out.push_back('?');
      continue;
    }
    if (is_ident(c)) {
      while (i < n && is_ident(sql[i])) {
        out.push_back(static_cast<char>(
            std::tolower(static_cast<unsigned char>(sql[i]))));
        ++i;
      }
      continue;
    }
    out.push_back(c);
    ++i;
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  auto is_punct = [](char c) {
    return c == '(' || c == ')' || c == ',' || c == '=' || c == '<' ||
           c == '>' || c == '!' || c == '+' || c == '-' || c == '*' ||
           c == '/' || c == '%' || c == '.' || c == ';' || c == '?';
  };
  std::string compact;
  compact.reserve(out.size());
  for (std::size_t k = 0; k < out.size(); ++k) {
    if (out[k] != ' ') {
      compact.push_back(out[k]);
      continue;
    }
    std::size_t j = k + 1;
    while (j < out.size() && out[j] == ' ') ++j;
    const char prev = compact.empty() ? '\0' : compact.back();
    const char next = j < out.size() ? out[j] : '\0';
    if (prev != '\0' && next != '\0' && !is_punct(prev) && !is_punct(next)) {
      compact.push_back(' ');
    }
    k = j - 1;
  }
  return compact;
}

namespace {
void sql_fingerprint_sqlite(sqlite3_context* ctx, int argc,
                            sqlite3_value** argv) {
  if (argc < 1 || sqlite3_value_type(argv[0]) == SQLITE_NULL) {
    sqlite3_result_null(ctx);
    return;
  }
  const unsigned char* text = sqlite3_value_text(argv[0]);
  const int bytes = sqlite3_value_bytes(argv[0]);
  const std::string sql =
      text == nullptr ? std::string()
                      : std::string(reinterpret_cast<const char*>(text),
                                    static_cast<std::size_t>(bytes));
  const std::string fp = SqlStore::sql_fingerprint(sql);
  sqlite3_result_text(ctx, fp.data(), static_cast<int>(fp.size()),
                      SQLITE_TRANSIENT);
}
}  // namespace

namespace {
std::set<std::string> extract_table_set(const std::string& sql) {
  const std::vector<LeanToken> tokens = lex_sql(sql);
  std::set<std::string> tables;
  std::size_t i = 0;
  while (i < tokens.size()) {
    const LeanToken& t = tokens[i];
    if (t.kind == LeanToken::Kind::Word) {
      const std::string& kw = t.keyword;
      if (kw == "FROM") {
        ++i;
        for (;;) {
          if (i < tokens.size() &&
              (tokens[i].kind == LeanToken::Kind::LParen ||
               (tokens[i].kind == LeanToken::Kind::Word &&
                tokens[i].keyword == "SELECT"))) {
            break;  // subquery: its own FROM will be seen
          }
          const std::string name = read_table_name(tokens, &i);
          if (name.empty()) break;
          tables.insert(name);
          skip_alias(tokens, &i);
          if (i < tokens.size() &&
              tokens[i].kind == LeanToken::Kind::Comma) {
            ++i;
            continue;
          }
          break;
        }
        continue;
      }
      if (kw == "JOIN" || kw == "STRAIGHT_JOIN") {
        ++i;
        const std::string name = read_table_name(tokens, &i);
        if (!name.empty()) {
          tables.insert(name);
          skip_alias(tokens, &i);
        }
        continue;
      }
      if (kw == "UPDATE" || kw == "INTO" || kw == "TABLE") {
        // CREATE TABLE/ALTER TABLE/DROP TABLE/TRUNCATE TABLE and INSERT INTO.
        ++i;
        if (kw == "TABLE" && i < tokens.size() &&
            (tokens[i].keyword == "IF")) {
          // IF NOT EXISTS / IF EXISTS
          ++i;
          if (i < tokens.size() && tokens[i].keyword == "NOT") ++i;
          if (i < tokens.size() && tokens[i].keyword == "EXISTS") ++i;
        }
        const std::string name = read_table_name(tokens, &i);
        if (!name.empty()) tables.insert(name);
        if (kw == "UPDATE") {
          // UPDATE t1, t2 SET ...: count the remaining comma-separated tables.
          while (i < tokens.size() &&
                 (tokens[i].kind == LeanToken::Kind::Comma ||
                  tokens[i].kind == LeanToken::Kind::Word)) {
            if (tokens[i].kind == LeanToken::Kind::Word) {
              if (is_clause_end(tokens[i].keyword) ||
                  is_join_word(tokens[i].keyword)) {
                break;
              }
              const std::string more = read_table_name(tokens, &i);
              if (!more.empty()) tables.insert(more);
              skip_alias(tokens, &i);
              continue;
            }
            ++i;  // comma
            const std::string more = read_table_name(tokens, &i);
            if (more.empty()) break;
            tables.insert(more);
            skip_alias(tokens, &i);
          }
        }
        continue;
      }
    }
    ++i;
  }
  return tables;
}
}  // namespace

int SqlStore::count_tables(const std::string& sql) {
  return static_cast<int>(extract_table_set(sql).size());
}

std::vector<std::string> SqlStore::table_names(const std::string& sql) {
  const std::set<std::string> set = extract_table_set(sql);
  return std::vector<std::string>(set.begin(), set.end());
}

std::string SqlStore::truncate_utf8(const std::string& s,
                                    std::size_t max_bytes) {
  if (s.size() <= max_bytes) return s;
  std::size_t len = max_bytes;
  // Back up over UTF-8 continuation bytes so we don't split a code point.
  while (len > 0 && (static_cast<unsigned char>(s[len]) & 0xC0) == 0x80) {
    --len;
  }
  return s.substr(0, len);
}

std::string SqlStore::sanitize_sql(const std::string& sql) {
  // Mask quoted credentials after IDENTIFIED BY / PASSWORD = / PASSWORD(...).
  // The SQL text itself is kept otherwise intact for debugging.
  std::string out;
  out.reserve(sql.size());
  std::size_t i = 0;
  auto copy_quoted = [&](std::size_t start) -> std::size_t {
    const char q = sql[start];
    std::size_t j = start + 1;
    while (j < sql.size()) {
      if (sql[j] == '\\' && q == '\'' && j + 1 < sql.size()) {
        j += 2;
        continue;
      }
      if (sql[j] == q) {
        if (j + 1 < sql.size() && sql[j + 1] == q) {
          j += 2;
          continue;
        }
        return j + 1;
      }
      ++j;
    }
    return j;
  };
  auto upper_prev_word = [&out]() -> std::string {
    std::size_t e = out.size();
    while (e > 0 &&
           std::isspace(static_cast<unsigned char>(out[e - 1]))) {
      --e;
    }
    std::size_t b = e;
    while (b > 0 &&
           (std::isalnum(static_cast<unsigned char>(out[b - 1])) ||
            out[b - 1] == '_')) {
      --b;
    }
    std::string w = out.substr(b, e - b);
    for (char& c : w) {
      c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return w;
  };
  while (i < sql.size()) {
    const char c = sql[i];
    if (c == '\'' || c == '"') {
      const std::size_t end = copy_quoted(i);
      const std::string w = upper_prev_word();
      // IDENTIFIED BY 'secret', PASSWORD = 'secret', PASSWORD('secret')
      bool mask = (w == "BY" || w == "PASSWORD") && out.find("IDENTIFIED") !=
                                                         std::string::npos;
      // More precise for PASSWORD regardless of IDENTIFIED: mask only when the
      // immediately preceding non-space byte is '=' or '(' or word is BY.
      char prev = 0;
      for (std::size_t k = out.size(); k > 0; --k) {
        if (!std::isspace(static_cast<unsigned char>(out[k - 1]))) {
          prev = out[k - 1];
          break;
        }
      }
      if (w == "PASSWORD" && (prev == '=' || prev == '(')) mask = true;
      if (w == "BY" && out.find("IDENTIFIED") != std::string::npos) mask = true;
      if (mask && end > i + 1) {
        out += "'***'";
      } else {
        out.append(sql, i, end - i);
      }
      i = end;
      continue;
    }
    out.push_back(c);
    ++i;
  }
  return out;
}

// ---------------------------------------------------------------------------
// SqlStore
// ---------------------------------------------------------------------------

SqlStore::SqlStore(std::size_t max_queue) : max_queue_(max_queue) {}

SqlStore::~SqlStore() { close(); }

bool SqlStore::open(const std::string& path, std::string* err) {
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
  // The database contains SQL text and table names; keep it private even if
  // the data directory itself was created with looser permissions by a
  // previous tool. SQLite may create -wal/-shm siblings; the directory is
  // expected to be 0700 as well.
#ifndef _WIN32
  std::string mode_err;
  set_file_mode(path, 0600, &mode_err);
#endif
  exec_sql(db, "PRAGMA journal_mode=WAL", nullptr);
  exec_sql(db, "PRAGMA synchronous=NORMAL", nullptr);
  std::string schema_err;
  if (!ensure_schema(db, &schema_err)) {
    if (err != nullptr) *err = schema_err;
    sqlite3_close(db);
    return false;
  }
  sqlite3* rdb = nullptr;
  const int rrc = sqlite3_open_v2(
      path.c_str(), &rdb,
      SQLITE_OPEN_READONLY | SQLITE_OPEN_FULLMUTEX, nullptr);
  if (rrc != SQLITE_OK) {
    if (err != nullptr) {
      *err = rdb != nullptr ? sqlite3_errmsg(rdb) : "sqlite3_open_v2 failed";
    }
    if (rdb != nullptr) sqlite3_close(rdb);
    sqlite3_close(db);
    return false;
  }
  sqlite3_busy_timeout(rdb, 3000);
  if (sqlite3_create_function(
          rdb, "uvdb_sql_fingerprint", 1,
          SQLITE_UTF8 | SQLITE_DETERMINISTIC, nullptr,
          sql_fingerprint_sqlite, nullptr, nullptr) != SQLITE_OK) {
    if (err != nullptr) *err = sqlite3_errmsg(rdb);
    sqlite3_close(rdb);
    sqlite3_close(db);
    return false;
  }
  path_ = path;
  write_db_ = db;
  read_db_ = rdb;
  {
    std::lock_guard<std::mutex> lock(mu_);
    stop_ = false;
  }
  open_.store(true);
  writer_ = std::thread([this]() { writer_loop(); });
  return true;
}

bool SqlStore::ensure_schema(sqlite3* db, std::string* err) {
  static const char* kSchema =
      "CREATE TABLE IF NOT EXISTS sql_records ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT,"
      "ts TEXT NOT NULL,"
      "connection_id INTEGER NOT NULL,"
      "kind TEXT NOT NULL,"
      "sql TEXT NOT NULL,"
      "table_count INTEGER NOT NULL DEFAULT 0,"
      "status TEXT NOT NULL,"
      "mysql_ms INTEGER NOT NULL DEFAULT 0,"
      "replica_ms INTEGER NOT NULL DEFAULT 0,"
      "affected_rows INTEGER NOT NULL DEFAULT 0,"
      "error TEXT NOT NULL DEFAULT '',"
      "replica_engine TEXT NOT NULL DEFAULT '',"
      "db TEXT NOT NULL DEFAULT '',"
      "manual_skip INTEGER NOT NULL DEFAULT 0,"
      "tables TEXT NOT NULL DEFAULT '',"
      "served_by TEXT NOT NULL DEFAULT '',"
      "replica_attempts INTEGER NOT NULL DEFAULT 0,"
      "replica_success_attempt INTEGER NOT NULL DEFAULT 0,"
      "replica_first_error TEXT NOT NULL DEFAULT '',"
      "read_mode TEXT NOT NULL DEFAULT ''"
      ");"
      "CREATE INDEX IF NOT EXISTS idx_sql_records_ts ON sql_records(ts);"
      "CREATE INDEX IF NOT EXISTS idx_sql_records_status "
      "ON sql_records(status);"
      "CREATE INDEX IF NOT EXISTS idx_sql_records_status_id "
      "ON sql_records(status, id);"
      "CREATE INDEX IF NOT EXISTS idx_sql_records_kind ON sql_records(kind);"
      "CREATE INDEX IF NOT EXISTS idx_sql_records_mysql_ms "
      "ON sql_records(mysql_ms);"
      // Covering index for the single-pass analytics aggregate (ts range +
      // status/kind/table_count/mysql_ms) and an ms-ordered covering index
      // for exact percentiles / top-slow, avoiding temp B-tree sorts on
      // million-row days.
      "CREATE INDEX IF NOT EXISTS idx_sql_records_analytics "
      "ON sql_records(ts, status, kind, table_count, mysql_ms);"
      "CREATE INDEX IF NOT EXISTS idx_sql_records_ms_id_ts "
      "ON sql_records(mysql_ms, id, ts);"
      "CREATE INDEX IF NOT EXISTS idx_sql_records_status_ts "
      "ON sql_records(status, ts);"
      "CREATE INDEX IF NOT EXISTS idx_sql_records_kind_ts "
      "ON sql_records(kind, ts);"
      "CREATE INDEX IF NOT EXISTS idx_sql_records_replica_ms_id_ts "
      "ON sql_records(replica_ms, id, ts);"
      "CREATE INDEX IF NOT EXISTS idx_sql_records_analytics_replica "
      "ON sql_records(ts, status, kind, table_count, replica_ms);"
      "CREATE TABLE IF NOT EXISTS manual_sql_runs ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT,"
      "ts TEXT NOT NULL,"
      "mode TEXT NOT NULL DEFAULT 'custom',"
      "source_id INTEGER NOT NULL DEFAULT 0,"
      "sql TEXT NOT NULL,"
      "read_only INTEGER NOT NULL DEFAULT 0,"
      "confirmed_write INTEGER NOT NULL DEFAULT 0,"
      "db TEXT NOT NULL DEFAULT '',"
      "primary_ok INTEGER NOT NULL DEFAULT 0,"
      "primary_ms INTEGER NOT NULL DEFAULT 0,"
      "replica_ok INTEGER NOT NULL DEFAULT 0,"
      "replica_ms INTEGER NOT NULL DEFAULT 0,"
      "rows_equal INTEGER NOT NULL DEFAULT 0,"
      "summary TEXT NOT NULL DEFAULT '',"
      "error TEXT NOT NULL DEFAULT '',"
      "primary_pid INTEGER NOT NULL DEFAULT 0,"
      "replica_pid INTEGER NOT NULL DEFAULT 0,"
      "result_json TEXT NOT NULL DEFAULT '{}'"
      ");"
      "CREATE INDEX IF NOT EXISTS idx_manual_sql_runs_ts "
      "ON manual_sql_runs(ts);"
      "CREATE TABLE IF NOT EXISTS sql_meta ("
      "key TEXT PRIMARY KEY,"
      "value TEXT NOT NULL"
      ");"
      "CREATE TABLE IF NOT EXISTS replica_table_state ("
      "table_name TEXT PRIMARY KEY,"
      "state TEXT NOT NULL DEFAULT 'unknown',"
      "detail TEXT NOT NULL DEFAULT '',"
      "updated_ts TEXT NOT NULL DEFAULT '',"
      "payload TEXT NOT NULL DEFAULT '{}'"
      ");";
  if (!exec_sql(db, kSchema, err)) return false;
  // Migration for databases created before the db column existed.
  char* alter_msg = nullptr;
  sqlite3_exec(db,
               "ALTER TABLE sql_records ADD COLUMN db TEXT NOT NULL DEFAULT ''",
               nullptr, nullptr, &alter_msg);
  if (alter_msg != nullptr) sqlite3_free(alter_msg);
  alter_msg = nullptr;
  // Migration for databases created before manual_skip existed.
  sqlite3_exec(db,
               "ALTER TABLE sql_records ADD COLUMN manual_skip INTEGER NOT NULL DEFAULT 0",
               nullptr, nullptr, &alter_msg);
  if (alter_msg != nullptr) sqlite3_free(alter_msg);
  sqlite3_exec(db,
               "CREATE INDEX IF NOT EXISTS idx_sql_records_pending "
               "ON sql_records(status, manual_skip, id)",
               nullptr, nullptr, &alter_msg);
  if (alter_msg != nullptr) sqlite3_free(alter_msg);
  alter_msg = nullptr;
  sqlite3_exec(db,
               "ALTER TABLE sql_records ADD COLUMN tables TEXT NOT NULL DEFAULT ''",
               nullptr, nullptr, &alter_msg);
  if (alter_msg != nullptr) sqlite3_free(alter_msg);
  alter_msg = nullptr;
  sqlite3_exec(db,
               "ALTER TABLE sql_records ADD COLUMN served_by TEXT NOT NULL DEFAULT ''",
               nullptr, nullptr, &alter_msg);
  if (alter_msg != nullptr) sqlite3_free(alter_msg);
  alter_msg = nullptr;
  // Migrations for databases created before replica attempt tracking existed.
  sqlite3_exec(db,
               "ALTER TABLE sql_records ADD COLUMN replica_attempts "
               "INTEGER NOT NULL DEFAULT 0",
               nullptr, nullptr, &alter_msg);
  if (alter_msg != nullptr) sqlite3_free(alter_msg);
  alter_msg = nullptr;
  sqlite3_exec(db,
               "ALTER TABLE sql_records ADD COLUMN replica_success_attempt "
               "INTEGER NOT NULL DEFAULT 0",
               nullptr, nullptr, &alter_msg);
  if (alter_msg != nullptr) sqlite3_free(alter_msg);
  alter_msg = nullptr;
  sqlite3_exec(db,
               "ALTER TABLE sql_records ADD COLUMN replica_first_error "
               "TEXT NOT NULL DEFAULT ''",
               nullptr, nullptr, &alter_msg);
  if (alter_msg != nullptr) sqlite3_free(alter_msg);
  alter_msg = nullptr;
  sqlite3_exec(db,
               "ALTER TABLE sql_records ADD COLUMN read_mode "
               "TEXT NOT NULL DEFAULT ''",
               nullptr, nullptr, &alter_msg);
  if (alter_msg != nullptr) sqlite3_free(alter_msg);
  return true;
}

void SqlStore::close() {
  if (!open_.exchange(false)) return;
  {
    std::lock_guard<std::mutex> lock(mu_);
    stop_ = true;
  }
  cv_.notify_all();
  if (writer_.joinable()) writer_.join();
  // Drain anything left in the queue with one last write.
  std::deque<SqlRecord> rest;
  {
    std::lock_guard<std::mutex> lock(mu_);
    rest.swap(queue_);
  }
  if (!rest.empty()) {
    std::vector<SqlRecord> batch(rest.begin(), rest.end());
    write_batch(batch);
  }
  {
    sqlite3* wdb = write_db_;
    write_db_ = nullptr;
    if (wdb != nullptr) sqlite3_close(wdb);
  }
  {
    // Readers run on dashboard threads: take the lock before closing.
    std::lock_guard<std::mutex> lock(read_mu_);
    sqlite3* rdb = read_db_;
    read_db_ = nullptr;
    if (rdb != nullptr) sqlite3_close(rdb);
  }
}

void SqlStore::enqueue(SqlRecord rec) {
  if (!open_.load()) return;
  rec.sql = truncate_utf8(sanitize_sql(rec.sql), kMaxSqlBytes);
  rec.error = truncate_utf8(rec.error, kMaxErrorBytes);
  rec.replica_first_error =
      truncate_utf8(rec.replica_first_error, kMaxErrorBytes);
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (queue_.size() >= max_queue_) {
      queue_.pop_front();
      dropped_.fetch_add(1);
    }
    queue_.push_back(std::move(rec));
  }
  enqueued_.fetch_add(1);
  cv_.notify_one();
}

void SqlStore::flush() {
  if (!open_.load()) return;
  const uint64_t target = enqueued_.load();
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::seconds(10);
  while (written_.load() < target &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

void SqlStore::writer_loop() {
  static const std::size_t kBatchMax = 256;
  for (;;) {
    std::vector<SqlRecord> batch;
    {
      std::unique_lock<std::mutex> lock(mu_);
      cv_.wait(lock, [this]() { return stop_ || !queue_.empty(); });
      if (stop_ && queue_.empty()) return;
      while (!queue_.empty() && batch.size() < kBatchMax) {
        batch.push_back(std::move(queue_.front()));
        queue_.pop_front();
      }
    }
    if (!batch.empty()) write_batch(batch);
  }
}

void SqlStore::write_batch(const std::vector<SqlRecord>& batch) {
  if (write_db_ == nullptr || batch.empty()) return;
  sqlite3* db = write_db_;
  std::string err;
  if (!exec_sql(db, "BEGIN IMMEDIATE", &err)) {
    dropped_.fetch_add(batch.size());
    written_.fetch_add(batch.size());
    return;
  }
  static const char* kInsert =
      "INSERT INTO sql_records (ts, connection_id, kind, sql, table_count, "
      "status, mysql_ms, replica_ms, affected_rows, error, replica_engine, db, "
      "tables, served_by, replica_attempts, replica_success_attempt, "
      "replica_first_error, read_mode) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, "
      "?, ?, ?, ?, ?, ?, ?, ?)";
  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(db, kInsert, -1, &stmt, nullptr) != SQLITE_OK) {
    exec_sql(db, "ROLLBACK", nullptr);
    dropped_.fetch_add(batch.size());
    written_.fetch_add(batch.size());
    return;
  }
  sqlite3_stmt* state_stmt = nullptr;
  sqlite3_prepare_v2(
      db,
      "INSERT OR REPLACE INTO replica_table_state "
      "(table_name, state, detail, updated_ts, payload) "
      "VALUES (?, 'inconsistent', ?, ?, '{\"dirty\":true}')",
      -1, &state_stmt, nullptr);
  bool ok = true;
  for (const SqlRecord& r : batch) {
    sqlite3_reset(stmt);
    sqlite3_clear_bindings(stmt);
    bind_text(stmt, 1, r.ts);
    sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(r.connection_id));
    bind_text(stmt, 3, r.kind);
    bind_text(stmt, 4, r.sql);
    sqlite3_bind_int(stmt, 5, r.table_count);
    bind_text(stmt, 6, r.status);
    sqlite3_bind_int64(stmt, 7, static_cast<sqlite3_int64>(r.mysql_ms));
    sqlite3_bind_int64(stmt, 8, static_cast<sqlite3_int64>(r.replica_ms));
    sqlite3_bind_int64(stmt, 9, static_cast<sqlite3_int64>(r.affected_rows));
    bind_text(stmt, 10, r.error);
    bind_text(stmt, 11, r.replica_engine);
    bind_text(stmt, 12, r.db);
    bind_text(stmt, 13, r.tables);
    bind_text(stmt, 14, r.served_by);
    sqlite3_bind_int(stmt, 15, r.replica_attempts);
    sqlite3_bind_int(stmt, 16, r.replica_success_attempt);
    bind_text(stmt, 17, r.replica_first_error);
    bind_text(stmt, 18, r.read_mode);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
      ok = false;
      break;
    }
    const bool data_mutation =
        r.kind == "INSERT" || r.kind == "UPDATE" || r.kind == "DELETE" ||
        r.kind == "DDL";
    const bool not_mirrored =
        r.status == "skipped" ||
        r.error.find("代理已关闭") != std::string::npos ||
        r.error.find("未同步从库") != std::string::npos;
    if (state_stmt != nullptr && data_mutation && not_mirrored &&
        !r.tables.empty()) {
      std::string detail = r.status == "skipped"
                               ? "主库写入未同步：SQL 已进入待执行队列"
                               : ("主库写入未同步：" + r.error);
      if (r.status != "skipped" && r.error.empty()) detail = "主库写入未同步到从库";
      std::size_t start = 0;
      while (start <= r.tables.size()) {
        std::size_t sep = r.tables.find('\x1f', start);
        std::string name = r.tables.substr(
            start, sep == std::string::npos ? std::string::npos : sep - start);
        if (!name.empty()) {
          sqlite3_reset(state_stmt);
          sqlite3_clear_bindings(state_stmt);
          bind_text(state_stmt, 1, name);
          bind_text(state_stmt, 2, detail);
          bind_text(state_stmt, 3, r.ts);
          sqlite3_step(state_stmt);
        }
        if (sep == std::string::npos) break;
        start = sep + 1;
      }
    }
  }
  sqlite3_finalize(stmt);
  if (state_stmt != nullptr) sqlite3_finalize(state_stmt);
  if (!ok) {
    exec_sql(db, "ROLLBACK", nullptr);
    dropped_.fetch_add(batch.size());
    written_.fetch_add(batch.size());
    return;
  }
  if (!exec_sql(db, "COMMIT", &err)) {
    exec_sql(db, "ROLLBACK", nullptr);
    dropped_.fetch_add(batch.size());
  }
  written_.fetch_add(batch.size());
}

// ---------------------------------------------------------------------------
// Queries
// ---------------------------------------------------------------------------

namespace {

// Builds the shared WHERE clause used by list and analysis queries.
struct WhereClause {
  std::string sql;
  std::vector<std::string> args;
};

bool time_range_bound(const std::string& range, std::string* bound) {
  bound->clear();
  if (range.empty() || range == "all") return false;
  const std::time_t now = std::time(nullptr);
  if (range == "today") {
    *bound = local_day_start_utc();
  } else if (range == "24h") {
    *bound = utc_date_prefix(now - 86400);
  } else if (range == "7d") {
    *bound = utc_date_prefix(now - 7 * 86400);
  } else if (range == "30d") {
    *bound = utc_date_prefix(now - 30 * 86400);
  } else if (range == "365d") {
    *bound = utc_date_prefix(now - 365 * 86400);
  } else {
    return false;
  }
  return true;
}

std::string epoch_to_iso_utc(int64_t sec, bool end_ms) {
  std::time_t t = static_cast<std::time_t>(sec);
  std::tm tm{};
  if (const std::tm* p = std::gmtime(&t)) tm = *p;
  char buf[32];
  std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &tm);
  return std::string(buf) + (end_ms ? ".999Z" : ".000Z");
}

WhereClause build_where(const SqlQueryFilter& filter, bool with_filters,
                        const std::string& range) {
  WhereClause w;
  auto add = [&w](const std::string& cond, const std::string& arg) {
    if (!w.sql.empty()) w.sql += " AND ";
    w.sql += cond;
    w.args.push_back(arg);
  };
  if (with_filters) {
    std::string filter_bound;
    if (time_range_bound(filter.range, &filter_bound)) {
      add("ts >= ?", filter_bound);
    }
    if (!filter.kind.empty()) add("kind = ?", filter.kind);
    if (!filter.served_by.empty()) add("served_by = ?", filter.served_by);
    if (!filter.status.empty()) {
      if (filter.status == "manual_skip" || filter.status == "skip") {
        // 筛选“跳过”：手动标记跳过 / 忽略的 SQL（保留在历史记录中，不参与重试）
        w.sql += (w.sql.empty() ? "" : " AND ");
        w.sql += "manual_skip = 1";
      } else {
        add("status = ?", filter.status);
      }
    }
    if (!filter.duration.empty()) {
      if (filter.duration == "lt1") {
        w.sql += (w.sql.empty() ? "" : " AND ");
        w.sql += "mysql_ms < 1000";
      } else {
        long secs = std::strtol(filter.duration.c_str(), nullptr, 10);
        if (secs > 0) {
          if (!w.sql.empty()) w.sql += " AND ";
          w.sql += "mysql_ms >= " + std::to_string(secs * 1000);
        }
      }
    }
    if (!filter.replica_duration.empty()) {
      if (filter.replica_duration == "lt1") {
        w.sql += (w.sql.empty() ? "" : " AND ");
        w.sql += "replica_ms < 1000";
      } else {
        long secs = std::strtol(filter.replica_duration.c_str(), nullptr, 10);
        if (secs > 0) {
          if (!w.sql.empty()) w.sql += " AND ";
          w.sql += "replica_ms >= " + std::to_string(secs * 1000);
        }
      }
    }
    if (filter.table_scope == "multi") {
      if (!w.sql.empty()) w.sql += " AND ";
      w.sql += "table_count > 1";
    } else if (filter.table_scope == "single") {
      if (!w.sql.empty()) w.sql += " AND ";
      w.sql += "table_count <= 1";
    }
    if (!filter.q.empty()) {
      add("instr(lower(sql), lower(?)) > 0", filter.q);
    }
    if (!filter.group_key.empty()) {
      add("uvdb_sql_fingerprint(sql) = ?", filter.group_key);
    }
  }
  std::string range_bound;
  if (time_range_bound(range, &range_bound)) {
    add("ts >= ?", range_bound);
  }
  return w;
}

bool prepare_where(sqlite3* db, const std::string& base,
                   const WhereClause& where, sqlite3_stmt** out) {
  std::string full = base;
  if (!where.sql.empty()) full += " WHERE " + where.sql;
  if (sqlite3_prepare_v2(db, full.c_str(), -1, out, nullptr) != SQLITE_OK) {
    return false;
  }
  for (std::size_t i = 0; i < where.args.size(); ++i) {
    bind_text(*out, static_cast<int>(i + 1), where.args[i]);
  }
  return true;
}

const char* const kSelectColumns =
    "id, ts, connection_id, kind, sql, table_count, status, mysql_ms, "
    "replica_ms, affected_rows, error, replica_engine, db, manual_skip, tables, "
    "served_by, replica_attempts, replica_success_attempt, replica_first_error, "
    "read_mode";

}  // namespace

// Offset-aware record reader for the list query (id occupies column 0).
namespace {
SqlRecord read_record_from(sqlite3_stmt* stmt, int base) {
  SqlRecord r;
  r.ts = column_text(stmt, base + 0);
  r.connection_id = static_cast<uint64_t>(sqlite3_column_int64(stmt, base + 1));
  r.kind = column_text(stmt, base + 2);
  r.sql = column_text(stmt, base + 3);
  r.table_count = sqlite3_column_int(stmt, base + 4);
  r.status = column_text(stmt, base + 5);
  r.mysql_ms = static_cast<uint64_t>(sqlite3_column_int64(stmt, base + 6));
  r.replica_ms = static_cast<uint64_t>(sqlite3_column_int64(stmt, base + 7));
  r.affected_rows =
      static_cast<uint64_t>(sqlite3_column_int64(stmt, base + 8));
  r.error = column_text(stmt, base + 9);
  r.replica_engine = column_text(stmt, base + 10);
  r.db = column_text(stmt, base + 11);
  r.manual_skip = sqlite3_column_int(stmt, base + 12) != 0 ? 1 : 0;
  r.tables = column_text(stmt, base + 13);
  r.served_by = column_text(stmt, base + 14);
  r.replica_attempts = sqlite3_column_int(stmt, base + 15);
  r.replica_success_attempt = sqlite3_column_int(stmt, base + 16);
  r.replica_first_error = column_text(stmt, base + 17);
  r.read_mode = column_text(stmt, base + 18);
  return r;
}
}  // namespace

bool SqlStore::query(const SqlQueryFilter& filter, SqlQueryPage* out,
                     std::string* err) {
  int limit = filter.limit;
  if (limit <= 0) limit = 50;
  if (limit > 500) limit = 500;
  int offset = filter.offset;
  if (offset < 0) offset = 0;
  std::lock_guard<std::mutex> lock(read_mu_);
  if (read_db_ == nullptr) {
    if (err != nullptr) *err = "sqlite store is not open";
    return false;
  }
  const WhereClause where = build_where(filter, true, "");
  SqlQueryPage page;
  page.limit = limit;
  page.offset = offset;
  page.group_sql = filter.group_sql;
  {
    sqlite3_stmt* stmt = nullptr;
    const std::string count_sql =
        filter.group_sql
            ? "SELECT COUNT(*) FROM (SELECT 1 FROM sql_records" +
                  (where.sql.empty() ? std::string() : " WHERE " + where.sql) +
                  " GROUP BY uvdb_sql_fingerprint(sql))"
            : "SELECT COUNT(*) FROM sql_records" +
                  (where.sql.empty() ? std::string() : " WHERE " + where.sql);
    if (sqlite3_prepare_v2(read_db_, count_sql.c_str(), -1, &stmt, nullptr) !=
        SQLITE_OK) {
      if (err != nullptr) *err = sqlite3_errmsg(read_db_);
      return false;
    }
    for (std::size_t i = 0; i < where.args.size(); ++i) {
      bind_text(stmt, static_cast<int>(i + 1), where.args[i]);
    }
    if (sqlite3_step(stmt) == SQLITE_ROW) {
      page.total = sqlite3_column_int64(stmt, 0);
    }
    sqlite3_finalize(stmt);
  }
  std::string sql;
  if (filter.group_sql) {
    // One representative row per SQL template (the newest record), plus the
    // total number of rows collapsed into that group.
    sql = std::string("SELECT ") + kSelectColumns +
          ", uvdb_g.uvdb_gcount FROM sql_records JOIN (SELECT "
          "uvdb_sql_fingerprint(sql) AS uvdb_fp, COUNT(*) AS uvdb_gcount, "
          "MAX(id) AS uvdb_maxid FROM sql_records" +
          (where.sql.empty() ? std::string() : " WHERE " + where.sql) +
          " GROUP BY uvdb_fp ORDER BY uvdb_maxid DESC LIMIT ? OFFSET ?) "
          "AS uvdb_g ON sql_records.id = uvdb_g.uvdb_maxid ORDER BY "
          "uvdb_g.uvdb_maxid DESC";
  } else {
    sql = std::string("SELECT ") + kSelectColumns + " FROM sql_records" +
          (where.sql.empty() ? "" : " WHERE " + where.sql) +
          " ORDER BY id DESC LIMIT ? OFFSET ?";
  }
  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(read_db_, sql.c_str(), -1, &stmt, nullptr) !=
      SQLITE_OK) {
    if (err != nullptr) *err = sqlite3_errmsg(read_db_);
    return false;
  }
  const int base = static_cast<int>(where.args.size());
  for (std::size_t i = 0; i < where.args.size(); ++i) {
    bind_text(stmt, static_cast<int>(i + 1), where.args[i]);
  }
  sqlite3_bind_int(stmt, base + 1, limit);
  sqlite3_bind_int(stmt, base + 2, offset);
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    SqlRecordRow row;
    row.id = sqlite3_column_int64(stmt, 0);
    row.record = read_record_from(stmt, 1);
    if (filter.group_sql) {
      row.group_count = static_cast<uint64_t>(sqlite3_column_int64(stmt, 20));
      row.group_key = SqlStore::sql_fingerprint(row.record.sql);
    }
    page.records.push_back(std::move(row));
  }
  sqlite3_finalize(stmt);
  if (out != nullptr) *out = std::move(page);
  return true;
}

bool SqlStore::list_skipped_page(int64_t after_id, int limit,
                                 std::vector<SqlRecordRow>* out,
                                 std::string* err) {
  if (out == nullptr) return false;
  out->clear();
  if (limit <= 0) limit = 200;
  sqlite3* db = nullptr;
  if (path_.empty() || sqlite3_open_v2(path_.c_str(), &db,
                                       SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX,
                                       nullptr) != SQLITE_OK) {
    if (err != nullptr) *err = db != nullptr ? sqlite3_errmsg(db) : "sqlite open failed";
    if (db != nullptr) sqlite3_close(db);
    return false;
  }
  sqlite3_busy_timeout(db, 3000);
  std::string cutoff_ts;
  int64_t cutoff_id = 0;
  if (!load_pending_cutoff(db, &cutoff_ts, &cutoff_id, err)) {
    sqlite3_close(db);
    return false;
  }
  sqlite3_stmt* st = nullptr;
  std::string query =
      "SELECT id, ts, connection_id, kind, sql, table_count, status, mysql_ms, "
      "replica_ms, affected_rows, error, replica_engine, db, manual_skip, tables, "
      "served_by, replica_attempts, replica_success_attempt, replica_first_error, "
      "read_mode "
      "FROM sql_records WHERE status='skipped' AND manual_skip=0 AND id > ?";
  if (!cutoff_ts.empty()) {
    query += " AND (ts > ? OR (ts = ? AND id > ?))";
  }
  query += " ORDER BY id ASC LIMIT ?";
  bool ok = sqlite3_prepare_v2(db, query.c_str(), -1, &st, nullptr) == SQLITE_OK;
  if (ok) {
    sqlite3_bind_int64(st, 1, static_cast<sqlite3_int64>(after_id));
    int idx = 2;
    if (!cutoff_ts.empty()) {
      sqlite3_bind_text(st, idx++, cutoff_ts.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(st, idx++, cutoff_ts.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_int64(st, idx++, static_cast<sqlite3_int64>(cutoff_id));
    }
    sqlite3_bind_int(st, idx, limit);
    while (sqlite3_step(st) == SQLITE_ROW) {
      SqlRecordRow row;
      row.id = sqlite3_column_int64(st, 0);
      row.record = read_record_from(st, 1);
      out->push_back(std::move(row));
    }
  } else if (err != nullptr) {
    *err = sqlite3_errmsg(db);
  }
  if (st != nullptr) sqlite3_finalize(st);
  sqlite3_close(db);
  return ok;
}

bool SqlStore::list_skipped(std::vector<SqlRecordRow>* out, std::string* err) {
  return list_skipped_page(0, 2000, out, err);
}

bool SqlStore::count_skipped(int64_t* count, std::string* err) {
  if (count == nullptr) return false;
  *count = 0;
  sqlite3* db = nullptr;
  if (path_.empty() || sqlite3_open_v2(path_.c_str(), &db,
                                       SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX,
                                       nullptr) != SQLITE_OK) {
    if (err != nullptr) *err = db != nullptr ? sqlite3_errmsg(db) : "sqlite open failed";
    if (db != nullptr) sqlite3_close(db);
    return false;
  }
  sqlite3_busy_timeout(db, 3000);
  std::string cutoff_ts;
  int64_t cutoff_id = 0;
  if (!load_pending_cutoff(db, &cutoff_ts, &cutoff_id, err)) {
    sqlite3_close(db);
    return false;
  }
  std::string query =
      "SELECT COUNT(*) FROM sql_records WHERE status='skipped' AND manual_skip=0";
  if (!cutoff_ts.empty()) {
    query += " AND (ts > ? OR (ts = ? AND id > ?))";
  }
  sqlite3_stmt* st = nullptr;
  bool ok = sqlite3_prepare_v2(db, query.c_str(), -1, &st, nullptr) == SQLITE_OK;
  if (ok) {
    if (!cutoff_ts.empty()) {
      sqlite3_bind_text(st, 1, cutoff_ts.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(st, 2, cutoff_ts.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_int64(st, 3, static_cast<sqlite3_int64>(cutoff_id));
    }
    if (sqlite3_step(st) == SQLITE_ROW) {
      *count = sqlite3_column_int64(st, 0);
    } else {
      ok = false;
      if (err != nullptr) *err = sqlite3_errmsg(db);
    }
  } else if (err != nullptr) {
    *err = sqlite3_errmsg(db);
  }
  if (st != nullptr) sqlite3_finalize(st);
  sqlite3_close(db);
  return ok;
}

bool SqlStore::mark_manual_skip(int64_t id, bool* changed, std::string* err) {
  if (changed != nullptr) *changed = false;
  sqlite3* db = nullptr;
  if (path_.empty() || sqlite3_open_v2(path_.c_str(), &db,
                                       SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX,
                                       nullptr) != SQLITE_OK) {
    if (err != nullptr) *err = db != nullptr ? sqlite3_errmsg(db) : "sqlite open failed";
    if (db != nullptr) sqlite3_close(db);
    return false;
  }
  sqlite3_busy_timeout(db, 3000);
  sqlite3_stmt* st = nullptr;
  const char* sql =
      "UPDATE sql_records SET manual_skip=1, "
      "error=CASE WHEN error='' THEN '手动跳过：不再执行' "
      "ELSE '手动跳过：不再执行 · ' || error END "
      "WHERE id=? AND status='skipped' AND manual_skip=0";
  bool ok = sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK;
  if (ok) {
    sqlite3_bind_int64(st, 1, id);
    ok = sqlite3_step(st) == SQLITE_DONE;
    if (ok && changed != nullptr) *changed = sqlite3_changes(db) > 0;
    if (!ok && err != nullptr) *err = sqlite3_errmsg(db);
  } else if (err != nullptr) {
    *err = sqlite3_errmsg(db);
  }
  if (st != nullptr) sqlite3_finalize(st);
  sqlite3_close(db);
  return ok;
}

bool SqlStore::is_manual_skip(int64_t id, bool* out, std::string* err) {
  if (out == nullptr) return false;
  *out = false;
  sqlite3* db = nullptr;
  if (path_.empty() || sqlite3_open_v2(path_.c_str(), &db,
                                       SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX,
                                       nullptr) != SQLITE_OK) {
    if (err != nullptr) *err = db != nullptr ? sqlite3_errmsg(db) : "sqlite open failed";
    if (db != nullptr) sqlite3_close(db);
    return false;
  }
  sqlite3_busy_timeout(db, 3000);
  sqlite3_stmt* st = nullptr;
  bool ok = sqlite3_prepare_v2(
      db, "SELECT manual_skip FROM sql_records WHERE id=?", -1, &st,
      nullptr) == SQLITE_OK;
  if (ok) {
    sqlite3_bind_int64(st, 1, id);
    const int rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
      *out = sqlite3_column_int(st, 0) != 0;
    } else if (rc != SQLITE_DONE) {
      ok = false;
      if (err != nullptr) *err = sqlite3_errmsg(db);
    }
  } else if (err != nullptr) {
    *err = sqlite3_errmsg(db);
  }
  if (st != nullptr) sqlite3_finalize(st);
  sqlite3_close(db);
  return ok;
}

bool SqlStore::set_pending_cutoff_now(int64_t* ignored,
                                      std::string* cutoff_ts,
                                      std::string* err) {
  if (ignored != nullptr) *ignored = 0;
  if (cutoff_ts != nullptr) cutoff_ts->clear();
  sqlite3* db = nullptr;
  if (path_.empty() || sqlite3_open_v2(path_.c_str(), &db,
                                       SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX,
                                       nullptr) != SQLITE_OK) {
    if (err != nullptr) *err = db != nullptr ? sqlite3_errmsg(db) : "sqlite open failed";
    if (db != nullptr) sqlite3_close(db);
    return false;
  }
  sqlite3_busy_timeout(db, 3000);
  // Read the previous cutoff so `ignored` counts only rows that were still
  // pending (visible) before this clear-error action.
  std::string old_ts;
  int64_t old_id = 0;
  auto load_cutoff = [&]() -> bool {
    old_ts.clear();
    old_id = 0;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT value FROM sql_meta WHERE key=?",
                           -1, &st, nullptr) != SQLITE_OK) {
      if (err != nullptr) *err = sqlite3_errmsg(db);
      return false;
    }
    sqlite3_bind_text(st, 1, "pending_cutoff_ts", -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) {
      const unsigned char* t = sqlite3_column_text(st, 0);
      if (t != nullptr) old_ts = reinterpret_cast<const char*>(t);
    }
    sqlite3_finalize(st);
    st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT value FROM sql_meta WHERE key=?",
                           -1, &st, nullptr) != SQLITE_OK) {
      if (err != nullptr) *err = sqlite3_errmsg(db);
      return false;
    }
    sqlite3_bind_text(st, 1, "pending_cutoff_id", -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) {
      const unsigned char* t = sqlite3_column_text(st, 0);
      if (t != nullptr) old_id = std::strtoll(reinterpret_cast<const char*>(t), nullptr, 10);
    }
    sqlite3_finalize(st);
    return true;
  };
  if (!load_cutoff()) { sqlite3_close(db); return false; }

  int64_t old_pending = 0;
  {
    std::string q = "SELECT COUNT(*) FROM sql_records WHERE status='skipped' AND manual_skip=0";
    if (!old_ts.empty()) q += " AND (ts > ? OR (ts = ? AND id > ?))";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, q.c_str(), -1, &st, nullptr) != SQLITE_OK) {
      if (err != nullptr) *err = sqlite3_errmsg(db);
      sqlite3_close(db);
      return false;
    }
    int idx = 1;
    if (!old_ts.empty()) {
      sqlite3_bind_text(st, idx++, old_ts.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(st, idx++, old_ts.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_int64(st, idx++, static_cast<sqlite3_int64>(old_id));
    }
    if (sqlite3_step(st) == SQLITE_ROW) old_pending = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
  }

  const std::string now = iso8601_now();
  int64_t max_id = 0;
  {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT COALESCE(MAX(id),0) FROM sql_records",
                           -1, &st, nullptr) == SQLITE_OK) {
      if (sqlite3_step(st) == SQLITE_ROW) max_id = sqlite3_column_int64(st, 0);
      sqlite3_finalize(st);
    }
  }
  bool ok = sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK;
  if (ok) {
    sqlite3_stmt* st = nullptr;
    const char* upsert = "INSERT OR REPLACE INTO sql_meta(key,value) VALUES(?,?)";
    ok = sqlite3_prepare_v2(db, upsert, -1, &st, nullptr) == SQLITE_OK;
    if (ok) {
      sqlite3_bind_text(st, 1, "pending_cutoff_ts", -1, SQLITE_STATIC);
      sqlite3_bind_text(st, 2, now.c_str(), -1, SQLITE_TRANSIENT);
      ok = sqlite3_step(st) == SQLITE_DONE;
      if (!ok) { if (err != nullptr) *err = sqlite3_errmsg(db); }
      sqlite3_finalize(st);
      st = nullptr;
    } else if (err != nullptr) *err = sqlite3_errmsg(db);
    if (ok) {
      ok = sqlite3_prepare_v2(db, upsert, -1, &st, nullptr) == SQLITE_OK;
      if (ok) {
        const std::string id_str = std::to_string(max_id);
        sqlite3_bind_text(st, 1, "pending_cutoff_id", -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, id_str.c_str(), -1, SQLITE_TRANSIENT);
        ok = sqlite3_step(st) == SQLITE_DONE;
        if (!ok) { if (err != nullptr) *err = sqlite3_errmsg(db); }
        sqlite3_finalize(st);
      } else if (err != nullptr) *err = sqlite3_errmsg(db);
    }
    if (ok) {
      ok = sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK;
      if (!ok && err != nullptr) *err = sqlite3_errmsg(db);
    } else {
      sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    }
  } else if (err != nullptr) {
    *err = sqlite3_errmsg(db);
  }
  sqlite3_close(db);
  if (ok) {
    if (ignored != nullptr) *ignored = old_pending;
    if (cutoff_ts != nullptr) *cutoff_ts = now;
  }
  return ok;
}

bool SqlStore::mark_auto_skip(int64_t id, uint64_t replica_ms,
                              const std::string& reason,
                              std::string* err) {
  sqlite3* db = nullptr;
  if (path_.empty() || sqlite3_open_v2(path_.c_str(), &db,
                                       SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX,
                                       nullptr) != SQLITE_OK) {
    if (err != nullptr) *err = db != nullptr ? sqlite3_errmsg(db) : "sqlite open failed";
    if (db != nullptr) sqlite3_close(db);
    return false;
  }
  sqlite3_busy_timeout(db, 3000);
  sqlite3_stmt* st = nullptr;
  const char* sql =
      "UPDATE sql_records SET status='skipped', manual_skip=1, "
      "replica_ms=?, error=? WHERE id=?";
  bool ok = sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK;
  if (ok) {
    sqlite3_bind_int64(st, 1, static_cast<sqlite3_int64>(replica_ms));
    bind_text(st, 2, reason);
    sqlite3_bind_int64(st, 3, id);
    ok = sqlite3_step(st) == SQLITE_DONE;
    if (!ok && err != nullptr) *err = sqlite3_errmsg(db);
  } else if (err != nullptr) {
    *err = sqlite3_errmsg(db);
  }
  if (st != nullptr) sqlite3_finalize(st);
  sqlite3_close(db);
  return ok;
}

bool SqlStore::pending_cutoff(std::string* cutoff_ts, std::string* err) {
  if (cutoff_ts != nullptr) cutoff_ts->clear();
  sqlite3* db = nullptr;
  if (path_.empty() || sqlite3_open_v2(path_.c_str(), &db,
                                       SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX,
                                       nullptr) != SQLITE_OK) {
    if (err != nullptr) *err = db != nullptr ? sqlite3_errmsg(db) : "sqlite open failed";
    if (db != nullptr) sqlite3_close(db);
    return false;
  }
  sqlite3_busy_timeout(db, 3000);
  int64_t id = 0;
  const bool ok = load_pending_cutoff(db, cutoff_ts, &id, err);
  sqlite3_close(db);
  return ok;
}

bool SqlStore::ensure_pending_marker(std::string* cutoff_ts, bool* created,
                                     std::string* err) {
  if (cutoff_ts != nullptr) cutoff_ts->clear();
  if (created != nullptr) *created = false;
  sqlite3* db = nullptr;
  if (path_.empty() || sqlite3_open_v2(path_.c_str(), &db,
                                       SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX,
                                       nullptr) != SQLITE_OK) {
    if (err != nullptr) *err = db != nullptr ? sqlite3_errmsg(db) : "sqlite open failed";
    if (db != nullptr) sqlite3_close(db);
    return false;
  }
  sqlite3_busy_timeout(db, 3000);
  std::string ts;
  int64_t id = 0;
  const bool ok = load_pending_cutoff(db, &ts, &id, err);
  sqlite3_close(db);
  if (!ok) return false;
  if (!ts.empty()) {
    if (cutoff_ts != nullptr) *cutoff_ts = ts;
    return true;
  }
  bool ignored = false;
  bool set_ok = set_pending_cutoff_now(nullptr, cutoff_ts, err);
  if (set_ok && created != nullptr) *created = true;
  (void)ignored;
  return set_ok;
}

bool SqlStore::update_record_outcome(int64_t id, const std::string& status,
                                     uint64_t replica_ms,
                                     const std::string& error,
                                     std::string* err) {
  sqlite3* db = nullptr;
  if (path_.empty() || sqlite3_open_v2(path_.c_str(), &db,
                                       SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX,
                                       nullptr) != SQLITE_OK) {
    if (err != nullptr) *err = db != nullptr ? sqlite3_errmsg(db) : "sqlite open failed";
    if (db != nullptr) sqlite3_close(db);
    return false;
  }
  sqlite3_busy_timeout(db, 3000);
  sqlite3_stmt* st = nullptr;
  bool ok = sqlite3_prepare_v2(
      db, "UPDATE sql_records SET status=?, replica_ms=?, error=? WHERE id=?",
      -1, &st, nullptr) == SQLITE_OK;
  if (ok) {
    bind_text(st, 1, status);
    sqlite3_bind_int64(st, 2, static_cast<sqlite3_int64>(replica_ms));
    bind_text(st, 3, error);
    sqlite3_bind_int64(st, 4, id);
    ok = sqlite3_step(st) == SQLITE_DONE;
    if (!ok && err != nullptr) *err = sqlite3_errmsg(db);
  } else if (err != nullptr) {
    *err = sqlite3_errmsg(db);
  }
  if (st != nullptr) sqlite3_finalize(st);
  sqlite3_close(db);
  return ok;
}

bool SqlStore::analyze_locked(const std::string& range, SqlAnalysis* out,
                              std::string* err, int per_sql_limit,
                              bool group_sql) {
  if (read_db_ == nullptr) {
    if (err != nullptr) *err = "sqlite store is not open";
    return false;
  }
  SqlQueryFilter empty;
  const WhereClause where = build_where(empty, false, range);
  SqlAnalysis result;
  result.dropped = dropped_.load();

  // Totals, status, kind, table split, duration buckets, max in ONE scan.
  // The covering idx_sql_records_analytics index serves this query without
  // touching the big sql text/error columns.
  {
    const std::string sql =
        "SELECT COUNT(*),"
        "COALESCE(MAX(mysql_ms),0),"
        "COALESCE(SUM(CASE WHEN table_count > 1 THEN 1 ELSE 0 END),0),"
        "COALESCE(SUM(CASE WHEN table_count <= 1 THEN 1 ELSE 0 END),0),"
        "COALESCE(SUM(CASE WHEN status = 'success' THEN 1 ELSE 0 END),0),"
        "COALESCE(SUM(CASE WHEN status = 'inconsistent' THEN 1 ELSE 0 END),0),"
        "COALESCE(SUM(CASE WHEN status = 'row_order' THEN 1 ELSE 0 END),0),"
        "COALESCE(SUM(CASE WHEN status = 'error' THEN 1 ELSE 0 END),0),"
        "COALESCE(SUM(CASE WHEN status = 'skipped' THEN 1 ELSE 0 END),0),"
        "COALESCE(SUM(CASE WHEN kind = 'SELECT' THEN 1 ELSE 0 END),0),"
        "COALESCE(SUM(CASE WHEN kind = 'UPDATE' THEN 1 ELSE 0 END),0),"
        "COALESCE(SUM(CASE WHEN kind = 'INSERT' THEN 1 ELSE 0 END),0),"
        "COALESCE(SUM(CASE WHEN kind = 'DELETE' THEN 1 ELSE 0 END),0),"
        "COALESCE(SUM(CASE WHEN kind = 'DDL' THEN 1 ELSE 0 END),0),"
        "COALESCE(SUM(CASE WHEN kind = 'OTHER' THEN 1 ELSE 0 END),0),"
        "COALESCE(SUM(CASE WHEN mysql_ms < 100 THEN 1 ELSE 0 END),0),"
        "COALESCE(SUM(CASE WHEN mysql_ms >= 100 AND mysql_ms < 1000 "
        "THEN 1 ELSE 0 END),0),"
        "COALESCE(SUM(CASE WHEN mysql_ms >= 1000 AND mysql_ms < 5000 "
        "THEN 1 ELSE 0 END),0),"
        "COALESCE(SUM(CASE WHEN mysql_ms >= 5000 AND mysql_ms < 10000 "
        "THEN 1 ELSE 0 END),0),"
        "COALESCE(SUM(CASE WHEN mysql_ms >= 10000 THEN 1 ELSE 0 END),0),"
        "COALESCE(MAX(replica_ms),0),"
        "COALESCE(SUM(CASE WHEN replica_ms < 100 THEN 1 ELSE 0 END),0),"
        "COALESCE(SUM(CASE WHEN replica_ms >= 100 AND replica_ms < 1000 "
        "THEN 1 ELSE 0 END),0),"
        "COALESCE(SUM(CASE WHEN replica_ms >= 1000 AND replica_ms < 5000 "
        "THEN 1 ELSE 0 END),0),"
        "COALESCE(SUM(CASE WHEN replica_ms >= 5000 AND replica_ms < 10000 "
        "THEN 1 ELSE 0 END),0),"
        "COALESCE(SUM(CASE WHEN replica_ms >= 10000 THEN 1 ELSE 0 END),0),"
        "COALESCE(SUM(CASE WHEN status = 'tolerated' THEN 1 ELSE 0 END),0)"
        " FROM sql_records" +
        (where.sql.empty() ? "" : " WHERE " + where.sql);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(read_db_, sql.c_str(), -1, &stmt, nullptr) !=
        SQLITE_OK) {
      if (err != nullptr) *err = sqlite3_errmsg(read_db_);
      return false;
    }
    for (std::size_t i = 0; i < where.args.size(); ++i) {
      bind_text(stmt, static_cast<int>(i + 1), where.args[i]);
    }
    if (sqlite3_step(stmt) == SQLITE_ROW) {
      result.total = static_cast<uint64_t>(sqlite3_column_int64(stmt, 0));
      result.max_ms = static_cast<uint64_t>(sqlite3_column_int64(stmt, 1));
      result.multi_table = static_cast<uint64_t>(sqlite3_column_int64(stmt, 2));
      result.single_table = static_cast<uint64_t>(sqlite3_column_int64(stmt, 3));
      for (int i = 0; i < 5; ++i) {
        result.status_counts[i] =
            static_cast<uint64_t>(sqlite3_column_int64(stmt, 4 + i));
      }
      result.status_counts[5] =
          static_cast<uint64_t>(sqlite3_column_int64(stmt, 26));
      for (int i = 0; i < 6; ++i) {
        result.kind_counts[i] =
            static_cast<uint64_t>(sqlite3_column_int64(stmt, 9 + i));
      }
      for (int i = 0; i < 5; ++i) {
        result.duration_buckets[i] =
            static_cast<uint64_t>(sqlite3_column_int64(stmt, 15 + i));
      }
      result.replica_total = result.total;
      result.replica_max_ms =
          static_cast<uint64_t>(sqlite3_column_int64(stmt, 20));
      for (int i = 0; i < 5; ++i) {
        result.replica_duration_buckets[i] =
            static_cast<uint64_t>(sqlite3_column_int64(stmt, 21 + i));
      }
      for (int i = 0; i < 6; ++i) result.replica_status_counts[i] = result.status_counts[i];
      for (int i = 0; i < 6; ++i) result.replica_kind_counts[i] = result.kind_counts[i];
      result.replica_single_table = result.single_table;
      result.replica_multi_table = result.multi_table;
    }
    sqlite3_finalize(stmt);
  }

  // p50 / p95 via nearest-rank.
  auto percentile_for = [&](int pct, const std::string& metric,
                            const std::string& index_name) -> uint64_t {
    if (result.total == 0) return 0;
    const uint64_t rank =
        (result.total * static_cast<uint64_t>(pct) + 99) / 100;
    const uint64_t offset = rank > 0 ? rank - 1 : 0;
    const std::string sql =
        std::string("SELECT ") + metric + " FROM sql_records INDEXED BY " + index_name +
        (where.sql.empty() ? "" : " WHERE " + where.sql) +
        " ORDER BY " + metric + " ASC LIMIT 1 OFFSET ?";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(read_db_, sql.c_str(), -1, &stmt, nullptr) !=
        SQLITE_OK) {
      return 0;
    }
    for (std::size_t i = 0; i < where.args.size(); ++i) {
      bind_text(stmt, static_cast<int>(i + 1), where.args[i]);
    }
    sqlite3_bind_int64(stmt, static_cast<int>(where.args.size() + 1),
                       static_cast<sqlite3_int64>(offset));
    uint64_t value = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
      value = static_cast<uint64_t>(sqlite3_column_int64(stmt, 0));
    }
    sqlite3_finalize(stmt);
    return value;
  };
  result.p50_ms = percentile_for(50, "mysql_ms", "idx_sql_records_ms_id_ts");
  result.p95_ms = percentile_for(95, "mysql_ms", "idx_sql_records_ms_id_ts");
  result.replica_p50_ms =
      percentile_for(50, "replica_ms", "idx_sql_records_replica_ms_id_ts");
  result.replica_p95_ms =
      percentile_for(95, "replica_ms", "idx_sql_records_replica_ms_id_ts");

  // Top slow statements. With group_sql, collapse each normalized SQL
  // template into one group row (representative = slowest occurrence) and
  // keep its occurrence count/min/avg/max latency. Otherwise, with
  // per_sql_limit > 0, cap each template so repeated queries with different
  // literal values do not fill the whole ranking.
  auto top_slow_for = [&](const std::string& metric, const std::string& index_name,
                          std::vector<SqlRecordRow>* dst) {
    const std::string base =
        std::string("SELECT ") + kSelectColumns +
        " FROM sql_records INDEXED BY " + index_name +
        (where.sql.empty() ? "" : " WHERE " + where.sql);
    std::string sql;
    if (group_sql) {
      const std::string fp = "uvdb_sql_fingerprint(sql)";
      const std::string inner =
          std::string("SELECT ") + kSelectColumns +
          ", COUNT(*) OVER (PARTITION BY " + fp + ") AS uvdb_gcount"
          ", AVG(CAST(" + metric + " AS REAL)) OVER (PARTITION BY " + fp +
          ") AS uvdb_gavg"
          ", MIN(" + metric + ") OVER (PARTITION BY " + fp + ") AS uvdb_gmin"
          ", MAX(" + metric + ") OVER (PARTITION BY " + fp + ") AS uvdb_gmax"
          ", ROW_NUMBER() OVER (PARTITION BY " + fp + " ORDER BY " + metric +
          " DESC, id DESC) AS uvdb_rn FROM sql_records INDEXED BY " +
          index_name + (where.sql.empty() ? "" : " WHERE " + where.sql);
      sql = std::string("SELECT ") + kSelectColumns +
            ", uvdb_gcount, uvdb_gavg, uvdb_gmin, uvdb_gmax FROM (" + inner +
            ") AS uvdb_grouped WHERE uvdb_rn = 1 ORDER BY " + metric +
            " DESC, id DESC LIMIT 10";
    } else if (per_sql_limit > 0) {
      const std::string inner =
          std::string("SELECT ") + kSelectColumns +
          ", ROW_NUMBER() OVER (PARTITION BY uvdb_sql_fingerprint(sql)"
          " ORDER BY " +
          metric + " DESC, id DESC) AS uvdb_rn FROM sql_records INDEXED BY " +
          index_name + (where.sql.empty() ? "" : " WHERE " + where.sql);
      sql = std::string("SELECT ") + kSelectColumns + " FROM (" + inner +
            ") AS uvdb_grouped WHERE uvdb_rn <= " +
            std::to_string(per_sql_limit) + " ORDER BY " + metric +
            " DESC, id DESC LIMIT 10";
    } else {
      sql = base + " ORDER BY " + metric + " DESC, id DESC LIMIT 10";
    }
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(read_db_, sql.c_str(), -1, &stmt, nullptr) ==
        SQLITE_OK) {
      for (std::size_t i = 0; i < where.args.size(); ++i) {
        bind_text(stmt, static_cast<int>(i + 1), where.args[i]);
      }
      while (sqlite3_step(stmt) == SQLITE_ROW) {
        SqlRecordRow row;
        row.id = sqlite3_column_int64(stmt, 0);
        row.record = read_record_from(stmt, 1);
        if (group_sql) {
          row.group_count =
              static_cast<uint64_t>(sqlite3_column_int64(stmt, 20));
          row.group_avg_ms = static_cast<uint64_t>(
              sqlite3_column_double(stmt, 21) + 0.5);
          row.group_min_ms =
              static_cast<uint64_t>(sqlite3_column_int64(stmt, 22));
          row.group_max_ms =
              static_cast<uint64_t>(sqlite3_column_int64(stmt, 23));
          row.group_key = SqlStore::sql_fingerprint(row.record.sql);
        }
        dst->push_back(std::move(row));
      }
      sqlite3_finalize(stmt);
    }
  };
  top_slow_for("mysql_ms", "idx_sql_records_ms_id_ts", &result.top_slow);
  top_slow_for("replica_ms", "idx_sql_records_replica_ms_id_ts",
               &result.replica_top_slow);

  if (out != nullptr) *out = std::move(result);
  return true;
}

bool SqlStore::analyze(const std::string& range, SqlAnalysis* out,
                       std::string* err, int per_sql_limit, bool group_sql) {
  std::lock_guard<std::mutex> lock(read_mu_);
  if (read_db_ == nullptr) {
    if (err != nullptr) *err = "sqlite store is not open";
    return false;
  }
  return analyze_locked(range, out, err, per_sql_limit, group_sql);
}

bool SqlStore::set_table_state(const std::string& table,
                               const std::string& state,
                               const std::string& detail,
                               const std::string& payload,
                               std::string* err) {
  if (path_.empty() || table.empty()) return false;
  sqlite3* db = nullptr;
  if (sqlite3_open_v2(path_.c_str(), &db,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                          SQLITE_OPEN_FULLMUTEX,
                      nullptr) != SQLITE_OK) {
    if (err != nullptr) *err = db != nullptr ? sqlite3_errmsg(db) : "sqlite open failed";
    if (db != nullptr) sqlite3_close(db);
    return false;
  }
  sqlite3_busy_timeout(db, 5000);
  std::string ierr;
  exec_sql(db,
           "CREATE TABLE IF NOT EXISTS replica_table_state ("
           "table_name TEXT PRIMARY KEY,"
           "state TEXT NOT NULL DEFAULT 'unknown',"
           "detail TEXT NOT NULL DEFAULT '',"
           "updated_ts TEXT NOT NULL DEFAULT '',"
           "payload TEXT NOT NULL DEFAULT '{}')",
           &ierr);
  sqlite3_stmt* st = nullptr;
  bool ok = sqlite3_prepare_v2(
                db,
                "INSERT OR REPLACE INTO replica_table_state "
                "(table_name, state, detail, updated_ts, payload) "
                "VALUES (?, ?, ?, ?, ?)",
                -1, &st, nullptr) == SQLITE_OK;
  if (ok) {
    bind_text(st, 1, table);
    bind_text(st, 2, state);
    bind_text(st, 3, detail);
    bind_text(st, 4, iso8601_now());
    bind_text(st, 5, payload.empty() ? std::string("{}") : payload);
    ok = sqlite3_step(st) == SQLITE_DONE;
    if (!ok && err != nullptr) *err = sqlite3_errmsg(db);
  } else if (err != nullptr) {
    *err = sqlite3_errmsg(db);
  }
  if (st != nullptr) sqlite3_finalize(st);
  sqlite3_close(db);
  return ok;
}

bool SqlStore::list_table_states(std::vector<TableSyncState>* out,
                                 std::string* err) {
  if (out == nullptr) return false;
  out->clear();
  if (path_.empty()) return false;
  sqlite3* db = nullptr;
  if (sqlite3_open_v2(path_.c_str(), &db,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX,
                      nullptr) != SQLITE_OK) {
    if (err != nullptr) *err = db != nullptr ? sqlite3_errmsg(db) : "sqlite open failed";
    if (db != nullptr) sqlite3_close(db);
    return false;
  }
  sqlite3_busy_timeout(db, 5000);
  sqlite3_stmt* st = nullptr;
  bool ok = sqlite3_prepare_v2(
                db,
                "SELECT table_name, state, detail, updated_ts, payload "
                "FROM replica_table_state ORDER BY table_name",
                -1, &st, nullptr) == SQLITE_OK;
  if (ok) {
    while (sqlite3_step(st) == SQLITE_ROW) {
      TableSyncState s;
      s.table = column_text(st, 0);
      s.state = column_text(st, 1);
      s.detail = column_text(st, 2);
      s.updated_ts = column_text(st, 3);
      s.payload = column_text(st, 4);
      out->push_back(std::move(s));
    }
  } else if (err != nullptr) {
    *err = sqlite3_errmsg(db);
  }
  if (st != nullptr) sqlite3_finalize(st);
  sqlite3_close(db);
  return ok;
}


int64_t SqlStore::max_record_id() {
  std::lock_guard<std::mutex> lock(read_mu_);
  if (read_db_ == nullptr) return 0;
  sqlite3_stmt* st = nullptr;
  int64_t max_id = 0;
  if (sqlite3_prepare_v2(read_db_, "SELECT COALESCE(MAX(id),0) FROM sql_records",
                         -1, &st, nullptr) == SQLITE_OK) {
    if (sqlite3_step(st) == SQLITE_ROW) max_id = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
  }
  return max_id;
}

bool SqlStore::compare_query(const SqlCompareFilter& filter, int64_t after_id,
                             int max_rows, SqlComparePage* out,
                             std::string* err) {
  if (out == nullptr) return false;
  *out = SqlComparePage();
  std::lock_guard<std::mutex> lock(read_mu_);
  if (read_db_ == nullptr) {
    if (err != nullptr) *err = "sqlite store is not open";
    return false;
  }
  SqlQueryFilter qf;
  qf.kind = filter.kind;
  qf.status = filter.status;
  qf.q = filter.q;
  qf.range = filter.range;
  qf.group_key = filter.group_key;
  WhereClause where = build_where(qf, true, "");
  auto add = [&](const std::string& cond) {
    if (!where.sql.empty()) where.sql += " AND ";
    where.sql += cond;
  };
  add("mysql_ms > 0 AND replica_ms > 0");
  if (filter.status.empty()) {
    add("status IN ('success','inconsistent','row_order')");
  }
  if (filter.faster == "primary") {
    add("mysql_ms < replica_ms");
  } else if (filter.faster == "replica") {
    add("replica_ms < mysql_ms");
  }
  if (std::isfinite(filter.min_pct) && filter.min_pct > 0.0) {
    std::ostringstream num;
    num << filter.min_pct;
    add("(CAST(ABS(mysql_ms - replica_ms) AS REAL) * 100.0 / "
        "MIN(mysql_ms, replica_ms)) >= " + num.str());
  }
  if (filter.min_diff_ms > 0) {
    add("ABS(mysql_ms - replica_ms) >= " + std::to_string(filter.min_diff_ms));
  }
  std::string basis = "MAX(mysql_ms, replica_ms)";
  if (filter.latency_basis == "fast") basis = "MIN(mysql_ms, replica_ms)";
  else if (filter.latency_basis == "primary") basis = "mysql_ms";
  else if (filter.latency_basis == "replica") basis = "replica_ms";
  if (filter.min_ms > 0) {
    add(basis + " >= " + std::to_string(filter.min_ms));
  }
  if (filter.max_ms > 0) {
    add(basis + " <= " + std::to_string(filter.max_ms));
  }
  if (!filter.ids.empty()) {
    std::string in = "id IN (";
    for (std::size_t i = 0; i < filter.ids.size(); ++i) {
      if (i) in += ",";
      in += std::to_string(filter.ids[i]);
    }
    in += ")";
    add(in);
  }
  if (after_id > 0) {
    add("id > " + std::to_string(after_id));
  }
  if (where.sql.empty()) where.sql = "1=1";

  int per_sql_limit = filter.per_sql_limit;
  if (per_sql_limit < 0) per_sql_limit = 0;
  if (per_sql_limit > 100) per_sql_limit = 100;
  // A group_key request expands one group into its member rows; grouping
  // takes precedence over per-template caps.
  const bool grouped = filter.group_sql && filter.group_key.empty();
  auto run_count = [&]() -> int64_t {
    sqlite3_stmt* st = nullptr;
    int64_t total = 0;
    std::string sql = "SELECT COUNT(*) FROM sql_records WHERE " + where.sql;
    if (grouped) {
      sql = "SELECT COUNT(DISTINCT uvdb_sql_fingerprint(sql)) FROM "
            "sql_records WHERE " +
            where.sql;
    } else if (per_sql_limit > 0) {
      sql = "SELECT COUNT(*) FROM (SELECT id, ROW_NUMBER() OVER "
            "(PARTITION BY uvdb_sql_fingerprint(sql) ORDER BY "
            "ABS(mysql_ms - replica_ms) DESC, id DESC) AS uvdb_rn "
            "FROM sql_records WHERE " +
            where.sql + ") WHERE uvdb_rn <= " +
            std::to_string(per_sql_limit);
    }
    if (sqlite3_prepare_v2(read_db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
      return -1;
    }
    for (std::size_t i = 0; i < where.args.size(); ++i) {
      bind_text(st, static_cast<int>(i + 1), where.args[i]);
    }
    if (sqlite3_step(st) == SQLITE_ROW) total = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return total;
  };
  const int64_t total = run_count();
  if (total < 0) {
    if (err != nullptr) *err = sqlite3_errmsg(read_db_);
    return false;
  }
  out->total = total;

  int limit = filter.limit;
  int offset = filter.offset;
  if (after_id > 0) {
    limit = max_rows > 0 ? max_rows : 1000;
    offset = 0;
  } else {
    if (limit <= 0) limit = 100;
    if (limit > 5000) limit = 5000;
    if (max_rows > 0 && limit > max_rows) limit = max_rows;
    if (offset < 0) offset = 0;
  }
  std::string sql;
  if (grouped) {
    const std::string fp = "uvdb_sql_fingerprint(sql)";
    const std::string inner =
        std::string("SELECT ") + kSelectColumns +
        ", COUNT(*) OVER (PARTITION BY " + fp + ") AS uvdb_gcount"
        ", MAX(ABS(mysql_ms - replica_ms)) OVER (PARTITION BY " + fp +
        ") AS uvdb_gmaxdiff"
        ", AVG(ABS(mysql_ms - replica_ms)) OVER (PARTITION BY " + fp +
        ") AS uvdb_gavgdiff"
        ", ROW_NUMBER() OVER (PARTITION BY " + fp +
        " ORDER BY ABS(mysql_ms - replica_ms) DESC, id DESC) AS uvdb_rn "
        "FROM sql_records WHERE " +
        where.sql + ") AS uvdb_grouped WHERE uvdb_rn = 1 ORDER BY "
        "ABS(mysql_ms - replica_ms) DESC, id DESC LIMIT " +
        std::to_string(limit) + " OFFSET " + std::to_string(offset);
    sql = std::string("SELECT ") + kSelectColumns +
          ", uvdb_gcount, uvdb_gmaxdiff, uvdb_gavgdiff FROM (" + inner;
  } else if (per_sql_limit > 0) {
    sql = std::string("SELECT ") + kSelectColumns +
          " FROM (SELECT " + kSelectColumns +
          ", ROW_NUMBER() OVER (PARTITION BY uvdb_sql_fingerprint(sql) "
          "ORDER BY ABS(mysql_ms - replica_ms) DESC, id DESC) AS uvdb_rn "
          "FROM sql_records WHERE " +
          where.sql + ") AS uvdb_grouped WHERE uvdb_rn <= " +
          std::to_string(per_sql_limit) +
          " ORDER BY ABS(mysql_ms - replica_ms) DESC, id DESC LIMIT " +
          std::to_string(limit) + " OFFSET " + std::to_string(offset);
  } else {
    sql = std::string("SELECT ") + kSelectColumns + " FROM sql_records WHERE " +
          where.sql + " ORDER BY ABS(mysql_ms - replica_ms) DESC, id DESC LIMIT " +
          std::to_string(limit) + " OFFSET " + std::to_string(offset);
  }
  sqlite3_stmt* st = nullptr;
  if (sqlite3_prepare_v2(read_db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
    if (err != nullptr) *err = sqlite3_errmsg(read_db_);
    return false;
  }
  for (std::size_t i = 0; i < where.args.size(); ++i) {
    bind_text(st, static_cast<int>(i + 1), where.args[i]);
  }
  while (sqlite3_step(st) == SQLITE_ROW) {
    SqlCompareRow row;
    row.id = sqlite3_column_int64(st, 0);
    row.record = read_record_from(st, 1);
    row.diff_ms = row.record.mysql_ms >= row.record.replica_ms
                      ? row.record.mysql_ms - row.record.replica_ms
                      : row.record.replica_ms - row.record.mysql_ms;
    row.faster_side = row.record.mysql_ms < row.record.replica_ms
                          ? "primary"
                          : (row.record.replica_ms < row.record.mysql_ms ? "replica" : "equal");
    row.faster_ms = std::min(row.record.mysql_ms, row.record.replica_ms);
    row.slower_ms = std::max(row.record.mysql_ms, row.record.replica_ms);
    row.pct = row.faster_ms > 0
                  ? static_cast<double>(row.diff_ms) * 100.0 /
                        static_cast<double>(row.faster_ms)
                  : 0.0;
    if (grouped) {
      row.group_count =
          static_cast<uint64_t>(sqlite3_column_int64(st, 20));
      row.group_key = SqlStore::sql_fingerprint(row.record.sql);
      row.group_max_diff_ms =
          static_cast<uint64_t>(sqlite3_column_int64(st, 21));
      row.group_avg_diff_ms = sqlite3_column_double(st, 22);
    }
    out->rows.push_back(std::move(row));
  }
  sqlite3_finalize(st);
  return true;
}

bool SqlStore::timeseries_query(const SqlTimeseriesFilter& filter,
                                int64_t after_id,
                                std::vector<SqlTimeseriesAggRow>* out,
                                int64_t* max_id, std::string* err) {
  if (out == nullptr) return false;
  out->clear();
  if (max_id != nullptr) *max_id = 0;
  std::lock_guard<std::mutex> lock(read_mu_);
  if (read_db_ == nullptr) {
    if (err != nullptr) *err = "sqlite store is not open";
    return false;
  }
  int64_t snapshot_max = 0;
  {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(read_db_, "SELECT COALESCE(MAX(id),0) FROM sql_records",
                           -1, &st, nullptr) == SQLITE_OK) {
      if (sqlite3_step(st) == SQLITE_ROW) snapshot_max = sqlite3_column_int64(st, 0);
      sqlite3_finalize(st);
    }
  }
  if (max_id != nullptr) *max_id = snapshot_max;
  if (after_id < 0) after_id = 0;
  if (after_id >= snapshot_max) return true;

  SqlQueryFilter qf;
  qf.range = filter.range;
  qf.q = filter.q;
  WhereClause where = build_where(qf, true, "");
  std::vector<std::string> bind;
  auto add = [&](const std::string& cond) {
    if (!where.sql.empty()) where.sql += " AND ";
    where.sql += cond;
  };
  if (filter.from_sec > 0) {
    add("ts >= ?");
    bind.push_back(epoch_to_iso_utc(filter.from_sec, false));
  }
  if (filter.to_sec > 0) {
    add("ts <= ?");
    bind.push_back(epoch_to_iso_utc(filter.to_sec, true));
  }
  if (!filter.kinds.empty()) {
    std::string cond = "kind IN (";
    for (std::size_t i = 0; i < filter.kinds.size(); ++i) {
      if (i) cond += ",";
      cond += "?";
      bind.push_back(filter.kinds[i]);
    }
    cond += ")";
    add(cond);
  }
  if (!filter.status.empty()) {
    std::vector<std::string> statuses;
    std::string cur;
    for (char c : filter.status) {
      if (c == ',') {
        if (!cur.empty()) statuses.push_back(cur);
        cur.clear();
      } else if (!std::isspace(static_cast<unsigned char>(c))) {
        cur.push_back(c);
      }
    }
    if (!cur.empty()) statuses.push_back(cur);
    if (!statuses.empty()) {
      std::string cond = "status IN (";
      for (std::size_t i = 0; i < statuses.size(); ++i) {
        if (i) cond += ",";
        cond += "?";
        bind.push_back(statuses[i]);
      }
      cond += ")";
      add(cond);
    }
  }
  std::string metric = "mysql_ms";
  if (filter.metric == "replica_ms") metric = "replica_ms";
  else if (filter.metric == "diff_ms") metric = "ABS(mysql_ms - replica_ms)";
  if (filter.min_ms > 0) add(metric + " >= " + std::to_string(filter.min_ms));
  if (filter.max_ms > 0) add(metric + " <= " + std::to_string(filter.max_ms));
  if (after_id > 0) add("id > " + std::to_string(after_id));
  add("id <= " + std::to_string(snapshot_max));
  if (where.sql.empty()) where.sql = "1=1";

  uint64_t bucket = filter.bucket > 0 ? filter.bucket : 1;
  std::string bucket_expr;
  if (filter.id_mode) {
    bucket_expr = "(id / " + std::to_string(bucket) + ") * " + std::to_string(bucket);
  } else {
    bucket_expr =
        "(CAST(strftime('%s', replace(substr(ts,1,19),'T',' ')) AS INTEGER) / " +
        std::to_string(bucket) + ") * " + std::to_string(bucket);
  }
  const std::string sql =
      "SELECT " + bucket_expr + " AS b, kind, COUNT(*), "
      "COALESCE(SUM(CAST(" + metric + " AS REAL)),0), "
      "COALESCE(MAX(" + metric + "),0) FROM sql_records WHERE " + where.sql +
      " GROUP BY b, kind ORDER BY b";
  sqlite3_stmt* st = nullptr;
  if (sqlite3_prepare_v2(read_db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
    if (err != nullptr) *err = sqlite3_errmsg(read_db_);
    return false;
  }
  for (std::size_t i = 0; i < where.args.size(); ++i) {
    bind_text(st, static_cast<int>(i + 1), where.args[i]);
  }
  for (std::size_t i = 0; i < bind.size(); ++i) {
    bind_text(st, static_cast<int>(where.args.size() + i + 1), bind[i]);
  }
  while (sqlite3_step(st) == SQLITE_ROW) {
    SqlTimeseriesAggRow row;
    row.bucket = sqlite3_column_int64(st, 0);
    row.kind = column_text(st, 1);
    row.count = static_cast<uint64_t>(sqlite3_column_int64(st, 2));
    row.sum_ms = sqlite3_column_double(st, 3);
    row.max_ms = static_cast<uint64_t>(sqlite3_column_int64(st, 4));
    out->push_back(std::move(row));
  }
  sqlite3_finalize(st);
  return true;
}

bool SqlStore::timeseries_samples(const SqlTimeseriesFilter& filter,
                                  int64_t bucket, int limit,
                                  std::vector<SqlRecordRow>* out,
                                  std::string* err) {
  if (out == nullptr) return false;
  out->clear();
  std::lock_guard<std::mutex> lock(read_mu_);
  if (read_db_ == nullptr) {
    if (err != nullptr) *err = "sqlite store is not open";
    return false;
  }
  if (limit <= 0) limit = 20;
  if (limit > 200) limit = 200;
  uint64_t span = filter.bucket > 0 ? filter.bucket : 1;
  SqlQueryFilter qf;
  qf.range = filter.range;
  qf.q = filter.q;
  WhereClause where = build_where(qf, true, "");
  std::vector<std::string> bind;
  auto add = [&](const std::string& cond) {
    if (!where.sql.empty()) where.sql += " AND ";
    where.sql += cond;
  };
  if (filter.from_sec > 0) {
    add("ts >= ?");
    bind.push_back(epoch_to_iso_utc(filter.from_sec, false));
  }
  if (filter.to_sec > 0) {
    add("ts <= ?");
    bind.push_back(epoch_to_iso_utc(filter.to_sec, true));
  }
  if (!filter.kinds.empty()) {
    std::string cond = "kind IN (";
    for (std::size_t i = 0; i < filter.kinds.size(); ++i) {
      if (i) cond += ",";
      cond += "?";
      bind.push_back(filter.kinds[i]);
    }
    cond += ")";
    add(cond);
  }
  if (!filter.status.empty()) {
    std::vector<std::string> statuses;
    std::string cur;
    for (char c : filter.status) {
      if (c == ',') {
        if (!cur.empty()) statuses.push_back(cur);
        cur.clear();
      } else if (!std::isspace(static_cast<unsigned char>(c))) {
        cur.push_back(c);
      }
    }
    if (!cur.empty()) statuses.push_back(cur);
    if (!statuses.empty()) {
      std::string cond = "status IN (";
      for (std::size_t i = 0; i < statuses.size(); ++i) {
        if (i) cond += ",";
        cond += "?";
        bind.push_back(statuses[i]);
      }
      cond += ")";
      add(cond);
    }
  }
  if (filter.id_mode) {
    add("id >= " + std::to_string(bucket) + " AND id < " +
        std::to_string(bucket + static_cast<int64_t>(span)));
  } else {
    const std::string epoch =
        "CAST(strftime('%s', replace(substr(ts,1,19),'T',' ')) AS INTEGER)";
    add(epoch + " >= " + std::to_string(bucket) + " AND " + epoch + " < " +
        std::to_string(bucket + static_cast<int64_t>(span)));
  }
  if (where.sql.empty()) where.sql = "1=1";
  const std::string sql =
      std::string("SELECT ") + kSelectColumns + " FROM sql_records WHERE " +
      where.sql + " ORDER BY mysql_ms DESC, id DESC LIMIT " +
      std::to_string(limit);
  sqlite3_stmt* st = nullptr;
  if (sqlite3_prepare_v2(read_db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
    if (err != nullptr) *err = sqlite3_errmsg(read_db_);
    return false;
  }
  for (std::size_t i = 0; i < where.args.size(); ++i) {
    bind_text(st, static_cast<int>(i + 1), where.args[i]);
  }
  for (std::size_t i = 0; i < bind.size(); ++i) {
    bind_text(st, static_cast<int>(where.args.size() + i + 1), bind[i]);
  }
  while (sqlite3_step(st) == SQLITE_ROW) {
    SqlRecordRow row;
    row.id = sqlite3_column_int64(st, 0);
    row.record = read_record_from(st, 1);
    out->push_back(std::move(row));
  }
  sqlite3_finalize(st);
  return true;
}

bool SqlStore::export_analysis_rows(const std::string& range,
                                    int record_limit, int top_limit,
                                    SqlAnalysisExportRows* out,
                                    std::string* err) {
  if (out == nullptr) return false;
  *out = SqlAnalysisExportRows();
  if (record_limit <= 0) record_limit = 1000;
  if (record_limit > 10000) record_limit = 10000;
  if (top_limit <= 0) top_limit = 200;
  if (top_limit > 2000) top_limit = 2000;
  std::lock_guard<std::mutex> lock(read_mu_);
  if (read_db_ == nullptr) {
    if (err != nullptr) *err = "sqlite store is not open";
    return false;
  }
  SqlQueryFilter qf;
  qf.range = range;
  WhereClause base = build_where(qf, true, "");
  auto combined = [&](const std::string& extra) {
    std::string w = base.sql;
    if (!extra.empty()) {
      if (!w.empty()) w += " AND ";
      w += extra;
    }
    return w;
  };
  auto count_rows = [&](const std::string& extra, int64_t* count) -> bool {
    const std::string where = combined(extra);
    const std::string sql = "SELECT COUNT(*) FROM sql_records" +
                            (where.empty() ? "" : " WHERE " + where);
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(read_db_, sql.c_str(), -1, &st, nullptr) !=
        SQLITE_OK) {
      if (err != nullptr) *err = sqlite3_errmsg(read_db_);
      return false;
    }
    for (std::size_t i = 0; i < base.args.size(); ++i) {
      bind_text(st, static_cast<int>(i + 1), base.args[i]);
    }
    *count = 0;
    if (sqlite3_step(st) == SQLITE_ROW) *count = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return true;
  };
  auto load_rows = [&](const std::string& extra, const std::string& order,
                       int lim, std::vector<SqlRecordRow>* rows) -> bool {
    const std::string where = combined(extra);
    const std::string sql = std::string("SELECT ") + kSelectColumns +
                            " FROM sql_records" +
                            (where.empty() ? "" : " WHERE " + where) +
                            " ORDER BY " + order + " LIMIT " +
                            std::to_string(lim);
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(read_db_, sql.c_str(), -1, &st, nullptr) !=
        SQLITE_OK) {
      if (err != nullptr) *err = sqlite3_errmsg(read_db_);
      return false;
    }
    for (std::size_t i = 0; i < base.args.size(); ++i) {
      bind_text(st, static_cast<int>(i + 1), base.args[i]);
    }
    rows->clear();
    while (sqlite3_step(st) == SQLITE_ROW) {
      SqlRecordRow row;
      row.id = sqlite3_column_int64(st, 0);
      row.record = read_record_from(st, 1);
      rows->push_back(std::move(row));
    }
    sqlite3_finalize(st);
    return true;
  };
  if (!count_rows("", &out->total_records) ||
      !count_rows("replica_ms > 0", &out->total_replica_slowest) ||
      !count_rows("mysql_ms > 0 AND replica_ms > mysql_ms",
                  &out->total_replica_slower_than_primary) ||
      !count_rows("status IN ('error','inconsistent','row_order','tolerated')",
                  &out->total_problem_status)) {
    return false;
  }
  if (!load_rows("", "id DESC", record_limit, &out->recent_records) ||
      !load_rows("replica_ms > 0", "replica_ms DESC, id DESC", top_limit,
                 &out->replica_slowest) ||
      !load_rows("mysql_ms > 0 AND replica_ms > mysql_ms",
                 "(replica_ms - mysql_ms) DESC, id DESC", top_limit,
                 &out->replica_slower_than_primary) ||
      !load_rows("status IN ('error','inconsistent','row_order','tolerated')",
                 "CASE status WHEN 'error' THEN 0 WHEN 'inconsistent' THEN 1 "
                 "WHEN 'row_order' THEN 2 ELSE 3 END, replica_ms DESC, id DESC",
                 top_limit, &out->problem_status)) {
    return false;
  }
  return true;
}

bool SqlStore::insert_manual_run(ManualSqlRun* run, std::string* err) {
  if (run == nullptr || path_.empty()) return false;
  sqlite3* db = nullptr;
  if (sqlite3_open_v2(path_.c_str(), &db,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                          SQLITE_OPEN_FULLMUTEX,
                      nullptr) != SQLITE_OK) {
    if (err != nullptr) *err = db != nullptr ? sqlite3_errmsg(db) : "sqlite open failed";
    if (db != nullptr) sqlite3_close(db);
    return false;
  }
  sqlite3_busy_timeout(db, 5000);
  std::string ierr;
  exec_sql(db,
           "CREATE TABLE IF NOT EXISTS manual_sql_runs ("
           "id INTEGER PRIMARY KEY AUTOINCREMENT,"
           "ts TEXT NOT NULL,mode TEXT NOT NULL DEFAULT 'custom',"
           "source_id INTEGER NOT NULL DEFAULT 0,sql TEXT NOT NULL,"
           "read_only INTEGER NOT NULL DEFAULT 0,"
           "confirmed_write INTEGER NOT NULL DEFAULT 0,"
           "db TEXT NOT NULL DEFAULT '',"
           "primary_ok INTEGER NOT NULL DEFAULT 0,"
           "primary_ms INTEGER NOT NULL DEFAULT 0,"
           "replica_ok INTEGER NOT NULL DEFAULT 0,"
           "replica_ms INTEGER NOT NULL DEFAULT 0,"
           "rows_equal INTEGER NOT NULL DEFAULT 0,"
           "summary TEXT NOT NULL DEFAULT '',error TEXT NOT NULL DEFAULT '',"
           "primary_pid INTEGER NOT NULL DEFAULT 0,"
           "replica_pid INTEGER NOT NULL DEFAULT 0,"
           "result_json TEXT NOT NULL DEFAULT '{}')",
           &ierr);
  if (run->ts.empty()) run->ts = iso8601_now();
  sqlite3_stmt* st = nullptr;
  bool ok = sqlite3_prepare_v2(
                db,
                "INSERT INTO manual_sql_runs (ts,mode,source_id,sql,read_only,"
                "confirmed_write,db,primary_ok,primary_ms,replica_ok,replica_ms,"
                "rows_equal,summary,error,primary_pid,replica_pid,result_json) "
                "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
                -1, &st, nullptr) == SQLITE_OK;
  if (ok) {
    bind_text(st, 1, run->ts);
    bind_text(st, 2, run->mode);
    sqlite3_bind_int64(st, 3, run->source_id);
    bind_text(st, 4, run->sql);
    sqlite3_bind_int(st, 5, run->read_only ? 1 : 0);
    sqlite3_bind_int(st, 6, run->confirmed_write ? 1 : 0);
    bind_text(st, 7, run->db);
    sqlite3_bind_int(st, 8, run->primary_ok ? 1 : 0);
    sqlite3_bind_int64(st, 9, static_cast<sqlite3_int64>(run->primary_ms));
    sqlite3_bind_int(st, 10, run->replica_ok ? 1 : 0);
    sqlite3_bind_int64(st, 11, static_cast<sqlite3_int64>(run->replica_ms));
    sqlite3_bind_int(st, 12, run->rows_equal ? 1 : 0);
    bind_text(st, 13, run->summary);
    bind_text(st, 14, run->error);
    sqlite3_bind_int64(st, 15, run->primary_pid);
    sqlite3_bind_int64(st, 16, run->replica_pid);
    bind_text(st, 17, run->result_json);
    ok = sqlite3_step(st) == SQLITE_DONE;
    if (ok) run->id = sqlite3_last_insert_rowid(db);
    else if (err != nullptr) *err = sqlite3_errmsg(db);
  } else if (err != nullptr) {
    *err = sqlite3_errmsg(db);
  }
  if (st != nullptr) sqlite3_finalize(st);
  sqlite3_close(db);
  return ok;
}

namespace {
ManualSqlRun read_manual_run_row(sqlite3_stmt* st) {
  ManualSqlRun r;
  r.id = sqlite3_column_int64(st, 0);
  r.ts = column_text(st, 1);
  r.mode = column_text(st, 2);
  r.source_id = sqlite3_column_int64(st, 3);
  r.sql = column_text(st, 4);
  r.read_only = sqlite3_column_int(st, 5) != 0;
  r.confirmed_write = sqlite3_column_int(st, 6) != 0;
  r.db = column_text(st, 7);
  r.primary_ok = sqlite3_column_int(st, 8) != 0;
  r.primary_ms = static_cast<uint64_t>(sqlite3_column_int64(st, 9));
  r.replica_ok = sqlite3_column_int(st, 10) != 0;
  r.replica_ms = static_cast<uint64_t>(sqlite3_column_int64(st, 11));
  r.rows_equal = sqlite3_column_int(st, 12) != 0;
  r.summary = column_text(st, 13);
  r.error = column_text(st, 14);
  r.primary_pid = static_cast<int>(sqlite3_column_int64(st, 15));
  r.replica_pid = static_cast<int>(sqlite3_column_int64(st, 16));
  r.result_json = column_text(st, 17);
  return r;
}
}  // namespace

bool SqlStore::list_manual_runs(const std::string& range, int limit, int offset,
                                std::vector<ManualSqlRun>* out, int64_t* total,
                                std::string* err) {
  if (out == nullptr) return false;
  out->clear();
  if (total != nullptr) *total = 0;
  std::lock_guard<std::mutex> lock(read_mu_);
  if (read_db_ == nullptr) {
    if (err != nullptr) *err = "sqlite store is not open";
    return false;
  }
  if (limit <= 0) limit = 50;
  if (limit > 500) limit = 500;
  if (offset < 0) offset = 0;
  WhereClause w;
  std::string bound;
  if (time_range_bound(range, &bound)) {
    w.sql = "ts >= ?";
    w.args.push_back(bound);
  }
  auto count = [&]() -> int64_t {
    sqlite3_stmt* st = nullptr;
    int64_t n = 0;
    const std::string sql = "SELECT COUNT(*) FROM manual_sql_runs" +
                            (w.sql.empty() ? std::string() : " WHERE " + w.sql);
    if (sqlite3_prepare_v2(read_db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return -1;
    for (std::size_t i = 0; i < w.args.size(); ++i) bind_text(st, static_cast<int>(i + 1), w.args[i]);
    if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return n;
  };
  const int64_t n = count();
  if (n < 0) {
    if (err != nullptr) *err = sqlite3_errmsg(read_db_);
    return false;
  }
  if (total != nullptr) *total = n;
  const std::string sql =
      "SELECT id,ts,mode,source_id,sql,read_only,confirmed_write,db,primary_ok,"
      "primary_ms,replica_ok,replica_ms,rows_equal,summary,error,primary_pid,"
      "replica_pid,result_json FROM manual_sql_runs" +
      (w.sql.empty() ? std::string() : " WHERE " + w.sql) +
      " ORDER BY id DESC LIMIT " + std::to_string(limit) + " OFFSET " +
      std::to_string(offset);
  sqlite3_stmt* st = nullptr;
  if (sqlite3_prepare_v2(read_db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
    if (err != nullptr) *err = sqlite3_errmsg(read_db_);
    return false;
  }
  for (std::size_t i = 0; i < w.args.size(); ++i) bind_text(st, static_cast<int>(i + 1), w.args[i]);
  while (sqlite3_step(st) == SQLITE_ROW) out->push_back(read_manual_run_row(st));
  sqlite3_finalize(st);
  return true;
}

bool SqlStore::get_manual_run(int64_t id, ManualSqlRun* out, std::string* err) {
  if (out == nullptr) return false;
  std::lock_guard<std::mutex> lock(read_mu_);
  if (read_db_ == nullptr) {
    if (err != nullptr) *err = "sqlite store is not open";
    return false;
  }
  sqlite3_stmt* st = nullptr;
  const char* sql =
      "SELECT id,ts,mode,source_id,sql,read_only,confirmed_write,db,primary_ok,"
      "primary_ms,replica_ok,replica_ms,rows_equal,summary,error,primary_pid,"
      "replica_pid,result_json FROM manual_sql_runs WHERE id=?";
  if (sqlite3_prepare_v2(read_db_, sql, -1, &st, nullptr) != SQLITE_OK) {
    if (err != nullptr) *err = sqlite3_errmsg(read_db_);
    return false;
  }
  sqlite3_bind_int64(st, 1, id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    *out = read_manual_run_row(st);
    found = true;
  }
  sqlite3_finalize(st);
  if (!found && err != nullptr) *err = "manual run not found";
  return found;
}

}  // namespace mdp
