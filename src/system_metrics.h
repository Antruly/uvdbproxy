#pragma once

#include <cstdint>
#include <string>

namespace mdp {

struct ProcMetrics {
  bool ok = false;
  uint64_t rss_bytes = 0;
  uint64_t cpu_ticks = 0;
  uint64_t ticks_per_sec = 0;
};

struct SystemMetrics {
  bool ok = false;
  uint64_t total_mem_bytes = 0;
  uint64_t avail_mem_bytes = 0;
  uint64_t busy_ticks = 0;
  uint64_t total_ticks = 0;
  uint64_t ticks_per_sec = 0;
};

// Returns the PID listening on the local TCP port, or 0 when the process
// cannot be identified (remote host, permissions, unsupported platform).
int FindListenPid(int port);
ProcMetrics ReadProcMetrics(int pid);
SystemMetrics ReadSystemMetrics();
bool IsLocalHost(const std::string& host);

}  // namespace mdp
