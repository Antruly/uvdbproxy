#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "config.h"
#include "sql_store.h"

namespace mdp {

struct ManualSqlRequest {
  std::string sql;
  std::string mode = "custom";  // custom | replay
  std::string db;
  int64_t source_id = 0;
  bool confirm = false;
};

class ManualAnalysis {
 public:
  explicit ManualAnalysis(SqlStore* store) : store_(store) {}
  ~ManualAnalysis();

  // Returns false with *needs_confirm=true when a custom non-read-only SQL
  // needs the second confirmation. On success fills *job_id.
  bool start(const Config& cfg, const ManualSqlRequest& req,
             std::string* job_id, bool* needs_confirm, std::string* err);
  std::string status_json(const std::string& job_id);
  static bool IsReadOnlySql(const std::string& sql);

 private:
  struct Sample;
  struct Job;
  void run_job(std::shared_ptr<Job> job, Config cfg);

  std::mutex mu_;
  std::map<std::string, std::shared_ptr<Job>> jobs_;
  SqlStore* store_;
  uint64_t seq_ = 0;
};

}  // namespace mdp
