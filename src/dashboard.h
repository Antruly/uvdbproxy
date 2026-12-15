#pragma once

#include <memory>
#include <string>
#include <thread>

#include <web/uvcpp_http_server.h>

#include "config.h"
#include "proxy.h"

namespace mdp {

// A tiny local dashboard served from the proxy process. It reads the JSONL
// log and may open a short-lived Wodenbase connection for the explicit
// connection test; it never receives a password from the browser.
class Dashboard {
 public:
  explicit Dashboard(ProxyContext* ctx);
  ~Dashboard();

  Dashboard(const Dashboard&) = delete;
  Dashboard& operator=(const Dashboard&) = delete;

  bool start(const Config& cfg, std::string* err);

 private:
  void route_status(uvcpp::uvcpp_http_request& req,
                    uvcpp::uvcpp_http_response& resp);
  void route_logs(uvcpp::uvcpp_http_request& req,
                  uvcpp::uvcpp_http_response& resp);
  void route_failure(uvcpp::uvcpp_http_request& req,
                     uvcpp::uvcpp_http_response& resp);
  void route_pause(uvcpp::uvcpp_http_request& req,
                   uvcpp::uvcpp_http_response& resp);
  void route_resume(uvcpp::uvcpp_http_request& req,
                    uvcpp::uvcpp_http_response& resp);
  void route_mismatch_continue(uvcpp::uvcpp_http_request& req,
                               uvcpp::uvcpp_http_response& resp);
  void route_mismatch_stop(uvcpp::uvcpp_http_request& req,
                           uvcpp::uvcpp_http_response& resp);
  void route_mirror_test(uvcpp::uvcpp_http_request& req,
                         uvcpp::uvcpp_http_response& resp);
  void route_index(uvcpp::uvcpp_http_request& req,
                   uvcpp::uvcpp_http_response& resp);

  ProxyContext* ctx_;
  uvcpp::uvcpp_http_server* server_ = nullptr;
  std::thread thread_;
  bool started_ = false;
};

}  // namespace mdp
