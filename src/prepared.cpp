#include "prepared.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <mysql/mysql.h>

#include "mysql_proto.h"

namespace mdp {
namespace {

bool is_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
bool is_ident(char c) {
  return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
         (c >= 'a' && c <= 'z') || c == '_' || c == '$';
}

std::string quote_sql_string(const std::string& s) {
  std::string o = "'";
  for (unsigned char c : s) {
    switch (c) {
      case '\0': o += "\\0"; break;
      case '\n': o += "\\n"; break;
      case '\r': o += "\\r"; break;
      case '\\': o += "\\\\"; break;
      case '\'': o += "\\'"; break;
      case '"': o += "\\\""; break;
      case 0x1a: o += "\\Z"; break;
      default: o.push_back(static_cast<char>(c)); break;
    }
  }
  o += "'";
  return o;
}

std::string hex_literal(const std::string& s) {
  static const char* kHex = "0123456789ABCDEF";
  std::string o = "X'";
  for (unsigned char c : s) {
    o.push_back(kHex[c >> 4]);
    o.push_back(kHex[c & 15]);
  }
  o += "'";
  return o;
}

uint16_t read_u16_le(const std::string& b, std::size_t pos) {
  return static_cast<uint16_t>(
      static_cast<unsigned char>(b[pos]) |
      (static_cast<uint16_t>(static_cast<unsigned char>(b[pos + 1])) << 8));
}
uint32_t read_u32_le(const std::string& b, std::size_t pos) {
  return static_cast<uint32_t>(static_cast<unsigned char>(b[pos])) |
         (static_cast<uint32_t>(static_cast<unsigned char>(b[pos + 1])) << 8) |
         (static_cast<uint32_t>(static_cast<unsigned char>(b[pos + 2])) << 16) |
         (static_cast<uint32_t>(static_cast<unsigned char>(b[pos + 3])) << 24);
}
uint64_t read_u64_le(const std::string& b, std::size_t pos) {
  uint64_t v = 0;
  for (int i = 7; i >= 0; --i) {
    v = (v << 8) | static_cast<unsigned char>(b[pos + i]);
  }
  return v;
}

std::string format_date(const std::string& b, std::size_t pos, std::size_t len) {
  if (len < 4) return "'0000-00-00'";
  const int y = static_cast<int>(read_u16_le(b, pos));
  const int m = static_cast<unsigned char>(b[pos + 2]);
  const int d = static_cast<unsigned char>(b[pos + 3]);
  char buf[32];
  std::snprintf(buf, sizeof(buf), "'%04d-%02d-%02d'", y, m, d);
  return buf;
}

std::string format_datetime(const std::string& b, std::size_t pos, std::size_t len) {
  if (len < 4) return "'0000-00-00 00:00:00'";
  const int y = static_cast<int>(read_u16_le(b, pos));
  const int mo = static_cast<unsigned char>(b[pos + 2]);
  const int d = static_cast<unsigned char>(b[pos + 3]);
  int h = 0, mi = 0, s = 0, us = 0;
  if (len >= 7) {
    h = static_cast<unsigned char>(b[pos + 4]);
    mi = static_cast<unsigned char>(b[pos + 5]);
    s = static_cast<unsigned char>(b[pos + 6]);
  }
  if (len >= 11) us = static_cast<int>(read_u32_le(b, pos + 7));
  char buf[64];
  if (us != 0) {
    std::snprintf(buf, sizeof(buf), "'%04d-%02d-%02d %02d:%02d:%02d.%06d'",
                  y, mo, d, h, mi, s, us);
  } else {
    std::snprintf(buf, sizeof(buf), "'%04d-%02d-%02d %02d:%02d:%02d'",
                  y, mo, d, h, mi, s);
  }
  return buf;
}

std::string format_time(const std::string& b, std::size_t pos, std::size_t len) {
  if (len < 8) return "'00:00:00'";
  const bool neg = static_cast<unsigned char>(b[pos]) != 0;
  const uint32_t days = read_u32_le(b, pos + 1);
  const int h = static_cast<unsigned char>(b[pos + 5]);
  const int mi = static_cast<unsigned char>(b[pos + 6]);
  const int s = static_cast<unsigned char>(b[pos + 7]);
  int us = 0;
  if (len >= 12) us = static_cast<int>(read_u32_le(b, pos + 8));
  const long total_h = static_cast<long>(days) * 24 + h;
  char buf[64];
  if (us != 0) {
    std::snprintf(buf, sizeof(buf), "'%s%02ld:%02d:%02d.%06d'",
                  neg ? "-" : "", total_h, mi, s, us);
  } else {
    std::snprintf(buf, sizeof(buf), "'%s%02ld:%02d:%02d'",
                  neg ? "-" : "", total_h, mi, s);
  }
  return buf;
}

bool read_param_value(const std::string& b, std::size_t* pos, uint16_t tf,
                      std::string* lit, std::string* err) {
  const uint8_t type = static_cast<uint8_t>(tf & 0xff);
  const bool is_unsigned = (tf & 0x8000) != 0;
  const std::size_t left = b.size() > *pos ? b.size() - *pos : 0;
  auto need = [&](std::size_t n) -> bool {
    if (left < n) {
      if (err != nullptr) *err = "truncated COM_STMT_EXECUTE parameter";
      return false;
    }
    return true;
  };
  switch (type) {
    case MYSQL_TYPE_NULL:
      *lit = "NULL";
      return true;
    case MYSQL_TYPE_TINY: {
      if (!need(1)) return false;
      const unsigned char u = static_cast<unsigned char>(b[*pos]);
      *pos += 1;
      *lit = is_unsigned ? std::to_string(u)
                         : std::to_string(static_cast<int>(static_cast<int8_t>(u)));
      return true;
    }
    case MYSQL_TYPE_SHORT:
    case MYSQL_TYPE_YEAR: {
      if (!need(2)) return false;
      const uint16_t u = read_u16_le(b, *pos);
      *pos += 2;
      *lit = is_unsigned ? std::to_string(u)
                         : std::to_string(static_cast<int>(static_cast<int16_t>(u)));
      return true;
    }
    case MYSQL_TYPE_LONG:
    case MYSQL_TYPE_INT24: {
      if (!need(4)) return false;
      const uint32_t u = read_u32_le(b, *pos);
      *pos += 4;
      *lit = is_unsigned ? std::to_string(u)
                         : std::to_string(static_cast<long long>(static_cast<int32_t>(u)));
      return true;
    }
    case MYSQL_TYPE_LONGLONG: {
      if (!need(8)) return false;
      const uint64_t u = read_u64_le(b, *pos);
      *pos += 8;
      *lit = is_unsigned ? std::to_string(u)
                         : std::to_string(static_cast<long long>(u));
      return true;
    }
    case MYSQL_TYPE_FLOAT: {
      if (!need(4)) return false;
      float f = 0;
      std::memcpy(&f, b.data() + *pos, 4);
      *pos += 4;
      char buf[40];
      std::snprintf(buf, sizeof(buf), "%.9g", static_cast<double>(f));
      *lit = buf;
      return true;
    }
    case MYSQL_TYPE_DOUBLE: {
      if (!need(8)) return false;
      double d = 0;
      std::memcpy(&d, b.data() + *pos, 8);
      *pos += 8;
      char buf[48];
      std::snprintf(buf, sizeof(buf), "%.17g", d);
      *lit = buf;
      return true;
    }
    case MYSQL_TYPE_DATE:
    case MYSQL_TYPE_NEWDATE: {
      if (!need(1)) return false;
      const std::size_t len = static_cast<unsigned char>(b[*pos]);
      *pos += 1;
      if (!need(len)) return false;
      *lit = format_date(b, *pos, len);
      *pos += len;
      return true;
    }
    case MYSQL_TYPE_DATETIME:
    case MYSQL_TYPE_TIMESTAMP: {
      if (!need(1)) return false;
      const std::size_t len = static_cast<unsigned char>(b[*pos]);
      *pos += 1;
      if (!need(len)) return false;
      *lit = format_datetime(b, *pos, len);
      *pos += len;
      return true;
    }
    case MYSQL_TYPE_TIME: {
      if (!need(1)) return false;
      const std::size_t len = static_cast<unsigned char>(b[*pos]);
      *pos += 1;
      if (!need(len)) return false;
      *lit = format_time(b, *pos, len);
      *pos += len;
      return true;
    }
    case MYSQL_TYPE_BIT: {
      Reader r(reinterpret_cast<const uint8_t*>(b.data() + *pos), left);
      std::string s;
      if (!r.lenenc_str(&s)) {
        if (err != nullptr) *err = "bad BIT parameter";
        return false;
      }
      *pos += r.position();
      *lit = hex_literal(s);
      return true;
    }
    case MYSQL_TYPE_DECIMAL:
    case MYSQL_TYPE_NEWDECIMAL: {
      Reader r(reinterpret_cast<const uint8_t*>(b.data() + *pos), left);
      std::string s;
      if (!r.lenenc_str(&s)) {
        if (err != nullptr) *err = "bad DECIMAL parameter";
        return false;
      }
      *pos += r.position();
      // Decimal text is numeric; keep it unquoted after a basic sanity check.
      bool numeric = !s.empty();
      for (char c : s) {
        if (!((c >= '0' && c <= '9') || c == '.' || c == '-' || c == '+')) {
          numeric = false;
        }
      }
      *lit = numeric ? s : quote_sql_string(s);
      return true;
    }
    default: {
      // String / blob / JSON / enum / set / geometry: length-encoded bytes.
      Reader r(reinterpret_cast<const uint8_t*>(b.data() + *pos), left);
      std::string s;
      if (!r.lenenc_str(&s)) {
        if (err != nullptr) *err = "bad string parameter";
        return false;
      }
      *pos += r.position();
      *lit = quote_sql_string(s);
      return true;
    }
  }
}

// Walks SQL outside quotes/comments, calling on_placeholder at each '?'.
template <typename Fn>
bool scan_sql(const std::string& sql, Fn on_placeholder, std::string* err) {
  bool squote = false, dquote = false, btick = false;
  bool line_comment = false, block_comment = false;
  for (std::size_t i = 0; i < sql.size(); ++i) {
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
        if (i + 1 < sql.size() && sql[i + 1] == '\'') ++i;
        else squote = false;
      }
      continue;
    }
    if (dquote) {
      if (c == '\\') {
        ++i;
      } else if (c == '"') {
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
    if (c == '?') {
      if (!on_placeholder(&i, err)) return false;
    }
  }
  return true;
}

}  // namespace

bool count_prepared_params(const std::string& sql, uint16_t* count) {
  std::size_t n = 0;
  std::string err;
  if (!scan_sql(sql,
                [&n](std::size_t*, std::string*) {
                  ++n;
                  return true;
                },
                &err)) {
    return false;
  }
  if (count != nullptr) *count = static_cast<uint16_t>(n);
  return true;
}

bool build_prepared_execute_sql(
    const std::string& sql, const std::string& payload, uint16_t num_params,
    std::vector<uint16_t>* last_types, std::vector<std::string>* long_data,
    std::vector<bool>* long_set, std::string* out, std::string* err) {
  if (out == nullptr) return false;
  Reader r(reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
  uint32_t stmt_id = 0;
  uint8_t flags = 0;
  uint32_t iteration = 0;
  if (!r.u32le(&stmt_id) || !r.u8(&flags) || !r.u32le(&iteration)) {
    if (err != nullptr) *err = "truncated COM_STMT_EXECUTE header";
    return false;
  }
  (void)stmt_id;
  (void)flags;
  (void)iteration;
  const std::size_t bitmap_len = (static_cast<std::size_t>(num_params) + 7) / 8;
  const uint8_t* bitmap = nullptr;
  if (!r.bytes(&bitmap, bitmap_len)) {
    if (err != nullptr) *err = "truncated COM_STMT_EXECUTE null bitmap";
    return false;
  }
  uint8_t new_bound = 0;
  if (!r.u8(&new_bound)) {
    if (err != nullptr) *err = "truncated COM_STMT_EXECUTE bind flag";
    return false;
  }
  std::vector<uint16_t> types;
  if (new_bound != 0) {
    for (uint16_t i = 0; i < num_params; ++i) {
      uint16_t t = 0;
      if (!r.u16le(&t)) {
        if (err != nullptr) *err = "truncated COM_STMT_EXECUTE types";
        return false;
      }
      types.push_back(t);
    }
    if (last_types != nullptr) *last_types = types;
  } else {
    if (last_types == nullptr || last_types->size() < num_params) {
      if (err != nullptr) *err = "COM_STMT_EXECUTE has no bound types";
      return false;
    }
    types.assign(last_types->begin(), last_types->begin() + num_params);
  }

  std::vector<std::string> literals;
  if (num_params == 0) {
    *out = sql;
    return true;
  }
  // Recompute with raw offset from the payload.
  std::size_t off = r.position();
  literals.clear();
  for (uint16_t i = 0; i < num_params; ++i) {
    const bool is_null = (bitmap[i / 8] & (1u << (i % 8))) != 0;
    if (is_null) {
      literals.push_back("NULL");
      continue;
    }
    if (long_set != nullptr && i < long_set->size() && (*long_set)[i]) {
      std::string v;
      if (long_data != nullptr && i < long_data->size()) v = (*long_data)[i];
      literals.push_back(quote_sql_string(v));
      continue;
    }
    std::string lit;
    std::string perr;
    const std::string remaining = payload.substr(off);
    std::size_t consumed = 0;
    if (!read_param_value(remaining, &consumed, types[i], &lit, &perr)) {
      if (err != nullptr) *err = perr.empty() ? "bad parameter value" : perr;
      return false;
    }
    literals.push_back(lit);
    off += consumed;
  }

  std::string rebuilt;
  std::size_t p = 0;
  // Because scan_sql does not copy non-placeholder text, rebuild by walking
  // again and replacing each '?' outside quotes/comments.
  rebuilt.clear();
  p = 0;
  bool squote = false, dquote = false, btick = false;
  bool line_comment = false, block_comment = false;
  for (std::size_t i = 0; i < sql.size(); ++i) {
    const char c = sql[i];
    if (line_comment) {
      rebuilt.push_back(c);
      if (c == '\n') line_comment = false;
      continue;
    }
    if (block_comment) {
      rebuilt.push_back(c);
      if (c == '*' && i + 1 < sql.size() && sql[i + 1] == '/') {
        rebuilt.push_back(sql[++i]);
        block_comment = false;
      }
      continue;
    }
    if (squote) {
      rebuilt.push_back(c);
      if (c == '\\' && i + 1 < sql.size()) {
        rebuilt.push_back(sql[++i]);
      } else if (c == '\'') {
        if (i + 1 < sql.size() && sql[i + 1] == '\'') rebuilt.push_back(sql[++i]);
        else squote = false;
      }
      continue;
    }
    if (dquote) {
      rebuilt.push_back(c);
      if (c == '\\' && i + 1 < sql.size()) {
        rebuilt.push_back(sql[++i]);
      } else if (c == '"') {
        if (i + 1 < sql.size() && sql[i + 1] == '"') rebuilt.push_back(sql[++i]);
        else dquote = false;
      }
      continue;
    }
    if (btick) {
      rebuilt.push_back(c);
      if (c == '`') {
        if (i + 1 < sql.size() && sql[i + 1] == '`') rebuilt.push_back(sql[++i]);
        else btick = false;
      }
      continue;
    }
    if (c == '-' && i + 1 < sql.size() && sql[i + 1] == '-') {
      rebuilt.push_back(c);
      rebuilt.push_back(sql[++i]);
      line_comment = true;
      continue;
    }
    if (c == '#') {
      rebuilt.push_back(c);
      line_comment = true;
      continue;
    }
    if (c == '/' && i + 1 < sql.size() && sql[i + 1] == '*') {
      rebuilt.push_back(c);
      rebuilt.push_back(sql[++i]);
      block_comment = true;
      continue;
    }
    if (c == '\'') {
      squote = true;
      rebuilt.push_back(c);
      continue;
    }
    if (c == '"') {
      dquote = true;
      rebuilt.push_back(c);
      continue;
    }
    if (c == '`') {
      btick = true;
      rebuilt.push_back(c);
      continue;
    }
    if (c == '?') {
      if (p >= literals.size()) {
        if (err != nullptr) *err = "too many placeholders in prepared SQL";
        return false;
      }
      rebuilt += literals[p++];
      continue;
    }
    rebuilt.push_back(c);
  }
  if (p != literals.size()) {
    if (err != nullptr) *err = "placeholder count does not match bound parameters";
    return false;
  }
  *out = rebuilt;
  return true;
}

}  // namespace mdp
