#include "compare.h"

#include "crypto.h"  // base64_encode (also used by auth)

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>

namespace mdp {
namespace {

bool is_ident_char(char c) {
  return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$';
}

char upper_ascii(char c) {
  return static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
}

// Skips whitespace, `-- ` line comments, `#` line comments and `/* */` blocks.
// Returns false if an unterminated block comment is found.
bool skip_trivia(const std::string& s, std::size_t* i) {
  for (;;) {
    while (*i < s.size() && std::isspace(static_cast<unsigned char>(s[*i]))) {
      ++*i;
    }
    if (*i + 1 < s.size() && s[*i] == '-' && s[*i + 1] == '-' &&
        (*i + 2 >= s.size() ||
         std::isspace(static_cast<unsigned char>(s[*i + 2])))) {
      while (*i < s.size() && s[*i] != '\n') ++*i;
      continue;
    }
    if (*i < s.size() && s[*i] == '#') {
      while (*i < s.size() && s[*i] != '\n') ++*i;
      continue;
    }
    if (*i + 1 < s.size() && s[*i] == '/' && s[*i + 1] == '*') {
      std::size_t end = s.find("*/", *i + 2);
      if (end == std::string::npos) return false;
      *i = end + 2;
      continue;
    }
    return true;
  }
}

std::string read_keyword(const std::string& s, std::size_t* i) {
  std::size_t start = *i;
  while (*i < s.size() && is_ident_char(s[*i])) ++*i;
  std::string word = s.substr(start, *i - start);
  for (char& c : word) c = upper_ascii(c);
  return word;
}

// A parenthesis-aware scanner that yields top-level identifier words. Strings,
// quoted identifiers and comments are skipped so `'ORDER BY'` or a column named
// `order` cannot trigger a false positive.
class TopLevelScanner {
 public:
  explicit TopLevelScanner(const std::string& s) : s_(s), i_(0), depth_(0) {}

  std::string next_keyword() {
    while (i_ < s_.size()) {
      char c = s_[i_];
      if (std::isspace(static_cast<unsigned char>(c))) {
        ++i_;
        continue;
      }
      if (c == '-' && i_ + 1 < s_.size() && s_[i_ + 1] == '-' &&
          (i_ + 2 >= s_.size() ||
           std::isspace(static_cast<unsigned char>(s_[i_ + 2])))) {
        while (i_ < s_.size() && s_[i_] != '\n') ++i_;
        continue;
      }
      if (c == '#') {
        while (i_ < s_.size() && s_[i_] != '\n') ++i_;
        continue;
      }
      if (c == '/' && i_ + 1 < s_.size() && s_[i_ + 1] == '*') {
        std::size_t end = s_.find("*/", i_ + 2);
        i_ = (end == std::string::npos) ? s_.size() : end + 2;
        continue;
      }
      if (c == '\'' || c == '"') {
        const char quote = c;
        ++i_;
        while (i_ < s_.size()) {
          if (s_[i_] == '\\' && quote == '\'') {
            i_ += 2;
            continue;
          }
          if (s_[i_] == quote) {
            if (i_ + 1 < s_.size() && s_[i_ + 1] == quote) {
              i_ += 2;
              continue;
            }
            ++i_;
            break;
          }
          ++i_;
        }
        continue;
      }
      if (c == '`') {
        ++i_;
        while (i_ < s_.size()) {
          if (s_[i_] == '`') {
            if (i_ + 1 < s_.size() && s_[i_ + 1] == '`') {
              i_ += 2;
              continue;
            }
            ++i_;
            break;
          }
          ++i_;
        }
        continue;
      }
      if (c == '(') {
        ++depth_;
        ++i_;
        continue;
      }
      if (c == ')') {
        if (depth_ > 0) --depth_;
        ++i_;
        continue;
      }
      if (is_ident_char(c)) {
        std::size_t start = i_;
        while (i_ < s_.size() && is_ident_char(s_[i_])) ++i_;
        if (depth_ == 0) {
          std::string word = s_.substr(start, i_ - start);
          for (char& ch : word) ch = upper_ascii(ch);
          return word;
        }
        continue;
      }
      ++i_;
    }
    return std::string();
  }

 private:
  const std::string& s_;
  std::size_t i_;
  int depth_;
};

void append_u64(std::string* s, uint64_t v) {
  char buf[24];
  std::snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(v));
  s->append(buf);
}

void append_cell(std::string* s, const Cell& c) {
  if (c.is_null) {
    s->append("N;");
    return;
  }
  s->append("V");
  append_u64(s, c.value.size());
  s->push_back(':');
  s->append(c.value);
  s->push_back(';');
}

std::string row_signature(const Row& r) {
  std::string s;
  append_u64(&s, r.cells.size());
  s.push_back(':');
  for (const Cell& c : r.cells) append_cell(&s, c);
  return s;
}

bool is_pure_reordering(const QueryResult& a, const QueryResult& b,
                        std::size_t* first_diff_row) {
  std::vector<std::string> sa;
  std::vector<std::string> sb;
  sa.reserve(a.rows.size());
  sb.reserve(b.rows.size());
  for (const Row& r : a.rows) sa.push_back(row_signature(r));
  for (const Row& r : b.rows) sb.push_back(row_signature(r));

  std::size_t pos = 0;
  const std::size_t n = sa.size();
  for (; pos < n; ++pos) {
    if (sa[pos] != sb[pos]) break;
  }
  if (pos == n) return false;

  std::vector<std::string> sorted_a(sa);
  std::vector<std::string> sorted_b(sb);
  std::sort(sorted_a.begin(), sorted_a.end());
  std::sort(sorted_b.begin(), sorted_b.end());
  if (sorted_a != sorted_b) return false;

  if (first_diff_row) *first_diff_row = pos;
  return true;
}

// UTF-8 validation: true when the whole string is valid.
bool is_valid_utf8(const std::string& s) {
  std::size_t i = 0;
  while (i < s.size()) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    std::size_t need = 0;
    uint32_t cp = 0;
    if (c < 0x80) {
      ++i;
      continue;
    } else if ((c & 0xE0) == 0xC0) {
      need = 1;
      cp = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0) {
      need = 2;
      cp = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0) {
      need = 3;
      cp = c & 0x07;
    } else {
      return false;
    }
    if (i + need >= s.size()) return false;
    for (std::size_t k = 1; k <= need; ++k) {
      const unsigned char cc = static_cast<unsigned char>(s[i + k]);
      if ((cc & 0xC0) != 0x80) return false;
      cp = (cp << 6) | (cc & 0x3F);
    }
    static const uint32_t kMin[4] = {0, 0x80, 0x800, 0x10000};
    if (cp < kMin[need] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
      return false;
    }
    i += need + 1;
  }
  return true;
}

std::string clip_cell(const std::string& v, std::size_t max_cell_bytes,
                      bool* truncated) {
  if (v.size() <= max_cell_bytes) {
    *truncated = false;
    return v;
  }
  *truncated = true;
  return v.substr(0, max_cell_bytes);
}

const char* const kWriteKeywords[] = {
    "INSERT", "UPDATE", "DELETE", "REPLACE", "CREATE", "ALTER", "DROP",
    "TRUNCATE", "RENAME", "SET", "GRANT", "REVOKE", "ANALYZE", "OPTIMIZE",
    "REPAIR", "FLUSH", "RESET", "LOAD", "CALL", "DO", "INSTALL", "UNINSTALL"};

const char* const kNoMirrorKeywords[] = {"COMMIT", "ROLLBACK", "SAVEPOINT",
                                         "RELEASE", "LOCK", "UNLOCK", "XA"};

bool keyword_in(const std::string& kw, const char* const* table,
                std::size_t n) {
  for (std::size_t i = 0; i < n; ++i) {
    if (kw == table[i]) return true;
  }
  return false;
}

// A small SQL lexer used only to decide which schema a statement touches.
// Quoted strings are skipped; backtick identifiers and words are returned as
// Word tokens with the original spelling, so database names keep their case.
struct SqlToken {
  enum class Kind { Word, Dot, Symbol, String };
  Kind kind;
  std::string text;
  std::string keyword;  // upper-cased for Word, empty otherwise
};

std::vector<SqlToken> lex_statement(const std::string& s) {
  std::vector<SqlToken> out;
  std::size_t i = 0;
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
      i = (end == std::string::npos) ? s.size() : end + 2;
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
      out.push_back({SqlToken::Kind::String, std::string(), std::string()});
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
      std::string keyword = word;
      for (char& ch : keyword) ch = upper_ascii(ch);
      out.push_back({SqlToken::Kind::Word, word, keyword});
      continue;
    }
    if (is_ident_char(c)) {
      const std::size_t start = i;
      while (i < s.size() && is_ident_char(s[i])) ++i;
      std::string word = s.substr(start, i - start);
      std::string keyword = word;
      for (char& ch : keyword) ch = upper_ascii(ch);
      out.push_back({SqlToken::Kind::Word, word, keyword});
      continue;
    }
    if (c == '.') {
      out.push_back({SqlToken::Kind::Dot, ".", "."});
    } else {
      out.push_back(
          {SqlToken::Kind::Symbol, std::string(1, c), std::string(1, c)});
    }
    ++i;
  }
  return out;
}

bool is_schema_identifier(const SqlToken& t) {
  if (t.kind != SqlToken::Kind::Word || t.text.empty()) return false;
  const char c = t.text[0];
  return std::isalpha(static_cast<unsigned char>(c)) || c == '_' || c == '$';
}

bool is_table_context(const std::string& keyword) {
  static const char* const kContext[] = {
      "FROM",   "JOIN",    "UPDATE", "INTO",   "TABLE",  "TABLES",
      "DESC",   "DESCRIBE", "RENAME", "TRUNCATE", "ALTER"};
  return keyword_in(keyword, kContext,
                    sizeof(kContext) / sizeof(kContext[0]));
}

bool is_global_show(const std::vector<SqlToken>& tokens) {
  // tokens[0] is SHOW. Skip FULL/EXTENDED modifiers.
  std::size_t i = 1;
  if (i < tokens.size() && tokens[i].keyword == "FULL") ++i;
  if (i < tokens.size() && tokens[i].keyword == "EXTENDED") ++i;
  if (i >= tokens.size()) return true;
  const std::string& what = tokens[i].keyword;
  if (what == "CREATE" && i + 1 < tokens.size()) {
    const std::string& object = tokens[i + 1].keyword;
    if (object != "TABLE" && object != "VIEW" && object != "TRIGGER" &&
        object != "PROCEDURE" && object != "FUNCTION" && object != "EVENT") {
      return true;
    }
  }
  static const char* const kGlobal[] = {
      "DATABASES", "SCHEMAS", "VARIABLES", "STATUS", "ENGINES", "PROCESSLIST",
      "WARNINGS", "ERRORS", "PRIVILEGES", "GRANTS", "CHARACTER", "COLLATION",
      "REPLICA", "SLAVE", "BINARY", "MASTER", "BINLOG", "PLUGINS", "PROFILE",
      "PROFILES"};
  return keyword_in(what, kGlobal, sizeof(kGlobal) / sizeof(kGlobal[0]));
}

bool is_db_show(const std::vector<SqlToken>& tokens) {
  std::size_t i = 1;
  if (i < tokens.size() && tokens[i].keyword == "FULL") ++i;
  if (i >= tokens.size()) return false;
  const std::string& what = tokens[i].keyword;
  if (what == "TABLES" || what == "COLUMNS" || what == "FIELDS" ||
      what == "INDEX" || what == "INDEXES" || what == "KEYS" ||
      what == "CREATE" || what == "TRIGGERS" || what == "EVENTS") {
    return true;
  }
  if ((what == "TABLE" || what == "PROCEDURE" || what == "FUNCTION") &&
      i + 1 < tokens.size()) {
    return tokens[i + 1].keyword == "STATUS";
  }
  return false;
}

// Collect schema names from table positions (`FROM db.t`, `SHOW TABLES FROM
// db`) and from three-part column references (`db.t.c`). A two-part prefix in
// the select list is normally a table alias, so it is not treated as a schema.
std::vector<std::string> schema_references(const std::vector<SqlToken>& tokens) {
  std::vector<std::string> refs;
  for (std::size_t i = 0; i < tokens.size(); ++i) {
    if (!is_schema_identifier(tokens[i])) continue;
    if (i + 2 < tokens.size() && tokens[i + 1].kind == SqlToken::Kind::Dot &&
        tokens[i + 2].kind == SqlToken::Kind::Word) {
      bool table_position =
          i > 0 && is_table_context(tokens[i - 1].keyword);
      bool three_part = i + 4 < tokens.size() &&
                        tokens[i + 3].kind == SqlToken::Kind::Dot &&
                        tokens[i + 4].kind == SqlToken::Kind::Word;
      if (table_position || three_part) refs.push_back(tokens[i].text);
    }
  }
  return refs;
}

bool contains_keyword(const std::vector<SqlToken>& tokens,
                      const std::string& keyword) {
  for (const SqlToken& t : tokens) {
    if (t.kind == SqlToken::Kind::Word && t.keyword == keyword) return true;
  }
  return false;
}

bool is_mysql_system_schema(const std::string& name) {
  std::string lower;
  lower.reserve(name.size());
  for (char c : name) {
    lower.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return lower == "information_schema" || lower == "performance_schema" ||
         lower == "mysql" || lower == "sys";
}

}  // namespace

// --- classification -------------------------------------------------------

ClassifiedStatement classify_sql(const std::string& sql) {
  ClassifiedStatement out;
  std::size_t i = 0;
  if (!skip_trivia(sql, &i)) {
    out.kind = StatementKind::kPrimaryOnly;
    out.first_keyword = "INVALID";
    out.note = "unterminated block comment";
    return out;
  }
  const std::string kw = read_keyword(sql, &i);
  out.first_keyword = kw;

  if (kw == "SELECT" || kw == "SHOW" || kw == "DESCRIBE" || kw == "DESC" ||
      kw == "EXPLAIN" || kw == "WITH") {
    out.kind = StatementKind::kRead;
    return out;
  }
  if (kw.empty() || kw == "USING" || kw == "BEGIN" || kw == "START" ||
      kw == "SET" || kw == "USE") {
    // SET/USE change session state; they follow the write rule when they are
    // routed through COM_QUERY (the proxy intercepts USE/COM_INIT_DB). BEGIN
    // and START TRANSACTION are not mirrored: 从库 has no durable
    // transaction state to compare, and mirroring them would split the
    // authority's transaction across two servers.
    out.kind = StatementKind::kPrimaryOnly;
    if (kw == "SET") {
      // Most SET statements are session-local; mirroring them is still
      // attempted because the product contract says SET follows the write
      // rule. Autocommit/transaction settings are MySQL-only.
      std::size_t j = i;
      std::string next;
      if (skip_trivia(sql, &j)) next = read_keyword(sql, &j);
      if (next == "AUTOCOMMIT" || next == "TRANSACTION" ||
          next == "GLOBAL" || next == "PERSIST" || next == "PERSIST_ONLY") {
        out.note = "transaction/global SET is MySQL-only";
      } else {
        out.kind = StatementKind::kWrite;
      }
    } else if (kw == "BEGIN" || kw == "START") {
      out.note = "transaction control is MySQL-only";
    } else if (kw == "USE") {
      out.note = "USE is handled as a session command";
    }
    return out;
  }
  if (keyword_in(kw, kNoMirrorKeywords,
                 sizeof(kNoMirrorKeywords) / sizeof(kNoMirrorKeywords[0]))) {
    out.kind = StatementKind::kPrimaryOnly;
    out.note = "lock/transaction control is MySQL-only";
    return out;
  }
  if (keyword_in(kw, kWriteKeywords,
                 sizeof(kWriteKeywords) / sizeof(kWriteKeywords[0]))) {
    out.kind = StatementKind::kWrite;
    return out;
  }
  // Unknown leading keyword: MySQL gets it, 从库 does not. Commands such
  // as PREPARE/EXECUTE/DEALLOCATE and KILL land here by design.
  out.kind = StatementKind::kPrimaryOnly;
  out.note = "unrecognized statement kind";
  return out;
}

StatementRoute route_statement(const std::string& sql,
                               const std::string& current_db,
                               const std::string& target_db) {
  StatementRoute route;
  const ClassifiedStatement classified = classify_sql(sql);
  if (classified.kind == StatementKind::kPrimaryOnly) {
    route.reason = classified.note.empty() ? "primary-only statement"
                                           : classified.note;
    return route;
  }
  if (target_db.empty()) {
    route.reason = "target_db is empty";
    return route;
  }

  const std::vector<SqlToken> tokens = lex_statement(sql);
  if (tokens.empty()) {
    route.reason = "empty statement";
    return route;
  }
  auto lower = [](std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
  };
  const std::string target = lower(target_db);
  const std::string first = classified.first_keyword;

  if (first == "SHOW") {
    if (is_global_show(tokens) || !is_db_show(tokens)) {
      route.reason = "global SHOW statement";
      return route;
    }
    // SHOW TABLES [FROM|IN] <db>: the FROM value is a schema, unlike
    // SHOW COLUMNS FROM <table>.
    std::size_t what_index = 1;
    const bool full = what_index < tokens.size() &&
                      tokens[what_index].keyword == "FULL";
    if (full) ++what_index;
    const bool tables_form =
        what_index < tokens.size() && tokens[what_index].keyword == "TABLES";
    const std::string& what =
        what_index < tokens.size() ? tokens[what_index].keyword : std::string();
    // 从库 extends SHOW FULL ... result sets with extra metadata columns
    // (TABLE_ROWS/DATA_LENGTH/...); comparing that shape against MySQL would
    // latch on a column_count mismatch even when every table name is equal.
    // SHOW COLUMNS/FIELDS also report result-column metadata types that differ
    // between MySQL and 从库 even when every displayed row is identical.
    // These metadata views stay on MySQL.
    if ((full && what == "TABLES") || what == "COLUMNS" || what == "FIELDS" ||
        what == "CREATE" ||
        (what == "TABLE" && what_index + 1 < tokens.size() &&
         tokens[what_index + 1].keyword == "STATUS")) {
      route.reason = "SHOW metadata view (MySQL-only)";
      return route;
    }
    std::vector<std::string> refs = schema_references(tokens);
    if (tables_form) {
      for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
        if ((tokens[i].keyword == "FROM" || tokens[i].keyword == "IN") &&
            is_schema_identifier(tokens[i + 1])) {
          refs.push_back(tokens[i + 1].text);
        }
      }
    }
    if (!refs.empty()) {
      for (const std::string& ref : refs) {
        if (is_mysql_system_schema(ref)) {
          route.reason = "系统库 " + ref +
                         " 是 MySQL 元数据/会话状态，不参与主从数据同步";
          return route;
        }
        if (lower(ref) != target) {
          route.reason = "SHOW references schema " + ref;
          return route;
        }
      }
      route.dual = true;
      route.reason = "SHOW in target schema";
      return route;
    }
    route.dual = lower(current_db) == target;
    route.reason = route.dual ? "SHOW in current target schema"
                              : "current schema is not target_db";
    return route;
  }

  const std::vector<std::string> refs = schema_references(tokens);
  for (const std::string& ref : refs) {
    if (is_mysql_system_schema(ref)) {
      route.reason = "系统库 " + ref +
                     " 是 MySQL 元数据/会话状态，不参与主从数据同步";
      return route;
    }
  }
  bool has_non_target_ref = false;
  for (const std::string& ref : refs) {
    if (lower(ref) != target) has_non_target_ref = true;
  }
  if (has_non_target_ref) {
    route.reason = "references a schema other than target_db";
    return route;
  }

  if (first == "SET") {
    route.reason = "session setting (MySQL-only)";
    return route;
  }
  if (first == "ANALYZE" || first == "OPTIMIZE" || first == "REPAIR" ||
      first == "CHECK") {
    route.reason = "table maintenance statement (MySQL-only)";
    return route;
  }

  bool table_scope = false;
  if (first == "SELECT" || first == "WITH" || first == "EXPLAIN") {
    table_scope = contains_keyword(tokens, "FROM") ||
                  contains_keyword(tokens, "JOIN");
    if (first == "EXPLAIN" && !table_scope) {
      // EXPLAIN <table> is also a database-scoped statement.
      table_scope = tokens.size() > 1 && is_schema_identifier(tokens[1]);
    }
  } else if (first == "DESCRIBE" || first == "DESC") {
    table_scope = tokens.size() > 1 && is_schema_identifier(tokens[1]);
  } else if (first == "INSERT" || first == "REPLACE" || first == "UPDATE" ||
             first == "DELETE" || first == "CREATE" || first == "ALTER" ||
             first == "DROP" || first == "TRUNCATE" || first == "RENAME" ||
             first == "ANALYZE" || first == "OPTIMIZE" || first == "REPAIR" ||
             first == "LOAD") {
    // CREATE/DROP/ALTER DATABASE|USER|ROLE are server-global, never dual.
    if ((first == "CREATE" || first == "DROP" || first == "ALTER") &&
        tokens.size() > 1) {
      const std::string& object = tokens[1].keyword;
      if (object == "DATABASE" || object == "SCHEMA" || object == "USER" ||
          object == "ROLE" || object == "TABLESPACE" || object == "SERVER" ||
          object == "LOGFILE") {
        route.reason = "server-global DDL";
        return route;
      }
    }
    static const char* const kGlobalWrites[] = {
        "GRANT", "REVOKE", "FLUSH", "RESET", "INSTALL", "UNINSTALL", "CALL",
        "DO"};
    if (keyword_in(first, kGlobalWrites,
                   sizeof(kGlobalWrites) / sizeof(kGlobalWrites[0]))) {
      route.reason = "server-global or procedure statement";
      return route;
    }
    table_scope = contains_keyword(tokens, "TABLE") ||
                  contains_keyword(tokens, "INTO") ||
                  contains_keyword(tokens, "FROM") ||
                  contains_keyword(tokens, "JOIN") ||
                  contains_keyword(tokens, "UPDATE") ||
                  contains_keyword(tokens, "ON") ||
                  contains_keyword(tokens, "RENAME") ||
                  contains_keyword(tokens, "TRUNCATE") ||
                  contains_keyword(tokens, "ALTER");
  }

  if (!table_scope) {
    route.reason = "statement is not table/database scoped";
    return route;
  }
  if (!refs.empty()) {
    route.dual = true;
    route.reason = "all schema references are target_db";
    return route;
  }
  route.dual = lower(current_db) == target;
  route.reason = route.dual ? "current schema is target_db"
                            : "current schema is not target_db";
  return route;
}

bool is_session_sql_mode_set(const std::string& sql) {
  const std::vector<SqlToken> tokens = lex_statement(sql);
  if (tokens.size() < 4) return false;
  if (tokens[0].kind != SqlToken::Kind::Word ||
      tokens[0].keyword != "SET") {
    return false;
  }
  std::size_t i = 1;
  auto is_kw = [&](const char* k) {
    return i < tokens.size() && tokens[i].kind == SqlToken::Kind::Word &&
           tokens[i].keyword == k;
  };
  if (is_kw("GLOBAL") || is_kw("PERSIST") || is_kw("PERSIST_ONLY")) {
    return false;
  }
  if (is_kw("SESSION") || is_kw("LOCAL")) ++i;
  if (i < tokens.size() && tokens[i].kind == SqlToken::Kind::Symbol &&
      tokens[i].text == "@") {
    if (i + 1 >= tokens.size() || tokens[i + 1].text != "@") return false;
    i += 2;
    if (i < tokens.size() && tokens[i].kind == SqlToken::Kind::Word) {
      if (tokens[i].keyword == "GLOBAL" || tokens[i].keyword == "PERSIST" ||
          tokens[i].keyword == "PERSIST_ONLY") {
        return false;
      }
      if (tokens[i].keyword == "SESSION" || tokens[i].keyword == "LOCAL") {
        ++i;
        if (i >= tokens.size() || tokens[i].text != ".") return false;
        ++i;
      }
    }
  }
  if (i >= tokens.size() || tokens[i].kind != SqlToken::Kind::Word ||
      tokens[i].keyword != "SQL_MODE") {
    return false;
  }
  ++i;
  if (i >= tokens.size() || tokens[i].text != "=") return false;
  ++i;
  if (i >= tokens.size()) return false;
  // Only one assignment is supported; a top-level comma means a second
  // session variable is being changed too.
  for (std::size_t j = i; j < tokens.size(); ++j) {
    if (tokens[j].kind == SqlToken::Kind::Symbol && tokens[j].text == ",") {
      return false;
    }
  }
  return true;
}

bool sql_use_database(const std::string& sql, std::string* db) {
  const std::vector<SqlToken> tokens = lex_statement(sql);
  if (tokens.size() < 2 || tokens[0].kind != SqlToken::Kind::Word ||
      tokens[0].keyword != "USE") {
    return false;
  }
  if (tokens[1].kind != SqlToken::Kind::Word) return false;
  if (db != nullptr) *db = tokens[1].text;
  return true;
}

bool sql_has_order_by(const std::string& sql) {
  TopLevelScanner scan(sql);
  std::string prev;
  for (;;) {
    std::string kw = scan.next_keyword();
    if (kw.empty()) break;
    if (prev == "ORDER" && kw == "BY") return true;
    prev = kw;
  }
  return false;
}

std::string strip_trailing_semicolon(const std::string& sql, bool* had_more) {
  if (had_more) *had_more = false;
  std::size_t end = sql.size();
  while (end > 0 && std::isspace(static_cast<unsigned char>(sql[end - 1]))) {
    --end;
  }
  if (end == 0) return std::string();
  if (sql[end - 1] != ';') return sql.substr(0, end);

  // Drop the final semicolon, then check for a second statement outside of
  // strings/comments. A second statement is refused by the caller.
  --end;
  std::string body = sql.substr(0, end);
  // Scan for a top-level `;` that is not inside a literal/comment.
  bool in_squote = false, in_dquote = false, in_backtick = false;
  bool in_line_comment = false;
  for (std::size_t i = 0; i < body.size(); ++i) {
    const char c = body[i];
    if (in_line_comment) {
      if (c == '\n') in_line_comment = false;
      continue;
    }
    if (in_squote) {
      if (c == '\\') {
        ++i;
      } else if (c == '\'') {
        in_squote = false;
      }
      continue;
    }
    if (in_dquote) {
      if (c == '\\') {
        ++i;
      } else if (c == '"') {
        in_dquote = false;
      }
      continue;
    }
    if (in_backtick) {
      if (c == '`') in_backtick = false;
      continue;
    }
    if (c == '-' && i + 1 < body.size() && body[i + 1] == '-' &&
        (i + 2 >= body.size() ||
         std::isspace(static_cast<unsigned char>(body[i + 2])))) {
      in_line_comment = true;
      continue;
    }
    if (c == '#') {
      in_line_comment = true;
      continue;
    }
    if (c == '\'') {
      in_squote = true;
      continue;
    }
    if (c == '"') {
      in_dquote = true;
      continue;
    }
    if (c == '`') {
      in_backtick = true;
      continue;
    }
    if (c == ';') {
      if (had_more) *had_more = true;
      break;
    }
  }
  std::size_t first = 0;
  while (first < body.size() &&
         std::isspace(static_cast<unsigned char>(body[first]))) {
    ++first;
  }
  std::size_t last = body.size();
  while (last > first &&
         std::isspace(static_cast<unsigned char>(body[last - 1]))) {
    --last;
  }
  return body.substr(first, last - first);
}

bool is_single_statement(const std::string& sql) {
  bool had_more = false;
  strip_trailing_semicolon(sql, &had_more);
  return !had_more;
}

std::vector<std::string> split_statements(const std::string& sql) {
  std::vector<std::string> out;
  std::size_t start = 0;
  bool in_squote = false;
  bool in_dquote = false;
  bool in_backtick = false;
  bool in_line_comment = false;
  bool in_block_comment = false;
  for (std::size_t i = 0; i < sql.size(); ++i) {
    const char c = sql[i];
    if (in_line_comment) {
      if (c == '\n') in_line_comment = false;
      continue;
    }
    if (in_block_comment) {
      if (c == '*' && i + 1 < sql.size() && sql[i + 1] == '/') {
        in_block_comment = false;
        ++i;
      }
      continue;
    }
    if (in_squote) {
      if (c == '\\') {
        ++i;
      } else if (c == '\'') {
        if (i + 1 < sql.size() && sql[i + 1] == '\'') {
          ++i;
        } else {
          in_squote = false;
        }
      }
      continue;
    }
    if (in_dquote) {
      if (c == '\\') {
        ++i;
      } else if (c == '"') {
        if (i + 1 < sql.size() && sql[i + 1] == '"') {
          ++i;
        } else {
          in_dquote = false;
        }
      }
      continue;
    }
    if (in_backtick) {
      if (c == '`') {
        if (i + 1 < sql.size() && sql[i + 1] == '`') {
          ++i;
        } else {
          in_backtick = false;
        }
      }
      continue;
    }
    if (c == '-' && i + 1 < sql.size() && sql[i + 1] == '-' &&
        (i + 2 >= sql.size() ||
         std::isspace(static_cast<unsigned char>(sql[i + 2])))) {
      in_line_comment = true;
      ++i;
      continue;
    }
    if (c == '#') {
      in_line_comment = true;
      continue;
    }
    if (c == '/' && i + 1 < sql.size() && sql[i + 1] == '*') {
      in_block_comment = true;
      ++i;
      continue;
    }
    if (c == '\'') {
      in_squote = true;
      continue;
    }
    if (c == '"') {
      in_dquote = true;
      continue;
    }
    if (c == '`') {
      in_backtick = true;
      continue;
    }
    if (c == ';') {
      std::size_t a = start;
      while (a < i && std::isspace(static_cast<unsigned char>(sql[a]))) ++a;
      std::size_t b = i;
      while (b > a && std::isspace(static_cast<unsigned char>(sql[b - 1]))) --b;
      if (b > a) out.push_back(sql.substr(a, b - a));
      start = i + 1;
    }
  }
  std::size_t a = start;
  while (a < sql.size() && std::isspace(static_cast<unsigned char>(sql[a]))) ++a;
  std::size_t b = sql.size();
  while (b > a && std::isspace(static_cast<unsigned char>(sql[b - 1]))) --b;
  if (b > a) out.push_back(sql.substr(a, b - a));
  if (out.empty()) out.push_back(sql);
  return out;
}

// --- comparison -----------------------------------------------------------

ComparisonResult compare_results(const QueryResult& primary,
                                 const QueryResult& mirror, bool has_order_by,
                                 std::size_t max_diff_items,
                                 std::size_t max_cell_bytes) {
  ComparisonResult out;
  out.order_by_present = has_order_by;
  out.primary_rows = primary.rows.size();
  out.mirror_rows = mirror.rows.size();
  out.primary_cols = primary.columns.size();
  out.mirror_cols = mirror.columns.size();

  if (primary.columns.size() != mirror.columns.size()) {
    out.reason = "column_count";
    return out;
  }

  auto types_compatible = [](uint8_t x, uint8_t y) {
    if (x == y) return true;
    // Integer width (LONG vs LONGLONG for a literal/CASE) and DECIMAL vs
    // NEWDECIMAL differ across MySQL and Wodenbase while returning the same
    // values. Treat those as the same wire type family for mirror checks.
    auto is_int = [](uint8_t t) {
      return t == 1 || t == 2 || t == 3 || t == 8 || t == 9;
    };
    auto is_dec = [](uint8_t t) { return t == 0 || t == 246; };
    return (is_int(x) && is_int(y)) || (is_dec(x) && is_dec(y));
  };
  bool meta_diff = false;
  for (std::size_t i = 0; i < primary.columns.size(); ++i) {
    const ColumnDef& a = primary.columns[i];
    const ColumnDef& b = mirror.columns[i];
    // Column flags (NOT_NULL / UNSIGNED / AUTO_INCREMENT ...) are schema
    // metadata. 从库 can report different flags while returning exactly
    // the same values; that is not a data mismatch and must not latch the
    // proxy. Names and wire types remain hard metadata checks.
    if (a.name != b.name || !types_compatible(a.type, b.type)) {
      ColumnDiff d;
      d.index = i;
      d.primary_name = a.name;
      d.mirror_name = b.name;
      d.primary_type = a.type;
      d.mirror_type = b.type;
      d.primary_flags = a.flags;
      d.mirror_flags = b.flags;
      if (out.column_diffs.size() < max_diff_items) {
        out.column_diffs.push_back(d);
      } else {
        out.diff_truncated = true;
      }
      meta_diff = true;
    }
  }

  const std::size_t nrows = std::min(primary.rows.size(), mirror.rows.size());
  bool cell_diff = false;
  for (std::size_t r = 0; r < nrows; ++r) {
    const Row& ra = primary.rows[r];
    const Row& rb = mirror.rows[r];
    const std::size_t ncols = std::min(ra.cells.size(), rb.cells.size());
    for (std::size_t c = 0; c < ncols; ++c) {
      const Cell& ca = ra.cells[c];
      const Cell& cb = rb.cells[c];
      ++out.cells_compared;
      const bool same =
          (ca.is_null == cb.is_null) && (ca.is_null || ca.value == cb.value);
      if (same) continue;
      cell_diff = true;
      if (!out.has_first_diff) {
        out.has_first_diff = true;
        out.first_diff_row = r;
        out.first_diff_col = c;
      }
      if (out.cell_diffs.size() < max_diff_items) {
        CellDiff d;
        d.row = r;
        d.col = c;
        d.primary_null = ca.is_null;
        d.mirror_null = cb.is_null;
        if (!ca.is_null) {
          d.primary = clip_cell(ca.value, max_cell_bytes, &d.primary_truncated);
        }
        if (!cb.is_null) {
          d.mirror = clip_cell(cb.value, max_cell_bytes, &d.mirror_truncated);
        }
        out.cell_diffs.push_back(d);
      } else {
        out.diff_truncated = true;
      }
    }
    if (ra.cells.size() != rb.cells.size()) {
      cell_diff = true;
      if (!out.has_first_diff) {
        out.has_first_diff = true;
        out.first_diff_row = r;
        out.first_diff_col = ncols;
      }
    }
  }

  if (primary.rows.size() != mirror.rows.size()) {
    out.reason = "row_count";
    return out;
  }

  if (cell_diff) {
    std::size_t diff_row = 0;
    // A pure permutation means every row is present with the same values;
    // only the sequence differs. That happens when an ORDER BY key has ties
    // (for example ORDER BY sort with several equal/empty sort values): SQL
    // leaves the order inside a tie group unspecified, and MySQL/从库
    // may legitimately choose different tie orders. Do not report this as a
    // cell/data mismatch. It is still logged as row_order so a real ordering
    // regression can be inspected.
    if (is_pure_reordering(primary, mirror, &diff_row)) {
      out.order_only = true;
      out.reason = "row_order";
      out.has_first_diff = true;
      out.first_diff_row = diff_row;
      out.cell_diffs.clear();
      return out;
    }
    out.reason = "cell";
    return out;
  }

  if (meta_diff) {
    out.reason = "column_metadata";
    return out;
  }

  out.equal = true;
  out.reason.clear();
  return out;
}

namespace {

bool parse_update_info_counts(const std::string& info, uint64_t* matched,
                              uint64_t* changed) {
  if (matched == nullptr || changed == nullptr) return false;
  *matched = 0;
  *changed = 0;
  auto find_count = [&](const char* key, uint64_t* out) -> bool {
    const std::size_t key_len = std::strlen(key);
    std::size_t p = 0;
    while ((p = info.find(key, p)) != std::string::npos) {
      p += key_len;
      while (p < info.size() &&
             (info[p] == ' ' || info[p] == '\t')) {
        ++p;
      }
      if (p >= info.size() ||
          !std::isdigit(static_cast<unsigned char>(info[p]))) {
        continue;
      }
      char* end = nullptr;
      const unsigned long long v =
          std::strtoull(info.c_str() + p, &end, 10);
      if (end == info.c_str() + p) continue;
      *out = static_cast<uint64_t>(v);
      return true;
    }
    return false;
  };
  const bool have_matched = find_count("Rows matched:", matched);
  const bool have_changed = find_count("Changed:", changed);
  return have_matched && have_changed;
}

}  // namespace

bool update_affected_rows_equivalent(const QueryResult& primary,
                                     const QueryResult& mirror,
                                     const std::string& sql) {
  if (sql.empty()) return false;
  if (!primary.ok || !mirror.ok) return false;
  if (primary.affected_rows == mirror.affected_rows) return false;
  const ClassifiedStatement cls = classify_sql(sql);
  if (cls.first_keyword != "UPDATE") return false;
  uint64_t p_matched = 0, p_changed = 0;
  uint64_t m_matched = 0, m_changed = 0;
  const bool have_primary =
      parse_update_info_counts(primary.info, &p_matched, &p_changed);
  const bool have_mirror =
      parse_update_info_counts(mirror.info, &m_matched, &m_changed);
  // Classic idempotent UPDATE: MySQL reports matched-but-unchanged
  // (affected_rows=0), while a stale replica applies the change (affected_rows>0).
  if (have_primary && p_matched > 0 && p_changed == 0 &&
      primary.affected_rows == 0 && mirror.affected_rows > 0) {
    return true;
  }
  // Symmetric case: MySQL changed the row, while the replica matched the same
  // row but reported Changed:0 (its row already held the target values).
  // Requiring both matched counts proves the replica row exists and matches
  // the primary's matched row; a missing replica row (matched=0) still fails.
  if (have_primary && have_mirror && p_matched > 0 &&
      p_matched == m_matched && p_changed > 0 && primary.affected_rows > 0 &&
      m_changed == 0 && mirror.affected_rows == 0) {
    return true;
  }
  return false;
}

std::string compare_write(const QueryResult& primary,
                          const QueryResult& mirror,
                          const std::string& sql) {
  if (!primary.ok && !mirror.ok) return std::string();  // both failed: same shape
  if (primary.ok != mirror.ok) return "status";
  if (primary.affected_rows != mirror.affected_rows &&
      !update_affected_rows_equivalent(primary, mirror, sql)) {
    return "affected_rows";
  }
  if (primary.columns.size() != mirror.columns.size()) return "column_count";
  if (primary.rows.size() != mirror.rows.size()) return "row_count";
  return std::string();
}

// --- type names -----------------------------------------------------------

std::string type_name(uint8_t type) {
  switch (type) {
    case 0: return "DECIMAL";
    case 1: return "TINY";
    case 2: return "SHORT";
    case 3: return "LONG";
    case 4: return "FLOAT";
    case 5: return "DOUBLE";
    case 6: return "NULL";
    case 7: return "TIMESTAMP";
    case 8: return "LONGLONG";
    case 9: return "INT24";
    case 10: return "DATE";
    case 11: return "TIME";
    case 12: return "DATETIME";
    case 13: return "YEAR";
    case 14: return "NEWDATE";
    case 15: return "VARCHAR";
    case 16: return "BIT";
    case 17: return "TIMESTAMP2";
    case 18: return "DATETIME2";
    case 19: return "TIME2";
    case 245: return "JSON";
    case 246: return "NEWDECIMAL";
    case 247: return "ENUM";
    case 248: return "SET";
    case 249: return "TINY_BLOB";
    case 250: return "MEDIUM_BLOB";
    case 251: return "LONG_BLOB";
    case 252: return "BLOB";
    case 253: return "VAR_STRING";
    case 254: return "STRING";
    case 255: return "GEOMETRY";
    default: break;
  }
  return "TYPE_" + std::to_string(static_cast<unsigned>(type));
}

// --- JSON -----------------------------------------------------------------

std::string json_quote(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 2);
  out.push_back('"');
  std::size_t i = 0;
  while (i < s.size()) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    switch (c) {
      case '"': out.append("\\\""); ++i; continue;
      case '\\': out.append("\\\\"); ++i; continue;
      case '\b': out.append("\\b"); ++i; continue;
      case '\f': out.append("\\f"); ++i; continue;
      case '\n': out.append("\\n"); ++i; continue;
      case '\r': out.append("\\r"); ++i; continue;
      case '\t': out.append("\\t"); ++i; continue;
      default: break;
    }
    if (c < 0x20) {
      char buf[8];
      std::snprintf(buf, sizeof(buf), "\\u%04x", c);
      out.append(buf);
      ++i;
      continue;
    }
    if (c < 0x80) {
      out.push_back(static_cast<char>(c));
      ++i;
      continue;
    }
    std::size_t seq_len = 1;
    uint32_t cp = 0;
    bool valid = true;
    if ((c & 0xE0) == 0xC0) {
      seq_len = 2;
      cp = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0) {
      seq_len = 3;
      cp = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0) {
      seq_len = 4;
      cp = c & 0x07;
    } else {
      valid = false;
    }
    if (valid) {
      if (i + seq_len > s.size()) {
        valid = false;
      } else {
        for (std::size_t k = 1; k < seq_len; ++k) {
          const unsigned char cc = static_cast<unsigned char>(s[i + k]);
          if ((cc & 0xC0) != 0x80) {
            valid = false;
            break;
          }
          cp = (cp << 6) | (cc & 0x3F);
        }
        static const uint32_t kMin[5] = {0, 0, 0x80, 0x800, 0x10000};
        if (valid &&
            (cp < kMin[seq_len] || cp > 0x10FFFF ||
             (cp >= 0xD800 && cp <= 0xDFFF))) {
          valid = false;
        }
      }
    }
    if (!valid) {
      out.append("\\ufffd");
      ++i;
      continue;
    }
    out.append(s, i, seq_len);
    i += seq_len;
  }
  out.push_back('"');
  return out;
}

std::string json_cell_value(const Cell& c, std::size_t max_cell_bytes) {
  if (c.is_null) return "null";
  bool truncated = false;
  std::string v = clip_cell(c.value, max_cell_bytes, &truncated);
  if (is_valid_utf8(v)) {
    if (!truncated) return json_quote(v);
    return "{\"utf8\":" + json_quote(v) + ",\"truncated\":true}";
  }
  return "{\"b64\":" + json_quote(base64_encode(v)) + ",\"len\":" +
         std::to_string(c.value.size()) +
         (truncated ? ",\"truncated\":true}" : "}");
}

ResultCapture capture_result(const QueryResult& r, const CaptureLimits& limits) {
  ResultCapture cap;
  cap.cols = r.columns.size();
  cap.rows_total = r.rows.size();
  for (const ColumnDef& c : r.columns) {
    cap.columns.push_back(c.name);
    cap.types.push_back(type_name(c.type));
  }
  if (r.rows.size() > limits.max_rows) cap.truncated = true;
  for (std::size_t i = 0; i < r.rows.size(); ++i) {
    if (cap.rows_captured >= limits.max_rows) break;
    const Row& row = r.rows[i];
    std::string line = "[";
    bool first = true;
    std::size_t row_bytes = 0;
    for (const Cell& c : row.cells) {
      if (!first) line.push_back(',');
      first = false;
      const std::size_t len = c.is_null ? 4 : c.value.size();
      if (cap.captured_bytes + row_bytes + len > limits.max_bytes) {
        line.append("\"<truncated>\"");
        cap.truncated = true;
        break;
      }
      row_bytes += len;
      line.append(json_cell_value(c, limits.max_cell_bytes));
      if (c.value.size() > limits.max_cell_bytes) cap.truncated = true;
    }
    line.push_back(']');
    if (cap.captured_bytes + row_bytes > limits.max_bytes) {
      cap.truncated = true;
      break;
    }
    cap.captured_bytes += row_bytes;
    cap.rows_json.push_back(line);
    ++cap.rows_captured;
  }
  if (cap.rows_captured < cap.rows_total) cap.truncated = true;
  return cap;
}

std::string capture_to_json(const ResultCapture& cap) {
  std::string out = "{\"columns\":[";
  for (std::size_t i = 0; i < cap.columns.size(); ++i) {
    if (i) out.push_back(',');
    out.append(json_quote(cap.columns[i]));
  }
  out.append("],\"types\":[");
  for (std::size_t i = 0; i < cap.types.size(); ++i) {
    if (i) out.push_back(',');
    out.append(json_quote(cap.types[i]));
  }
  out.append("],\"rows\":[");
  for (std::size_t i = 0; i < cap.rows_json.size(); ++i) {
    if (i) out.push_back(',');
    out.append(cap.rows_json[i]);
  }
  out.append("],\"rows_total\":");
  out.append(std::to_string(cap.rows_total));
  out.append(",\"rows_captured\":");
  out.append(std::to_string(cap.rows_captured));
  out.append(",\"truncated\":");
  out.append(cap.truncated ? "true" : "false");
  out.push_back('}');
  return out;
}

namespace {

void utc_tm(std::time_t secs, std::tm* out) {
#ifdef _WIN32
  gmtime_s(out, &secs);
#else
  gmtime_r(&secs, out);
#endif
}

}  // namespace

std::string iso8601_now() {
  using namespace std::chrono;
  const system_clock::time_point now = system_clock::now();
  const std::time_t secs = system_clock::to_time_t(now);
  const long ms = static_cast<long>(
      duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000);
  std::tm tm_utc;
  utc_tm(secs, &tm_utc);
  char buf[40];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03ldZ",
                tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec, ms);
  return std::string(buf);
}

std::string iso8601_now_seconds() {
  using namespace std::chrono;
  const std::time_t secs = system_clock::to_time_t(system_clock::now());
  std::tm tm_utc;
  utc_tm(secs, &tm_utc);
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec);
  return std::string(buf);
}

}  // namespace mdp
