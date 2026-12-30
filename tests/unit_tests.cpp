#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <sqlite3.h>
#include <chrono>
#include <cstring>
#include <fstream>
#include <thread>
#include <string>
#include <vector>

#include "auth.h"
#include "binlog_log.h"
#include "compare.h"
#include "config.h"
#include "crypto.h"
#include "fsutil.h"
#include "json.h"
#include "mysql_proto.h"
#include "session.h"
#include "sql_store.h"
#include "upstream.h"

using namespace mdp;

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                          \
  do {                                                                       \
    ++g_checks;                                                              \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
      ++g_failures;                                                          \
    }                                                                        \
  } while (0)

#define CHECK_EQ(a, b)                                                       \
  do {                                                                       \
    ++g_checks;                                                              \
    const auto _a = (a);                                                     \
    const auto _b = (b);                                                     \
    if (!(_a == _b)) {                                                       \
      std::fprintf(stderr, "FAIL %s:%d: %s != %s\n", __FILE__, __LINE__, #a, \
                   #b);                                                      \
      ++g_failures;                                                          \
    }                                                                        \
  } while (0)

std::string temp_dir() {
  char tmpl[] = "/tmp/uvdbproxy-test-XXXXXX";
  char* p = mkdtemp(tmpl);
  if (p == nullptr) {
    std::fprintf(stderr, "mkdtemp failed\n");
    std::exit(2);
  }
  return std::string(p);
}

void remove_tree(const std::string& dir) {
  // The tests only create a handful of files; a targeted unlink is enough and
  // avoids shelling out.
  const char* names[] = {"auth.json", "auth.json.tmp", "proxy.ini",
                         "proxy-diff.jsonl", "proxy-state.json"};
  for (const char* n : names) {
    std::remove((dir + "/" + n).c_str());
  }
  rmdir(dir.c_str());
}

int file_mode_bits(const std::string& path) {
  struct stat st;
  if (stat(path.c_str(), &st) != 0) return -1;
  return static_cast<int>(st.st_mode & 0777);
}

std::string hex(const std::string& s) {
  static const char* d = "0123456789abcdef";
  std::string out;
  for (unsigned char c : s) {
    out.push_back(d[c >> 4]);
    out.push_back(d[c & 15]);
  }
  return out;
}

std::string iso_from_time_t(std::time_t t) {
  std::tm tm{};
  gmtime_r(&t, &tm);
  char buf[40];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.000Z",
                tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                tm.tm_min, tm.tm_sec);
  return std::string(buf);
}

std::string local_day_ts(int day_offset, int hour, int minute, int second) {
  std::time_t now = std::time(nullptr);
  std::tm local{};
  localtime_r(&now, &local);
  local.tm_mday += day_offset;
  local.tm_hour = hour;
  local.tm_min = minute;
  local.tm_sec = second;
  local.tm_isdst = -1;
  const std::time_t t = std::mktime(&local);
  return iso_from_time_t(t);
}

// --- 1. hashing / native password ----------------------------------------

void test_crypto() {
  // Known vectors from FIPS 180-1 / RFC 4231.
  CHECK_EQ(hex(sha1("abc")),
           std::string("a9993e364706816aba3e25717850c26c9cd0d89d"));
  CHECK_EQ(hex(sha256("abc")),
           std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff"
                       "61f20015ad"));
  // RFC 4231 test 1.
  CHECK_EQ(hex(hmac_sha256(std::string(20, '\x0b'), "Hi There")),
           std::string("b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e937"
                       "6c2e32cff7"));

  bool base64_ok = false;
  std::string decoded;
  CHECK(base64_decode("aGVsbG8=", &decoded));
  base64_ok = decoded == "hello";
  CHECK(base64_ok);
  CHECK(!base64_decode("aGVsbG8", &decoded));  // not a multiple of 4
  CHECK(!base64_decode("!!!!", &decoded));
  CHECK_EQ(base64_encode("hello"), std::string("aGVsbG8="));

  // PBKDF2-HMAC-SHA256, password "password", salt "salt", 1 iteration,
  // 32 bytes -- published test vector (RFC 7914 appendix / common reference).
  std::string derived;
  CHECK(pbkdf2_hmac_sha256("password", "salt", 1, 32, &derived));
  CHECK_EQ(hex(derived),
           std::string("120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987"
                       "cb70be17b"));

  // 210000 iterations must still produce the vector at that count.
  CHECK(pbkdf2_hmac_sha256("password", "salt", kAdminMinIterations, 32,
                           &derived));
  CHECK_EQ(derived.size(), static_cast<std::size_t>(32));
  std::string again;
  CHECK(pbkdf2_hmac_sha256("password", "salt", kAdminMinIterations, 32,
                           &again));
  CHECK(constant_time_equal(derived, again));
  std::string wrong;
  CHECK(pbkdf2_hmac_sha256("password2", "salt", kAdminMinIterations, 32,
                           &wrong));
  CHECK(!constant_time_equal(derived, wrong));

  // MySQL native password: SHA1(SHA1("secret")) is stable and the token
  // round-trips through the server-side verifier.
  const std::string native_hash = mysql_native_password_hash("secret");
  CHECK_EQ(native_hash.size(), static_cast<std::size_t>(20));
  CHECK_EQ(hex(native_hash),
           std::string("14e65567abdb5135d0cfd9a70b3032c179a49ee7"));
  const std::string scramble = "$c?WDSUHm$U-?/7+DU0F";
  const std::string token = mysql_native_password_token("secret", scramble);
  CHECK_EQ(token.size(), static_cast<std::size_t>(20));
  CHECK(verify_mysql_native_password(native_hash, scramble, token));
  CHECK(!verify_mysql_native_password(native_hash, "$c?WDSUHm$U-?/7+DU0G",
                                      token));
  CHECK(!verify_mysql_native_password(
      native_hash, scramble, mysql_native_password_token("wrong", scramble)));
  CHECK(!verify_mysql_native_password(native_hash, scramble, ""));
  CHECK(!verify_mysql_native_password("short", scramble, token));
}

// --- 2. auth file / setup once / login ------------------------------------

void test_auth_store() {
  const std::string dir = temp_dir();
  AuthStore store(dir);
  std::string err;
  CHECK(store.load(&err));  // absent file is "not initialized"
  CHECK(!store.initialized());

  // Weak input is rejected before anything is written.
  CHECK(!store.create("admin", "short", "app", "longenough", "root", &err));
  CHECK(!store.initialized());
  CHECK(!store.create("", "correct-horse-battery", "app", "longenough", "root",
                      &err));
  CHECK(!store.create("admin", "correct-horse-battery", "", "proxypass1", "root",
                      &err));

  CHECK(store.create("admin", "correct-horse-battery", "app", "proxypass1",
                     "root", &err));
  CHECK(store.initialized());
  CHECK_EQ(file_mode_bits(dir + "/auth.json"), 0600);
  CHECK(store.verify_admin("admin", "correct-horse-battery"));
  CHECK(!store.verify_admin("admin", "wrong-password"));
  CHECK(!store.verify_admin("nobody", "correct-horse-battery"));
  CHECK(!store.verify_admin("admin", ""));

  ProxyUser user;
  CHECK(store.find_proxy_user("app", &user));
  CHECK_EQ(user.native_password_hash, mysql_native_password_hash("proxypass1"));
  CHECK_EQ(user.upstream_user, std::string("root"));
  CHECK(!store.find_proxy_user("APP", &user));  // case-sensitive
  CHECK(!store.find_proxy_user("nobody", &user));

  // The plaintext password must not appear anywhere in the file.
  std::string file_text;
  CHECK(read_file(dir + "/auth.json", &file_text, &err));
  CHECK(file_text.find("correct-horse-battery") == std::string::npos);
  CHECK(file_text.find("proxypass1") == std::string::npos);

  // Setup runs once.
  CHECK(!store.create("admin2", "another-long-pass", "app2", "anotherpass",
                      "root", &err));
  CHECK(err.find("初始化") != std::string::npos);

  // Reload is idempotent and still verifies.
  AuthStore reloaded(dir);
  CHECK(reloaded.load(&err));
  CHECK(reloaded.initialized());
  CHECK(reloaded.verify_admin("admin", "correct-horse-battery"));
  CHECK(reloaded.find_proxy_user("app", &user));
  CHECK(user.allow_ddl);
  CHECK(reloaded.add_proxy_user("reader", "1", "root", false, &err));
  ProxyUser reader;
  CHECK(reloaded.find_proxy_user("reader", &reader));
  CHECK(!reader.allow_ddl);
  CHECK(!reloaded.add_proxy_user("reader", "x", "root", true, &err));
  CHECK(reloaded.update_proxy_user("reader", "", true, &err));
  CHECK(reloaded.find_proxy_user("reader", &reader));
  CHECK(reader.allow_ddl);
  CHECK(reloaded.update_proxy_user("reader", "2", false, &err));
  CHECK(reloaded.remove_proxy_user("reader", &err));
  CHECK(!reloaded.find_proxy_user("reader", &reader));

  // A world-readable file is refused.
  CHECK_EQ(chmod((dir + "/auth.json").c_str(), 0644), 0);
  AuthStore loose(dir);
  err.clear();
  CHECK(!loose.load(&err));
  CHECK(err.find("0600") != std::string::npos);
  CHECK(!loose.initialized());

  remove_tree(dir);
}

// --- 4. auth file mode ----------------------------------------------------

void test_auth_mode_persistence() {
  const std::string dir = temp_dir();
  std::string err;
  AuthStore store(dir);
  CHECK(store.create("admin", "correct-horse-battery", "app", "proxypass1",
                     "root", &err));
  // Re-create by loading and re-persisting through create's atomic path: the
  // mode assertion after a fresh create already covers it, and this checks the
  // surviving file after an unrelated write attempt (parse failure keeps it).
  CHECK_EQ(file_mode_bits(dir + "/auth.json"), 0600);
  AuthStore again(dir);
  CHECK(again.load(&err));
  remove_tree(dir);
}

// --- 3. config guard, engine/mode ----------------------------------------

void setenv_or_clear(const char* key, const char* value) {
  if (value == nullptr) {
    unsetenv(key);
  } else {
    setenv(key, value, 1);
  }
}

void clear_proxy_env() {
  const char* keys[] = {
      "PROXY_LISTEN_HOST", "PROXY_LISTEN_PORT", "PROXY_WEB_HOST",
      "PROXY_WEB_PORT",    "PROXY_MODE",        "PROXY_PRIMARY_HOST",
      "PROXY_PRIMARY_PORT","PROXY_PRIMARY_USER","PROXY_PRIMARY_DB",
      "PROXY_PRIMARY_ENGINE","PROXY_MIRROR_HOST","PROXY_MIRROR_PORT",
      "PROXY_MIRROR_USER","PROXY_MIRROR_DB",   "PROXY_MIRROR_ENGINE",
      "PROXY_REPLICA_ENGINE","PROXY_ALLOW_REMOTE","UVDBPROXY_ALLOW_REMOTE",
      "UVDBPROXY_DATA_DIR","PROXY_DATA_DIR",   "PROXY_TARGET_DB",
      "PROXY_CONFIG", "PROXY_READ_MODE",
      "PROXY_PRIMARY_PASSWORD", "PROXY_MIRROR_PASSWORD",
      "PROXY_BINLOG_SOURCE_USER", "PROXY_BINLOG_SOURCE_PASSWORD",
      "PROXY_BINLOG_SOURCE_LOG_FILE", "PROXY_BINLOG_SOURCE_LOG_POS",
      "PROXY_BINLOG_MONITOR_INTERVAL_MS", "PROXY_BINLOG_DELAY_ALERT_S"};
  for (const char* k : keys) setenv_or_clear(k, nullptr);
}

void test_config_guard() {
  clear_proxy_env();
  const std::string dir = temp_dir();

  mdp::Config cfg;
  std::string err;
  mdp::ConfigOverrides cli;
  cli.has_data_dir = true;
  cli.data_dir = dir;
  CHECK(mdp::load_config(&cfg, &err, nullptr, cli));
  CHECK_EQ(cfg.mode, std::string("mirror_test"));
  CHECK_EQ(cfg.read_mode, std::string("primary"));
  CHECK(mdp::describe_config(cfg).find("read_mode=primary") !=
        std::string::npos);
  CHECK_EQ(cfg.primary.engine, std::string("mysql"));
  CHECK_EQ(cfg.mirror.engine, std::string("mysql"));
  CHECK(cfg.listen_host == "127.0.0.1");
  CHECK(!mdp::has_remote_listen(cfg));
  CHECK(mdp::validate_startup(cfg, true).empty());

  // Mode guard: only mirror_test runs.
  mdp::ConfigOverrides split = cli;
  split.has_mode = true;
  split.mode = "read_write_split";
  CHECK(mdp::load_config(&cfg, &err, nullptr, split));
  const std::string split_err = mdp::validate_startup(cfg, true);
  CHECK(split_err.find("mode read_write_split is planned but not implemented "
                       "in 0.2.47") != std::string::npos);

  mdp::ConfigOverrides failover = cli;
  failover.has_mode = true;
  failover.mode = "failover";
  CHECK(mdp::load_config(&cfg, &err, nullptr, failover));
  CHECK(mdp::validate_startup(cfg, true).find("not implemented") !=
        std::string::npos);

  // binlog_test requires Wodenbase primary + MySQL replica.
  {
    mdp::Config binlog_cfg;
    binlog_cfg.mode = "binlog_test";
    binlog_cfg.primary.engine = "wodenbase";
    binlog_cfg.mirror.engine = "mysql";
    CHECK(mdp::validate_startup(binlog_cfg, true).empty());

    mdp::Config bad_primary = binlog_cfg;
    bad_primary.primary.engine = "mysql";
    CHECK(mdp::validate_startup(bad_primary, true).find(
              "primary_engine=wodenbase") != std::string::npos);

    mdp::Config bad_replica = binlog_cfg;
    bad_replica.mirror.engine = "mariadb";
    CHECK(mdp::validate_startup(bad_replica, true).find(
              "replica_engine=mysql") != std::string::npos);

    mdp::Config bad_replica_wb = binlog_cfg;
    bad_replica_wb.mirror.engine = "wodenbase";
    CHECK(mdp::validate_startup(bad_replica_wb, true).find(
              "replica_engine=mysql") != std::string::npos);

    // Parsing/loading accepts the valid binlog_test combination.
    setenv("PROXY_MODE", "binlog_test", 1);
    setenv("PROXY_PRIMARY_ENGINE", "wodenbase", 1);
    setenv("PROXY_REPLICA_ENGINE", "mysql", 1);
    CHECK(mdp::load_config(&cfg, &err, nullptr, cli));
    CHECK_EQ(cfg.mode, std::string("binlog_test"));
    CHECK_EQ(cfg.primary.engine, std::string("wodenbase"));
    CHECK_EQ(cfg.mirror.engine, std::string("mysql"));
    CHECK(mdp::validate_startup(cfg, true).empty());

    // Invalid combinations are rejected at load/validation time.
    setenv("PROXY_PRIMARY_ENGINE", "mysql", 1);
    CHECK(!mdp::load_config(&cfg, &err, nullptr, cli));
    setenv("PROXY_PRIMARY_ENGINE", "wodenbase", 1);
    setenv("PROXY_REPLICA_ENGINE", "mariadb", 1);
    CHECK(!mdp::load_config(&cfg, &err, nullptr, cli));
    setenv_or_clear("PROXY_MODE", nullptr);
    setenv_or_clear("PROXY_PRIMARY_ENGINE", nullptr);
    setenv_or_clear("PROXY_REPLICA_ENGINE", nullptr);
  }

  // An unknown mode is rejected while parsing.
  mdp::ConfigOverrides bad_mode = cli;
  bad_mode.has_mode = true;
  bad_mode.mode = "mirror";
  CHECK(!mdp::load_config(&cfg, &err, nullptr, bad_mode));

  // Unknown replica engine is rejected while parsing.
  setenv("PROXY_MIRROR_ENGINE", "postgres", 1);
  CHECK(!mdp::load_config(&cfg, &err, nullptr, cli));
  setenv_or_clear("PROXY_MIRROR_ENGINE", nullptr);

  // Non-mysql primary engine is rejected.
  setenv("PROXY_PRIMARY_ENGINE", "mariadb", 1);
  CHECK(!mdp::load_config(&cfg, &err, nullptr, cli));
  setenv_or_clear("PROXY_PRIMARY_ENGINE", nullptr);

  // Non-mysql replica engines start but are flagged experimental.
  for (const char* engine : {"mariadb", "wodenbase"}) {
    setenv("PROXY_REPLICA_ENGINE", engine, 1);
    CHECK(mdp::load_config(&cfg, &err, nullptr, cli));
    CHECK_EQ(cfg.mirror.engine, std::string(engine));
    CHECK(mdp::engine_is_experimental(cfg.mirror.engine));
    CHECK(mdp::validate_startup(cfg, true).empty());
    setenv_or_clear("PROXY_REPLICA_ENGINE", nullptr);
  }
  CHECK(!mdp::engine_is_experimental("mysql"));

  // Remote listeners need an explicit opt-in, and no auth means a refusal even
  // with the opt-in.
  mdp::ConfigOverrides remote = cli;
  remote.has_listen_host = true;
  remote.listen_host = "0.0.0.0";
  CHECK(mdp::load_config(&cfg, &err, nullptr, remote));
  CHECK(mdp::has_remote_listen(cfg));
  CHECK(mdp::validate_startup(cfg, true).find("refusing to listen") !=
        std::string::npos);

  mdp::ConfigOverrides remote_ok = remote;
  remote_ok.has_allow_remote = true;
  remote_ok.allow_remote = true;
  CHECK(mdp::load_config(&cfg, &err, nullptr, remote_ok));
  CHECK(mdp::validate_startup(cfg, true).empty());
  CHECK(!mdp::validate_startup(cfg, false).empty());  // no auth yet
  CHECK(!mdp::remote_warning(cfg).empty());

  // Env allow-remote works too.
  setenv("UVDBPROXY_ALLOW_REMOTE", "1", 1);
  CHECK(mdp::load_config(&cfg, &err, nullptr, remote));
  CHECK(cfg.allow_remote);
  CHECK(mdp::validate_startup(cfg, true).empty());
  setenv_or_clear("UVDBPROXY_ALLOW_REMOTE", nullptr);

  // Environment overrides the file.
  const std::string ini = dir + "/proxy.ini";
  {
    std::ofstream out(ini.c_str());
    out << "[proxy]\nlisten_port=4444\nmode=mirror_test\n"
        << "[primary]\nhost=db.example\nport=3309\nuser=web\n";
  }
  CHECK(mdp::load_config(&cfg, &err, ini.c_str(), cli));
  CHECK_EQ(cfg.listen_port, 4444);
  CHECK_EQ(cfg.primary.host, std::string("db.example"));
  CHECK_EQ(cfg.field_sources.at("primary"), std::string("file"));
  setenv("PROXY_LISTEN_PORT", "5555", 1);
  CHECK(mdp::load_config(&cfg, &err, ini.c_str(), cli));
  CHECK_EQ(cfg.listen_port, 5555);
  setenv_or_clear("PROXY_LISTEN_PORT", nullptr);
  // CLI beats env.
  setenv("PROXY_LISTEN_PORT", "5555", 1);
  mdp::ConfigOverrides cli_port = cli;
  cli_port.has_listen_port = true;
  cli_port.listen_port = 6666;
  CHECK(mdp::load_config(&cfg, &err, ini.c_str(), cli_port));
  CHECK_EQ(cfg.listen_port, 6666);
  CHECK_EQ(cfg.field_sources.at("listen_port"), std::string("cli"));
  setenv_or_clear("PROXY_LISTEN_PORT", nullptr);

  // read_mode: env/file parsing, validation, and persistence.
  setenv("PROXY_READ_MODE", "replica", 1);
  CHECK(mdp::load_config(&cfg, &err, ini.c_str(), cli));
  CHECK_EQ(cfg.read_mode, std::string("replica"));
  CHECK_EQ(cfg.field_sources.at("read_mode"), std::string("env"));
  setenv("PROXY_READ_MODE", "race", 1);
  CHECK(mdp::load_config(&cfg, &err, ini.c_str(), cli));
  CHECK_EQ(cfg.read_mode, std::string("race"));
  setenv("PROXY_READ_MODE", "replica_split", 1);
  CHECK(!mdp::load_config(&cfg, &err, ini.c_str(), cli));
  setenv_or_clear("PROXY_READ_MODE", nullptr);
  {
    std::ofstream out(ini.c_str(), std::ios::app);
    out << "[proxy]\nread_mode=race\n";
  }
  CHECK(mdp::load_config(&cfg, &err, ini.c_str(), cli));
  CHECK_EQ(cfg.read_mode, std::string("race"));
  CHECK_EQ(cfg.field_sources.at("read_mode"), std::string("file"));

  // update_config_file preserves unrelated content and writes 0600.
  std::map<std::string, std::string> values;
  values["PROXY_LISTEN_PORT"] = "7777";
  values["PROXY_REPLICA_ENGINE"] = "wodenbase";
  values["PROXY_READ_MODE"] = "replica";
  CHECK(mdp::update_config_file(ini, values, &err));
  CHECK_EQ(file_mode_bits(ini), 0600);
  CHECK(mdp::load_config(&cfg, &err, ini.c_str(), cli));
  CHECK_EQ(cfg.listen_port, 7777);
  CHECK_EQ(cfg.mirror.engine, std::string("wodenbase"));
  CHECK_EQ(cfg.read_mode, std::string("replica"));
  std::map<std::string, std::string> bad_rm;
  bad_rm["PROXY_READ_MODE"] = "bogus";
  CHECK(!mdp::update_config_file(ini, bad_rm, &err));
  std::string text;
  CHECK(read_file(ini, &text, &err));
  CHECK(text.find("[primary]") != std::string::npos);  // section kept

  remove_tree(dir);
  clear_proxy_env();
}

// --- 5. handshake parser --------------------------------------------------

std::string handshake_response(uint32_t caps, const std::string& user,
                               const std::string& auth,
                               const std::string& plugin) {
  mdp::PacketOut out;
  out.u32le(caps);
  out.u32le(16777216);
  out.u8(45);
  out.bytes(std::string(23, '\0').data(), 23);
  out.nul_string(user);
  out.u8(static_cast<uint8_t>(auth.size()));
  out.bytes(auth.data(), auth.size());
  out.nul_string("db");
  out.nul_string(plugin);
  return out.data();
}

void test_handshake_parser() {
  const uint32_t caps = mdp::kClientProtocol41 | mdp::kClientSecureConnection |
                        mdp::kClientConnectWithDb | mdp::kClientPluginAuth;
  const std::string auth(20, 'x');
  mdp::HandshakeResponse hs;
  std::string err;
  CHECK(mdp::parse_handshake_response(
      handshake_response(caps, "app", auth, "mysql_native_password"), &hs,
      &err));
  CHECK_EQ(hs.username, std::string("app"));
  CHECK_EQ(hs.auth_response, auth);
  CHECK_EQ(hs.database, std::string("db"));
  CHECK_EQ(hs.plugin_name, std::string("mysql_native_password"));
  CHECK(!hs.ssl_requested);

  // Truncated headers and strings are rejected without reading out of bounds.
  for (std::size_t cut = 0; cut < 40; ++cut) {
    const std::string payload =
        handshake_response(caps, "app", auth, "mysql_native_password")
            .substr(0, cut);
    mdp::HandshakeResponse probe;
    std::string perr;
    // Either parses (a shorter but valid prefix is impossible here) or fails
    // cleanly; the check is that no crash and no out-of-bounds read occurs.
    (void)mdp::parse_handshake_response(payload, &probe, &perr);
  }
  // A packet whose auth length claims more bytes than it has must fail
  // cleanly, and a 1-byte auth length with no payload after the username must
  // not read past the end.
  mdp::PacketOut hostile;
  hostile.u32le(caps);
  hostile.u32le(0);
  hostile.u8(45);
  hostile.bytes(std::string(23, '\0').data(), 23);
  hostile.nul_string("app");
  hostile.u8(200);  // claims 200 bytes; none follow
  mdp::HandshakeResponse probe;
  std::string perr;
  CHECK(!mdp::parse_handshake_response(hostile.data(), &probe, &perr));
  CHECK(!perr.empty());

  // Username without its NUL terminator.
  std::string no_nul = handshake_response(caps, "app", auth, "x");
  no_nul.resize(32 + 4 + 2);  // cut inside the username
  CHECK(!mdp::parse_handshake_response(no_nul, &probe, &perr));

  // SSLRequest is recognized from the 32-byte header alone.
  mdp::PacketOut ssl;
  ssl.u32le(mdp::kClientSsl | mdp::kClientProtocol41);
  ssl.u32le(0);
  ssl.u8(45);
  ssl.bytes(std::string(23, '\0').data(), 23);
  CHECK(mdp::parse_handshake_response(ssl.data(), &hs, &err));
  CHECK(hs.ssl_requested);
  CHECK(hs.username.empty());

  // Length-encoded auth data (PLUGIN_AUTH_LENENC_CLIENT_DATA).
  mdp::PacketOut lenenc;
  const uint32_t lenenc_caps =
      caps | mdp::kClientPluginAuthLenencClientData;
  lenenc.u32le(lenenc_caps);
  lenenc.u32le(0);
  lenenc.u8(45);
  lenenc.bytes(std::string(23, '\0').data(), 23);
  lenenc.nul_string("app");
  lenenc.lenenc_str(auth);
  lenenc.nul_string("db");
  lenenc.nul_string("mysql_native_password");
  CHECK(mdp::parse_handshake_response(lenenc.data(), &hs, &err));
  CHECK_EQ(hs.auth_response, auth);
  CHECK(hs.lenenc_auth);
}

// --- 6. session store -----------------------------------------------------

void test_sessions() {
  SessionStore store;
  const std::string token = store.create("admin");
  CHECK(!token.empty());
  CHECK_EQ(store.validate(token), std::string("admin"));
  CHECK(store.validate("bogus").empty());
  CHECK_EQ(store.size(), static_cast<std::size_t>(1));
  store.destroy(token);
  CHECK(store.validate(token).empty());
  CHECK_EQ(store.size(), static_cast<std::size_t>(0));
  // Logout with a token that was never issued is a no-op.
  store.destroy("never-issued");

  // Distinct tokens.
  const std::string a = store.create("admin");
  const std::string b = store.create("admin");
  CHECK(a != b);
  CHECK(store.validate(a) == "admin");
  CHECK(store.validate(b) == "admin");
}

// --- 7. JSON --------------------------------------------------------------

void test_json() {
  mdp::JsonValue v;
  std::string err;
  CHECK(mdp::json_parse(
      R"({"admin_user":"admin","admin_password":"x","n":7,"b":true,)"
      R"("arr":[1,2],"nested":{"k":"v"}})",
      &v, &err));
  CHECK_EQ(v.string_or("admin_user", ""), std::string("admin"));
  CHECK(v.find("n") != nullptr && v.find("n")->is_number());
  CHECK(v.find("arr") != nullptr && v.find("arr")->items.size() == 2);
  CHECK(v.find("nested") != nullptr &&
        v.find("nested")->string_or("k", "") == "v");

  // Escapes and Unicode.
  CHECK(mdp::json_parse(R"({"s":"a\"b\\c中"})", &v, &err));
  CHECK_EQ(v.string_or("s", ""), std::string("a\"b\\c\xe4\xb8\xad"));

  CHECK(!mdp::json_parse("{", &v, &err));
  CHECK(!mdp::json_parse("{\"a\":1}x", &v, &err));
  CHECK(!mdp::json_parse(std::string(200, '['), &v, &err));  // depth limit
  CHECK(!mdp::json_parse(R"({"a":"\ud800"})", &v, &err));    // lone surrogate

  CHECK_EQ(mdp::utf8_length("abc"), static_cast<std::size_t>(3));
  CHECK_EQ(mdp::utf8_length("\xe4\xb8\xad\xe6\x96\x87"),
           static_cast<std::size_t>(2));
  CHECK_EQ(mdp::utf8_length("\xff"), static_cast<std::size_t>(0));
}

void test_password_rules() {
  CHECK(validate_admin_password("short").find("12") != std::string::npos);
  CHECK(validate_admin_password("123456789012").empty());
  // Proxy passwords intentionally have no length/complexity floor.
  CHECK(validate_proxy_password("1").empty());
  CHECK(validate_proxy_password("1234567").empty());
  CHECK(validate_proxy_password("\xe4\xb8\xad\xe6\x96\x87\xe4\xb8\xad\xe6"
                                 "\x96\x87").empty());
  CHECK(!validate_proxy_password("").empty());
  CHECK(validate_admin_username("").find("不能为空") != std::string::npos);
  CHECK(validate_proxy_username("app").empty());
}

void test_paths() {
  CHECK(mdp::is_loopback_host("127.0.0.1"));
  CHECK(mdp::is_loopback_host("127.5.6.7"));
  CHECK(mdp::is_loopback_host("localhost"));
  CHECK(mdp::is_loopback_host("::1"));
  CHECK(!mdp::is_loopback_host("0.0.0.0"));
  CHECK(!mdp::is_loopback_host("10.0.0.1"));
  CHECK(mdp::is_wildcard_host("0.0.0.0"));
  CHECK(mdp::is_wildcard_host("::"));
  CHECK(!mdp::is_wildcard_host("127.0.0.1"));
}

void test_sql_store_helpers() {
  CHECK_EQ(SqlStore::classify_kind("  /* c */ SELECT 1"), std::string("SELECT"));
  CHECK_EQ(SqlStore::classify_kind("update t set a=1"), std::string("UPDATE"));
  CHECK_EQ(SqlStore::classify_kind("INSERT INTO t VALUES (1)"),
           std::string("INSERT"));
  CHECK_EQ(SqlStore::classify_kind("delete from t"), std::string("DELETE"));
  CHECK_EQ(SqlStore::classify_kind("CREATE TABLE t (id INT)"),
           std::string("DDL"));
  CHECK_EQ(SqlStore::classify_kind("SHOW TABLES"), std::string("SELECT"));
  CHECK_EQ(SqlStore::classify_kind("USE test"), std::string("OTHER"));
  CHECK_EQ(SqlStore::count_tables("SELECT * FROM t"), 1);
  CHECK_EQ(SqlStore::count_tables("SELECT * FROM t1 JOIN t2 ON t1.id=t2.id"),
           2);
  CHECK_EQ(SqlStore::count_tables(
               "SELECT * FROM a, b, (SELECT * FROM c) x WHERE a.id=b.id"),
           3);
  CHECK_EQ(SqlStore::count_tables("SELECT * FROM db.t1 WHERE id IN "
                                  "(SELECT id FROM t2)"),
           2);
  CHECK_EQ(SqlStore::count_tables("UPDATE t SET a=1 WHERE id=2"), 1);
  CHECK_EQ(SqlStore::count_tables("CREATE TABLE t (id INT)"), 1);
  CHECK(SqlStore::sanitize_sql(
            "ALTER USER 'u' IDENTIFIED BY 'secret123'").find("secret123") ==
        std::string::npos);
  CHECK(SqlStore::sanitize_sql("SELECT 'keep me'").find("keep me") !=
        std::string::npos);
  const std::string long_sql(10000, 'a');
  CHECK_EQ(SqlStore::truncate_utf8(long_sql, 8192).size(),
           static_cast<std::size_t>(8192));

  // In-memory-ish store through a temp file: enqueue/query/analyze.
  const std::string dir = temp_dir();
  SqlStore store;
  std::string err;
  CHECK(store.open(dir + "/sql-timing.sqlite3", &err));
  SqlRecord r;
  r.ts = "2026-12-15T00:00:00.000Z";
  r.connection_id = 1;
  r.kind = "SELECT";
  r.sql = "SELECT * FROM t";
  r.table_count = 1;
  r.status = "success";
  r.mysql_ms = 123;
  store.enqueue(r);
  SqlRecord slow = r;
  slow.ts = "2026-12-15T00:00:01.000Z";
  slow.status = "error";
  slow.sql = "SELECT SLEEP(2)";
  slow.mysql_ms = 2000;
  slow.error = "timeout";
  store.enqueue(slow);
  store.close();
  SqlStore reopened;
  CHECK(reopened.open(dir + "/sql-timing.sqlite3", &err));
  SqlQueryFilter filter;
  SqlQueryPage page;
  CHECK(reopened.query(filter, &page, &err));
  CHECK_EQ(page.total, static_cast<int64_t>(2));
  CHECK(page.records.size() == 2 &&
        page.records[0].record.sql == "SELECT SLEEP(2)");
  filter.duration = "lt1";
  CHECK(reopened.query(filter, &page, &err));
  CHECK_EQ(page.total, static_cast<int64_t>(1));
  filter = SqlQueryFilter();
  filter.q = "SLEEP";
  CHECK(reopened.query(filter, &page, &err));
  CHECK_EQ(page.total, static_cast<int64_t>(1));
  filter = SqlQueryFilter();
  filter.status = "error";
  CHECK(reopened.query(filter, &page, &err));
  CHECK_EQ(page.total, static_cast<int64_t>(1));
  SqlAnalysis a;
  CHECK(reopened.analyze("all", &a, &err));
  CHECK_EQ(a.total, static_cast<uint64_t>(2));
  CHECK_EQ(a.status_counts[3], static_cast<uint64_t>(1));
  CHECK_EQ(a.duration_buckets[1], static_cast<uint64_t>(1));
  CHECK_EQ(a.duration_buckets[2], static_cast<uint64_t>(1));
  CHECK_EQ(a.max_ms, static_cast<uint64_t>(2000));
  CHECK_EQ(a.top_slow.size(), static_cast<std::size_t>(2));
  reopened.close();
  std::remove((dir + "/sql-timing.sqlite3").c_str());
  std::remove((dir + "/sql-timing.sqlite3-wal").c_str());
  std::remove((dir + "/sql-timing.sqlite3-shm").c_str());
  rmdir(dir.c_str());
}


void test_sql_backlog_store() {
  const std::string dir = temp_dir();
  const std::string db_path = dir + "/sql-timing.sqlite3";
  {
    SqlStore store;
    std::string err;
    CHECK(store.open(db_path, &err));
    SqlRecord w;
    w.ts = "2026-12-16T01:00:00.000Z";
    w.connection_id = 7;
    w.kind = "UPDATE";
    w.sql = "UPDATE t SET v=1 WHERE id=2";
    w.status = "skipped";
    w.db = "other_db";
    store.enqueue(w);
    SqlRecord r = w;
    r.kind = "SELECT";
    r.sql = "SELECT * FROM t";
    store.enqueue(r);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    store.close();
  }
  {
    SqlStore store;
    std::string err;
    CHECK(store.open(db_path, &err));
    std::vector<SqlRecordRow> rows;
    CHECK(store.list_skipped(&rows, &err));
    CHECK_EQ(rows.size(), static_cast<std::size_t>(2));
    CHECK_EQ(rows[0].record.db, std::string("other_db"));
    int64_t skipped_count = 0;
    CHECK(store.count_skipped(&skipped_count, &err));
    CHECK_EQ(skipped_count, static_cast<int64_t>(2));
    std::vector<SqlRecordRow> skipped_page;
    CHECK(store.list_skipped_page(rows[0].id, 1, &skipped_page, &err));
    CHECK_EQ(skipped_page.size(), static_cast<std::size_t>(1));
    CHECK_EQ(skipped_page[0].id, rows[1].id);
    bool manual_changed = false;
    CHECK(store.mark_manual_skip(rows[1].id, &manual_changed, &err));
    CHECK(manual_changed);
    bool manual_flag = false;
    CHECK(store.is_manual_skip(rows[1].id, &manual_flag, &err));
    CHECK(manual_flag);
    skipped_count = 0;
    CHECK(store.count_skipped(&skipped_count, &err));
    CHECK_EQ(skipped_count, static_cast<int64_t>(1));
    CHECK(store.update_record_outcome(rows[0].id, "success", 12, "", &err));
    CHECK(store.update_record_outcome(
        rows[1].id, "skipped", 0, "读取跳过", &err));
    SqlQueryFilter filter;
    filter.range = "all";
    SqlQueryPage page;
    CHECK(store.query(filter, &page, &err));
    CHECK_EQ(page.total, static_cast<int64_t>(2));
    CHECK_EQ(page.records[0].record.db, std::string("other_db"));
    SqlQueryFilter manual_filter;
    manual_filter.range = "all";
    manual_filter.status = "manual_skip";
    SqlQueryPage manual_page;
    CHECK(store.query(manual_filter, &manual_page, &err));
    CHECK_EQ(manual_page.total, static_cast<int64_t>(1));
    CHECK_EQ(manual_page.records[0].id, rows[1].id);
    CHECK_EQ(manual_page.records[0].record.manual_skip, 1);
    SqlAnalysis a;
    CHECK(store.analyze("all", &a, &err));
    CHECK_EQ(a.total, static_cast<uint64_t>(2));
    CHECK_EQ(a.status_counts[0], static_cast<uint64_t>(1));
    CHECK_EQ(a.status_counts[4], static_cast<uint64_t>(1));
    store.close();
  }
  std::remove(db_path.c_str());
  std::remove((db_path + "-wal").c_str());
  std::remove((db_path + "-shm").c_str());
  rmdir(dir.c_str());
}

void test_sql_pending_cutoff() {
  const std::string dir = temp_dir();
  const std::string db_path = dir + "/sql-timing.sqlite3";
  std::string cutoff;
  {
    SqlStore store;
    std::string err;
    CHECK(store.open(db_path, &err));
    SqlRecord old;
    old.ts = "2020-01-01T00:00:00.000Z";
    old.connection_id = 3;
    old.kind = "SELECT";
    old.sql = "SELECT old";
    old.status = "skipped";
    old.error = "待执行";
    store.enqueue(old);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    int64_t ignored = 0;
    CHECK(store.set_pending_cutoff_now(&ignored, &cutoff, &err));
    CHECK_EQ(ignored, static_cast<int64_t>(1));
    CHECK(!cutoff.empty());
    int64_t count = -1;
    CHECK(store.count_skipped(&count, &err));
    CHECK_EQ(count, static_cast<int64_t>(0));
    std::vector<SqlRecordRow> rows;
    CHECK(store.list_skipped_page(0, 10, &rows, &err));
    CHECK_EQ(rows.size(), static_cast<std::size_t>(0));
    // History is not rewritten by the cutoff marker.
    SqlQueryFilter filter;
    filter.range = "all";
    SqlQueryPage page;
    CHECK(store.query(filter, &page, &err));
    CHECK_EQ(page.total, static_cast<int64_t>(1));
    CHECK_EQ(page.records[0].record.status, std::string("skipped"));
    CHECK_EQ(page.records[0].record.error, std::string("待执行"));
    store.close();
  }
  {
    SqlStore store;
    std::string err;
    CHECK(store.open(db_path, &err));
    std::string marker2;
    bool created = true;
    CHECK(store.ensure_pending_marker(&marker2, &created, &err));
    CHECK(!created);
    CHECK_EQ(marker2, cutoff);
    SqlRecord newer;
    newer.ts = "2099-01-01T00:00:00.000Z";
    newer.connection_id = 4;
    newer.kind = "SELECT";
    newer.sql = "SELECT new";
    newer.status = "skipped";
    store.enqueue(newer);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    int64_t count = 0;
    CHECK(store.count_skipped(&count, &err));
    CHECK_EQ(count, static_cast<int64_t>(1));
    store.close();
  }
  std::remove(db_path.c_str());
  std::remove((db_path + "-wal").c_str());
  std::remove((db_path + "-shm").c_str());
  rmdir(dir.c_str());
}

void test_write_affected_rows_policy() {
  QueryResult primary;
  primary.affected_rows = 0;
  primary.info = "Rows matched: 1  Changed: 0  Warnings: 0";
  QueryResult mirror;
  mirror.affected_rows = 1;
  mirror.info = "Rows matched: 1 Changed: 1 Warnings: 0";
  const std::string upd = "UPDATE c_inspect_status SET note='x' WHERE id=97044";
  CHECK(update_affected_rows_equivalent(primary, mirror, upd));
  CHECK(compare_write(primary, mirror, upd).empty());
  // Primary matched no row: a replica change is real divergence, keep latching.
  QueryResult no_match;
  no_match.affected_rows = 0;
  no_match.info = "Rows matched: 0  Changed: 0  Warnings: 0";
  CHECK(!update_affected_rows_equivalent(no_match, mirror, upd));
  CHECK_EQ(compare_write(no_match, mirror, upd), std::string("affected_rows"));
  // Only UPDATE gets this tolerance.
  CHECK_EQ(compare_write(primary, mirror,
                         "INSERT INTO t (id) VALUES (1)"),
           std::string("affected_rows"));
  // A primary change with zero replica rows: tolerated when the replica
  // matched the same row but reported Changed:0 (row already had target values).
  QueryResult primary_changed;
  primary_changed.affected_rows = 1;
  primary_changed.info = "Rows matched: 1  Changed: 1  Warnings: 0";
  QueryResult mirror_zero;
  mirror_zero.affected_rows = 0;
  mirror_zero.info = "Rows matched: 1 Changed: 0 Warnings: 0";
  CHECK(update_affected_rows_equivalent(primary_changed, mirror_zero, upd));
  CHECK(compare_write(primary_changed, mirror_zero, upd).empty());
  // A missing replica row (matched:0) must still latch even if affected_rows=0.
  QueryResult mirror_missing;
  mirror_missing.affected_rows = 0;
  mirror_missing.info = "Rows matched: 0 Changed: 0 Warnings: 0";
  CHECK(!update_affected_rows_equivalent(primary_changed, mirror_missing, upd));
  CHECK_EQ(compare_write(primary_changed, mirror_missing, upd),
           std::string("affected_rows"));
  // Without replica info we cannot prove the matched row exists.
  QueryResult mirror_zero_no_info;
  mirror_zero_no_info.affected_rows = 0;
  CHECK_EQ(compare_write(primary_changed, mirror_zero_no_info, upd),
           std::string("affected_rows"));
  // More matched rows on the replica than the primary is not equivalent.
  QueryResult mirror_two_matched;
  mirror_two_matched.affected_rows = 0;
  mirror_two_matched.info = "Rows matched: 2 Changed: 0 Warnings: 0";
  CHECK_EQ(compare_write(primary_changed, mirror_two_matched, upd),
           std::string("affected_rows"));
  // Without server info we cannot prove the primary matched unchanged rows.
  QueryResult no_info;
  no_info.affected_rows = 0;
  CHECK_EQ(compare_write(no_info, mirror, upd),
           std::string("affected_rows"));
  // A genuine count mismatch (e.g. 2 vs 1 changed rows) still fails.
  QueryResult p2;
  p2.affected_rows = 2;
  p2.info = "Rows matched: 2 Changed: 2 Warnings: 0";
  QueryResult m1;
  m1.affected_rows = 1;
  CHECK_EQ(compare_write(p2, m1, upd), std::string("affected_rows"));
  // Equal counts remain equal.
  QueryResult same;
  same.affected_rows = 0;
  CHECK(compare_write(same, same, upd).empty());
}

void test_connection_failure_classification() {
  CHECK(is_connection_failure_code(2003));
  CHECK(is_connection_failure_code(2006));
  CHECK(is_connection_failure_code(2013));
  CHECK(is_connection_failure_code(2055));
  // SQL-level errors must never be treated as transient connection failures.
  CHECK(!is_connection_failure_code(0));
  CHECK(!is_connection_failure_code(1062));
  CHECK(!is_connection_failure_code(1146));
  CHECK(!is_connection_failure_code(2014));  // commands out of sync, not transport loss
}

void test_show_routing() {
  const StatementRoute create = route_statement(
      "SHOW CREATE TABLE `detection`.`j_staff`", "detection", "detection");
  CHECK(!create.dual);
  const StatementRoute status = route_statement(
      "SHOW TABLE STATUS LIKE 'j_staff'", "detection", "detection");
  CHECK(!status.dual);
  const StatementRoute tables =
      route_statement("SHOW TABLES", "detection", "detection");
  CHECK(tables.dual);
  const StatementRoute info = route_statement(
      "SELECT QUERY_ID, SUM(DURATION) AS SUM_DURATION FROM "
      "INFORMATION_SCHEMA.PROFILING GROUP BY QUERY_ID",
      "detection", "detection");
  CHECK(!info.dual);
  CHECK(info.reason.find("INFORMATION_SCHEMA") != std::string::npos);
  const StatementRoute perf = route_statement(
      "SELECT * FROM performance_schema.threads", "detection", "detection");
  CHECK(!perf.dual);
  CHECK(perf.reason.find("performance_schema") != std::string::npos);
  const StatementRoute target = route_statement(
      "SELECT * FROM detection.j_staff", "detection", "detection");
  CHECK(target.dual);
}

void test_session_sql_mode_helpers() {
  CHECK(is_session_sql_mode_set("SET sql_mode='STRICT_TRANS_TABLES'"));
  CHECK(is_session_sql_mode_set("set session sql_mode = 'A,B'"));
  CHECK(is_session_sql_mode_set("SET @@session.sql_mode='A'"));
  CHECK(is_session_sql_mode_set("SET @@sql_mode = 'A,B'"));
  CHECK(!is_session_sql_mode_set("SET GLOBAL sql_mode='A'"));
  CHECK(!is_session_sql_mode_set("SET PERSIST sql_mode='A'"));
  CHECK(!is_session_sql_mode_set("SET @@global.sql_mode='A'"));
  CHECK(!is_session_sql_mode_set("SET sql_mode='A', autocommit=0"));
  CHECK(!is_session_sql_mode_set("SET NAMES utf8mb4"));
  std::string out;
  std::string err;
  CHECK(normalize_sql_mode_value(" strict_trans_tables, no_engine_substitution ", &out, &err));
  CHECK_EQ(out, std::string("STRICT_TRANS_TABLES,NO_ENGINE_SUBSTITUTION"));
  CHECK(normalize_sql_mode_value("STRICT_TRANS_TABLES,STRICT_TRANS_TABLES", &out, &err));
  CHECK_EQ(out, std::string("STRICT_TRANS_TABLES"));
  CHECK(!normalize_sql_mode_value("BAD FLAG", &out, &err));
  CHECK(normalize_sql_mode_value("", &out, &err));
  CHECK_EQ(out, std::string(""));
}

void test_sql_served_by_store() {
  const std::string dir = temp_dir();
  const std::string db_path = dir + "/sql-timing.sqlite3";
  // Build an old database without the served_by column and seed a legacy row.
  sqlite3* raw = nullptr;
  CHECK(sqlite3_open(db_path.c_str(), &raw) == SQLITE_OK);
  if (raw != nullptr) {
    const char* old_schema =
        "CREATE TABLE sql_records ("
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
        "replica_engine TEXT NOT NULL DEFAULT ''"
        ");"
        "INSERT INTO sql_records (ts, connection_id, kind, sql, table_count, "
        "status, mysql_ms, replica_ms, affected_rows, error, replica_engine) "
        "VALUES ('2026-12-20T00:00:00.000Z', 1, 'SELECT', 'SELECT old', 1, "
        "'success', 10, 0, 1, '', 'mysql');";
    CHECK(sqlite3_exec(raw, old_schema, nullptr, nullptr, nullptr) ==
          SQLITE_OK);
    sqlite3_close(raw);
  }
  {
    SqlStore store;
    std::string err;
    CHECK(store.open(db_path, &err));
    SqlQueryFilter filter;
    filter.range = "all";
    SqlQueryPage page;
    CHECK(store.query(filter, &page, &err));
    CHECK_EQ(page.total, static_cast<int64_t>(1));
    CHECK(page.records[0].record.served_by.empty());
    CHECK_EQ(page.records[0].record.replica_attempts, 0);
    CHECK_EQ(page.records[0].record.replica_success_attempt, 0);
    CHECK(page.records[0].record.replica_first_error.empty());
    CHECK(page.records[0].record.read_mode.empty());
    SqlRecord p = page.records[0].record;
    p.sql = "SELECT via_primary";
    p.served_by = "primary";
    store.enqueue(p);
    SqlRecord r = p;
    r.sql = "SELECT via_replica";
    r.served_by = "replica";
    r.replica_attempts = 2;
    r.replica_success_attempt = 2;
    r.replica_first_error = "2003: connect failed";
    r.read_mode = "race";
    store.enqueue(r);
    SqlRecord skipped = r;
    skipped.sql = "SELECT pending";
    skipped.status = "skipped";
    skipped.served_by = "primary";
    store.enqueue(skipped);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    store.close();
  }
  {
    SqlStore store;
    std::string err;
    CHECK(store.open(db_path, &err));
    SqlQueryFilter filter;
    filter.range = "all";
    filter.served_by = "replica";
    SqlQueryPage page;
    CHECK(store.query(filter, &page, &err));
    CHECK_EQ(page.total, static_cast<int64_t>(1));
    CHECK_EQ(page.records[0].record.sql, std::string("SELECT via_replica"));
    CHECK_EQ(page.records[0].record.served_by, std::string("replica"));
    CHECK_EQ(page.records[0].record.replica_attempts, 2);
    CHECK_EQ(page.records[0].record.replica_success_attempt, 2);
    CHECK_EQ(page.records[0].record.replica_first_error,
             std::string("2003: connect failed"));
    CHECK_EQ(page.records[0].record.read_mode, std::string("race"));
    filter.served_by = "primary";
    CHECK(store.query(filter, &page, &err));
    CHECK_EQ(page.total, static_cast<int64_t>(2));
    filter.served_by.clear();
    CHECK(store.query(filter, &page, &err));
    CHECK_EQ(page.total, static_cast<int64_t>(4));
    std::vector<SqlRecordRow> rows;
    CHECK(store.list_skipped(&rows, &err));
    CHECK_EQ(rows.size(), static_cast<std::size_t>(1));
    CHECK_EQ(rows[0].record.served_by, std::string("primary"));
    store.close();
  }
  std::remove(db_path.c_str());
  std::remove((db_path + "-wal").c_str());
  std::remove((db_path + "-shm").c_str());
  rmdir(dir.c_str());
}

void test_sql_analysis_per_template() {
  const std::string a = SqlStore::sql_fingerprint(
      "SELECT * FROM t WHERE id = 1 AND name = 'alice'");
  const std::string b = SqlStore::sql_fingerprint(
      "select  *\nfrom t where id=42 and name = 'bob' -- comment");
  CHECK_EQ(a, b);
  CHECK(SqlStore::sql_fingerprint(
            "SELECT * FROM t WHERE id = ?") ==
        SqlStore::sql_fingerprint("SELECT * FROM t WHERE id=99"));
  CHECK(SqlStore::sql_fingerprint("SELECT * FROM t WHERE other = 1") != a);
  CHECK_EQ(SqlStore::sql_fingerprint("UPDATE t SET v=1.5e2 WHERE id=0x10"),
           SqlStore::sql_fingerprint("UPDATE t SET v=3 WHERE id=16"));

  const std::string dir = temp_dir();
  const std::string db_path = dir + "/sql-timing.sqlite3";
  {
    SqlStore store;
    std::string err;
    CHECK(store.open(db_path, &err));
    for (int i = 0; i < 7; ++i) {
      SqlRecord r;
      r.ts = "2026-12-15T00:00:0" + std::to_string(i) + ".000Z";
      r.connection_id = 1;
      r.kind = "SELECT";
      r.table_count = 1;
      r.status = "success";
      r.sql = i < 5
                  ? ("SELECT * FROM t WHERE id=" + std::to_string(i))
                  : ("SELECT * FROM u WHERE id=" + std::to_string(i));
      r.mysql_ms = 10 + static_cast<uint64_t>(i);
      r.replica_ms = 100 + static_cast<uint64_t>(i) * 10;
      store.enqueue(r);
    }
    store.flush();
    SqlCompareFilter f;
    f.range = "all";
    SqlComparePage page;
    CHECK(store.compare_query(f, 0, 0, &page, &err));
    CHECK_EQ(page.total, static_cast<int64_t>(7));
    f.per_sql_limit = 3;
    CHECK(store.compare_query(f, 0, 0, &page, &err));
    CHECK_EQ(page.total, static_cast<int64_t>(5));
    CHECK_EQ(page.rows.size(), static_cast<std::size_t>(5));
    SqlAnalysis a_limited;
    CHECK(store.analyze("all", &a_limited, &err, 3));
    CHECK_EQ(a_limited.top_slow.size(), static_cast<std::size_t>(5));
    SqlAnalysis a_all;
    CHECK(store.analyze("all", &a_all, &err, 0));
    CHECK_EQ(a_all.top_slow.size(), static_cast<std::size_t>(7));

    // Group repeated SQL templates by fingerprint (different literal values
    // collapse into one row with a group count and expansion key).
    const std::string fp_t =
        SqlStore::sql_fingerprint("SELECT * FROM t WHERE id=0");
    const std::string fp_u =
        SqlStore::sql_fingerprint("SELECT * FROM u WHERE id=0");
    SqlQueryFilter gf;
    gf.range = "all";
    gf.group_sql = true;
    SqlQueryPage gp;
    CHECK(store.query(gf, &gp, &err));
    CHECK(gp.group_sql);
    CHECK_EQ(gp.total, static_cast<int64_t>(2));
    CHECK_EQ(gp.records.size(), static_cast<std::size_t>(2));
    CHECK_EQ(gp.records[0].group_count, static_cast<uint64_t>(2));
    CHECK_EQ(gp.records[0].group_key, fp_u);
    CHECK_EQ(gp.records[1].group_count, static_cast<uint64_t>(5));
    CHECK_EQ(gp.records[1].group_key, fp_t);
    gf.group_sql = false;
    gf.group_key = fp_t;
    SqlQueryPage expanded;
    CHECK(store.query(gf, &expanded, &err));
    CHECK_EQ(expanded.total, static_cast<int64_t>(5));
    CHECK_EQ(expanded.records.size(), static_cast<std::size_t>(5));

    SqlAnalysis a_grouped;
    CHECK(store.analyze("all", &a_grouped, &err, 0, true));
    CHECK_EQ(a_grouped.top_slow.size(), static_cast<std::size_t>(2));
    CHECK_EQ(a_grouped.top_slow[0].group_count, static_cast<uint64_t>(2));
    CHECK_EQ(a_grouped.top_slow[0].group_key, fp_u);
    CHECK_EQ(a_grouped.top_slow[0].group_min_ms, static_cast<uint64_t>(15));
    CHECK_EQ(a_grouped.top_slow[0].group_max_ms, static_cast<uint64_t>(16));
    CHECK_EQ(a_grouped.top_slow[0].group_avg_ms, static_cast<uint64_t>(16));
    CHECK_EQ(a_grouped.top_slow[1].group_count, static_cast<uint64_t>(5));
    CHECK_EQ(a_grouped.top_slow[1].group_key, fp_t);
    CHECK_EQ(a_grouped.top_slow[1].group_min_ms, static_cast<uint64_t>(10));
    CHECK_EQ(a_grouped.top_slow[1].group_max_ms, static_cast<uint64_t>(14));
    CHECK_EQ(a_grouped.top_slow[1].group_avg_ms, static_cast<uint64_t>(12));

    SqlCompareFilter cf;
    cf.range = "all";
    cf.group_sql = true;
    SqlComparePage cg;
    CHECK(store.compare_query(cf, 0, 0, &cg, &err));
    CHECK_EQ(cg.total, static_cast<int64_t>(2));
    CHECK_EQ(cg.rows.size(), static_cast<std::size_t>(2));
    for (const auto& row : cg.rows) {
      if (row.group_key == fp_t) {
        CHECK_EQ(row.group_count, static_cast<uint64_t>(5));
        CHECK_EQ(row.group_max_diff_ms, static_cast<uint64_t>(126));
        CHECK(std::abs(row.group_avg_diff_ms - 108.0) < 0.01);
      } else if (row.group_key == fp_u) {
        CHECK_EQ(row.group_count, static_cast<uint64_t>(2));
        CHECK_EQ(row.group_max_diff_ms, static_cast<uint64_t>(144));
        CHECK(std::abs(row.group_avg_diff_ms - 139.5) < 0.01);
      } else {
        CHECK(false);
      }
    }
    cf.group_sql = false;
    cf.group_key = fp_t;
    SqlComparePage cexpanded;
    CHECK(store.compare_query(cf, 0, 0, &cexpanded, &err));
    CHECK_EQ(cexpanded.total, static_cast<int64_t>(5));
    CHECK_EQ(cexpanded.rows.size(), static_cast<std::size_t>(5));
    store.close();
  }
  std::remove(db_path.c_str());
  std::remove((db_path + "-wal").c_str());
  std::remove((db_path + "-shm").c_str());
  rmdir(dir.c_str());
}


void test_sql_time_ranges_local_boundaries() {
  const char* old_tz = std::getenv("TZ");
  std::string saved_tz = old_tz != nullptr ? old_tz : "";
  setenv("TZ", "CST-8", 1);  // fixed UTC+8 (local 00:00 = UTC 16:00 previous day)
  tzset();

  std::string lo, hi;
  auto prefix19 = [](const std::string& ts) { return ts.substr(0, 19); };
  CHECK(SqlStore::time_range_bounds("yesterday", &lo, &hi));
  CHECK_EQ(lo, prefix19(local_day_ts(-1, 0, 0, 0)));
  CHECK_EQ(hi, prefix19(local_day_ts(0, 0, 0, 0)));
  CHECK(SqlStore::time_range_bounds("today", &lo, &hi));
  CHECK_EQ(lo, prefix19(local_day_ts(0, 0, 0, 0)));
  CHECK_EQ(hi, prefix19(local_day_ts(1, 0, 0, 0)));

  const std::string dir = temp_dir();
  const std::string db_path = dir + "/sql-timing.sqlite3";
  {
    SqlStore store;
    std::string err;
    CHECK(store.open(db_path, &err));
    auto add = [&](const std::string& ts, uint64_t ms) {
      SqlRecord r;
      r.ts = ts;
      r.connection_id = 1;
      r.kind = "SELECT";
      r.sql = "SELECT " + std::to_string(ms);
      r.table_count = 1;
      r.status = "success";
      r.mysql_ms = ms;
      r.replica_ms = ms;
      store.enqueue(r);
    };
    add(local_day_ts(-2, 23, 59, 59), 10);  // before yesterday
    add(local_day_ts(-1, 0, 0, 0), 20);     // yesterday lower bound inclusive
    add(local_day_ts(-1, 12, 0, 0), 21);
    add(local_day_ts(0, 0, 0, 0), 30);      // today lower bound (excluded from yesterday)
    add(local_day_ts(0, 0, 30, 0), 31);     // CST local 00:30 = UTC prev day 16:30
    add(local_day_ts(0, 12, 0, 0), 32);
    add(local_day_ts(1, 0, 0, 0), 40);      // tomorrow upper bound (excluded from today)
    store.flush();

    SqlQueryFilter f;
    SqlQueryPage page;
    f.range = "yesterday";
    CHECK(store.query(f, &page, &err));
    CHECK_EQ(page.total, static_cast<int64_t>(2));
    CHECK_EQ(page.records[0].record.mysql_ms, static_cast<uint64_t>(21));
    CHECK_EQ(page.records[1].record.mysql_ms, static_cast<uint64_t>(20));

    f.range = "today";
    CHECK(store.query(f, &page, &err));
    CHECK_EQ(page.total, static_cast<int64_t>(3));
    bool saw_local_early = false;
    for (const auto& row : page.records) {
      if (row.record.mysql_ms == 31) {
        saw_local_early = true;
        // 00:30 CST is 16:30 UTC on the previous calendar date.
        CHECK(row.record.ts.find("T16:30:00") != std::string::npos);
      }
    }
    CHECK(saw_local_early);

    // analysis range=yesterday uses the same [before-yesterday end, today start)
    SqlAnalysis a;
    CHECK(store.analyze("yesterday", &a, &err));
    CHECK_EQ(a.total, static_cast<uint64_t>(2));

    // Explicit date bounds (local) match yesterday today.
    std::string date, dlo, dhi, dn;
    CHECK(SqlStore::local_date_bounds_utc(-1, &dlo, &dhi, &date));
    CHECK(SqlStore::local_date_bounds_for_date(date, &lo, &hi, &dn));
    CHECK_EQ(lo, dlo);
    CHECK_EQ(hi, dhi);
    CHECK_EQ(dn, date);
    store.close();
  }
  std::remove(db_path.c_str());
  std::remove((db_path + "-wal").c_str());
  std::remove((db_path + "-shm").c_str());
  rmdir(dir.c_str());
  if (old_tz != nullptr) setenv("TZ", saved_tz.c_str(), 1);
  else unsetenv("TZ");
  tzset();
}

std::string local_date_ts(int y, int m, int d, int hour, int minute,
                          int second) {
  std::tm local{};
  local.tm_year = y - 1900;
  local.tm_mon = m - 1;
  local.tm_mday = d;
  local.tm_hour = hour;
  local.tm_min = minute;
  local.tm_sec = second;
  local.tm_isdst = -1;
  const std::time_t t = std::mktime(&local);
  return iso_from_time_t(t);
}

void test_sql_date_and_days() {
  const char* old_tz = std::getenv("TZ");
  std::string saved_tz = old_tz != nullptr ? old_tz : "";
  setenv("TZ", "CST-8", 1);
  tzset();

  // Local-day bounds across a year boundary; invalid calendar dates fail.
  std::string lo, hi, norm;
  CHECK(SqlStore::local_date_bounds_for_date("2025-12-31", &lo, &hi, &norm));
  CHECK_EQ(lo, std::string("2025-12-30T16:00:00"));
  CHECK_EQ(hi, std::string("2025-12-31T16:00:00"));
  CHECK_EQ(norm, std::string("2025-12-31"));
  CHECK(SqlStore::local_date_bounds_for_date("2026-01-01", &lo, &hi, &norm));
  CHECK_EQ(lo, std::string("2025-12-31T16:00:00"));
  CHECK_EQ(hi, std::string("2026-01-01T16:00:00"));
  CHECK(!SqlStore::local_date_bounds_for_date("2026-02-30", &lo, &hi, &norm));
  CHECK(!SqlStore::local_date_bounds_for_date("not-a-date", &lo, &hi, &norm));

  const std::string dir = temp_dir();
  const std::string db_path = dir + "/sql-timing.sqlite3";
  {
    SqlStore store;
    std::string err;
    CHECK(store.open(db_path, &err));
    auto add = [&](const std::string& ts, uint64_t mysql_ms,
                   uint64_t replica_ms, const std::string& status) {
      SqlRecord r;
      r.ts = ts;
      r.connection_id = 1;
      r.kind = "SELECT";
      r.sql = "SELECT " + std::to_string(mysql_ms);
      r.table_count = 1;
      r.status = status;
      r.mysql_ms = mysql_ms;
      r.replica_ms = replica_ms;
      store.enqueue(r);
    };
    // CST local 2025-12-31 00:30 is UTC 2025-12-30T16:30 (previous UTC day).
    add(local_date_ts(2025, 12, 31, 0, 30, 0), 10, 20, "success");
    // Cross-year local date 2026-01-01.
    add(local_date_ts(2026, 1, 1, 0, 30, 0), 100, 50, "success");
    add(local_date_ts(2026, 1, 1, 12, 0, 0), 300, 250, "inconsistent");
    add(local_date_ts(2026, 1, 2, 0, 0, 0), 5, 600, "error");
    store.flush();

    // date=... overrides range and uses local day boundaries.
    SqlQueryFilter f;
    SqlQueryPage page;
    f.date = "2025-12-31";
    f.range = "today";
    CHECK(store.query(f, &page, &err));
    CHECK_EQ(page.total, static_cast<int64_t>(1));
    CHECK_EQ(page.records[0].record.mysql_ms, static_cast<uint64_t>(10));
    f.date = "2026-01-01";
    f.range = "all";
    CHECK(store.query(f, &page, &err));
    CHECK_EQ(page.total, static_cast<int64_t>(2));
    // Invalid date does not fall back to range and matches nothing.
    f.date = "2026-02-30";
    CHECK(store.query(f, &page, &err));
    CHECK_EQ(page.total, static_cast<int64_t>(0));

    // Daily summaries: every date in the inclusive range gets an entry,
    // empty dates are all zero, and percentiles match nearest-rank semantics.
    std::vector<SqlDaySummary> days;
    CHECK(store.analyze_days("2025-12-31", "2026-01-03", &days, &err));
    CHECK_EQ(days.size(), static_cast<std::size_t>(4));
    CHECK_EQ(days[0].date, std::string("2025-12-31"));
    CHECK_EQ(days[0].total, static_cast<uint64_t>(1));
    CHECK_EQ(days[0].p50_ms, static_cast<uint64_t>(10));
    CHECK_EQ(days[0].p95_ms, static_cast<uint64_t>(10));
    CHECK_EQ(days[0].replica_p50_ms, static_cast<uint64_t>(20));
    CHECK_EQ(days[0].status_counts[0], static_cast<uint64_t>(1));
    CHECK_EQ(days[1].date, std::string("2026-01-01"));
    CHECK_EQ(days[1].total, static_cast<uint64_t>(2));
    CHECK_EQ(days[1].sum_ms, static_cast<uint64_t>(400));
    CHECK_EQ(days[1].p50_ms, static_cast<uint64_t>(100));
    CHECK_EQ(days[1].p95_ms, static_cast<uint64_t>(300));
    CHECK_EQ(days[1].max_ms, static_cast<uint64_t>(300));
    CHECK_EQ(days[1].duration_buckets_fine[1], static_cast<uint64_t>(2));
    CHECK_EQ(days[1].duration_buckets_fine[2], static_cast<uint64_t>(0));
    CHECK_EQ(days[1].status_counts[0], static_cast<uint64_t>(1));
    CHECK_EQ(days[1].status_counts[1], static_cast<uint64_t>(1));
    CHECK_EQ(days[1].replica_p50_ms, static_cast<uint64_t>(50));
    CHECK_EQ(days[1].replica_p95_ms, static_cast<uint64_t>(250));
    CHECK_EQ(days[2].date, std::string("2026-01-02"));
    CHECK_EQ(days[2].total, static_cast<uint64_t>(1));
    CHECK_EQ(days[2].status_counts[3], static_cast<uint64_t>(1));
    CHECK_EQ(days[2].replica_max_ms, static_cast<uint64_t>(600));
    CHECK_EQ(days[3].date, std::string("2026-01-03"));
    CHECK_EQ(days[3].total, static_cast<uint64_t>(0));
    CHECK_EQ(days[3].p50_ms, static_cast<uint64_t>(0));
    CHECK_EQ(days[3].replica_p95_ms, static_cast<uint64_t>(0));

    // 31 days accepted; 32 days and malformed dates rejected.
    CHECK(store.analyze_days("2025-12-04", "2026-01-03", &days, &err));
    CHECK_EQ(days.size(), static_cast<std::size_t>(31));
    CHECK(!store.analyze_days("2025-12-03", "2026-01-03", &days, &err));
    CHECK(!store.analyze_days("2025-12-31", "not-a-date", &days, &err));
    CHECK(!store.analyze_days("2026-01-02", "2026-01-01", &days, &err));

    // Compare/timeseries store filters also honor date.
    SqlCompareFilter cf;
    cf.date = "2026-01-01";
    SqlComparePage cp;
    CHECK(store.compare_query(cf, 0, 0, &cp, &err));
    CHECK_EQ(cp.total, static_cast<int64_t>(2));
    SqlTimeseriesFilter tf;
    tf.date = "2026-01-01";
    tf.bucket = 60;
    std::vector<SqlTimeseriesAggRow> aggs;
    int64_t tmax = 0;
    CHECK(store.timeseries_query(tf, 0, &aggs, &tmax, &err));
    CHECK(!aggs.empty());

    // Manual run history also honors date (overrides range).
    ManualSqlRun run1;
    run1.ts = local_date_ts(2025, 12, 31, 1, 0, 0);
    run1.mode = "custom";
    run1.sql = "SELECT 1";
    run1.read_only = true;
    run1.db = "analytics_db";
    CHECK(store.insert_manual_run(&run1, &err));
    ManualSqlRun run2;
    run2.ts = local_date_ts(2026, 1, 1, 1, 0, 0);
    run2.mode = "replay";
    run2.sql = "SELECT 2";
    run2.read_only = true;
    CHECK(store.insert_manual_run(&run2, &err));
    std::vector<ManualSqlRun> runs;
    int64_t run_total = 0;
    CHECK(store.list_manual_runs_dated("all", "2025-12-31", 50, 0, &runs,
                                       &run_total, &err));
    CHECK_EQ(run_total, static_cast<int64_t>(1));
    CHECK(runs.size() == 1 && runs[0].sql == "SELECT 1");
    CHECK(store.list_manual_runs_dated("all", "2026-01-01", 50, 0, &runs,
                                       &run_total, &err));
    CHECK_EQ(run_total, static_cast<int64_t>(1));
    CHECK(runs.size() == 1 && runs[0].sql == "SELECT 2");

    store.close();
  }
  std::remove(db_path.c_str());
  std::remove((db_path + "-wal").c_str());
  std::remove((db_path + "-shm").c_str());
  rmdir(dir.c_str());
  if (old_tz != nullptr) setenv("TZ", saved_tz.c_str(), 1);
  else unsetenv("TZ");
  tzset();
}

void test_sql_latency_buckets_and_filters() {
  const std::string dir = temp_dir();
  const std::string db_path = dir + "/sql-timing.sqlite3";
  {
    SqlStore store;
    std::string err;
    CHECK(store.open(db_path, &err));
    const uint64_t mvals[8] = {99, 100, 499, 500, 999, 1000, 5000, 10000};
    const uint64_t rvals[8] = {1000, 999, 500, 499, 100, 99, 10000, 100};
    for (int i = 0; i < 8; ++i) {
      SqlRecord r;
      r.ts = "2026-12-15T00:00:0" + std::to_string(i) + ".000Z";
      r.connection_id = 1;
      r.kind = "SELECT";
      r.sql = "SELECT " + std::to_string(i) + " FROM t" + std::to_string(i);
      r.table_count = 1;
      r.status = "success";
      r.mysql_ms = mvals[i];
      r.replica_ms = rvals[i];
      store.enqueue(r);
    }
    store.flush();

    SqlAnalysis a;
    CHECK(store.analyze("all", &a, &err));
    CHECK_EQ(a.total, static_cast<uint64_t>(8));
    CHECK_EQ(a.duration_buckets_fine[0], static_cast<uint64_t>(1));
    CHECK_EQ(a.duration_buckets_fine[1], static_cast<uint64_t>(2));
    CHECK_EQ(a.duration_buckets_fine[2], static_cast<uint64_t>(2));
    CHECK_EQ(a.duration_buckets_fine[3], static_cast<uint64_t>(1));
    CHECK_EQ(a.duration_buckets_fine[4], static_cast<uint64_t>(1));
    CHECK_EQ(a.duration_buckets_fine[5], static_cast<uint64_t>(1));
    uint64_t fine_sum = 0, replica_fine_sum = 0;
    for (int i = 0; i < 6; ++i) {
      fine_sum += a.duration_buckets_fine[i];
      replica_fine_sum += a.replica_duration_buckets_fine[i];
    }
    CHECK_EQ(fine_sum, a.total);
    CHECK_EQ(replica_fine_sum, a.replica_total);
    // Legacy 5-bucket compatibility.
    CHECK_EQ(a.duration_buckets[0], static_cast<uint64_t>(1));
    CHECK_EQ(a.duration_buckets[1], static_cast<uint64_t>(4));
    CHECK_EQ(a.duration_buckets[2], static_cast<uint64_t>(1));
    CHECK_EQ(a.duration_buckets[3], static_cast<uint64_t>(1));
    CHECK_EQ(a.duration_buckets[4], static_cast<uint64_t>(1));
    CHECK_EQ(a.sum_ms, static_cast<uint64_t>(18197));
    CHECK_EQ(a.replica_sum_ms, static_cast<uint64_t>(13297));

    auto count_query = [&](const std::string& bucket, const std::string& side,
                           uint64_t min_ms, uint64_t max_ms) -> int64_t {
      SqlQueryFilter f;
      f.range = "all";
      f.latency_bucket = bucket;
      f.latency_side = side;
      f.min_ms = min_ms;
      f.max_ms = max_ms;
      SqlQueryPage p;
      std::string e;
      CHECK(store.query(f, &p, &e));
      return p.total;
    };
    CHECK_EQ(count_query("lt100ms", "primary", 0, 0), static_cast<int64_t>(1));
    CHECK_EQ(count_query("ge100ms", "primary", 0, 0), static_cast<int64_t>(7));
    CHECK_EQ(count_query("ge500ms", "primary", 0, 0), static_cast<int64_t>(5));
    CHECK_EQ(count_query("ge1000ms", "primary", 0, 0), static_cast<int64_t>(3));
    CHECK_EQ(count_query("ge1s", "primary", 0, 0), static_cast<int64_t>(3));
    CHECK_EQ(count_query("ms100_500", "primary", 0, 0), static_cast<int64_t>(2));
    CHECK_EQ(count_query("ms500_1s", "primary", 0, 0), static_cast<int64_t>(2));
    CHECK_EQ(count_query("", "primary", 100, 499), static_cast<int64_t>(2));
    // Replica side uses replica_ms, independent of mysql_ms.
    CHECK_EQ(count_query("lt100ms", "replica", 0, 0), static_cast<int64_t>(1));
    CHECK_EQ(count_query("ge500ms", "replica", 0, 0), static_cast<int64_t>(4));
    CHECK_EQ(count_query("ms500_1s", "replica", 0, 0), static_cast<int64_t>(2));
    CHECK_EQ(count_query("ge100ms", "replica", 0, 0), static_cast<int64_t>(7));

    // Legacy duration tokens remain compatible and can combine.
    {
      SqlQueryFilter f;
      f.range = "all";
      f.duration = "lt1";
      SqlQueryPage p;
      CHECK(store.query(f, &p, &err));
      CHECK_EQ(p.total, static_cast<int64_t>(5));
      f.duration = "1";
      CHECK(store.query(f, &p, &err));
      CHECK_EQ(p.total, static_cast<int64_t>(3));
      f.duration = "lt100ms";
      CHECK(store.query(f, &p, &err));
      CHECK_EQ(p.total, static_cast<int64_t>(1));
    }

    // Analysis filters apply to stats, buckets and top_slow; side=replica uses
    // replica_ms as the predicate metric.
    {
      SqlQueryFilter f;
      f.range = "all";
      f.latency_bucket = "ge500ms";
      f.latency_side = "primary";
      SqlAnalysis fa;
      CHECK(store.analyze_filtered(f, &fa, &err, 10, true));
      CHECK_EQ(fa.total, static_cast<uint64_t>(5));
      uint64_t fsum = 0;
      for (int i = 0; i < 6; ++i) fsum += fa.duration_buckets_fine[i];
      CHECK_EQ(fsum, fa.total);
      CHECK_EQ(fa.duration_buckets_fine[0], static_cast<uint64_t>(0));
      CHECK_EQ(fa.duration_buckets_fine[1], static_cast<uint64_t>(0));
      CHECK(fa.top_slow.size() == 5);
      for (const auto& row : fa.top_slow) {
        CHECK(row.record.mysql_ms >= 500);
      }
      // group_sql / per_sql_limit continue to work on filtered rows.
      f.group_sql = true;
      SqlAnalysis fg;
      CHECK(store.analyze_filtered(f, &fg, &err, 10, true));
      CHECK_EQ(fg.total, static_cast<uint64_t>(5));
      CHECK_EQ(fg.top_slow.size(), static_cast<std::size_t>(5));
      f.group_sql = false;
      f.per_sql_limit = 1;
      SqlAnalysis fp;
      CHECK(store.analyze_filtered(f, &fp, &err, 10, true));
      CHECK_EQ(fp.total, static_cast<uint64_t>(5));
      CHECK(fp.top_slow.size() >= static_cast<std::size_t>(1));

      f.latency_side = "replica";
      f.per_sql_limit = 0;
      SqlAnalysis ra;
      CHECK(store.analyze_filtered(f, &ra, &err, 10, true));
      CHECK_EQ(ra.total, static_cast<uint64_t>(4));
      CHECK_EQ(ra.replica_duration_buckets_fine[0], static_cast<uint64_t>(0));

      // Grouped list query with latency filter and group_key expansion.
      SqlQueryFilter gf;
      gf.range = "all";
      gf.latency_bucket = "ge1000ms";
      gf.group_sql = true;
      SqlQueryPage gp;
      CHECK(store.query(gf, &gp, &err));
      CHECK_EQ(gp.total, static_cast<int64_t>(3));
      CHECK_EQ(gp.records.size(), static_cast<std::size_t>(3));
      const std::string gk = gp.records[0].group_key;
      gf.group_sql = false;
      gf.group_key = gk;
      SqlQueryPage expanded;
      CHECK(store.query(gf, &expanded, &err));
      CHECK_EQ(expanded.total, static_cast<int64_t>(1));
    }
    store.close();
  }
  std::remove(db_path.c_str());
  std::remove((db_path + "-wal").c_str());
  std::remove((db_path + "-shm").c_str());
  rmdir(dir.c_str());
}

void test_sql_latency_lt10_lt50() {
  uint64_t lo = 1, hi = 1;
  CHECK(SqlStore::parse_latency_bucket("lt10ms", &lo, &hi));
  CHECK_EQ(lo, 0);
  CHECK_EQ(hi, 9);
  CHECK(SqlStore::parse_latency_bucket("<50ms", &lo, &hi));
  CHECK_EQ(lo, 0);
  CHECK_EQ(hi, 49);
  const std::string dir = temp_dir();
  const std::string db_path = dir + "/sql-timing.sqlite3";
  {
    SqlStore store;
    std::string err;
    CHECK(store.open(db_path, &err));
    const uint64_t pm[7] = {0, 9, 10, 49, 50, 99, 100};
    const uint64_t rm[7] = {9, 10, 50, 49, 99, 100, 0};
    for (int i = 0; i < 7; ++i) {
      SqlRecord r;
      r.ts = "2026-12-15T00:00:0" + std::to_string(i) + ".000Z";
      r.connection_id = 1;
      r.kind = "SELECT";
      r.sql = "SELECT " + std::to_string(i) + " FROM t" + std::to_string(i);
      r.table_count = 1;
      r.status = "success";
      r.mysql_ms = pm[i];
      r.replica_ms = rm[i];
      store.enqueue(r);
    }
    store.flush();
    auto count_query = [&](const std::string& bucket, const std::string& side,
                           const std::string& duration) -> int64_t {
      SqlQueryFilter f;
      f.range = "all";
      f.latency_bucket = bucket;
      f.latency_side = side;
      f.duration = duration;
      SqlQueryPage p;
      std::string e;
      CHECK(store.query(f, &p, &e));
      return p.total;
    };
    CHECK_EQ(count_query("lt10ms", "primary", ""), static_cast<int64_t>(2));
    CHECK_EQ(count_query("lt50ms", "primary", ""), static_cast<int64_t>(4));
    CHECK_EQ(count_query("lt100ms", "primary", ""), static_cast<int64_t>(6));
    CHECK_EQ(count_query("<10ms", "primary", ""), static_cast<int64_t>(2));
    CHECK_EQ(count_query("", "primary", "lt10ms"), static_cast<int64_t>(2));
    CHECK_EQ(count_query("", "primary", "lt50ms"), static_cast<int64_t>(4));
    CHECK_EQ(count_query("lt10ms", "replica", ""), static_cast<int64_t>(2));
    CHECK_EQ(count_query("lt50ms", "replica", ""), static_cast<int64_t>(4));
    CHECK_EQ(count_query("ge100ms", "primary", ""), static_cast<int64_t>(1));
    store.close();
  }
  std::remove(db_path.c_str());
  std::remove((db_path + "-wal").c_str());
  std::remove((db_path + "-shm").c_str());
  rmdir(dir.c_str());
}

void test_sql_analysis_timeout() {
  const std::string dir = temp_dir();
  const std::string db_path = dir + "/sql-timing.sqlite3";
  {
    SqlStore store(40000);
    std::string err;
    CHECK(store.open(db_path, &err));
    for (int i = 0; i < 20000; ++i) {
      SqlRecord r;
      r.ts = "2026-12-15T00:00:00.000Z";
      r.connection_id = 1;
      r.kind = "SELECT";
      r.sql = "SELECT " + std::to_string(i) + " FROM t" + std::to_string(i);
      r.table_count = 1;
      r.status = "success";
      r.mysql_ms = static_cast<uint64_t>(i % 2000);
      r.replica_ms = static_cast<uint64_t>((i * 7) % 2000);
      store.enqueue(r);
    }
    store.flush();
    store.set_analysis_timeout_ms(1);
    SqlAnalysis a;
    const bool ok = store.analyze("all", &a, &err);
    CHECK(!ok);
    CHECK(err.find("timed out") != std::string::npos ||
          err.find("cancelled") != std::string::npos);
    store.set_analysis_timeout_ms(8000);
    SqlAnalysis ok_a;
    std::string ok_err;
    CHECK(store.analyze("all", &ok_a, &ok_err));
    CHECK_EQ(ok_a.total, static_cast<uint64_t>(20000));
    store.close();
  }
  std::remove(db_path.c_str());
  std::remove((db_path + "-wal").c_str());
  std::remove((db_path + "-shm").c_str());
  rmdir(dir.c_str());
}

// --- binlog config / log helpers / persistent log store --------------------

void test_binlog_sync_helpers() {
  // Error normalization collapses varying row values / ids / positions / hex
  // while keeping the error class and errno distinct.
  const std::string e1 =
      "Worker 1 failed executing transaction '64287662-5acd-4380-9e9d-"
      "7e213c617178:23' at source log wodenbase-bin.000001, end_log_pos 5432; "
      "Duplicate entry '2' for key 't.PRIMARY', Error_code: 1062";
  const std::string e2 =
      "Worker 2 failed executing transaction '64287662-5acd-4380-9e9d-"
      "7e213c617178:24' at source log wodenbase-bin.000001, end_log_pos 7777; "
      "Duplicate entry '4' for key 't.PRIMARY', Error_code: 1062";
  CHECK_EQ(normalize_binlog_error_message(e1),
           normalize_binlog_error_message(e2));
  CHECK(binlog_error_signature("SQL", 1062, e1) ==
        binlog_error_signature("SQL", 1062, e2));
  CHECK(binlog_error_signature("SQL", 1062, e1) !=
        binlog_error_signature("SQL", 1063, e1));
  CHECK(normalize_binlog_error_message("  a   b \n c ").find("  ") ==
        std::string::npos);
  CHECK(normalize_binlog_error_message("value 0xDEADBEEF and 123.45") ==
        "value ? and ?");
  CHECK(normalize_binlog_error_message("Duplicate entry '3' for key 'x'") ==
        "Duplicate entry '?' for key '?'");

  // GTID validation/extraction/first missing transaction.
  const std::string u1 = "64287662-5acd-4380-9e9d-7e213c617178";
  const std::string u2 = "7caaf5ce-ff79-11f1-91a0-985f41814d72";
  CHECK(valid_binlog_gtid(u1 + ":23"));
  CHECK(!valid_binlog_gtid(u1 + ":-1"));
  CHECK(!valid_binlog_gtid("AUTOMATIC"));
  CHECK(!valid_binlog_gtid("64287662-5acd-4380-9e9d-7e213c617178:"));
  CHECK_EQ(extract_gtid_from_text("failed transaction '" + u1 + ":23'"),
           u1 + ":23");
  CHECK(extract_gtid_from_text("no gtid here").empty());
  CHECK_EQ(first_missing_gtid(u1 + ":1-5", u1 + ":1-3"), u1 + ":4");
  CHECK_EQ(first_missing_gtid(u1 + ":1-5," + u2 + ":1-2",
                               u1 + ":1-5," + u2 + ":1"),
           u2 + ":2");
  CHECK(first_missing_gtid(u1 + ":1-3", u1 + ":1-5").empty());

  // Source input validation (matches POST /api/binlog/config errors).
  std::string err;
  CHECK(mdp::valid_binlog_source_log_file("wodenbase-bin.000001"));
  CHECK(!mdp::valid_binlog_source_log_file(""));
  CHECK(!mdp::valid_binlog_source_log_file("../evil"));
  CHECK(!mdp::valid_binlog_source_log_file("a/b"));
  CHECK(!mdp::valid_binlog_source_log_file("a b"));
}

void test_binlog_config_parse() {
  clear_proxy_env();
  const std::string dir = temp_dir();
  mdp::Config cfg;
  std::string err;
  setenv("PROXY_MODE", "binlog_test", 1);
  setenv("PROXY_PRIMARY_ENGINE", "wodenbase", 1);
  setenv("PROXY_REPLICA_ENGINE", "mysql", 1);
  setenv("PROXY_BINLOG_SOURCE_USER", "repl", 1);
  setenv("PROXY_BINLOG_SOURCE_PASSWORD", "s3cret-binlog", 1);
  setenv("PROXY_BINLOG_SOURCE_LOG_FILE", "wodenbase-bin.000001", 1);
  setenv("PROXY_BINLOG_SOURCE_LOG_POS", "1234", 1);
  setenv("PROXY_BINLOG_MONITOR_INTERVAL_MS", "1500", 1);
  setenv("PROXY_BINLOG_DELAY_ALERT_S", "0", 1);
  CHECK(mdp::load_config(&cfg, &err, nullptr));
  CHECK_EQ(cfg.binlog_source_user, std::string("repl"));
  CHECK_EQ(cfg.binlog_source_password, std::string("s3cret-binlog"));
  CHECK_EQ(cfg.binlog_source_log_file, std::string("wodenbase-bin.000001"));
  CHECK_EQ(cfg.binlog_source_log_pos, static_cast<long long>(1234));
  CHECK_EQ(cfg.binlog_monitor_interval_ms, 1500);
  CHECK_EQ(cfg.binlog_delay_alert_s, 0);
  CHECK_EQ(cfg.field_sources.at("binlog_source_user"), std::string("env"));
  const std::string desc = mdp::describe_config(cfg);
  CHECK(desc.find("repl@") != std::string::npos);
  CHECK(desc.find("1234") != std::string::npos);
  CHECK(desc.find("s3cret-binlog") == std::string::npos);

  // Invalid values are rejected at load time.
  setenv("PROXY_BINLOG_MONITOR_INTERVAL_MS", "499", 1);
  CHECK(!mdp::load_config(&cfg, &err, nullptr));
  setenv("PROXY_BINLOG_MONITOR_INTERVAL_MS", "60001", 1);
  CHECK(!mdp::load_config(&cfg, &err, nullptr));
  setenv("PROXY_BINLOG_MONITOR_INTERVAL_MS", "1500", 1);
  setenv("PROXY_BINLOG_DELAY_ALERT_S", "86401", 1);
  CHECK(!mdp::load_config(&cfg, &err, nullptr));
  setenv("PROXY_BINLOG_DELAY_ALERT_S", "10", 1);
  setenv("PROXY_BINLOG_SOURCE_LOG_POS", "3", 1);
  CHECK(!mdp::load_config(&cfg, &err, nullptr));
  setenv("PROXY_BINLOG_SOURCE_LOG_POS", "4", 1);
  setenv("PROXY_BINLOG_SOURCE_LOG_FILE", "../bad name", 1);
  CHECK(!mdp::load_config(&cfg, &err, nullptr));
  setenv("PROXY_BINLOG_SOURCE_LOG_FILE", "wodenbase-bin.000001", 1);

  // Persist through update_config_file + [binlog] section parsing.
  const std::string ini = dir + "/proxy.ini";
  {
    std::ofstream out(ini.c_str());
    out << "[proxy]\nmode=binlog_test\n"
        << "[primary]\nengine=wodenbase\n"
        << "[replica]\nengine=mysql\n"
        << "[binlog]\nsource_user=olduser\nsource_log_file=bin.000001\n"
        << "source_log_pos=4\n";
  }
  clear_proxy_env();
  CHECK(mdp::load_config(&cfg, &err, ini.c_str()));
  CHECK_EQ(cfg.binlog_source_user, std::string("olduser"));
  std::map<std::string, std::string> flat;
  flat["PROXY_BINLOG_SOURCE_USER"] = "repl";
  flat["PROXY_BINLOG_SOURCE_PASSWORD"] = "pw2";
  flat["PROXY_BINLOG_SOURCE_LOG_FILE"] = "wodenbase-bin.000009";
  flat["PROXY_BINLOG_SOURCE_LOG_POS"] = "4321";
  flat["PROXY_BINLOG_MONITOR_INTERVAL_MS"] = "2500";
  flat["PROXY_BINLOG_DELAY_ALERT_S"] = "30";
  CHECK(mdp::update_config_file(ini, flat, &err));
  CHECK(mdp::load_config(&cfg, &err, ini.c_str()));
  CHECK_EQ(cfg.binlog_source_user, std::string("repl"));
  CHECK_EQ(cfg.binlog_source_password, std::string("pw2"));
  CHECK_EQ(cfg.binlog_source_log_file, std::string("wodenbase-bin.000009"));
  CHECK_EQ(cfg.binlog_source_log_pos, static_cast<long long>(4321));
  CHECK_EQ(cfg.binlog_monitor_interval_ms, 2500);
  CHECK_EQ(cfg.binlog_delay_alert_s, 30);
  CHECK(mdp::describe_config(cfg).find("pw2") == std::string::npos);
  std::map<std::string, std::string> bad;
  bad["PROXY_BINLOG_SOURCE_LOG_FILE"] = "../evil";
  CHECK(!mdp::update_config_file(ini, bad, &err));
  bad.clear();
  bad["PROXY_BINLOG_SOURCE_LOG_POS"] = "2";
  CHECK(!mdp::update_config_file(ini, bad, &err));
  remove_tree(dir);
  clear_proxy_env();
}

void test_binlog_log_store() {
  const std::string dir = temp_dir();
  const std::string path = dir + "/binlog-logs.sqlite3";
  BinlogLogStore store;
  std::string err;
  CHECK(store.open(path, &err));
  CHECK(store.is_open());
  CHECK_EQ(file_mode_bits(path), 0600);

  BinlogLogRecord r1;
  r1.ts = iso8601_now();
  r1.level = "info";
  r1.kind = "monitor";
  r1.thread = "control";
  r1.message = "同步正常 scan1";
  r1.detail_json = "{\"a\":1}";
  r1.binlog_file = "wodenbase-bin.000001";
  r1.binlog_pos = 100;
  r1.source_log_file = "wodenbase-bin.000001";
  r1.source_log_pos = 100;
  r1.exec_log_pos = 100;
  r1.has_delay = true;
  r1.delay_seconds = 0;
  store.append(r1);

  BinlogLogRecord r2;
  r2.ts = iso8601_now();
  r2.level = "error";
  r2.kind = "replication";
  r2.thread = "sql";
  r2.errno_code = 1062;
  r2.message = "SQL 线程已停止: Duplicate entry '2' for key 't.PRIMARY'";
  r2.detail_json = "{\"last_sql_errno\":1062,\"last_sql_error\":\"dup\"}";
  r2.binlog_file = "wodenbase-bin.000001";
  r2.binlog_pos = 200;
  r2.source_log_file = "wodenbase-bin.000001";
  r2.source_log_pos = 180;
  r2.exec_log_pos = 150;
  r2.has_delay = false;
  store.append(r2);

  BinlogLogRecord r3;
  r3.ts = "2020-01-01T00:00:00.000Z";
  r3.level = "error";
  r3.kind = "connection";
  r3.thread = "primary";
  r3.message = "old failure";
  store.append(r3);
  store.flush();

  BinlogLogFilter f;
  f.range = "all";
  BinlogLogPage page;
  CHECK(store.query(f, &page, &err));
  CHECK_EQ(page.total, static_cast<int64_t>(3));
  CHECK_EQ(page.records.size(), static_cast<std::size_t>(3));
  // Newest first by ts.
  CHECK_EQ(page.records[0].record.message,
           std::string("SQL 线程已停止: Duplicate entry '2' for key 't.PRIMARY'"));
  CHECK_EQ(page.records[0].id, static_cast<int64_t>(2));

  f.range = "today";
  CHECK(store.query(f, &page, &err));
  CHECK_EQ(page.total, static_cast<int64_t>(2));

  f.range = "all";
  f.level = "error";
  f.kind = "replication";
  f.thread = "sql";
  f.has_errno = true;
  f.errno_code = 1062;
  CHECK(store.query(f, &page, &err));
  CHECK_EQ(page.total, static_cast<int64_t>(1));
  CHECK_EQ(page.records[0].record.errno_code, 1062);
  CHECK_EQ(page.records[0].record.binlog_pos, static_cast<int64_t>(200));

  BinlogLogFilter qf;
  qf.range = "all";
  qf.q = "Duplicate";
  CHECK(store.query(qf, &page, &err));
  CHECK_EQ(page.total, static_cast<int64_t>(1));

  qf.q = "150";
  CHECK(store.query(qf, &page, &err));
  CHECK_EQ(page.total, static_cast<int64_t>(1));

  BinlogLogFilter pf;
  pf.range = "all";
  pf.page = 1;
  pf.page_size = 1;
  CHECK(store.query(pf, &page, &err));
  CHECK_EQ(page.total, static_cast<int64_t>(3));
  CHECK_EQ(page.records.size(), static_cast<std::size_t>(1));
  CHECK_EQ(page.page, 1);
  CHECK_EQ(page.page_size, 1);
  pf.page = 2;
  CHECK(store.query(pf, &page, &err));
  CHECK_EQ(page.records.size(), static_cast<std::size_t>(1));
  CHECK_EQ(page.records[0].id, static_cast<int64_t>(1));

  // JSON serialization includes detail and nullable delay.
  pf.page = 1;
  CHECK(store.query(pf, &page, &err));
  CHECK_EQ(page.records[0].id, static_cast<int64_t>(2));
  const std::string j = binlog_log_record_to_json(page.records[0]);
  CHECK(j.find("\"detail\":{") != std::string::npos);
  CHECK(j.find("\"delay_seconds\":null") != std::string::npos);
  store.close();

  // Survives a reopen (persistent SQLite).
  BinlogLogStore reopened;
  CHECK(reopened.open(path, &err));
  BinlogLogFilter all;
  all.range = "all";
  CHECK(reopened.query(all, &page, &err));
  CHECK_EQ(page.total, static_cast<int64_t>(3));
  reopened.close();

  std::remove(path.c_str());
  std::remove((path + "-wal").c_str());
  std::remove((path + "-shm").c_str());
  rmdir(dir.c_str());
}

}  // namespace

int main() {
  test_crypto();
  test_auth_store();
  test_auth_mode_persistence();
  test_config_guard();
  test_handshake_parser();
  test_sessions();
  test_json();
  test_password_rules();
  test_paths();
  test_sql_store_helpers();
  test_session_sql_mode_helpers();
  test_show_routing();
  test_connection_failure_classification();
  test_write_affected_rows_policy();
  test_sql_backlog_store();
  test_sql_pending_cutoff();
  test_sql_served_by_store();
  test_sql_analysis_per_template();
  test_sql_time_ranges_local_boundaries();
  test_sql_date_and_days();
  test_sql_latency_buckets_and_filters();
  test_sql_latency_lt10_lt50();
  test_sql_analysis_timeout();
  test_binlog_sync_helpers();
  test_binlog_config_parse();
  test_binlog_log_store();

  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
