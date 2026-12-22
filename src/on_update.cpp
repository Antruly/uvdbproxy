#include "on_update.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <vector>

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

// Finds a keyword at parenthesis depth 0, outside quotes/comments.
std::size_t find_top_level_word(const std::string& sql, std::size_t start,
                                const std::string& word) {
  bool squote = false, dquote = false, btick = false;
  bool line_comment = false, block_comment = false;
  int depth = 0;
  const std::string want = lower_copy(word);
  for (std::size_t i = start; i + want.size() <= sql.size(); ++i) {
    const char c = sql[i];
    if (line_comment) {
      if (c == '\n') line_comment = false;
      continue;
    }
    if (block_comment) {
      if (c == '*' && i + 1 < sql.size() && sql[i + 1] == '/') {
        block_comment = false;
        ++i;
      }
      continue;
    }
    if (squote) {
      if (c == '\\') {
        ++i;
      } else if (c == '\'') {
        if (i + 1 < sql.size() && sql[i + 1] == '\'') {
          ++i;
        } else {
          squote = false;
        }
      }
      continue;
    }
    if (dquote) {
      if (c == '\\') {
        ++i;
      } else if (c == '"') {
        if (i + 1 < sql.size() && sql[i + 1] == '"') {
          ++i;
        } else {
          dquote = false;
        }
      }
      continue;
    }
    if (btick) {
      if (c == '`') {
        if (i + 1 < sql.size() && sql[i + 1] == '`') {
          ++i;
        } else {
          btick = false;
        }
      }
      continue;
    }
    if (c == '-' && i + 1 < sql.size() && sql[i + 1] == '-') {
      line_comment = true;
      ++i;
      continue;
    }
    if (c == '#') {
      line_comment = true;
      continue;
    }
    if (c == '/' && i + 1 < sql.size() && sql[i + 1] == '*') {
      block_comment = true;
      ++i;
      continue;
    }
    if (c == '\'') {
      squote = true;
      continue;
    }
    if (c == '"') {
      dquote = true;
      continue;
    }
    if (c == '`') {
      btick = true;
      continue;
    }
    if (c == '(') {
      ++depth;
      continue;
    }
    if (c == ')') {
      if (depth > 0) --depth;
      continue;
    }
    if (depth != 0) continue;
    if (i + want.size() > sql.size()) break;
    bool match = true;
    for (std::size_t k = 0; k < want.size(); ++k) {
      if (std::tolower(static_cast<unsigned char>(sql[i + k])) != want[k]) {
        match = false;
        break;
      }
    }
    if (!match) continue;
    const bool left_ok =
        (i == 0) || !(std::isalnum(static_cast<unsigned char>(sql[i - 1])) ||
                      sql[i - 1] == '_');
    const std::size_t after = i + want.size();
    const bool right_ok =
        (after >= sql.size()) ||
        !(std::isalnum(static_cast<unsigned char>(sql[after])) ||
          sql[after] == '_');
    if (left_ok && right_ok) return i;
  }
  return std::string::npos;
}

// Reads one (possibly backtick-quoted) identifier starting at `pos`.
bool read_identifier(const std::string& sql, std::size_t* pos, std::string* out) {
  std::size_t p = *pos;
  while (p < sql.size() && std::isspace(static_cast<unsigned char>(sql[p]))) ++p;
  if (p >= sql.size()) return false;
  std::string name;
  if (sql[p] == '`') {
    ++p;
    while (p < sql.size()) {
      if (sql[p] == '`') {
        if (p + 1 < sql.size() && sql[p + 1] == '`') {
          name.push_back('`');
          p += 2;
          continue;
        }
        ++p;
        break;
      }
      name.push_back(sql[p]);
      ++p;
    }
  } else {
    while (p < sql.size()) {
      const unsigned char c = static_cast<unsigned char>(sql[p]);
      if (std::isalnum(c) || c == '_' || c == '$') {
        name.push_back(sql[p]);
        ++p;
      } else {
        break;
      }
    }
  }
  if (name.empty()) return false;
  *pos = p;
  *out = name;
  return true;
}

void split_top_level(const std::string& text, char sep,
                     std::vector<std::string>* parts) {
  parts->clear();
  std::size_t start = 0;
  bool squote = false, dquote = false, btick = false;
  int depth = 0;
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (squote) {
      if (c == '\\') ++i;
      else if (c == '\'') {
        if (i + 1 < text.size() && text[i + 1] == '\'') ++i;
        else squote = false;
      }
      continue;
    }
    if (dquote) {
      if (c == '\\') ++i;
      else if (c == '"') {
        if (i + 1 < text.size() && text[i + 1] == '"') ++i;
        else dquote = false;
      }
      continue;
    }
    if (btick) {
      if (c == '`') btick = false;
      continue;
    }
    if (c == '\'') { squote = true; continue; }
    if (c == '"') { dquote = true; continue; }
    if (c == '`') { btick = true; continue; }
    if (c == '(') { ++depth; continue; }
    if (c == ')') { if (depth > 0) --depth; continue; }
    if (c == sep && depth == 0) {
      parts->push_back(text.substr(start, i - start));
      start = i + 1;
    }
  }
  parts->push_back(text.substr(start));
}

std::string quote_ident(const std::string& name) {
  std::string out = "`";
  for (char c : name) {
    if (c == '`') out += "``";
    else out.push_back(c);
  }
  out += "`";
  return out;
}

// True when the SET expression asks the server to evaluate its own clock
// (NOW()/CURRENT_TIMESTAMP/...). Such assignments must be taken from the
// primary's resulting row; deterministic literals stay untouched.
bool is_current_time_expr(const std::string& expr) {
  std::string s;
  for (char c : expr) {
    if (!std::isspace(static_cast<unsigned char>(c))) {
      s.push_back(static_cast<char>(
          std::tolower(static_cast<unsigned char>(c))));
    }
  }
  if (s.empty()) return false;
  const std::size_t open = s.find('(');
  std::string name = s;
  if (open != std::string::npos) {
    if (s.back() != ')' || open + 1 >= s.size()) return false;
    const std::string inside = s.substr(open + 1, s.size() - open - 2);
    for (char c : inside) {
      if (!std::isdigit(static_cast<unsigned char>(c))) return false;
    }
    name = s.substr(0, open);
  }
  return name == "now" || name == "current_timestamp" || name == "localtime" ||
         name == "localtimestamp" || name == "sysdate" ||
         name == "utc_timestamp";
}

}  // namespace

bool build_on_update_update_sql(UpstreamConnection& primary, const Config& cfg,
                                const std::string& sql, const std::string& db,
                                std::string* rewritten, std::string* err) {
  if (rewritten != nullptr) rewritten->clear();
  if (err != nullptr) err->clear();

  const std::string trimmed = trim_copy(sql);
  if (trimmed.size() < 8 ||
      lower_copy(trimmed.substr(0, 7)) != "update ") {
    return false;
  }
  std::size_t p = 7;
  // Reject UPDATE modifiers and multi-table updates; only the common
  // single-table shape is rewritten.
  while (p < trimmed.size() &&
         std::isspace(static_cast<unsigned char>(trimmed[p]))) {
    ++p;
  }
  std::string table;
  if (!read_identifier(trimmed, &p, &table)) return false;
  {
    std::size_t q = p;
    while (q < trimmed.size() &&
           std::isspace(static_cast<unsigned char>(trimmed[q]))) {
      ++q;
    }
    if (q < trimmed.size() &&
        (trimmed[q] == ',' || trimmed[q] == '.' || trimmed[q] == '`')) {
      return false;
    }
  }
  const std::size_t set_pos = find_top_level_word(trimmed, p, "set");
  if (set_pos == std::string::npos) return false;
  const std::size_t where_pos =
      find_top_level_word(trimmed, set_pos + 3, "where");
  const bool has_where = where_pos != std::string::npos && where_pos > set_pos;
  const std::size_t set_end = has_where ? where_pos : trimmed.size();
  // Reject JOIN / multi-table syntax before SET.
  const std::size_t join_pos = find_top_level_word(trimmed, p, "join");
  if (join_pos != std::string::npos && join_pos < set_pos) return false;
  if (trimmed.find(',', p) < set_pos && join_pos != std::string::npos) {
    return false;
  }

  const std::string set_clause =
      trimmed.substr(set_pos + 3, set_end - (set_pos + 3));
  const std::string where_clause =
      has_where ? trimmed.substr(where_pos) : std::string();
  if (has_where && trim_copy(where_clause).size() <= 5) return false;
  const std::size_t clause_check = has_where ? where_pos : set_pos + 3;
  if (find_top_level_word(trimmed, clause_check, "limit") != std::string::npos ||
      find_top_level_word(trimmed, clause_check, "order") != std::string::npos) {
    return false;
  }

  // Parse SET assignments. Deterministic literals win; clock expressions
  // (NOW()/CURRENT_TIMESTAMP) and unassigned ON UPDATE columns are read back
  // from the primary so the replica gets the exact same value.
  std::map<std::string, std::string> assigned_expr;
  std::vector<std::string> parts;
  split_top_level(set_clause, ',', &parts);
  if (parts.empty()) return false;
  for (const std::string& part : parts) {
    std::size_t q = 0;
    while (q < part.size() &&
           std::isspace(static_cast<unsigned char>(part[q]))) {
      ++q;
    }
    std::string col;
    if (read_identifier(part, &q, &col)) {
      assigned_expr[lower_copy(col)] = trim_copy(part.substr(q));
    }
  }

  const std::string use_db =
      !db.empty() ? db : (!cfg.target_db.empty() ? cfg.target_db : cfg.primary.db);
  QueryResult cols;
  const std::string show = "SHOW COLUMNS FROM " + quote_ident(table);
  cols = primary.run_query(show, use_db, nullptr);
  if (!cols.ok) {
    if (err != nullptr) *err = "SHOW COLUMNS failed: " + cols.error_message;
    return false;
  }
  std::vector<std::string> targets;
  for (const Row& row : cols.rows) {
    if (row.cells.size() < 6) continue;
    const std::string field = row.cells[0].value;
    const std::string type = lower_copy(row.cells[1].value);
    const std::string extra = lower_copy(row.cells[5].value);
    const bool time_type =
        type.find("timestamp") != std::string::npos ||
        type.find("datetime") != std::string::npos;
    if (!time_type) continue;
    const auto it = assigned_expr.find(lower_copy(field));
    if (it != assigned_expr.end()) {
      if (is_current_time_expr(it->second)) targets.push_back(field);
      continue;
    }
    if (extra.find("on update") != std::string::npos) targets.push_back(field);
  }
  if (targets.empty()) return false;

  // Read the primary's resulting value for every target column. No row means
  // the statement did not touch a row (caller already checks affected_rows).
  std::string select = "SELECT ";
  for (std::size_t i = 0; i < targets.size(); ++i) {
    if (i) select += ",";
    select += quote_ident(targets[i]);
  }
  select += " FROM " + quote_ident(table);
  if (has_where) select += " " + where_clause;
  select += " LIMIT 1";
  QueryResult vals = primary.run_query(select, use_db, nullptr);
  if (!vals.ok || vals.rows.empty()) {
    if (err != nullptr && !vals.ok) {
      *err = "primary ON UPDATE readback failed: " + vals.error_message;
    }
    return false;
  }
  const Row& row = vals.rows[0];
  if (row.cells.size() < targets.size()) return false;

  std::map<std::string, std::string> literals;
  for (std::size_t i = 0; i < targets.size(); ++i) {
    std::string literal = "NULL";
    if (!row.cells[i].is_null) {
      literal = "'" + primary.escape_string(row.cells[i].value) + "'";
    }
    literals[lower_copy(targets[i])] = literal;
  }

  std::string new_set;
  std::set<std::string> replaced;
  for (const std::string& part : parts) {
    std::string out_part = trim_copy(part);
    std::size_t q = 0;
    std::string col;
    if (read_identifier(part, &q, &col)) {
      const std::string key = lower_copy(col);
      const auto it = literals.find(key);
      if (it != literals.end()) {
        out_part = quote_ident(col) + "=" + it->second;
        replaced.insert(key);
      }
    }
    if (!new_set.empty()) new_set += ", ";
    new_set += out_part;
  }
  for (std::size_t i = 0; i < targets.size(); ++i) {
    const std::string key = lower_copy(targets[i]);
    if (replaced.count(key) != 0) continue;
    if (!new_set.empty()) new_set += ", ";
    new_set += quote_ident(targets[i]) + "=" + literals[key];
  }

  std::string out = trimmed.substr(0, set_pos + 3) + " " + new_set;
  if (has_where) out += " " + where_clause;
  if (rewritten != nullptr) *rewritten = std::move(out);
  return true;
}

}  // namespace mdp
