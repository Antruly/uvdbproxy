#include <handle/uvcpp_loop.h>
#include <handle/uvcpp_signal.h>
#include <net/uvcpp_tcp_client.h>
#include <net/uvcpp_tcp_server.h>
#include <uvcpp/uvcpp_threadpool.h>

#include <mysql/mysql.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>

#include "auth.h"
#include "binlog_sync.h"
#include "compare.h"
#include "config.h"
#include "dashboard.h"
#include "fsutil.h"
#include "proxy.h"
#include "sql_store.h"
#include "tx_outbox.h"
#include "state.h"
#include "upstream.h"

namespace {

void install_signal(uvcpp::uvcpp_loop* loop, int signum,
                    std::function<void()> on_signal) {
  uvcpp::uvcpp_signal* sig = new uvcpp::uvcpp_signal(loop);
  sig->init();
  sig->set_data(sig);
  // The signal wrapper is deliberately leaked: it is closed here but its
  // destructor is empty, and it lives for the rest of the process anyway.
  sig->start(
      [on_signal](uvcpp::uvcpp_signal* self, int) {
        self->stop();
        self->close();
        on_signal();
      },
      signum);
}

}  // namespace

namespace {

bool file_exists(const std::string& path) {
  std::ifstream in(path.c_str(), std::ios::binary);
  return static_cast<bool>(in);
}

std::string executable_dir(const char* argv0) {
  std::string path = argv0 ? argv0 : "";
  const std::size_t slash = path.find_last_of("/\\");
  if (slash == std::string::npos) return "";
  return path.substr(0, slash + 1);
}

// --config PATH > PROXY_CONFIG > proxy.ini beside the executable > proxy.ini
// in the current directory. An explicitly supplied path must exist; an
// implicit default is simply skipped when absent.
std::string locate_config(int argc, char** argv, bool* required) {
  *required = false;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--config" || arg == "-c") {
      if (i + 1 < argc) {
        *required = true;
        return argv[i + 1];
      }
      return "";
    }
    if (arg.rfind("--config=", 0) == 0) {
      *required = true;
      return arg.substr(9);
    }
  }
  const char* env = std::getenv("PROXY_CONFIG");
  if (env != nullptr && env[0] != '\0') {
    *required = true;
    return env;
  }
  const std::string beside_exe = executable_dir(argv[0]) + "proxy.ini";
  if (file_exists(beside_exe)) return beside_exe;
  if (file_exists("proxy.ini")) return "proxy.ini";
  return "";
}

bool parse_port(const std::string& text, int lo, int hi, int* out,
                std::string* err) {
  errno = 0;
  char* end = nullptr;
  const long v = std::strtol(text.c_str(), &end, 10);
  if (errno != 0 || end == text.c_str() || *end != '\0' || v < lo || v > hi) {
    *err = "invalid port '" + text + "': expected " + std::to_string(lo) +
           ".." + std::to_string(hi);
    return false;
  }
  *out = static_cast<int>(v);
  return true;
}

// Parses the 0.2.45 argument set. --config is located separately (it feeds
// load_config), but is accepted here so the parser does not reject it.
bool parse_args(int argc, char** argv, mdp::ConfigOverrides* cli,
                std::string* err) {
  auto take_value = [&](int* i, const std::string& flag,
                        std::string* value) -> bool {
    if (*i + 1 >= argc) {
      *err = flag + " needs a value";
      return false;
    }
    *value = argv[++*i];
    return true;
  };
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    auto split_eq = [&arg](const char* flag, std::string* value) -> bool {
      const std::string prefix = std::string(flag) + "=";
      if (arg.rfind(prefix, 0) != 0) return false;
      *value = arg.substr(prefix.size());
      return true;
    };
    std::string value;
    if (arg == "--help" || arg == "-h") {
      std::cout
          << "uvdbproxy 0.2.45\n"
             "Usage: uvdbproxy [options]\n"
             "  --data-dir PATH      default $XDG_DATA_HOME/uvdbproxy or "
             "~/.local/share/uvdbproxy\n"
             "  --config PATH        INI config (optional)\n"
             "  --listen-host HOST   default 127.0.0.1\n"
             "  --listen-port PORT   default 3307\n"
             "  --web-host HOST      default 127.0.0.1\n"
             "  --web-port PORT      default 3308 (0 disables the console)\n"
             "  --mode MODE          mirror_test (default) | binlog_test\n"
             "  --allow-remote       permit non-loopback listeners (insecure "
             "without TLS)\n"
             "Environment: PROXY_* INI keys, UVDBPROXY_ALLOW_REMOTE=1, "
             "UVDBPROXY_DATA_DIR\n";
      std::exit(0);
    }
    if (arg == "--config" || arg == "-c") {
      if (!take_value(&i, arg, &value)) return false;
      continue;  // already handled by locate_config
    }
    if (arg.rfind("--config=", 0) == 0) continue;
    if (arg == "--data-dir") {
      if (!take_value(&i, arg, &value)) return false;
      cli->has_data_dir = true;
      cli->data_dir = value;
      continue;
    }
    if (split_eq("--data-dir", &value)) {
      cli->has_data_dir = true;
      cli->data_dir = value;
      continue;
    }
    if (arg == "--listen-host") {
      if (!take_value(&i, arg, &value)) return false;
      cli->has_listen_host = true;
      cli->listen_host = value;
      continue;
    }
    if (split_eq("--listen-host", &value)) {
      cli->has_listen_host = true;
      cli->listen_host = value;
      continue;
    }
    if (arg == "--listen-port") {
      if (!take_value(&i, arg, &value)) return false;
      cli->has_listen_port = true;
      if (!parse_port(value, 1, 65535, &cli->listen_port, err)) return false;
      continue;
    }
    if (split_eq("--listen-port", &value)) {
      cli->has_listen_port = true;
      if (!parse_port(value, 1, 65535, &cli->listen_port, err)) return false;
      continue;
    }
    if (arg == "--web-host") {
      if (!take_value(&i, arg, &value)) return false;
      cli->has_web_host = true;
      cli->web_host = value;
      continue;
    }
    if (split_eq("--web-host", &value)) {
      cli->has_web_host = true;
      cli->web_host = value;
      continue;
    }
    if (arg == "--web-port") {
      if (!take_value(&i, arg, &value)) return false;
      cli->has_web_port = true;
      if (!parse_port(value, 0, 65535, &cli->web_port, err)) return false;
      continue;
    }
    if (split_eq("--web-port", &value)) {
      cli->has_web_port = true;
      if (!parse_port(value, 0, 65535, &cli->web_port, err)) return false;
      continue;
    }
    if (arg == "--mode") {
      if (!take_value(&i, arg, &value)) return false;
      cli->has_mode = true;
      cli->mode = value;
      continue;
    }
    if (split_eq("--mode", &value)) {
      cli->has_mode = true;
      cli->mode = value;
      continue;
    }
    if (arg == "--allow-remote") {
      cli->has_allow_remote = true;
      cli->allow_remote = true;
      continue;
    }
    *err = "unknown argument '" + arg + "' (try --help)";
    return false;
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  // Must happen before the first libuv threadpool submission: the proxy runs
  // blocking MySQL handshakes/queries on the libuv worker pool, so default 4
  // threads can starve upstream traffic. Size it to the CPUs available to
  // this process (respects cpuset/affinity).
  const unsigned int uv_cpu_threads = uvcpp::uvcpp_default_threadpool_size();
  const int uv_tp_rc =
      uvcpp::uvcpp_set_threadpool_size(static_cast<int>(uv_cpu_threads));
  const unsigned int uv_tp_size = uvcpp::uvcpp_threadpool_size();
  if (uv_tp_rc != 0) {
    std::fprintf(stderr,
                 "[proxy] WARNING: failed to set libuv threadpool size to %u "
                 "(rc=%d, effective=%u)\n",
                 uv_cpu_threads, uv_tp_rc, uv_tp_size);
  }

  // libmysqlclient's global state must be initialized before any worker
  // thread calls mysql_init(). Doing it lazily on the libuv thread pool makes
  // concurrent first queries race and intermittently fail with
  // "mysql_init failed (out of memory?)". Initialize (and later free) it here,
  // on the main thread, before the loop starts and after it has stopped.
  if (mysql_library_init(0, nullptr, nullptr) != 0) {
    std::cerr << "mysql library init failed\n";
    return 2;
  }
  struct MysqlLibraryGuard {
    ~MysqlLibraryGuard() { mysql_library_end(); }
  } mysql_library_guard;

  mdp::ConfigOverrides cli;
  std::string err;
  if (!parse_args(argc, argv, &cli, &err)) {
    std::cerr << "argument error: " << err << "\n";
    return 2;
  }

  bool config_required = false;
  const std::string config_path = locate_config(argc, argv, &config_required);
  mdp::Config cfg;
  if (!mdp::load_config(&cfg, &err,
                        config_path.empty() ? nullptr : config_path.c_str(),
                        cli)) {
    std::cerr << "configuration error: " << err << "\n";
    return 2;
  }

  // The identity store lives in the data directory. Load it before binding
  // anything so a malformed or world-readable auth.json refuses startup.
  if (!mdp::ensure_directory(cfg.data_dir, &err)) {
    std::cerr << "data directory error: " << err << "\n";
    return 2;
  }
  mdp::AuthStore auth(cfg.data_dir);
  if (!auth.load(&err)) {
    std::cerr << "auth error: " << err << "\n";
    return 2;
  }
  const bool auth_ready = auth.initialized();

  const std::string startup_error = mdp::validate_startup(cfg, auth_ready);
  if (!startup_error.empty()) {
    std::cerr << "startup refused: " << startup_error << "\n";
    return 2;
  }

  mdp::DiffLogger logger;
  if (!logger.open(cfg.log_file, &err)) {
    std::cerr << "log error: " << err << "\n";
    return 2;
  }

  mdp::FailureState state;
  if (!state.init(cfg, &err)) {
    std::cerr << "state error: " << err << "\n";
    return 2;
  }

  // SQLite statement store: non-fatal when unavailable, the proxy keeps
  // forwarding without timing records.
  mdp::SqlStore sql_store;
  {
    const std::string sql_path = cfg.data_dir + "/sql-timing.sqlite3";
    std::string store_err;
    if (!sql_store.open(sql_path, &store_err)) {
      std::fprintf(stderr,
                   "[proxy] SQLite store disabled (%s): %s\n",
                   sql_path.c_str(), store_err.c_str());
    } else {
      // First healthy start records the judging marker; it is only moved by
      // 清除错误状态并继续, never by retries/restarts. If startup is already
      // locked/failed, keep any existing marker and let retry/clear-error decide.
      if (!state.failed() && cfg.proxy_enabled) {
        std::string marker;
        bool marker_created = false;
        if (!sql_store.ensure_pending_marker(&marker, &marker_created, &store_err)) {
          std::fprintf(stderr, "[proxy] pending marker unavailable: %s\n",
                       store_err.c_str());
        } else if (marker_created) {
          std::fprintf(stderr, "[proxy] pending marker initialized %s\n",
                       marker.c_str());
        }
      }
    }
  }

  // Durable transaction outbox: survives crashes between primary COMMIT and
  // replica replay. If it cannot be opened the proxy still forwards traffic;
  // the in-memory buffer path remains available.
  mdp::TxOutbox tx_outbox;
  {
    const std::string outbox_path = cfg.data_dir + "/tx-outbox.sqlite3";
    std::string outbox_err;
    if (!tx_outbox.open(outbox_path, &outbox_err)) {
      std::fprintf(stderr, "[proxy] outbox disabled (%s): %s\n",
                   outbox_path.c_str(), outbox_err.c_str());
    } else if (mdp::recover_tx_outbox(&tx_outbox, cfg) > 0) {
      std::fprintf(stderr,
                   "[proxy] WARNING: outbox has unresolved committed/prepared "
                   "transactions; check stderr and consider recompare/resync\n");
    }
  }

  std::cout << "uvdbproxy 0.2.45\n"
            << "uv threadpool: " << uv_tp_size << " (cpu cores)\n"
            << mdp::describe_config(cfg);
  if (mdp::has_remote_listen(cfg)) {
    std::cout << mdp::remote_warning(cfg);
    std::cout << "WARNING: allow_remote is enabled; the listeners are not "
                 "loopback-only.\n";
  } else {
    std::cout << "listeners are loopback-only.\n";
  }
  if (mdp::engine_is_experimental(cfg.mirror.engine)) {
    std::cout << "WARNING: replica_engine=" << cfg.mirror.engine
              << " is experimental in 0.2.45; only mysql is validated.\n";
  }
  if (!auth_ready) {
    std::cout << "FIRST RUN: admin/proxy accounts are not initialized yet. "
                 "Open http://"
              << cfg.web_host << ":" << cfg.web_port
              << "/setup in a browser first, set the admin password and the "
                 "proxy account, then configure primary/replica in the "
                 "console Settings page. MySQL clients are rejected until "
                 "setup completes (expected security behavior).\n";
  }
  if (cfg.target_db.empty()) {
    std::cout << "WARNING: target_db is empty; every statement will be answered "
                 "by MySQL only.\n";
  }
  if (state.failed() && cfg.mode != "binlog_test") {
    std::cout << "WARNING: 从库 is latched FAILED ("
              << state.reason() << " at " << state.stopped_at()
              << "). All statements are MySQL-only until restarted with "
                 "PROXY_RESET_FAILURE=1.\n";
  }

  uvcpp::uvcpp_loop loop;
  loop.init();

  mdp::ProxyContext ctx(cfg, &logger, &state, &auth, &sql_store, &tx_outbox);
  ctx.set_loop(&loop);

  {
    std::unique_ptr<mdp::BinlogSync> binlog_sync(new mdp::BinlogSync(cfg));
    std::string binlog_err;
    if (!binlog_sync->init(&binlog_err)) {
      std::fprintf(stderr, "[proxy] binlog log store disabled (%s): %s\n",
                   (cfg.data_dir + "/binlog-logs.sqlite3").c_str(),
                   binlog_err.c_str());
    }
    ctx.set_binlog_sync(std::move(binlog_sync));
    ctx.binlog_sync()->start();
  }

  uvcpp::uvcpp_tcp_server server(&loop);
  ctx.set_server(&server);

  // The dashboard owns its own HTTP event loop on a helper thread. Keep it
  // heap-allocated for the process lifetime: the proxy owns the main loop and
  // the process exits as a unit.
  mdp::Dashboard* dashboard = new mdp::Dashboard(&ctx);
  if (cfg.web_port > 0) {
    std::string web_err;
    if (!dashboard->start(cfg, &web_err)) {
      std::fprintf(stderr, "[proxy] %s\n", web_err.c_str());
    } else {
      std::cout << "dashboard on http://" << cfg.web_host << ":" << cfg.web_port
                << "\n";
      if (!auth_ready) {
        std::cout << "setup: http://" << cfg.web_host << ":" << cfg.web_port
                  << "/setup\n";
      }
    }
  }

  const int bind_rc = server.bind(cfg.listen_host.c_str(), cfg.listen_port);
  if (bind_rc != 0) {
    std::cerr << "bind " << cfg.listen_host << ":" << cfg.listen_port
              << " failed: code " << bind_rc << "\n";
    return 1;
  }

  // One owning shared_ptr per session. The accept callback hands it to the
  // client's close observer, which is the last thing to run for that socket;
  // dropping it there destroys the session exactly once after on_closed().
  const int listen_rc = server.listen([&ctx](uvcpp::uvcpp_tcp_client* c) {
    const uint64_t id = ctx.next_connection_id();
    std::shared_ptr<mdp::ClientSession> session(
        new mdp::ClientSession(&ctx, c, id));
    ctx.add_session(session.get());
    auto* holder = new std::shared_ptr<mdp::ClientSession>(session);
    c->add_close_observer([holder]() {
      std::shared_ptr<mdp::ClientSession> s = *holder;
      s->on_closed();
      delete holder;
    });
    session->attach();
  });
  if (listen_rc != 0) {
    std::cerr << "listen failed: code " << listen_rc << "\n";
    return 1;
  }

  install_signal(&loop, SIGINT, [&ctx]() { ctx.request_shutdown(); });
#ifdef SIGTERM
  install_signal(&loop, SIGTERM, [&ctx]() { ctx.request_shutdown(); });
#endif
#ifdef SIGUSR1
  install_signal(&loop, SIGUSR1, [&ctx]() {
    const mdp::Stats& s = ctx.stats();
    std::fprintf(stderr,
                 "[proxy] stats connections=%llu reads_equal=%llu "
                 "reads_diff=%llu reads_missing=%llu writes_equal=%llu "
                 "writes_failed=%llu primary_only=%llu unsupported=%llu "
                 "equal_read_mysql_ms=%llu equal_read_mirror_ms=%llu\n",
                 (unsigned long long)s.connections,
                 (unsigned long long)s.reads_equal,
                 (unsigned long long)s.reads_diff,
                 (unsigned long long)s.reads_missing,
                 (unsigned long long)s.writes_equal,
                 (unsigned long long)s.writes_failed,
                 (unsigned long long)s.primary_only,
                 (unsigned long long)s.unsupported,
                 (unsigned long long)s.equal_read_mysql_ms,
                 (unsigned long long)s.equal_read_mirror_ms);
  });
#endif

  std::cout << "listening on " << cfg.listen_host << ":" << cfg.listen_port
            << "\n"
            << std::flush;

  loop.run();
  if (ctx.binlog_sync() != nullptr) ctx.binlog_sync()->stop();
  if (dashboard != nullptr) dashboard->shutdown();
  tx_outbox.close();
  sql_store.close();
  std::cout << "shutting down\n" << std::flush;
  return 0;
}
