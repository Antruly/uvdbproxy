#include "insert_rewrite.h"

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <string>
#include <utility>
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

std::string quote_ident(const std::string& name) {
  std::string out = "`";
  for (char c : name) {
    if (c == '`') out += "``";
    else out.push_back(c);
  }
  out += "`";
  return out;
}

bool skip_space_and_comments(const std::string& sql, std::size_t* pos) {
  std::size_t p = *pos;
  while (p < sql.size()) {
    const unsigned char c = static_cast<unsigned char>(sql[p]);
    if (std::isspace(c)) {
      ++p;
      continue;
    }
    if (c == '#' ||
        (c == '-' && p + 1 < sql.size() && sql[p + 1] == '-')) {
      while (p < sql.size() && sql[p] != '\n') ++p;
      continue;
    }
    if (c == '/' && p + 1 < sql.size() && sql[p + 1] == '*') {
      p += 2;
      bool closed = false;
      while (p + 1 < sql.size()) {
        if (sql[p] == '*' && sql[p + 1] == '/') {
          p += 2;
          closed = true;
          break;
        }
        ++p;
      }
      if (!closed) return false;
      continue;
    }
    break;
  }
  *pos = p;
  return true;
}

bool read_word(const std::string& sql, std::size_t* pos, std::string* word) {
  std::size_t p = *pos;
  while (p < sql.size() && std::isspace(static_cast<unsigned char>(sql[p]))) ++p;
  const std::size_t start = p;
  while (p < sql.size()) {
    const unsigned char c = static_cast<unsigned char>(sql[p]);
    if (std::isalnum(c) || c == '_' || c == '$') ++p;
    else break;
  }
  if (p == start) return false;
  *word = sql.substr(start, p - start);
  *pos = p;
  return true;
}

bool read_identifier(const std::string& sql, std::size_t* pos, std::string* out) {
  std::size_t p = *pos;
  while (p < sql.size() && std::isspace(static_cast<unsigned char>(sql[p]))) ++p;
  if (p >= sql.size()) return false;
  std::string name;
  if (sql[p] == '`') {
    ++p;
    bool closed = false;
    while (p < sql.size()) {
      if (sql[p] == '`') {
        if (p + 1 < sql.size() && sql[p + 1] == '`') {
          name.push_back('`');
          p += 2;
          continue;
        }
        ++p;
        closed = true;
        break;
      }
      name.push_back(sql[p]);
      ++p;
    }
    if (!closed || name.empty()) return false;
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
    if (name.empty()) return false;
  }
  *pos = p;
  *out = std::move(name);
  return true;
}

// Finds the closing paren that matches the opening paren at `open_pos`,
// returning std::string::npos when quotes/comments/parens are malformed.
std::size_t find_matching_paren(const std::string& sql, std::size_t open_pos) {
  int depth = 0;
  bool squote = false, dquote = false, btick = false;
  for (std::size_t i = open_pos; i < sql.size(); ++i) {
    const char c = sql[i];
    if (squote) {
      if (c == '\\') ++i;
      else if (c == '\'') {
        if (i + 1 < sql.size() && sql[i + 1] == '\'') ++i;
        else squote = false;
      }
      continue;
    }
    if (dquote) {
      if (c == '\\') ++i;
      else if (c == '"') {
        if (i + 1 < sql.size() && sql[i + 1] == '"') ++i;
        else dquote = false;
      }
      continue;
    }
    if (btick) {
      if (c == '`') {
        if (i + 1 < sql.size() && sql[i + 1] == '`') ++i;
        else btick = false;
      }
      continue;
    }
    if (c == '\'') { squote = true; continue; }
    if (c == '"') { dquote = true; continue; }
    if (c == '`') { btick = true; continue; }
    if (c == '(') ++depth;
    else if (c == ')') {
      if (depth > 0) --depth;
      if (depth == 0) return i;
    }
  }
  return std::string::npos;
}

// Splits [begin, end) at top-level `sep`, returning absolute ranges.
bool split_top_level_ranges(const std::string& sql, std::size_t begin,
                            std::size_t end, char sep,
                            std::vector<std::pair<std::size_t, std::size_t>>* parts) {
  parts->clear();
  std::size_t start = begin;
  bool squote = false, dquote = false, btick = false;
  int depth = 0;
  for (std::size_t i = begin; i < end; ++i) {
    const char c = sql[i];
    if (squote) {
      if (c == '\\') ++i;
      else if (c == '\'') {
        if (i + 1 < end && sql[i + 1] == '\'') ++i;
        else squote = false;
      }
      continue;
    }
    if (dquote) {
      if (c == '\\') ++i;
      else if (c == '"') {
        if (i + 1 < end && sql[i + 1] == '"') ++i;
        else dquote = false;
      }
      continue;
    }
    if (btick) {
      if (c == '`') {
        if (i + 1 < end && sql[i + 1] == '`') ++i;
        else btick = false;
      }
      continue;
    }
    if (c == '\'') { squote = true; continue; }
    if (c == '"') { dquote = true; continue; }
    if (c == '`') { btick = true; continue; }
    if (c == '(') ++depth;
    else if (c == ')') { if (depth > 0) --depth; }
    if (c == sep && depth == 0) {
      parts->emplace_back(start, i);
      start = i + 1;
    }
  }
  parts->emplace_back(start, end);
  return true;
}

bool only_space_semicolon_or_single_row_odku(const std::string& sql,
                                             std::size_t pos,
                                             std::size_t tuple_count,
                                             uint64_t affected_rows) {
  std::size_t p = pos;
  if (!skip_space_and_comments(sql, &p)) return false;
  if (p < sql.size() && sql[p] == ';') {
    ++p;
    if (!skip_space_and_comments(sql, &p)) return false;
  }
  if (p >= sql.size()) return true;
  // A single-row INSERT ... ON DUPLICATE KEY UPDATE that actually inserted a
  // new row reports affected_rows=1 and returns the generated id. When it
  // only updated an existing row, affected_rows is 0 or 2 and the rewrite
  // must not run.
  if (tuple_count != 1 || affected_rows != 1) return false;
  std::string word;
  if (!read_word(sql, &p, &word) || lower_copy(word) != "on") return false;
  if (!skip_space_and_comments(sql, &p)) return false;
  if (!read_word(sql, &p, &word) || lower_copy(word) != "duplicate") return false;
  if (!skip_space_and_comments(sql, &p)) return false;
  if (!read_word(sql, &p, &word) || lower_copy(word) != "key") return false;
  if (!skip_space_and_comments(sql, &p)) return false;
  if (!read_word(sql, &p, &word) || lower_copy(word) != "update") return false;
  if (!skip_space_and_comments(sql, &p)) return false;
  return p < sql.size();
}

bool parse_uint64(const std::string& text, uint64_t* out) {
  const std::string t = trim_copy(text);
  if (t.empty()) return false;
  char* end = nullptr;
  errno = 0;
  const unsigned long long v = std::strtoull(t.c_str(), &end, 10);
  if (errno != 0 || end == t.c_str() || *end != '\0') return false;
  *out = static_cast<uint64_t>(v);
  return true;
}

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

struct Edit {
  std::size_t start = 0;
  std::size_t end = 0;
  std::string text;
};

std::string apply_edits(const std::string& sql, std::vector<Edit> edits) {
  std::sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) {
    if (a.start != b.start) return a.start < b.start;
    return a.end < b.end;
  });
  std::string out;
  out.reserve(sql.size() + edits.size() * 16);
  std::size_t last = 0;
  for (const Edit& e : edits) {
    if (e.start < last) return std::string();  // overlapping edit safety
    out.append(sql, last, e.start - last);
    out += e.text;
    last = e.end;
  }
  out.append(sql, last, sql.size() - last);
  return out;
}

}  // namespace

bool build_auto_increment_insert_sql(UpstreamConnection& primary,
                                     const Config& cfg,
                                     const std::string& sql,
                                     const std::string& db,
                                     uint64_t last_insert_id,
                                     uint64_t affected_rows,
                                     std::string* rewritten,
                                     std::string* err) {
  if (rewritten != nullptr) rewritten->clear();
  if (err != nullptr) err->clear();
  if (affected_rows == 0) return false;

  std::size_t p = 0;
  if (!skip_space_and_comments(sql, &p)) return false;
  std::string word;
  if (!read_word(sql, &p, &word) || lower_copy(word) != "insert") return false;
  if (!skip_space_and_comments(sql, &p)) return false;

  // Accept the common INSERT modifiers; keep the SQL untouched otherwise.
  while (p < sql.size()) {
    const std::size_t save = p;
    if (!read_word(sql, &p, &word)) {
      p = save;
      break;
    }
    const std::string w = lower_copy(word);
    if (w == "into") {
      if (!skip_space_and_comments(sql, &p)) return false;
      break;
    }
    if (w == "low_priority" || w == "delayed" || w == "high_priority" ||
        w == "ignore") {
      if (!skip_space_and_comments(sql, &p)) return false;
      continue;
    }
    if (w == "overwrite") return false;
    p = save;
    break;
  }

  std::string db_part, table_name;
  if (!read_identifier(sql, &p, &table_name)) return false;
  if (!skip_space_and_comments(sql, &p)) return false;
  if (p < sql.size() && sql[p] == '.') {
    db_part = table_name;
    ++p;
    if (!skip_space_and_comments(sql, &p)) return false;
    if (!read_identifier(sql, &p, &table_name)) return false;
    if (!skip_space_and_comments(sql, &p)) return false;
    if (p < sql.size() && sql[p] == '.') return false;
  }

  bool has_columns = false;
  std::size_t col_open = 0;
  std::size_t col_close = 0;
  std::vector<std::string> col_names_orig;
  std::vector<std::string> col_names_lower;
  if (p < sql.size() && sql[p] == '(') {
    has_columns = true;
    col_open = p;
    col_close = find_matching_paren(sql, col_open);
    if (col_close == std::string::npos) return false;
    std::vector<std::pair<std::size_t, std::size_t>> ranges;
    split_top_level_ranges(sql, col_open + 1, col_close, ',', &ranges);
    for (const auto& r : ranges) {
      std::string part = sql.substr(r.first, r.second - r.first);
      std::size_t q = 0;
      std::string name;
      if (!read_identifier(part, &q, &name)) return false;
      if (!skip_space_and_comments(part, &q) || q < part.size()) return false;
      col_names_orig.push_back(name);
      col_names_lower.push_back(lower_copy(name));
    }
    if (col_names_orig.empty()) return false;
    p = col_close + 1;
    if (!skip_space_and_comments(sql, &p)) return false;
  }

  const std::size_t values_kw_pos = p;
  if (!read_word(sql, &p, &word)) return false;
  {
    const std::string kw = lower_copy(word);
    if (kw != "values" && kw != "value") return false;
  }
  if (!skip_space_and_comments(sql, &p)) return false;

  std::vector<std::pair<std::size_t, std::size_t>> tuple_ranges;
  std::vector<std::size_t> tuple_value_counts;
  while (p < sql.size()) {
    if (sql[p] != '(') return false;
    const std::size_t open = p;
    const std::size_t close = find_matching_paren(sql, open);
    if (close == std::string::npos) return false;
    std::vector<std::pair<std::size_t, std::size_t>> values;
    split_top_level_ranges(sql, open + 1, close, ',', &values);
    tuple_ranges.emplace_back(open, close);
    tuple_value_counts.push_back(values.size());
    p = close + 1;
    if (!skip_space_and_comments(sql, &p)) return false;
    if (p < sql.size() && sql[p] == ',') {
      ++p;
      if (!skip_space_and_comments(sql, &p)) return false;
      if (p >= sql.size() || sql[p] != '(') return false;
      continue;
    }
    break;
  }
  if (tuple_ranges.empty()) return false;
  if (!only_space_semicolon_or_single_row_odku(sql, p, tuple_ranges.size(),
                                                 affected_rows)) {
    return false;
  }
  if (tuple_ranges.size() != affected_rows) return false;

  const std::string use_db =
      !db_part.empty() ? db_part
                       : (!db.empty() ? db : (!cfg.target_db.empty()
                                                   ? cfg.target_db
                                                   : cfg.primary.db));
  const std::string table_ref = !db_part.empty()
                                    ? quote_ident(db_part) + "." + quote_ident(table_name)
                                    : quote_ident(table_name);
  QueryResult cols = primary.run_query("SHOW COLUMNS FROM " + table_ref, use_db, nullptr);
  if (!cols.ok) {
    if (err != nullptr) *err = "SHOW COLUMNS failed: " + cols.error_message;
    return false;
  }
  std::string auto_col;
  std::vector<std::string> table_cols;
  std::vector<std::string> pk_cols;
  std::vector<std::string> time_cols;
  std::vector<std::string> server_time_cols;
  bool has_invisible = false;
  for (const Row& row : cols.rows) {
    if (row.cells.size() < 6) continue;
    const std::string field = row.cells[0].value;
    const std::string type = lower_copy(row.cells[1].value);
    const std::string key = row.cells.size() > 3 ? row.cells[3].value : "";
    const std::string def = lower_copy(row.cells[4].value);
    const std::string extra = lower_copy(row.cells[5].value);
    if (extra.find("auto_increment") != std::string::npos && auto_col.empty()) {
      auto_col = field;
    }
    if (extra.find("invisible") != std::string::npos) has_invisible = true;
    if (lower_copy(key) == "pri") pk_cols.push_back(field);
    const bool time_type = type.find("timestamp") != std::string::npos ||
                           type.find("datetime") != std::string::npos;
    if (time_type) {
      time_cols.push_back(field);
      if (extra.find("on update") != std::string::npos ||
          def.find("current_timestamp") != std::string::npos ||
          def.find("now(") != std::string::npos) {
        server_time_cols.push_back(field);
      }
    }
    if (extra.find("generated") == std::string::npos) {
      table_cols.push_back(field);
    }
  }

  if (!has_columns) {
    if (has_invisible) return false;
    col_names_orig = table_cols;
    for (const std::string& c : table_cols) col_names_lower.push_back(lower_copy(c));
  }

  int auto_idx = -1;
  if (!auto_col.empty()) {
    for (std::size_t i = 0; i < col_names_lower.size(); ++i) {
      if (col_names_lower[i] == lower_copy(auto_col)) {
        auto_idx = static_cast<int>(i);
        break;
      }
    }
  }
  for (std::size_t count : tuple_value_counts) {
    if (count != col_names_lower.size()) return false;
  }
  if (auto_idx >= 0) {
    // When the AUTO_INCREMENT column is supplied explicitly, only replace
    // placeholders that let the primary generate the id (NULL / 0 / DEFAULT).
    // Arbitrary explicit id expressions must be mirrored unchanged.
    for (const auto& tuple : tuple_ranges) {
      std::vector<std::pair<std::size_t, std::size_t>> values;
      split_top_level_ranges(sql, tuple.first + 1, tuple.second, ',', &values);
      if (static_cast<std::size_t>(auto_idx) >= values.size()) return false;
      const std::string raw = lower_copy(trim_copy(sql.substr(
          values[static_cast<std::size_t>(auto_idx)].first,
          values[static_cast<std::size_t>(auto_idx)].second -
              values[static_cast<std::size_t>(auto_idx)].first)));
      if (raw != "null" && raw != "0" && raw != "default") return false;
    }
  }

  // Timestamp columns whose value is generated by the server (omitted
  // DEFAULT CURRENT_TIMESTAMP / ON UPDATE, or explicit NOW()/CURRENT_TIMESTAMP)
  // must take the primary's resulting value; otherwise MySQL and Wodenbase
  // evaluate the clock independently and can land in different seconds.
  std::vector<std::pair<std::string, int>> time_targets;  // col, index (-1 omitted)
  std::vector<std::pair<std::size_t, std::size_t>> first_values;
  if (!tuple_ranges.empty()) {
    split_top_level_ranges(sql, tuple_ranges[0].first + 1,
                           tuple_ranges[0].second, ',', &first_values);
  }
  if (tuple_ranges.size() == 1) {
    for (const std::string& col : time_cols) {
      const std::string key = lower_copy(col);
      int idx = -1;
      for (std::size_t i = 0; i < col_names_lower.size(); ++i) {
        if (col_names_lower[i] == key) {
          idx = static_cast<int>(i);
          break;
        }
      }
      const bool server_default =
          std::find_if(server_time_cols.begin(), server_time_cols.end(),
                       [&](const std::string& c) {
                         return lower_copy(c) == key;
                       }) != server_time_cols.end();
      if (idx < 0) {
        if (server_default && has_columns) {
          time_targets.emplace_back(col, -1);
        }
        continue;
      }
      if (static_cast<std::size_t>(idx) >= first_values.size()) return false;
      const std::string raw = trim_copy(sql.substr(
          first_values[static_cast<std::size_t>(idx)].first,
          first_values[static_cast<std::size_t>(idx)].second -
              first_values[static_cast<std::size_t>(idx)].first));
      const std::string raw_lc = lower_copy(raw);
      if (is_current_time_expr(raw) ||
          (server_default && (raw_lc == "default" ||
                              raw_lc == "current_timestamp" ||
                              raw_lc == "current_timestamp()"))) {
        time_targets.emplace_back(col, idx);
      }
    }
  }

  // Read the primary row once so both AUTO_INCREMENT and timestamp rewrites
  // use authoritative values. Only single-row INSERTs are timestamp-rewritten.
  std::map<std::string, std::string> time_literals;
  std::vector<std::string> time_append_cols;
  if (!time_targets.empty()) {
    std::string where;
    if (!auto_col.empty() && last_insert_id > 0) {
      where = quote_ident(auto_col) + " = " + std::to_string(last_insert_id);
    } else {
      std::vector<std::string> conds;
      for (const std::string& pk : pk_cols) {
        const std::string key = lower_copy(pk);
        int idx = -1;
        for (std::size_t i = 0; i < col_names_lower.size(); ++i) {
          if (col_names_lower[i] == key) {
            idx = static_cast<int>(i);
            break;
          }
        }
        if (idx < 0 || static_cast<std::size_t>(idx) >= first_values.size()) {
          conds.clear();
          break;
        }
        const std::string raw = trim_copy(sql.substr(
            first_values[static_cast<std::size_t>(idx)].first,
            first_values[static_cast<std::size_t>(idx)].second -
                first_values[static_cast<std::size_t>(idx)].first));
        const std::string raw_lc = lower_copy(raw);
        if (raw.empty() || raw_lc == "null" || raw_lc == "default" ||
            is_current_time_expr(raw)) {
          conds.clear();
          break;
        }
        conds.push_back(quote_ident(pk) + " = " + raw);
      }
      if (!conds.empty()) {
        for (std::size_t i = 0; i < conds.size(); ++i) {
          if (i) where += " AND ";
          where += conds[i];
        }
      }
    }
    if (!where.empty()) {
      std::string select = "SELECT ";
      for (std::size_t i = 0; i < time_targets.size(); ++i) {
        if (i) select += ",";
        select += quote_ident(time_targets[i].first);
      }
      select += " FROM " + table_ref + " WHERE " + where + " LIMIT 1";
      QueryResult vals = primary.run_query(select, use_db, nullptr);
      if (vals.ok && !vals.rows.empty() &&
          vals.rows[0].cells.size() >= time_targets.size()) {
        for (std::size_t i = 0; i < time_targets.size(); ++i) {
          const Cell& cell = vals.rows[0].cells[i];
          const std::string key = lower_copy(time_targets[i].first);
          time_literals[key] =
              cell.is_null ? "NULL"
                           : "'" + primary.escape_string(cell.value) + "'";
          if (time_targets[i].second < 0) {
            time_append_cols.push_back(time_targets[i].first);
          }
        }
      } else {
        time_targets.clear();
      }
    } else {
      time_targets.clear();
    }
  }

  uint64_t increment = 1;
  if (tuple_ranges.size() > 1 && !auto_col.empty() && last_insert_id > 0) {
    QueryResult inc = primary.run_query("SELECT @@auto_increment_increment", use_db, nullptr);
    if (!inc.ok || inc.rows.empty() || inc.rows[0].cells.empty() ||
        inc.rows[0].cells[0].is_null ||
        !parse_uint64(inc.rows[0].cells[0].value, &increment) ||
        increment == 0) {
      if (err != nullptr) *err = "failed to read auto_increment_increment";
      return false;
    }
  }

  std::vector<Edit> edits;
  if (!has_columns && !auto_col.empty() && last_insert_id > 0) {
    std::string list = "(";
    for (std::size_t i = 0; i < col_names_orig.size(); ++i) {
      if (i) list += ",";
      list += quote_ident(col_names_orig[i]);
    }
    list += ") ";
    edits.push_back({values_kw_pos, values_kw_pos, list});
  }

  if (!auto_col.empty() && last_insert_id > 0) {
    if (has_columns && auto_idx < 0) {
      // The column list omitted the AUTO_INCREMENT column: add the column at
      // the front and prepend each generated id to every tuple.
      edits.push_back(
          {col_open + 1, col_open + 1, quote_ident(auto_col) + ","});
      for (std::size_t i = 0; i < tuple_ranges.size(); ++i) {
        const uint64_t id = last_insert_id + i * increment;
        edits.push_back({tuple_ranges[i].first + 1,
                         tuple_ranges[i].first + 1,
                         std::to_string(id) + ","});
      }
    } else {
      // The column list contains the AUTO_INCREMENT column (either explicitly
      // or via the synthesized full column list): replace that value with the
      // primary-generated id so the replica uses the exact same row id.
      for (std::size_t t = 0; t < tuple_ranges.size(); ++t) {
        const std::size_t open = tuple_ranges[t].first;
        const std::size_t close = tuple_ranges[t].second;
        std::vector<std::pair<std::size_t, std::size_t>> values;
        split_top_level_ranges(sql, open + 1, close, ',', &values);
        if (auto_idx < 0 ||
            static_cast<std::size_t>(auto_idx) >= values.size()) {
          return false;
        }
        const uint64_t id = last_insert_id + t * increment;
        edits.push_back({values[static_cast<std::size_t>(auto_idx)].first,
                         values[static_cast<std::size_t>(auto_idx)].second,
                         std::to_string(id)});
      }
    }
  }

  // Timestamp replacements for explicit NOW()/DEFAULT-style values.
  for (const auto& target : time_targets) {
    if (target.second < 0) continue;
    const std::size_t idx = static_cast<std::size_t>(target.second);
    if (idx >= first_values.size()) continue;
    const auto lit = time_literals.find(lower_copy(target.first));
    if (lit == time_literals.end()) continue;
    edits.push_back({first_values[idx].first, first_values[idx].second,
                     lit->second});
  }
  // Omitted DEFAULT CURRENT_TIMESTAMP columns: add them to the column list
  // and append the primary's value to the single tuple.
  if (has_columns && !time_append_cols.empty() &&
      tuple_ranges.size() == 1) {
    std::string cols;
    std::string vals;
    for (const std::string& col : time_append_cols) {
      const auto lit = time_literals.find(lower_copy(col));
      if (lit == time_literals.end()) return false;
      cols += "," + quote_ident(col);
      vals += "," + lit->second;
    }
    edits.push_back({col_close, col_close, cols});
    edits.push_back({tuple_ranges[0].second, tuple_ranges[0].second, vals});
  }

  if (edits.empty()) return false;
  std::string out = apply_edits(sql, std::move(edits));
  if (out.empty()) return false;
  if (rewritten != nullptr) *rewritten = std::move(out);
  return true;
}

}  // namespace mdp
