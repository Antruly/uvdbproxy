#include "system_metrics.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#ifndef _WIN32
#include <dirent.h>
#include <unistd.h>
#else
#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>
#include <psapi.h>
#endif

namespace mdp {
namespace {

std::string lower_copy(std::string s) {
  for (char& c : s) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return s;
}

#ifndef _WIN32

std::string trim_copy(const std::string& s) {
  std::size_t a = 0, b = s.size();
  while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return s.substr(a, b - a);
}

bool parse_listen_inodes_for_port(int port, std::vector<std::string>* inodes) {
  if (port <= 0 || port > 65535) return false;
  const char* files[] = {"/proc/net/tcp", "/proc/net/tcp6"};
  for (const char* file : files) {
    std::ifstream in(file);
    if (!in) continue;
    std::string line;
    std::getline(in, line);  // header
    while (std::getline(in, line)) {
      std::istringstream ss(line);
      std::string sl, local, remote, state, txrx, trwhen, retrnsmt, uid,
          timeout, inode;
      if (!(ss >> sl >> local >> remote >> state >> txrx >> trwhen >>
            retrnsmt >> uid >> timeout >> inode)) {
        continue;
      }
      if (state != "0A") continue;
      const std::size_t colon = local.rfind(':');
      if (colon == std::string::npos) continue;
      const std::string port_hex = local.substr(colon + 1);
      char* end = nullptr;
      const long p = std::strtol(port_hex.c_str(), &end, 16);
      if (end == port_hex.c_str() || p != port) continue;
      if (!inode.empty() && inode != "0") inodes->push_back(inode);
    }
  }
  return !inodes->empty();
}

bool read_proc_stat(int pid, uint64_t* cpu_ticks, uint64_t* rss_pages) {
  std::ifstream in("/proc/" + std::to_string(pid) + "/stat");
  if (!in) return false;
  std::string line;
  if (!std::getline(in, line)) return false;
  const std::size_t rp = line.rfind(')');
  if (rp == std::string::npos) return false;
  std::istringstream rest(line.substr(rp + 1));
  std::string tok;
  std::vector<std::string> fields;
  while (rest >> tok) fields.push_back(tok);
  // fields[0] is state (stat field 3); utime=field14 -> fields[11],
  // stime=field15 -> fields[12], rss=field24 -> fields[21].
  if (fields.size() < 22) return false;
  const unsigned long long utime = std::strtoull(fields[11].c_str(), nullptr, 10);
  const unsigned long long stime = std::strtoull(fields[12].c_str(), nullptr, 10);
  const long long rss = std::strtoll(fields[21].c_str(), nullptr, 10);
  *cpu_ticks = utime + stime;
  *rss_pages = rss > 0 ? static_cast<uint64_t>(rss) : 0;
  return true;
}

uint64_t read_meminfo_bytes(const char* key) {
  std::ifstream in("/proc/meminfo");
  if (!in) return 0;
  std::string line;
  const std::string wanted = key;
  while (std::getline(in, line)) {
    if (line.compare(0, wanted.size(), wanted) != 0) continue;
    std::istringstream ss(line.substr(wanted.size()));
    unsigned long long kb = 0;
    ss >> kb;
    return kb * 1024ull;
  }
  return 0;
}

#endif

}  // namespace

bool IsLocalHost(const std::string& host) {
  const std::string h = lower_copy(host);
  return h.empty() || h == "localhost" || h == "127.0.0.1" ||
         h.rfind("127.", 0) == 0 || h == "::1" || h == "[::1]";
}

int FindListenPid(int port) {
#ifdef _WIN32
  if (port <= 0 || port > 65535) return 0;
  auto find_in_table = [&](ULONG family, TCP_TABLE_CLASS cls) -> int {
    ULONG size = 0;
    DWORD rc = GetExtendedTcpTable(nullptr, &size, FALSE, family, cls, 0);
    if (rc != ERROR_INSUFFICIENT_BUFFER || size == 0) return 0;
    std::vector<unsigned char> buf(size);
    rc = GetExtendedTcpTable(buf.data(), &size, FALSE, family, cls, 0);
    if (rc != NO_ERROR) return 0;
    if (family == AF_INET) {
      auto* table = reinterpret_cast<MIB_TCPTABLE_OWNER_PID*>(buf.data());
      for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const auto& row = table->table[i];
        if (ntohs(static_cast<u_short>(row.dwLocalPort)) == port) {
          return static_cast<int>(row.dwOwningPid);
        }
      }
    } else {
      auto* table = reinterpret_cast<MIB_TCP6TABLE_OWNER_PID*>(buf.data());
      for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const auto& row = table->table[i];
        if (ntohs(static_cast<u_short>(row.dwLocalPort)) == port) {
          return static_cast<int>(row.dwOwningPid);
        }
      }
    }
    return 0;
  };
  int pid = find_in_table(AF_INET, TCP_TABLE_OWNER_PID_LISTENER);
  if (pid == 0) pid = find_in_table(AF_INET6, TCP_TABLE_OWNER_PID_LISTENER);
  return pid;
#else
  std::vector<std::string> inodes;
  if (!parse_listen_inodes_for_port(port, &inodes)) return 0;
  DIR* proc = opendir("/proc");
  if (proc == nullptr) return 0;
  while (dirent* ent = readdir(proc)) {
    if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
    const std::string pid_text = ent->d_name;
    const std::string fd_dir = "/proc/" + pid_text + "/fd";
    DIR* fds = opendir(fd_dir.c_str());
    if (fds == nullptr) continue;
    bool matched = false;
    while (dirent* fd = readdir(fds)) {
      if (fd->d_name[0] == '.') continue;
      char link_path[512];
      std::snprintf(link_path, sizeof(link_path), "%s/%s", fd_dir.c_str(),
                    fd->d_name);
      char target[256];
      const ssize_t n = readlink(link_path, target, sizeof(target) - 1);
      if (n <= 0) continue;
      target[n] = '\0';
      const std::string link(target);
      if (link.compare(0, 8, "socket:[") != 0) continue;
      const std::string ino = link.substr(8, link.size() - 9);
      for (const std::string& want : inodes) {
        if (ino == want) {
          matched = true;
          break;
        }
      }
      if (matched) break;
    }
    closedir(fds);
    if (matched) {
      closedir(proc);
      return std::atoi(pid_text.c_str());
    }
  }
  closedir(proc);
  return 0;
#endif
}

ProcMetrics ReadProcMetrics(int pid) {
  ProcMetrics out;
  if (pid <= 0) return out;
#ifdef _WIN32
  HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ,
                         FALSE, static_cast<DWORD>(pid));
  if (h == nullptr) return out;
  FILETIME creation{}, exit_time{}, kernel{}, user{};
  PROCESS_MEMORY_COUNTERS pmc{};
  pmc.cb = sizeof(pmc);
  bool ok = false;
  if (GetProcessTimes(h, &creation, &exit_time, &kernel, &user) &&
      GetProcessMemoryInfo(h, &pmc, sizeof(pmc))) {
    auto ft_to_u64 = [](const FILETIME& ft) -> uint64_t {
      ULARGE_INTEGER u;
      u.LowPart = ft.dwLowDateTime;
      u.HighPart = ft.dwHighDateTime;
      return static_cast<uint64_t>(u.QuadPart);
    };
    out.rss_bytes = static_cast<uint64_t>(pmc.WorkingSetSize);
    out.cpu_ticks = ft_to_u64(kernel) + ft_to_u64(user);
    out.ticks_per_sec = 10000000ull;  // FILETIME is 100ns units
    out.ok = true;
    ok = true;
  }
  CloseHandle(h);
  (void)ok;
  return out;
#else
  uint64_t ticks = 0;
  uint64_t pages = 0;
  if (!read_proc_stat(pid, &ticks, &pages)) return out;
  const long page_size = sysconf(_SC_PAGESIZE);
  const long clk = sysconf(_SC_CLK_TCK);
  if (page_size <= 0 || clk <= 0) return out;
  out.rss_bytes = pages * static_cast<uint64_t>(page_size);
  out.cpu_ticks = ticks;
  out.ticks_per_sec = static_cast<uint64_t>(clk);
  out.ok = true;
  return out;
#endif
}

SystemMetrics ReadSystemMetrics() {
  SystemMetrics out;
#ifdef _WIN32
  MEMORYSTATUSEX mem{};
  mem.dwLength = sizeof(mem);
  if (!GlobalMemoryStatusEx(&mem)) return out;
  FILETIME idle{}, kernel{}, user{};
  if (!GetSystemTimes(&idle, &kernel, &user)) return out;
  auto ft_to_u64 = [](const FILETIME& ft) -> uint64_t {
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return static_cast<uint64_t>(u.QuadPart);
  };
  const uint64_t idle_t = ft_to_u64(idle);
  const uint64_t kernel_t = ft_to_u64(kernel);
  const uint64_t user_t = ft_to_u64(user);
  const uint64_t total = kernel_t + user_t;
  out.total_ticks = total > idle_t ? total : idle_t;
  out.busy_ticks = out.total_ticks - idle_t;
  out.total_mem_bytes = static_cast<uint64_t>(mem.ullTotalPhys);
  out.avail_mem_bytes = static_cast<uint64_t>(mem.ullAvailPhys);
  out.ticks_per_sec = 10000000ull;
  out.ok = true;
  return out;
#else
  out.total_mem_bytes = read_meminfo_bytes("MemTotal:");
  out.avail_mem_bytes = read_meminfo_bytes("MemAvailable:");
  std::ifstream in("/proc/stat");
  std::string line;
  if (!in || !std::getline(in, line)) return out;
  std::istringstream ss(line);
  std::string cpu;
  ss >> cpu;
  std::vector<unsigned long long> vals;
  unsigned long long v = 0;
  while (ss >> v) vals.push_back(v);
  if (vals.size() < 4) return out;
  uint64_t total = 0;
  for (std::size_t i = 0; i < vals.size() && i < 8; ++i) total += vals[i];
  const uint64_t idle = vals[3] + (vals.size() > 4 ? vals[4] : 0);
  const long clk = sysconf(_SC_CLK_TCK);
  if (clk <= 0) return out;
  out.total_ticks = total;
  out.busy_ticks = total > idle ? total - idle : 0;
  out.ticks_per_sec = static_cast<uint64_t>(clk);
  out.ok = out.total_mem_bytes > 0;
  return out;
#endif
}

}  // namespace mdp
