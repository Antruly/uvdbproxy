#include "on_update.h"

#include <algorithm>
#include <cctype>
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
  while (p < sql.size() && std::isspace(static_cast<unsigned char>(sql[p]))) ++p;
  std::string table;
  if (!read_identifier(trimmed, &p, &table)) return false;
  {
    std::size_t q = p;
    while (q < trimmed.size() && std::isspace(static_cast<unsigned char>(trimmed[q]))) ++q;
    if (q < trimmed.size() && (trimmed[q] == ',' || trimmed[q] == '.')) return false;
  }
  const std::size_t set_pos = find_top_level_word(trimmed, p, "set");
  const std::size_t where_pos = find_top_level_word(trimmed, set_pos == std::string::npos ? p : set_pos + 3, "where");
  if (set_pos == std::string::npos || where_pos == std::string::npos ||
      where_pos <= set_pos) {
    return false;
  }
  // Reject JOIN / multi-table syntax before SET.
  if (find_top_level_word(trimmed, p, "join") != std::string::npos &&
      find_top_level_word(trimmed, p, "join") < set_pos) {
    return false;
  }
  if (trimmed.find(',', p) < set_pos &&
      find_top_level_word(trimmed, p, "join") != std::string::npos) {
    return false;
  }

  const std::string set_clause =
      trimmed.substr(set_pos + 3, where_pos - (set_pos + 3));
  const std::string where_clause = trimmed.substr(where_pos);  // includes WHERE
  if (trim_copy(where_clause).size() <= 5) return false;
  if (find_top_level_word(trimmed, where_pos, "limit") != std::string::npos ||
      find_top_level_word(trimmed, where_pos, "order") != std::string::npos) {
    return false;
  }

  // Columns explicitly assigned by the application win; never overwrite them.
  std::set<std::string> assigned;
  std::vector<std::string> parts;
  split_top_level(set_clause, ',', &parts);
  for (const std::string& part : parts) {
    std::size_t q = 0;
    while (q < part.size() && std::isspace(static_cast<unsigned char>(part[q]))) ++q;
    std::string col;
    if (read_identifier(part, &q, &col)) assigned.insert(lower_copy(col));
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
  std::vector<std::string> on_update;
  for (const Row& row : cols.rows) {
    if (row.cells.size() < 6) continue;
    const std::string field = row.cells[0].value;
    const std::string type = lower_copy(row.cells[1].value);
    const std::string extra = lower_copy(row.cells[5].value);
    if (extra.find("on update") == std::string::npos) continue;
    if (type.find("timestamp") == std::string::npos &&
        type.find("datetime") == std::string::npos) {
      continue;
    }
    if (assigned.count(lower_copy(field)) != 0) continue;
    on_update.push_back(field);
  }
  if (on_update.empty()) return false;

  // MySQL assigns one statement timestamp to all changed rows. Read one
  // updated row's values from the primary; no row means no rewrite.
  std::string select = "SELECT ";
  for (std::size_t i = 0; i < on_update.size(); ++i) {
    if (i) select += ",";
    select += quote_ident(on_update[i]);
  }
  select += " FROM " + quote_ident(table) + " " + where_clause + " LIMIT 1";
  QueryResult vals = primary.run_query(select, use_db, nullptr);
  if (!vals.ok || vals.rows.empty()) {
    if (err != nullptr && !vals.ok) {
      *err = "primary ON UPDATE readback failed: " + vals.error_message;
    }
    return false;
  }
  const Row& row = vals.rows[0];
  if (row.cells.size() < on_update.size()) return false;

  std::string out = trimmed.substr(0, where_pos);
  while (!out.empty() && std::isspace(static_cast<unsigned char>(out.back()))) {
    out.pop_back();
  }
  for (std::size_t i = 0; i < on_update.size(); ++i) {
    out += ", " + quote_ident(on_update[i]) + "=";
    if (row.cells[i].is_null) {
      out += "NULL";
    } else {
      out += "'" + primary.escape_string(row.cells[i].value) + "'";
    }
  }
  out += " " + trimmed.substr(where_pos);
  if (rewritten != nullptr) *rewritten = std::move(out);
  return true;
}

}  // namespace mdp
