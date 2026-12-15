#pragma once

#include <atomic>
#include <functional>
#include <string>

#include "config.h"
#include "upstream.h"

namespace mdp {

// True when the primary and replica configurations point at the same
// host:port and database. Resync refuses in that case because dropping the
// replica table would drop the primary table too.
bool replica_same_target(const Config& cfg);

// Admin table operations. Each call opens fresh upstream connections, runs on
// the calling (HTTP) thread, and never touches active client sessions. The
// primary connection is used read-only: SHOW TABLES, SHOW CREATE TABLE,
// SELECT, CHECKSUM TABLE. Only the replica connection receives writes.
//
// Return value is the HTTP status to send; *body is a complete JSON document.
int replica_handle_tables(const Config& cfg, std::string* body);
struct ReplicaCompareControl {
  std::atomic<bool>* paused = nullptr;
  std::atomic<bool>* cancelled = nullptr;
  // phase: "start" | "table_start" | "table_done" | "done" | "cancelled".
  // result_json is non-empty for table_done.
  std::function<void(const std::string& phase, int done, int total,
                     const std::string& table,
                     const std::string& result_json)> on_progress;
};

int replica_handle_recompare(const Config& cfg, DiffLogger* logger,
                             const std::string& table, std::string* body);
int replica_handle_recompare_ex(const Config& cfg, DiffLogger* logger,
                                const std::string& table, std::string* body,
                                const ReplicaCompareControl* control);
// Differential sync: only tables whose structure differs are dropped and
// recreated; tables with identical structure are synced row-by-row (INSERT /
// UPDATE / DELETE by primary key) and identical tables are left untouched.
int replica_handle_diffsync(const Config& cfg, DiffLogger* logger,
                            const std::string& table, bool all,
                            std::string* body,
                            const ReplicaCompareControl* control = nullptr);

int replica_handle_resync(const Config& cfg, DiffLogger* logger,
                          const std::string& table, bool all,
                          std::string* body);

}  // namespace mdp
