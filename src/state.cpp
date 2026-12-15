#include "state.h"

#include <cstdio>
#include <cstring>
#include <fstream>

#ifdef _WIN32
#include <windows.h>
#endif

#include "compare.h"  // json_quote

namespace mdp {
namespace {

// Minimal extraction of a top-level string field from the state file. The
// file is written by this program, so a full JSON parser would be overkill;
// values are always JSON-escaped strings produced by json_quote().
bool extract_field(const std::string& text, const std::string& key,
                   std::string* out) {
  const std::string needle = "\"" + key + "\":";
  std::size_t pos = text.find(needle);
  if (pos == std::string::npos) return false;
  pos += needle.size();
  while (pos < text.size() &&
         (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\n')) {
    ++pos;
  }
  if (pos >= text.size()) return false;
  if (text[pos] == 'n') {  // null
    out->clear();
    return true;
  }
  if (text[pos] != '"') return false;
  ++pos;
  std::string v;
  while (pos < text.size()) {
    char c = text[pos];
    if (c == '"') {
      *out = v;
      return true;
    }
    if (c == '\\' && pos + 1 < text.size()) {
      char n = text[pos + 1];
      switch (n) {
        case 'n': v.push_back('\n'); break;
        case 't': v.push_back('\t'); break;
        case 'r': v.push_back('\r'); break;
        case '"': v.push_back('"'); break;
        case '\\': v.push_back('\\'); break;
        case '/': v.push_back('/'); break;
        default: v.push_back(n); break;
      }
      pos += 2;
      continue;
    }
    v.push_back(c);
    ++pos;
  }
  return false;
}

bool extract_bool(const std::string& text, const std::string& key,
                  bool* out) {
  const std::string needle = "\"" + key + "\":";
  std::size_t pos = text.find(needle);
  if (pos == std::string::npos) return false;
  pos += needle.size();
  while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t')) ++pos;
  if (text.compare(pos, 4, "true") == 0) {
    *out = true;
    return true;
  }
  if (text.compare(pos, 5, "false") == 0) {
    *out = false;
    return true;
  }
  return false;
}

}  // namespace

bool FailureState::init(const Config& cfg, std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  path_ = cfg.state_file;

  std::string text;
  {
    std::ifstream in(path_.c_str(), std::ios::binary);
    if (in) {
      std::string line;
      while (std::getline(in, line)) {
        text.append(line);
        text.push_back('\n');
      }
    }
  }

  bool was_failed = false;
  if (!text.empty()) {
    extract_bool(text, "failed", &was_failed);
    extract_field(text, "stopped_at", &stopped_at_);
    extract_field(text, "reason", &reason_);
    extract_field(text, "last_sql", &last_sql_);
  }

  if (cfg.reset_failure) {
    // The operator asked for a fresh start. Re-enable Wodenbase and persist
    // that decision immediately, so a crash before the next failure cannot
    // resurrect the old latch.
    failed_ = false;
    stopped_at_.clear();
    reason_.clear();
    last_sql_.clear();
    mysql_position_json_.clear();
    mirror_position_json_.clear();
    if (!text.empty()) {
      std::string werr;
      if (!write_locked(&werr)) {
        *err = werr;
        return false;
      }
    }
    return true;
  }

  failed_ = was_failed;
  return true;
}

bool FailureState::failed() const {
  std::lock_guard<std::mutex> lock(mu_);
  return failed_;
}

std::string FailureState::stopped_at() const {
  std::lock_guard<std::mutex> lock(mu_);
  return stopped_at_;
}

std::string FailureState::reason() const {
  std::lock_guard<std::mutex> lock(mu_);
  return reason_;
}

std::string FailureState::last_sql() const {
  std::lock_guard<std::mutex> lock(mu_);
  return last_sql_;
}

bool FailureState::fail(const std::string& reason, const std::string& last_sql,
                        const BinlogPosition& mysql_pos,
                        const BinlogPosition& mirror_pos, std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  failed_ = true;
  stopped_at_ = iso8601_now_seconds();
  reason_ = reason;
  last_sql_ = last_sql;
  mysql_position_json_ = binlog_position_to_json(mysql_pos);
  mirror_position_json_ = binlog_position_to_json(mirror_pos);
  return write_locked(err);
}

bool FailureState::clear(std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  failed_ = false;
  stopped_at_.clear();
  reason_.clear();
  last_sql_.clear();
  mysql_position_json_.clear();
  mirror_position_json_.clear();
  return write_locked(err);
}

bool FailureState::write_locked(std::string* err) {
  std::string body = "{\"failed\":";
  body += failed_ ? "true" : "false";
  body += ",\"proxy\":\"mysql-dual-proxy\"";
  body += ",\"stopped_at\":";
  body += stopped_at_.empty() ? "null" : json_quote(stopped_at_);
  body += ",\"reason\":";
  body += reason_.empty() ? "null" : json_quote(reason_);
  body += ",\"last_sql\":";
  body += last_sql_.empty() ? "null" : json_quote(last_sql_);
  body += ",\"mysql_binlog\":";
  body += mysql_position_json_.empty() ? "null" : mysql_position_json_;
  body += ",\"wodenbase_binlog\":";
  body += mirror_position_json_.empty() ? "null" : mirror_position_json_;
  body += "}\n";

  // Write-then-rename keeps the file readable if the process dies mid-write.
  std::string tmp = path_ + ".tmp";
  {
    std::ofstream out(tmp.c_str(), std::ios::out | std::ios::trunc |
                                       std::ios::binary);
    if (!out) {
      *err = "cannot write state file " + tmp;
      return false;
    }
    out.write(body.data(), static_cast<std::streamsize>(body.size()));
    out.flush();
    if (!out) {
      *err = "cannot write state file " + tmp;
      return false;
    }
  }
#ifdef _WIN32
  if (!MoveFileExA(tmp.c_str(), path_.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    *err = "cannot replace state file " + path_;
    return false;
  }
#else
  if (std::rename(tmp.c_str(), path_.c_str()) != 0) {
    *err = "cannot rename state file " + tmp;
    return false;
  }
#endif
  return true;
}

std::string FailureState::stopped_json() const {
  std::lock_guard<std::mutex> lock(mu_);
  std::string out = "{\"failed\":";
  out += failed_ ? "true" : "false";
  out += ",\"stopped_at\":";
  out += stopped_at_.empty() ? "null" : json_quote(stopped_at_);
  out += ",\"reason\":";
  out += reason_.empty() ? "null" : json_quote(reason_);
  out += ",\"mysql_binlog\":";
  out += mysql_position_json_.empty() ? "null" : mysql_position_json_;
  out += ",\"wodenbase_binlog\":";
  out += mirror_position_json_.empty() ? "null" : mirror_position_json_;
  out += "}";
  return out;
}

}  // namespace mdp
