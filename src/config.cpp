#include "config.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>

namespace mdp {
namespace {

using FileValues = std::map<std::string, std::string>;

const FileValues* g_file_values = nullptr;

std::string trim(std::string s) {
  std::size_t begin = 0;
  while (begin < s.size() &&
         (s[begin] == ' ' || s[begin] == '\t' || s[begin] == '\r')) {
    ++begin;
  }
  std::size_t end = s.size();
  while (end > begin &&
         (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r')) {
    --end;
  }
  return s.substr(begin, end - begin);
}

std::string upper(std::string s) {
  for (char& c : s) {
    if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
  }
  return s;
}

std::string unquote(std::string s) {
  s = trim(s);
  if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') ||
                        (s.front() == '\'' && s.back() == '\''))) {
    s = s.substr(1, s.size() - 2);
  }
  return s;
}

const char* env_or(const char* key, const char* fallback) {
  const char* v = std::getenv(key);
  if (v != nullptr && v[0] != '\0') return v;
  if (g_file_values != nullptr) {
    auto it = g_file_values->find(key);
    if (it != g_file_values->end() && !it->second.empty()) {
      return it->second.c_str();
    }
  }
  return fallback;
}

bool parse_int(const char* key, const char* value, long lo, long hi, long* out,
               std::string* err) {
  errno = 0;
  char* end = nullptr;
  const long v = std::strtol(value, &end, 10);
  if (errno != 0 || end == value || *end != '\0' || v < lo || v > hi) {
    std::ostringstream os;
    os << "invalid value for " << key << ": expected integer in [" << lo << ","
       << hi << "]";
    *err = os.str();
    return false;
  }
  *out = v;
  return true;
}

bool parse_bool(const char* key, const char* value, bool* out,
                std::string* err) {
  const std::string v(value);
  if (v == "1" || v == "true" || v == "TRUE" || v == "on" || v == "yes") {
    *out = true;
    return true;
  }
  if (v == "0" || v == "false" || v == "FALSE" || v == "off" || v == "no") {
    *out = false;
    return true;
  }
  *err = std::string("invalid value for ") + key + ": expected 0 or 1";
  return false;
}

// Read a small INI file. Section names are case-insensitive. Both
//   [primary]
//   host=...
// and flat PROXY_* keys are accepted; environment variables are applied on
// top by env_or().
bool read_config_file(const std::string& path, FileValues* values,
                      std::string* err) {
  std::ifstream in(path.c_str(), std::ios::binary);
  if (!in) {
    *err = "cannot open config file " + path;
    return false;
  }

  std::string section;
  std::string line;
  int line_no = 0;
  while (std::getline(in, line)) {
    ++line_no;
    line = trim(line);
    if (line.empty() || line[0] == '#' || line[0] == ';') continue;
    if (line.front() == '[' && line.back() == ']') {
      section = upper(trim(line.substr(1, line.size() - 2)));
      continue;
    }
    const std::size_t eq = line.find('=');
    if (eq == std::string::npos) {
      std::ostringstream os;
      os << path << ":" << line_no << ": expected key=value";
      *err = os.str();
      return false;
    }
    std::string key = upper(trim(line.substr(0, eq)));
    const std::string value = unquote(line.substr(eq + 1));
    if (key.empty()) {
      std::ostringstream os;
      os << path << ":" << line_no << ": empty key";
      *err = os.str();
      return false;
    }

    std::string full;
    if (section == "PRIMARY" || section == "MYSQL") {
      full = "PROXY_PRIMARY_" + key;
    } else if (section == "MIRROR" || section == "WODENBASE") {
      full = "PROXY_MIRROR_" + key;
    } else if (section == "LOGGING") {
      if (key == "FILE" || key == "DIFF_FILE" || key == "LOG_FILE") {
        full = "PROXY_LOG_FILE";
      } else if (key == "STATE_FILE") {
        full = "PROXY_STATE_FILE";
      } else {
        full = "PROXY_" + key;
      }
    } else {
      // [proxy] and top-level keys. A top-level key that already starts with
      // PROXY_ is used unchanged; otherwise it is a proxy option.
      full = (key.rfind("PROXY_", 0) == 0) ? key : "PROXY_" + key;
    }
    (*values)[full] = value;
  }
  return true;
}

bool load_backend(const char* prefix, int default_port, BackendConfig* b,
                  std::string* err) {
  std::ostringstream host_key, port_key, user_key, pass_key, db_key;
  host_key << prefix << "_HOST";
  port_key << prefix << "_PORT";
  user_key << prefix << "_USER";
  pass_key << prefix << "_PASSWORD";
  db_key << prefix << "_DB";

  b->host = env_or(host_key.str().c_str(), "127.0.0.1");

  std::ostringstream default_port_text;
  default_port_text << default_port;
  const std::string port_value =
      env_or(port_key.str().c_str(), default_port_text.str().c_str());
  long port = default_port;
  if (!parse_int(port_key.str().c_str(), port_value.c_str(), 1, 65535, &port,
                 err)) {
    return false;
  }
  b->port = static_cast<int>(port);

  b->user = env_or(user_key.str().c_str(), "root");
  // Deliberately no default: an empty password is a legitimate configuration
  // and the proxy never invents one.
  const char* pw = std::getenv(pass_key.str().c_str());
  if (pw != nullptr) {
    b->password = pw;
  } else if (g_file_values != nullptr) {
    auto it = g_file_values->find(pass_key.str());
    b->password = (it == g_file_values->end()) ? "" : it->second;
  } else {
    b->password.clear();
  }
  b->db = env_or(db_key.str().c_str(), "");
  std::ostringstream mode_key;
  mode_key << prefix << "_SQL_MODE";
  b->session_sql_mode = env_or(mode_key.str().c_str(), "");

  if (b->host.empty()) {
    *err = host_key.str() + " must not be empty";
    return false;
  }
  if (b->port <= 0) {
    *err = port_key.str() + " must be set";
    return false;
  }
  return true;
}

}  // namespace

bool load_config(Config* out, std::string* err, const char* config_path) {
  Config c;
  FileValues file_values;
  g_file_values = nullptr;

  if (config_path != nullptr && config_path[0] != '\0') {
    if (!read_config_file(config_path, &file_values, err)) return false;
    c.config_file = config_path;
  }

  g_file_values = &file_values;

  c.listen_host = env_or("PROXY_LISTEN_HOST", "127.0.0.1");
  long v = 3307;
  const std::string listen_port = env_or("PROXY_LISTEN_PORT", "3307");
  if (!parse_int("PROXY_LISTEN_PORT", listen_port.c_str(), 1, 65535, &v,
                 err)) {
    g_file_values = nullptr;
    return false;
  }
  c.listen_port = static_cast<int>(v);

  if (!load_backend("PROXY_PRIMARY", 3306, &c.primary, err) ||
      !load_backend("PROXY_MIRROR", 18791, &c.mirror, err)) {
    g_file_values = nullptr;
    return false;
  }
  c.target_db = env_or("PROXY_TARGET_DB", "");
  if (c.target_db.empty()) c.target_db = c.primary.db;
  if (c.target_db.empty()) c.target_db = c.mirror.db;

  c.web_host = env_or("PROXY_WEB_HOST", "127.0.0.1");
  const std::string web_port = env_or("PROXY_WEB_PORT", "3308");
  if (!parse_int("PROXY_WEB_PORT", web_port.c_str(), 0, 65535, &v, err)) {
    g_file_values = nullptr;
    return false;
  }
  c.web_port = static_cast<int>(v);

  c.log_file = env_or("PROXY_LOG_FILE", "proxy-diff.jsonl");
  c.state_file = env_or("PROXY_STATE_FILE", "proxy-state.json");

  const std::string join = env_or("PROXY_READ_JOIN_MS", "200");
  if (!parse_int("PROXY_READ_JOIN_MS", join.c_str(), 0, 3600000, &v, err)) {
    g_file_values = nullptr;
    return false;
  }
  c.read_join_ms = static_cast<int>(v);
  const std::string background = env_or("PROXY_READ_BACKGROUND_MS", "30000");
  if (!parse_int("PROXY_READ_BACKGROUND_MS", background.c_str(), 1, 86400000,
                 &v, err)) {
    g_file_values = nullptr;
    return false;
  }
  c.read_background_ms = static_cast<int>(v);
  const std::string write_timeout = env_or("PROXY_WRITE_TIMEOUT_MS", "30000");
  if (!parse_int("PROXY_WRITE_TIMEOUT_MS", write_timeout.c_str(), 1, 86400000,
                 &v, err)) {
    g_file_values = nullptr;
    return false;
  }
  c.write_timeout_ms = static_cast<int>(v);

  if (!parse_bool("PROXY_STOP_ON_READ_MISMATCH",
                  env_or("PROXY_STOP_ON_READ_MISMATCH", "1"),
                  &c.stop_on_read_mismatch, err)) {
    g_file_values = nullptr;
    return false;
  }
  if (!parse_bool("PROXY_RESET_FAILURE",
                  env_or("PROXY_RESET_FAILURE", "0"), &c.reset_failure,
                  err)) {
    g_file_values = nullptr;
    return false;
  }

  const std::string max_result = env_or("PROXY_MAX_RESULT_BYTES", "1048576");
  if (!parse_int("PROXY_MAX_RESULT_BYTES", max_result.c_str(), 1024,
                 64L * 1024L * 1024L, &v, err)) {
    g_file_values = nullptr;
    return false;
  }
  c.max_result_bytes = static_cast<std::size_t>(v);

  const std::string connect_timeout = env_or("PROXY_CONNECT_TIMEOUT_SEC", "5");
  if (!parse_int("PROXY_CONNECT_TIMEOUT_SEC", connect_timeout.c_str(), 1, 300,
                 &v, err)) {
    g_file_values = nullptr;
    return false;
  }
  c.connect_timeout_sec = static_cast<int>(v);

  g_file_values = nullptr;
  *out = c;
  return true;
}

std::string describe_config(const Config& cfg) {
  std::ostringstream os;
  if (!cfg.config_file.empty()) os << "config=" << cfg.config_file << "\n";
  os << "listen=" << cfg.listen_host << ":" << cfg.listen_port << "\n";
  os << "target_db=" << cfg.target_db << "\n";
  os << "dashboard=http://" << cfg.web_host << ":" << cfg.web_port << "\n";
  os << "primary(mysql)=" << cfg.primary.user << "@" << cfg.primary.host << ":"
     << cfg.primary.port << " db='" << cfg.primary.db << "'\n";
  os << "mirror(wodenbase)=" << cfg.mirror.user << "@" << cfg.mirror.host << ":"
     << cfg.mirror.port << " db='" << cfg.mirror.db << "'";
  if (!cfg.mirror.session_sql_mode.empty()) {
    os << " sql_mode='" << cfg.mirror.session_sql_mode << "'";
  }
  os << "\n";
  os << "log_file=" << cfg.log_file << "\n";
  os << "state_file=" << cfg.state_file << "\n";
  os << "read_join_ms=" << cfg.read_join_ms
     << " read_background_ms=" << cfg.read_background_ms
     << " write_timeout_ms=" << cfg.write_timeout_ms << "\n";
  os << "stop_on_read_mismatch=" << (cfg.stop_on_read_mismatch ? 1 : 0)
     << " reset_failure=" << (cfg.reset_failure ? 1 : 0) << "\n";
  os << "max_result_bytes=" << cfg.max_result_bytes << "\n";
  return os.str();
}

}  // namespace mdp
