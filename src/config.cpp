#include "config.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "fsutil.h"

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

std::string lower(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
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

// Effective value plus where it came from. CLI > env > file > default.
struct Sourced {
  std::string value;
  const char* source = "default";
};

Sourced env_or_sourced(const char* key, const std::string& fallback) {
  Sourced out;
  out.value = fallback;
  const char* v = std::getenv(key);
  if (v != nullptr && v[0] != '\0') {
    out.value = v;
    out.source = "env";
    return out;
  }
  if (g_file_values != nullptr) {
    auto it = g_file_values->find(key);
    if (it != g_file_values->end() && !it->second.empty()) {
      out.value = it->second;
      out.source = "file";
    }
  }
  return out;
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
  const std::string v = lower(value);
  if (v == "1" || v == "true" || v == "on" || v == "yes") {
    *out = true;
    return true;
  }
  if (v == "0" || v == "false" || v == "off" || v == "no") {
    *out = false;
    return true;
  }
  *err = std::string("invalid value for ") + key + ": expected 0 or 1";
  return false;
}

bool parse_mode(const std::string& value, std::string* out, std::string* err) {
  const std::string v = lower(value);
  if (v == "mirror_test" || v == "binlog_test" ||
      v == "read_write_split" || v == "failover") {
    *out = v;
    return true;
  }
  *err = "invalid mode '" + value +
         "': expected mirror_test, binlog_test, read_write_split or failover";
  return false;
}

bool parse_read_mode(const std::string& value, std::string* out,
                     std::string* err) {
  const std::string v = lower(trim(value));
  if (v == "primary" || v == "replica" || v == "race") {
    *out = v;
    return true;
  }
  *err = "invalid read_mode '" + value +
         "': expected primary, replica or race";
  return false;
}

bool parse_engine(const char* key, const std::string& value, std::string* out,
                  std::string* err) {
  const std::string v = lower(value);
  if (v == "mysql" || v == "mariadb" || v == "wodenbase") {
    *out = v;
    return true;
  }
  *err = std::string("invalid ") + key + " '" + value +
         "': expected mysql, mariadb or wodenbase";
  return false;
}

// Normalize a comma-separated sql_mode list: trim, uppercase, drop empty
// entries and duplicates. Allows standard MySQL mode names; unknown names are
// passed through after syntax validation so newer modes are not blocked.
bool normalize_sql_mode(const std::string& in, std::string* out,
                        std::string* err) {
  std::string result;
  std::vector<std::string> seen;
  std::size_t start = 0;
  while (start <= in.size()) {
    std::size_t end = in.find(',', start);
    if (end == std::string::npos) end = in.size();
    std::string part = trim(in.substr(start, end - start));
    for (char& ch : part) {
      if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
    }
    if (!part.empty()) {
      bool valid = true;
      for (char ch : part) {
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
              ch == '_')) {
          valid = false;
          break;
        }
      }
      if (!valid) {
        *err = "invalid sql_mode flag '" + part +
               "': expected comma-separated names like STRICT_TRANS_TABLES";
        return false;
      }
      if (std::find(seen.begin(), seen.end(), part) == seen.end()) {
        seen.push_back(part);
        if (!result.empty()) result.push_back(',');
        result += part;
      }
    }
    if (end == in.size()) break;
    start = end + 1;
  }
  *out = result;
  return true;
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

    // A fully-qualified flat key is used as-is even inside a section. The
    // config editor appends new PROXY_* keys at the end of the file, which may
    // land after a section header; treating them as section members would
    // silently rename them (PROXY_PRIMARY_PROXY_REPLICA_ENGINE).
    if (key.rfind("PROXY_", 0) == 0) {
      (*values)[key] = value;
      continue;
    }
    std::string full;
    if (section == "PRIMARY" || section == "MYSQL") {
      full = (key == "SQL_MODE") ? "PROXY_PRIMARY_SQL_MODE"
                                 : (key == "ENGINE" ? "PROXY_PRIMARY_ENGINE"
                                                    : "PROXY_PRIMARY_" + key);
    } else if (section == "REPLICA" || section == "MIRROR" ||
               section == "WODENBASE") {
      if (key == "SQL_MODE") {
        full = "PROXY_MIRROR_SQL_MODE";
      } else if (key == "ENGINE") {
        full = "PROXY_REPLICA_ENGINE";
      } else {
        full = "PROXY_MIRROR_" + key;
      }
    } else if (section == "BINLOG") {
      full = "PROXY_BINLOG_" + key;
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
                  std::string* err, std::map<std::string, std::string>* sources,
                  const char* source_name) {
  std::ostringstream host_key, port_key, user_key, pass_key, db_key, engine_key,
      alias_key;
  const std::string prefix8(prefix);
  const bool is_primary = prefix8.find("PRIMARY") != std::string::npos;
  alias_key << prefix << "_ALIAS";
  host_key << prefix << "_HOST";
  port_key << prefix << "_PORT";
  user_key << prefix << "_USER";
  pass_key << prefix << "_PASSWORD";
  db_key << prefix << "_DB";
  engine_key << prefix << "_ENGINE";

  b->alias = env_or_sourced(alias_key.str().c_str(), "").value;
  const Sourced host = env_or_sourced(host_key.str().c_str(), "127.0.0.1");
  b->host = host.value;
  (*sources)[source_name] = host.source;

  std::ostringstream default_port_text;
  default_port_text << default_port;
  const Sourced port_value =
      env_or_sourced(port_key.str().c_str(), default_port_text.str());
  long port = default_port;
  if (!parse_int(port_key.str().c_str(), port_value.value.c_str(), 1, 65535,
                 &port, err)) {
    return false;
  }
  b->port = static_cast<int>(port);

  const Sourced user = env_or_sourced(user_key.str().c_str(), "root");
  b->user = user.value;
  // Deliberately no default: an empty password is a legitimate configuration
  // and the proxy never invents one.
  b->password.clear();
  const char* pw = std::getenv(pass_key.str().c_str());
  if (pw != nullptr) {
    b->password = pw;
  } else if (g_file_values != nullptr) {
    auto it = g_file_values->find(pass_key.str());
    b->password = (it == g_file_values->end()) ? "" : it->second;
  }
  const Sourced db = env_or_sourced(db_key.str().c_str(), "");
  b->db = db.value;
  // The replica engine has two spellings: PROXY_MIRROR_ENGINE (the flat form
  // of the [mirror] section) and PROXY_REPLICA_ENGINE (the documented
  // replica.engine key). Both are accepted; the explicit mirror form wins.
  Sourced engine;
  if (is_primary) {
    engine = env_or_sourced("PROXY_PRIMARY_ENGINE", "mysql");
  } else {
    engine = env_or_sourced(engine_key.str().c_str(), "");
    if (engine.value.empty()) {
      engine = env_or_sourced("PROXY_REPLICA_ENGINE", "mysql");
    }
  }
  if (!parse_engine(engine_key.str().c_str(), engine.value, &b->engine, err)) {
    return false;
  }
  std::ostringstream mode_key;
  mode_key << prefix << "_SQL_MODE";
  b->session_sql_mode = env_or_sourced(mode_key.str().c_str(), "").value;
  std::ostringstream tls_key;
  tls_key << prefix << "_TLS";
  const std::string tls =
      lower(env_or_sourced(tls_key.str().c_str(), "disabled").value);
  if (tls == "required" || tls == "1" || tls == "true" || tls == "on") {
    b->tls_mode = "required";
  } else if (tls == "verify_ca") {
    b->tls_mode = "verify_ca";
  } else if (tls == "verify_identity") {
    b->tls_mode = "verify_identity";
  } else if (tls == "disabled" || tls == "0" || tls == "false" ||
             tls == "off" || tls.empty()) {
    b->tls_mode = "disabled";
  } else {
    *err = "invalid value for " + tls_key.str() +
           ": expected disabled, required, verify_ca or verify_identity";
    return false;
  }
  std::ostringstream ca_key;
  ca_key << prefix << "_TLS_CA";
  b->tls_ca = env_or_sourced(ca_key.str().c_str(), "").value;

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

bool valid_binlog_source_log_file(const std::string& file) {
  if (file.empty()) return false;
  for (unsigned char c : file) {
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '.' || c == '_' ||
                    c == '-';
    if (!ok) return false;
  }
  return true;
}

bool normalize_sql_mode_value(const std::string& in, std::string* out,
                              std::string* err) {
  return normalize_sql_mode(in, out, err);
}

bool normalize_read_mode(const std::string& in, std::string* out,
                         std::string* err) {
  return parse_read_mode(in, out, err);
}

std::string canonical_host(std::string host) {
  host = trim(host);
  for (char& ch : host) {
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  }
  if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
    host = host.substr(1, host.size() - 2);
  }
  while (!host.empty() && host.back() == '.') host.pop_back();
  if (host == "localhost") host = "127.0.0.1";
  return host;
}

bool is_local_service_host(const std::string& host) {
  const std::string h = canonical_host(host);
  if (h == "0.0.0.0" || h == "::") return true;
  return is_loopback_host(h);
}

bool same_upstream_endpoint(const std::string& a_host, int a_port,
                            const std::string& b_host, int b_port) {
  if (a_port != b_port) return false;
  const std::string a = canonical_host(a_host);
  const std::string b = canonical_host(b_host);
  if (a == b) return true;
  // localhost / 127.x / ::1 / 0.0.0.0 / :: all name this host in common
  // configurations; treating them as the same endpoint prevents configuring
  // the local server as both primary and replica.
  if (is_local_service_host(a) && is_local_service_host(b)) return true;
  return false;
}

bool validate_topology(const Config& cfg, std::string* err) {
  // Mode-specific engine rules. binlog_test assumes Wodenbase is the
  // authoritative primary and MySQL 8 is a binlog-synchronized replica that
  // only receives read-only timing queries. mirror_test keeps MySQL primary.
  if (cfg.mode == "binlog_test") {
    if (cfg.primary.engine != "wodenbase") {
      *err = "binlog_test mode requires primary_engine=wodenbase (got '" +
             cfg.primary.engine + "')";
      return false;
    }
    if (cfg.mirror.engine != "mysql") {
      *err = "binlog_test mode requires replica_engine=mysql (got '" +
             cfg.mirror.engine + "')";
      return false;
    }
  } else if (cfg.mode == "mirror_test") {
    if (cfg.primary.engine != "mysql") {
      *err = "primary_engine " + cfg.primary.engine +
             " is not supported in mirror_test; only mysql is accepted";
      return false;
    }
    if (cfg.mirror.engine != "mysql" && cfg.mirror.engine != "mariadb" &&
        cfg.mirror.engine != "wodenbase") {
      *err = "replica_engine " + cfg.mirror.engine + " is not recognized";
      return false;
    }
  }
  if (same_upstream_endpoint(cfg.primary.host, cfg.primary.port,
                             cfg.mirror.host, cfg.mirror.port)) {
    *err = "主库与从库不能指向同一个地址和端口（" + canonical_host(cfg.primary.host) +
           ":" + std::to_string(cfg.primary.port) +
           "）；请为从库配置独立的实例或端口";
    return false;
  }
  if (cfg.web_port > 0 && cfg.listen_port == cfg.web_port) {
    *err = "代理监听端口 listen_port 与控制台端口 web_port 不能相同";
    return false;
  }
  struct Endpoint {
    const char* name;
    const BackendConfig* b;
  };
  const Endpoint endpoints[] = {{"主库", &cfg.primary},
                                {"从库", &cfg.mirror}};
  for (const Endpoint& e : endpoints) {
    if (!is_local_service_host(e.b->host)) continue;
    if (e.b->port == cfg.listen_port) {
      *err = std::string(e.name) + "端口 " + std::to_string(e.b->port) +
             " 与本服务代理监听端口相同（会形成递归代理/端口冲突）";
      return false;
    }
    if (cfg.web_port > 0 && e.b->port == cfg.web_port) {
      *err = std::string(e.name) + "端口 " + std::to_string(e.b->port) +
             " 与本服务控制台端口 web_port=" + std::to_string(cfg.web_port) +
             " 相同（端口冲突）";
      return false;
    }
  }
  return true;
}

bool load_config(Config* out, std::string* err, const char* config_path,
                 const ConfigOverrides& cli) {
  Config c;
  FileValues file_values;
  g_file_values = nullptr;

  std::string effective_config;
  if (config_path != nullptr && config_path[0] != '\0') {
    effective_config = config_path;
  } else {
    const std::string dir = cli.has_data_dir ? cli.data_dir : "data";
    const std::string candidate = dir + "/proxy.ini";
    std::ifstream probe(candidate.c_str());
    if (probe.good()) effective_config = candidate;
  }
  if (!effective_config.empty()) {
    if (!read_config_file(effective_config, &file_values, err)) return false;
    c.config_file = effective_config;
  }

  g_file_values = &file_values;

  auto finish = [&](bool ok) {
    g_file_values = nullptr;
    return ok;
  };

  // Data directory: CLI, then UVDBPROXY_DATA_DIR, then PROXY_DATA_DIR, then the
  // XDG default.
  {
    const Sourced env_data = env_or_sourced("UVDBPROXY_DATA_DIR", "");
    if (cli.has_data_dir) {
      c.data_dir = cli.data_dir;
      c.field_sources["data_dir"] = "cli";
    } else if (!env_data.value.empty()) {
      c.data_dir = env_data.value;
      c.field_sources["data_dir"] = env_data.source;
    } else {
      const Sourced proxy_data = env_or_sourced("PROXY_DATA_DIR", "");
      if (!proxy_data.value.empty()) {
        c.data_dir = proxy_data.value;
        c.field_sources["data_dir"] = proxy_data.source;
      } else {
        c.data_dir = default_data_dir();
        c.field_sources["data_dir"] = "default";
      }
    }
    if (c.data_dir.empty()) {
      *err =
          "cannot determine the data directory: set --data-dir or "
          "XDG_DATA_HOME/HOME";
      return finish(false);
    }
  }

  // Mode.
  {
    const Sourced mode = env_or_sourced("PROXY_MODE", "mirror_test");
    std::string value = mode.value;
    const char* source = mode.source;
    if (cli.has_mode) {
      value = cli.mode;
      source = "cli";
    }
    if (!parse_mode(value, &c.mode, err)) return finish(false);
    c.field_sources["mode"] = source;
  }

  // Read routing policy. Defaults to primary so existing behavior is unchanged.
  {
    const Sourced rm = env_or_sourced("PROXY_READ_MODE", "primary");
    std::string value = rm.value;
    const char* source = rm.source;
    if (cli.has_read_mode) {
      value = cli.read_mode;
      source = "cli";
    }
    if (!parse_read_mode(value, &c.read_mode, err)) return finish(false);
    c.field_sources["read_mode"] = source;
  }

  // Remote opt-in. UVDBPROXY_ALLOW_REMOTE is the documented switch;
  // PROXY_ALLOW_REMOTE is accepted for symmetry with the other keys.
  {
    const Sourced env_remote =
        env_or_sourced("UVDBPROXY_ALLOW_REMOTE",
                       env_or_sourced("PROXY_ALLOW_REMOTE", "0").value);
    std::string value = env_remote.value;
    const char* source = env_remote.source;
    if (cli.has_allow_remote) {
      value = cli.allow_remote ? "1" : "0";
      source = "cli";
    }
    if (!parse_bool("allow_remote", value.c_str(), &c.allow_remote, err)) {
      return finish(false);
    }
    c.field_sources["allow_remote"] = source;
  }

  // Listen address. The CLI wins for both fields independently.
  {
    Sourced host = env_or_sourced("PROXY_LISTEN_HOST", "127.0.0.1");
    if (cli.has_listen_host) {
      host.value = cli.listen_host;
      host.source = "cli";
    }
    c.listen_host = host.value;
    c.field_sources["listen_host"] = host.source;

    Sourced port = env_or_sourced("PROXY_LISTEN_PORT", "3307");
    long v = 3307;
    if (cli.has_listen_port) {
      v = cli.listen_port;
      c.field_sources["listen_port"] = "cli";
    } else {
      if (!parse_int("PROXY_LISTEN_PORT", port.value.c_str(), 1, 65535, &v,
                     err)) {
        return finish(false);
      }
      c.field_sources["listen_port"] = port.source;
    }
    c.listen_port = static_cast<int>(v);
  }

  if (!load_backend("PROXY_PRIMARY", 3306, &c.primary, err, &c.field_sources,
                    "primary") ||
      !load_backend("PROXY_MIRROR", 18791, &c.mirror, err, &c.field_sources,
                    "replica")) {
    return finish(false);
  }
  if (c.mirror.engine != "mysql") {
    // A replica engine chosen through PROXY_REPLICA_ENGINE (rather than the
    // [mirror] engine key) is still an explicit configuration.
    if (std::getenv("PROXY_REPLICA_ENGINE") != nullptr) {
      c.field_sources["replica"] = "env";
    } else if (g_file_values != nullptr &&
               g_file_values->count("PROXY_REPLICA_ENGINE") != 0) {
      c.field_sources["replica"] = "file";
    }
  }
  // primary.engine is mysql for mirror_test and wodenbase for binlog_test;
  // the exact combination is validated by validate_topology() below.

  c.target_db = env_or_sourced("PROXY_TARGET_DB", "").value;
  if (c.target_db.empty()) c.target_db = c.primary.db;
  if (c.target_db.empty()) c.target_db = c.mirror.db;

  {
    const Sourced mode = env_or_sourced("PROXY_SQL_MODE", "");
    if (!normalize_sql_mode(mode.value, &c.sql_mode, err)) {
      return finish(false);
    }
    c.field_sources["sql_mode"] = mode.source;
  }

  {
    Sourced host = env_or_sourced("PROXY_WEB_HOST", "127.0.0.1");
    if (cli.has_web_host) {
      host.value = cli.web_host;
      host.source = "cli";
    }
    c.web_host = host.value;
    c.field_sources["web_host"] = host.source;

    Sourced port = env_or_sourced("PROXY_WEB_PORT", "3308");
    long v = 3308;
    if (cli.has_web_port) {
      v = cli.web_port;
      c.field_sources["web_port"] = "cli";
    } else {
      if (!parse_int("PROXY_WEB_PORT", port.value.c_str(), 0, 65535, &v, err)) {
        return finish(false);
      }
      c.field_sources["web_port"] = port.source;
    }
    c.web_port = static_cast<int>(v);
  }

  // Runtime files default under the data directory so an explicit --data-dir
  // keeps a run self-contained. Existing commands that read/write the files
  // by relative path keep working when --data-dir is left at its default.
  const Sourced log_file = env_or_sourced("PROXY_LOG_FILE", "proxy-diff.jsonl");
  c.log_file = log_file.value;
  if (std::strcmp(log_file.source, "default") == 0) {
    c.log_file = c.data_dir + "/" + log_file.value;
  }
  const Sourced state_file =
      env_or_sourced("PROXY_STATE_FILE", "proxy-state.json");
  c.state_file = state_file.value;
  if (std::strcmp(state_file.source, "default") == 0) {
    c.state_file = c.data_dir + "/" + state_file.value;
  }

  const std::string join = env_or_sourced("PROXY_READ_JOIN_MS", "200").value;
  long v = 0;
  if (!parse_int("PROXY_READ_JOIN_MS", join.c_str(), 0, 3600000, &v, err)) {
    return finish(false);
  }
  c.read_join_ms = static_cast<int>(v);
  const std::string background =
      env_or_sourced("PROXY_READ_BACKGROUND_MS", "30000").value;
  if (!parse_int("PROXY_READ_BACKGROUND_MS", background.c_str(), 1, 86400000,
                 &v, err)) {
    return finish(false);
  }
  c.read_background_ms = static_cast<int>(v);
  const std::string write_timeout =
      env_or_sourced("PROXY_WRITE_TIMEOUT_MS", "30000").value;
  if (!parse_int("PROXY_WRITE_TIMEOUT_MS", write_timeout.c_str(), 1, 86400000,
                 &v, err)) {
    return finish(false);
  }
  c.write_timeout_ms = static_cast<int>(v);

  if (!parse_bool("PROXY_STOP_ON_READ_MISMATCH",
                  env_or_sourced("PROXY_STOP_ON_READ_MISMATCH", "0")
                      .value.c_str(),
                  &c.stop_on_read_mismatch, err)) {
    return finish(false);
  }
  if (!parse_bool("PROXY_ENABLED",
                  env_or_sourced("PROXY_ENABLED", "0").value.c_str(),
                  &c.proxy_enabled, err)) {
    return finish(false);
  }
  if (!parse_bool("PROXY_RESET_FAILURE",
                  env_or_sourced("PROXY_RESET_FAILURE", "0").value.c_str(),
                  &c.reset_failure, err)) {
    return finish(false);
  }

  const std::string max_result =
      env_or_sourced("PROXY_MAX_RESULT_BYTES", "1048576").value;
  if (!parse_int("PROXY_MAX_RESULT_BYTES", max_result.c_str(), 1024,
                 64L * 1024L * 1024L, &v, err)) {
    return finish(false);
  }
  c.max_result_bytes = static_cast<std::size_t>(v);

  const std::string connect_timeout =
      env_or_sourced("PROXY_CONNECT_TIMEOUT_SEC", "5").value;
  if (!parse_int("PROXY_CONNECT_TIMEOUT_SEC", connect_timeout.c_str(), 1, 300,
                 &v, err)) {
    return finish(false);
  }
  c.connect_timeout_sec = static_cast<int>(v);

  // binlog_test replication monitoring/source configuration. Passwords are
  // loaded like the upstream passwords and are never reported in errors.
  {
    const Sourced b_user =
        env_or_sourced("PROXY_BINLOG_SOURCE_USER", "");
    c.binlog_source_user = b_user.value;
    c.field_sources["binlog_source_user"] = b_user.source;
    c.binlog_source_password.clear();
    const char* bpw = std::getenv("PROXY_BINLOG_SOURCE_PASSWORD");
    if (bpw != nullptr) {
      c.binlog_source_password = bpw;
      c.field_sources["binlog_source_password"] = "env";
    } else if (g_file_values != nullptr) {
      auto it = g_file_values->find("PROXY_BINLOG_SOURCE_PASSWORD");
      c.binlog_source_password =
          (it == g_file_values->end()) ? "" : it->second;
      c.field_sources["binlog_source_password"] =
          (it == g_file_values->end()) ? "default" : "file";
    } else {
      c.field_sources["binlog_source_password"] = "default";
    }
    const Sourced b_file =
        env_or_sourced("PROXY_BINLOG_SOURCE_LOG_FILE", "");
    c.binlog_source_log_file = trim(b_file.value);
    c.field_sources["binlog_source_log_file"] = b_file.source;
    if (!c.binlog_source_log_file.empty() &&
        !valid_binlog_source_log_file(c.binlog_source_log_file)) {
      *err = "invalid value for PROXY_BINLOG_SOURCE_LOG_FILE: expected "
             "[A-Za-z0-9._-]";
      return finish(false);
    }
    const Sourced b_pos =
        env_or_sourced("PROXY_BINLOG_SOURCE_LOG_POS", "4");
    if (!parse_int("PROXY_BINLOG_SOURCE_LOG_POS", b_pos.value.c_str(), 4,
                   2147483647L, &v, err)) {
      return finish(false);
    }
    c.binlog_source_log_pos = static_cast<long long>(v);
    c.field_sources["binlog_source_log_pos"] = b_pos.source;
    const Sourced b_interval =
        env_or_sourced("PROXY_BINLOG_MONITOR_INTERVAL_MS", "2000");
    if (!parse_int("PROXY_BINLOG_MONITOR_INTERVAL_MS",
                   b_interval.value.c_str(), 500, 60000, &v, err)) {
      return finish(false);
    }
    c.binlog_monitor_interval_ms = static_cast<int>(v);
    c.field_sources["binlog_monitor_interval_ms"] = b_interval.source;
    const Sourced b_delay =
        env_or_sourced("PROXY_BINLOG_DELAY_ALERT_S", "10");
    if (!parse_int("PROXY_BINLOG_DELAY_ALERT_S", b_delay.value.c_str(), 0,
                   86400, &v, err)) {
      return finish(false);
    }
    c.binlog_delay_alert_s = static_cast<int>(v);
    c.field_sources["binlog_delay_alert_s"] = b_delay.source;
  }

  g_file_values = nullptr;
  if (!validate_topology(c, err)) return false;
  *out = c;
  return true;
}

std::string describe_config(const Config& cfg) {
  std::ostringstream os;
  if (!cfg.config_file.empty()) os << "config=" << cfg.config_file << "\n";
  os << "data_dir=" << cfg.data_dir << "\n";
  os << "mode=" << cfg.mode << "\n";
  os << "read_mode=" << cfg.read_mode << "\n";
  os << "proxy_enabled=" << (cfg.proxy_enabled ? "1" : "0") << "\n";
  os << "listen=" << cfg.listen_host << ":" << cfg.listen_port << "\n";
  os << "target_db=" << cfg.target_db << "\n";
  if (!cfg.sql_mode.empty()) os << "sql_mode=" << cfg.sql_mode << "\n";
  os << "dashboard=http://" << cfg.web_host << ":" << cfg.web_port << "\n";
  os << "primary(" << cfg.primary.engine << ")=" << cfg.primary.user << "@"
     << cfg.primary.host << ":" << cfg.primary.port << " db='"
     << cfg.primary.db << "'\n";
  os << "replica(" << cfg.mirror.engine << ")=" << cfg.mirror.user << "@"
     << cfg.mirror.host << ":" << cfg.mirror.port << " db='" << cfg.mirror.db
     << "'";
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
  if (!cfg.binlog_source_user.empty() ||
      !cfg.binlog_source_log_file.empty()) {
    os << "binlog_source=" << cfg.binlog_source_user << "@"
       << cfg.primary.host << ":" << cfg.primary.port << " file='"
       << cfg.binlog_source_log_file << "' pos=" << cfg.binlog_source_log_pos
       << " password_set="
       << (cfg.binlog_source_password.empty() ? 0 : 1) << "\n";
  }
  os << "binlog_monitor_interval_ms=" << cfg.binlog_monitor_interval_ms
     << " binlog_delay_alert_s=" << cfg.binlog_delay_alert_s << "\n";
  os << "max_result_bytes=" << cfg.max_result_bytes << "\n";
  os << "allow_remote=" << (cfg.allow_remote ? 1 : 0) << "\n";
  return os.str();
}

bool has_remote_listen(const Config& cfg) {
  if (!is_loopback_host(cfg.listen_host)) return true;
  if (cfg.web_port > 0 && !is_loopback_host(cfg.web_host)) return true;
  return false;
}

std::string remote_warning(const Config& cfg) {
  std::ostringstream os;
  os << "WARNING: non-loopback listener requested.\n";
  if (!is_loopback_host(cfg.listen_host)) {
    os << "  MySQL proxy: " << cfg.listen_host << ":" << cfg.listen_port
       << "\n";
  }
  if (cfg.web_port > 0 && !is_loopback_host(cfg.web_host)) {
    os << "  Web console: " << cfg.web_host << ":" << cfg.web_port << "\n";
  }
  os << "  TLS is optional; configure primary/mirror tls and tls_ca to protect "
        "cleartext.\n"
        "  Restrict the port with a firewall and, for the console, use a "
        "local reverse proxy with TLS.\n";
  return os.str();
}

bool engine_is_experimental(const std::string& engine) {
  return engine != "mysql";
}

std::string validate_startup(const Config& cfg, bool auth_ready) {
  if (cfg.mode != "mirror_test" && cfg.mode != "binlog_test") {
    return "mode " + cfg.mode + " is planned but not implemented in 0.2.45";
  }
  if (cfg.mode == "binlog_test") {
    if (cfg.primary.engine != "wodenbase") {
      return "binlog_test mode requires primary_engine=wodenbase (got '" +
             cfg.primary.engine + "')";
    }
    if (cfg.mirror.engine != "mysql") {
      return "binlog_test mode requires replica_engine=mysql (got '" +
             cfg.mirror.engine + "')";
    }
  } else {
    if (cfg.primary.engine != "mysql") {
      return "primary_engine " + cfg.primary.engine +
             " is not supported in 0.2.45 mirror_test; only mysql is accepted";
    }
    if (cfg.mirror.engine != "mysql" && cfg.mirror.engine != "mariadb" &&
        cfg.mirror.engine != "wodenbase") {
      return "replica_engine " + cfg.mirror.engine + " is not recognized";
    }
  }
  if (has_remote_listen(cfg) && !cfg.allow_remote) {
    return "refusing to listen on a non-loopback address without explicit "
           "opt-in: pass --allow-remote or set UVDBPROXY_ALLOW_REMOTE=1";
  }
  if (has_remote_listen(cfg) && !auth_ready) {
    return "refusing to start on a non-loopback address before setup: create "
           "the admin and proxy credentials first (open /setup on loopback), "
           "or use PROXY_LISTEN_HOST=127.0.0.1";
  }
  return "";
}

bool update_config_file(const std::string& path,
                        const std::map<std::string, std::string>& flat_values,
                        std::string* err) {
  // Reject invalid read_mode values even when called directly, not just
  // through the HTTP config editor.
  {
    auto it = flat_values.find("PROXY_READ_MODE");
    if (it != flat_values.end()) {
      std::string normalized;
      std::string rm_err;
      if (!parse_read_mode(it->second, &normalized, &rm_err)) {
        if (err != nullptr) *err = rm_err;
        return false;
      }
    }
    auto bf = flat_values.find("PROXY_BINLOG_SOURCE_LOG_FILE");
    if (bf != flat_values.end() && !bf->second.empty() &&
        !valid_binlog_source_log_file(bf->second)) {
      if (err != nullptr) {
        *err = "binlog_source_log_file 只能包含字母、数字、点、下划线和连字符";
      }
      return false;
    }
    auto bp = flat_values.find("PROXY_BINLOG_SOURCE_LOG_POS");
    if (bp != flat_values.end()) {
      long v = 0;
      if (!parse_int("PROXY_BINLOG_SOURCE_LOG_POS", bp->second.c_str(), 4,
                     2147483647L, &v, err)) {
        return false;
      }
    }
  }
  // Read what is there so comments, sections and unrelated keys survive.
  std::vector<std::string> lines;
  {
    std::ifstream in(path.c_str(), std::ios::binary);
    if (in) {
      std::string line;
      while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
      }
    }
  }

  std::map<std::string, bool> seen;
  std::string section;
  for (std::string& line : lines) {
    const std::string t = trim(line);
    if (!t.empty() && t[0] == '[' && t.back() == ']') {
      section = upper(trim(t.substr(1, t.size() - 2)));
      continue;
    }
    if (t.empty() || t[0] == '#' || t[0] == ';') continue;
    const std::size_t eq = t.find('=');
    if (eq == std::string::npos) continue;
    const std::string key = upper(trim(t.substr(0, eq)));
    std::string full;
    if (section == "PRIMARY" || section == "MYSQL") {
      full = (key == "ENGINE") ? "PROXY_PRIMARY_ENGINE"
                               : (key == "SQL_MODE" ? "PROXY_PRIMARY_SQL_MODE"
                                                    : "PROXY_PRIMARY_" + key);
    } else if (section == "REPLICA" || section == "MIRROR" ||
               section == "WODENBASE") {
      full = (key == "ENGINE") ? "PROXY_REPLICA_ENGINE"
                               : (key == "SQL_MODE" ? "PROXY_MIRROR_SQL_MODE"
                                                    : "PROXY_MIRROR_" + key);
    } else if (section == "BINLOG") {
      full = "PROXY_BINLOG_" + key;
    } else {
      full = (key.rfind("PROXY_", 0) == 0) ? key : "PROXY_" + key;
    }
    auto it = flat_values.find(full);
    if (it == flat_values.end()) continue;
    line = key + "=" + it->second;
    seen[full] = true;
  }

  // Append keys that were not present, flat at the top level (the parser
  // accepts PROXY_* keys in any section).
  std::vector<std::string> appended;
  for (const auto& kv : flat_values) {
    if (seen[kv.first]) continue;
    appended.push_back(kv.first + "=" + kv.second);
  }
  if (!appended.empty()) {
    if (!lines.empty() && !trim(lines.back()).empty()) lines.push_back("");
    lines.insert(lines.end(), appended.begin(), appended.end());
  }

  std::string body;
  for (const std::string& line : lines) {
    body += line;
    body += "\n";
  }

  if (!ensure_directory_parent(path, err)) return false;
  if (!write_file_atomic(path, body, 0600, err)) return false;
  return true;
}

bool ensure_directory_parent(const std::string& path, std::string* err) {
  const std::size_t slash = path.find_last_of('/');
  if (slash == std::string::npos || slash == 0) return true;
  return ensure_directory(path.substr(0, slash), err);
}

}  // namespace mdp
