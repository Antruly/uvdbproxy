#include "auth.h"

#include <cctype>
#include <cstdio>
#include <utility>

#include "crypto.h"
#include "fsutil.h"
#include "json.h"

namespace mdp {
namespace {

constexpr unsigned kAuthFileMode = 0600;
constexpr std::size_t kSaltLen = 16;
constexpr std::size_t kHashLen = 32;
constexpr std::size_t kNativeHashLen = 20;

// JSON string literal. Duplicated from compare.cpp's json_quote() on purpose:
// that one is a protocol/log helper, and auth must not depend on the mirror
// comparison machinery. The escaping rules are the same.
std::string json_quote_local(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 2);
  out.push_back('"');
  for (unsigned char c : s) {
    switch (c) {
      case '"': out.append("\\\""); break;
      case '\\': out.append("\\\\"); break;
      case '\b': out.append("\\b"); break;
      case '\f': out.append("\\f"); break;
      case '\n': out.append("\\n"); break;
      case '\r': out.append("\\r"); break;
      case '\t': out.append("\\t"); break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          out.append(buf);
        } else {
          out.push_back(static_cast<char>(c));
        }
    }
  }
  out.push_back('"');
  return out;
}

bool is_blank(const std::string& s) {
  for (char c : s) {
    if (!std::isspace(static_cast<unsigned char>(c))) return false;
  }
  return true;
}

}  // namespace

std::string validate_admin_username(const std::string& name) {
  if (name.empty()) return "管理员用户名不能为空";
  if (utf8_length(name) == 0) return "管理员用户名必须是有效的 UTF-8";
  if (utf8_length(name) > kMaxUsernameLength) {
    return "管理员用户名不能超过 64 个字符";
  }
  for (char c : name) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (u < 0x20 || u == 0x7f) return "管理员用户名不能包含控制字符";
  }
  if (is_blank(name)) return "管理员用户名不能为空";
  return "";
}

std::string validate_admin_password(const std::string& password) {
  if (password.empty()) return "管理员密码不能为空";
  const std::size_t len = utf8_length(password);
  if (len == 0) return "管理员密码必须是有效的 UTF-8";
  if (len < kAdminPasswordMinLength) {
    return "管理员密码至少需要 12 个字符";
  }
  if (len > 1024) return "管理员密码不能超过 1024 个字符";
  return "";
}

std::string validate_proxy_username(const std::string& name) {
  if (name.empty()) return "代理用户名不能为空";
  if (utf8_length(name) == 0) return "代理用户名必须是有效的 UTF-8";
  if (utf8_length(name) > kMaxUsernameLength) {
    return "代理用户名不能超过 64 个字符";
  }
  for (char c : name) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (u < 0x20 || u == 0x7f) return "代理用户名不能包含控制字符";
  }
  if (is_blank(name)) return "代理用户名不能为空";
  return "";
}

std::string validate_proxy_password(const std::string& password) {
  // Deliberately no complexity/minimum-length rule: real deployments often
  // use short simple proxy passwords. Only reject empty/invalid input and
  // keep a sane upper bound.
  if (password.empty()) return "代理密码不能为空";
  const std::size_t len = utf8_length(password);
  if (len == 0) return "代理密码必须是有效的 UTF-8";
  if (len > 1024) return "代理密码不能超过 1024 个字符";
  return "";
}

AuthStore::AuthStore(std::string data_dir)
    : data_dir_(std::move(data_dir)),
      path_(data_dir_ + "/auth.json") {}

bool AuthStore::initialized() const {
  std::lock_guard<std::mutex> lock(mu_);
  return initialized_;
}

bool AuthStore::has_proxy_users() const {
  std::lock_guard<std::mutex> lock(mu_);
  return !proxy_users_.empty();
}

std::vector<std::string> AuthStore::proxy_usernames() const {
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<std::string> out;
  out.reserve(proxy_users_.size());
  for (const ProxyUser& u : proxy_users_) out.push_back(u.username);
  return out;
}

bool AuthStore::find_proxy_user(const std::string& username,
                                ProxyUser* out) const {
  std::lock_guard<std::mutex> lock(mu_);
  // MySQL user names are case-sensitive on Linux; compare exactly.
  for (const ProxyUser& u : proxy_users_) {
    if (u.username == username) {
      *out = u;
      return true;
    }
  }
  return false;
}

bool AuthStore::add_proxy_user(const std::string& username,
                               const std::string& password,
                               const std::string& upstream_user,
                               bool allow_ddl, std::string* err) {
  std::string msg = validate_proxy_username(username);
  if (!msg.empty()) { *err = msg; return false; }
  msg = validate_proxy_password(password);
  if (!msg.empty()) { *err = msg; return false; }
  if (upstream_user.empty()) { *err = "上游用户名不能为空"; return false; }

  std::lock_guard<std::mutex> lock(mu_);
  if (!initialized_) {
    *err = "尚未初始化，请先完成 /setup";
    return false;
  }
  for (const ProxyUser& u : proxy_users_) {
    if (u.username == username) {
      *err = "代理用户 '" + username + "' 已存在";
      return false;
    }
  }
  ProxyUser proxy;
  proxy.username = username;
  proxy.native_password_hash = mysql_native_password_hash(password);
  proxy.upstream_user = upstream_user;
  proxy.allow_ddl = allow_ddl;
  proxy_users_.push_back(proxy);
  if (!persist_locked(err)) {
    proxy_users_.pop_back();
    return false;
  }
  return true;
}

bool AuthStore::update_proxy_user(const std::string& username,
                                  const std::string& password, bool allow_ddl,
                                  std::string* err) {
  std::string msg;
  if (!password.empty()) {
    msg = validate_proxy_password(password);
    if (!msg.empty()) { *err = msg; return false; }
  }
  std::lock_guard<std::mutex> lock(mu_);
  for (ProxyUser& u : proxy_users_) {
    if (u.username != username) continue;
    ProxyUser old = u;
    u.allow_ddl = allow_ddl;
    if (!password.empty()) {
      u.native_password_hash = mysql_native_password_hash(password);
    }
    if (!persist_locked(err)) {
      u = old;
      return false;
    }
    return true;
  }
  *err = "代理用户 '" + username + "' 不存在";
  return false;
}

bool AuthStore::remove_proxy_user(const std::string& username,
                                  std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  for (std::size_t i = 0; i < proxy_users_.size(); ++i) {
    if (proxy_users_[i].username != username) continue;
    if (proxy_users_.size() <= 1) {
      *err = "至少需要保留一个代理用户";
      return false;
    }
    ProxyUser removed = proxy_users_[i];
    proxy_users_.erase(proxy_users_.begin() + static_cast<long>(i));
    if (!persist_locked(err)) {
      proxy_users_.insert(proxy_users_.begin() + static_cast<long>(i), removed);
      return false;
    }
    return true;
  }
  *err = "代理用户 '" + username + "' 不存在";
  return false;
}

bool AuthStore::list_proxy_users(std::vector<ProxyUser>* out) const {
  if (out == nullptr) return false;
  std::lock_guard<std::mutex> lock(mu_);
  *out = proxy_users_;
  return true;
}

bool AuthStore::verify_admin(const std::string& username,
                             const std::string& password) {
  AdminCredential admin;
  bool present = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (!initialized_) return false;
    admin = admin_;
    present = true;
  }
  if (!present) return false;
  // Always run PBKDF2 once, even for a wrong user name, so the response time
  // does not reveal which half of the credentials was wrong.
  std::string derived;
  if (!pbkdf2_hmac_sha256(password, admin.salt, admin.iterations, kHashLen,
                         &derived)) {
    return false;
  }
  const bool password_ok = constant_time_equal(derived, admin.hash);
  const bool user_ok = constant_time_equal(username, admin.username);
  return password_ok && user_ok;
}

bool AuthStore::validate_username(const std::string& name, std::string* err) {
  const std::string msg = validate_admin_username(name);
  if (!msg.empty()) {
    *err = msg;
    return false;
  }
  return true;
}

bool AuthStore::create(const std::string& admin_username,
                       const std::string& admin_password,
                       const std::string& proxy_username,
                       const std::string& proxy_password,
                       const std::string& upstream_user, std::string* err,
                       bool allow_ddl) {
  std::string msg = validate_admin_username(admin_username);
  if (!msg.empty()) {
    *err = msg;
    return false;
  }
  msg = validate_admin_password(admin_password);
  if (!msg.empty()) {
    *err = msg;
    return false;
  }
  msg = validate_proxy_username(proxy_username);
  if (!msg.empty()) {
    *err = msg;
    return false;
  }
  msg = validate_proxy_password(proxy_password);
  if (!msg.empty()) {
    *err = msg;
    return false;
  }
  if (upstream_user.empty()) {
    *err = "上游用户名不能为空";
    return false;
  }

  std::lock_guard<std::mutex> lock(mu_);
  if (initialized_) {
    *err = "初始化已完成，不能重复执行";
    return false;
  }

  AdminCredential admin;
  admin.username = admin_username;
  if (!random_bytes(kSaltLen, &admin.salt)) {
    *err = "无法从系统获取安全随机数";
    return false;
  }
  if (!pbkdf2_hmac_sha256(admin_password, admin.salt, kAdminMinIterations,
                         kHashLen, &admin.hash)) {
    *err = "密码哈希计算失败";
    return false;
  }
  admin.iterations = kAdminMinIterations;

  ProxyUser proxy;
  proxy.username = proxy_username;
  proxy.native_password_hash = mysql_native_password_hash(proxy_password);
  proxy.upstream_user = upstream_user;
  proxy.allow_ddl = allow_ddl;

  if (!ensure_directory(data_dir_, err)) return false;

  admin_ = admin;
  proxy_users_.clear();
  proxy_users_.push_back(proxy);
  initialized_ = true;
  if (!persist_locked(err)) {
    // Roll back so a failed first write leaves the store uninitialized and
    // setup can be retried.
    initialized_ = false;
    proxy_users_.clear();
    admin_ = AdminCredential();
    return false;
  }
  return true;
}

bool AuthStore::persist_locked(std::string* err) {
  std::string body = "{\n  \"version\": 1,\n  \"admin\": {\n";
  body += "    \"username\": " + json_quote_local(admin_.username) + ",\n";
  body += "    \"salt\": " + json_quote_local(base64_encode(admin_.salt)) +
          ",\n";
  body += "    \"hash\": " + json_quote_local(base64_encode(admin_.hash)) +
          ",\n";
  body += "    \"iterations\": " + std::to_string(admin_.iterations) + "\n";
  body += "  },\n  \"proxy_users\": [\n";
  for (std::size_t i = 0; i < proxy_users_.size(); ++i) {
    const ProxyUser& u = proxy_users_[i];
    body += "    {\n";
    body += "      \"username\": " + json_quote_local(u.username) + ",\n";
    body += "      \"native_password_hash\": " +
            json_quote_local(base64_encode(u.native_password_hash)) + ",\n";
    body += "      \"upstream_user\": " +
            json_quote_local(u.upstream_user) + ",\n";
    body += "      \"allow_ddl\": ";
    body += u.allow_ddl ? "true" : "false";
    body += "\n    }";
    if (i + 1 < proxy_users_.size()) body += ",";
    body += "\n";
  }
  body += "  ]\n}\n";

  if (!write_file_atomic(path_, body, kAuthFileMode, err)) return false;
  // write_file_atomic already chmods the temp file; verify the final path in
  // case the rename crossed onto a filesystem that ignores the mode.
  const int mode = file_mode(path_);
  if (!mode_is_at_most(mode, kAuthFileMode)) {
    *err = "auth file permission is not 0600 after write";
    return false;
  }
  return true;
}

bool AuthStore::load(std::string* err) {
  std::lock_guard<std::mutex> lock(mu_);
  initialized_ = false;
  admin_ = AdminCredential();
  proxy_users_.clear();

  if (!path_exists(path_)) return true;

  const int mode = file_mode(path_);
  if (!mode_is_at_most(mode, kAuthFileMode)) {
    *err = "auth file " + path_ +
           " has unsafe permissions; expected 0600 (refusing to start)";
    return false;
  }

  std::string text;
  if (!read_file(path_, &text, err)) return false;

  JsonValue root;
  std::string perr;
  if (!json_parse(text, &root, &perr) || !root.is_object()) {
    *err = "auth file " + path_ + " is not valid JSON (" + perr + ")";
    return false;
  }
  const JsonValue* admin_v = root.find("admin");
  if (admin_v == nullptr || !admin_v->is_object()) {
    *err = "auth file " + path_ + " is missing the admin object";
    return false;
  }
  AdminCredential admin;
  admin.username = admin_v->string_or("username", "");
  std::string salt_b64 = admin_v->string_or("salt", "");
  std::string hash_b64 = admin_v->string_or("hash", "");
  const JsonValue* iter_v = admin_v->find("iterations");
  if (admin.username.empty() || salt_b64.empty() || hash_b64.empty() ||
      iter_v == nullptr || !iter_v->is_number()) {
    *err = "auth file " + path_ + " has an incomplete admin record";
    return false;
  }
  const double iters = iter_v->number;
  if (iters < static_cast<double>(kAdminMinIterations) || iters > 1e9) {
    *err = "auth file " + path_ + " has an invalid iteration count";
    return false;
  }
  admin.iterations = static_cast<uint32_t>(iters);
  if (!base64_decode(salt_b64, &admin.salt) || admin.salt.size() != kSaltLen) {
    *err = "auth file " + path_ + " has an invalid salt";
    return false;
  }
  if (!base64_decode(hash_b64, &admin.hash) || admin.hash.size() != kHashLen) {
    *err = "auth file " + path_ + " has an invalid hash";
    return false;
  }

  std::vector<ProxyUser> users;
  const JsonValue* users_v = root.find("proxy_users");
  if (users_v != nullptr) {
    if (!users_v->is_array()) {
      *err = "auth file " + path_ + " has a non-array proxy_users";
      return false;
    }
    for (const JsonValue& u : users_v->items) {
      if (!u.is_object()) {
        *err = "auth file " + path_ + " has an invalid proxy_users entry";
        return false;
      }
      ProxyUser user;
      user.username = u.string_or("username", "");
      const std::string nh = u.string_or("native_password_hash", "");
      user.upstream_user = u.string_or("upstream_user", "");
      const JsonValue* ddl_v = u.find("allow_ddl");
      user.allow_ddl =
          (ddl_v != nullptr && ddl_v->is_bool()) ? ddl_v->boolean : true;
      if (user.username.empty() || nh.empty()) {
        *err = "auth file " + path_ + " has an incomplete proxy user";
        return false;
      }
      if (!base64_decode(nh, &user.native_password_hash) ||
          user.native_password_hash.size() != kNativeHashLen) {
        *err = "auth file " + path_ +
               " has an invalid proxy password hash";
        return false;
      }
      users.push_back(std::move(user));
    }
  }

  admin_ = admin;
  proxy_users_ = std::move(users);
  initialized_ = true;
  return true;
}

}  // namespace mdp
