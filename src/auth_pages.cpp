#include "auth_pages.h"

#include <mutex>

namespace mdp {

// Shared visual shell. Deliberately minimal and accessible: labelled inputs,
// a visible error region with role="alert", no external resources.
const char kAuthShellPrefix[] = R"HTML(<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>)HTML";

const char kAuthShellStyle[] = R"HTML(</title>
<style>
:root{--bg:#0b1020;--panel:#121a2e;--line:#23314f;--text:#e7edf8;--muted:#93a4c3;--red:#ff647c;--green:#39d98a}
*{box-sizing:border-box}
body{margin:0;min-height:100vh;display:flex;align-items:center;justify-content:center;background:linear-gradient(160deg,#0b1020,#101a31 60%,#0b1020);color:var(--text);font:14px/1.6 -apple-system,BlinkMacSystemFont,"Segoe UI","Microsoft YaHei",sans-serif;padding:24px}
.card{width:100%;max-width:520px;background:var(--panel);border:1px solid var(--line);border-radius:16px;padding:26px 28px;box-shadow:0 20px 60px rgba(0,0,0,.35)}
h1{font-size:20px;margin:0 0 6px}
.sub{color:var(--muted);font-size:13px;margin-bottom:20px}
label{display:block;font-size:13px;color:#c9d6ea;margin:14px 0 5px}
input{width:100%;background:#0d172a;border:1px solid var(--line);color:var(--text);border-radius:9px;padding:10px 12px;font:inherit}
input:focus{outline:2px solid #2e70b5;outline-offset:1px}
.hint{color:var(--muted);font-size:12px;margin-top:4px}
button{width:100%;margin-top:20px;border:1px solid #2e70b5;background:#1e4f83;color:var(--text);border-radius:9px;padding:11px 14px;font:inherit;font-weight:600;cursor:pointer}
button:disabled{opacity:.55;cursor:not-allowed}
.alert{display:none;margin-top:16px;border:1px solid #7d2f45;background:#361a25;color:#ffd2dd;border-radius:9px;padding:10px 12px;font-size:13px}
.alert.show{display:block}
.alert.ok{border-color:#247d59;background:#163326;color:#c6f3dd}
.sep{border-top:1px solid var(--line);margin:22px 0 4px}
.sec{font-size:13px;color:#c9d6ea;font-weight:600;margin:18px 0 2px}
</style>
</head>
<body>
<main class="card">
)HTML";

const char kSetupBody[] = R"HTML(<h1>初始化 uvdbproxy</h1>
<div class="sub">首次启动必须先在这里创建管理员账号和代理访问账号（MySQL 客户端在初始化完成前会被拒绝，这是安全设计）。密码只保存哈希，不会以明文写入磁盘或日志。完成后进入控制台，在「设置」页配置主库/从库连接并保存，重启 uvdbproxy 生效。</div>
<form id="setupForm" autocomplete="off" novalidate>
  <div class="sec">管理员（Web 控制台登录）</div>
  <label for="adminUser">管理员用户名</label>
  <input id="adminUser" name="admin_user" type="text" required maxlength="64" autocomplete="username">
  <label for="adminPass">管理员密码</label>
  <input id="adminPass" name="admin_password" type="password" required minlength="12" autocomplete="new-password">
  <div class="hint">至少 12 个字符</div>
  <label for="adminPass2">确认管理员密码</label>
  <input id="adminPass2" name="admin_password_confirm" type="password" required minlength="12" autocomplete="new-password">
  <div class="sep"></div>
  <div class="sec">代理访问账号（MySQL 客户端连接 uvdbproxy 时使用）</div>
  <label for="proxyUser">代理用户名</label>
  <input id="proxyUser" name="proxy_username" type="text" required maxlength="64" autocomplete="username">
  <label for="proxyPass">代理密码</label>
  <input id="proxyPass" name="proxy_password" type="password" required autocomplete="new-password">
  <div class="hint">不设长度/复杂度规则；只保存 MySQL 原生密码哈希</div>
  <label for="proxyPass2">确认代理密码</label>
  <input id="proxyPass2" name="proxy_password_confirm" type="password" required autocomplete="new-password">
  <label style="display:flex;align-items:center;gap:8px;margin-top:16px">
    <input id="allowDdl" type="checkbox" checked style="width:auto">
    <span>允许该代理用户执行 DDL（CREATE / ALTER / DROP / TRUNCATE / RENAME）</span>
  </label>
  <button id="submitBtn" type="submit">创建并进入控制台</button>
  <div id="msg" class="alert" role="alert" aria-live="polite"></div>
</form>
<script>
const $ = (id) => document.getElementById(id);
function show(text, ok) {
  const el = $('msg');
  el.textContent = text;
  el.className = 'alert show' + (ok ? ' ok' : '');
}
$('setupForm').addEventListener('submit', async (e) => {
  e.preventDefault();
  const body = {
    admin_user: $('adminUser').value,
    admin_password: $('adminPass').value,
    admin_password_confirm: $('adminPass2').value,
    proxy_username: $('proxyUser').value,
    proxy_password: $('proxyPass').value,
    proxy_password_confirm: $('proxyPass2').value,
    allow_ddl: $('allowDdl').checked
  };
  if (body.admin_password !== body.admin_password_confirm) { show('两次管理员密码不一致'); return; }
  if (body.proxy_password !== body.proxy_password_confirm) { show('两次代理密码不一致'); return; }
  $('submitBtn').disabled = true;
  try {
    const r = await fetch('/api/setup', {
      method: 'POST',
      headers: {'content-type': 'application/json'},
      body: JSON.stringify(body)
    });
    const data = await r.json().catch(() => ({}));
    if (r.ok && data.ok) {
      show('初始化完成，正在进入控制台…', true);
      location.href = '/';
      return;
    }
    show(data.error || ('初始化失败（HTTP ' + r.status + '）'));
  } catch (err) {
    show('请求失败，请重试');
  } finally {
    $('submitBtn').disabled = false;
  }
});
</script>
)HTML";

const char kLoginBody[] = R"HTML(<h1>uvdbproxy 控制台</h1>
<div class="sub">请使用管理员账号登录。会话 12 小时后过期。</div>
<form id="loginForm" autocomplete="off" novalidate>
  <label for="user">管理员用户名</label>
  <input id="user" name="username" type="text" required autocomplete="username" autofocus>
  <label for="pass">密码</label>
  <input id="pass" name="password" type="password" required autocomplete="current-password">
  <button id="submitBtn" type="submit">登录</button>
  <div id="msg" class="alert" role="alert" aria-live="polite"></div>
</form>
<script>
const $ = (id) => document.getElementById(id);
function show(text) {
  const el = $('msg');
  el.textContent = text;
  el.className = 'alert show';
}
$('loginForm').addEventListener('submit', async (e) => {
  e.preventDefault();
  $('submitBtn').disabled = true;
  try {
    const r = await fetch('/api/login', {
      method: 'POST',
      headers: {'content-type': 'application/json'},
      body: JSON.stringify({username: $('user').value, password: $('pass').value})
    });
    const data = await r.json().catch(() => ({}));
    if (r.ok && data.ok) { location.href = '/'; return; }
    show(r.status === 429 ? '尝试次数过多，请稍后再试' : (data.error || '用户名或密码错误'));
  } catch (err) {
    show('请求失败，请重试');
  } finally {
    $('submitBtn').disabled = false;
  }
});
</script>
)HTML";

const char kAuthShellSuffix[] = R"HTML(</main>
</body>
</html>)HTML";

namespace {

std::string assemble(const char* title, const char* body) {
  std::string out;
  out.reserve(8192);
  out += kAuthShellPrefix;
  out += title;
  out += kAuthShellStyle;
  out += body;
  out += kAuthShellSuffix;
  return out;
}

}  // namespace

const std::string& setup_page_html() {
  static const std::string page = assemble("初始化 uvdbproxy", kSetupBody);
  return page;
}

const std::string& login_page_html() {
  static const std::string page = assemble("uvdbproxy 控制台", kLoginBody);
  return page;
}

}  // namespace mdp
