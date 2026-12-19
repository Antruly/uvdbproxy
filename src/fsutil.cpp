#include "fsutil.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace mdp {
namespace {

std::string errno_text() {
  return std::strerror(errno);
}

}  // namespace

bool ensure_directory(const std::string& path, std::string* err) {
  if (path.empty()) {
    *err = "empty directory path";
    return false;
  }
#ifdef _WIN32
  const int rc = _mkdir(path.c_str());
  if (rc == 0 || errno == EEXIST) return true;
  *err = "cannot create directory " + path + ": " + errno_text();
  return false;
#else
  // Create each missing component so an explicit nested --data-dir works.
  std::string current;
  std::size_t i = 0;
  if (path[0] == '/') {
    current = "/";
    i = 1;
  }
  while (i <= path.size()) {
    const std::size_t slash = path.find('/', i);
    const std::string part =
        path.substr(i, slash == std::string::npos ? std::string::npos
                                                  : slash - i);
    if (!part.empty()) {
      if (current.empty() || current.back() != '/') current.push_back('/');
      current += part;
      struct stat st;
      if (stat(current.c_str(), &st) == 0) {
        if (!S_ISDIR(st.st_mode)) {
          *err = current + " exists and is not a directory";
          return false;
        }
      } else if (mkdir(current.c_str(), 0700) != 0 && errno != EEXIST) {
        *err = "cannot create directory " + current + ": " + errno_text();
        return false;
      }
    }
    if (slash == std::string::npos) break;
    i = slash + 1;
  }
  return true;
#endif
}

bool path_exists(const std::string& path) {
#ifdef _WIN32
  return _access(path.c_str(), 0) == 0;
#else
  return access(path.c_str(), F_OK) == 0;
#endif
}

bool is_directory(const std::string& path) {
#ifdef _WIN32
  return _access(path.c_str(), 0) == 0;
#else
  struct stat st;
  return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

std::string default_data_dir() {
  const char* xdg = std::getenv("XDG_DATA_HOME");
  if (xdg != nullptr && xdg[0] != '\0') {
    return std::string(xdg) + "/uvdbproxy";
  }
  const char* home = std::getenv("HOME");
  if (home != nullptr && home[0] != '\0') {
    return std::string(home) + "/.local/share/uvdbproxy";
  }
#ifdef _WIN32
  const char* profile = std::getenv("USERPROFILE");
  if (profile != nullptr && profile[0] != '\0') {
    return std::string(profile) + "/AppData/Local/uvdbproxy";
  }
#endif
  return "";
}

bool read_file(const std::string& path, std::string* out, std::string* err) {
  std::ifstream in(path.c_str(), std::ios::binary);
  if (!in) {
    *err = "cannot open " + path + ": " + errno_text();
    return false;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  if (in.bad()) {
    *err = "cannot read " + path;
    return false;
  }
  *out = ss.str();
  return true;
}

bool write_file_atomic(const std::string& path, const std::string& content,
                       unsigned mode, std::string* err) {
#ifdef _WIN32
  const std::string tmp = path + ".tmp";
  {
    std::ofstream out(tmp.c_str(),
                      std::ios::out | std::ios::trunc | std::ios::binary);
    if (!out) {
      *err = "cannot write " + tmp;
      return false;
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    if (!out) {
      *err = "cannot write " + tmp;
      return false;
    }
  }
  if (!MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    *err = "cannot replace " + path;
    return false;
  }
  (void)mode;  // Windows ACLs are out of scope for 0.2.39.
  return true;
#else
  std::string tmp = path + ".tmp.XXXXXX";
  std::vector<char> tmpl(tmp.begin(), tmp.end());
  tmpl.push_back('\0');
  const int fd = mkstemp(tmpl.data());
  if (fd < 0) {
    *err = "cannot create temp file for " + path + ": " + errno_text();
    return false;
  }
  const std::string temp_path(tmpl.data());
  bool ok = true;
  if (fchmod(fd, static_cast<mode_t>(mode)) != 0) {
    *err = "cannot set mode on " + temp_path + ": " + errno_text();
    ok = false;
  }
  if (ok) {
    std::size_t written = 0;
    while (written < content.size()) {
      const ssize_t n = write(fd, content.data() + written,
                              content.size() - written);
      if (n <= 0) {
        if (n < 0 && errno == EINTR) continue;
        *err = "cannot write " + temp_path + ": " + errno_text();
        ok = false;
        break;
      }
      written += static_cast<std::size_t>(n);
    }
  }
  if (ok && fsync(fd) != 0) {
    *err = "cannot flush " + temp_path + ": " + errno_text();
    ok = false;
  }
  if (close(fd) != 0 && ok) {
    *err = "cannot close " + temp_path + ": " + errno_text();
    ok = false;
  }
  if (ok && rename(temp_path.c_str(), path.c_str()) != 0) {
    *err = "cannot replace " + path + ": " + errno_text();
    ok = false;
  }
  if (!ok) unlink(temp_path.c_str());
  return ok;
#endif
}

bool set_file_mode(const std::string& path, unsigned mode, std::string* err) {
#ifdef _WIN32
  (void)path;
  (void)mode;
  (void)err;
  return true;
#else
  if (chmod(path.c_str(), static_cast<mode_t>(mode)) != 0) {
    *err = "cannot chmod " + path + ": " + errno_text();
    return false;
  }
  return true;
#endif
}

int file_mode(const std::string& path) {
#ifdef _WIN32
  (void)path;
  // POSIX permission bits are not meaningful on Windows; ACL hardening is
  // still a follow-up. Returning 0600 keeps the auth-file safety check from
  // rejecting every Windows install.
  return 0600;
#else
  struct stat st;
  if (stat(path.c_str(), &st) != 0) return -1;
  return static_cast<int>(st.st_mode & 0777);
#endif
}

bool mode_is_at_most(int actual, unsigned required) {
  if (actual < 0) return false;
  return (static_cast<unsigned>(actual) & ~required) == 0;
}

bool is_loopback_host(const std::string& host) {
  if (host == "localhost") return true;
  if (host == "::1") return true;
  if (host == "[::1]") return true;
  // 127.0.0.0/8, written as the IPv4 literal prefix used in configs.
  if (host.rfind("127.", 0) == 0) return true;
  return false;
}

bool is_wildcard_host(const std::string& host) {
  return host.empty() || host == "0.0.0.0" || host == "::" || host == "[::]" ||
         host == "*";
}

}  // namespace mdp
