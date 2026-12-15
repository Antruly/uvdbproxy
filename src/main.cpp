#include <handle/uvcpp_loop.h>
#include <handle/uvcpp_signal.h>
#include <net/uvcpp_tcp_client.h>
#include <net/uvcpp_tcp_server.h>

#include <mysql/mysql.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>

#include "compare.h"
#include "config.h"
#include "dashboard.h"
#include "proxy.h"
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

}  // namespace

int main(int argc, char** argv) {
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

  std::string err;
  bool config_required = false;
  const std::string config_path = locate_config(argc, argv, &config_required);
  mdp::Config cfg;
  if (!mdp::load_config(&cfg, &err,
                        config_path.empty() ? nullptr : config_path.c_str())) {
    if (config_required || !config_path.empty()) {
      std::cerr << "configuration error: " << err << "\n";
      return 2;
    }
    std::cerr << "configuration error: " << err << "\n";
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

  std::cout << "mysql-dual-proxy\n" << mdp::describe_config(cfg);
  if (cfg.target_db.empty()) {
    std::cout << "WARNING: target_db is empty; every statement will be answered "
                 "by MySQL only.\n";
  }
  if (state.failed()) {
    std::cout << "WARNING: Wodenbase is latched FAILED ("
              << state.reason() << " at " << state.stopped_at()
              << "). All statements are MySQL-only until restarted with "
                 "PROXY_RESET_FAILURE=1.\n";
  }

  uvcpp::uvcpp_loop loop;
  loop.init();

  mdp::ProxyContext ctx(cfg, &logger, &state);
  ctx.set_loop(&loop);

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
  std::cout << "shutting down\n" << std::flush;
  return 0;
}
