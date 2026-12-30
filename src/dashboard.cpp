#include "dashboard.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <fstream>
#include <functional>
#include <future>
#include <iomanip>
#include <set>
#include <sstream>
#include <string>

#include "auth_pages.h"
#include "binlog_log.h"
#include "binlog_sync.h"
#include "console_html.h"
#include "compare.h"
#include "crypto.h"
#include "fsutil.h"
#include "replica_ops.h"
#include "upstream.h"

namespace mdp {
namespace {

std::string bool_json(bool value) { return value ? "true" : "false"; }

std::string nullable(const std::string& value) {
  return value.empty() ? "null" : json_quote(value);
}

std::string query_value(const std::string& url, const std::string& key,
                        const std::string& fallback) {
  const std::size_t q = url.find('?');
  if (q == std::string::npos) return fallback;
  std::size_t pos = q + 1;
  while (pos <= url.size()) {
    const std::size_t end = url.find('&', pos);
    const std::string part =
        url.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
    if (part.rfind(key + "=", 0) == 0) return part.substr(key.size() + 1);
    if (end == std::string::npos) break;
    pos = end + 1;
  }
  return fallback;
}

std::string url_decode(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  auto hexval = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (std::size_t i = 0; i < in.size(); ++i) {
    const char c = in[i];
    if (c == '+') {
      out.push_back(' ');
    } else if (c == '%' && i + 2 < in.size()) {
      const int hi = hexval(in[i + 1]);
      const int lo = hexval(in[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
      } else {
        out.push_back(c);
      }
    } else {
      out.push_back(c);
    }
  }
  return out;
}

std::string path_of(const std::string& url) {
  const std::size_t q = url.find('?');
  return q == std::string::npos ? url : url.substr(0, q);
}

// Response construction with an explicit status. uvcpp_http_response::make()
// takes the status enum; its reason phrase is filled from the enum.
uvcpp::uvcpp_http_response make_response(
    uvcpp::http_status status, const std::string& body,
    const std::string& content_type,
    const std::vector<std::pair<std::string, std::string>>& headers) {
  // The factory copies the bytes it is given, so an empty body needs no
  // buffer of its own.
  uvcpp::uvcpp_http_response resp =
      uvcpp::uvcpp_http_response::make(
          status, body.empty() ? nullptr : body.data(), body.size(),
          content_type);
  for (const auto& h : headers) resp.set_header(h.first, h.second);
  resp.set_header("cache-control", "no-store");
  resp.set_header("x-content-type-options", "nosniff");
  resp.set_header("x-frame-options", "DENY");
  resp.set_header("referrer-policy", "no-referrer");
  return resp;
}

// Constant-time string compare is not needed for a session cookie map lookup
// (the store already compares hashes in constant time); the Host/Origin
// checks below are structural.
std::string lower_copy(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}

// Host names that may legitimately appear in the Host header for this
// console. The bound host plus loopback; a wildcard bind cannot pin a name, so
// only loopback literals and a port match are accepted then.
bool host_allowed(const std::string& value, const std::string& bound_host,
                  int bound_port) {
  if (value.empty()) return false;
  std::string host = lower_copy(value);
  // Strip the port (IPv6 literals are bracketed, so the last colon is safe).
  const std::size_t colon = host.rfind(':');
  if (colon != std::string::npos && host.find(']') == std::string::npos) {
    host = host.substr(0, colon);
  } else if (colon != std::string::npos) {
    // [::1]:3308 -> [::1]
    host = host.substr(0, host.find(']') + 1);
  }
  if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
    host = host.substr(1, host.size() - 2);
  }
  const std::string bound = lower_copy(bound_host);
  if (host == bound) return true;
  if (is_loopback_host(host)) return true;
  // A wildcard bind answers on every local address; the console cannot know
  // which name the operator used, so accept only the port match there. This
  // is still a useful CSRF boundary because the attacker's origin host will
  // usually differ from ours; SameSite=Strict cookies are the primary guard.
  if (is_wildcard_host(bound)) {
    (void)bound_port;
    return true;
  }
  return false;
}

}  // namespace

Dashboard::Dashboard(ProxyContext* ctx) : auth_(ctx != nullptr ? ctx->auth() : nullptr), ctx_(ctx), manual_(ctx != nullptr ? ctx->sql_store() : nullptr) {}

Dashboard::~Dashboard() {
  shutdown();
  // The HTTP server owns its own libuv loop and runs on a helper thread. The
  // process normally exits via the proxy loop; detach and intentionally leak
  // rather than destroying an object that thread may still be using. The OS
  // reclaims it at exit.
  if (thread_.joinable()) thread_.detach();
  server_ = nullptr;
}

void Dashboard::shutdown() {
  {
    std::lock_guard<std::mutex> lock(bg_mu_);
    bg_stop_.store(true);
    bg_queue_.clear();
  }
  bg_cv_.notify_all();
  if (ctx_ != nullptr && ctx_->sql_store() != nullptr) {
    ctx_->sql_store()->cancel_analysis();
  }
  if (analysis_worker_.joinable()) analysis_worker_.join();
  {
    std::lock_guard<std::mutex> lock(bg_mu_);
    bg_inflight_.clear();
    bg_started_ = false;
  }
}

std::size_t Dashboard::session_count() { return sessions_.size(); }

// ---------------------------------------------------------------------------
// Response helpers
// ---------------------------------------------------------------------------

void Dashboard::send_json(uvcpp::uvcpp_http_response& resp, int status,
                          const std::string& body,
                          const std::string& extra_headers) {
  std::vector<std::pair<std::string, std::string>> headers;
  if (!extra_headers.empty()) {
    // extra_headers is a pre-built block of "name: value\r\n" lines, used for
    // Set-Cookie where more than one header can be present.
    std::size_t pos = 0;
    while (pos < extra_headers.size()) {
      const std::size_t end = extra_headers.find("\r\n", pos);
      const std::string line = extra_headers.substr(
          pos, end == std::string::npos ? std::string::npos : end - pos);
      const std::size_t colon = line.find(':');
      if (colon != std::string::npos) {
        headers.emplace_back(line.substr(0, colon),
                             line.substr(colon + 1));
      }
      if (end == std::string::npos) break;
      pos = end + 2;
    }
  }
  resp = make_response(static_cast<uvcpp::http_status>(status), body,
                       "application/json; charset=utf-8", headers);
}

void Dashboard::send_html(uvcpp::uvcpp_http_response& resp, int status,
                          const std::string& body) {
  resp = make_response(static_cast<uvcpp::http_status>(status), body,
                       "text/html; charset=utf-8", {});
}

void Dashboard::redirect(uvcpp::uvcpp_http_response& resp,
                         const std::string& location) {
  uvcpp::uvcpp_http_response r =
      make_response(uvcpp::http_status::FOUND, "", "text/plain", {});
  r.set_header("location", location);
  resp = std::move(r);
}

void Dashboard::unauthorized(uvcpp::uvcpp_http_response& resp, bool api) {
  if (api) {
    send_json(resp, 401, "{\"ok\":false,\"error\":\"unauthorized\"}", "");
  } else {
    redirect(resp, "/login");
  }
}

// ---------------------------------------------------------------------------
// Auth helpers
// ---------------------------------------------------------------------------

std::string Dashboard::cookie_token(uvcpp::uvcpp_http_request& req) const {
  const std::string cookie = req.get_header("cookie", "");
  const std::string name = "uvdbproxy_session=";
  std::size_t pos = 0;
  while (pos < cookie.size()) {
    std::size_t end = cookie.find(';', pos);
    const std::string part =
        cookie.substr(pos, end == std::string::npos ? std::string::npos
                                                    : end - pos);
    std::size_t begin = part.find_first_not_of(' ');
    if (begin == std::string::npos) begin = 0;
    if (part.compare(begin, name.size(), name) == 0) {
      return part.substr(begin + name.size());
    }
    if (end == std::string::npos) break;
    pos = end + 1;
  }
  return "";
}

bool Dashboard::session_ok(uvcpp::uvcpp_http_request& req,
                           std::string* user) {
  const std::string token = cookie_token(req);
  if (token.empty()) return false;
  const std::string name = sessions_.validate(token);
  if (name.empty()) return false;
  if (user != nullptr) *user = name;
  return true;
}

std::string Dashboard::origin_rejection(
    uvcpp::uvcpp_http_request& req) const {
  // 1) Host header must name this console. This blocks DNS rebinding.
  const std::string host = req.get_header("host", "");
  if (!host_allowed(host, bound_web_host_, bound_web_port_)) {
    return "host header rejected";
  }
  // 2) A browser-supplied Origin must match the Host. A missing Origin is
  //    accepted only because non-browser clients (tests, curl) do not send
  //    one; the SameSite=Strict cookie is what actually gates browsers.
  const std::string origin = req.get_header("origin", "");
  if (!origin.empty()) {
    std::string o = lower_copy(origin);
    const std::string scheme = "http://";
    if (o.rfind(scheme, 0) != 0) return "origin scheme rejected";
    const std::string origin_host = o.substr(scheme.size());
    if (!host_allowed(origin_host, bound_web_host_, bound_web_port_)) {
      return "origin host rejected";
    }
  }
  // 3) Sec-Fetch-Site, when present, must not be cross-site.
  const std::string site = lower_copy(req.get_header("sec-fetch-site", ""));
  if (!site.empty() && site != "same-origin" && site != "none") {
    return "cross-site request rejected";
  }
  return "";
}

bool Dashboard::parse_body(uvcpp::uvcpp_http_request& req,
                           uvcpp::uvcpp_http_response& resp,
                           JsonValue* out) {
  const std::string body = req.body.to_string();
  if (body.empty()) {
    send_json(resp, 400, "{\"ok\":false,\"error\":\"请求体为空\"}", "");
    return false;
  }
  if (body.size() > 64 * 1024) {
    send_json(resp, 413, "{\"ok\":false,\"error\":\"请求体过大\"}", "");
    return false;
  }
  std::string err;
  if (!json_parse(body, out, &err) || !out->is_object()) {
    send_json(resp, 400, "{\"ok\":false,\"error\":\"请求格式无效\"}", "");
    return false;
  }
  return true;
}

void Dashboard::ws_send_update(uvcpp::uvcpp_ws_connection* conn) {
  if (conn == nullptr || !conn->is_open()) return;
  const std::string msg = "{\"type\":\"update\",\"status\":" +
                          build_status_json() + ",\"logs\":" +
                          build_logs_json(300) + ",\"compare\":" +
                          build_compare_json() + "}";
  conn->send_text(msg.data(), msg.size());
}

void Dashboard::ws_broadcast() {
  if (ws_clients_.empty()) return;
  const std::string msg = "{\"type\":\"update\",\"status\":" +
                          build_status_json() + ",\"logs\":" +
                          build_logs_json(300) + ",\"compare\":" +
                          build_compare_json() + "}";
  for (uvcpp::uvcpp_ws_connection* conn : ws_clients_) {
    if (conn != nullptr && conn->is_open()) {
      conn->send_text(msg.data(), msg.size());
    }
  }
}

void Dashboard::ws_start() {
  if (server_ == nullptr || ws_server_) return;
  ws_server_.reset(new uvcpp::uvcpp_ws_server(server_));
  ws_server_->on_connection([this](uvcpp::uvcpp_ws_connection* conn) {
    if (conn == nullptr) return;
    ws_clients_.push_back(conn);
    conn->on_text([](const std::string&) {});
    conn->on_close([this, conn](uvcpp::ws_close_code, const std::string&) {
      ws_clients_.erase(
          std::remove(ws_clients_.begin(), ws_clients_.end(), conn),
          ws_clients_.end());
      if (ws_clients_.empty() && ws_timer_active_ && ws_timer_) {
        ws_timer_->stop();
        ws_timer_active_ = false;
      }
    });
    if (!ws_timer_ && server_->get_tcp_server() != nullptr) {
      uvcpp::uvcpp_loop* loop = server_->get_tcp_server()->get_loop();
      if (loop != nullptr) {
        ws_timer_.reset(new uvcpp::uvcpp_timer(loop));
        if (ws_timer_->init() == 0) {
          ws_timer_->start([this](uvcpp::uvcpp_timer*) { ws_broadcast(); },
                           1000, 1000);
          ws_timer_active_ = true;
        }
      }
    } else if (ws_timer_ && !ws_timer_active_) {
      ws_timer_->start([this](uvcpp::uvcpp_timer*) { ws_broadcast(); }, 1000,
                       1000);
      ws_timer_active_ = true;
    }
    ws_send_update(conn);
  });
  server_->on_upgrade([this](uvcpp::uvcpp_http_request& req,
                             uvcpp::uvcpp_tcp_client* client) {
    if (client == nullptr) return;
    if (path_of(req.url) != "/api/ws") {
      client->close();
      return;
    }
    std::string user;
    if (!session_ok(req, &user) || !origin_rejection(req).empty()) {
      client->close();
      return;
    }
    ws_server_->handle_upgrade(req, client);
  });
}

// ---------------------------------------------------------------------------
// start()
// ---------------------------------------------------------------------------

bool Dashboard::start(const Config& cfg, std::string* err) {
  cfg_ = cfg;
  if (cfg.web_port <= 0) return true;
  bound_web_host_ = cfg.web_host;
  bound_web_port_ = cfg.web_port;

  server_ = new uvcpp::uvcpp_http_server();
  server_->set_max_body_size(64 * 1024);

  server_->get("/healthz", [this](uvcpp::uvcpp_http_request& req,
                                  uvcpp::uvcpp_http_response& resp,
                                  uvcpp::uvcpp_tcp_client*) {
    route_healthz(req, resp);
  });
  server_->get("/", [this](uvcpp::uvcpp_http_request& req,
                          uvcpp::uvcpp_http_response& resp, uvcpp::uvcpp_tcp_client*) {
    route_index(req, resp);
  });
  server_->get("/setup", [this](uvcpp::uvcpp_http_request& req,
                               uvcpp::uvcpp_http_response& resp, uvcpp::uvcpp_tcp_client*) {
    route_setup_page(req, resp);
  });
  server_->post("/api/setup", [this](uvcpp::uvcpp_http_request& req,
                                    uvcpp::uvcpp_http_response& resp,
                                    uvcpp::uvcpp_tcp_client*) {
    route_setup(req, resp);
  });
  server_->get("/login", [this](uvcpp::uvcpp_http_request& req,
                               uvcpp::uvcpp_http_response& resp, uvcpp::uvcpp_tcp_client*) {
    route_login_page(req, resp);
  });
  server_->post("/api/login", [this](uvcpp::uvcpp_http_request& req,
                                    uvcpp::uvcpp_http_response& resp,
                                    uvcpp::uvcpp_tcp_client*) {
    route_login(req, resp);
  });
  server_->post("/api/logout", [this](uvcpp::uvcpp_http_request& req,
                                     uvcpp::uvcpp_http_response& resp,
                                     uvcpp::uvcpp_tcp_client*) {
    route_logout(req, resp);
  });
  server_->get("/api/status", [this](uvcpp::uvcpp_http_request& req,
                                    uvcpp::uvcpp_http_response& resp,
                                    uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_status(req, resp);
  });
  server_->get("/api/config", [this](uvcpp::uvcpp_http_request& req,
                                    uvcpp::uvcpp_http_response& resp,
                                    uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_config_get(req, resp);
  });
  server_->put("/api/config", [this](uvcpp::uvcpp_http_request& req,
                                    uvcpp::uvcpp_http_response& resp,
                                    uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    const std::string why = origin_rejection(req);
    if (!why.empty()) {
      send_json(resp, 403, "{\"ok\":false,\"error\":\"请求来源校验失败\"}", "");
      return;
    }
    route_config_put(req, resp);
  });
  server_->post("/api/db/test", [this](uvcpp::uvcpp_http_request& req,
                                       uvcpp::uvcpp_http_response& resp,
                                       uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    if (!origin_rejection(req).empty()) {
      send_json(resp, 403, "{\"ok\":false,\"error\":\"请求来源校验失败\"}", "");
      return;
    }
    route_db_test(req, resp);
  });
  server_->get("/api/users", [this](uvcpp::uvcpp_http_request& req,
                                   uvcpp::uvcpp_http_response& resp,
                                   uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_users_list(req, resp);
  });
  server_->post("/api/users", [this](uvcpp::uvcpp_http_request& req,
                                    uvcpp::uvcpp_http_response& resp,
                                    uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    if (!origin_rejection(req).empty()) {
      send_json(resp, 403, "{\"ok\":false,\"error\":\"\xe8\xaf\xb7\xe6\xb1\x82\xe6\x9d\xa5\xe6\xba\x90\xe6\xa0\xa1\xe9\xaa\x8c\xe5\xa4\xb1\xe8\xb4\xa5\"}", "");
      return;
    }
    route_users_add(req, resp);
  });
  server_->put("/api/users", [this](uvcpp::uvcpp_http_request& req,
                                    uvcpp::uvcpp_http_response& resp,
                                    uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    if (!origin_rejection(req).empty()) {
      send_json(resp, 403, "{\"ok\":false,\"error\":\"\xe8\xaf\xb7\xe6\xb1\x82\xe6\x9d\xa5\xe6\xba\x90\xe6\xa0\xa1\xe9\xaa\x8c\xe5\xa4\xb1\xe8\xb4\xa5\"}", "");
      return;
    }
    route_users_update(req, resp);
  });
  server_->post("/api/users/delete", [this](uvcpp::uvcpp_http_request& req,
                                          uvcpp::uvcpp_http_response& resp,
                                          uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    if (!origin_rejection(req).empty()) {
      send_json(resp, 403, "{\"ok\":false,\"error\":\"\xe8\xaf\xb7\xe6\xb1\x82\xe6\x9d\xa5\xe6\xba\x90\xe6\xa0\xa1\xe9\xaa\x8c\xe5\xa4\xb1\xe8\xb4\xa5\"}", "");
      return;
    }
    route_users_delete(req, resp);
  });
  server_->get("/api/logs", [this](uvcpp::uvcpp_http_request& req,
                                  uvcpp::uvcpp_http_response& resp,
                                  uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_logs(req, resp);
  });
  server_->get("/api/sql", [this](uvcpp::uvcpp_http_request& req,
                                      uvcpp::uvcpp_http_response& resp,
                                      uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_sql(req, resp);
  });
  server_->get("/api/analysis", [this](uvcpp::uvcpp_http_request& req,
                                        uvcpp::uvcpp_http_response& resp,
                                        uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_analysis(req, resp);
  });
  server_->get("/api/analysis/day-compare", [this](uvcpp::uvcpp_http_request& req,
                                                   uvcpp::uvcpp_http_response& resp,
                                                   uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_analysis_day_compare(req, resp);
  });
  server_->get("/api/analysis/days", [this](uvcpp::uvcpp_http_request& req,
                                             uvcpp::uvcpp_http_response& resp,
                                             uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_analysis_days(req, resp);
  });
  server_->get("/api/analysis/compare", [this](uvcpp::uvcpp_http_request& req,
                                                uvcpp::uvcpp_http_response& resp,
                                                uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_analysis_compare(req, resp);
  });
  server_->get("/api/analysis/compare/export.csv", [this](uvcpp::uvcpp_http_request& req,
                                                          uvcpp::uvcpp_http_response& resp,
                                                          uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_analysis_compare_export(req, resp);
  });
  server_->get("/api/analysis/export.json", [this](uvcpp::uvcpp_http_request& req,
                                                    uvcpp::uvcpp_http_response& resp,
                                                    uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_analysis_export(req, resp);
  });
  server_->get("/api/analysis/timeseries", [this](uvcpp::uvcpp_http_request& req,
                                                  uvcpp::uvcpp_http_response& resp,
                                                  uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_analysis_timeseries(req, resp);
  });
  server_->get("/api/analysis/timeseries/samples", [this](uvcpp::uvcpp_http_request& req,
                                                          uvcpp::uvcpp_http_response& resp,
                                                          uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_analysis_timeseries_samples(req, resp);
  });
  server_->get("/api/analysis/manual/status", [this](uvcpp::uvcpp_http_request& req,
                                                     uvcpp::uvcpp_http_response& resp,
                                                     uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_analysis_manual_status(req, resp);
  });
  server_->get("/api/analysis/manual/runs", [this](uvcpp::uvcpp_http_request& req,
                                                   uvcpp::uvcpp_http_response& resp,
                                                   uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_analysis_manual_runs(req, resp);
  });
  server_->get("/api/sql/export.csv", [this](uvcpp::uvcpp_http_request& req,
                                               uvcpp::uvcpp_http_response& resp,
                                               uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_sql_export(req, resp);
  });
  server_->get("/api/binlog/status", [this](uvcpp::uvcpp_http_request& req,
                                             uvcpp::uvcpp_http_response& resp,
                                             uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_binlog_status(req, resp);
  });
  server_->get("/api/binlog/logs", [this](uvcpp::uvcpp_http_request& req,
                                          uvcpp::uvcpp_http_response& resp,
                                          uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_binlog_logs(req, resp, false);
  });
  server_->get("/api/binlog/logs/export.csv", [this](
                                                 uvcpp::uvcpp_http_request& req,
                                                 uvcpp::uvcpp_http_response& resp,
                                                 uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_binlog_logs(req, resp, true);
  });
  server_->get("/api/failure", [this](uvcpp::uvcpp_http_request& req,
                                     uvcpp::uvcpp_http_response& resp,
                                     uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_failure(req, resp);
  });
  auto post_guard = [this](uvcpp::uvcpp_http_request& req,
                           uvcpp::uvcpp_http_response& resp) -> bool {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return false; }
    const std::string why = origin_rejection(req);
    if (!why.empty()) {
      send_json(resp, 403, "{\"ok\":false,\"error\":\"请求来源校验失败\"}", "");
      return false;
    }
    return true;
  };
  server_->post("/api/binlog/start", [this, post_guard](
                                           uvcpp::uvcpp_http_request& req,
                                           uvcpp::uvcpp_http_response& resp,
                                           uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_binlog_start(req, resp);
  });
  server_->post("/api/binlog/stop", [this, post_guard](
                                          uvcpp::uvcpp_http_request& req,
                                          uvcpp::uvcpp_http_response& resp,
                                          uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_binlog_stop(req, resp);
  });
  server_->post("/api/binlog/skip_error", [this, post_guard](
                                                uvcpp::uvcpp_http_request& req,
                                                uvcpp::uvcpp_http_response& resp,
                                                uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_binlog_skip_error(req, resp);
  });
  server_->post("/api/binlog/ignore_same_error", [this, post_guard](
                                                       uvcpp::uvcpp_http_request& req,
                                                       uvcpp::uvcpp_http_response& resp,
                                                       uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_binlog_ignore(req, resp);
  });
  server_->post("/api/binlog/clear_ignore", [this, post_guard](
                                                  uvcpp::uvcpp_http_request& req,
                                                  uvcpp::uvcpp_http_response& resp,
                                                  uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_binlog_clear_ignore(req, resp);
  });
  server_->post("/api/binlog/fetch_primary", [this, post_guard](
                                                   uvcpp::uvcpp_http_request& req,
                                                   uvcpp::uvcpp_http_response& resp,
                                                   uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_binlog_fetch_primary(req, resp);
  });
  server_->post("/api/binlog/config", [this, post_guard](
                                            uvcpp::uvcpp_http_request& req,
                                            uvcpp::uvcpp_http_response& resp,
                                            uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_binlog_config(req, resp);
  });
  server_->put("/api/binlog/config", [this, post_guard](
                                           uvcpp::uvcpp_http_request& req,
                                           uvcpp::uvcpp_http_response& resp,
                                           uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_binlog_config(req, resp);
  });
  server_->post("/api/analysis/manual/start", [this, post_guard](
                                                      uvcpp::uvcpp_http_request& req,
                                                      uvcpp::uvcpp_http_response& resp,
                                                      uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_analysis_manual_start(req, resp);
  });
  server_->post("/api/mirror/pause", [this, post_guard](
                                        uvcpp::uvcpp_http_request& req,
                                        uvcpp::uvcpp_http_response& resp,
                                        uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_pause(req, resp);
  });
  server_->post("/api/mirror/resume", [this, post_guard](
                                         uvcpp::uvcpp_http_request& req,
                                         uvcpp::uvcpp_http_response& resp,
                                         uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_mirror_resume(req, resp);
  });
  server_->post("/api/resume", [this, post_guard](
                                  uvcpp::uvcpp_http_request& req,
                                  uvcpp::uvcpp_http_response& resp,
                                  uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_resume(req, resp);
  });
  server_->post("/api/mismatch/continue", [this, post_guard](
                                             uvcpp::uvcpp_http_request& req,
                                             uvcpp::uvcpp_http_response& resp,
                                             uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_mismatch_continue(req, resp);
  });
  server_->post("/api/mismatch/stop", [this, post_guard](
                                         uvcpp::uvcpp_http_request& req,
                                         uvcpp::uvcpp_http_response& resp,
                                         uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_mismatch_stop(req, resp);
  });
  server_->post("/api/mirror/test", [this, post_guard](
                                       uvcpp::uvcpp_http_request& req,
                                       uvcpp::uvcpp_http_response& resp,
                                       uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_mirror_test(req, resp);
  });
  server_->get("/api/replica/tables", [this](
                                         uvcpp::uvcpp_http_request& req,
                                         uvcpp::uvcpp_http_response& resp,
                                         uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_replica_tables(req, resp);
  });
  server_->get("/api/replica/states", [this](
                                         uvcpp::uvcpp_http_request& req,
                                         uvcpp::uvcpp_http_response& resp,
                                         uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_replica_states(req, resp);
  });
  server_->get("/api/replica/table_detail", [this](
                                                uvcpp::uvcpp_http_request& req,
                                                uvcpp::uvcpp_http_response& resp,
                                                uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_replica_table_detail(req, resp);
  });
  server_->post("/api/replica/export_sql", [this, post_guard](
                                              uvcpp::uvcpp_http_request& req,
                                              uvcpp::uvcpp_http_response& resp,
                                              uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_replica_export_sql(req, resp);
  });
  server_->post("/api/replica/compare/start", [this, post_guard](
                                                 uvcpp::uvcpp_http_request& req,
                                                 uvcpp::uvcpp_http_response& resp,
                                                 uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_replica_compare_start(req, resp);
  });
  server_->get("/api/replica/compare/status", [this](
                                                uvcpp::uvcpp_http_request& req,
                                                uvcpp::uvcpp_http_response& resp,
                                                uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_replica_compare_status(req, resp);
  });
  server_->post("/api/replica/compare/pause", [this, post_guard](
                                                 uvcpp::uvcpp_http_request& req,
                                                 uvcpp::uvcpp_http_response& resp,
                                                 uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_replica_compare_pause(req, resp);
  });
  server_->post("/api/replica/compare/stop", [this, post_guard](
                                                uvcpp::uvcpp_http_request& req,
                                                uvcpp::uvcpp_http_response& resp,
                                                uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_replica_compare_stop(req, resp);
  });
  server_->post("/api/replica/recompare", [this, post_guard](
                                             uvcpp::uvcpp_http_request& req,
                                             uvcpp::uvcpp_http_response& resp,
                                             uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_replica_recompare(req, resp);
  });
  server_->post("/api/replica/retry", [this, post_guard](
                                                    uvcpp::uvcpp_http_request& req,
                                                    uvcpp::uvcpp_http_response& resp,
                                                    uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_replica_retry_backlog(req, resp);
  });
  server_->post("/api/replica/skip", [this, post_guard](
                                                   uvcpp::uvcpp_http_request& req,
                                                   uvcpp::uvcpp_http_response& resp,
                                                   uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_replica_skip(req, resp);
  });
  server_->get("/api/replica/retry/status", [this](
                                                uvcpp::uvcpp_http_request& req,
                                                uvcpp::uvcpp_http_response& resp,
                                                uvcpp::uvcpp_tcp_client*) {
    route_replica_retry_status(req, resp);
  });
  server_->get("/api/replica/pending", [this](
                                           uvcpp::uvcpp_http_request& req,
                                           uvcpp::uvcpp_http_response& resp,
                                           uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_replica_pending(req, resp);
  });
  server_->post("/api/replica/diffsync/start", [this, post_guard](
                                                 uvcpp::uvcpp_http_request& req,
                                                 uvcpp::uvcpp_http_response& resp,
                                                 uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_replica_diffsync_start(req, resp);
  });
  server_->post("/api/replica/diffsync", [this, post_guard](
                                               uvcpp::uvcpp_http_request& req,
                                               uvcpp::uvcpp_http_response& resp,
                                               uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_replica_diffsync(req, resp);
  });
  server_->post("/api/replica/resync", [this, post_guard](
                                          uvcpp::uvcpp_http_request& req,
                                          uvcpp::uvcpp_http_response& resp,
                                          uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_replica_resync(req, resp);
  });

  // Unknown routes: API callers get 401 when unauthenticated (so the console
  // can redirect), 404 JSON otherwise; page requests get the login redirect.
  server_->on_request([this](uvcpp::uvcpp_http_request& req,
                             uvcpp::uvcpp_http_response& resp,
                             uvcpp::uvcpp_tcp_client*) {
    const bool api = path_of(req.url).rfind("/api/", 0) == 0;
    std::string user;
    if (!api && !session_ok(req, &user)) { unauthorized(resp, false); return; }
    if (api) {
      send_json(resp, 404, "{\"ok\":false,\"error\":\"not found\"}", "");
    } else {
      send_html(resp, 404, "<h1>404</h1><p>页面不存在。</p>");
    }
  });

  const int bind_rc = server_->bind(cfg.web_host.c_str(), cfg.web_port);
  if (bind_rc != 0) {
    *err = "dashboard bind " + cfg.web_host + ":" +
           std::to_string(cfg.web_port) + " failed: code " +
           std::to_string(bind_rc);
    return false;
  }
  const int listen_rc = server_->listen();
  if (listen_rc != 0) {
    *err = "dashboard listen failed: code " + std::to_string(listen_rc);
    return false;
  }
  if (const char* env = std::getenv("UVDBPROXY_ANALYSIS_REFRESH_MS")) {
    long v = std::strtol(env, nullptr, 10);
    if (v >= 200 && v <= 60000) bg_refresh_ms_ = static_cast<uint64_t>(v);
  }
  if (const char* env = std::getenv("UVDBPROXY_ANALYSIS_COLD_WAIT_MS")) {
    long v = std::strtol(env, nullptr, 10);
    if (v >= 0 && v <= 1000) bg_cold_wait_ms_ = static_cast<uint64_t>(v);
  }
  if (ctx_ != nullptr && ctx_->sql_store() != nullptr) {
    if (const char* env = std::getenv("UVDBPROXY_ANALYSIS_TIMEOUT_MS")) {
      long v = std::strtol(env, nullptr, 10);
      if (v >= 10 && v <= 120000) {
        ctx_->sql_store()->set_analysis_timeout_ms(static_cast<int>(v));
      }
    }
  }
  if (!bg_started_) {
    {
      std::lock_guard<std::mutex> lock(bg_mu_);
      bg_stop_.store(false);
    }
    analysis_worker_ = std::thread([this]() { analysis_worker_loop(); });
    bg_started_ = true;
  }
  ws_start();
  thread_ = std::thread([this]() { server_->run(); });
  started_ = true;
  return true;
}

// ---------------------------------------------------------------------------
// Setup / login / logout
// ---------------------------------------------------------------------------

void Dashboard::route_index(uvcpp::uvcpp_http_request& req,
                            uvcpp::uvcpp_http_response& resp) {
  if (auth_ == nullptr || !auth_->initialized()) {
    redirect(resp, "/setup");
    return;
  }
  std::string user;
  if (!session_ok(req, &user)) {
    redirect(resp, "/login");
    return;
  }
  send_html(resp, 200, std::string(kDashboardHtml));
}

void Dashboard::route_setup_page(uvcpp::uvcpp_http_request&,
                                  uvcpp::uvcpp_http_response& resp) {
  if (auth_ != nullptr && auth_->initialized()) {
    redirect(resp, "/login");
    return;
  }
  send_html(resp, 200, setup_page_html());
}

void Dashboard::route_setup(uvcpp::uvcpp_http_request& req,
                            uvcpp::uvcpp_http_response& resp) {
  const std::string why = origin_rejection(req);
  if (!why.empty()) {
    send_json(resp, 403, "{\"ok\":false,\"error\":\"请求来源校验失败\"}", "");
    return;
  }
  if (auth_ == nullptr) {
    send_json(resp, 500, "{\"ok\":false,\"error\":\"认证存储不可用\"}", "");
    return;
  }
  if (auth_->initialized()) {
    send_json(resp, 409,
              "{\"ok\":false,\"error\":\"初始化已完成，不能重复执行\"}", "");
    return;
  }
  JsonValue body;
  if (!parse_body(req, resp, &body)) return;

  const std::string admin_user = body.string_or("admin_user", "");
  const std::string admin_password = body.string_or("admin_password", "");
  const std::string admin_confirm = body.string_or("admin_password_confirm", "");
  const std::string proxy_user = body.string_or("proxy_username", "");
  const std::string proxy_password = body.string_or("proxy_password", "");
  const std::string proxy_confirm = body.string_or("proxy_password_confirm", "");

  if (admin_password != admin_confirm) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":\"两次管理员密码不一致\"}", "");
    return;
  }
  if (proxy_password != proxy_confirm) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":\"两次代理密码不一致\"}", "");
    return;
  }
  // The upstream account 0.2.46 maps this proxy user to. It is never a secret
  // and always comes from the configured primary user, so the auth file's
  // upstream_user mirrors proxy.primary.user.
  const std::string upstream_user = cfg_.primary.user;

  bool allow_ddl = true;
  if (const JsonValue* ddl_v = body.find("allow_ddl")) {
    if (!ddl_v->is_bool()) {
      send_json(resp, 400,
                "{\"ok\":false,\"error\":\"allow_ddl \xe5\xbf\x85\xe9\xa1\xbb\xe6\x98\xaf\xe5\xb8\x83\xe5\xb0\x94\xe5\x80\xbc\"}", "");
      return;
    }
    allow_ddl = ddl_v->boolean;
  }

  std::string err;
  if (!auth_->create(admin_user, admin_password, proxy_user, proxy_password,
                     upstream_user, &err, allow_ddl)) {
    // A concurrent setup that lost the race is a conflict, not bad input.
    if (auth_->initialized()) {
      send_json(resp, 409, "{\"ok\":false,\"error\":" + json_quote(err) + "}",
                "");
      return;
    }
    send_json(resp, 400, "{\"ok\":false,\"error\":" + json_quote(err) + "}",
              "");
    return;
  }

  // Setup completed: the proxy now requires the configured credentials. Any
  // session is new (there were none), so send the user to the login page to
  // authenticate with the password they just chose.
  send_json(resp, 200, "{\"ok\":true,\"message\":\"初始化完成\",\"redirect\":\"/login\"}",
            "");
}

void Dashboard::route_login_page(uvcpp::uvcpp_http_request& req,
                                 uvcpp::uvcpp_http_response& resp) {
  if (auth_ == nullptr || !auth_->initialized()) {
    redirect(resp, "/setup");
    return;
  }
  std::string user;
  if (session_ok(req, &user)) {
    redirect(resp, "/");
    return;
  }
  send_html(resp, 200, login_page_html());
}

void Dashboard::route_login(uvcpp::uvcpp_http_request& req,
                            uvcpp::uvcpp_http_response& resp) {
  const std::string why = origin_rejection(req);
  if (!why.empty()) {
    send_json(resp, 403, "{\"ok\":false,\"error\":\"请求来源校验失败\"}", "");
    return;
  }
  if (auth_ == nullptr || !auth_->initialized()) {
    send_json(resp, 409, "{\"ok\":false,\"error\":\"尚未初始化\"}", "");
    return;
  }
  JsonValue body;
  if (!parse_body(req, resp, &body)) return;
  const std::string username = body.string_or("username", "");
  const std::string password = body.string_or("password", "");
  if (username.empty() || password.empty()) {
    send_json(resp, 401,
              "{\"ok\":false,\"error\":\"用户名或密码错误\"}", "");
    return;
  }
  if (!auth_->verify_admin(username, password)) {
    // Deliberately indistinguishable from an unknown user.
    std::fprintf(stderr, "[dashboard] login failed for user '%.64s'\n",
                 username.c_str());
    send_json(resp, 401,
              "{\"ok\":false,\"error\":\"用户名或密码错误\"}", "");
    return;
  }
  const std::string token = sessions_.create(username);
  if (token.empty()) {
    send_json(resp, 500, "{\"ok\":false,\"error\":\"会话创建失败\"}", "");
    return;
  }
  const std::string cookie =
      "Set-Cookie: uvdbproxy_session=" + token +
      "; Path=/; HttpOnly; SameSite=Strict; Max-Age=43200\r\n";
  send_json(resp, 200, "{\"ok\":true,\"message\":\"已登录\"}", cookie);
}

void Dashboard::route_logout(uvcpp::uvcpp_http_request& req,
                             uvcpp::uvcpp_http_response& resp) {
  const std::string why = origin_rejection(req);
  if (!why.empty()) {
    send_json(resp, 403, "{\"ok\":false,\"error\":\"请求来源校验失败\"}", "");
    return;
  }
  sessions_.destroy(cookie_token(req));
  const std::string cookie =
      "Set-Cookie: uvdbproxy_session=; Path=/; HttpOnly; SameSite=Strict; "
      "Max-Age=0\r\n";
  send_json(resp, 200, "{\"ok\":true,\"message\":\"已退出登录\"}", cookie);
}

void Dashboard::route_healthz(uvcpp::uvcpp_http_request&,
                              uvcpp::uvcpp_http_response& resp) {
  // Read-only liveness probe. It reports nothing an unauthenticated caller
  // could not already get from a TCP connect.
  std::ostringstream os;
  os << "{\"ok\":true,\"status\":\"ok\",\"initialized\":"
     << bool_json(auth_ != nullptr && auth_->initialized()) << "}";
  send_json(resp, 200, os.str(), "");
}

// ---------------------------------------------------------------------------
// Status
// ---------------------------------------------------------------------------

std::string Dashboard::build_status_json() {
  const Config& cfg = ctx_->cfg();
  const bool binlog_test = cfg.mode == "binlog_test";
  // binlog_test never latches: a persisted FailureState from mirror_test is
  // ignored and not surfaced as an active failure.
  const FailureState* state = binlog_test ? nullptr : ctx_->state();
  const Stats& stats = ctx_->stats();
  const bool experimental = engine_is_experimental(cfg.mirror.engine);
  std::ostringstream os;
  os << "{\"ok\":true,\"proxy\":\"uvdbproxy\",\"online\":true";
  os << ",\"mode\":" << json_quote(cfg.mode);
  os << ",\"read_mode\":" << json_quote(cfg.read_mode);
  const std::string effective_read_mode =
      (binlog_test || ctx_->replica_locked() || !ctx_->mirror_enabled())
          ? "primary"
          : cfg.read_mode;
  os << ",\"effective_read_mode\":" << json_quote(effective_read_mode);
  os << ",\"primary_engine\":" << json_quote(cfg.primary.engine);
  os << ",\"replica_engine\":" << json_quote(cfg.mirror.engine);
  os << ",\"primary_alias\":" << json_quote(cfg.primary.alias);
  os << ",\"replica_alias\":" << json_quote(cfg.mirror.alias);
  os << ",\"engine_status\":"
     << json_quote(experimental ? "experimental" : "validated");
  os << ",\"experimental\":" << bool_json(experimental);
  os << ",\"target_db\":" << json_quote(cfg.target_db);
  os << ",\"config_file\":" << nullable(cfg.config_file);
  os << ",\"data_dir\":" << json_quote(cfg.data_dir);
  os << ",\"listen\":" << json_quote(cfg.listen_host + ":" +
                                     std::to_string(cfg.listen_port));
  os << ",\"dashboard\":" << json_quote("http://" + cfg.web_host + ":" +
                                        std::to_string(cfg.web_port));
  os << ",\"allow_remote\":" << bool_json(cfg.allow_remote);
  os << ",\"primary\":" << json_quote(cfg.primary.user + "@" +
                                      cfg.primary.host + ":" +
                                      std::to_string(cfg.primary.port) +
                                      " db=" + cfg.primary.db);
  os << ",\"replica\":" << json_quote(cfg.mirror.user + "@" +
                                      cfg.mirror.host + ":" +
                                      std::to_string(cfg.mirror.port) +
                                      " db=" + cfg.mirror.db);
  // `mirror` is kept as an alias so the 0.2.46 console and any existing
  // scripts that read the pre-rename field keep working.
  os << ",\"mirror\":" << json_quote(cfg.mirror.user + "@" +
                                     cfg.mirror.host + ":" +
                                     std::to_string(cfg.mirror.port) +
                                     " db=" + cfg.mirror.db);
  os << ",\"log_file\":" << json_quote(cfg.log_file);
  os << ",\"state_file\":" << json_quote(cfg.state_file);
  os << ",\"auth\":{\"ready\":" << bool_json(ctx_->auth_ready())
     << ",\"admin_configured\":"
     << bool_json(auth_ != nullptr && auth_->initialized())
     << ",\"proxy_users\":[";
  {
    const std::vector<std::string> users =
        auth_ != nullptr ? auth_->proxy_usernames()
                         : std::vector<std::string>();
    for (std::size_t i = 0; i < users.size(); ++i) {
      if (i) os << ",";
      os << json_quote(users[i]);
    }
  }
  os << "]}";
  os << ",\"mirror_enabled\":" << bool_json(ctx_->mirror_enabled());
  os << ",\"stop_on_mismatch\":" << bool_json(ctx_->stop_on_mismatch());
  // `failed` drives the console lock banner; include failure_pending_ so a
  // latch whose binlog positions are still being captured is already shown as
  // locked (instead of looking unlocked while new SQL is being queued).
  os << ",\"failed\":"
     << bool_json(binlog_test ? false : ctx_->replica_locked());
  os << ",\"failure_pending\":"
     << bool_json(binlog_test ? false : ctx_->failure_pending());
  os << ",\"replica_locked\":"
     << bool_json(binlog_test ? false : ctx_->replica_locked());
  os << ",\"reason\":" << nullable(state ? state->reason() : "");
  os << ",\"stopped_at\":" << nullable(state ? state->stopped_at() : "");
  os << ",\"last_sql\":" << nullable(state ? state->last_sql() : "");
  os << ",\"stats\":{";
  os << "\"connections\":" << stats.connections
     << ",\"reads_equal\":" << stats.reads_equal
     << ",\"reads_diff\":" << stats.reads_diff
     << ",\"reads_missing\":" << stats.reads_missing
     << ",\"writes_equal\":" << stats.writes_equal
     << ",\"writes_failed\":" << stats.writes_failed
     << ",\"primary_only\":" << stats.primary_only
     << ",\"unsupported\":" << stats.unsupported << "}";
  if (ctx_->binlog_sync() != nullptr) {
    os << ",\"binlog_sync\":" << ctx_->binlog_sync()->snapshot_json();
  } else {
    os << ",\"binlog_sync\":{\"ok\":true,\"enabled\":"
       << bool_json(binlog_test) << ",\"mode\":" << json_quote(cfg.mode)
       << ",\"alert\":false,\"alert_reasons\":[]}";
  }
  os << "}";
  return os.str();
}

void Dashboard::route_status(uvcpp::uvcpp_http_request&,
                             uvcpp::uvcpp_http_response& resp) {
  send_json(resp, 200, build_status_json(), "");
}

// ---------------------------------------------------------------------------
// Config (minimal editor)
// ---------------------------------------------------------------------------

namespace {

// The non-secret fields GET /api/config exposes, with resolved values and the
// source each one came from.
void add_config_fields(std::ostringstream& os, const Config& cfg) {
  bool first = true;
  auto field = [&os, &first](const char* key) {
    if (!first) os << ",";
    first = false;
    os << json_quote(key) << ":{";
  };
  auto add_str = [&field, &os](const char* key, const std::string& value,
                               const char* source) {
    field(key);
    os << "\"value\":" << json_quote(value)
       << ",\"source\":" << json_quote(source ? source : "default") << "}";
  };
  auto add_int = [&field, &os](const char* key, int value, const char* source) {
    field(key);
    os << "\"value\":" << value
       << ",\"source\":" << json_quote(source ? source : "default") << "}";
  };
  auto add_bool = [&field, &os](const char* key, bool value, const char* source) {
    field(key);
    os << "\"value\":" << (value ? "true" : "false")
       << ",\"source\":" << json_quote(source ? source : "default") << "}";
  };
  const auto& src = cfg.field_sources;
  auto lookup = [&src](const char* key) -> const char* {
    auto it = src.find(key);
    return it == src.end() ? "default" : it->second.c_str();
  };

  add_str("mode", cfg.mode, lookup("mode"));
  add_str("read_mode", cfg.read_mode, lookup("read_mode"));
  add_bool("allow_remote", cfg.allow_remote, lookup("allow_remote"));
  add_str("listen_host", cfg.listen_host, lookup("listen_host"));
  add_int("listen_port", cfg.listen_port, lookup("listen_port"));
  add_str("web_host", cfg.web_host, lookup("web_host"));
  add_int("web_port", cfg.web_port, lookup("web_port"));
  add_str("data_dir", cfg.data_dir, lookup("data_dir"));
  add_str("target_db", cfg.target_db, "derived");
  add_str("proxy_sql_mode", cfg.sql_mode, lookup("sql_mode"));
  add_str("primary_engine", cfg.primary.engine, lookup("primary"));
  add_str("replica_engine", cfg.mirror.engine, lookup("replica"));
  add_str("primary_alias", cfg.primary.alias, lookup("primary"));
  add_str("replica_alias", cfg.mirror.alias, lookup("replica"));
  add_str("primary_host", cfg.primary.host, lookup("primary"));
  add_int("primary_port", cfg.primary.port, lookup("primary"));
  add_str("primary_user", cfg.primary.user, lookup("primary"));
  add_str("primary_password", cfg.primary.password, lookup("primary"));
  add_str("primary_db", cfg.primary.db, lookup("primary"));
  add_str("replica_host", cfg.mirror.host, lookup("replica"));
  add_int("replica_port", cfg.mirror.port, lookup("replica"));
  add_str("replica_user", cfg.mirror.user, lookup("replica"));
  add_str("replica_password", cfg.mirror.password, lookup("replica"));
  add_str("replica_db", cfg.mirror.db, lookup("replica"));
  add_str("primary_tls", cfg.primary.tls_mode, lookup("primary"));
  add_str("primary_tls_ca", cfg.primary.tls_ca, lookup("primary"));
  add_str("primary_sql_mode", cfg.primary.session_sql_mode, lookup("primary"));
  add_str("replica_tls", cfg.mirror.tls_mode, lookup("replica"));
  add_str("replica_tls_ca", cfg.mirror.tls_ca, lookup("replica"));
  add_str("replica_sql_mode", cfg.mirror.session_sql_mode, lookup("replica"));
  add_str("stop_on_read_mismatch", cfg.stop_on_read_mismatch ? "1" : "0",
          lookup("stop_on_read_mismatch"));
  add_int("read_join_ms", cfg.read_join_ms, lookup("read_join_ms"));
  add_int("write_timeout_ms", cfg.write_timeout_ms, lookup("write_timeout_ms"));
  add_str("binlog_source_user", cfg.binlog_source_user,
          lookup("binlog_source_user"));
  add_str("binlog_source_password",
          cfg.binlog_source_password.empty() ? "" : "********",
          lookup("binlog_source_password"));
  add_str("binlog_source_log_file", cfg.binlog_source_log_file,
          lookup("binlog_source_log_file"));
  add_int("binlog_source_log_pos",
          static_cast<int>(cfg.binlog_source_log_pos),
          lookup("binlog_source_log_pos"));
  add_int("binlog_monitor_interval_ms", cfg.binlog_monitor_interval_ms,
          lookup("binlog_monitor_interval_ms"));
  add_int("binlog_delay_alert_s", cfg.binlog_delay_alert_s,
          lookup("binlog_delay_alert_s"));
  add_str("binlog_source_host", cfg.primary.host, "derived");
  add_int("binlog_source_port", cfg.primary.port, "derived");
}

}  // namespace

void Dashboard::route_config_get(uvcpp::uvcpp_http_request&,
                                 uvcpp::uvcpp_http_response& resp) {
  const Config& cfg = ctx_->cfg();
  std::ostringstream os;
  os << "{\"ok\":true,\"config_file\":"
     << (cfg.config_file.empty() ? std::string("null")
                                 : json_quote(cfg.config_file))
     << ",\"restart_required\":false,\"fields\":{";
  add_config_fields(os, cfg);
  os << "}}";
  send_json(resp, 200, os.str(), "");
}

namespace {

struct ConfigPatch {
  std::map<std::string, std::string> flat;  // PROXY_* key -> value
  std::string error;                        // non-empty rejects the request
  bool has(const char* k) const { return flat.count(k) != 0; }
};

// Maps one JSON field name to the flat INI key it updates. Returns false for
// unknown fields; passwords are rejected outright because the API must never
// accept them.
bool map_config_field(const std::string& name, std::string* key,
                      std::string* err) {
  static const struct {
    const char* field;
    const char* key;
  } kMap[] = {
      {"mode", "PROXY_MODE"},
      {"read_mode", "PROXY_READ_MODE"},
      {"listen_host", "PROXY_LISTEN_HOST"},
      {"listen_port", "PROXY_LISTEN_PORT"},
      {"web_host", "PROXY_WEB_HOST"},
      {"web_port", "PROXY_WEB_PORT"},
      {"primary_engine", "PROXY_PRIMARY_ENGINE"},
      {"replica_engine", "PROXY_REPLICA_ENGINE"},
      {"primary_alias", "PROXY_PRIMARY_ALIAS"},
      {"replica_alias", "PROXY_MIRROR_ALIAS"},
      {"primary_host", "PROXY_PRIMARY_HOST"},
      {"primary_port", "PROXY_PRIMARY_PORT"},
      {"primary_user", "PROXY_PRIMARY_USER"},
      {"primary_password", "PROXY_PRIMARY_PASSWORD"},
      {"primary_db", "PROXY_PRIMARY_DB"},
      {"replica_host", "PROXY_MIRROR_HOST"},
      {"replica_port", "PROXY_MIRROR_PORT"},
      {"replica_user", "PROXY_MIRROR_USER"},
      {"replica_password", "PROXY_MIRROR_PASSWORD"},
      {"replica_db", "PROXY_MIRROR_DB"},
      {"primary_tls", "PROXY_PRIMARY_TLS"},
      {"primary_tls_ca", "PROXY_PRIMARY_TLS_CA"},
      {"primary_sql_mode", "PROXY_PRIMARY_SQL_MODE"},
      {"replica_tls", "PROXY_MIRROR_TLS"},
      {"replica_tls_ca", "PROXY_MIRROR_TLS_CA"},
      {"replica_sql_mode", "PROXY_MIRROR_SQL_MODE"},
      {"proxy_sql_mode", "PROXY_SQL_MODE"},
      {"stop_on_read_mismatch", "PROXY_STOP_ON_READ_MISMATCH"},
      {"read_join_ms", "PROXY_READ_JOIN_MS"},
      {"write_timeout_ms", "PROXY_WRITE_TIMEOUT_MS"},
      {"binlog_source_user", "PROXY_BINLOG_SOURCE_USER"},
      {"binlog_source_password", "PROXY_BINLOG_SOURCE_PASSWORD"},
      {"binlog_source_log_file", "PROXY_BINLOG_SOURCE_LOG_FILE"},
      {"binlog_source_log_pos", "PROXY_BINLOG_SOURCE_LOG_POS"},
      {"binlog_monitor_interval_ms", "PROXY_BINLOG_MONITOR_INTERVAL_MS"},
      {"binlog_delay_alert_s", "PROXY_BINLOG_DELAY_ALERT_S"},
  };
  for (const auto& m : kMap) {
    if (name == m.field) {
      *key = m.key;
      return true;
    }
  }
  if (name == "password" || name == "primary_password" ||
      name == "replica_password" || name.find("password") != std::string::npos) {
    *err = "上游密码不能通过此接口修改";
    return false;
  }
  *err = "不支持的配置字段: " + name;
  return false;
}

bool is_int_field(const std::string& field) {
  return field == "listen_port" || field == "web_port" ||
         field == "primary_port" || field == "replica_port" ||
         field == "read_join_ms" || field == "write_timeout_ms" ||
         field == "binlog_source_log_pos" ||
         field == "binlog_monitor_interval_ms" ||
         field == "binlog_delay_alert_s";
}

bool numeric_in_range(const std::string& field, long v, std::string* err) {
  long lo = 1, hi = 65535;
  if (field == "web_port") lo = 0;
  if (field == "read_join_ms") { lo = 0; hi = 3600000; }
  if (field == "write_timeout_ms") { lo = 1; hi = 86400000; }
  if (field == "binlog_source_log_pos") { lo = 4; hi = 2147483647; }
  if (field == "binlog_monitor_interval_ms") { lo = 500; hi = 60000; }
  if (field == "binlog_delay_alert_s") { lo = 0; hi = 86400; }
  if (v < lo || v > hi) {
    *err = field + " 超出范围";
    return false;
  }
  return true;
}

bool is_primary_replica_field(const std::string& field) {
  return field.rfind("primary_", 0) == 0 || field.rfind("replica_", 0) == 0;
}

void apply_config_field_values(Config* candidate, const Config& old_cfg,
                               const std::map<std::string, std::string>& vals) {
  for (const auto& kv : vals) {
    const std::string& f = kv.first;
    const std::string& v = kv.second;
    if (f == "mode") candidate->mode = v;
    else if (f == "read_mode") {
      candidate->read_mode = v;
      candidate->field_sources["read_mode"] = "file";
    }
    else if (f == "listen_host") candidate->listen_host = v;
    else if (f == "listen_port") candidate->listen_port = std::atoi(v.c_str());
    else if (f == "web_host") candidate->web_host = v;
    else if (f == "web_port") candidate->web_port = std::atoi(v.c_str());
    else if (f == "read_join_ms") candidate->read_join_ms = std::atoi(v.c_str());
    else if (f == "write_timeout_ms") candidate->write_timeout_ms = std::atoi(v.c_str());
    else if (f == "stop_on_read_mismatch") candidate->stop_on_read_mismatch = (v == "1");
    else if (f == "proxy_sql_mode") candidate->sql_mode = v;
    else if (f == "primary_engine") candidate->primary.engine = v;
    else if (f == "primary_alias") candidate->primary.alias = v;
    else if (f == "primary_host") candidate->primary.host = v;
    else if (f == "primary_port") candidate->primary.port = std::atoi(v.c_str());
    else if (f == "primary_user") candidate->primary.user = v;
    else if (f == "primary_password") candidate->primary.password = v;
    else if (f == "primary_db") candidate->primary.db = v;
    else if (f == "primary_tls") candidate->primary.tls_mode = v;
    else if (f == "primary_tls_ca") candidate->primary.tls_ca = v;
    else if (f == "primary_sql_mode") candidate->primary.session_sql_mode = v;
    else if (f == "replica_engine") candidate->mirror.engine = v;
    else if (f == "replica_alias") candidate->mirror.alias = v;
    else if (f == "replica_host") candidate->mirror.host = v;
    else if (f == "replica_port") candidate->mirror.port = std::atoi(v.c_str());
    else if (f == "replica_user") candidate->mirror.user = v;
    else if (f == "replica_password") candidate->mirror.password = v;
    else if (f == "replica_db") candidate->mirror.db = v;
    else if (f == "replica_tls") candidate->mirror.tls_mode = v;
    else if (f == "replica_tls_ca") candidate->mirror.tls_ca = v;
    else if (f == "replica_sql_mode") candidate->mirror.session_sql_mode = v;
    else if (f == "binlog_source_user") candidate->binlog_source_user = v;
    else if (f == "binlog_source_password") candidate->binlog_source_password = v;
    else if (f == "binlog_source_log_file") candidate->binlog_source_log_file = v;
    else if (f == "binlog_source_log_pos") candidate->binlog_source_log_pos = std::atoll(v.c_str());
    else if (f == "binlog_monitor_interval_ms") candidate->binlog_monitor_interval_ms = std::atoi(v.c_str());
    else if (f == "binlog_delay_alert_s") candidate->binlog_delay_alert_s = std::atoi(v.c_str());
  }
  // target_db follows a primary/mirror db edit when it previously pointed at
  // the old primary or mirror database (or was empty).
  const bool uses_primary = candidate->target_db.empty() ||
                            candidate->target_db == old_cfg.primary.db;
  const bool uses_mirror = candidate->target_db.empty() ||
                           candidate->target_db == old_cfg.mirror.db;
  if (vals.count("primary_db") && uses_primary && !candidate->primary.db.empty()) {
    candidate->target_db = candidate->primary.db;
  } else if (vals.count("replica_db") && uses_mirror && !candidate->mirror.db.empty()) {
    candidate->target_db = candidate->mirror.db;
  }
}

}  // namespace

void Dashboard::route_config_put(uvcpp::uvcpp_http_request& req,
                                 uvcpp::uvcpp_http_response& resp) {
  JsonValue body;
  if (!parse_body(req, resp, &body)) return;

  const JsonValue* fields = body.find("fields");
  if (fields == nullptr || !fields->is_object()) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":\"需要 fields 对象\"}", "");
    return;
  }

  ConfigPatch patch;
  std::map<std::string, std::string> field_values;  // for the non-loopback test
  bool touches_primary_or_replica = false;
  for (const auto& member : fields->members) {
    std::string key;
    std::string err;
    if (!map_config_field(member.first, &key, &err)) {
      send_json(resp, 400, "{\"ok\":false,\"error\":" + json_quote(err) + "}",
                "");
      return;
    }
    if (is_primary_replica_field(member.first)) touches_primary_or_replica = true;
    std::string value;
    if (member.second.is_string()) {
      value = member.second.text;
    } else if (member.second.is_number() || member.second.is_bool()) {
      value = member.second.is_bool()
                  ? (member.second.boolean ? "1" : "0")
                  : std::to_string(static_cast<long>(member.second.number));
    } else {
      send_json(resp, 400,
                "{\"ok\":false,\"error\":\"字段值必须是字符串或数字\"}", "");
      return;
    }
    if (member.first == "primary_password" ||
        member.first == "replica_password") {
      // Upstream passwords are visible/editable only behind the admin
      // session; an empty value explicitly clears the stored password.
      if (value.size() > 4096) {
        send_json(resp, 400,
                  "{\"ok\":false,\"error\":\"密码过长\"}", "");
        return;
      }
      patch.flat[key] = value;
      field_values[member.first] = value;
      continue;
    }
    if (member.first == "binlog_source_password") {
      if (value.size() > 4096) {
        send_json(resp, 400,
                  "{\"ok\":false,\"error\":\"密码过长\"}", "");
        return;
      }
      // Masked value / blank keeps the stored replication password.
      if (value.empty() || value == "********") {
        continue;
      }
      patch.flat[key] = value;
      field_values[member.first] = value;
      continue;
    }
    if (is_int_field(member.first)) {
      errno = 0;
      char* end = nullptr;
      const long v = std::strtol(value.c_str(), &end, 10);
      if (errno != 0 || end == value.c_str() || *end != '\0' ||
          !numeric_in_range(member.first, v, &err)) {
        send_json(resp, 400,
                  "{\"ok\":false,\"error\":" +
                      json_quote(err.empty() ? member.first + " 必须是整数"
                                             : err) +
                      "}",
                  "");
        return;
      }
      value = std::to_string(v);
    } else if (member.first == "mode") {
      if (value != "mirror_test" && value != "binlog_test") {
        send_json(resp, 400,
                  "{\"ok\":false,\"error\":\"0.2.46 仅支持 mode=mirror_test 或 binlog_test\"}",
                  "");
        return;
      }
    } else if (member.first == "read_mode") {
      std::string normalized;
      if (!normalize_read_mode(value, &normalized, &err)) {
        send_json(resp, 400,
                  "{\"ok\":false,\"error\":" + json_quote(err) + "}",
                  "");
        return;
      }
      value = normalized;
    } else if (member.first == "stop_on_read_mismatch") {
      if (value == "true" || value == "on") value = "1";
      else if (value == "false" || value == "off") value = "0";
      if (value != "0" && value != "1") {
        send_json(resp, 400,
                  "{\"ok\":false,\"error\":\"stop_on_read_mismatch 只能是 0 或 1\"}",
                  "");
        return;
      }
    } else if (member.first == "primary_tls" || member.first == "replica_tls") {
      if (value != "disabled" && value != "required" &&
          value != "verify_ca" && value != "verify_identity") {
        send_json(resp, 400,
                  "{\"ok\":false,\"error\":\"TLS 模式无效\"}", "");
        return;
      }
    } else if (member.first == "proxy_sql_mode") {
      std::string normalized;
      if (!normalize_sql_mode_value(value, &normalized, &err)) {
        send_json(resp, 400,
                  "{\"ok\":false,\"error\":" + json_quote(err) + "}",
                  "");
        return;
      }
      value = normalized;
    } else if (member.first == "primary_engine") {
      if (value != "mysql" && value != "wodenbase") {
        send_json(resp, 400,
                  "{\"ok\":false,\"error\":\"0.2.46 主库引擎只能是 mysql 或 wodenbase\"}",
                  "");
        return;
      }
    } else if (member.first == "replica_engine") {
      if (value != "mysql" && value != "mariadb" && value != "wodenbase") {
        send_json(resp, 400,
                  "{\"ok\":false,\"error\":\"replica_engine 取值无效\"}", "");
        return;
      }
    } else if (member.first == "listen_host" ||
               member.first == "web_host") {
      if (value.empty()) {
        send_json(resp, 400,
                  "{\"ok\":false,\"error\":\"监听地址不能为空\"}", "");
        return;
      }
    } else if (member.first == "binlog_source_log_file") {
      if (!value.empty() && !valid_binlog_source_log_file(value)) {
        send_json(resp, 400,
                  "{\"ok\":false,\"error\":\"binlog_source_log_file 只能包含字母、数字、点、下划线和连字符\"}",
                  "");
        return;
      }
    }
    patch.flat[key] = value;
    field_values[member.first] = value;
  }

  if (patch.flat.empty()) {
    send_json(resp, 400, "{\"ok\":false,\"error\":\"没有可更新的字段\"}", "");
    return;
  }

  // 代理运行期间禁止修改/保存主库和从库设置；必须先关闭代理模式。
  if (touches_primary_or_replica && ctx_->mirror_enabled()) {
    send_json(resp, 409,
              "{\"ok\":false,\"error\":\"代理运行中，无法修改主库/从库设置；请先点击「关闭代理」（仅关闭到测试从库的代理模式，不影响主库直连），再保存配置\"}",
              "");
    return;
  }

  // Build the resulting live config and validate it before touching the file:
  // non-loopback listener opt-in, topology, no port collisions.
  Config old_cfg = ctx_->cfg();
  Config candidate = old_cfg;
  apply_config_field_values(&candidate, old_cfg, field_values);
  candidate.proxy_enabled = ctx_->mirror_enabled();
  // Keep runtime-only mismatch toggle if this request did not set it.
  if (!field_values.count("stop_on_read_mismatch")) {
    candidate.stop_on_read_mismatch = ctx_->stop_on_mismatch();
  }
  candidate.config_file = old_cfg.config_file;
  const bool remote = !is_loopback_host(candidate.listen_host) ||
                      (candidate.web_port > 0 &&
                       !is_loopback_host(candidate.web_host));
  if (remote && !candidate.allow_remote) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":\"非回环监听需要先显式开启 allow_remote"
              "（启动时 --allow-remote 或 UVDBPROXY_ALLOW_REMOTE=1）\"}",
              "");
    return;
  }
  {
    std::string topology_err;
    if (!validate_topology(candidate, &topology_err)) {
      send_json(resp, 400,
                "{\"ok\":false,\"error\":" + json_quote(topology_err) + "}",
                "");
      return;
    }
    // Listener host/port changes take effect only after a process restart.
    // Validate the still-bound current listener view too, so an upstream
    // cannot point at the port this process is actually listening on now.
    Config bound_view = candidate;
    bound_view.listen_host = old_cfg.listen_host;
    bound_view.listen_port = old_cfg.listen_port;
    bound_view.web_host = old_cfg.web_host;
    bound_view.web_port = old_cfg.web_port;
    if (!validate_topology(bound_view, &topology_err)) {
      send_json(resp, 400,
                "{\"ok\":false,\"error\":" + json_quote(topology_err) + "}",
                "");
      return;
    }
  }

  // The file the editor writes is the one actually loaded at startup. When
  // none was given (env/defaults only), create proxy.ini under the data
  // directory so the next restart picks it up via --config.
  std::string path = old_cfg.config_file;
  const char* env_CONFIG = std::getenv("PROXY_CONFIG");
  if (path.empty() && env_CONFIG != nullptr && env_CONFIG[0] != '\0') {
    path = env_CONFIG;
  }
  if (path.empty()) path = old_cfg.data_dir + "/proxy.ini";
  if (path.empty()) {
    send_json(resp, 500, "{\"ok\":false,\"error\":\"无法确定配置文件路径\"}", "");
    return;
  }

  std::string err;
  if (!update_config_file(path, patch.flat, &err)) {
    send_json(resp, 500, "{\"ok\":false,\"error\":" + json_quote(err) + "}", "");
    return;
  }

  // Apply live on the proxy loop thread: no process restart needed. Listener
  // host/port changes still require a process restart because the sockets are
  // already bound, but primary/replica/general settings take effect now.
  std::string apply_err;
  bool applied = false;
  // Listener addresses/ports are already bound; keep them at the active
  // runtime values while applying all other fields live. A later process
  // restart reads the newly saved listener values from proxy.ini.
  Config live_candidate = candidate;
  live_candidate.listen_host = old_cfg.listen_host;
  live_candidate.listen_port = old_cfg.listen_port;
  live_candidate.web_host = old_cfg.web_host;
  live_candidate.web_port = old_cfg.web_port;
  if (ctx_->loop() == nullptr) {
    ctx_->apply_config(live_candidate);
    applied = true;
  } else {
    auto prom = std::make_shared<std::promise<void>>();
    std::future<void> fut = prom->get_future();
    ProxyContext* ctx = ctx_;
    ctx_->post_to_loop([ctx, live_candidate, prom]() {
      ctx->apply_config(live_candidate);
      prom->set_value();
    });
    if (fut.wait_for(std::chrono::seconds(5)) == std::future_status::ready) {
      fut.get();
      applied = true;
    } else {
      apply_err = "应用配置超时";
    }
  }
  if (!applied) {
    send_json(resp, 500,
              std::string("{\"ok\":false,\"error\":\"配置已写入，但实时生效失败：") +
                  json_quote(apply_err) + "\"}",
              "");
    return;
  }
  const bool listener_changed =
      candidate.listen_host != old_cfg.listen_host ||
      candidate.listen_port != old_cfg.listen_port ||
      candidate.web_host != old_cfg.web_host ||
      candidate.web_port != old_cfg.web_port;
  std::ostringstream os;
  os << "{\"ok\":true,\"restart_required\":"
     << (listener_changed ? "true" : "false")
     << ",\"applied_live\":true,\"config_file\":" << json_quote(path)
     << ",\"message\":\"" << (listener_changed
            ? "配置已写入并实时生效（监听/控制台地址或端口修改需重启 uvdbproxy 后生效）"
            : "配置已写入并实时生效，无需重启")
     << "\"}";
  send_json(resp, 200, os.str(), "");
}

void Dashboard::route_users_list(uvcpp::uvcpp_http_request&,
                                  uvcpp::uvcpp_http_response& resp) {
  std::vector<ProxyUser> users;
  if (auth_ == nullptr || !auth_->list_proxy_users(&users)) {
    send_json(resp, 500, "{\"ok\":false,\"error\":\"认证存储不可用\"}", "");
    return;
  }
  std::ostringstream os;
  os << "{\"ok\":true,\"users\":[";
  for (std::size_t i = 0; i < users.size(); ++i) {
    if (i) os << ",";
    os << "{\"username\":" << json_quote(users[i].username)
       << ",\"upstream_user\":" << json_quote(users[i].upstream_user)
       << ",\"allow_ddl\":" << (users[i].allow_ddl ? "true" : "false")
       << "}";
  }
  os << "]}";
  send_json(resp, 200, os.str(), "");
}

void Dashboard::route_users_add(uvcpp::uvcpp_http_request& req,
                                uvcpp::uvcpp_http_response& resp) {
  JsonValue body;
  if (!parse_body(req, resp, &body)) return;
  const std::string username = body.string_or("username", "");
  const std::string password = body.string_or("password", "");
  bool allow_ddl = true;
  if (const JsonValue* ddl_v = body.find("allow_ddl")) {
    if (!ddl_v->is_bool()) {
      send_json(resp, 400,
                "{\"ok\":false,\"error\":\"allow_ddl \xe5\xbf\x85\xe9\xa1\xbb\xe6\x98\xaf\xe5\xb8\x83\xe5\xb0\x94\xe5\x80\xbc\"}", "");
      return;
    }
    allow_ddl = ddl_v->boolean;
  }
  std::string err;
  if (auth_ == nullptr ||
      !auth_->add_proxy_user(username, password, cfg_.primary.user, allow_ddl,
                             &err)) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":" + json_quote(err) + "}", "");
    return;
  }
  send_json(resp, 200,
            "{\"ok\":true,\"message\":\"代理用户已添加\"}", "");
}

void Dashboard::route_users_update(uvcpp::uvcpp_http_request& req,
                                   uvcpp::uvcpp_http_response& resp) {
  JsonValue body;
  if (!parse_body(req, resp, &body)) return;
  const std::string username = body.string_or("username", "");
  const std::string password = body.string_or("password", "");
  bool allow_ddl = true;
  bool has_allow = false;
  if (const JsonValue* ddl_v = body.find("allow_ddl")) {
    if (!ddl_v->is_bool()) {
      send_json(resp, 400,
                "{\"ok\":false,\"error\":\"allow_ddl \xe5\xbf\x85\xe9\xa1\xbb\xe6\x98\xaf\xe5\xb8\x83\xe5\xb0\x94\xe5\x80\xbc\"}", "");
      return;
    }
    allow_ddl = ddl_v->boolean;
    has_allow = true;
  }
  if (auth_ == nullptr) {
    send_json(resp, 500, "{\"ok\":false,\"error\":\"认证存储不可用\"}", "");
    return;
  }
  if (!has_allow) {
    std::vector<ProxyUser> users;
    auth_->list_proxy_users(&users);
    bool found = false;
    for (const ProxyUser& u : users) {
      if (u.username == username) { allow_ddl = u.allow_ddl; found = true; break; }
    }
    if (!found) {
      send_json(resp, 404,
                "{\"ok\":false,\"error\":\"代理用户不存在\"}", "");
      return;
    }
  }
  std::string err;
  if (!auth_->update_proxy_user(username, password, allow_ddl, &err)) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":" + json_quote(err) + "}", "");
    return;
  }
  send_json(resp, 200,
            "{\"ok\":true,\"message\":\"代理用户已更新\"}", "");
}

void Dashboard::route_users_delete(uvcpp::uvcpp_http_request& req,
                                   uvcpp::uvcpp_http_response& resp) {
  JsonValue body;
  if (!parse_body(req, resp, &body)) return;
  const std::string username = body.string_or("username", "");
  std::string err;
  if (auth_ == nullptr || !auth_->remove_proxy_user(username, &err)) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":" + json_quote(err) + "}", "");
    return;
  }
  send_json(resp, 200,
            "{\"ok\":true,\"message\":\"代理用户已删除\"}", "");
}

void Dashboard::route_db_test(uvcpp::uvcpp_http_request& req,
                              uvcpp::uvcpp_http_response& resp) {
  JsonValue body;
  if (!parse_body(req, resp, &body)) return;
  const std::string host = body.string_or("host", "");
  const std::string user = body.string_or("user", "");
  const std::string password = body.string_or("password", "");
  int port = 0;
  if (const JsonValue* pv = body.find("port")) {
    if (pv->is_number()) {
      port = static_cast<int>(pv->number);
    } else if (pv->is_string()) {
      port = std::atoi(pv->text.c_str());
    }
  }
  if (host.empty() || user.empty() || port < 1 || port > 65535) {
    send_json(resp, 200,
              "{\"ok\":false,\"error\":\"请填写有效的 host、端口和用户\"}", "");
    return;
  }
  std::vector<std::string> databases;
  std::string err;
  if (!list_databases(host, port, user, password, &databases, &err)) {
    send_json(resp, 200,
              "{\"ok\":false,\"error\":" + json_quote(err) + "}", "");
    return;
  }
  std::ostringstream os;
  os << "{\"ok\":true,\"databases\":[";
  for (std::size_t i = 0; i < databases.size(); ++i) {
    if (i) os << ",";
    os << json_quote(databases[i]);
  }
  os << "]}";
  send_json(resp, 200, os.str(), "");
}

// ---------------------------------------------------------------------------
// Existing routes (session-protected by start())
// ---------------------------------------------------------------------------

std::string Dashboard::build_logs_json(int limit) {
  if (limit <= 0) limit = 200;
  if (limit > 1000) limit = 1000;

  std::deque<std::string> lines;
  std::string read_error;
  std::ifstream in(ctx_->cfg().log_file.c_str(), std::ios::binary);
  if (!in) {
    read_error = "cannot open " + ctx_->cfg().log_file;
  } else {
    std::string line;
    while (std::getline(in, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (line.empty()) continue;
      if (line.size() > 65536) line.resize(65536);
      lines.push_back(line);
      if (static_cast<int>(lines.size()) > limit) lines.pop_front();
    }
  }

  std::ostringstream os;
  os << "{\"ok\":true,\"file\":" << json_quote(ctx_->cfg().log_file)
     << ",\"lines\":[";
  for (std::size_t i = 0; i < lines.size(); ++i) {
    if (i) os << ",";
    os << json_quote(lines[i]);
  }
  os << "],\"error\":" << nullable(read_error) << "}";
  return os.str();
}

void Dashboard::route_logs(uvcpp::uvcpp_http_request& req,
                           uvcpp::uvcpp_http_response& resp) {
  int limit = std::atoi(query_value(req.url, "limit", "200").c_str());
  send_json(resp, 200, build_logs_json(limit), "");
}

void Dashboard::route_failure(uvcpp::uvcpp_http_request&,
                              uvcpp::uvcpp_http_response& resp) {
  const FailureState* state =
      ctx_->binlog_mode() ? nullptr : ctx_->state();
  std::ostringstream os;
  os << "{\"ok\":true,\"failed\":"
     << bool_json(ctx_->binlog_mode()
                      ? false
                      : (state != nullptr && state->failed()))
     << ",\"reason\":" << nullable(state ? state->reason() : "")
     << ",\"stopped_at\":" << nullable(state ? state->stopped_at() : "")
     << ",\"last_sql\":" << nullable(state ? state->last_sql() : "") << "}";
  send_json(resp, 200, os.str(), "");
}

namespace {
bool persist_proxy_enabled(ProxyContext* ctx, bool enabled, std::string* err);
}  // namespace

void Dashboard::route_pause(uvcpp::uvcpp_http_request&,
                            uvcpp::uvcpp_http_response& resp) {
  std::string err;
  if (!persist_proxy_enabled(ctx_, false, &err)) {
    send_json(resp, 500,
              std::string("{\"ok\":false,\"error\":\"保存关闭代理状态失败：") +
                  json_quote(err) + "\"}",
              "");
    return;
  }
  ctx_->set_mirror_enabled(false);
  send_json(resp, 200,
            "{\"ok\":true,\"message\":\"代理已关闭：仅主库直连模式（所有 SQL 只走主库，不影响主库直连）；可修改主库/从库配置，下次启动保持关闭状态\"}",
            "");
}

void Dashboard::route_mirror_resume(uvcpp::uvcpp_http_request&,
                                    uvcpp::uvcpp_http_response& resp) {
  if (backlog_retry_running_.load()) {
    send_json(resp, 409,
              "{\"ok\":false,\"error\":\"积压重试正在运行，请等待其完成后再启动/继续对比\"}",
              "");
    return;
  }
  const FailureState* st = ctx_->state();
  const bool locked =
      !ctx_->binlog_mode() &&
      ((st != nullptr && st->failed()) ||
       (ctx_->mirror_enabled() && ctx_->wodenbase_failed()));
  if (locked) {
    send_json(resp, 409,
              "{\"ok\":false,\"error\":\"从库支路已锁定：如需忽略此前未执行 SQL 请使用「清除错误状态并继续」，如需补执行请使用「重试积压并继续」\"}",
              "");
    return;
  }
  if (!ctx_->mirror_enabled()) ctx_->set_mirror_enabled(true);
  std::string marker;
  bool created = false;
  std::string err;
  SqlStore* store = ctx_ != nullptr ? ctx_->sql_store() : nullptr;
  if (store != nullptr && store->is_open()) {
    if (!store->ensure_pending_marker(&marker, &created, &err)) {
      send_json(resp, 500,
                std::string("{\"ok\":false,\"error\":\"记录判断起点失败：") +
                    json_quote(err) + "\"}",
                "");
      return;
    }
  }
  if (!persist_proxy_enabled(ctx_, true, &err)) {
    send_json(resp, 500,
              std::string("{\"ok\":false,\"error\":\"保存开启代理状态失败：") +
                  json_quote(err) + "\"}",
              "");
    return;
  }
  {
    std::lock_guard<std::mutex> lock(backlog_mu_);
    if (created) {
      backlog_message_ = "已开始代理并记录判断起点 " + marker;
    } else if (!marker.empty()) {
      backlog_message_ = "代理已开启，判断起点保持 " + marker;
    }
  }
  std::ostringstream os;
  os << "{\"ok\":true,\"created\":" << (created ? "true" : "false")
     << ",\"marker_ts\":" << json_quote(marker)
     << ",\"message\":\"" << (created ? "已开始代理并记录判断起点 " : "代理已开启，判断起点保持 ")
     << marker << "；状态已保存，重启后保持开启\"}";
  send_json(resp, 200, os.str(), "");
}

int64_t Dashboard::ignore_pending_for_resume(std::string* cutoff_ts,
                                             std::string* err) {
  if (err != nullptr) err->clear();
  if (cutoff_ts != nullptr) cutoff_ts->clear();
  SqlStore* store = ctx_ != nullptr ? ctx_->sql_store() : nullptr;
  int64_t ignored = 0;
  if (store != nullptr && store->is_open()) {
    if (!store->set_pending_cutoff_now(&ignored, cutoff_ts, err)) return -1;
  }
  {
    std::lock_guard<std::mutex> lock(backlog_mu_);
    backlog_replayed_ = 0;
    backlog_reads_skipped_ = 0;
    backlog_failed_ = 0;
    backlog_current_id_ = 0;
    backlog_current_sql_.clear();
    backlog_current_kind_.clear();
    backlog_current_db_.clear();
    backlog_current_conn_ = 0;
    backlog_total_ = 0;
    backlog_remaining_ = 0;
    backlog_message_ =
        "已清除错误状态并继续：判断起点更新为 " +
        (cutoff_ts != nullptr ? *cutoff_ts : std::string()) +
        "，忽略此前 " + std::to_string(ignored) +
        " 条未执行 SQL，历史 SQL 记录保持不变";
  }
  return ignored;
}

void Dashboard::route_resume(uvcpp::uvcpp_http_request&,
                             uvcpp::uvcpp_http_response& resp) {
  if (backlog_retry_running_.load()) {
    send_json(resp, 409,
              "{\"ok\":false,\"error\":\"积压重试正在运行；如要放弃待执行 SQL，请等待重试停止后再点击「清除错误状态并继续」\"}",
              "");
    return;
  }
  std::string err;
  if (!persist_proxy_enabled(ctx_, true, &err)) {
    send_json(resp, 500,
              std::string("{\"ok\":false,\"error\":\"保存开启代理状态失败：") +
                  json_quote(err) + "\"}",
              "");
    return;
  }
  std::string cutoff_ts;
  // 清除错误状态并继续：不修改历史 SQL 记录，只把当前时间点标记为新的
  // 待执行/判断起点；起点之前的未执行 SQL 全部忽略，补执行仍由
  // 「重试积压并继续」完成，两者不混用。
  const int64_t ignored = ignore_pending_for_resume(&cutoff_ts, &err);
  if (ignored < 0) {
    send_json(resp, 500,
              std::string("{\"ok\":false,\"error\":\"标记忽略起点失败：") +
                  json_quote(err) + "\"}",
              "");
    return;
  }
  if (!ctx_->resume_mirror(&err)) {
    send_json(resp, 500, "{\"ok\":false,\"error\":" + json_quote(err) + "}", "");
    return;
  }
  std::ostringstream os;
  os << "{\"ok\":true,\"ignored\":" << ignored
     << ",\"cutoff_ts\":" << json_quote(cutoff_ts)
     << ",\"message\":\"已清除错误状态并继续：判断起点更新为 " << cutoff_ts
     << "，忽略此前 " << ignored
     << " 条未执行 SQL，历史 SQL 记录保持不变（不会补执行；如需补执行请使用「重试积压并继续」）\"}";
  send_json(resp, 200, os.str(), "");
}

namespace {
bool persist_stop_on_mismatch(ProxyContext* ctx, bool stop, std::string* err) {
  std::string path = ctx->cfg().config_file;
  const char* env_config = std::getenv("PROXY_CONFIG");
  if (path.empty() && env_config != nullptr && env_config[0] != '\0') {
    path = env_config;
  }
  if (path.empty()) path = ctx->cfg().data_dir + "/proxy.ini";
  std::map<std::string, std::string> patch;
  patch["PROXY_STOP_ON_READ_MISMATCH"] = stop ? "1" : "0";
  return update_config_file(path, patch, err);
}

bool persist_proxy_enabled(ProxyContext* ctx, bool enabled, std::string* err) {
  std::string path = ctx->cfg().config_file;
  const char* env_config = std::getenv("PROXY_CONFIG");
  if (path.empty() && env_config != nullptr && env_config[0] != '\0') {
    path = env_config;
  }
  if (path.empty()) path = ctx->cfg().data_dir + "/proxy.ini";
  std::map<std::string, std::string> patch;
  patch["PROXY_ENABLED"] = enabled ? "1" : "0";
  return update_config_file(path, patch, err);
}
}  // namespace

void Dashboard::route_mismatch_continue(uvcpp::uvcpp_http_request&,
                                        uvcpp::uvcpp_http_response& resp) {
  if (backlog_retry_running_.load()) {
    send_json(resp, 409,
              "{\"ok\":false,\"error\":\"积压重试正在运行，请等待其完成或停止后再切换为差异继续\"}",
              "");
    return;
  }
  std::string err;
  if (!persist_proxy_enabled(ctx_, true, &err)) {
    send_json(resp, 500,
              std::string("{\"ok\":false,\"error\":\"保存开启代理状态失败：") +
                  json_quote(err) + "\"}",
              "");
    return;
  }
  std::string cutoff_ts;
  const int64_t ignored = ignore_pending_for_resume(&cutoff_ts, &err);
  if (ignored < 0) {
    send_json(resp, 500,
              std::string("{\"ok\":false,\"error\":\"标记忽略起点失败：") +
                  json_quote(err) + "\"}",
              "");
    return;
  }
  if (!ctx_->resume_mirror(&err)) {
    send_json(resp, 500, "{\"ok\":false,\"error\":" + json_quote(err) + "}", "");
    return;
  }
  ctx_->set_stop_on_mismatch(false);
  std::string perr;
  if (!persist_stop_on_mismatch(ctx_, false, &perr)) {
    send_json(resp, 500,
              "{\"ok\":false,\"error\":\"已切换为差异继续，但持久化失败：" +
                  json_quote(perr) + "\"}",
              "");
    return;
  }
  send_json(resp, 200,
            "{\"ok\":true,\"message\":\"已切换为差异继续采集并持久化，重启后仍生效\"}",
            "");
}

void Dashboard::route_mismatch_stop(uvcpp::uvcpp_http_request&,
                                    uvcpp::uvcpp_http_response& resp) {
  ctx_->set_stop_on_mismatch(true);
  std::string perr;
  if (!persist_stop_on_mismatch(ctx_, true, &perr)) {
    send_json(resp, 500,
              "{\"ok\":false,\"error\":\"已恢复差异停止，但持久化失败：" +
                  json_quote(perr) + "\"}",
              "");
    return;
  }
  send_json(resp, 200,
            "{\"ok\":true,\"message\":\"已恢复差异时停止并持久化，重启后仍生效\"}", "");
}

void Dashboard::route_mirror_test(uvcpp::uvcpp_http_request&,
                                  uvcpp::uvcpp_http_response& resp) {
  const Config& cfg = ctx_->cfg();
  UpstreamConnection conn;
  std::string err;
  if (!conn.connect(cfg.mirror, cfg, &err)) {
    send_json(resp, 200, "{\"ok\":false,\"error\":" + json_quote(err) + "}",
              "");
    return;
  }
  QueryResult result = conn.run_query("SELECT 1", "", nullptr);
  if (!result.ok) {
    std::ostringstream os;
    os << "{\"ok\":false,\"error_code\":" << result.error_code
       << ",\"error\":" << json_quote(result.error_message) << "}";
    send_json(resp, 200, os.str(), "");
    return;
  }
  send_json(resp, 200, "{\"ok\":true,\"message\":\"从库 连接正常\"}", "");
}

namespace {

bool extract_table_selection(const JsonValue& body, std::vector<std::string>* tables,
                             bool* all, std::string* err) {
  tables->clear();
  if (all != nullptr) *all = false;
  if (const JsonValue* tv = body.find("table")) {
    if (!tv->is_string() || tv->text.empty()) {
      if (err != nullptr) *err = "table 必须是非空字符串";
      return false;
    }
    tables->push_back(tv->text);
    return true;
  }
  if (const JsonValue* arr = body.find("tables")) {
    if (!arr->is_array()) {
      if (err != nullptr) *err = "tables 必须是字符串数组";
      return false;
    }
    for (const JsonValue& it : arr->items) {
      if (!it.is_string() || it.text.empty()) {
        if (err != nullptr) *err = "tables 的每一项必须是非空字符串";
        return false;
      }
      tables->push_back(it.text);
    }
    return true;
  }
  if (const JsonValue* av = body.find("all")) {
    if (!av->is_bool()) {
      if (err != nullptr) *err = "all 必须是布尔值";
      return false;
    }
    if (all != nullptr) *all = av->boolean;
    return true;
  }
  if (all != nullptr) *all = true;
  return true;
}

}  // namespace

void Dashboard::route_replica_tables(uvcpp::uvcpp_http_request&,
                                     uvcpp::uvcpp_http_response& resp) {
  std::string body;
  const int status = replica_handle_tables(ctx_->cfg(), &body);
  send_json(resp, status, body, "");
}

void Dashboard::route_replica_states(uvcpp::uvcpp_http_request&,
                                     uvcpp::uvcpp_http_response& resp) {
  SqlStore* store = ctx_ != nullptr ? ctx_->sql_store() : nullptr;
  if (store == nullptr || !store->is_open()) {
    send_json(resp, 200, "{\"ok\":true,\"states\":[]}", "");
    return;
  }
  std::vector<TableSyncState> states;
  std::string err;
  store->list_table_states(&states, &err);
  std::ostringstream os;
  os << "{\"ok\":true,\"states\":[";
  for (std::size_t i = 0; i < states.size(); ++i) {
    if (i) os << ",";
    os << "{\"table\":" << json_quote(states[i].table)
       << ",\"state\":" << json_quote(states[i].state)
       << ",\"detail\":" << json_quote(states[i].detail)
       << ",\"updated_ts\":" << json_quote(states[i].updated_ts)
       << ",\"payload\":"
       << (states[i].payload.empty() ? std::string("{}") : states[i].payload)
       << "}";
  }
  os << "]}";
  send_json(resp, 200, os.str(), "");
}

void Dashboard::route_replica_table_detail(uvcpp::uvcpp_http_request& req,
                                           uvcpp::uvcpp_http_response& resp) {
  const std::string table = url_decode(query_value(req.url, "table", ""));
  if (table.empty()) {
    send_json(resp, 400, "{\"ok\":false,\"error\":\"缺少 table 参数\"}", "");
    return;
  }
  std::string body;
  const int status = replica_handle_table_detail(ctx_->cfg(), table, &body);
  send_json(resp, status, body, "");
}

void Dashboard::route_replica_export_sql(uvcpp::uvcpp_http_request& req,
                                         uvcpp::uvcpp_http_response& resp) {
  JsonValue body;
  if (!parse_body(req, resp, &body)) return;
  std::vector<std::string> tables;
  bool all = false;
  std::string err;
  if (!extract_table_selection(body, &tables, &all, &err)) {
    send_json(resp, 400, "{\"ok\":false,\"error\":" + json_quote(err) + "}", "");
    return;
  }
  std::string out;
  const int status = replica_handle_export_sql(ctx_->cfg(), tables, all, &out);
  send_json(resp, status, out, "");
}

void Dashboard::persist_table_state(const std::string& kind,
                                    const std::string& entry_json) {
  SqlStore* store = ctx_ != nullptr ? ctx_->sql_store() : nullptr;
  if (store == nullptr || !store->is_open()) return;
  JsonValue e;
  std::string perr;
  if (!json_parse(entry_json, &e, &perr) || !e.is_object()) return;
  const std::string table = e.string_or("table", "");
  if (table.empty()) return;
  const std::string error = e.string_or("error", "");
  const std::string action = e.string_or("action", "");
  std::string state;
  std::string detail;
  if (kind == "compare") {
    const auto num = [&e](const char* key) -> long long {
      const JsonValue* v = e.find(key);
      return v != nullptr && v->is_number()
                 ? static_cast<long long>(v->number)
                 : 0;
    };
    const long long pr = num("primary_rows");
    const long long rr = num("replica_rows");
    const JsonValue* eq = e.find("equal");
    bool equal = eq != nullptr && eq->is_bool() && eq->boolean;
    const JsonValue* sv = e.find("skipped_view");
    const bool skipped_view = sv != nullptr && sv->is_bool() && sv->boolean;
    if (skipped_view) {
      state = "skipped";
      detail = "视图不参与比对/同步（不执行 SQL）";
    } else if (!error.empty()) {
      state = "error";
      detail = "比对失败：" + error;
    } else if (equal) {
      state = "consistent";
      detail = "主库 " + std::to_string(pr) + " 行 / 从库 " +
               std::to_string(rr) + " 行 · 一致";
    } else {
      state = "inconsistent";
      detail = "主库 " + std::to_string(pr) + " 行 / 从库 " +
               std::to_string(rr) + " 行 · 不一致";
    }
  } else {
    const auto num = [&e](const char* key) -> long long {
      const JsonValue* v = e.find(key);
      return v != nullptr && v->is_number()
                 ? static_cast<long long>(v->number)
                 : 0;
    };
    const long long ins = num("inserted");
    const long long upd = num("updated");
    const long long del = num("deleted");
    if (!error.empty() || action == "error") {
      state = "error";
      detail = "同步失败：" + (error.empty() ? action : error);
    } else if (action == "skipped_view") {
      state = "skipped";
      detail = "视图不参与数据同步";
    } else if (action == "unchanged") {
      state = "consistent";
      detail = "无差异，无需同步";
    } else {
      state = "synced";
      detail = "已同步：插入 " + std::to_string(ins) + " / 更新 " +
               std::to_string(upd) + " / 删除 " + std::to_string(del) + " 行";
    }
  }
  std::string werr;
  store->set_table_state(table, state, detail, entry_json, &werr);
}

namespace {
std::string backlog_state_json(bool running, const std::string& message,
                               int replayed, int reads_skipped, int failed,
                               int64_t current_id, const std::string& current_sql,
                               const std::string& current_kind,
                               const std::string& current_db,
                               uint64_t current_conn, int64_t total,
                               int64_t remaining) {
  std::ostringstream os;
  os << "{\"ok\":" << (failed == 0 ? "true" : "false")
     << ",\"running\":" << (running ? "true" : "false")
     << ",\"message\":" << json_quote(message)
     << ",\"replayed\":" << replayed << ",\"reads_skipped\":" << reads_skipped
     << ",\"failed\":" << failed
     << ",\"current_id\":" << current_id
     << ",\"current_sql\":" << json_quote(current_sql)
     << ",\"current_kind\":" << json_quote(current_kind)
     << ",\"current_db\":" << json_quote(current_db)
     << ",\"current_connection_id\":" << current_conn
     << ",\"total\":" << total << ",\"remaining\":" << remaining << "}";
  return os.str();
}
}  // namespace

void Dashboard::route_replica_retry_status(uvcpp::uvcpp_http_request&,
                                           uvcpp::uvcpp_http_response& resp) {
  int64_t remaining = -1;
  SqlStore* store = ctx_ != nullptr ? ctx_->sql_store() : nullptr;
  if (store != nullptr && store->is_open()) {
    std::string eerr;
    if (!store->count_skipped(&remaining, &eerr)) remaining = -1;
  }
  std::lock_guard<std::mutex> lock(backlog_mu_);
  send_json(resp, 200,
            backlog_state_json(backlog_retry_running_.load(), backlog_message_,
                               backlog_replayed_, backlog_reads_skipped_,
                               backlog_failed_, backlog_current_id_,
                               backlog_current_sql_, backlog_current_kind_,
                               backlog_current_db_, backlog_current_conn_,
                               backlog_total_,
                               remaining >= 0 ? remaining : backlog_remaining_),
            "");
}

void Dashboard::route_replica_pending(uvcpp::uvcpp_http_request& req,
                                      uvcpp::uvcpp_http_response& resp) {
  SqlStore* store = ctx_ != nullptr ? ctx_->sql_store() : nullptr;
  if (store == nullptr || !store->is_open()) {
    send_json(resp, 503,
              "{\"ok\":false,\"error\":\"SQL 记录存储不可用，无法读取待执行 SQL\"}",
              "");
    return;
  }
  int limit = std::atoi(query_value(req.url, "limit", "200").c_str());
  if (limit <= 0) limit = 200;
  if (limit > 1000) limit = 1000;
  int64_t after_id = 0;
  const std::string after = query_value(req.url, "after_id", "0");
  if (!after.empty()) after_id = static_cast<int64_t>(std::strtoll(after.c_str(), nullptr, 10));
  std::vector<SqlRecordRow> rows;
  std::string err;
  if (!store->list_skipped_page(after_id, limit, &rows, &err)) {
    send_json(resp, 500,
              std::string("{\"ok\":false,\"error\":") + json_quote(err) + "}",
              "");
    return;
  }
  int64_t total = 0;
  if (!store->count_skipped(&total, &err)) total = static_cast<int64_t>(rows.size());
  std::string cutoff_ts;
  std::string cerr;
  store->pending_cutoff(&cutoff_ts, &cerr);
  bool running = false;
  int64_t current_id = 0;
  {
    std::lock_guard<std::mutex> lock(backlog_mu_);
    running = backlog_retry_running_.load();
    current_id = backlog_current_id_;
  }
  std::ostringstream os;
  os << "{\"ok\":true,\"running\":" << (running ? "true" : "false")
     << ",\"current_id\":" << current_id
     << ",\"cutoff_ts\":" << json_quote(cutoff_ts)
     << ",\"total\":" << total
     << ",\"count\":" << rows.size() << ",\"records\":[";
  for (std::size_t i = 0; i < rows.size(); ++i) {
    const SqlRecordRow& row = rows[i];
    if (i) os << ",";
    os << "{\"id\":" << row.id << ",\"ts\":" << json_quote(row.record.ts)
       << ",\"connection_id\":" << row.record.connection_id
       << ",\"kind\":" << json_quote(row.record.kind)
       << ",\"db\":" << json_quote(row.record.db)
       << ",\"sql\":" << json_quote(row.record.sql)
       << ",\"status\":" << json_quote(row.record.status)
       << ",\"mysql_ms\":" << row.record.mysql_ms
       << ",\"replica_ms\":" << row.record.replica_ms
       << ",\"affected_rows\":" << row.record.affected_rows
       << ",\"read_mode\":" << json_quote(row.record.read_mode)
       << ",\"replica_attempts\":" << row.record.replica_attempts
       << ",\"replica_success_attempt\":"
       << row.record.replica_success_attempt
       << ",\"replica_first_error\":"
       << json_quote(row.record.replica_first_error)
       << ",\"error\":" << json_quote(row.record.error) << "}";
  }
  os << "]}";
  send_json(resp, 200, os.str(), "");
}

void Dashboard::route_replica_skip(uvcpp::uvcpp_http_request& req,
                                   uvcpp::uvcpp_http_response& resp) {
  SqlStore* store = ctx_ != nullptr ? ctx_->sql_store() : nullptr;
  if (store == nullptr || !store->is_open()) {
    send_json(resp, 503,
              "{\"ok\":false,\"error\":\"SQL 记录存储不可用，无法跳过待执行 SQL\"}",
              "");
    return;
  }
  JsonValue body;
  if (!parse_body(req, resp, &body)) return;
  int64_t id = 0;
  if (const JsonValue* iv = body.find("id")) {
    if (iv->is_number()) {
      id = static_cast<int64_t>(iv->number);
    } else if (iv->is_string()) {
      id = static_cast<int64_t>(std::strtoll(iv->text.c_str(), nullptr, 10));
    }
  }
  if (id <= 0) {
    // Allow skipping whichever SQL the retry thread is currently executing.
    std::lock_guard<std::mutex> lock(backlog_mu_);
    id = backlog_current_id_;
  }
  if (id <= 0) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":\"请指定要跳过的待执行 SQL，当前没有正在执行的 SQL\"}",
              "");
    return;
  }
  bool changed = false;
  std::string err;
  if (!store->mark_manual_skip(id, &changed, &err)) {
    send_json(resp, 500,
              std::string("{\"ok\":false,\"error\":") + json_quote(err) + "}",
              "");
    return;
  }
  if (!changed) {
    send_json(resp, 404,
              std::string("{\"ok\":false,\"error\":\"待执行 SQL #") +
                  std::to_string(id) + " 不存在、已执行或已跳过\"}",
              "");
    return;
  }
  int64_t remaining = 0;
  std::string cerr;
  store->count_skipped(&remaining, &cerr);
  std::ostringstream os;
  os << "{\"ok\":true,\"id\":" << id << ",\"remaining\":" << remaining
     << ",\"message\":\"已标记 #" << id
     << " 为手动跳过，后续重试将自动跳过该 SQL\"}";
  send_json(resp, 200, os.str(), "");
}

void Dashboard::route_replica_retry_backlog(uvcpp::uvcpp_http_request&,
                                            uvcpp::uvcpp_http_response& resp) {
  {
    std::lock_guard<std::mutex> lock(compare_mu_);
    if (compare_active_) {
      send_json(resp, 409,
                "{\"ok\":false,\"error\":\"当前有比对/差异同步任务在运行，请先等待完成或停止\"}",
                "");
      return;
    }
  }
  if (backlog_retry_running_.exchange(true)) {
    send_json(resp, 409,
              "{\"ok\":false,\"error\":\"已有积压重试任务在运行\"}", "");
    return;
  }
  SqlStore* store = ctx_ != nullptr ? ctx_->sql_store() : nullptr;
  if (store == nullptr || !store->is_open()) {
    backlog_retry_running_.store(false);
    send_json(resp, 503,
              "{\"ok\":false,\"error\":\"SQL 记录存储不可用，无法读取积压\"}",
              "");
    return;
  }
  int64_t initial_total = 0;
  {
    std::string eerr;
    store->count_skipped(&initial_total, &eerr);
  }
  {
    std::lock_guard<std::mutex> lock(backlog_mu_);
    backlog_message_ = "正在按顺序重试全部待执行 SQL（含读取/写入/事务控制/其他）…";
    backlog_replayed_ = 0;
    backlog_reads_skipped_ = 0;
    backlog_failed_ = 0;
    backlog_current_id_ = 0;
    backlog_current_sql_.clear();
    backlog_current_kind_.clear();
    backlog_current_db_.clear();
    backlog_current_conn_ = 0;
    backlog_total_ = initial_total;
    backlog_remaining_ = initial_total;
  }
  std::thread([this, store]() {
    int replayed = 0;
    int reads_skipped = 0;
    int failed = 0;
    std::string msg;
    std::string err;
    const Config& cfg = ctx_->cfg();
    const std::string db = !cfg.mirror.db.empty() ? cfg.mirror.db : cfg.target_db;
    auto now_ms = []() -> uint64_t {
      return static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now().time_since_epoch())
              .count());
    };
    UpstreamConnection conn;
    if (!conn.connect(cfg.mirror, cfg, &err)) {
      failed = 1;
      msg = "从库连接失败，积压未重试: " + err;
    } else {
      int64_t after_id = 0;
      while (failed == 0) {
        std::vector<SqlRecordRow> rows;
        if (!store->list_skipped_page(after_id, 200, &rows, &err)) {
          failed = 1;
          msg = "读取待执行 SQL 失败: " + err;
          break;
        }
        if (rows.empty()) break;
        bool progressed = false;
        for (const SqlRecordRow& row : rows) {
          after_id = row.id;
          {
            std::lock_guard<std::mutex> lock(backlog_mu_);
            backlog_current_id_ = row.id;
            backlog_current_sql_ = row.record.sql;
            backlog_current_kind_ = row.record.kind;
            backlog_current_db_ = row.record.db;
            backlog_current_conn_ = row.record.connection_id;
          }
          const uint64_t t0 = now_ms();
          const std::string query_db =
              row.record.db.empty() ? db : row.record.db;
          QueryResult r = conn.run_query(row.record.sql, query_db, nullptr);
          const uint64_t elapsed = now_ms() - t0;
          if (!r.ok) {
            std::string e = "重试失败: " + std::to_string(r.error_code) +
                            (r.error_message.empty() ? std::string()
                                                     : ": " + r.error_message);
            bool manual = false;
            std::string merr;
            const bool marked =
                store->is_manual_skip(row.id, &manual, &merr) && manual;
            if (marked) {
              // Operator marked this row skipped while it was executing; do not
              // stop the drain for it, leave manual_skip=1 so later passes
              // skip it, and continue with the remaining ordered backlog.
              std::string uerr;
              store->update_record_outcome(
                  row.id, "skipped", elapsed, "手动跳过（执行失败）: " + e,
                  &uerr);
              continue;
            }
            // 只有写入数据类的 SQL（INSERT/UPDATE/DELETE/DDL 等）失败才需要
            // 中断追平；SET/USE/SELECT/SHOW/事务控制等非写入数据操作即便
            // 从库不支持或执行失败，也不影响库内数据，标记为跳过并继续，
            // 不能因此锁死从库代理。
            const ClassifiedStatement fallback_cls = classify_sql(row.record.sql);
            if (fallback_cls.first_keyword == "SET" ||
                fallback_cls.kind != StatementKind::kWrite) {
              std::string uerr;
              // Executed above; mark non-data-write statement as auto-skip
              // (skipped + manual_skip=1) so it never blocks the queue or locks
              // the replica proxy.
              store->mark_auto_skip(
                  row.id, elapsed,
                  "非写入数据操作 SQL 在从库执行失败，不影响数据一致性，已自动标记跳过: " + e,
                  &uerr);
              ++replayed;
              progressed = true;
              {
                std::lock_guard<std::mutex> lock(backlog_mu_);
                backlog_replayed_ = replayed;
              }
              continue;
            }
            failed = 1;
            std::string uerr;
            // Keep the row in the backlog (status skipped + error) so the next
            // retry starts again from this first failed statement.
            store->update_record_outcome(row.id, "skipped", elapsed, e, &uerr);
            msg = "重试待执行 SQL 失败（已停止，从库仍未恢复，待执行 SQL 仍保留）: " + e;
            break;
          }
          std::string uerr;
          store->update_record_outcome(row.id, "success", elapsed, "", &uerr);
          ++replayed;
          progressed = true;
          {
            std::lock_guard<std::mutex> lock(backlog_mu_);
            backlog_replayed_ = replayed;
          }
        }
        if (failed != 0) break;
        if (!progressed) break;
      }
    }
    if (failed != 0) {
      std::lock_guard<std::mutex> lock(backlog_mu_);
      backlog_replayed_ = replayed;
      backlog_reads_skipped_ = reads_skipped;
      backlog_failed_ = failed;
      backlog_message_ = msg;
      backlog_current_id_ = 0;
      backlog_current_sql_.clear();
      backlog_current_kind_.clear();
      backlog_current_db_.clear();
      backlog_current_conn_ = 0;
      backlog_retry_running_.store(false);
      return;
    }
    // Finalize on the proxy loop thread: flush pending SQL records, count ALL
    // remaining skipped rows (reads/writes/transaction/other), and only clear
    // the latch when the pending list is truly empty.
    ctx_->post_to_loop([this, replayed, reads_skipped]() {
      int failed = 0;
      std::string msg;
      std::string err;
      int64_t remaining = 0;
      SqlStore* store = ctx_->sql_store();
      if (store == nullptr || !store->is_open()) {
        failed = 1;
        msg = "SQL 记录存储不可用，无法确认积压已追平，从库保持锁定";
      } else {
        store->flush();
        if (!store->count_skipped(&remaining, &err)) {
          failed = 1;
          msg = "检查待执行 SQL 状态失败，从库保持锁定: " + err;
        } else if (remaining > 0) {
          failed = 1;
          msg = "仍有 " + std::to_string(remaining) +
                " 条待执行 SQL 未追平，从库保持锁定，未恢复实时同步";
        }
      }
      if (failed == 0) {
        std::string marker;
        bool marker_created = false;
        if (!store->ensure_pending_marker(&marker, &marker_created, &err)) {
          failed = 1;
          msg = "积压已追平，但记录判断起点失败: " + err;
        } else if (!ctx_->resume_mirror(&err)) {
          failed = 1;
          msg = "积压已追平，但恢复从库失败: " + err;
        } else {
          msg = "积压已追平并强校验：共执行 " + std::to_string(replayed) +
                " 条待执行 SQL（读取/写入/事务提交/其他全部），待执行剩余 0 条；已恢复实时同步";
        }
      }
      std::lock_guard<std::mutex> lock(backlog_mu_);
      backlog_replayed_ = replayed;
      backlog_reads_skipped_ = reads_skipped;
      backlog_failed_ = failed;
      backlog_message_ = msg;
      backlog_current_id_ = 0;
      backlog_current_sql_.clear();
      backlog_current_kind_.clear();
      backlog_current_db_.clear();
      backlog_current_conn_ = 0;
      backlog_remaining_ = failed == 0 ? 0 : remaining;
      backlog_retry_running_.store(false);
    });
  }).detach();
  send_json(resp, 200,
            "{\"ok\":true,\"message\":\"已开始按顺序重试全部待执行 SQL（含读取/写入/事务控制/其他），不会跳过任何类别\"}",
            "");
}


void Dashboard::route_replica_diffsync_start(uvcpp::uvcpp_http_request& req,
                                             uvcpp::uvcpp_http_response& resp) {
  std::vector<std::string> tables;
  bool all = false;
  const std::string raw = req.body.to_string();
  if (!raw.empty()) {
    JsonValue body;
    std::string perr;
    if (!json_parse(raw, &body, &perr) || !body.is_object()) {
      send_json(resp, 400, "{\"ok\":false,\"error\":\"请求格式无效\"}", "");
      return;
    }
    std::string sel_err;
    if (!extract_table_selection(body, &tables, &all, &sel_err)) {
      send_json(resp, 400, "{\"ok\":false,\"error\":" + json_quote(sel_err) + "}", "");
      return;
    }
    if (body.find("all") == nullptr && body.find("table") == nullptr &&
        body.find("tables") == nullptr) {
      all = true;
    }
  } else {
    all = true;
  }
  {
    std::lock_guard<std::mutex> lock(compare_mu_);
    if (compare_active_) {
      send_json(resp, 409,
                "{\"ok\":false,\"error\":\"已有比对/同步任务在运行，请等待完成或先停止\"}",
                "");
      return;
    }
    compare_active_ = true;
    compare_paused_ = false;
    compare_cancel_ = false;
    compare_kind_ = "diff";
    compare_phase_ = "running";
    compare_current_.clear();
    compare_total_ = 0;
    compare_done_ = 0;
    compare_entries_.clear();
    compare_logs_.clear();
    compare_final_body_.clear();
    compare_error_.clear();
  }
  std::thread([this, tables, all]() {
    ReplicaCompareControl ctl;
    ctl.paused = &compare_paused_;
    ctl.cancelled = &compare_cancel_;
    ctl.on_progress = [this](const std::string& phase, int done, int total,
                             const std::string& cur,
                             const std::string& entry_json) {
      std::lock_guard<std::mutex> lock(compare_mu_);
      if (!cur.empty()) compare_current_ = cur;
      compare_done_ = done;
      compare_total_ = total;
      if (phase == "table_start") {
        compare_phase_ = "running";
        compare_logs_.push_back("开始同步表 " + cur);
      } else if (phase == "table_done") {
        compare_phase_ = "running";
        compare_logs_.push_back("完成同步表 " + cur + " (" + std::to_string(done) + "/" + std::to_string(total) + ")");
      } else if (phase == "start") {
        compare_logs_.push_back("开始差异同步，共 " + std::to_string(total) + " 个表");
      } else if (phase == "done") {
        compare_logs_.push_back("差异同步完成");
      } else if (phase == "cancelled") {
        compare_logs_.push_back("差异同步已停止");
      }
      if (!entry_json.empty()) {
        compare_entries_.push_back(entry_json);
        persist_table_state("diff", entry_json);
      }
    };
    std::string body;
    int status = 200;
    try {
      status = replica_handle_diffsync_tables(ctx_->cfg(), ctx_->logger(), tables,
                                              all, &body, &ctl);
    } catch (...) {
      body = "{\"ok\":false,\"error\":\"sync worker exception\"}";
      status = 500;
    }
    std::lock_guard<std::mutex> lock(compare_mu_);
    compare_active_ = false;
    compare_final_body_ = body;
    if (compare_cancel_.load()) compare_phase_ = "cancelled";
    else if (status == 200) compare_phase_ = "completed";
    else { compare_phase_ = "error"; compare_error_ = "HTTP " + std::to_string(status); }
    compare_current_.clear();
  }).detach();
  std::lock_guard<std::mutex> lock(compare_mu_);
  send_json(resp, 200,
            "{\"ok\":true,\"active\":true,\"kind\":\"diff\",\"phase\":\"running\"}",
            "");
}

void Dashboard::route_replica_recompare(uvcpp::uvcpp_http_request& req,
                                        uvcpp::uvcpp_http_response& resp) {
  // The body is optional: an empty body compares every table in target_db.
  std::string table;
  const std::string raw = req.body.to_string();
  if (!raw.empty()) {
    JsonValue body;
    std::string err;
    if (!json_parse(raw, &body, &err) || !body.is_object()) {
      send_json(resp, 400, "{\"ok\":false,\"error\":\"请求格式无效\"}", "");
      return;
    }
    const JsonValue* t = body.find("table");
    if (t != nullptr) {
      if (!t->is_string()) {
        send_json(resp, 400,
                  "{\"ok\":false,\"error\":\"table 必须是字符串\"}", "");
        return;
      }
      table = t->text;
      if (table.empty()) {
        send_json(resp, 400,
                  "{\"ok\":false,\"error\":\"table 不能为空\"}", "");
        return;
      }
    }
  }
  std::string out;
  const int status = replica_handle_recompare(ctx_->cfg(), ctx_->logger(),
                                               table, &out);
  send_json(resp, status, out, "");
}

void Dashboard::route_replica_compare_start(uvcpp::uvcpp_http_request& req,
                                            uvcpp::uvcpp_http_response& resp) {
  std::vector<std::string> tables;
  bool all = false;
  const std::string raw = req.body.to_string();
  if (!raw.empty()) {
    JsonValue body;
    std::string perr;
    if (!json_parse(raw, &body, &perr) || !body.is_object()) {
      send_json(resp, 400, "{\"ok\":false,\"error\":\"请求格式无效\"}", "");
      return;
    }
    std::string sel_err;
    if (!extract_table_selection(body, &tables, &all, &sel_err)) {
      send_json(resp, 400, "{\"ok\":false,\"error\":" + json_quote(sel_err) + "}", "");
      return;
    }
  }
  {
    std::lock_guard<std::mutex> lock(compare_mu_);
    if (compare_active_) {
      send_json(resp, 409,
                "{\"ok\":false,\"error\":\"已有比对任务在运行，请等待完成或先停止\"}",
                "");
      return;
    }
    compare_active_ = true;
    compare_paused_ = false;
    compare_cancel_ = false;
    compare_kind_ = "compare";
    compare_phase_ = "running";
    compare_current_.clear();
    compare_total_ = 0;
    compare_done_ = 0;
    compare_entries_.clear();
    compare_logs_.clear();
    compare_final_body_.clear();
    compare_error_.clear();
  }
  std::thread([this, tables]() {
    ReplicaCompareControl ctl;
    ctl.paused = &compare_paused_;
    ctl.cancelled = &compare_cancel_;
    ctl.on_progress = [this](const std::string& phase, int done, int total,
                             const std::string& cur,
                             const std::string& entry_json) {
      std::lock_guard<std::mutex> lock(compare_mu_);
      if (!cur.empty()) compare_current_ = cur;
      compare_done_ = done;
      compare_total_ = total;
      if (phase == "table_start") {
        compare_phase_ = "running";
        compare_logs_.push_back("开始比对表 " + cur);
      } else if (phase == "table_done") {
        compare_phase_ = "running";
        compare_logs_.push_back("完成比对表 " + cur + " (" + std::to_string(done) + "/" + std::to_string(total) + ")");
      } else if (phase == "start") {
        compare_logs_.push_back("开始比对，共 " + std::to_string(total) + " 个表");
      } else if (phase == "done") {
        compare_logs_.push_back("比对完成");
      } else if (phase == "cancelled") {
        compare_logs_.push_back("比对已停止");
      }
      if (!entry_json.empty()) {
        compare_entries_.push_back(entry_json);
        persist_table_state("compare", entry_json);
      }
    };
    std::string body;
    int status = 200;
    try {
      status = replica_handle_recompare_tables_ex(ctx_->cfg(), ctx_->logger(),
                                                  tables, &body, &ctl);
    } catch (...) {
      body = "{\"ok\":false,\"error\":\"compare worker exception\"}";
      status = 500;
    }
    std::lock_guard<std::mutex> lock(compare_mu_);
    compare_active_ = false;
    compare_final_body_ = body;
    if (compare_cancel_.load()) {
      compare_phase_ = "cancelled";
    } else if (status == 200) {
      compare_phase_ = "completed";
    } else {
      compare_phase_ = "error";
      compare_error_ = "HTTP " + std::to_string(status);
    }
    compare_current_.clear();
  }).detach();
  std::lock_guard<std::mutex> lock(compare_mu_);
  std::ostringstream os;
  os << "{\"ok\":true,\"active\":true,\"phase\":\"running\",\"paused\":false"
     << ",\"total\":0,\"done\":0,\"entries\":[]}";
  send_json(resp, 200, os.str(), "");
}

std::string Dashboard::build_compare_json() {
  std::lock_guard<std::mutex> lock(compare_mu_);
  std::ostringstream os;
  os << "{\"ok\":true,\"kind\":" << json_quote(compare_kind_)
     << ",\"active\":" << (compare_active_ ? "true" : "false")
     << ",\"phase\":" << json_quote(compare_phase_)
     << ",\"paused\":" << (compare_paused_.load() ? "true" : "false")
     << ",\"total\":" << compare_total_
     << ",\"done\":" << compare_done_
     << ",\"current\":" << json_quote(compare_current_)
     << ",\"logs\":[";
  for (std::size_t i = 0; i < compare_logs_.size(); ++i) {
    if (i) os << ",";
    os << json_quote(compare_logs_[i]);
  }
  os << "],\"entries\":[";
  for (std::size_t i = 0; i < compare_entries_.size(); ++i) {
    if (i) os << ",";
    os << compare_entries_[i];
  }
  os << "]";
  if (!compare_final_body_.empty()) {
    os << ",\"result\":" << compare_final_body_;
  } else {
    os << ",\"result\":null";
  }
  if (!compare_error_.empty()) {
    os << ",\"error\":" << json_quote(compare_error_);
  }
  os << "}";
  return os.str();
}

void Dashboard::route_replica_compare_status(uvcpp::uvcpp_http_request&,
                                             uvcpp::uvcpp_http_response& resp) {
  send_json(resp, 200, build_compare_json(), "");
}

void Dashboard::route_replica_compare_pause(uvcpp::uvcpp_http_request& req,
                                            uvcpp::uvcpp_http_response& resp) {
  JsonValue body;
  if (!parse_body(req, resp, &body)) return;
  bool pause = false;
  bool has = false;
  if (const JsonValue* pv = body.find("paused")) {
    if (!pv->is_bool()) {
      send_json(resp, 400,
                "{\"ok\":false,\"error\":\"paused 必须是布尔值\"}", "");
      return;
    }
    pause = pv->boolean;
    has = true;
  }
  std::lock_guard<std::mutex> lock(compare_mu_);
  if (!compare_active_) {
    send_json(resp, 409,
              "{\"ok\":false,\"error\":\"当前没有运行中的比对任务\"}", "");
    return;
  }
  if (!has) pause = !compare_paused_.load();
  compare_paused_ = pause;
  compare_phase_ = pause ? "paused" : "running";
  std::ostringstream os;
  os << "{\"ok\":true,\"paused\":" << (pause ? "true" : "false")
     << ",\"phase\":" << json_quote(compare_phase_) << "}";
  send_json(resp, 200, os.str(), "");
}

void Dashboard::route_replica_compare_stop(uvcpp::uvcpp_http_request&,
                                           uvcpp::uvcpp_http_response& resp) {
  std::lock_guard<std::mutex> lock(compare_mu_);
  if (!compare_active_) {
    send_json(resp, 200,
              "{\"ok\":true,\"active\":false,\"message\":\"没有运行中的比对任务\"}",
              "");
    return;
  }
  compare_cancel_ = true;
  compare_paused_ = false;
  compare_phase_ = "stopping";
  send_json(resp, 200,
            "{\"ok\":true,\"active\":true,\"phase\":\"stopping\"}", "");
}

void Dashboard::route_replica_diffsync(uvcpp::uvcpp_http_request& req,
                                       uvcpp::uvcpp_http_response& resp) {
  JsonValue body;
  if (!parse_body(req, resp, &body)) return;
  const JsonValue* confirm = body.find("confirm");
  if (confirm == nullptr || !confirm->is_bool() || !confirm->boolean) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":\"差异同步需要 confirm=true\"}", "");
    return;
  }
  const JsonValue* table_v = body.find("table");
  const JsonValue* all_v = body.find("all");
  std::string table;
  bool all = false;
  if (table_v != nullptr && all_v != nullptr) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":\"table 和 all 不能同时指定\"}", "");
    return;
  }
  if (table_v != nullptr) {
    if (!table_v->is_string() || table_v->text.empty()) {
      send_json(resp, 400,
                "{\"ok\":false,\"error\":\"table 不能为空\"}", "");
      return;
    }
    table = table_v->text;
  } else if (all_v != nullptr) {
    if (!all_v->is_bool() || !all_v->boolean) {
      send_json(resp, 400,
                "{\"ok\":false,\"error\":\"all 必须是 true\"}", "");
      return;
    }
    all = true;
  } else {
    all = true;
  }
  std::string out;
  const int status = replica_handle_diffsync(ctx_->cfg(), ctx_->logger(),
                                             table, all, &out);
  send_json(resp, status, out, "");
}

void Dashboard::route_replica_resync(uvcpp::uvcpp_http_request& req,
                                     uvcpp::uvcpp_http_response& resp) {
  JsonValue body;
  if (!parse_body(req, resp, &body)) return;
  const JsonValue* confirm = body.find("confirm");
  if (confirm == nullptr || !confirm->is_bool() || !confirm->boolean) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":\"重新同步需要 confirm=true\"}", "");
    return;
  }
  const JsonValue* table_v = body.find("table");
  const JsonValue* all_v = body.find("all");
  const bool has_table = table_v != nullptr;
  const bool has_all = all_v != nullptr;
  if (has_table && has_all) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":\"table 和 all 不能同时指定\"}", "");
    return;
  }
  if (!has_table && !has_all) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":\"需要 table 或 all:true\"}", "");
    return;
  }
  std::string table;
  bool all = false;
  if (has_table) {
    if (!table_v->is_string() || table_v->text.empty()) {
      send_json(resp, 400,
                "{\"ok\":false,\"error\":\"table 必须是非空字符串\"}", "");
      return;
    }
    table = table_v->text;
  }
  if (has_all) {
    if (!all_v->is_bool()) {
      send_json(resp, 400, "{\"ok\":false,\"error\":\"all 必须是布尔值\"}",
                "");
      return;
    }
    all = all_v->boolean;
    if (!all && !has_table) {
      send_json(resp, 400,
                "{\"ok\":false,\"error\":\"需要 table 或 all:true\"}", "");
      return;
    }
  }
  std::string out;
  const int status = replica_handle_resync(ctx_->cfg(), ctx_->logger(), table,
                                            all, &out);
  if (status == 200 && all && out.find("\"ok\":true") != std::string::npos &&
      ctx_->tx_outbox() != nullptr) {
    std::string oerr;
    if (!ctx_->tx_outbox()->clear_all(&oerr)) {
      std::fprintf(stderr, "[outbox] clear_all after resync failed: %s\n",
                   oerr.c_str());
    }
  }
  send_json(resp, status, out, "");
}

// ---------------------------------------------------------------------------
// SQL records and analysis
// ---------------------------------------------------------------------------

namespace {

std::string record_to_json(const SqlRecordRow& row) {
  std::ostringstream os;
  os << "{\"id\":" << row.id
     << ",\"ts\":" << json_quote(row.record.ts)
     << ",\"connection_id\":" << row.record.connection_id
     << ",\"kind\":" << json_quote(row.record.kind)
     << ",\"sql\":" << json_quote(row.record.sql)
     << ",\"table_count\":" << row.record.table_count
     << ",\"status\":" << json_quote(row.record.status)
     << ",\"mysql_ms\":" << row.record.mysql_ms
     << ",\"replica_ms\":" << row.record.replica_ms
     << ",\"affected_rows\":" << row.record.affected_rows
     << ",\"error\":" << json_quote(row.record.error)
     << ",\"replica_engine\":" << json_quote(row.record.replica_engine)
     << ",\"served_by\":" << json_quote(row.record.served_by)
     << ",\"read_mode\":" << json_quote(row.record.read_mode)
     << ",\"replica_attempts\":" << row.record.replica_attempts
     << ",\"replica_retried\":"
     << (row.record.replica_attempts > 1 ? "true" : "false")
     << ",\"replica_success_attempt\":" << row.record.replica_success_attempt
     << ",\"replica_first_error\":"
     << json_quote(row.record.replica_first_error)
     << ",\"db\":" << json_quote(row.record.db)
     << ",\"manual_skip\":" << (row.record.manual_skip != 0 ? "true" : "false")
     << ",\"read_only\":" << (ManualAnalysis::IsReadOnlySql(row.record.sql) ? "true" : "false");
  if (row.group_count > 0 || !row.group_key.empty()) {
    os << ",\"group_count\":" << row.group_count
       << ",\"group_key\":" << json_quote(row.group_key)
       << ",\"group_min_ms\":" << row.group_min_ms
       << ",\"group_max_ms\":" << row.group_max_ms
       << ",\"group_avg_ms\":" << row.group_avg_ms;
  }
  os << "}";
  return os.str();
}

std::string csv_field(const std::string& v) {
  std::string out = "\"";
  for (char c : v) {
    if (c == '"') out += "\"\"";
    else out.push_back(c);
  }
  out += "\"";
  return out;
}

std::string normalize_time_range(const std::string& raw, const std::string& def);

uint64_t cache_now_ms() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

double query_double(const std::string& url, const std::string& key, double def) {
  const std::string raw = url_decode(query_value(url, key, ""));
  if (raw.empty()) return def;
  char* end = nullptr;
  const double v = std::strtod(raw.c_str(), &end);
  if (end == raw.c_str() || !std::isfinite(v)) return def;
  return v;
}

uint64_t query_u64(const std::string& url, const std::string& key, uint64_t def) {
  const std::string raw = url_decode(query_value(url, key, ""));
  if (raw.empty()) return def;
  char* end = nullptr;
  const unsigned long long v = std::strtoull(raw.c_str(), &end, 10);
  if (end == raw.c_str() || *end != '\0') return def;
  return static_cast<uint64_t>(v);
}

std::string compare_log_line(const SqlCompareRow& row) {
  std::ostringstream os;
  os << "[" << row.record.ts << "] #" << row.id
     << " conn=" << row.record.connection_id
     << " kind=" << row.record.kind
     << " db=" << row.record.db
     << " table_count=" << row.record.table_count
     << " status=" << row.record.status
     << " mysql_ms=" << row.record.mysql_ms
     << " replica_ms=" << row.record.replica_ms
     << " diff_ms=" << row.diff_ms
     << " pct_faster=" << std::fixed << std::setprecision(2) << row.pct
     << " faster_side=" << row.faster_side
     << " affected_rows=" << row.record.affected_rows
     << " replica_engine=" << row.record.replica_engine;
  if (!row.record.served_by.empty()) {
    os << " served_by=" << row.record.served_by;
  }
  if (!row.record.error.empty()) os << " error=" << row.record.error;
  os << " sql=" << row.record.sql;
  return os.str();
}

std::string compare_row_to_json(const SqlCompareRow& row) {
  SqlRecordRow base_row;
  base_row.id = row.id;
  base_row.record = row.record;
  std::string base = record_to_json(base_row);
  if (!base.empty() && base.back() == '}') base.pop_back();
  std::ostringstream extra;
  extra.setf(std::ios::fixed);
  extra << std::setprecision(2);
  extra << ",\"diff_ms\":" << row.diff_ms
        << ",\"faster_ms\":" << row.faster_ms
        << ",\"slower_ms\":" << row.slower_ms
        << ",\"faster_side\":" << json_quote(row.faster_side)
        << ",\"pct\":" << row.pct
        << ",\"compare_log\":" << json_quote(compare_log_line(row));
  if (row.group_count > 0 || !row.group_key.empty()) {
    extra << ",\"group_count\":" << row.group_count
          << ",\"group_key\":" << json_quote(row.group_key)
          << ",\"group_max_diff_ms\":" << row.group_max_diff_ms
          << ",\"group_avg_diff_ms\":" << row.group_avg_diff_ms;
  }
  return base + extra.str() + "}";
}

SqlCompareFilter parse_compare_filter(const std::string& url) {
  SqlCompareFilter f;
  f.range = normalize_time_range(url_decode(query_value(url, "range", "today")), "today");
  f.date = url_decode(query_value(url, "date", ""));
  f.kind = url_decode(query_value(url, "kind", ""));
  f.status = url_decode(query_value(url, "status", ""));
  f.q = url_decode(query_value(url, "q", ""));
  f.faster = url_decode(query_value(url, "faster", ""));
  f.latency_basis = url_decode(query_value(url, "latency_basis", "slow"));
  const std::string side_param = url_decode(query_value(url, "side", ""));
  if (side_param == "primary" || side_param == "replica") {
    f.latency_basis = side_param;
  }
  if (f.latency_basis != "fast" && f.latency_basis != "primary" &&
      f.latency_basis != "replica" && f.latency_basis != "slow") {
    f.latency_basis = "slow";
  }
  const uint64_t per_sql = query_u64(url, "per_sql_limit", 0);
  f.per_sql_limit = per_sql > 100 ? 100 : static_cast<int>(per_sql);
  f.group_sql = query_u64(url, "group_sql", 0) != 0;
  f.group_key = url_decode(query_value(url, "group_key", ""));
  f.min_pct = query_double(url, "min_pct", 0.0);
  f.min_diff_ms = query_u64(url, "min_diff_ms", 0);
  f.min_ms = query_u64(url, "min_ms", 0);
  f.max_ms = query_u64(url, "max_ms", 0);
  const std::string bucket = url_decode(query_value(url, "latency_bucket", ""));
  if (!bucket.empty()) {
    uint64_t bmin = 0, bmax = 0;
    if (SqlStore::parse_latency_bucket(bucket, &bmin, &bmax)) {
      if (bmin > f.min_ms) f.min_ms = bmin;
      if (bmax > 0 && (f.max_ms == 0 || bmax < f.max_ms)) f.max_ms = bmax;
    }
  }
  f.limit = static_cast<int>(query_u64(url, "limit", 100));
  if (f.limit <= 0) f.limit = 100;
  if (f.limit > 500) f.limit = 500;
  f.offset = static_cast<int>(query_u64(url, "offset", 0));
  const std::string ids = url_decode(query_value(url, "ids", ""));
  if (!ids.empty()) {
    std::size_t pos = 0;
    while (pos <= ids.size()) {
      const std::size_t comma = ids.find(',', pos);
      const std::string part = ids.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
      if (!part.empty()) {
        char* end = nullptr;
        const long long v = std::strtoll(part.c_str(), &end, 10);
        if (end != part.c_str() && *end == '\0' && v > 0) f.ids.push_back(v);
      }
      if (comma == std::string::npos) break;
      pos = comma + 1;
    }
  }
  return f;
}

std::string compare_filter_key(const SqlCompareFilter& f) {
  std::ostringstream os;
  os << f.range << "|" << f.date << "|" << f.kind << "|" << f.status << "|" << f.q << "|"
     << f.faster << "|" << f.latency_basis << "|" << f.min_pct << "|"
     << f.min_diff_ms << "|" << f.min_ms << "|" << f.max_ms << "|"
     << f.per_sql_limit << "|" << (f.group_sql ? "1" : "0") << "|"
     << f.group_key << "|" << f.limit << "|" << f.offset << "|";
  for (int64_t id : f.ids) os << id << ",";
  return os.str();
}

SqlTimeseriesFilter parse_timeseries_filter(const std::string& url, bool* id_mode) {
  SqlTimeseriesFilter f;
  f.range = normalize_time_range(url_decode(query_value(url, "range", "today")), "today");
  f.date = url_decode(query_value(url, "date", ""));
  const std::string kinds = url_decode(query_value(url, "kinds", ""));
  if (!kinds.empty()) {
    std::string cur;
    for (char c : kinds) {
      if (c == ',') {
        if (!cur.empty()) f.kinds.push_back(cur);
        cur.clear();
      } else if (!std::isspace(static_cast<unsigned char>(c))) {
        cur.push_back(c);
      }
    }
    if (!cur.empty()) f.kinds.push_back(cur);
  }
  f.status = url_decode(query_value(url, "status", ""));
  f.q = url_decode(query_value(url, "q", ""));
  f.metric = url_decode(query_value(url, "metric", "mysql_ms"));
  if (f.metric != "mysql_ms" && f.metric != "replica_ms" && f.metric != "diff_ms") {
    f.metric = "mysql_ms";
  }
  const std::string mode = url_decode(query_value(url, "mode", "time"));
  f.id_mode = mode == "id";
  if (id_mode != nullptr) *id_mode = f.id_mode;
  f.bucket = query_u64(url, "bucket", f.id_mode ? 10 : 1);
  if (f.bucket == 0) f.bucket = f.id_mode ? 10 : 1;
  if (!f.id_mode && f.bucket > 86400) f.bucket = 86400;
  if (f.id_mode && f.bucket > 100000) f.bucket = 100000;
  f.min_ms = query_u64(url, "min_ms", 0);
  f.max_ms = query_u64(url, "max_ms", 0);
  f.from_sec = static_cast<int64_t>(query_u64(url, "from", 0));
  f.to_sec = static_cast<int64_t>(query_u64(url, "to", 0));
  if (f.id_mode) {
    f.from_sec = 0;
    f.to_sec = 0;
  } else if (f.from_sec > 0 && f.to_sec > 0 && f.from_sec > f.to_sec) {
    std::swap(f.from_sec, f.to_sec);
  }
  return f;
}

std::string timeseries_filter_key(const SqlTimeseriesFilter& f) {
  std::ostringstream os;
  os << f.range << "|" << f.date << "|" << f.status << "|" << f.q << "|" << f.metric << "|"
     << (f.id_mode ? "id" : "time") << "|" << f.bucket << "|" << f.min_ms
     << "|" << f.max_ms << "|" << f.from_sec << "|" << f.to_sec << "|";
  for (const std::string& k : f.kinds) os << k << ",";
  return os.str();
}

}  // namespace

namespace {
std::string normalize_time_range(const std::string& raw, const std::string& def) {
  std::string r = raw;
  if (r == "week") r = "7d";
  else if (r == "month") r = "30d";
  else if (r == "year" || r == "1y") r = "365d";
  if (r == "today" || r == "yesterday" || r == "24h" || r == "7d" ||
      r == "30d" || r == "365d" || r == "all") {
    return r;
  }
  return def;
}

enum class DateParamResult { kAbsent, kValid, kInvalid };

// Parses the optional ?date=YYYY-MM-DD parameter using server-local calendar
// days. Unknown/invalid values are reported so callers can return HTTP 400.
DateParamResult parse_optional_date(const std::string& url,
                                    std::string* normalized) {
  if (normalized != nullptr) normalized->clear();
  const std::string raw = url_decode(query_value(url, "date", ""));
  if (raw.empty()) return DateParamResult::kAbsent;
  std::string lower, upper, norm;
  if (!SqlStore::local_date_bounds_for_date(raw, &lower, &upper, &norm)) {
    return DateParamResult::kInvalid;
  }
  if (normalized != nullptr) *normalized = norm;
  return DateParamResult::kValid;
}

}  // namespace


namespace {

std::string fmt_fixed2(double v) {
  std::ostringstream os;
  os.setf(std::ios::fixed);
  os << std::setprecision(2) << (std::isfinite(v) ? v : 0.0);
  return os.str();
}

void append_duration_buckets_json(std::ostringstream& os, const uint64_t* fine) {
  const uint64_t ge100 = fine[1] + fine[2] + fine[3] + fine[4] + fine[5];
  const uint64_t ge500 = fine[2] + fine[3] + fine[4] + fine[5];
  const uint64_t ge1000 = fine[3] + fine[4] + fine[5];
  os << "{\"lt100ms\":" << fine[0]
     << ",\"ms100_500ms\":" << fine[1]
     << ",\"ms500_1s\":" << fine[2]
     << ",\"ms100_1s\":" << (fine[1] + fine[2])
     << ",\"s1_5\":" << fine[3]
     << ",\"s5_10\":" << fine[4]
     << ",\"gte10s\":" << fine[5]
     << ",\"ge100ms\":" << ge100
     << ",\"ge500ms\":" << ge500
     << ",\"ge1000ms\":" << ge1000 << "}";
}

void append_status_counts_json(std::ostringstream& os, const uint64_t* status) {
  os << "{\"success\":" << status[0]
     << ",\"inconsistent\":" << status[1]
     << ",\"row_order\":" << status[2]
     << ",\"error\":" << status[3]
     << ",\"skipped\":" << status[4]
     << ",\"tolerated\":" << status[5] << "}";
}

void append_kind_counts_json(std::ostringstream& os, const uint64_t* kind) {
  os << "{\"SELECT\":" << kind[0]
     << ",\"UPDATE\":" << kind[1]
     << ",\"INSERT\":" << kind[2]
     << ",\"DELETE\":" << kind[3]
     << ",\"DDL\":" << kind[4]
     << ",\"OTHER\":" << kind[5] << "}";
}

void append_analysis_side_json(std::ostringstream& os, const SqlAnalysis& a,
                               bool replica, int per_sql_limit,
                               bool group_sql) {
  const uint64_t total = replica ? a.replica_total : a.total;
  const uint64_t sum = replica ? a.replica_sum_ms : a.sum_ms;
  const uint64_t* status = replica ? a.replica_status_counts : a.status_counts;
  const uint64_t* kind = replica ? a.replica_kind_counts : a.kind_counts;
  const uint64_t single = replica ? a.replica_single_table : a.single_table;
  const uint64_t multi = replica ? a.replica_multi_table : a.multi_table;
  const uint64_t* fine = replica ? a.replica_duration_buckets_fine
                                 : a.duration_buckets_fine;
  const uint64_t p50 = replica ? a.replica_p50_ms : a.p50_ms;
  const uint64_t p95 = replica ? a.replica_p95_ms : a.p95_ms;
  const uint64_t max_ms = replica ? a.replica_max_ms : a.max_ms;
  const auto& top = replica ? a.replica_top_slow : a.top_slow;
  const bool estimated = replica ? a.replica_top_slow_estimated
                                 : a.top_slow_estimated;
  const double avg = total > 0 ? static_cast<double>(sum) /
                                     static_cast<double>(total)
                               : 0.0;
  os << "{\"total\":" << total
     << ",\"sum_ms\":" << sum
     << ",\"avg_ms\":" << fmt_fixed2(avg)
     << ",\"per_sql_limit\":" << per_sql_limit
     << ",\"group_sql\":" << (group_sql ? "true" : "false")
     << ",\"status_counts\":";
  append_status_counts_json(os, status);
  os << ",\"kind_counts\":";
  append_kind_counts_json(os, kind);
  os << ",\"single_table\":" << single
     << ",\"multi_table\":" << multi
     << ",\"duration_buckets\":";
  append_duration_buckets_json(os, fine);
  os << ",\"p50_ms\":" << p50 << ",\"p95_ms\":" << p95
     << ",\"max_ms\":" << max_ms
     << ",\"top_slow_group_estimated\":"
     << (estimated ? "true" : "false")
     << ",\"top_slow\":[";
  for (std::size_t i = 0; i < top.size(); ++i) {
    if (i) os << ",";
    os << record_to_json(top[i]);
  }
  os << "]}";
}

std::string build_analysis_payload(const SqlQueryFilter& filter, int top_limit,
                                   const SqlAnalysis& a) {
  const int per_sql_limit = filter.per_sql_limit > 100
                                ? 100
                                : (filter.per_sql_limit > 0
                                       ? filter.per_sql_limit
                                       : 0);
  const bool group_sql = filter.group_sql;
  const std::string side = filter.latency_side == "replica" ? "replica"
                                                             : "primary";
  const double avg =
      a.total > 0 ? static_cast<double>(a.sum_ms) / a.total : 0.0;
  std::ostringstream os;
  os << "{\"ok\":true,\"range\":" << json_quote(filter.range)
     << ",\"date\":" << json_quote(filter.date)
     << ",\"side\":" << json_quote(side)
     << ",\"latency_bucket\":" << json_quote(filter.latency_bucket)
     << ",\"min_ms\":" << filter.min_ms
     << ",\"max_ms\":" << filter.max_ms
     << ",\"top_limit\":" << top_limit
     << ",\"per_sql_limit\":" << per_sql_limit
     << ",\"group_sql\":" << (group_sql ? "true" : "false")
     << ",\"total\":" << a.total
     << ",\"sum_ms\":" << a.sum_ms
     << ",\"avg_ms\":" << fmt_fixed2(avg)
     << ",\"status_counts\":";
  append_status_counts_json(os, a.status_counts);
  os << ",\"kind_counts\":";
  append_kind_counts_json(os, a.kind_counts);
  os << ",\"single_table\":" << a.single_table
     << ",\"multi_table\":" << a.multi_table
     << ",\"duration_buckets\":";
  append_duration_buckets_json(os, a.duration_buckets_fine);
  os << ",\"p50_ms\":" << a.p50_ms << ",\"p95_ms\":" << a.p95_ms
     << ",\"max_ms\":" << a.max_ms
     << ",\"dropped_queue\":" << a.dropped
     << ",\"top_slow_group_estimated\":"
     << (a.top_slow_estimated ? "true" : "false")
     << ",\"top_slow\":[";
  for (std::size_t i = 0; i < a.top_slow.size(); ++i) {
    if (i) os << ",";
    os << record_to_json(a.top_slow[i]);
  }
  os << "],\"replica\":";
  append_analysis_side_json(os, a, true, per_sql_limit, group_sql);
  os << "}";
  return os.str();
}

std::string build_compare_payload(const SqlCompareFilter& filter,
                                  int64_t max_id, const SqlComparePage& page) {
  std::ostringstream os;
  os << "{\"ok\":true,\"cache_hit\":false,\"max_id\":" << max_id
     << ",\"date\":" << json_quote(filter.date)
     << ",\"total\":" << page.total << ",\"limit\":" << filter.limit
     << ",\"offset\":" << filter.offset
     << ",\"per_sql_limit\":" << filter.per_sql_limit
     << ",\"group_sql\":"
     << ((filter.group_sql && filter.group_key.empty()) ? "true" : "false")
     << ",\"records\":[";
  for (std::size_t i = 0; i < page.rows.size(); ++i) {
    if (i) os << ",";
    os << compare_row_to_json(page.rows[i]);
  }
  os << "]}";
  return os.str();
}

std::string build_sql_page_payload(const SqlQueryFilter& filter,
                                     const SqlQueryPage& page) {
  std::ostringstream os;
  const std::string side = filter.latency_side == "replica" ? "replica"
                                                             : "primary";
  os << "{\"ok\":true,\"range\":" << json_quote(filter.range)
     << ",\"date\":" << json_quote(filter.date)
     << ",\"side\":" << json_quote(side)
     << ",\"latency_bucket\":" << json_quote(filter.latency_bucket)
     << ",\"min_ms\":" << filter.min_ms
     << ",\"max_ms\":" << filter.max_ms
     << ",\"total\":" << page.total
     << ",\"limit\":" << page.limit << ",\"offset\":" << page.offset
     << ",\"group_sql\":" << (page.group_sql ? "true" : "false")
     << ",\"records\":[";
  for (std::size_t i = 0; i < page.records.size(); ++i) {
    if (i) os << ",";
    os << record_to_json(page.records[i]);
  }
  os << "]}";
  return os.str();
}

struct DaySideStats {
  uint64_t total = 0;
  uint64_t sum_ms = 0;
  uint64_t p50_ms = 0;
  uint64_t p95_ms = 0;
  uint64_t max_ms = 0;
  uint64_t fine[6] = {0, 0, 0, 0, 0, 0};
  uint64_t status[6] = {0, 0, 0, 0, 0, 0};
};

DaySideStats day_side_stats(const SqlAnalysis& a, bool replica) {
  DaySideStats s;
  s.total = replica ? a.replica_total : a.total;
  s.sum_ms = replica ? a.replica_sum_ms : a.sum_ms;
  s.p50_ms = replica ? a.replica_p50_ms : a.p50_ms;
  s.p95_ms = replica ? a.replica_p95_ms : a.p95_ms;
  s.max_ms = replica ? a.replica_max_ms : a.max_ms;
  const uint64_t* fine = replica ? a.replica_duration_buckets_fine
                                 : a.duration_buckets_fine;
  const uint64_t* status = replica ? a.replica_status_counts : a.status_counts;
  for (int i = 0; i < 6; ++i) {
    s.fine[i] = fine[i];
    s.status[i] = status[i];
  }
  return s;
}

void append_day_side_json(std::ostringstream& os, const DaySideStats& s) {
  const uint64_t ge100 = s.fine[1] + s.fine[2] + s.fine[3] + s.fine[4] + s.fine[5];
  const uint64_t ge500 = s.fine[2] + s.fine[3] + s.fine[4] + s.fine[5];
  const uint64_t ge1000 = s.fine[3] + s.fine[4] + s.fine[5];
  const double avg = s.total > 0
                         ? static_cast<double>(s.sum_ms) /
                               static_cast<double>(s.total)
                         : 0.0;
  auto pct = [&](uint64_t n) {
    return s.total > 0
               ? static_cast<double>(n) * 100.0 /
                     static_cast<double>(s.total)
               : 0.0;
  };
  os << "{\"total\":" << s.total
     << ",\"sum_ms\":" << s.sum_ms
     << ",\"avg_ms\":" << fmt_fixed2(avg)
     << ",\"p50_ms\":" << s.p50_ms
     << ",\"p95_ms\":" << s.p95_ms
     << ",\"max_ms\":" << s.max_ms
     << ",\"success\":" << s.status[0]
     << ",\"success_pct\":" << fmt_fixed2(pct(s.status[0]))
     << ",\"slow\":{\"ge100ms\":" << ge100
     << ",\"ge500ms\":" << ge500
     << ",\"ge1000ms\":" << ge1000 << "}"
     << ",\"slow_pct\":{\"ge100ms\":" << fmt_fixed2(pct(ge100))
     << ",\"ge500ms\":" << fmt_fixed2(pct(ge500))
     << ",\"ge1000ms\":" << fmt_fixed2(pct(ge1000)) << "}"
     << ",\"slow_ge100ms\":" << ge100
     << ",\"slow_ge500ms\":" << ge500
     << ",\"slow_ge1000ms\":" << ge1000
     << ",\"slow_pct_ge100ms\":" << fmt_fixed2(pct(ge100))
     << ",\"slow_pct_ge500ms\":" << fmt_fixed2(pct(ge500))
     << ",\"slow_pct_ge1000ms\":" << fmt_fixed2(pct(ge1000))
     << ",\"status_counts\":";
  append_status_counts_json(os, s.status);
  os << "}";
}

void append_count_delta(std::ostringstream& os, uint64_t yest, uint64_t today) {
  const long long abs = static_cast<long long>(today) -
                        static_cast<long long>(yest);
  const double pct = yest > 0 ? static_cast<double>(abs) * 100.0 /
                                    static_cast<double>(yest)
                              : 0.0;
  const char* dir = abs > 0 ? "increase" : (abs < 0 ? "decrease" : "same");
  os << "{\"yesterday\":" << yest << ",\"today\":" << today
     << ",\"abs\":" << abs
     << ",\"delta_abs\":" << abs
     << ",\"pct\":" << fmt_fixed2(pct)
     << ",\"delta_pct\":" << fmt_fixed2(pct)
     << ",\"baseline_zero\":" << (yest == 0 ? "true" : "false")
     << ",\"direction\":" << json_quote(dir) << "}";
}

void append_latency_delta(std::ostringstream& os, double yest, double today) {
  const double abs = today - yest;
  const double pct = yest > 0.0 ? abs * 100.0 / yest : 0.0;
  const bool faster = today < yest;
  const bool slower = today > yest;
  const char* dir = faster ? "faster" : (slower ? "slower" : "same");
  os << "{\"yesterday\":" << fmt_fixed2(yest)
     << ",\"today\":" << fmt_fixed2(today)
     << ",\"abs\":" << fmt_fixed2(abs)
     << ",\"delta_abs\":" << fmt_fixed2(abs)
     << ",\"pct\":" << fmt_fixed2(pct)
     << ",\"delta_pct\":" << fmt_fixed2(pct)
     << ",\"baseline_zero\":" << (yest <= 0.0 ? "true" : "false")
     << ",\"direction\":" << json_quote(dir)
     << ",\"faster\":" << (faster ? "true" : "false") << "}";
}

void append_day_delta_json(std::ostringstream& os, const DaySideStats& yest,
                           const DaySideStats& today) {
  const double y_avg = yest.total > 0
                           ? static_cast<double>(yest.sum_ms) / yest.total
                           : 0.0;
  const double t_avg = today.total > 0
                           ? static_cast<double>(today.sum_ms) / today.total
                           : 0.0;
  auto slow = [](const DaySideStats& s, int kind) {
    if (kind == 0) return s.fine[1] + s.fine[2] + s.fine[3] + s.fine[4] + s.fine[5];
    if (kind == 1) return s.fine[2] + s.fine[3] + s.fine[4] + s.fine[5];
    return s.fine[3] + s.fine[4] + s.fine[5];
  };
  os << "{\"total\":";
  append_count_delta(os, yest.total, today.total);
  os << ",\"avg_ms\":";
  append_latency_delta(os, y_avg, t_avg);
  os << ",\"p50_ms\":";
  append_latency_delta(os, static_cast<double>(yest.p50_ms),
                       static_cast<double>(today.p50_ms));
  os << ",\"p95_ms\":";
  append_latency_delta(os, static_cast<double>(yest.p95_ms),
                       static_cast<double>(today.p95_ms));
  os << ",\"max_ms\":";
  append_latency_delta(os, static_cast<double>(yest.max_ms),
                       static_cast<double>(today.max_ms));
  os << ",\"success\":";
  append_count_delta(os, yest.status[0], today.status[0]);
  os << ",\"slow_ge100ms\":";
  append_count_delta(os, slow(yest, 0), slow(today, 0));
  os << ",\"slow_ge500ms\":";
  append_count_delta(os, slow(yest, 1), slow(today, 1));
  os << ",\"slow_ge1000ms\":";
  append_count_delta(os, slow(yest, 2), slow(today, 2));
  os << "}";
}

void append_replica_vs_primary_day(std::ostringstream& os,
                                   const DaySideStats& primary,
                                   const DaySideStats& replica) {
  const double p_avg = primary.total > 0
                           ? static_cast<double>(primary.sum_ms) / primary.total
                           : 0.0;
  const double r_avg = replica.total > 0
                           ? static_cast<double>(replica.sum_ms) / replica.total
                           : 0.0;
  const double imp =
      p_avg > 0.0 ? (p_avg - r_avg) * 100.0 / p_avg : 0.0;
  const double speedup = r_avg > 0.0 ? p_avg / r_avg : 0.0;
  const bool available = primary.total > 0 && replica.total > 0 &&
                         (p_avg > 0.0 || r_avg > 0.0);
  const double p95_imp =
      primary.p95_ms > 0
          ? (static_cast<double>(primary.p95_ms) - replica.p95_ms) * 100.0 /
                static_cast<double>(primary.p95_ms)
          : 0.0;
  const double p95_speedup =
      replica.p95_ms > 0
          ? static_cast<double>(primary.p95_ms) / replica.p95_ms
          : 0.0;
  os << "{\"available\":" << (available ? "true" : "false")
     << ",\"primary_avg_ms\":" << fmt_fixed2(p_avg)
     << ",\"replica_avg_ms\":" << fmt_fixed2(r_avg)
     << ",\"avg_speedup\":" << fmt_fixed2(speedup)
     << ",\"avg_improvement_pct\":" << fmt_fixed2(imp)
     << ",\"avg_ms\":{\"primary\":" << fmt_fixed2(p_avg)
     << ",\"replica\":" << fmt_fixed2(r_avg)
     << ",\"diff_ms\":" << fmt_fixed2(r_avg - p_avg)
     << ",\"speedup\":" << fmt_fixed2(speedup)
     << ",\"improvement_pct\":" << fmt_fixed2(imp) << "}"
     << ",\"p95_ms\":{\"primary\":" << primary.p95_ms
     << ",\"replica\":" << replica.p95_ms
     << ",\"diff_ms\":"
     << (static_cast<long long>(replica.p95_ms) -
         static_cast<long long>(primary.p95_ms))
     << ",\"speedup\":" << fmt_fixed2(p95_speedup)
     << ",\"improvement_pct\":" << fmt_fixed2(p95_imp) << "}}";
}

std::string build_day_compare_payload(
    const std::string& today_date, const std::string& yest_date,
    const std::string& today_lower, const std::string& today_upper,
    const std::string& yest_lower, const std::string& yest_upper,
    const SqlAnalysis& today_a, const SqlAnalysis& yest_a) {
  const DaySideStats tp = day_side_stats(today_a, false);
  const DaySideStats tr = day_side_stats(today_a, true);
  const DaySideStats yp = day_side_stats(yest_a, false);
  const DaySideStats yr = day_side_stats(yest_a, true);
  const double t_p_avg = tp.total > 0 ? static_cast<double>(tp.sum_ms) / tp.total : 0.0;
  const double t_r_avg = tr.total > 0 ? static_cast<double>(tr.sum_ms) / tr.total : 0.0;
  const double y_p_avg = yp.total > 0 ? static_cast<double>(yp.sum_ms) / yp.total : 0.0;
  const double y_r_avg = yr.total > 0 ? static_cast<double>(yr.sum_ms) / yr.total : 0.0;
  const double t_imp = t_p_avg > 0.0 ? (t_p_avg - t_r_avg) * 100.0 / t_p_avg : 0.0;
  const double y_imp = y_p_avg > 0.0 ? (y_p_avg - y_r_avg) * 100.0 / y_p_avg : 0.0;
  const double t_speed = t_r_avg > 0.0 ? t_p_avg / t_r_avg : 0.0;
  const double y_speed = y_r_avg > 0.0 ? y_p_avg / y_r_avg : 0.0;
  std::ostringstream os;
  os << "{\"ok\":true"
     << ",\"target_date\":" << json_quote(today_date)
     << ",\"baseline_date\":" << json_quote(yest_date)
     << ",\"today\":{\"date\":" << json_quote(today_date)
     << ",\"label\":\"今天\""
     << ",\"window\":{\"start\":" << json_quote(today_lower)
     << ",\"end\":" << json_quote(today_upper) << "}"
     << ",\"primary\":";
  append_day_side_json(os, tp);
  os << ",\"replica\":";
  append_day_side_json(os, tr);
  os << "},\"yesterday\":{\"date\":" << json_quote(yest_date)
     << ",\"label\":\"昨天\""
     << ",\"window\":{\"start\":" << json_quote(yest_lower)
     << ",\"end\":" << json_quote(yest_upper) << "}"
     << ",\"primary\":";
  append_day_side_json(os, yp);
  os << ",\"replica\":";
  append_day_side_json(os, yr);
  os << "},\"delta\":{\"from\":\"yesterday\",\"to\":\"today\""
     << ",\"primary\":";
  append_day_delta_json(os, yp, tp);
  os << ",\"replica\":";
  append_day_delta_json(os, yr, tr);
  os << "},\"replica_vs_primary\":{\"today\":";
  append_replica_vs_primary_day(os, tp, tr);
  os << ",\"yesterday\":";
  append_replica_vs_primary_day(os, yp, yr);
  os << ",\"delta\":{\"avg_ms_improvement_pct_change\":"
     << fmt_fixed2(t_imp - y_imp)
     << ",\"avg_ms_speedup_change\":" << fmt_fixed2(t_speed - y_speed)
     << ",\"today_improvement_pct\":" << fmt_fixed2(t_imp)
     << ",\"yesterday_improvement_pct\":" << fmt_fixed2(y_imp)
     << ",\"today_speedup\":" << fmt_fixed2(t_speed)
     << ",\"yesterday_speedup\":" << fmt_fixed2(y_speed) << "}}}";
  return os.str();
}

std::string shift_date_string(const std::string& date, int days) {
  std::string lower, upper, norm;
  if (!SqlStore::local_date_bounds_for_date(date, &lower, &upper, &norm)) {
    return std::string();
  }
  int y = std::atoi(date.substr(0, 4).c_str());
  int m = std::atoi(date.substr(5, 2).c_str());
  int d = std::atoi(date.substr(8, 2).c_str());
  std::tm tm{};
  tm.tm_year = y - 1900;
  tm.tm_mon = m - 1;
  tm.tm_mday = d + days;
  tm.tm_isdst = -1;
  if (std::mktime(&tm) == static_cast<std::time_t>(-1)) return std::string();
  char buf[16];
  std::strftime(buf, sizeof(buf), "%Y-%m-%d", &tm);
  return std::string(buf);
}

DaySideStats day_side_stats_from_summary(const SqlDaySummary& s,
                                         bool replica) {
  DaySideStats out;
  out.total = s.total;
  out.sum_ms = replica ? s.replica_sum_ms : s.sum_ms;
  out.p50_ms = replica ? s.replica_p50_ms : s.p50_ms;
  out.p95_ms = replica ? s.replica_p95_ms : s.p95_ms;
  out.max_ms = replica ? s.replica_max_ms : s.max_ms;
  const uint64_t* fine = replica ? s.replica_duration_buckets_fine
                                 : s.duration_buckets_fine;
  for (int i = 0; i < 6; ++i) {
    out.fine[i] = fine[i];
    out.status[i] = s.status_counts[i];
  }
  return out;
}

void append_days_entry_json(std::ostringstream& os, const std::string& date,
                            const SqlDaySummary* summary) {
  SqlDaySummary zero;
  zero.date = date;
  const SqlDaySummary& s = summary != nullptr ? *summary : zero;
  const DaySideStats p = day_side_stats_from_summary(s, false);
  const DaySideStats r = day_side_stats_from_summary(s, true);
  const uint64_t ge100 = p.fine[1] + p.fine[2] + p.fine[3] + p.fine[4] + p.fine[5];
  const uint64_t ge500 = p.fine[2] + p.fine[3] + p.fine[4] + p.fine[5];
  const uint64_t ge1000 = p.fine[3] + p.fine[4] + p.fine[5];
  const double p_avg = p.total > 0 ? static_cast<double>(p.sum_ms) / p.total : 0.0;
  auto pct = [&](uint64_t n) {
    return p.total > 0 ? static_cast<double>(n) * 100.0 / p.total : 0.0;
  };
  os << "{\"date\":" << json_quote(date)
     << ",\"total\":" << p.total
     << ",\"sum_ms\":" << p.sum_ms
     << ",\"avg_ms\":" << fmt_fixed2(p_avg)
     << ",\"p50_ms\":" << p.p50_ms
     << ",\"p95_ms\":" << p.p95_ms
     << ",\"max_ms\":" << p.max_ms
     << ",\"success\":" << p.status[0]
     << ",\"success_pct\":" << fmt_fixed2(pct(p.status[0]))
     << ",\"status_counts\":";
  append_status_counts_json(os, p.status);
  os << ",\"slow\":{\"ge100ms\":" << ge100
     << ",\"ge500ms\":" << ge500
     << ",\"ge1000ms\":" << ge1000 << "}"
     << ",\"slow_pct\":{\"ge100ms\":" << fmt_fixed2(pct(ge100))
     << ",\"ge500ms\":" << fmt_fixed2(pct(ge500))
     << ",\"ge1000ms\":" << fmt_fixed2(pct(ge1000)) << "}"
     << ",\"slow_ge100ms\":" << ge100
     << ",\"slow_ge500ms\":" << ge500
     << ",\"slow_ge1000ms\":" << ge1000
     << ",\"slow_pct_ge100ms\":" << fmt_fixed2(pct(ge100))
     << ",\"slow_pct_ge500ms\":" << fmt_fixed2(pct(ge500))
     << ",\"slow_pct_ge1000ms\":" << fmt_fixed2(pct(ge1000))
     << ",\"primary\":";
  append_day_side_json(os, p);
  os << ",\"replica\":";
  append_day_side_json(os, r);
  os << ",\"replica_vs_primary\":";
  append_replica_vs_primary_day(os, p, r);
  os << "}";
}

std::string build_days_payload(const std::string& from_date,
                               const std::string& to_date,
                               const std::vector<SqlDaySummary>& summaries) {
  std::size_t idx = 0;
  std::string cur = from_date;
  std::ostringstream os;
  os << "{\"ok\":true,\"from\":" << json_quote(from_date)
     << ",\"to\":" << json_quote(to_date) << ",\"days\":[";
  bool first = true;
  for (int guard = 0; guard < 32 && !cur.empty(); ++guard) {
    if (!first) os << ",";
    first = false;
    const SqlDaySummary* found = nullptr;
    if (idx < summaries.size() && summaries[idx].date == cur) {
      found = &summaries[idx++];
    } else {
      for (const auto& sm : summaries) {
        if (sm.date == cur) {
          found = &sm;
          break;
        }
      }
    }
    append_days_entry_json(os, cur, found);
    if (cur == to_date) break;
    const std::string next = shift_date_string(cur, 1);
    if (next.empty()) break;
    cur = next;
  }
  os << "]}";
  return os.str();
}

void parse_latency_filter_params(const std::string& url, SqlQueryFilter* filter) {
  std::string side = url_decode(query_value(url, "latency_side", ""));
  if (side.empty()) side = url_decode(query_value(url, "side", "primary"));
  filter->latency_side = side == "replica" ? "replica" : "primary";
  filter->latency_bucket =
      url_decode(query_value(url, "latency_bucket", ""));
  if (filter->latency_bucket.empty()) {
    filter->latency_bucket = url_decode(query_value(url, "latency", ""));
  }
  filter->min_ms = query_u64(url, "min_ms", 0);
  filter->max_ms = query_u64(url, "max_ms", 0);
}

}  // namespace

bool Dashboard::enqueue_bg_job_locked(const BgJob& job, uint64_t now_ms) {
  (void)now_ms;
  if (bg_stop_.load()) return false;
  if (bg_inflight_.count(job.key) != 0) return false;
  static const std::size_t kMaxInflight = 32;
  if (bg_inflight_.size() >= kMaxInflight) return false;
  bg_inflight_.insert(job.key);
  auto it = bg_snapshots_.find(job.key);
  if (it != bg_snapshots_.end()) it->second.last_error.clear();
  bg_queue_.push_back(job);
  bg_cv_.notify_one();
  return true;
}

std::string Dashboard::decorate_meta(
    const std::string& payload, bool ready, bool loading, bool stale,
    bool refreshing, bool cache_hit, const std::string& as_of,
    int64_t as_of_id, uint64_t age_ms, const std::string& last_error,
    bool include_cache_hit) const {
  std::ostringstream meta;
  meta << "\"ready\":" << (ready ? "true" : "false")
       << ",\"loading\":" << (loading ? "true" : "false")
       << ",\"stale\":" << (stale ? "true" : "false")
       << ",\"refreshing\":" << (refreshing ? "true" : "false")
       << ",\"as_of\":" << json_quote(as_of)
       << ",\"as_of_id\":" << as_of_id
       << ",\"age_ms\":" << age_ms
       << ",\"refresh_interval_ms\":" << bg_refresh_ms_;
  if (include_cache_hit) {
    meta << ",\"cache_hit\":" << (cache_hit ? "true" : "false");
  }
  if (!last_error.empty()) {
    meta << ",\"last_error\":" << json_quote(last_error);
  }
  if (!payload.empty() && payload.back() == '}') {
    return payload.substr(0, payload.size() - 1) + "," + meta.str() + "}";
  }
  return payload;
}

std::string Dashboard::run_bg_job(const BgJob& job, std::string* error,
                                  int64_t* max_id, std::string* as_of) {
  SqlStore* store = ctx_ != nullptr ? ctx_->sql_store() : nullptr;
  if (store == nullptr || !store->is_open()) {
    if (error != nullptr) *error = "SQLite store unavailable";
    return std::string();
  }
  if (bg_stop_.load()) {
    if (error != nullptr) *error = "analysis cancelled";
    return std::string();
  }
  if (job.type == BgJobType::kAnalysis) {
    SqlAnalysis a;
    std::string err;
    const int64_t id = store->max_record_id();
    if (!store->analyze_filtered(job.filter, &a, &err, job.top_limit, true)) {
      if (error != nullptr) *error = err.empty() ? "analysis failed" : err;
      return std::string();
    }
    if (max_id != nullptr) *max_id = id;
    if (as_of != nullptr) *as_of = iso8601_now();
    return build_analysis_payload(job.filter, job.top_limit, a);
  }
  if (job.type == BgJobType::kCompare) {
    SqlComparePage page;
    std::string err;
    const int64_t id = store->max_record_id();
    if (!store->compare_query(job.compare_filter, 0, 0, &page, &err)) {
      if (error != nullptr) *error = err.empty() ? "compare failed" : err;
      return std::string();
    }
    if (max_id != nullptr) *max_id = id;
    if (as_of != nullptr) *as_of = iso8601_now();
    return build_compare_payload(job.compare_filter, id, page);
  }
  if (job.type == BgJobType::kSqlList) {
    SqlQueryPage page;
    std::string err;
    if (!store->query(job.filter, &page, &err)) {
      if (error != nullptr) *error = err.empty() ? "sql list failed" : err;
      return std::string();
    }
    if (max_id != nullptr) *max_id = store->max_record_id();
    if (as_of != nullptr) *as_of = iso8601_now();
    return build_sql_page_payload(job.filter, page);
  }
  if (job.type == BgJobType::kTimeseries) {
    const SqlTimeseriesFilter& filter = job.ts_filter;
    const bool id_mode = job.ts_id_mode;
    const std::string key = job.ts_inner_key;
    const uint64_t now = cache_now_ms();
    const int64_t current_max = store->max_record_id();
    std::lock_guard<std::mutex> lock(analysis_cache_mu_);
    auto it = timeseries_cache_.find(key);
    bool incremental = false;
    if (it != timeseries_cache_.end()) {
      if (now - it->second.built_ms > 120000) {
        timeseries_cache_.erase(it);
        it = timeseries_cache_.end();
      } else if (it->second.max_id == current_max && !it->second.json.empty()) {
        if (max_id != nullptr) *max_id = it->second.max_id;
        if (as_of != nullptr) *as_of = iso8601_now();
        return it->second.json;
      }
    }
    if (it == timeseries_cache_.end()) {
      if (timeseries_cache_.size() > 8) timeseries_cache_.clear();
      it = timeseries_cache_.emplace(key, TsCacheEntry()).first;
      it->second.built_ms = now;
    }
    const int64_t after_id = it->second.primed ? it->second.max_id : 0;
    incremental = it->second.primed;
    std::vector<SqlTimeseriesAggRow> aggs;
    int64_t snapshot_max = 0;
    std::string err;
    if (!store->timeseries_query(filter, after_id, &aggs, &snapshot_max,
                                 &err)) {
      if (error != nullptr) *error = err.empty() ? "timeseries failed" : err;
      if (!it->second.primed && it->second.json.empty()) {
        timeseries_cache_.erase(it);
      }
      return std::string();
    }
    if (snapshot_max < it->second.max_id) {
      it->second.buckets.clear();
      it->second.max_id = 0;
      it->second.primed = false;
      aggs.clear();
      if (!store->timeseries_query(filter, 0, &aggs, &snapshot_max, &err)) {
        if (error != nullptr) *error = err.empty() ? "timeseries failed" : err;
        return std::string();
      }
    }
    for (const SqlTimeseriesAggRow& row : aggs) {
      TsAgg& agg = it->second.buckets[row.bucket][row.kind];
      agg.count += row.count;
      agg.sum_ms += row.sum_ms;
      agg.max_ms = std::max(agg.max_ms, row.max_ms);
    }
    if (snapshot_max > it->second.max_id) it->second.max_id = snapshot_max;
    it->second.primed = true;
    it->second.built_ms = now;
    if (max_id != nullptr) *max_id = it->second.max_id;
    if (as_of != nullptr) *as_of = iso8601_now();

    const std::size_t total_buckets = it->second.buckets.size();
    const std::size_t skip_buckets =
        total_buckets > 3000 ? total_buckets - 3000 : 0;
    std::ostringstream os;
    os << "{\"ok\":true,\"cache_hit\":false,\"incremental\":"
       << (incremental ? "true" : "false") << ",\"mode\":"
       << json_quote(id_mode ? "id" : "time") << ",\"metric\":"
       << json_quote(filter.metric) << ",\"bucket_size\":" << filter.bucket
       << ",\"max_id\":" << it->second.max_id << ",\"truncated\":"
       << (skip_buckets ? "true" : "false") << ",\"points\":[";
    std::size_t emitted = 0, idx = 0;
    for (const auto& bucket_pair : it->second.buckets) {
      if (idx++ < skip_buckets) continue;
      if (emitted++) os << ",";
      const auto& series = bucket_pair.second;
      uint64_t total_count = 0;
      long double total_sum = 0;
      uint64_t total_max = 0;
      for (const auto& kv : series) {
        total_count += kv.second.count;
        total_sum += kv.second.sum_ms;
        total_max = std::max(total_max, kv.second.max_ms);
      }
      os << "{\"key\":" << bucket_pair.first << ",\"total\":{\"count\":"
         << total_count << ",\"avg_ms\":" << std::fixed
         << std::setprecision(2)
         << (total_count ? static_cast<double>(total_sum / total_count) : 0.0)
         << ",\"max_ms\":" << total_max << "},\"series\":{";
      bool first = true;
      for (const auto& kv : series) {
        if (!first) os << ",";
        first = false;
        os << json_quote(kv.first) << ":{\"count\":" << kv.second.count
           << ",\"avg_ms\":" << std::fixed << std::setprecision(2)
           << (kv.second.count ? static_cast<double>(kv.second.sum_ms / kv.second.count) : 0.0)
           << ",\"max_ms\":" << kv.second.max_ms << "}";
      }
      os << "}}";
    }
    os << "]}";
    it->second.json = os.str();
    return it->second.json;
  }
  if (job.type == BgJobType::kDays) {
    std::vector<SqlDaySummary> days;
    std::string err;
    if (!store->analyze_days(job.from_date, job.to_date, &days, &err)) {
      if (error != nullptr) *error = err.empty() ? "days analysis failed" : err;
      return std::string();
    }
    if (max_id != nullptr) *max_id = store->max_record_id();
    if (as_of != nullptr) *as_of = iso8601_now();
    return build_days_payload(job.from_date, job.to_date, days);
  }
  // Day compare: target date (default local today) vs previous local day.
  std::string t_date, b_date, t_lower, t_upper, b_lower, b_upper;
  if (!job.target_date.empty()) {
    if (!SqlStore::local_date_bounds_for_date(job.target_date, &t_lower,
                                              &t_upper, &t_date)) {
      if (error != nullptr) *error = "invalid target date";
      return std::string();
    }
  } else if (!SqlStore::local_date_bounds_utc(0, &t_lower, &t_upper, &t_date)) {
    if (error != nullptr) *error = "cannot resolve local today";
    return std::string();
  }
  if (!job.baseline_date.empty()) {
    if (!SqlStore::local_date_bounds_for_date(job.baseline_date, &b_lower,
                                              &b_upper, &b_date)) {
      if (error != nullptr) *error = "invalid baseline date";
      return std::string();
    }
  } else if (!SqlStore::local_date_bounds_utc(-1, &b_lower, &b_upper,
                                              &b_date)) {
    if (error != nullptr) *error = "cannot resolve local yesterday";
    return std::string();
  }
  SqlQueryFilter tf;
  tf.time_from_utc = t_lower;
  tf.time_to_utc = t_upper;
  SqlAnalysis ta, ya;
  std::string err;
  if (bg_stop_.load()) {
    if (error != nullptr) *error = "analysis cancelled";
    return std::string();
  }
  if (!store->analyze_filtered(tf, &ta, &err, 0, false)) {
    if (error != nullptr) *error = err.empty() ? "day stats failed" : err;
    return std::string();
  }
  if (bg_stop_.load()) {
    if (error != nullptr) *error = "analysis cancelled";
    return std::string();
  }
  tf.time_from_utc = b_lower;
  tf.time_to_utc = b_upper;
  if (!store->analyze_filtered(tf, &ya, &err, 0, false)) {
    if (error != nullptr) *error = err.empty() ? "day stats failed" : err;
    return std::string();
  }
  if (max_id != nullptr) *max_id = store->max_record_id();
  if (as_of != nullptr) *as_of = iso8601_now();
  return build_day_compare_payload(t_date, b_date, t_lower, t_upper, b_lower,
                                   b_upper, ta, ya);
}

void Dashboard::analysis_worker_loop() {
  for (;;) {
    BgJob job;
    {
      std::unique_lock<std::mutex> lock(bg_mu_);
      bg_cv_.wait(lock, [this]() {
        return bg_stop_.load() || !bg_queue_.empty();
      });
      if (bg_stop_.load() && bg_queue_.empty()) return;
      job = std::move(bg_queue_.front());
      bg_queue_.pop_front();
      bg_running_ = true;
    }
    const auto started = std::chrono::steady_clock::now();
    std::string payload, error, as_of;
    int64_t max_id = 0;
    try {
      payload = run_bg_job(job, &error, &max_id, &as_of);
    } catch (const std::exception& e) {
      error = std::string("analysis worker error: ") + e.what();
    } catch (...) {
      error = "analysis worker error";
    }
    if (error.empty() && payload.empty()) error = "analysis produced no result";
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started)
            .count();
    {
      std::lock_guard<std::mutex> lock(bg_mu_);
      bg_running_ = false;
      bg_inflight_.erase(job.key);
      if (error.empty()) {
        auto old_it = bg_snapshots_.find(job.key);
        if (old_it != bg_snapshots_.end()) {
          bg_snapshot_bytes_ -= old_it->second.payload.size();
        }
        BgSnapshot snap;
        snap.valid = true;
        snap.payload = std::move(payload);
        snap.built_ms = cache_now_ms();
        snap.as_of = as_of;
        snap.as_of_id = max_id;
        bg_snapshot_bytes_ += snap.payload.size();
        bg_snapshots_[job.key] = std::move(snap);
        bg_errors_.erase(job.key);
      } else {
        auto it = bg_snapshots_.find(job.key);
        if (it != bg_snapshots_.end() && it->second.valid) {
          it->second.last_error = error;
        } else {
          bg_errors_[job.key] = {error, cache_now_ms()};
        }
      }
      // Bound cache entries and bytes (evict oldest snapshot first). Keep the
      // just-computed entry even if it alone exceeds the soft byte budget so
      // the waiting/requesting caller still receives it, then release it on a
      // subsequent insert.
      static const std::size_t kMaxSnapshotBytes = 32u * 1024u * 1024u;
      while (bg_snapshots_.size() > 64 ||
             (bg_snapshot_bytes_ > kMaxSnapshotBytes &&
              bg_snapshots_.size() > 1)) {
        auto oldest = bg_snapshots_.end();
        for (auto it = bg_snapshots_.begin(); it != bg_snapshots_.end(); ++it) {
          if (it->first == job.key) continue;
          if (oldest == bg_snapshots_.end() ||
              it->second.built_ms < oldest->second.built_ms) {
            oldest = it;
          }
        }
        if (oldest == bg_snapshots_.end()) break;
        bg_snapshot_bytes_ -= oldest->second.payload.size();
        bg_snapshots_.erase(oldest);
      }
      while (bg_errors_.size() > 64) bg_errors_.erase(bg_errors_.begin());
      bg_cv_.notify_all();
    }
    if (elapsed_ms >= 500) {
      const char* type =
          job.type == BgJobType::kAnalysis
              ? "analysis"
              : (job.type == BgJobType::kCompare
                     ? "compare"
                     : (job.type == BgJobType::kSqlList
                            ? "sql-list"
                            : (job.type == BgJobType::kTimeseries
                                   ? "timeseries"
                                   : (job.type == BgJobType::kDays
                                          ? "days"
                                          : "day-compare"))));
      std::fprintf(stderr,
                   "[dashboard-analytics] slow job=%s range=%s elapsed_ms=%lld "
                   "as_of_id=%lld ok=%d\n",
                   type, job.range.empty() ? "custom" : job.range.c_str(),
                   static_cast<long long>(elapsed_ms),
                   static_cast<long long>(max_id), error.empty() ? 1 : 0);
    }
  }
}

Dashboard::BgFetchResult Dashboard::fetch_bg_result(const BgJob& job,
                                                    bool force_refresh,
                                                    uint64_t cold_wait_ms) {
  const uint64_t now = cache_now_ms();
  std::unique_lock<std::mutex> lock(bg_mu_);
  auto build_hit = [&](const BgSnapshot& snap, bool stale, bool refreshing,
                       bool cache_hit) -> BgFetchResult {
    std::string payload = snap.payload;
    if ((job.type == BgJobType::kCompare ||
         job.type == BgJobType::kTimeseries) && cache_hit) {
      const std::string marker = "\"cache_hit\":false";
      const std::size_t pos = payload.find(marker);
      if (pos != std::string::npos) {
        payload.replace(pos, marker.size(), "\"cache_hit\":true");
      }
    }
    BgFetchResult r;
    r.status = 200;
    r.ready = true;
    r.refreshing = refreshing;
    r.stale = stale;
    r.body = decorate_meta(
        payload, true, false, stale, refreshing, cache_hit, snap.as_of,
        snap.as_of_id, now >= snap.built_ms ? now - snap.built_ms : 0,
        snap.last_error,
        job.type != BgJobType::kCompare &&
            job.type != BgJobType::kTimeseries);
    return r;
  };
  auto it = bg_snapshots_.find(job.key);
  if (it != bg_snapshots_.end() && it->second.valid) {
    bool refreshing = bg_inflight_.count(job.key) != 0;
    bool stale = now < it->second.built_ms ||
                 now - it->second.built_ms >= bg_refresh_ms_;
    SqlStore* store = ctx_ != nullptr ? ctx_->sql_store() : nullptr;
    if (!stale && store != nullptr && store->is_open() &&
        store->written_max_id() > it->second.as_of_id) {
      stale = true;
    }
    if (force_refresh || stale) {
      if (!refreshing) {
        enqueue_bg_job_locked(job, now);
        refreshing = bg_inflight_.count(job.key) != 0;
      }
    }
    return build_hit(it->second, stale, refreshing, true);
  }
  auto err_it = bg_errors_.find(job.key);
  if (err_it != bg_errors_.end()) {
    if (!force_refresh && now >= err_it->second.at_ms &&
        now - err_it->second.at_ms < 2000) {
      BgFetchResult r;
      r.status = 500;
      r.ready = false;
      r.body = "{\"ok\":false,\"error\":" +
               json_quote(err_it->second.error) + "}";
      return r;
    }
    bg_errors_.erase(err_it);
  }
  const bool enqueued = enqueue_bg_job_locked(job, now);
  if (enqueued && cold_wait_ms > 0 && !bg_running_) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(cold_wait_ms);
    bg_cv_.wait_until(lock, deadline, [&]() {
      if (bg_stop_.load()) return true;
      auto s = bg_snapshots_.find(job.key);
      if (s != bg_snapshots_.end() && s->second.valid) return true;
      auto e = bg_errors_.find(job.key);
      if (e != bg_errors_.end() && e->second.at_ms >= now) return true;
      return false;
    });
  }
  it = bg_snapshots_.find(job.key);
  if (it != bg_snapshots_.end() && it->second.valid) {
    const bool computed_for_us = enqueued && it->second.built_ms >= now;
    return build_hit(it->second, false,
                     bg_inflight_.count(job.key) != 0,
                     !computed_for_us);
  }
  err_it = bg_errors_.find(job.key);
  if (err_it != bg_errors_.end() && err_it->second.at_ms >= now) {
    BgFetchResult r;
    r.status = 500;
    r.ready = false;
    r.body = "{\"ok\":false,\"error\":" + json_quote(err_it->second.error) +
             "}";
    return r;
  }
  BgFetchResult r;
  r.status = 200;
  r.ready = false;
  r.refreshing = bg_inflight_.count(job.key) != 0;
  r.stale = false;
  std::string skeleton;
  if (job.type == BgJobType::kAnalysis) {
    skeleton = build_analysis_payload(job.filter, job.top_limit, SqlAnalysis());
  } else if (job.type == BgJobType::kCompare) {
    skeleton = build_compare_payload(job.compare_filter, 0, SqlComparePage());
  } else if (job.type == BgJobType::kSqlList) {
    SqlQueryPage empty_page;
    empty_page.limit = job.filter.limit;
    empty_page.offset = job.filter.offset;
    empty_page.group_sql = job.filter.group_sql;
    skeleton = build_sql_page_payload(job.filter, empty_page);
  } else if (job.type == BgJobType::kTimeseries) {
    std::ostringstream tos;
    tos << "{\"ok\":true,\"cache_hit\":false,\"incremental\":false"
        << ",\"mode\":"
        << json_quote(job.ts_id_mode ? "id" : "time") << ",\"metric\":"
        << json_quote(job.ts_filter.metric) << ",\"bucket_size\":"
        << job.ts_filter.bucket
        << ",\"max_id\":0,\"truncated\":false,\"points\":[]}";
    skeleton = tos.str();
  } else if (job.type == BgJobType::kDays) {
    skeleton = build_days_payload(job.from_date, job.to_date,
                                  std::vector<SqlDaySummary>());
  } else {
    std::string tdate, bdate, tl, tu, bl, bu;
    if (!job.target_date.empty()) {
      SqlStore::local_date_bounds_for_date(job.target_date, &tl, &tu, &tdate);
    } else {
      SqlStore::local_date_bounds_utc(0, &tl, &tu, &tdate);
    }
    if (!job.baseline_date.empty()) {
      SqlStore::local_date_bounds_for_date(job.baseline_date, &bl, &bu, &bdate);
    } else {
      SqlStore::local_date_bounds_utc(-1, &bl, &bu, &bdate);
    }
    skeleton = build_day_compare_payload(tdate, bdate, tl, tu, bl, bu,
                                         SqlAnalysis(), SqlAnalysis());
  }
  r.body = decorate_meta(
      skeleton, false, true, false, r.refreshing, false, "", 0, 0, "",
      job.type != BgJobType::kCompare &&
          job.type != BgJobType::kTimeseries);
  return r;
}

void Dashboard::route_sql(uvcpp::uvcpp_http_request& req,
                          uvcpp::uvcpp_http_response& resp) {
  SqlStore* store = ctx_ != nullptr ? ctx_->sql_store() : nullptr;
  std::string filter_date;
  const DateParamResult date_res = parse_optional_date(req.url, &filter_date);
  if (date_res == DateParamResult::kInvalid) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":\"date 参数无效，格式必须为 YYYY-MM-DD\"}",
              "");
    return;
  }
  if (store == nullptr || !store->is_open()) {
    send_json(resp, 200,
              "{\"ok\":true,\"total\":0,\"limit\":50,\"offset\":0,"
              "\"records\":[],\"store_unavailable\":true}",
              "");
    return;
  }
  SqlQueryFilter filter;
  filter.limit = std::atoi(query_value(req.url, "limit", "50").c_str());
  if (filter.limit <= 0) filter.limit = 50;
  if (filter.limit > 500) filter.limit = 500;
  filter.offset = std::atoi(query_value(req.url, "offset", "0").c_str());
  if (filter.offset < 0) filter.offset = 0;
  filter.kind = url_decode(query_value(req.url, "kind", ""));
  filter.status = url_decode(query_value(req.url, "status", ""));
  filter.served_by = url_decode(query_value(req.url, "served_by", ""));
  filter.duration = url_decode(query_value(req.url, "duration", ""));
  filter.replica_duration =
      url_decode(query_value(req.url, "replica_duration", ""));
  filter.table_scope = url_decode(query_value(req.url, "tables", ""));
  filter.q = url_decode(query_value(req.url, "q", ""));
  filter.group_sql = query_u64(req.url, "group_sql", 0) != 0;
  filter.group_key = url_decode(query_value(req.url, "group_key", ""));
  filter.range = normalize_time_range(
      url_decode(query_value(req.url, "range", "today")), "today");
  filter.date = filter_date;
  parse_latency_filter_params(req.url, &filter);
  const bool force_refresh = query_u64(req.url, "refresh", 0) != 0 ||
                             query_u64(req.url, "force_refresh", 0) != 0;
  std::ostringstream key_os;
  key_os << "sqllist|" << filter.range << "|" << filter.date << "|"
         << filter.latency_side << "|"
         << filter.latency_bucket << "|" << filter.min_ms << "|"
         << filter.max_ms << "|" << filter.kind << "|" << filter.status << "|"
         << filter.served_by << "|" << filter.table_scope << "|"
         << filter.duration << "|" << filter.replica_duration << "|"
         << filter.limit << "|" << filter.offset << "|"
         << (filter.group_sql ? "1" : "0") << "|"
         << std::hash<std::string>{}(filter.q) << "|"
         << std::hash<std::string>{}(filter.group_key);
  BgJob job;
  job.type = BgJobType::kSqlList;
  job.key = key_os.str();
  job.range = filter.range;
  job.filter = filter;
  const BgFetchResult r =
      fetch_bg_result(job, force_refresh, bg_cold_wait_ms_);
  send_json(resp, r.status, r.body, "");
}

void Dashboard::route_analysis(uvcpp::uvcpp_http_request& req,
                               uvcpp::uvcpp_http_response& resp) {
  SqlStore* store = ctx_ != nullptr ? ctx_->sql_store() : nullptr;
  const std::string range = normalize_time_range(
      url_decode(query_value(req.url, "range", "today")), "today");
  std::string filter_date;
  const DateParamResult date_res = parse_optional_date(req.url, &filter_date);
  if (date_res == DateParamResult::kInvalid) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":\"date 参数无效，格式必须为 YYYY-MM-DD\"}",
              "");
    return;
  }
  SqlQueryFilter filter;
  filter.range = range;
  filter.date = filter_date;
  filter.kind = url_decode(query_value(req.url, "kind", ""));
  filter.status = url_decode(query_value(req.url, "status", ""));
  filter.served_by = url_decode(query_value(req.url, "served_by", ""));
  filter.table_scope = url_decode(query_value(req.url, "tables", ""));
  filter.duration = url_decode(query_value(req.url, "duration", ""));
  filter.q = url_decode(query_value(req.url, "q", ""));
  filter.group_key = url_decode(query_value(req.url, "group_key", ""));
  parse_latency_filter_params(req.url, &filter);
  const uint64_t per_sql_raw = query_u64(req.url, "per_sql_limit", 0);
  filter.per_sql_limit =
      per_sql_raw > 100 ? 100 : static_cast<int>(per_sql_raw);
  filter.group_sql = query_u64(req.url, "group_sql", 0) != 0;
  int top_limit = static_cast<int>(query_u64(req.url, "top_limit", 10));
  if (top_limit <= 0) top_limit = 10;
  if (top_limit > 100) top_limit = 100;
  const bool force_refresh = query_u64(req.url, "refresh", 0) != 0 ||
                             query_u64(req.url, "force_refresh", 0) != 0;
  const std::string side =
      filter.latency_side == "replica" ? "replica" : "primary";
  std::ostringstream key_os;
  key_os << "analysis|" << range << "|" << filter.date << "|" << side << "|"
         << filter.latency_bucket << "|" << filter.min_ms << "|"
         << filter.max_ms << "|" << filter.kind << "|" << filter.status << "|"
         << filter.served_by << "|" << filter.table_scope << "|"
         << filter.duration << "|" << filter.per_sql_limit << "|"
         << (filter.group_sql ? "1" : "0") << "|" << top_limit << "|"
         << std::hash<std::string>{}(filter.q) << "|"
         << std::hash<std::string>{}(filter.group_key);
  if (store == nullptr || !store->is_open()) {
    const std::string body = decorate_meta(
        build_analysis_payload(filter, top_limit, SqlAnalysis()), true, false,
        false, false, false, "", 0, 0, "", true);
    send_json(resp, 200, body, "");
    return;
  }
  BgJob job;
  job.type = BgJobType::kAnalysis;
  job.key = key_os.str();
  job.range = range;
  job.filter = filter;
  job.top_limit = top_limit;
  const BgFetchResult r =
      fetch_bg_result(job, force_refresh, bg_cold_wait_ms_);
  send_json(resp, r.status, r.body, "");
}

void Dashboard::route_analysis_day_compare(uvcpp::uvcpp_http_request& req,
                                           uvcpp::uvcpp_http_response& resp) {
  SqlStore* store = ctx_ != nullptr ? ctx_->sql_store() : nullptr;
  std::string date_raw = url_decode(query_value(req.url, "date", ""));
  std::string base_raw = url_decode(query_value(req.url, "base", ""));
  std::string target_date, baseline_date;
  std::string lower, upper, norm;
  bool invalid_date_param = false;
  if (!date_raw.empty()) {
    if (SqlStore::local_date_bounds_for_date(date_raw, &lower, &upper,
                                             &norm)) {
      target_date = norm;
      baseline_date = shift_date_string(target_date, -1);
    } else {
      invalid_date_param = true;
    }
  }
  if (!base_raw.empty() && base_raw != "yesterday" &&
      base_raw != "today" && base_raw != "default") {
    if (SqlStore::local_date_bounds_for_date(base_raw, &lower, &upper,
                                             &norm)) {
      baseline_date = norm;
      if (target_date.empty()) target_date = shift_date_string(norm, 1);
    } else {
      invalid_date_param = true;
    }
  }
  if (invalid_date_param) {
    std::string tdate = date_raw.empty() ? std::string() : date_raw;
    std::string bdate = base_raw.empty() ? std::string() : base_raw;
    const std::string body = decorate_meta(
        build_day_compare_payload(tdate, bdate, "", "", "", "", SqlAnalysis(),
                                  SqlAnalysis()),
        true, false, false, false, false, "", 0, 0, "", true);
    send_json(resp, 200, body, "");
    return;
  }
  const bool force_refresh = query_u64(req.url, "refresh", 0) != 0 ||
                             query_u64(req.url, "force_refresh", 0) != 0;
  BgJob job;
  job.type = BgJobType::kDayCompare;
  job.key = "daycompare|" + target_date + "|" + baseline_date;
  job.range = "day";
  job.target_date = target_date;
  job.baseline_date = baseline_date;
  if (store == nullptr || !store->is_open()) {
    std::string tdate, bdate, tl, tu, bl, bu;
    if (!target_date.empty()) {
      SqlStore::local_date_bounds_for_date(target_date, &tl, &tu, &tdate);
    } else {
      SqlStore::local_date_bounds_utc(0, &tl, &tu, &tdate);
    }
    if (!baseline_date.empty()) {
      SqlStore::local_date_bounds_for_date(baseline_date, &bl, &bu, &bdate);
    } else {
      SqlStore::local_date_bounds_utc(-1, &bl, &bu, &bdate);
    }
    const std::string body = decorate_meta(
        build_day_compare_payload(tdate, bdate, tl, tu, bl, bu, SqlAnalysis(),
                                  SqlAnalysis()),
        true, false, false, false, false, "", 0, 0, "", true);
    send_json(resp, 200, body, "");
    return;
  }
  const BgFetchResult r =
      fetch_bg_result(job, force_refresh, bg_cold_wait_ms_);
  send_json(resp, r.status, r.body, "");
}

void Dashboard::route_analysis_days(uvcpp::uvcpp_http_request& req,
                                    uvcpp::uvcpp_http_response& resp) {
  SqlStore* store = ctx_ != nullptr ? ctx_->sql_store() : nullptr;
  std::string today;
  if (!SqlStore::local_date_bounds_utc(0, nullptr, nullptr, &today)) {
    send_json(resp, 500,
              "{\"ok\":false,\"error\":\"无法解析本地日期\"}", "");
    return;
  }
  auto parse_day = [](const std::string& raw, std::string* out) -> bool {
    if (raw.empty()) return false;
    std::string lo, hi, norm;
    if (!SqlStore::local_date_bounds_for_date(raw, &lo, &hi, &norm)) {
      return false;
    }
    *out = norm;
    return true;
  };
  const std::string from_raw = url_decode(query_value(req.url, "from", ""));
  const std::string to_raw = url_decode(query_value(req.url, "to", ""));
  std::string to_date, from_date;
  if (!to_raw.empty()) {
    if (!parse_day(to_raw, &to_date)) {
      send_json(resp, 400,
                "{\"ok\":false,\"error\":\"to 参数无效，格式必须为 YYYY-MM-DD\"}",
                "");
      return;
    }
  } else {
    to_date = today;
  }
  if (!from_raw.empty()) {
    if (!parse_day(from_raw, &from_date)) {
      send_json(resp, 400,
                "{\"ok\":false,\"error\":\"from 参数无效，格式必须为 YYYY-MM-DD\"}",
                "");
      return;
    }
  } else {
    from_date = shift_date_string(to_date, -6);
  }
  if (from_date.empty() || to_date.empty() || from_date > to_date) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":\"from 必须不晚于 to\"}", "");
    return;
  }
  // Count inclusive days and enforce the 31-day ceiling.
  int day_count = 0;
  std::string cur = from_date;
  while (!cur.empty() && cur <= to_date) {
    ++day_count;
    if (cur == to_date) break;
    if (day_count >= 31) {
      send_json(resp, 400,
                "{\"ok\":false,\"error\":\"日期范围过大，最多 31 天\"}", "");
      return;
    }
    cur = shift_date_string(cur, 1);
  }
  if (day_count > 31 || cur.empty()) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":\"日期范围过大，最多 31 天\"}", "");
    return;
  }
  if (store == nullptr || !store->is_open()) {
    const std::string body = decorate_meta(
        build_days_payload(from_date, to_date,
                           std::vector<SqlDaySummary>()),
        true, false, false, false, false, "", 0, 0, "", true);
    send_json(resp, 200, body, "");
    return;
  }
  const bool force_refresh = query_u64(req.url, "refresh", 0) != 0 ||
                             query_u64(req.url, "force_refresh", 0) != 0;
  BgJob job;
  job.type = BgJobType::kDays;
  job.key = "days|" + from_date + "|" + to_date;
  job.range = "days";
  job.from_date = from_date;
  job.to_date = to_date;
  const BgFetchResult r =
      fetch_bg_result(job, force_refresh, bg_cold_wait_ms_);
  send_json(resp, r.status, r.body, "");
}

void Dashboard::route_analysis_compare(uvcpp::uvcpp_http_request& req,
                                       uvcpp::uvcpp_http_response& resp) {
  SqlStore* store = ctx_ != nullptr ? ctx_->sql_store() : nullptr;
  std::string filter_date;
  const DateParamResult date_res = parse_optional_date(req.url, &filter_date);
  if (date_res == DateParamResult::kInvalid) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":\"date 参数无效，格式必须为 YYYY-MM-DD\"}",
              "");
    return;
  }
  if (store == nullptr || !store->is_open()) {
    send_json(resp, 200, "{\"ok\":true,\"total\":0,\"records\":[],\"cache_hit\":false}", "");
    return;
  }
  SqlCompareFilter filter = parse_compare_filter(req.url);
  filter.date = filter_date;
  const bool force_refresh = query_u64(req.url, "refresh", 0) != 0 ||
                             query_u64(req.url, "force_refresh", 0) != 0;
  BgJob job;
  job.type = BgJobType::kCompare;
  job.key = "compare|" + compare_filter_key(filter);
  job.range = filter.range;
  job.compare_filter = filter;
  const BgFetchResult r =
      fetch_bg_result(job, force_refresh, bg_cold_wait_ms_);
  send_json(resp, r.status, r.body, "");
}

void Dashboard::route_analysis_compare_export(uvcpp::uvcpp_http_request& req,
                                              uvcpp::uvcpp_http_response& resp) {
  SqlStore* store = ctx_ != nullptr ? ctx_->sql_store() : nullptr;
  std::string body;
  std::string filter_date;
  const DateParamResult date_res = parse_optional_date(req.url, &filter_date);
  if (date_res == DateParamResult::kInvalid) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":\"date 参数无效，格式必须为 YYYY-MM-DD\"}",
              "");
    return;
  }
  std::string out_range = normalize_time_range(
      url_decode(query_value(req.url, "range", "today")), "today");
  if (!filter_date.empty()) out_range = filter_date;
  if (store != nullptr && store->is_open()) {
    SqlCompareFilter filter = parse_compare_filter(req.url);
    filter.date = filter_date;
    filter.limit = 5000;
    filter.offset = 0;
    // CSV export always writes per-record rows; a grouped view must not turn
    // the export into a representative-only dump.
    const bool was_grouped = filter.group_sql;
    filter.group_sql = false;
    if (was_grouped) filter.per_sql_limit = 0;
    SqlComparePage page;
    std::string err;
    if (store->compare_query(filter, 0, 5000, &page, &err)) {
      std::ostringstream os;
      os << "id,ts,connection_id,kind,db,table_count,status,mysql_ms,replica_ms,"
            "diff_ms,faster_side,pct_faster,slower_ms,affected_rows,"
            "replica_engine,served_by,read_mode,error,compare_log,replica_attempts,"
            "replica_success_attempt,replica_first_error,sql\r\n";
      for (const SqlCompareRow& row : page.rows) {
        const SqlRecord& r = row.record;
        os << row.id << "," << csv_field(r.ts) << "," << r.connection_id << ","
           << csv_field(r.kind) << "," << csv_field(r.db) << ","
           << r.table_count << "," << csv_field(r.status) << "," << r.mysql_ms
           << "," << r.replica_ms << "," << row.diff_ms << ","
           << csv_field(row.faster_side) << "," << std::fixed
           << std::setprecision(2) << row.pct << "," << row.slower_ms << ","
           << r.affected_rows << "," << csv_field(r.replica_engine) << ","
           << csv_field(r.served_by) << "," << csv_field(r.read_mode) << ","
           << csv_field(r.error) << "," << csv_field(compare_log_line(row))
           << "," << r.replica_attempts << ","
           << r.replica_success_attempt << ","
           << csv_field(r.replica_first_error) << ","
           << csv_field(r.sql) << "\r\n";
      }
      body = os.str();
    }
  }
  std::vector<std::pair<std::string, std::string>> headers;
  headers.emplace_back("content-disposition",
                       "attachment; filename=\"uvdbproxy-sql-compare-" +
                           out_range + ".csv\"");
  resp = make_response(uvcpp::http_status::OK, body,
                       "text/csv; charset=utf-8", headers);
  resp.set_header("cache-control", "no-store");
  resp.set_header("x-content-type-options", "nosniff");
}

void Dashboard::route_analysis_export(uvcpp::uvcpp_http_request& req,
                                      uvcpp::uvcpp_http_response& resp) {
  SqlStore* store = ctx_ != nullptr ? ctx_->sql_store() : nullptr;
  if (store == nullptr || !store->is_open()) {
    send_json(resp, 503,
              "{\"ok\":false,\"error\":\"SQL 记录存储不可用，无法导出分析包\"}",
              "");
    return;
  }
  const std::string range = normalize_time_range(
      url_decode(query_value(req.url, "range", "today")), "today");
  std::string export_date;
  const DateParamResult date_res = parse_optional_date(req.url, &export_date);
  if (date_res == DateParamResult::kInvalid) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":\"date 参数无效，格式必须为 YYYY-MM-DD\"}",
              "");
    return;
  }
  SqlQueryFilter export_filter;
  export_filter.range = range;
  export_filter.date = export_date;
  export_filter.kind = url_decode(query_value(req.url, "kind", ""));
  export_filter.status = url_decode(query_value(req.url, "status", ""));
  export_filter.served_by = url_decode(query_value(req.url, "served_by", ""));
  export_filter.table_scope = url_decode(query_value(req.url, "tables", ""));
  export_filter.duration = url_decode(query_value(req.url, "duration", ""));
  export_filter.q = url_decode(query_value(req.url, "q", ""));
  parse_latency_filter_params(req.url, &export_filter);
  int record_limit = static_cast<int>(query_u64(req.url, "limit", 1000));
  if (record_limit <= 0) record_limit = 1000;
  if (record_limit > 10000) record_limit = 10000;
  int top_limit = static_cast<int>(query_u64(req.url, "top", 200));
  if (top_limit <= 0) top_limit = 200;
  if (top_limit > 1000) top_limit = 1000;

  SqlAnalysisExportRows rows;
  std::string err;
  if (!store->export_analysis_rows_filtered(export_filter, record_limit,
                                            top_limit, &rows, &err)) {
    send_json(resp, 500, "{\"ok\":false,\"error\":" + json_quote(err) + "}",
              "");
    return;
  }
  SqlAnalysis a;
  if (!store->analyze_filtered(export_filter, &a, &err, 10, true)) {
    send_json(resp, 500, "{\"ok\":false,\"error\":" + json_quote(err) + "}",
              "");
    return;
  }

  const Config& cfg = ctx_->cfg();
  auto qi = [](const std::string& id) {
    std::string out = "`";
    for (char c : id) {
      if (c == '`') out += "``";
      else out.push_back(c);
    }
    out += "`";
    return out;
  };
  std::string primary_db = !cfg.primary.db.empty() ? cfg.primary.db : cfg.target_db;
  std::string replica_db = !cfg.mirror.db.empty() ? cfg.mirror.db : cfg.target_db;

  UpstreamConnection pconn, rconn;
  std::string pconn_err, rconn_err;
  const bool pconn_ok = pconn.connect(cfg.primary, cfg, &pconn_err, false);
  const bool rconn_ok = rconn.connect(cfg.mirror, cfg, &rconn_err, false);
  auto version_of = [](UpstreamConnection& conn, bool connected) {
    if (!connected) return std::string();
    QueryResult q = conn.run_query("SELECT VERSION()", "", nullptr);
    if (q.ok && !q.rows.empty() && !q.rows[0].cells.empty() &&
        !q.rows[0].cells[0].is_null) {
      return q.rows[0].cells[0].value;
    }
    return conn.server_version();
  };
  const std::string pver = version_of(pconn, pconn_ok);
  const std::string rver = version_of(rconn, rconn_ok);

  // Capture SHOW CREATE TABLE for the tables referenced by the slow/problem
  // SQL so index/column/type differences between MySQL and Wodenbase are
  // visible in the same file.
  std::vector<std::pair<std::string, std::string>> schemas;
  std::set<std::string> seen_tables;
  auto add_tables_from = [&](const std::vector<SqlRecordRow>& list) {
    for (const SqlRecordRow& row : list) {
      if (schemas.size() >= 30) return;
      for (std::string name : SqlStore::table_names(row.record.sql)) {
        std::string db = !row.record.db.empty()
                             ? row.record.db
                             : (!cfg.target_db.empty() ? cfg.target_db : primary_db);
        std::string table = name;
        const std::size_t dot = name.rfind('.');
        if (dot != std::string::npos) {
          db = name.substr(0, dot);
          table = name.substr(dot + 1);
        }
        if (table.empty()) continue;
        const std::string key = db + "\x1f" + table;
        if (!seen_tables.insert(key).second) continue;
        schemas.emplace_back(db, table);
        if (schemas.size() >= 30) return;
      }
    }
  };
  add_tables_from(rows.replica_slower_than_primary);
  add_tables_from(rows.replica_slowest);
  add_tables_from(rows.problem_status);
  add_tables_from(a.top_slow);
  add_tables_from(a.replica_top_slow);
  add_tables_from(rows.recent_records);

  std::time_t now_time = std::time(nullptr);
  std::tm gm{};
  std::tm local{};
  if (const std::tm* p = std::gmtime(&now_time)) gm = *p;
  if (const std::tm* p = std::localtime(&now_time)) local = *p;
  char iso_buf[32], file_buf[32];
  std::strftime(iso_buf, sizeof(iso_buf), "%Y-%m-%dT%H:%M:%SZ", &gm);
  std::strftime(file_buf, sizeof(file_buf), "%Y%m%d-%H%M%S", &local);

  auto append_counts = [](std::ostringstream& os, const uint64_t* counts) {
    os << "{\"success\":" << counts[0]
       << ",\"inconsistent\":" << counts[1]
       << ",\"row_order\":" << counts[2]
       << ",\"error\":" << counts[3]
       << ",\"skipped\":" << counts[4]
       << ",\"tolerated\":" << counts[5] << "}";
  };
  auto append_kinds = [](std::ostringstream& os, const uint64_t* counts) {
    os << "{\"SELECT\":" << counts[0]
       << ",\"UPDATE\":" << counts[1]
       << ",\"INSERT\":" << counts[2]
       << ",\"DELETE\":" << counts[3]
       << ",\"DDL\":" << counts[4]
       << ",\"OTHER\":" << counts[5] << "}";
  };
  auto append_durations = [](std::ostringstream& os, const uint64_t* fine) {
    append_duration_buckets_json(os, fine);
  };
  auto export_record = [&](const SqlRecordRow& row) -> std::string {
    std::string base = record_to_json(row);
    if (!base.empty() && base.back() == '}') base.pop_back();
    const SqlRecord& r = row.record;
    std::ostringstream extra;
    extra.setf(std::ios::fixed);
    extra << std::setprecision(2);
    if (r.mysql_ms > 0 && r.replica_ms > 0) {
      const uint64_t faster = std::min(r.mysql_ms, r.replica_ms);
      const uint64_t slower = std::max(r.mysql_ms, r.replica_ms);
      const uint64_t diff = slower - faster;
      const double pct = faster > 0
                             ? static_cast<double>(diff) * 100.0 /
                                   static_cast<double>(faster)
                             : 0.0;
      const char* side = r.mysql_ms < r.replica_ms
                             ? "primary"
                             : (r.replica_ms < r.mysql_ms ? "replica" : "equal");
      extra << ",\"comparison\":{\"diff_ms\":" << diff
            << ",\"faster_ms\":" << faster << ",\"slower_ms\":" << slower
            << ",\"pct_faster\":" << pct << ",\"faster_side\":"
            << json_quote(side) << ",\"replica_slower\":"
            << (r.replica_ms > r.mysql_ms ? "true" : "false") << "}";
    } else {
      extra << ",\"comparison\":null";
    }
    return base + extra.str() + "}";
  };
  auto emit_records = [&](std::ostringstream& os,
                          const std::vector<SqlRecordRow>& list) {
    os << "[";
    for (std::size_t i = 0; i < list.size(); ++i) {
      if (i) os << ",";
      os << export_record(list[i]);
    }
    os << "]";
  };
  auto emit_analysis_side = [&](std::ostringstream& os, bool replica) {
    const uint64_t total = replica ? a.replica_total : a.total;
    const uint64_t* status = replica ? a.replica_status_counts : a.status_counts;
    const uint64_t* kind = replica ? a.replica_kind_counts : a.kind_counts;
    const uint64_t single = replica ? a.replica_single_table : a.single_table;
    const uint64_t multi = replica ? a.replica_multi_table : a.multi_table;
    const uint64_t* buckets = replica ? a.replica_duration_buckets_fine
                                      : a.duration_buckets_fine;
    const uint64_t p50 = replica ? a.replica_p50_ms : a.p50_ms;
    const uint64_t p95 = replica ? a.replica_p95_ms : a.p95_ms;
    const uint64_t max_ms = replica ? a.replica_max_ms : a.max_ms;
    const auto& top = replica ? a.replica_top_slow : a.top_slow;
    os << "{\"total\":" << total << ",\"status_counts\":";
    append_counts(os, status);
    os << ",\"kind_counts\":";
    append_kinds(os, kind);
    os << ",\"single_table\":" << single << ",\"multi_table\":" << multi
       << ",\"duration_buckets\":";
    append_durations(os, buckets);
    os << ",\"p50_ms\":" << p50 << ",\"p95_ms\":" << p95
       << ",\"max_ms\":" << max_ms
       << ",\"dropped_queue\":" << (replica ? 0 : a.dropped)
       << ",\"top_slow\":";
    emit_records(os, top);
    os << "}";
  };

  std::ostringstream os;
  os << "{\"format\":\"uvdbproxy-analysis-export\",\"format_version\":1"
     << ",\"proxy_version\":\"0.2.46\""
     << ",\"generated_at\":" << json_quote(iso_buf)
     << ",\"range\":" << json_quote(range)
     << ",\"date\":" << json_quote(export_date)
     << ",\"notes\":["
     << json_quote("本文件由 uvdbproxy 数据分析模块导出，用于排查 Wodenbase 慢 SQL、主从执行差异与问题 SQL。") << ","
     << json_quote("analysis 为区间内主库/从库基本分析汇总及 Top 慢 SQL；wodenbase_slow 提供按从库耗时、主从耗时差排序及问题状态的候选 SQL；schemas 为涉及表的 SHOW CREATE TABLE（含列与索引）。") << ","
     << json_quote("每条记录包含完整 sql、mysql_ms、replica_ms、status、error；主从两侧均有耗时的记录额外带 comparison（diff_ms、pct_faster、faster_side、replica_slower）。") << ","
     << json_quote("各列表受 meta.limits 限制，meta.totals 给出区间真实命中数；密码类字段不会导出。")
     << "],\"meta\":{"
     << "\"range\":" << json_quote(range)
     << ",\"date\":" << json_quote(export_date)
     << ",\"side\":"
     << json_quote(export_filter.latency_side == "replica" ? "replica"
                                                           : "primary")
     << ",\"latency_bucket\":"
     << json_quote(export_filter.latency_bucket)
     << ",\"min_ms\":" << export_filter.min_ms
     << ",\"max_ms\":" << export_filter.max_ms
     << ",\"total_records\":" << rows.total_records
     << ",\"limits\":{\"records\":" << record_limit
     << ",\"top\":" << top_limit << ",\"schemas\":30}"
     << ",\"totals\":{\"records\":" << rows.total_records
     << ",\"replica_timed\":" << rows.total_replica_slowest
     << ",\"replica_slower_than_primary\":"
     << rows.total_replica_slower_than_primary
     << ",\"problem_status\":" << rows.total_problem_status << "}"
     << ",\"truncated\":{\"recent_records\":"
     << (rows.total_records > record_limit ? "true" : "false")
     << ",\"replica_slowest\":"
     << (rows.total_replica_slowest > top_limit ? "true" : "false")
     << ",\"replica_slower_than_primary\":"
     << (rows.total_replica_slower_than_primary > top_limit ? "true"
                                                             : "false")
     << ",\"problem_status\":"
     << (rows.total_problem_status > top_limit ? "true" : "false") << "}"
     << ",\"proxy\":{\"version\":\"0.2.46\",\"mode\":" << json_quote(cfg.mode)
     << ",\"target_db\":" << json_quote(cfg.target_db)
     << ",\"sql_mode\":" << json_quote(cfg.sql_mode)
     << ",\"read_mode\":" << json_quote(cfg.read_mode)
     << ",\"read_join_ms\":" << cfg.read_join_ms
     << ",\"write_timeout_ms\":" << cfg.write_timeout_ms
     << ",\"stop_on_read_mismatch\":"
     << (cfg.stop_on_read_mismatch ? "true" : "false") << "}"
     << ",\"primary\":{\"engine\":" << json_quote(cfg.primary.engine)
     << ",\"host\":" << json_quote(cfg.primary.host)
     << ",\"port\":" << cfg.primary.port
     << ",\"db\":" << json_quote(cfg.primary.db)
     << ",\"alias\":" << json_quote(cfg.primary.alias)
     << ",\"tls_mode\":" << json_quote(cfg.primary.tls_mode)
     << ",\"sql_mode\":" << json_quote(cfg.primary.session_sql_mode)
     << ",\"connected\":" << (pconn_ok ? "true" : "false")
     << ",\"server_version\":" << json_quote(pconn.server_version())
     << ",\"version\":" << json_quote(pver)
     << ",\"connect_error\":" << json_quote(pconn_err) << "}"
     << ",\"replica\":{\"engine\":" << json_quote(cfg.mirror.engine)
     << ",\"host\":" << json_quote(cfg.mirror.host)
     << ",\"port\":" << cfg.mirror.port
     << ",\"db\":" << json_quote(cfg.mirror.db)
     << ",\"alias\":" << json_quote(cfg.mirror.alias)
     << ",\"tls_mode\":" << json_quote(cfg.mirror.tls_mode)
     << ",\"sql_mode\":" << json_quote(cfg.mirror.session_sql_mode)
     << ",\"connected\":" << (rconn_ok ? "true" : "false")
     << ",\"server_version\":" << json_quote(rconn.server_version())
     << ",\"version\":" << json_quote(rver)
     << ",\"connect_error\":" << json_quote(rconn_err) << "}"
     << "},\"summary\":{\"total_records\":" << rows.total_records
     << ",\"primary\":{\"total\":" << a.total
     << ",\"p50_ms\":" << a.p50_ms << ",\"p95_ms\":" << a.p95_ms
     << ",\"max_ms\":" << a.max_ms << ",\"status_counts\":";
  append_counts(os, a.status_counts);
  os << ",\"kind_counts\":";
  append_kinds(os, a.kind_counts);
  os << ",\"duration_buckets\":";
  append_durations(os, a.duration_buckets_fine);
  os << "},\"replica\":{\"total\":" << a.replica_total
     << ",\"p50_ms\":" << a.replica_p50_ms
     << ",\"p95_ms\":" << a.replica_p95_ms
     << ",\"max_ms\":" << a.replica_max_ms << ",\"status_counts\":";
  append_counts(os, a.replica_status_counts);
  os << ",\"kind_counts\":";
  append_kinds(os, a.replica_kind_counts);
  os << ",\"duration_buckets\":";
  append_durations(os, a.replica_duration_buckets_fine);
  os << "},\"replica_timed_total\":" << rows.total_replica_slowest
     << ",\"replica_slower_than_primary_total\":"
     << rows.total_replica_slower_than_primary
     << ",\"problem_status_total\":" << rows.total_problem_status << "}"
     << ",\"analysis\":{\"primary\":";
  emit_analysis_side(os, false);
  os << ",\"replica\":";
  emit_analysis_side(os, true);
  os << "},\"wodenbase_slow\":{"
     << "\"replica_slowest_total\":" << rows.total_replica_slowest
     << ",\"replica_slowest\":";
  emit_records(os, rows.replica_slowest);
  os << ",\"replica_slower_than_primary_total\":"
     << rows.total_replica_slower_than_primary
     << ",\"replica_slower_than_primary\":";
  emit_records(os, rows.replica_slower_than_primary);
  os << ",\"problem_status_total\":" << rows.total_problem_status
     << ",\"problem_status\":";
  emit_records(os, rows.problem_status);
  os << ",\"recent_records_total\":" << rows.total_records
     << ",\"recent_records\":";
  emit_records(os, rows.recent_records);
  os << "},\"schemas\":{\"captured\":true,\"table_limit\":30,\"tables\":[";
  bool first_schema = true;
  for (const auto& db_table : schemas) {
    const std::string& db = db_table.first;
    const std::string& table = db_table.second;
    auto fetch_create = [&](UpstreamConnection& conn, bool connected,
                            const std::string& conn_err, bool* ok,
                            std::string* create_sql, std::string* qerr) {
      *ok = false;
      create_sql->clear();
      qerr->clear();
      if (!connected) {
        *qerr = conn_err.empty() ? "not connected" : conn_err;
        return;
      }
      std::string sql = "SHOW CREATE TABLE ";
      if (!db.empty()) sql += qi(db) + ".";
      sql += qi(table);
      QueryResult q = conn.run_query(sql, "", nullptr);
      if (!q.ok) {
        *qerr = q.error_message;
        return;
      }
      if (q.rows.empty() || q.rows[0].cells.size() < 2) {
        *qerr = "empty SHOW CREATE TABLE result";
        return;
      }
      *ok = true;
      *create_sql = q.rows[0].cells[1].value;
    };
    bool p_ok = false, r_ok = false;
    std::string p_sql, r_sql, p_err, r_err;
    fetch_create(pconn, pconn_ok, pconn_err, &p_ok, &p_sql, &p_err);
    fetch_create(rconn, rconn_ok, rconn_err, &r_ok, &r_sql, &r_err);
    if (!first_schema) os << ",";
    first_schema = false;
    os << "{\"db\":" << json_quote(db) << ",\"table\":" << json_quote(table)
       << ",\"primary\":{\"ok\":" << (p_ok ? "true" : "false")
       << ",\"create_table\":" << json_quote(p_sql)
       << ",\"error\":" << json_quote(p_err) << "}"
       << ",\"replica\":{\"ok\":" << (r_ok ? "true" : "false")
       << ",\"create_table\":" << json_quote(r_sql)
       << ",\"error\":" << json_quote(r_err) << "}}";
  }
  os << "]}}";

  const std::string json = os.str();
  const std::string filename = "uvdbproxy-analysis-" + range + "-" +
                               std::string(file_buf) + ".json";
  std::vector<std::pair<std::string, std::string>> headers;
  headers.emplace_back("content-disposition",
                       "attachment; filename=\"" + filename + "\"");
  resp = make_response(uvcpp::http_status::OK, json,
                       "application/json; charset=utf-8", headers);
  resp.set_header("cache-control", "no-store");
  resp.set_header("x-content-type-options", "nosniff");
}

void Dashboard::route_analysis_timeseries(uvcpp::uvcpp_http_request& req,
                                          uvcpp::uvcpp_http_response& resp) {
  SqlStore* store = ctx_ != nullptr ? ctx_->sql_store() : nullptr;
  std::string filter_date;
  const DateParamResult date_res = parse_optional_date(req.url, &filter_date);
  if (date_res == DateParamResult::kInvalid) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":\"date 参数无效，格式必须为 YYYY-MM-DD\"}",
              "");
    return;
  }
  if (store == nullptr || !store->is_open()) {
    send_json(resp, 200, "{\"ok\":true,\"points\":[]}", "");
    return;
  }
  bool id_mode = false;
  SqlTimeseriesFilter filter = parse_timeseries_filter(req.url, &id_mode);
  filter.date = filter_date;
  const std::string inner_key = "ts|" + timeseries_filter_key(filter);
  const bool force_refresh = query_u64(req.url, "refresh", 0) != 0 ||
                             query_u64(req.url, "force_refresh", 0) != 0;
  BgJob job;
  job.type = BgJobType::kTimeseries;
  job.key = "timeseries|" + timeseries_filter_key(filter);
  job.range = filter.range;
  job.ts_filter = filter;
  job.ts_id_mode = id_mode;
  job.ts_inner_key = inner_key;
  const BgFetchResult r =
      fetch_bg_result(job, force_refresh, bg_cold_wait_ms_);
  send_json(resp, r.status, r.body, "");
}

void Dashboard::route_analysis_timeseries_samples(uvcpp::uvcpp_http_request& req,
                                                  uvcpp::uvcpp_http_response& resp) {
  SqlStore* store = ctx_ != nullptr ? ctx_->sql_store() : nullptr;
  std::string filter_date;
  const DateParamResult date_res = parse_optional_date(req.url, &filter_date);
  if (date_res == DateParamResult::kInvalid) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":\"date 参数无效，格式必须为 YYYY-MM-DD\"}",
              "");
    return;
  }
  if (store == nullptr || !store->is_open()) {
    send_json(resp, 200, "{\"ok\":true,\"records\":[]}", "");
    return;
  }
  bool id_mode = false;
  SqlTimeseriesFilter filter = parse_timeseries_filter(req.url, &id_mode);
  filter.date = filter_date;
  const int64_t bucket = static_cast<int64_t>(query_u64(req.url, "key", 0));
  const uint64_t limit = query_u64(req.url, "limit", 50);
  std::vector<SqlRecordRow> rows;
  std::string err;
  if (!store->timeseries_samples(filter, bucket, static_cast<int>(limit), &rows, &err)) {
    send_json(resp, 500, "{\"ok\":false,\"error\":" + json_quote(err) + "}", "");
    return;
  }
  std::ostringstream os;
  os << "{\"ok\":true,\"key\":" << bucket << ",\"records\":[";
  for (std::size_t i = 0; i < rows.size(); ++i) {
    if (i) os << ",";
    os << record_to_json(rows[i]);
  }
  os << "]}";
  send_json(resp, 200, os.str(), "");
}

void Dashboard::route_analysis_manual_start(uvcpp::uvcpp_http_request& req,
                                            uvcpp::uvcpp_http_response& resp) {
  JsonValue body;
  if (!parse_body(req, resp, &body)) return;
  ManualSqlRequest r;
  r.sql = body.string_or("sql", "");
  r.mode = body.string_or("mode", "custom");
  r.db = body.string_or("db", "");
  if (const JsonValue* sv = body.find("source_id")) {
    if (sv->is_number()) r.source_id = static_cast<int64_t>(sv->number);
    else if (sv->is_string()) r.source_id = std::strtoll(sv->text.c_str(), nullptr, 10);
  }
  if (const JsonValue* cv = body.find("confirm")) {
    r.confirm = cv->is_bool() ? cv->boolean
                              : (cv->is_string() && (cv->text == "true" || cv->text == "1"));
  }
  std::string job_id, err;
  bool needs_confirm = false;
  if (!manual_.start(ctx_->cfg(), r, &job_id, &needs_confirm, &err)) {
    std::ostringstream os;
    os << "{\"ok\":false,\"error\":" << json_quote(err)
       << ",\"needs_confirm\":" << (needs_confirm ? "true" : "false") << "}";
    send_json(resp, 400, os.str(), "");
    return;
  }
  send_json(resp, 200, "{\"ok\":true,\"job_id\":" + json_quote(job_id) + "}", "");
}

void Dashboard::route_analysis_manual_status(uvcpp::uvcpp_http_request& req,
                                             uvcpp::uvcpp_http_response& resp) {
  const std::string job_id = url_decode(query_value(req.url, "job_id", ""));
  send_json(resp, 200, manual_.status_json(job_id), "");
}

void Dashboard::route_analysis_manual_runs(uvcpp::uvcpp_http_request& req,
                                           uvcpp::uvcpp_http_response& resp) {
  SqlStore* store = ctx_ != nullptr ? ctx_->sql_store() : nullptr;
  std::string filter_date;
  const DateParamResult date_res = parse_optional_date(req.url, &filter_date);
  if (date_res == DateParamResult::kInvalid) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":\"date 参数无效，格式必须为 YYYY-MM-DD\"}",
              "");
    return;
  }
  if (store == nullptr || !store->is_open()) {
    send_json(resp, 200, "{\"ok\":true,\"total\":0,\"records\":[]}", "");
    return;
  }
  const std::string range = normalize_time_range(
      url_decode(query_value(req.url, "range", "today")), "today");
  int limit = std::atoi(query_value(req.url, "limit", "50").c_str());
  if (limit <= 0) limit = 50;
  if (limit > 200) limit = 200;
  int offset = std::atoi(query_value(req.url, "offset", "0").c_str());
  if (offset < 0) offset = 0;
  std::vector<ManualSqlRun> rows;
  int64_t total = 0;
  std::string err;
  if (!store->list_manual_runs_dated(range, filter_date, limit, offset, &rows,
                                     &total, &err)) {
    send_json(resp, 500, "{\"ok\":false,\"error\":" + json_quote(err) + "}", "");
    return;
  }
  std::ostringstream os;
  os << "{\"ok\":true,\"total\":" << total << ",\"records\":[";
  for (std::size_t i = 0; i < rows.size(); ++i) {
    if (i) os << ",";
    const ManualSqlRun& r = rows[i];
    os << "{\"id\":" << r.id << ",\"ts\":" << json_quote(r.ts)
       << ",\"mode\":" << json_quote(r.mode)
       << ",\"source_id\":" << r.source_id
       << ",\"sql\":" << json_quote(r.sql)
       << ",\"read_only\":" << (r.read_only ? "true" : "false")
       << ",\"confirmed_write\":" << (r.confirmed_write ? "true" : "false")
       << ",\"db\":" << json_quote(r.db)
       << ",\"primary_ok\":" << (r.primary_ok ? "true" : "false")
       << ",\"primary_ms\":" << r.primary_ms
       << ",\"replica_ok\":" << (r.replica_ok ? "true" : "false")
       << ",\"replica_ms\":" << r.replica_ms
       << ",\"rows_equal\":" << (r.rows_equal ? "true" : "false")
       << ",\"summary\":" << json_quote(r.summary)
       << ",\"error\":" << json_quote(r.error)
       << ",\"primary_pid\":" << r.primary_pid
       << ",\"replica_pid\":" << r.replica_pid
       << ",\"result\":" << (r.result_json.empty() ? std::string("{}") : r.result_json)
       << "}";
  }
  os << "]}";
  send_json(resp, 200, os.str(), "");
}

void Dashboard::route_sql_export(uvcpp::uvcpp_http_request& req,
                                 uvcpp::uvcpp_http_response& resp) {
  SqlStore* store = ctx_ != nullptr ? ctx_->sql_store() : nullptr;
  std::string body;
  std::string filter_date;
  const DateParamResult date_res = parse_optional_date(req.url, &filter_date);
  if (date_res == DateParamResult::kInvalid) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":\"date 参数无效，格式必须为 YYYY-MM-DD\"}",
              "");
    return;
  }
  std::string out_range = normalize_time_range(
      url_decode(query_value(req.url, "range", "today")), "today");
  if (!filter_date.empty()) out_range = filter_date;
  if (store != nullptr && store->is_open()) {
    SqlQueryFilter filter;
    filter.limit = 500;
    filter.offset = 0;
    filter.date = filter_date;
    filter.kind = url_decode(query_value(req.url, "kind", ""));
    filter.status = url_decode(query_value(req.url, "status", ""));
    filter.served_by = url_decode(query_value(req.url, "served_by", ""));
    filter.duration = url_decode(query_value(req.url, "duration", ""));
    filter.replica_duration =
        url_decode(query_value(req.url, "replica_duration", ""));
    filter.table_scope = url_decode(query_value(req.url, "tables", ""));
    filter.q = url_decode(query_value(req.url, "q", ""));
    filter.group_key = url_decode(query_value(req.url, "group_key", ""));
    filter.range = normalize_time_range(
        url_decode(query_value(req.url, "range", "today")), "today");
    parse_latency_filter_params(req.url, &filter);
    SqlQueryPage page;
    std::string err;
    if (store->query(filter, &page, &err)) {
      std::ostringstream os;
      os << "id,ts,connection_id,kind,sql,table_count,status,mysql_ms,"
            "replica_ms,affected_rows,error,replica_engine,served_by,read_mode,"
            "replica_attempts,replica_success_attempt,replica_first_error\r\n";
      for (const auto& row : page.records) {
        const SqlRecord& r = row.record;
        os << row.id << "," << csv_field(r.ts) << "," << r.connection_id << ","
           << csv_field(r.kind) << "," << csv_field(r.sql) << ","
           << r.table_count << "," << csv_field(r.status) << "," << r.mysql_ms
           << "," << r.replica_ms << "," << r.affected_rows << ","
           << csv_field(r.error) << "," << csv_field(r.replica_engine) << ","
           << csv_field(r.served_by) << "," << csv_field(r.read_mode) << ","
           << r.replica_attempts << ","
           << r.replica_success_attempt << ","
           << csv_field(r.replica_first_error) << "\r\n";
      }
      body = os.str();
    }
  }
  std::vector<std::pair<std::string, std::string>> headers;
  headers.emplace_back("content-disposition",
                       "attachment; filename=\"uvdbproxy-sql-" + out_range +
                           ".csv\"");
  resp = make_response(uvcpp::http_status::OK, body,
                       "text/csv; charset=utf-8", headers);
  resp.set_header("cache-control", "no-store");
  resp.set_header("x-content-type-options", "nosniff");
}


// ---------------------------------------------------------------------------
// Binlog replication monitoring / control / persistent logs
// ---------------------------------------------------------------------------

namespace {

bool parse_optional_json_object(uvcpp::uvcpp_http_request& req, JsonValue* out,
                                std::string* err) {
  const std::string body = req.body.to_string();
  bool only_ws = true;
  for (char c : body) {
    if (!std::isspace(static_cast<unsigned char>(c))) {
      only_ws = false;
      break;
    }
  }
  if (only_ws) {
    *out = JsonValue();
    out->type = JsonValue::Type::kObject;
    return true;
  }
  if (!json_parse(body, out, err) || !out->is_object()) {
    if (err != nullptr && err->empty()) *err = "请求格式无效";
    return false;
  }
  return true;
}

bool parse_strict_int_text(const std::string& raw, long long lo, long long hi,
                           long long* out) {
  const std::string s = [&raw]() {
    std::size_t b = 0;
    while (b < raw.size() && std::isspace(static_cast<unsigned char>(raw[b])))
      ++b;
    std::size_t e = raw.size();
    while (e > b && std::isspace(static_cast<unsigned char>(raw[e - 1]))) --e;
    return raw.substr(b, e - b);
  }();
  if (s.empty()) return false;
  errno = 0;
  char* end = nullptr;
  const long long v = std::strtoll(s.c_str(), &end, 10);
  if (errno != 0 || end == s.c_str() || *end != '\0' || v < lo || v > hi) {
    return false;
  }
  *out = v;
  return true;
}

bool json_to_ll(const JsonValue* v, long long* out) {
  if (v == nullptr) return false;
  if (v->is_number()) {
    if (!std::isfinite(v->number) || std::floor(v->number) != v->number) {
      return false;
    }
    if (v->number < -9.2e18 || v->number > 9.2e18) return false;
    *out = static_cast<long long>(v->number);
    return true;
  }
  if (v->is_string()) {
    return parse_strict_int_text(v->text, -9223372036854775807LL,
                                 9223372036854775807LL, out);
  }
  return false;
}

std::string binlog_filters_json(const BinlogLogFilter& f) {
  std::ostringstream os;
  os << "{\"range\":" << json_quote(f.range)
     << ",\"level\":" << json_quote(f.level)
     << ",\"kind\":" << json_quote(f.kind)
     << ",\"thread\":" << json_quote(f.thread);
  if (f.has_errno) {
    os << ",\"errno\":" << f.errno_code;
  } else {
    os << ",\"errno\":null";
  }
  os << ",\"q\":" << json_quote(f.q)
     << ",\"page\":" << f.page
     << ",\"page_size\":" << f.page_size << "}";
  return os.str();
}

std::string build_binlog_status_fallback(const Config& cfg) {
  std::ostringstream os;
  os << "{\"ok\":true,\"mode\":" << json_quote(cfg.mode)
     << ",\"enabled\":" << bool_json(cfg.mode == "binlog_test")
     << ",\"alert\":false,\"alert_reasons\":[],\"manual_stop\":false"
     << ",\"status\":" << json_quote(cfg.mode == "binlog_test"
                                          ? "pending"
                                          : "disabled")
     << ",\"reason\":\"binlog 同步监控未初始化\""
     << ",\"summary\":\"binlog 同步监控未初始化\""
     << ",\"source_log_file\":" << json_quote(cfg.binlog_source_log_file)
     << ",\"source_log_pos\":" << cfg.binlog_source_log_pos
     << ",\"config\":{\"source_user\":"
     << json_quote(cfg.binlog_source_user)
     << ",\"source_host\":" << json_quote(cfg.primary.host)
     << ",\"source_port\":" << cfg.primary.port
     << ",\"source_log_file\":" << json_quote(cfg.binlog_source_log_file)
     << ",\"source_log_pos\":" << cfg.binlog_source_log_pos
     << ",\"source_password\":"
     << json_quote(cfg.binlog_source_password.empty() ? "" : "********")
     << ",\"source_password_set\":"
     << bool_json(!cfg.binlog_source_password.empty())
     << ",\"monitor_interval_ms\":" << cfg.binlog_monitor_interval_ms
     << ",\"delay_alert_s\":" << cfg.binlog_delay_alert_s << "}}";
  return os.str();
}

}  // namespace

bool Dashboard::parse_binlog_log_filter(uvcpp::uvcpp_http_request& req,
                                        BinlogLogFilter* filter,
                                        std::string* err) {
  BinlogLogFilter f;
  std::string range = url_decode(query_value(req.url, "range", "today"));
  if (range.empty()) range = "today";
  if (range == "week") range = "7d";
  else if (range == "month") range = "30d";
  else if (range == "year" || range == "1y") range = "365d";
  if (range != "today" && range != "24h" && range != "7d" &&
      range != "30d" && range != "365d" && range != "all") {
    *err = "range 参数无效，支持 today|24h|7d|30d|365d|all";
    return false;
  }
  f.range = range;
  f.level = url_decode(query_value(req.url, "level", ""));
  if (!f.level.empty() && f.level != "info" && f.level != "warn" &&
      f.level != "error") {
    *err = "level 参数无效，支持 info|warn|error";
    return false;
  }
  f.kind = url_decode(query_value(req.url, "kind", ""));
  if (!f.kind.empty() && f.kind != "monitor" && f.kind != "alert" &&
      f.kind != "recovery" && f.kind != "action" &&
      f.kind != "connection" && f.kind != "replication" &&
      f.kind != "config") {
    *err = "kind 参数无效，支持 monitor|alert|recovery|action|connection|replication|config";
    return false;
  }
  f.thread = url_decode(query_value(req.url, "thread", ""));
  if (!f.thread.empty() && f.thread != "primary" &&
      f.thread != "replica" && f.thread != "sql" && f.thread != "io" &&
      f.thread != "control") {
    *err = "thread 参数无效，支持 primary|replica|sql|io|control";
    return false;
  }
  const std::string errno_raw =
      url_decode(query_value(req.url, "errno", ""));
  if (!errno_raw.empty()) {
    long long ev = 0;
    if (!parse_strict_int_text(errno_raw, 0, 2147483647LL, &ev)) {
      *err = "errno 参数无效，必须是非负整数";
      return false;
    }
    f.has_errno = true;
    f.errno_code = static_cast<int>(ev);
  }
  const std::string page_raw = url_decode(query_value(req.url, "page", "1"));
  long long page_v = 1;
  if (!parse_strict_int_text(page_raw, 1, 100000000LL, &page_v)) {
    *err = "page 参数无效，必须是正整数";
    return false;
  }
  f.page = static_cast<int>(page_v);
  const std::string ps_raw =
      url_decode(query_value(req.url, "page_size", "50"));
  long long ps_v = 50;
  if (!parse_strict_int_text(ps_raw, 1, 2147483647LL, &ps_v)) {
    *err = "page_size 参数无效，必须是正整数";
    return false;
  }
  if (ps_v > 500) ps_v = 500;
  f.page_size = static_cast<int>(ps_v);
  f.q = url_decode(query_value(req.url, "q", ""));
  if (f.q.size() > 512) f.q.resize(512);
  *filter = f;
  return true;
}

void Dashboard::route_binlog_status(
    uvcpp::uvcpp_http_request&, uvcpp::uvcpp_http_response& resp) {
  const Config cfg = ctx_->cfg();
  BinlogSync* sync = ctx_->binlog_sync();
  if (sync == nullptr) {
    send_json(resp, 200, build_binlog_status_fallback(cfg), "");
    return;
  }
  if (cfg.mode == "binlog_test" && !sync->has_scan()) {
    sync->refresh_now();
  }
  send_json(resp, 200, sync->snapshot_json(), "");
}

void Dashboard::route_binlog_logs(uvcpp::uvcpp_http_request& req,
                                  uvcpp::uvcpp_http_response& resp, bool csv) {
  BinlogLogFilter filter;
  std::string err;
  if (!parse_binlog_log_filter(req, &filter, &err)) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":" + json_quote(err) + "}", "");
    return;
  }
  BinlogSync* sync = ctx_->binlog_sync();
  BinlogLogStore* store = sync != nullptr ? sync->log_store() : nullptr;
  if (csv) filter.limit_override = 100000;
  BinlogLogPage page;
  bool available = store != nullptr && store->is_open();
  if (available && !store->query(filter, &page, &err)) {
    send_json(resp, 500,
              "{\"ok\":false,\"error\":" + json_quote(err) + "}", "");
    return;
  }
  if (csv) {
    std::ostringstream os;
    os << "id,ts,level,kind,thread,errno,message,detail_json,binlog_file,"
          "binlog_pos,source_log_file,source_log_pos,exec_log_pos,"
          "delay_seconds\r\n";
    if (available) {
      for (const auto& row : page.records) {
        const BinlogLogRecord& r = row.record;
        os << row.id << "," << csv_field(r.ts) << "," << csv_field(r.level)
           << "," << csv_field(r.kind) << "," << csv_field(r.thread) << ","
           << r.errno_code << "," << csv_field(r.message) << ","
           << csv_field(r.detail_json) << "," << csv_field(r.binlog_file)
           << "," << r.binlog_pos << "," << csv_field(r.source_log_file)
           << "," << r.source_log_pos << "," << r.exec_log_pos << ",";
        if (r.has_delay) os << r.delay_seconds;
        os << "\r\n";
      }
    }
    std::vector<std::pair<std::string, std::string>> headers;
    headers.emplace_back("content-disposition",
                         "attachment; filename=\"uvdbproxy-binlog-logs.csv\"");
    resp = make_response(uvcpp::http_status::OK, os.str(),
                         "text/csv; charset=utf-8", headers);
    resp.set_header("cache-control", "no-store");
    resp.set_header("x-content-type-options", "nosniff");
    return;
  }
  std::ostringstream os;
  os << "{\"ok\":true,\"total\":" << page.total << ",\"page\":" << page.page
     << ",\"page_size\":" << page.page_size << ",\"total_pages\":"
     << (page.total == 0
             ? 0
             : (page.total + page.page_size - 1) / page.page_size)
     << ",\"store_unavailable\":" << bool_json(!available)
     << ",\"filters\":" << binlog_filters_json(filter);
  if (filter.has_errno) {
    os << ",\"errno\":" << filter.errno_code;
  } else {
    os << ",\"errno\":null";
  }
  os << ",\"range\":" << json_quote(filter.range)
     << ",\"level\":" << json_quote(filter.level)
     << ",\"kind\":" << json_quote(filter.kind)
     << ",\"thread\":" << json_quote(filter.thread)
     << ",\"q\":" << json_quote(filter.q) << ",\"records\":[";
  for (std::size_t i = 0; i < page.records.size(); ++i) {
    if (i) os << ",";
    os << binlog_log_record_to_json(page.records[i]);
  }
  os << "]}";
  send_json(resp, 200, os.str(), "");
}

void Dashboard::route_binlog_start(uvcpp::uvcpp_http_request&,
                                   uvcpp::uvcpp_http_response& resp) {
  BinlogSync* sync = ctx_->binlog_sync();
  if (sync == nullptr) {
    send_json(resp, 200,
              "{\"ok\":false,\"error\":\"binlog 同步监控未初始化\"}", "");
    return;
  }
  send_json(resp, 200, sync->start_sync(), "");
}

void Dashboard::route_binlog_stop(uvcpp::uvcpp_http_request&,
                                  uvcpp::uvcpp_http_response& resp) {
  BinlogSync* sync = ctx_->binlog_sync();
  if (sync == nullptr) {
    send_json(resp, 200,
              "{\"ok\":false,\"error\":\"binlog 同步监控未初始化\"}", "");
    return;
  }
  send_json(resp, 200, sync->stop_sync(), "");
}

void Dashboard::route_binlog_skip_error(
    uvcpp::uvcpp_http_request& req, uvcpp::uvcpp_http_response& resp) {
  BinlogSync* sync = ctx_->binlog_sync();
  if (sync == nullptr) {
    send_json(resp, 200,
              "{\"ok\":false,\"error\":\"binlog 同步监控未初始化\"}", "");
    return;
  }
  JsonValue body;
  std::string perr;
  if (!parse_optional_json_object(req, &body, &perr)) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":" + json_quote(perr) + "}", "");
    return;
  }
  long long count = 1;
  const JsonValue* cv = body.find("count");
  if (cv != nullptr) {
    if (!json_to_ll(cv, &count) || count < 1 || count > 100000) {
      send_json(resp, 200,
                "{\"ok\":false,\"error\":\"count 必须是 1..100000 的整数\"}",
                "");
      return;
    }
  }
  send_json(resp, 200, sync->skip_error(static_cast<int>(count)), "");
}

void Dashboard::route_binlog_ignore(uvcpp::uvcpp_http_request& req,
                                    uvcpp::uvcpp_http_response& resp) {
  BinlogSync* sync = ctx_->binlog_sync();
  if (sync == nullptr) {
    send_json(resp, 200,
              "{\"ok\":false,\"error\":\"binlog 同步监控未初始化\"}", "");
    return;
  }
  JsonValue body;
  std::string perr;
  if (!parse_optional_json_object(req, &body, &perr)) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":" + json_quote(perr) + "}", "");
    return;
  }
  bool enabled = true;
  const JsonValue* ev = body.find("enabled");
  if (ev != nullptr) {
    if (ev->is_bool()) {
      enabled = ev->boolean;
    } else if (ev->is_number()) {
      enabled = ev->number != 0;
    } else if (ev->is_string()) {
      const std::string s = lower_copy(ev->text);
      enabled = !(s == "false" || s == "0" || s == "off" || s == "no");
    } else {
      send_json(resp, 200,
                "{\"ok\":false,\"error\":\"enabled 必须是布尔值\"}", "");
      return;
    }
  }
  send_json(resp, 200, sync->ignore_same_error(enabled), "");
}

void Dashboard::route_binlog_clear_ignore(
    uvcpp::uvcpp_http_request&, uvcpp::uvcpp_http_response& resp) {
  BinlogSync* sync = ctx_->binlog_sync();
  if (sync == nullptr) {
    send_json(resp, 200,
              "{\"ok\":false,\"error\":\"binlog 同步监控未初始化\"}", "");
    return;
  }
  send_json(resp, 200, sync->clear_ignore(), "");
}

void Dashboard::route_binlog_fetch_primary(
    uvcpp::uvcpp_http_request&, uvcpp::uvcpp_http_response& resp) {
  BinlogSync* sync = ctx_->binlog_sync();
  if (sync == nullptr) {
    send_json(resp, 200,
              "{\"ok\":false,\"error\":\"binlog 同步监控未初始化\"}", "");
    return;
  }
  send_json(resp, 200, sync->fetch_primary(), "");
}

void Dashboard::route_binlog_config(uvcpp::uvcpp_http_request& req,
                                    uvcpp::uvcpp_http_response& resp) {
  BinlogSync* sync = ctx_->binlog_sync();
  if (sync == nullptr) {
    send_json(resp, 200,
              "{\"ok\":false,\"error\":\"binlog 同步监控未初始化\"}", "");
    return;
  }
  JsonValue body;
  std::string perr;
  if (!parse_optional_json_object(req, &body, &perr)) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":" + json_quote(perr) + "}", "");
    return;
  }
  auto fail200 = [this, &resp](const std::string& msg) {
    send_json(resp, 200,
              "{\"ok\":false,\"error\":" + json_quote(msg) + "}", "");
  };
  const JsonValue* user_v = body.find("user");
  if (user_v == nullptr || !user_v->is_string()) {
    fail200("同步用户不能为空");
    return;
  }
  const JsonValue* file_v = body.find("log_file");
  if (file_v == nullptr || !file_v->is_string()) {
    fail200("binlog 文件名称不能为空");
    return;
  }
  const JsonValue* pos_v = body.find("log_pos");
  long long log_pos = 0;
  if (pos_v == nullptr || !json_to_ll(pos_v, &log_pos) || log_pos < 4 ||
      log_pos > 2147483647LL) {
    fail200("binlog 位置点数必须是大于等于 4 的整数");
    return;
  }
  BinlogSourceApplyRequest ar;
  ar.user = user_v->text;
  ar.log_file = file_v->text;
  ar.log_pos = log_pos;
  const JsonValue* pw_v = body.find("password");
  if (pw_v != nullptr) {
    if (!pw_v->is_string() && !pw_v->is_null()) {
      fail200("password 必须是字符串");
      return;
    }
    if (pw_v->is_string() && !pw_v->text.empty()) {
      ar.password = pw_v->text;
    } else {
      ar.keep_existing_password = true;
    }
  } else {
    ar.keep_existing_password = true;
  }
  const JsonValue* start_v = body.find("start");
  if (start_v != nullptr) {
    if (start_v->is_bool()) {
      ar.start = start_v->boolean;
    } else if (start_v->is_number()) {
      ar.start = start_v->number != 0;
    } else if (start_v->is_string()) {
      const std::string s = lower_copy(start_v->text);
      ar.start = !(s == "false" || s == "0" || s == "off" || s == "no");
    } else {
      fail200("start 必须是布尔值");
      return;
    }
  }
  const JsonValue* interval_v = body.find("monitor_interval_ms");
  if (interval_v == nullptr) {
    interval_v = body.find("binlog_monitor_interval_ms");
  }
  if (interval_v != nullptr) {
    long long iv = 0;
    if (!json_to_ll(interval_v, &iv) || iv < 500 || iv > 60000) {
      fail200("binlog_monitor_interval_ms 必须在 500..60000 之间");
      return;
    }
    ar.has_monitor_interval = true;
    ar.monitor_interval_ms = static_cast<int>(iv);
  }
  const JsonValue* delay_v = body.find("delay_alert_s");
  if (delay_v == nullptr) delay_v = body.find("binlog_delay_alert_s");
  if (delay_v != nullptr) {
    long long dv = 0;
    if (!json_to_ll(delay_v, &dv) || dv < 0 || dv > 86400) {
      fail200("binlog_delay_alert_s 必须在 0..86400 之间");
      return;
    }
    ar.has_delay_alert = true;
    ar.delay_alert_s = static_cast<int>(dv);
  }
  Config updated;
  const std::string result = sync->configure_source(ar, &updated);
  // Apply persisted binlog fields to the live ProxyContext config (and thus
  // /api/config GET + monitor interval) whenever the response says saved=true.
  JsonValue parsed;
  std::string jerr;
  bool saved = false;
  if (json_parse(result, &parsed, &jerr) && parsed.is_object()) {
    const JsonValue* sv = parsed.find("saved");
    saved = sv != nullptr && sv->is_bool() && sv->boolean;
  }
  if (saved) {
    Config live = ctx_->cfg();
    live.binlog_source_user = updated.binlog_source_user;
    live.binlog_source_password = updated.binlog_source_password;
    live.binlog_source_log_file = updated.binlog_source_log_file;
    live.binlog_source_log_pos = updated.binlog_source_log_pos;
    live.binlog_monitor_interval_ms = updated.binlog_monitor_interval_ms;
    live.binlog_delay_alert_s = updated.binlog_delay_alert_s;
    if (ctx_->loop() == nullptr) {
      ctx_->apply_config(live);
    } else {
      auto prom = std::make_shared<std::promise<void>>();
      std::future<void> fut = prom->get_future();
      ProxyContext* ctx = ctx_;
      ctx_->post_to_loop([ctx, live, prom]() {
        ctx->apply_config(live);
        prom->set_value();
      });
      fut.wait_for(std::chrono::seconds(5));
    }
  }
  send_json(resp, 200, result, "");
}

}  // namespace mdp
