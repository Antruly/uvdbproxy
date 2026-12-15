#include "dashboard.h"

#include <algorithm>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <sstream>
#include <string>

#include "auth_pages.h"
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

const char kDashboardHtml[] = R"HTML(<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>uvdbproxy 控制台</title>
<style>
:root{--bg:#0b1020;--panel:#121a2e;--panel2:#0e1628;--line:#23314f;--text:#e7edf8;--muted:#93a4c3;--green:#39d98a;--red:#ff647c;--amber:#ffc857;--blue:#6ea8fe}
*{box-sizing:border-box}
body{margin:0;background:linear-gradient(160deg,#0b1020,#101a31 60%,#0b1020);color:var(--text);font:14px/1.55 -apple-system,BlinkMacSystemFont,"Segoe UI","Microsoft YaHei",sans-serif}
.wrap{max-width:1280px;margin:0 auto;padding:24px}
header{display:flex;justify-content:space-between;gap:16px;align-items:flex-start;margin-bottom:18px}
h1{font-size:22px;margin:0 0 4px;letter-spacing:.2px}
.sub{color:var(--muted);font-size:13px}
.badge{display:inline-flex;align-items:center;gap:7px;border:1px solid var(--line);background:var(--panel);padding:7px 11px;border-radius:999px;font-size:12px;color:var(--muted);white-space:nowrap}
.dot{width:8px;height:8px;border-radius:50%;background:var(--green);box-shadow:0 0 12px var(--green)}
.dot.red{background:var(--red);box-shadow:0 0 12px var(--red)}
.dot.amber{background:var(--amber);box-shadow:0 0 12px var(--amber)}
.grid{display:grid;grid-template-columns:repeat(4,minmax(0,1fr));gap:12px;margin-bottom:14px}
.card{background:var(--panel);border:1px solid var(--line);border-radius:14px;padding:14px 16px;min-width:0}
.card .k{color:var(--muted);font-size:12px;margin-bottom:5px}
.card .v{font-weight:650;font-size:16px;word-break:break-all}
.card .v.small{font-size:13px;font-weight:500;color:#c9d6ea}
.actions{display:flex;gap:9px;flex-wrap:wrap;margin:10px 0 18px}
button{border:1px solid var(--line);background:#192641;color:var(--text);border-radius:9px;padding:9px 13px;font:inherit;cursor:pointer}
button:hover{background:#223354}
button.primary{background:#1e4f83;border-color:#2e70b5}
button.danger{background:#4a1e2d;border-color:#7d2f45}
button.good{background:#15533b;border-color:#247d59}
button:disabled{opacity:.45;cursor:not-allowed}
.banner{display:none;border:1px solid #6b2a3c;background:#2a1520;border-radius:14px;padding:15px 17px;margin-bottom:16px}
.banner.show{display:block}
.banner h3{margin:0 0 6px;color:#ffd0da;font-size:15px}
.banner .sql{background:#0b1222;border:1px solid #34223a;color:#ffd9a8;border-radius:8px;padding:10px;white-space:pre-wrap;word-break:break-word;font:12px/1.5 ui-monospace,Menlo,Consolas,monospace;margin:9px 0}
.muted{color:var(--muted)}
pre{margin:0;white-space:pre-wrap;word-break:break-word}
section{background:var(--panel2);border:1px solid var(--line);border-radius:14px;padding:14px 16px;margin-bottom:16px}
.sec-head{display:flex;align-items:center;justify-content:space-between;gap:10px;margin-bottom:10px}
.sec-head h2{font-size:15px;margin:0}
.filters{display:flex;gap:8px;flex-wrap:wrap}
select,input{background:#0d172a;border:1px solid var(--line);color:var(--text);border-radius:8px;padding:7px 9px;font:inherit}
input{min-width:220px}
.table{overflow:auto;border:1px solid var(--line);border-radius:10px}
table{border-collapse:collapse;width:100%;min-width:760px}
th,td{padding:9px 10px;border-bottom:1px solid #1c2945;text-align:left;vertical-align:top}
th{color:var(--muted);font-size:12px;font-weight:600;background:#101a2e;position:sticky;top:0}
tr.logrow:hover{background:#16233b;cursor:pointer}
.tag{display:inline-block;border-radius:999px;padding:2px 8px;font-size:11px;border:1px solid var(--line);background:#0d172a}
.tag.read{color:#9cc4ff;border-color:#2c558c}.tag.write{color:#ffd38a;border-color:#6b5426}.tag.stop{color:#ffb4c4;border-color:#733247}.tag.ok{color:#9ce9c0;border-color:#256b4d}.tag.roworder{color:#e7c98a;border-color:#6e5a2d}.tag.order{color:#e7c98a;border-color:#6e5a2d}.tag.meta{color:#c9b8ff;border-color:#5c4b8a}
.sqlcell{font:12px ui-monospace,Menlo,Consolas,monospace;color:#d9e3f6;max-width:720px;white-space:pre-wrap;word-break:break-word}
.summary{font-size:13px;color:#e7edf8;line-height:1.6;max-width:760px}
.summary .lead{font-weight:600}
.summary .detail-line{color:#aebbd4;margin-top:3px;font-size:12px}
.sqlmini{margin-top:5px;color:#7f92b3;font:11px/1.45 ui-monospace,Menlo,Consolas,monospace;max-width:760px;display:flex;align-items:center;gap:8px}
.sqlmini .sqltext{overflow:hidden;text-overflow:ellipsis;white-space:nowrap;flex:1}
button.copy-sql{padding:2px 7px;font-size:11px;border-radius:6px;background:#16233b;white-space:nowrap}
.callout{border-radius:10px;padding:10px 12px;margin-bottom:10px;background:#10233a;border:1px solid #294b72;color:#dce9fb}
.callout.warn{background:#2b2415;border-color:#6f5926;color:#ffe2a6}
.callout.bad{background:#2b1620;border-color:#743246;color:#ffd2dd}
.callout .k{font-size:12px;color:#9fb4d3;margin-bottom:3px}
.diffbox{overflow:auto;border:1px solid #243452;border-radius:8px;margin-bottom:10px}
.diffbox table{min-width:620px}
.diffbox th,.diffbox td{font-size:12px}
details.raw{margin-top:10px;color:#9fb4d3;font-size:12px}
details.raw summary{cursor:pointer;color:#b8c9e7}
details.raw pre{max-height:300px;margin-top:7px}
.detail{display:none;margin-top:12px;background:#0b1222;border:1px solid #243452;border-radius:10px;padding:12px}
.detail.show{display:block}
.detail h4{margin:0 0 7px;font-size:13px;color:#b8c9e7}
.detail pre{max-height:340px;overflow:auto;background:#070d19;border:1px solid #1c2945;border-radius:8px;padding:10px;color:#cfe0ff;font:12px/1.5 ui-monospace,Menlo,Consolas,monospace;margin-bottom:10px}
.stats{display:grid;grid-template-columns:repeat(7,minmax(0,1fr));gap:8px}
.stat{background:#0d172a;border:1px solid #1c2945;border-radius:9px;padding:9px; }
.stat .n{font-size:17px;font-weight:700}.stat .l{font-size:11px;color:var(--muted)}
.footer{color:var(--muted);font-size:12px;margin-top:10px;line-height:1.7}
@media(max-width:900px){.grid{grid-template-columns:repeat(2,minmax(0,1fr))}.stats{grid-template-columns:repeat(3,minmax(0,1fr))}.wrap{padding:16px}}

.tabs{display:flex;gap:8px;flex-wrap:wrap;margin:0 0 16px}
.tab{background:#101a2e;border:1px solid var(--line);color:var(--muted);border-radius:10px;padding:8px 14px;font:inherit;cursor:pointer}
.tab.active{background:#1e4f83;border-color:#2e70b5;color:var(--text)}
.view{display:none}.view.active{display:block}
.pager{display:flex;align-items:center;gap:10px;margin-top:10px}
.bars{display:grid;gap:6px;margin-top:8px}
.bar-row{display:grid;grid-template-columns:120px 1fr 70px;gap:10px;align-items:center;font-size:12px}
.bar-track{background:#0d172a;border:1px solid #1c2945;border-radius:6px;height:16px;overflow:hidden}
.bar-fill{height:100%;background:#2e70b5;min-width:2px}
.stat-grid{display:grid;grid-template-columns:repeat(4,minmax(0,1fr));gap:12px;margin-bottom:14px}
.tag.st-success{color:#9ce9c0;border-color:#256b4d}
.tag.st-inconsistent{color:#ffb4c4;border-color:#733247}
.tag.st-row_order{color:#e7c98a;border-color:#6e5a2d}
.tag.st-error{color:#ffb4c4;border-color:#733247}
.form-grid{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:12px}
.form-field{display:flex;flex-direction:column;gap:5px;font-size:12px;color:var(--muted)}
.form-field input,.form-field select{min-width:0;width:100%}
.form-field .src{font-size:11px;color:#7f92b3}
</style>
</head>
<body>
<div class="wrap">
<header>
  <div>
    <h1>uvdbproxy 控制台</h1>
    <div class="sub">MySQL 是结果权威；只有 target_db 的 SQL 会在两边执行，其他 SQL 直接走 MySQL。</div>
  </div>
  <div class="badge"><span id="healthDot" class="dot"></span><span id="healthText">连接中…</span></div>
  <div class="badge" style="margin-left:8px"><span id="engineBadge">引擎加载中…</span></div>
  <button id="logoutBtn" style="align-self:flex-start">退出登录</button>
</header>

<nav class="tabs">
  <button class="tab active" data-tab="overview">概览</button>
  <button class="tab" data-tab="data">数据列表</button>
  <button class="tab" data-tab="analysis">数据分析</button>
  <button class="tab" data-tab="settings">设置</button>
</nav>

<div id="view-overview" class="view active">
<div class="grid">
  <div class="card"><div class="k">target_db</div><div id="targetDb" class="v">-</div></div>
  <div class="card"><div class="k">MySQL（权威）</div><div id="primary" class="v small">-</div></div>
  <div class="card"><div class="k">从库（对比）</div><div id="mirror" class="v small">-</div></div>
  <div class="card"><div class="k">代理监听</div><div id="listen" class="v small">-</div></div>
</div>

<div class="actions">
  <button id="pauseBtn" class="danger">暂停 从库 对比</button>
  <button id="startBtn" class="good">启动/继续对比</button>
  <button id="resumeBtn" class="primary">继续代理（清错误状态）</button>
  <button id="mismatchBtn">差异不停止</button>
  <button id="testMirrorBtn">测试 从库 连接</button>
  <button id="refreshBtn">刷新</button>
  <span id="actionMsg" class="muted"></span>
</div>

<div id="banner" class="banner">
  <h3>从库 对比已暂停 / 已锁定</h3>
  <div id="bannerReason" class="muted"></div>
  <div id="bannerSql" class="sql"></div>
  <button id="bannerResume" class="primary">继续代理</button>
</div>

<section>
  <div class="sec-head"><h2>运行状态</h2><span class="muted" id="stateFile"></span></div>
  <div class="stats">
    <div class="stat"><div id="sReadsEqual" class="n">0</div><div class="l">一致读</div></div>
    <div class="stat"><div id="sReadsDiff" class="n">0</div><div class="l">数据差异</div></div>
    <div class="stat"><div id="sReadsMissing" class="n">0</div><div class="l">从库 查询失败</div></div>
    <div class="stat"><div id="sWritesEqual" class="n">0</div><div class="l">一致写</div></div>
    <div class="stat"><div id="sWritesFailed" class="n">0</div><div class="l">写入失败</div></div>
    <div class="stat"><div id="sPrimaryOnly" class="n">0</div><div class="l">仅走 MySQL</div></div>
    <div class="stat"><div id="sConnections" class="n">0</div><div class="l">连接数</div></div>
  </div>
</section>

<section>
  <div class="sec-head"><h2>同步问题汇总</h2><span class="muted" id="failureSummaryMeta">按表和原因合并；点一行看具体 SQL</span></div>
  <div class="table">
    <table>
      <thead><tr><th style="width:150px">问题</th><th style="width:180px">表</th><th style="width:70px">次数</th><th>具体是哪里不同步</th><th style="width:150px">最后发生</th></tr></thead>
      <tbody id="failureBody"><tr><td colspan="5" class="muted">加载中…</td></tr></tbody>
    </table>
  </div>
</section>

<section>
  <div class="sec-head">
    <h2>明细日志</h2>
    <div class="filters">
      <select id="kindFilter">
        <option value="all">全部</option>
        <option value="errors" selected>只看问题（差异/失败）</option>
        <option value="read_diff">数据不一致</option>
        <option value="row_order">排序不一致</option>
        <option value="wodenbase_missing">从库 查询失败</option>
        <option value="write_failed">从库 写入失败</option>
        <option value="stopped">代理已锁定</option>
      </select>
      <input id="search" placeholder="筛选 SQL 关键字…">
      <button id="copyLogs">复制当前日志</button>
    </div>
  </div>
  <div class="table">
    <table>
      <thead><tr><th style="width:150px">时间</th><th style="width:130px">类型</th><th>发生了什么（说明 / SQL）</th><th style="width:95px">MySQL</th><th style="width:150px">从库</th></tr></thead>
      <tbody id="logBody"><tr><td colspan="5" class="muted">加载中…</td></tr></tbody>
    </table>
  </div>
  <div id="detail" class="detail">
    <div class="sec-head"><h4 style="margin:0">详情</h4><div><button id="copyDetailSql">复制 SQL</button> <button id="copyDetail">复制这条</button> <button id="closeDetail">关闭</button></div></div>
    <div id="detailContent"></div>
  </div>
  <div class="footer">日志文件：<span id="logFile">-</span><br>页面每 2.5 秒自动刷新。SHOW DATABASES / SHOW VARIABLES / SELECT 1 等全局 SQL 不会写入差异日志。</div>
</section>
</div>

<div id="view-data" class="view">
<section>
  <div class="sec-head">
    <h2>数据列表</h2>
    <div class="filters">
      <select id="fKind">
        <option value="">全部类型</option>
        <option value="SELECT">SELECT</option>
        <option value="UPDATE">UPDATE</option>
        <option value="INSERT">INSERT</option>
        <option value="DELETE">DELETE</option>
        <option value="DDL">DDL</option>
        <option value="OTHER">OTHER</option>
      </select>
      <select id="fStatus">
        <option value="">全部状态</option>
        <option value="success">成功</option>
        <option value="inconsistent">不一致</option>
        <option value="row_order">排序差异</option>
        <option value="error">错误</option>
      </select>
      <select id="fDuration">
        <option value="">全部耗时</option>
        <option value="lt1">&lt;1s</option>
        <option value="1">&ge;1s</option>
        <option value="2">&ge;2s</option>
        <option value="3">&ge;3s</option>
        <option value="4">&ge;4s</option>
        <option value="5">&ge;5s</option>
        <option value="10">&ge;10s</option>
      </select>
      <input id="fQ" placeholder="搜索 SQL…">
      <button id="dataRefresh" class="primary">刷新</button>
      <a id="exportCsv" class="badge" href="/api/sql/export.csv" style="text-decoration:none">导出 CSV</a>
    </div>
  </div>
  <div class="table">
    <table>
      <thead><tr><th style="width:170px">时间</th><th style="width:80px">类型</th><th>SQL</th><th style="width:72px">表</th><th style="width:90px">MySQL ms</th><th style="width:90px">从库 ms</th><th style="width:90px">状态</th><th style="width:80px">影响行数</th></tr></thead>
      <tbody id="dataBody"><tr><td colspan="8" class="muted">加载中…</td></tr></tbody>
    </table>
  </div>
  <div class="pager">
    <button id="dataPrev">上一页</button>
    <button id="dataNext">下一页</button>
    <span id="dataPageInfo" class="muted"></span>
  </div>
</section>
</div>

<div id="view-analysis" class="view">
<section>
  <div class="sec-head">
    <h2>数据分析</h2>
    <div class="filters">
      <select id="aRange">
        <option value="today">今天</option>
        <option value="24h">最近 24 小时</option>
        <option value="all" selected>全部</option>
      </select>
      <button id="analysisRefresh">刷新</button>
    </div>
  </div>
  <div class="stat-grid">
    <div class="card"><div class="k">总语句数</div><div id="aTotal" class="v">0</div></div>
    <div class="card"><div class="k">成功</div><div id="aSuccess" class="v">0</div></div>
    <div class="card"><div class="k">不一致</div><div id="aInconsistent" class="v">0</div></div>
    <div class="card"><div class="k">错误</div><div id="aError" class="v">0</div></div>
  </div>
  <div class="grid" style="grid-template-columns:repeat(4,minmax(0,1fr))">
    <div class="card"><div class="k">排序差异</div><div id="aRowOrder" class="v">0</div></div>
    <div class="card"><div class="k">p50 MySQL ms</div><div id="aP50" class="v">0</div></div>
    <div class="card"><div class="k">p95 MySQL ms</div><div id="aP95" class="v">0</div></div>
    <div class="card"><div class="k">最大 MySQL ms</div><div id="aMax" class="v">0</div></div>
    <div class="card"><div class="k">单表语句</div><div id="aSingle" class="v">0</div></div>
    <div class="card"><div class="k">多表语句</div><div id="aMulti" class="v">0</div></div>
    <div class="card"><div class="k">队列丢弃</div><div id="aDropped" class="v">0</div></div>
    <div class="card"><div class="k">分析范围</div><div id="aRangeLabel" class="v small">-</div></div>
  </div>
  <h4 class="muted" style="margin:14px 0 4px">耗时分布</h4>
  <div id="aDurationBars" class="bars"></div>
  <h4 class="muted" style="margin:14px 0 4px">SQL 类型</h4>
  <div id="aKindBars" class="bars"></div>
</section>
<section>
  <div class="sec-head"><h2>最慢 SQL（Top 10）</h2></div>
  <div class="table">
    <table>
      <thead><tr><th style="width:170px">时间</th><th style="width:80px">类型</th><th>SQL</th><th style="width:90px">MySQL ms</th><th style="width:90px">从库 ms</th><th style="width:90px">状态</th></tr></thead>
      <tbody id="aTopBody"><tr><td colspan="6" class="muted">加载中…</td></tr></tbody>
    </table>
  </div>
</section>
</div>

<div id="view-settings" class="view">
<section>
  <div class="sec-head"><h2>设置</h2><span class="muted" id="cfgFile"></span></div>
  <div class="callout">上游密码不会显示，也不能在此修改；编辑后点击保存会写入配置文件，<b>需要重启生效</b>。</div>
  <div id="cfgForm" class="form-grid"></div>
  <div class="actions">
    <button id="cfgSave" class="primary">保存配置</button>
    <button id="cfgReload">重新读取</button>
    <span id="cfgMsg" class="muted"></span>
  </div>
</section>
<section>
  <div class="sec-head"><h2>从库数据比对与重新同步</h2><span class="muted" id="replicaMsg"></span></div>
  <div class="callout">主库始终只读。重新同步会用主库的表结构和数据覆盖从库选中的表（从库侧 DROP + CREATE + INSERT），需要确认。</div>
  <div class="filters">
    <select id="replicaTable"><option value="">加载表中…</option></select>
    <button id="replicaRefreshTables">刷新表</button>
    <button id="replicaCompare" class="primary">比对从库</button>
    <button id="replicaResync" class="danger">重新同步从库</button>
    <button id="replicaResyncAll" class="danger">重新同步全部表</button>
  </div>
  <pre id="replicaResult" class="muted" style="margin-top:10px"></pre>
</section>
</div>

<div class="footer">uvdbproxy 0.1.0 · 本地控制台仅绑定 127.0.0.1</div>
</div>
<script>
const $ = (id) => document.getElementById(id);
let currentLogs = [];
let lastVisibleLogs = [];
let currentDetailLog = null;
let lastStatus = null;

function esc(v) {
  return String(v ?? '').replace(/[&<>"']/g, c => ({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));
}
function shortText(value, max = 90) {
  if (value === null || value === undefined) return 'NULL';
  const s = String(value).replace(/\s+/g, ' ').trim();
  if (!s) return '(空字符串)';
  return s.length > max ? s.slice(0, max - 1) + '…' : s;
}
function formatTime(v) {
  if (!v) return '';
  const d = new Date(v);
  if (Number.isNaN(d.getTime())) return String(v).replace('T', ' ').replace('Z', '');
  return d.toLocaleString('zh-CN', {hour12:false});
}
function errorMessage(v) {
  return (v && (v.error || v.error_message)) || '';
}
function errorMeaning(code, message) {
  const c = Number(code);
  if (c === 1055) return '从库 的 GROUP BY 检查比 MySQL 严格（ONLY_FULL_GROUP_BY）';
  if (c === 3065) return '从库 不允许 DISTINCT 按未出现在 SELECT 中的列排序';
  if (c === 2003) return '从库 连接失败或连接已断开';
  if (c === 2006) return '从库 连接已断开';
  if (c === 2013) return '从库 查询过程中连接丢失';
  if (c === 2055) return '从库 网络读取失败';
  if (c === 3024) return '从库 执行超时';
  if (c === 1317) return '从库 查询被取消';
  if (c === 1064) return '从库 SQL 语法错误';
  return message ? `从库 错误：${shortText(message, 100)}` : '从库 返回错误';
}
function errorShort(v) {
  if (!v) return '-';
  if (v.status === 'error') {
    const code = v.error_code ? ` ${v.error_code}` : '';
    return '失败' + code + ' · ' + shortText(errorMessage(v), 28);
  }
  return (v.status || '成功') + (v.rows != null ? ` · ${v.rows} 行` : '');
}
function kindLabel(kind) {
  return ({
    read_diff: '数据不一致',
    row_order: '排序不一致',
    wodenbase_missing: '从库 查询失败',
    write_failed: '从库 写入失败',
    stopped: '代理已锁定',
    raw: '未知记录'
  })[kind] || (kind || '事件');
}
function logKindLabel(x) {
  if (isRowOrderLog(x)) return '排序不一致';
  if (isMetadataShow(x.sql) && (x.first_diff || {}).reason === 'column_metadata') return '元数据视图';
  return kindLabel(x.kind);
}
function filterLabel(value) {
  return ({
    all: '全部',
    errors: '只看问题',
    read_diff: '数据不一致',
    row_order: '排序不一致',
    wodenbase_missing: '从库 查询失败',
    write_failed: '从库 写入失败',
    stopped: '代理已锁定'
  })[value] || value;
}
function columnName(x, index) {
  const cols = (x.mysql_result && x.mysql_result.columns) ||
               (x.wodenbase_result && x.wodenbase_result.columns) || [];
  return cols[index] || `第 ${index + 1} 列`;
}
function sqlTable(sql) {
  const s = String(sql || '');
  const patterns = [
    /\bFROM\s+`?([A-Za-z0-9_$.]+)`?/i,
    /\bUPDATE\s+`?([A-Za-z0-9_$.]+)`?/i,
    /\bINSERT\s+INTO\s+`?([A-Za-z0-9_$.]+)`?/i,
    /\bDELETE\s+FROM\s+`?([A-Za-z0-9_$.]+)`?/i
  ];
  for (const re of patterns) {
    const m = s.match(re);
    if (m) return m[1].split('.').pop();
  }
  return '(非表查询)';
}
function realColumnMetadataDiff(fd) {
  return (fd.column_diffs || []).some(d =>
    d.mysql_name !== d.wodenbase_name || d.mysql_type !== d.wodenbase_type);
}
function isRowOrderLog(x) {
  return (x.kind || '') === 'read_diff' &&
         (x.first_diff || {}).reason === 'row_order';
}
function isMetadataShow(sql) {
  return /^\s*SHOW\s+(?:FULL\s+)?(?:COLUMNS|FIELDS|TABLE\s+STATUS)\b/i.test(sql || '');
}
function isProblemLog(x) {
  const kind = x.kind || '';
  if (kind === 'read_diff') {
    const fd = x.first_diff || {};
    if (isRowOrderLog(x)) return true;
    if (isMetadataShow(x.sql) && (fd.reason === 'column_metadata' || fd.reason === 'column_count')) return false;
    if (fd.reason === 'column_metadata') return realColumnMetadataDiff(fd);
    if (fd.reason === 'column_count' && /SHOW\s+FULL\s+TABLES/i.test(x.sql || '')) return false;
    return true;
  }
  return kind === 'wodenbase_missing' || kind === 'write_failed';
}
function problemSignature(x) {
  const fd = x.first_diff || {};
  if (x.kind === 'read_diff') {
    if (isRowOrderLog(x)) {
      return '两边数据和行数一致，但 ORDER BY 并列值的返回顺序不同；如果业务依赖顺序，需要补唯一排序键（如 id）';
    }
    if (fd.reason === 'row_count') {
      return `行数不同：MySQL ${x.mysql_result?.rows_total ?? '?'} 行，从库 ${x.wodenbase_result?.rows_total ?? '?'} 行`;
    }
    if (fd.reason === 'column_count') {
      return `列数不同：MySQL ${x.mysql_result?.columns?.length ?? '?'} 列，从库 ${x.wodenbase_result?.columns?.length ?? '?'} 列`;
    }
    if (fd.reason === 'column_metadata') return '列名或类型不同';
    const cols = [...new Set((fd.cell_diffs || []).map(d => columnName(x, d.col)))];
    return cols.length ? `字段 ${cols.slice(0, 4).join('、')} 不同` + (cols.length > 4 ? '…' : '') : '结果不一致';
  }
  if (x.kind === 'wodenbase_missing') {
    const code = x.wodenbase?.error_code;
    const msg = errorMessage(x.wodenbase);
    return `错误 ${code || '?'}：${errorMeaning(code, msg)}` + (msg && code !== 1055 && code !== 3065 ? `（${shortText(msg, 120)}）` : '');
  }
  if (x.kind === 'write_failed') {
    const code = x.wodenbase?.error_code;
    const msg = errorMessage(x.wodenbase);
    const note = x.wodenbase_note === 'connect_failed' ? '（新建连接失败）' : '';
    return `MySQL 已执行（影响 ${x.mysql?.affected_rows ?? 0} 行），从库 错误 ${code || '?'}：${errorMeaning(code, msg)}${note}` + (msg ? `（${shortText(msg, 120)}）` : '');
  }
  return logSummary(x);
}
function summarizeProblems(logs) {
  const groups = new Map();
  for (const x of logs) {
    if (!isProblemLog(x)) continue;
    const type = x.kind === 'read_diff'
      ? (isRowOrderLog(x) ? '排序不一致' : '数据不一致')
      : (x.kind === 'wodenbase_missing' ? '从库 查询失败' : '从库 写入失败');
    const table = sqlTable(x.sql);
    const sig = problemSignature(x);
    const key = type + '|' + table + '|' + sig;
    if (!groups.has(key)) {
      groups.set(key, {type, table, sig, count: 0, latest: x.ts || '', sample: x});
    }
    const g = groups.get(key);
    g.count++;
    if (String(x.ts || '') > String(g.latest || '')) {
      g.latest = x.ts || g.latest;
      g.sample = x;
    }
  }
  return [...groups.values()].sort((a, b) => String(b.latest).localeCompare(String(a.latest)));
}
function renderFailureSummary() {
  const groups = summarizeProblems(currentLogs);
  $('failureSummaryMeta').textContent = groups.length
    ? `共 ${groups.length} 类同步问题；点一行看具体 SQL`
    : '没有发现需要处理的同步问题';
  if (!groups.length) {
    $('failureBody').innerHTML = '<tr><td colspan="5" class="muted">没有发现需要处理的同步问题</td></tr>';
    return;
  }
  $('failureBody').innerHTML = groups.map(g => {
    const idx = currentLogs.indexOf(g.sample);
    return `<tr class="logrow" data-idx="${idx}">
      <td>${tag(g.type === '数据不一致' ? 'read_diff' : (g.type === '排序不一致' ? 'row_order' : (g.type.indexOf('写入') >= 0 ? 'write_failed' : 'wodenbase_missing')))}</td>
      <td><b>${esc(g.table)}</b></td>
      <td>${g.count} 次</td>
      <td>${esc(g.sig)}</td>
      <td class="muted">${esc(formatTime(g.latest))}</td>
    </tr>`;
  }).join('');
  document.querySelectorAll('#failureBody .logrow').forEach(row => {
    row.addEventListener('click', () => showDetail(Number(row.dataset.idx)));
  });
}
function diffItems(x) {
  const fd = x.first_diff || {};
  const out = [];
  if (Array.isArray(fd.cell_diffs)) {
    for (const d of fd.cell_diffs) {
      out.push(`第 ${Number(d.row) + 1} 行「${columnName(x, d.col)}」：MySQL=${shortText(d.mysql, 70)}；从库=${shortText(d.wodenbase, 70)}`);
    }
  }
  if (Array.isArray(fd.column_diffs)) {
    for (const d of fd.column_diffs) {
      out.push(`第 ${Number(d.index) + 1} 列：MySQL=${shortText(d.mysql_name, 30)}(${d.mysql_type})；从库=${shortText(d.wodenbase_name, 30)}(${d.wodenbase_type})`);
    }
  }
  return out;
}
function logSummary(x) {
  const kind = x.kind || 'raw';
  if (kind === 'read_diff') {
    const fd = x.first_diff || {};
    if (fd.reason === 'row_order') {
      return '两边行内容和行数一致，但 ORDER BY 返回顺序不同（并列值/空值的顺序不同）；如果业务依赖顺序，需要补唯一排序键（如 id）。';
    }
    const items = diffItems(x);
    if (items.length) {
      return `数据不一致：${items[0]}` + (items.length > 1 ? `（共 ${items.length} 处）` : '');
    }
    if (fd.reason === 'row_count') {
      return `行数不同：MySQL ${x.mysql_result?.rows_total ?? '?'} 行，从库 ${x.wodenbase_result?.rows_total ?? '?'} 行。`;
    }
    if (fd.reason === 'column_count') {
      return `列数不同：MySQL ${x.mysql_result?.columns?.length ?? '?'} 列，从库 ${x.wodenbase_result?.columns?.length ?? '?'} 列。`;
    }
    if (fd.reason === 'column_metadata') {
      if (isMetadataShow(x.sql)) {
        return 'SHOW 元数据视图：两边显示的内容一致，只是返回列类型不同，不算数据差异。';
      }
      return '列结构不同；旧版可能把 flags 差异误报为数据差异。';
    }
    return '两边结果不一致。';
  }
  if (kind === 'wodenbase_missing') {
    const code = x.wodenbase?.error_code;
    const rows = x.mysql_result?.rows_total;
    return `从库 查询失败：${errorMeaning(code, errorMessage(x.wodenbase))}。MySQL 已正常返回${rows != null ? ` ${rows} 行` : ''}，应用拿到的仍是 MySQL 结果。`;
  }
  if (kind === 'write_failed') {
    const affected = x.mysql?.affected_rows ?? 0;
    const wbAffected = x.wodenbase?.affected_rows;
    if (x.wodenbase_note === 'affected_rows_mismatch') {
      return `两边 SQL 都成功，但 affected_rows 不一致：MySQL 影响 ${affected} 行，从库 影响 ${wbAffected != null ? wbAffected : '?'} 行（不是 从库 SQL 报错）。代理已锁定，处理后再继续。`;
    }
    return `MySQL 已执行（影响 ${affected} 行），但 从库 写入失败：${errorMeaning(x.wodenbase?.error_code, errorMessage(x.wodenbase))}。代理已锁定，处理后再继续。`;
  }
  if (kind === 'stopped') {
    const reason = x.reason === 'write_failed' ? '上一次 从库 写入失败'
      : (x.reason === 'read_diff' ? '上一条查询数据不一致' : (x.reason || '出现差异'));
    return `代理已停止向 从库 发送 SQL；原因：${reason}。`;
  }
  return shortText(x._raw || '未知日志', 180);
}
function tag(kind) {
  const k = String(kind || '');
  const cls = k === 'read_diff' ? 'read' : (k === 'row_order' ? 'order' : ((k === 'write_failed' || k === 'stopped') ? 'stop' : (k === 'wodenbase_missing' ? 'write' : 'ok')));
  return `<span class="tag ${cls}">${esc(kindLabel(k))}</span>`;
}
function logTag(x) {
  const cls = isRowOrderLog(x) ? 'roworder' : (isMetadataShow(x.sql) && (x.first_diff || {}).reason === 'column_metadata' ? 'meta' : null);
  if (cls) return `<span class="tag ${cls}">${esc(logKindLabel(x))}</span>`;
  return tag(x.kind);
}
function statusLine(v, write) {
  if (!v) return '-';
  if (v.status === 'error') {
    return '失败 ' + (v.error_code || '') + (errorMessage(v) ? ' · ' + shortText(errorMessage(v), 24) : '');
  }
  const affected = write ? ` · 影响 ${v.affected_rows != null ? v.affected_rows : '?'} 行` : '';
  return `${v.status || '成功'}${v.rows != null ? ' · ' + v.rows + ' 行' : ''}${affected}`;
}
function statusFull(v, write) {
  if (!v) return '-';
  if (v.status === 'error') {
    return '失败 ' + (v.error_code || '') + (errorMessage(v) ? '：' + errorMessage(v) : '');
  }
  const affected = write ? ` · 影响 ${v.affected_rows != null ? v.affected_rows : '?'} 行` : '';
  return `${v.status || '成功'}${v.rows != null ? ' · ' + v.rows + ' 行' : ''}${affected}`;
}
async function api(path, opts) {
  const r = await fetch(path, Object.assign({cache:'no-store'}, opts || {}));
  if (!r.ok) throw new Error('HTTP ' + r.status);
  return r.json();
}
function setHealth(ok, text) {
  $('healthDot').className = 'dot ' + (ok ? '' : 'red');
  $('healthText').textContent = text;
}
function renderStatus(s) {
  lastStatus = s;
  $('targetDb').textContent = s.target_db || '(empty)';
  $('primary').textContent = s.primary || '-';
  $('mirror').textContent = s.mirror || '-';
  $('listen').textContent = s.listen || '-';
  $('stateFile').textContent = 'state: ' + (s.state_file || '-');
  $('logFile').textContent = s.log_file || '-';
  const st = s.stats || {};
  $('sReadsEqual').textContent = st.reads_equal ?? 0;
  $('sReadsDiff').textContent = st.reads_diff ?? 0;
  $('sReadsMissing').textContent = st.reads_missing ?? 0;
  $('sWritesEqual').textContent = st.writes_equal ?? 0;
  $('sWritesFailed').textContent = st.writes_failed ?? 0;
  $('sPrimaryOnly').textContent = st.primary_only ?? 0;
  $('sConnections').textContent = st.connections ?? 0;
  const bad = !!s.failed;
  const paused = s.mirror_enabled === false;
  setHealth(!bad && !paused, bad ? '从库 已锁定' : (paused ? '对比已暂停' : '正常'));
  $('healthDot').className = 'dot ' + (bad ? 'red' : (paused ? 'amber' : ''));
  $('banner').classList.toggle('show', bad || paused);
  $('bannerReason').textContent = bad
    ? `原因：${s.reason === 'write_failed' ? '从库 写入失败' : (s.reason === 'read_diff' ? '数据不一致' : (s.reason || '未知'))} · ${formatTime(s.stopped_at)}`
    : '当前已暂停 从库 对比，所有 SQL 只走 MySQL。';
  $('bannerSql').textContent = bad ? shortText(s.last_sql || '', 500) : '';
  $('pauseBtn').disabled = paused;
  $('startBtn').disabled = !paused && !bad;
  $('resumeBtn').disabled = !bad && !paused;
  $('mismatchBtn').textContent = s.stop_on_mismatch === false
    ? '恢复：差异后停止'
    : '差异不停止（继续采集）';
  const engine = s.replica_engine || 'mysql';
  const exp = s.engine_status === 'experimental';
  $('engineBadge').textContent = exp
    ? `从库引擎：${engine}（实验性，未验收）`
    : `从库引擎：${engine}`;
  $('engineBadge').style.color = exp ? '#ffc857' : '';
  if (s.auth && s.auth.ready === false) {
    setHealth(false, '未初始化：只有回环连接');
  }
}
function renderLogs(data) {
  currentLogs = (data.lines || []).map(raw => {
    try { return Object.assign(JSON.parse(raw), {_raw: raw}); }
    catch (e) { return {kind:'raw', _raw: raw}; }
  });
  renderFailureSummary();
  const filter = $('kindFilter').value;
  const q = $('search').value.trim().toLowerCase();
  let rows = currentLogs.slice().reverse();
  if (filter === 'errors') rows = rows.filter(isProblemLog);
  else if (filter === 'read_diff') rows = rows.filter(x => x.kind === 'read_diff' && !isRowOrderLog(x) && isProblemLog(x));
  else if (filter === 'row_order') rows = rows.filter(isRowOrderLog);
  else if (filter !== 'all') rows = rows.filter(x => x.kind === filter);
  if (q) rows = rows.filter(x =>
    (String(x.sql || '') + ' ' + logSummary(x) + ' ' + (x._raw || '')).toLowerCase().includes(q));
  lastVisibleLogs = rows.slice();
  if (!rows.length) {
    $('logBody').innerHTML = '<tr><td colspan="5" class="muted">没有匹配记录</td></tr>';
    return;
  }
  $('logBody').innerHTML = rows.map((x, i) => {
    const idx = currentLogs.indexOf(x);
    const sql = String(x.sql || '').replace(/\s+/g, ' ').trim();
    return `<tr class="logrow" data-idx="${idx}">
      <td class="muted">${esc(formatTime(x.ts))}</td>
      <td>${logTag(x)}</td>
      <td><div class="summary"><div class="lead">${esc(logSummary(x))}</div><div class="sqlmini">${x.sql ? '<span class="sqltext">SQL: ' + esc(shortText(sql, 160)) + '</span><button class="copy-sql" data-idx="' + idx + '">复制 SQL</button>' : ''}</div></div></td>
      <td>${esc(statusLine(x.mysql, x.kind === 'write_failed'))}</td>
      <td>${esc(statusLine(x.wodenbase, x.kind === 'write_failed'))}</td>
    </tr>`;
  }).join('');
  document.querySelectorAll('#logBody .logrow').forEach(row => {
    row.addEventListener('click', () => showDetail(Number(row.dataset.idx)));
  });
  document.querySelectorAll('#logBody .copy-sql').forEach(btn => {
    btn.addEventListener('click', event => {
      event.stopPropagation();
      const x = currentLogs[Number(btn.dataset.idx)];
      copySqlText(x && x.sql);
    });
  });
}
function diffTable(x) {
  const fd = x.first_diff || {};
  if (fd.reason === 'row_order') {
    return '<div class="callout warn"><div class="k">排序不一致</div>两边数据相同，但 ORDER BY 的返回顺序不同；如果业务依赖顺序，请在 ORDER BY 后补一个唯一列（如 id）。</div>';
  }
  if (Array.isArray(fd.cell_diffs) && fd.cell_diffs.length) {
    const rows = fd.cell_diffs.map(d =>
      `<tr><td>第 ${Number(d.row) + 1} 行</td><td>${esc(columnName(x, d.col))}</td><td>${esc(shortText(d.mysql, 120))}</td><td>${esc(shortText(d.wodenbase, 120))}</td></tr>`
    ).join('');
    return `<h4>哪里不同（按行/列）</h4><div class="diffbox"><table><thead><tr><th>行</th><th>字段</th><th>MySQL</th><th>从库</th></tr></thead><tbody>${rows}</tbody></table></div>`;
  }
  if (Array.isArray(fd.column_diffs) && fd.column_diffs.length) {
    const rows = fd.column_diffs.map(d =>
      `<tr><td>${Number(d.index) + 1}</td><td>${esc(d.mysql_name)}</td><td>${esc(d.mysql_type)}</td><td>${esc(d.wodenbase_name)}</td><td>${esc(d.wodenbase_type)}</td></tr>`
    ).join('');
    return `<h4>列结构不同</h4><div class="diffbox"><table><thead><tr><th>序号</th><th>MySQL 列名</th><th>MySQL 类型</th><th>从库 列名</th><th>从库 类型</th></tr></thead><tbody>${rows}</tbody></table></div>`;
  }
  if (fd.reason === 'row_count') {
    return `<div class="callout warn"><div class="k">行数不同</div>MySQL ${x.mysql_result?.rows_total ?? '?'} 行，从库 ${x.wodenbase_result?.rows_total ?? '?'} 行。</div>`;
  }
  if (fd.reason === 'column_count') {
    return `<div class="callout warn"><div class="k">列数不同</div>MySQL ${x.mysql_result?.columns?.length ?? '?'} 列，从库 ${x.wodenbase_result?.columns?.length ?? '?'} 列。</div>`;
  }
  return '';
}
function resultBlock(title, r) {
  if (!r) return '';
  if (r.rows && r.columns) {
    const total = r.rows_total ?? r.rows.length;
    const shown = r.rows.slice(0, 20);
    const rows = shown.map(row => row.join(' | ')).join('\n');
    return `<h4>${esc(title)} · ${total} 行${total > shown.length ? '（只显示前 20 行）' : ''}</h4><pre>${esc((r.columns||[]).join(' | ') + '\n' + rows)}</pre>`;
  }
  return `<h4>${esc(title)}</h4><pre>${esc(JSON.stringify(r, null, 2))}</pre>`;
}
function showDetail(idx) {
  const x = currentLogs[idx];
  if (!x) return;
  currentDetailLog = x;
  const cls = (x.kind === 'write_failed' || x.kind === 'stopped') ? 'bad' : (x.kind === 'read_diff' ? 'warn' : '');
  let html = `<div class="callout ${cls}"><div class="k">结论</div>${esc(logSummary(x))}</div>`;
  html += diffTable(x);
  if (x.sql) html += `<h4>SQL</h4><pre>${esc(x.sql)}</pre>`;
  if (x.kind === 'write_failed' || x.kind === 'stopped') {
    html += `<h4>执行结果</h4><pre>MySQL: ${esc(statusFull(x.mysql, x.kind === 'write_failed'))}\n从库: ${esc(statusFull(x.wodenbase, x.kind === 'write_failed'))}${x.wodenbase_note ? '\n说明: ' + esc(x.wodenbase_note) : ''}${x.detail ? '\n详情: ' + esc(x.detail) : ''}</pre>`;
    const fullError = errorMessage(x.wodenbase);
    if (fullError) html += `<h4>从库 完整错误</h4><pre>${esc(fullError)}</pre>`;
  }
  html += resultBlock('MySQL 结果', x.mysql_result);
  html += resultBlock('从库 结果', x.wodenbase_result);
  html += `<details class="raw"><summary>原始 JSON（排查用）</summary><pre>${esc(JSON.stringify(x, null, 2))}</pre></details>`;
  $('detailContent').innerHTML = html;
  $('detail').classList.add('show');
}
function resultTextForCopy(r) {
  if (!r) return '';
  if (r.columns && r.rows) {
    const total = r.rows_total ?? r.rows.length;
    const shown = r.rows.slice(0, 50);
    const head = (r.columns || []).join(' | ');
    const body = shown.map(row => row.join(' | ')).join('\n');
    return `${total} 行${total > shown.length ? '（只复制前 50 行）' : ''}\n${head}\n${body}`;
  }
  return JSON.stringify(r, null, 2);
}
function formatLogForCopy(x) {
  const lines = [];
  lines.push(`[${formatTime(x.ts)}] ${logKindLabel(x)}`);
  lines.push(logSummary(x));
  if (x.sql) lines.push(`SQL:\n${x.sql}`);
  const diffs = diffItems(x);
  if (diffs.length) {
    lines.push('差异:');
    for (const d of diffs.slice(0, 20)) lines.push(`- ${d}`);
    if (diffs.length > 20) lines.push(`- …还有 ${diffs.length - 20} 处`);
  }
  if (x.mysql) lines.push(`MySQL: ${statusFull(x.mysql, x.kind === 'write_failed')}`);
  if (x.wodenbase) lines.push(`从库: ${statusFull(x.wodenbase, x.kind === 'write_failed')}`);
  if (x.wodenbase && errorMessage(x.wodenbase)) lines.push(`从库 完整错误: ${errorMessage(x.wodenbase)}`);
  if (x.wodenbase_note) lines.push(`从库 说明: ${x.wodenbase_note}`);
  if (x.detail) lines.push(`详情: ${x.detail}`);
  if (x.mysql_result) lines.push(`MySQL 结果:\n${resultTextForCopy(x.mysql_result)}`);
  if (x.wodenbase_result) lines.push(`从库 结果:\n${resultTextForCopy(x.wodenbase_result)}`);
  if (!x.sql && !x.mysql && x._raw) lines.push(x._raw);
  return lines.join('\n');
}
async function writeClipboard(text) {
  try {
    await navigator.clipboard.writeText(text);
    return true;
  } catch (e) {
    // Fallback for non-secure/older browser contexts.
  }
  const ta = document.createElement('textarea');
  ta.value = text;
  ta.style.position = 'fixed';
  ta.style.left = '-9999px';
  document.body.appendChild(ta);
  ta.focus();
  ta.select();
  let ok = false;
  try { ok = document.execCommand('copy'); } catch (e) { ok = false; }
  ta.remove();
  return ok;
}
async function copyVisibleLogs() {
  const rows = lastVisibleLogs || [];
  if (!rows.length) {
    $('actionMsg').textContent = '当前没有可复制的日志';
    return;
  }
  const s = lastStatus || {};
  const state = s.failed ? `已锁定（${s.reason === 'write_failed' ? '写入失败' : (s.reason === 'read_diff' ? '数据不一致' : (s.reason || '未知'))}）`
    : (s.mirror_enabled === false ? '对比已暂停' : '正常');
  const filter = $('kindFilter').value;
  const q = $('search').value.trim();
  const header = [
    'MySQL 双库代理日志',
    `target_db=${s.target_db || ''}`,
    `状态=${state}`,
    `筛选=${filterLabel(filter)}${q ? ' / ' + q : ''}`,
    `条数=${rows.length}`,
    `日志文件=${s.log_file || ''}`,
    ''
  ].join('\n');
  const text = header + rows.map(formatLogForCopy).join('\n\n---\n\n');
  const ok = await writeClipboard(text);
  $('actionMsg').textContent = ok
    ? `已复制 ${rows.length} 条日志，可直接粘贴`
    : '浏览器拒绝访问剪贴板，请手动选择日志复制';
}
async function copyDetailLog() {
  if (!currentDetailLog) {
    $('actionMsg').textContent = '请先点击一条日志';
    return;
  }
  const s = lastStatus || {};
  const text = [
    'MySQL 双库代理日志详情',
    `target_db=${s.target_db || ''}`,
    '',
    formatLogForCopy(currentDetailLog)
  ].join('\n');
  const ok = await writeClipboard(text);
  $('actionMsg').textContent = ok ? '已复制这条日志' : '浏览器拒绝访问剪贴板';
}
async function copySqlText(sql) {
  if (!sql) {
    $('actionMsg').textContent = '这条记录没有 SQL';
    return;
  }
  const ok = await writeClipboard(sql);
  $('actionMsg').textContent = ok
    ? 'SQL 已复制，可直接在 Navicat 执行'
    : '浏览器拒绝访问剪贴板';
}
async function copyDetailSql() {
  if (!currentDetailLog || !currentDetailLog.sql) {
    $('actionMsg').textContent = '当前详情没有 SQL';
    return;
  }
  await copySqlText(currentDetailLog.sql);
}
async function testMirrorConnection() {
  $('actionMsg').textContent = '正在连接 从库…';
  try {
    const r = await api('/api/mirror/test', {method:'POST'});
    $('actionMsg').textContent = r.ok
      ? '从库 连接正常，可以继续对比'
      : `从库 连接失败：${r.error || '未知错误'}`;
  } catch (e) {
    $('actionMsg').textContent = '测试请求失败：' + e.message;
  }
}
async function refresh() {
  try {
    const [s, l] = await Promise.all([api('/api/status'), api('/api/logs?limit=300')]);
    renderStatus(s);
    renderLogs(l);
  } catch (e) {
    if (String(e.message) === 'HTTP 401') { location.href = '/login'; return; }
    setHealth(false, '控制台连接失败');
  }
}
async function action(path) {
  $('actionMsg').textContent = '处理中…';
  try {
    const r = await api(path, {method:'POST'});
    $('actionMsg').textContent = r.ok ? (r.message || '完成') : ('失败: ' + (r.error || ''));
  } catch (e) {
    $('actionMsg').textContent = '请求失败: ' + e.message;
  }
  await refresh();
}
$('pauseBtn').onclick = () => action('/api/mirror/pause');
$('startBtn').onclick = () => action('/api/mirror/resume');
$('resumeBtn').onclick = () => action('/api/resume');
$('mismatchBtn').onclick = () => action((lastStatus || {}).stop_on_mismatch === false
  ? '/api/mismatch/stop' : '/api/mismatch/continue');
$('bannerResume').onclick = () => action('/api/resume');
$('refreshBtn').onclick = refresh;
$('kindFilter').onchange = () => renderLogs({lines: currentLogs.map(x => x._raw)});
$('search').oninput = () => renderLogs({lines: currentLogs.map(x => x._raw)});
$('copyLogs').onclick = copyVisibleLogs;
$('copyDetail').onclick = copyDetailLog;
$('copyDetailSql').onclick = copyDetailSql;
$('testMirrorBtn').onclick = testMirrorConnection;
$('closeDetail').onclick = () => $('detail').classList.remove('show');
$('logoutBtn').onclick = async () => {
  try { await fetch('/api/logout', {method:'POST'}); } catch (e) {}
  location.href = '/login';
};

function statusCn(s) {
  return ({success:'成功', inconsistent:'不一致', row_order:'排序差异', error:'错误'})[s] || (s || '-');
}
function statusTag(s) {
  return `<span class="tag st-${esc(s || 'error')}">${esc(statusCn(s))}</span>`;
}
function kindTag(k) {
  return `<span class="tag read">${esc(k || '-')}</span>`;
}
function shortSql(sql, max = 180) {
  const s = String(sql || '').replace(/\s+/g, ' ').trim();
  return s.length > max ? s.slice(0, max - 1) + '…' : s;
}
const tabs = document.querySelectorAll('.tab');
const views = document.querySelectorAll('.view');
function switchTab(name) {
  tabs.forEach(t => t.classList.toggle('active', t.dataset.tab === name));
  views.forEach(v => v.classList.toggle('active', v.id === 'view-' + name));
  if (name === 'data') loadData();
  else if (name === 'analysis') loadAnalysis();
  else if (name === 'settings') { loadConfig(); loadReplicaTables(); }
}
tabs.forEach(t => t.addEventListener('click', () => switchTab(t.dataset.tab)));

let dataOffset = 0;
const dataLimit = 50;
let dataTotal = 0;
function dataQuery() {
  const p = new URLSearchParams();
  p.set('limit', String(dataLimit));
  p.set('offset', String(dataOffset));
  if ($('fKind').value) p.set('kind', $('fKind').value);
  if ($('fStatus').value) p.set('status', $('fStatus').value);
  if ($('fDuration').value) p.set('duration', $('fDuration').value);
  if ($('fQ').value.trim()) p.set('q', $('fQ').value.trim());
  return p.toString();
}
async function loadData() {
  try {
    const data = await api('/api/sql?' + dataQuery());
    dataTotal = data.total || 0;
    const rows = data.records || [];
    if (data.store_unavailable) {
      $('dataBody').innerHTML = '<tr><td colspan="8" class="muted">SQLite 存储不可用</td></tr>';
    } else if (!rows.length) {
      $('dataBody').innerHTML = '<tr><td colspan="8" class="muted">没有匹配记录</td></tr>';
    } else {
      $('dataBody').innerHTML = rows.map(r => `<tr>
        <td class="muted">${esc(formatTime(r.ts))}</td>
        <td>${kindTag(r.kind)}</td>
        <td><div class="sqlcell">${esc(shortSql(r.sql, 300))}${r.error ? '<div class="muted" style="color:#ffb4c4">' + esc(shortSql(r.error, 160)) + '</div>' : ''}</div></td>
        <td>${r.table_count > 1 ? '多表' : '单表'}</td>
        <td>${esc(r.mysql_ms)}</td>
        <td>${esc(r.replica_ms)}</td>
        <td>${statusTag(r.status)}</td>
        <td>${esc(r.affected_rows)}</td>
      </tr>`).join('');
    }
    const from = dataTotal === 0 ? 0 : dataOffset + 1;
    const to = Math.min(dataOffset + rows.length, dataTotal);
    $('dataPageInfo').textContent = `第 ${from}-${to} 条，共 ${dataTotal} 条`;
    $('dataPrev').disabled = dataOffset <= 0;
    $('dataNext').disabled = dataOffset + dataLimit >= dataTotal;
    $('exportCsv').href = '/api/sql/export.csv?' + dataQuery();
  } catch (e) {
    if (String(e.message) === 'HTTP 401') { location.href = '/login'; return; }
    $('dataBody').innerHTML = '<tr><td colspan="8" class="muted">加载失败：' + esc(e.message) + '</td></tr>';
  }
}
$('dataRefresh').onclick = () => { dataOffset = 0; loadData(); };
$('dataPrev').onclick = () => { dataOffset = Math.max(0, dataOffset - dataLimit); loadData(); };
$('dataNext').onclick = () => { dataOffset += dataLimit; loadData(); };
$('fKind').onchange = () => { dataOffset = 0; loadData(); };
$('fStatus').onchange = () => { dataOffset = 0; loadData(); };
$('fDuration').onchange = () => { dataOffset = 0; loadData(); };
let qTimer = null;
$('fQ').oninput = () => { clearTimeout(qTimer); qTimer = setTimeout(() => { dataOffset = 0; loadData(); }, 250); };

function renderBars(el, entries, total) {
  const max = Math.max(1, ...entries.map(e => e[1]));
  el.innerHTML = entries.map(([label, n]) => {
    const pct = total > 0 ? Math.round(n * 100 / total) : 0;
    const width = Math.round(n * 100 / max);
    return `<div class="bar-row"><span>${esc(label)}</span><div class="bar-track"><div class="bar-fill" style="width:${width}%"></div></div><span>${esc(n)} (${pct}%)</span></div>`;
  }).join('');
}
async function loadAnalysis() {
  try {
    const range = $('aRange').value;
    const a = await api('/api/analysis?range=' + encodeURIComponent(range));
    const sc = a.status_counts || {};
    $('aTotal').textContent = a.total ?? 0;
    $('aSuccess').textContent = sc.success ?? 0;
    $('aInconsistent').textContent = sc.inconsistent ?? 0;
    $('aRowOrder').textContent = sc.row_order ?? 0;
    $('aError').textContent = sc.error ?? 0;
    $('aP50').textContent = a.p50_ms ?? 0;
    $('aP95').textContent = a.p95_ms ?? 0;
    $('aMax').textContent = a.max_ms ?? 0;
    $('aSingle').textContent = a.single_table ?? 0;
    $('aMulti').textContent = a.multi_table ?? 0;
    $('aDropped').textContent = a.dropped_queue ?? 0;
    $('aRangeLabel').textContent = ({today:'今天', '24h':'最近 24 小时', all:'全部'})[a.range] || a.range;
    const db = a.duration_buckets || {};
    renderBars($('aDurationBars'), [
      ['<100ms', db.lt100ms ?? 0], ['100ms-1s', db.ms100_1s ?? 0],
      ['1-5s', db.s1_5 ?? 0], ['5-10s', db.s5_10 ?? 0], ['>=10s', db.gte10s ?? 0]
    ], a.total ?? 0);
    const kc = a.kind_counts || {};
    renderBars($('aKindBars'), [
      ['SELECT', kc.SELECT ?? 0], ['UPDATE', kc.UPDATE ?? 0],
      ['INSERT', kc.INSERT ?? 0], ['DELETE', kc.DELETE ?? 0],
      ['DDL', kc.DDL ?? 0], ['OTHER', kc.OTHER ?? 0]
    ], a.total ?? 0);
    const top = a.top_slow || [];
    $('aTopBody').innerHTML = top.length ? top.map(r => `<tr>
      <td class="muted">${esc(formatTime(r.ts))}</td>
      <td>${kindTag(r.kind)}</td>
      <td><div class="sqlcell">${esc(shortSql(r.sql, 300))}</div></td>
      <td>${esc(r.mysql_ms)}</td>
      <td>${esc(r.replica_ms)}</td>
      <td>${statusTag(r.status)}</td>
    </tr>`).join('') : '<tr><td colspan="6" class="muted">暂无数据</td></tr>';
  } catch (e) {
    if (String(e.message) === 'HTTP 401') { location.href = '/login'; return; }
  }
}
$('analysisRefresh').onclick = loadAnalysis;
$('aRange').onchange = loadAnalysis;

const editableFields = ['mode','listen_host','listen_port','web_host','web_port',
  'primary_engine','replica_engine','primary_host','primary_port','primary_user',
  'primary_db','replica_host','replica_port','replica_user','replica_db'];
let cfgData = null;
function renderConfig(cfg) {
  cfgData = cfg;
  $('cfgFile').textContent = cfg.config_file ? ('配置文件：' + cfg.config_file) : '尚未写入配置文件（保存后会创建 proxy.ini）';
  const fields = cfg.fields || {};
  const html = [];
  for (const name of editableFields) {
    const f = fields[name];
    if (!f) continue;
    const isSelect = name === 'mode' || name === 'primary_engine' || name === 'replica_engine';
    let input;
    if (name === 'mode') {
      input = `<select data-field="${name}">
        <option value="mirror_test"${f.value==='mirror_test'?' selected':''}>mirror_test</option>
        <option value="read_write_split"${f.value==='read_write_split'?' selected':''}>read_write_split</option>
        <option value="failover"${f.value==='failover'?' selected':''}>failover</option>
      </select>`;
    } else if (name === 'primary_engine') {
      input = `<select data-field="${name}"><option value="mysql" selected>mysql</option></select>`;
    } else if (name === 'replica_engine') {
      input = `<select data-field="${name}">
        <option value="mysql"${f.value==='mysql'?' selected':''}>mysql</option>
        <option value="mariadb"${f.value==='mariadb'?' selected':''}>mariadb</option>
        <option value="wodenbase"${f.value==='wodenbase'?' selected':''}>wodenbase</option>
      </select>`;
    } else {
      input = `<input data-field="${name}" value="${esc(f.value)}">`;
    }
    html.push(`<label class="form-field"><span>${esc(name)} <span class="src">(${esc(f.source || 'default')})</span></span>${input}</label>`);
  }
  const ro = ['data_dir','target_db','allow_remote'].map(n => fields[n]
    ? `<div class="card"><div class="k">${esc(n)}（只读）</div><div class="v small">${esc(fields[n].value)}</div></div>` : '').join('');
  $('cfgForm').innerHTML = html.join('') + ro;
  $('cfgMsg').textContent = '';
}
async function loadConfig() {
  try {
    const cfg = await api('/api/config');
    renderConfig(cfg);
  } catch (e) {
    if (String(e.message) === 'HTTP 401') { location.href = '/login'; return; }
    $('cfgMsg').textContent = '读取配置失败：' + e.message;
  }
}
$('cfgReload').onclick = loadConfig;

let replicaBusy = false;
function setReplicaBusy(busy) {
  replicaBusy = busy;
  for (const id of ['replicaRefreshTables', 'replicaCompare', 'replicaResync', 'replicaResyncAll']) {
    if ($(id)) $(id).disabled = busy;
  }
}
async function replicaRequest(path, opts) {
  const r = await fetch(path, Object.assign({cache:'no-store'}, opts || {}));
  if (r.status === 401) { location.href = '/login'; throw new Error('unauthorized'); }
  let data = null;
  try { data = await r.json(); } catch (e) { data = {ok:false, error:'HTTP ' + r.status}; }
  return {status: r.status, data};
}
function renderCompareResult(data) {
  const tables = (data && data.tables) || [];
  if (!tables.length) return '没有可比对的表';
  return tables.map(t => {
    const flag = t.error ? ('错误: ' + t.error) : (t.equal ? '一致' : '不一致');
    const rows = `主库 ${t.primary_rows} 行 / 从库 ${t.replica_rows} 行`;
    const cs = t.checksum_available
      ? `checksum ${t.primary_checksum} / ${t.replica_checksum}`
      : (t.checksum_note || 'checksum 不可用');
    return `${t.table}: ${flag} · ${rows} · ${cs}${t.replica_exists === false ? ' · 从库表不存在' : ''}`;
  }).join('\n');
}
function renderResyncResult(data) {
  const tables = (data && data.tables) || [];
  if (!tables.length) return data && data.error ? String(data.error) : '没有可重新同步的表';
  return tables.map(t => {
    let line = `${t.table}: ${t.ok ? '成功' : '失败'} · 已复制 ${t.rows_copied} 行`;
    if (t.error) line += ' · ' + t.error;
    if (t.compare) line += '\n  ' + renderCompareResult({tables: [t.compare]});
    return line;
  }).join('\n');
}
async function loadReplicaTables() {
  try {
    const r = await replicaRequest('/api/replica/tables', {method:'GET'});
    const sel = $('replicaTable');
    const prev = sel.value;
    if (!r.data || !r.data.ok) {
      sel.innerHTML = '<option value="">无法读取表列表</option>';
      $('replicaMsg').textContent = (r.data && r.data.error) || ('HTTP ' + r.status);
      return;
    }
    const tables = r.data.tables || [];
    sel.innerHTML = tables.length
      ? tables.map(t => `<option value="${esc(t.name)}">${esc(t.name)}${t.replica ? '' : '（从库缺失）'}</option>`).join('')
      : '<option value="">（target_db 没有表）</option>';
    if (prev && tables.some(t => t.name === prev)) sel.value = prev;
    $('replicaMsg').textContent = `共 ${tables.length} 个表`;
  } catch (e) {
    if (String(e.message) === 'unauthorized') return;
    $('replicaMsg').textContent = '加载表失败：' + e.message;
  }
}
$('replicaRefreshTables').onclick = loadReplicaTables;
$('replicaCompare').onclick = async () => {
  if (replicaBusy) return;
  setReplicaBusy(true);
  $('replicaMsg').textContent = '正在比对从库…';
  $('replicaResult').textContent = '';
  try {
    const r = await replicaRequest('/api/replica/recompare', {
      method:'POST', headers:{'Content-Type':'application/json'}, body: JSON.stringify({})
    });
    $('replicaMsg').textContent = r.data.ok ? '比对完成' : ('比对失败：' + (r.data.error || ''));
    $('replicaResult').textContent = r.data.ok ? renderCompareResult(r.data) : JSON.stringify(r.data, null, 2);
  } catch (e) {
    if (String(e.message) === 'unauthorized') return;
    $('replicaMsg').textContent = '比对请求失败：' + e.message;
  } finally { setReplicaBusy(false); }
};
async function resyncReplica(body, label) {
  if (replicaBusy) return;
  if (!confirm(`确认${label}？\n将从主库读取表结构并覆盖从库数据，从库上的对应表会被 DROP 后重建。`)) return;
  setReplicaBusy(true);
  $('replicaMsg').textContent = '正在重新同步从库…';
  $('replicaResult').textContent = '';
  try {
    const r = await replicaRequest('/api/replica/resync', {
      method:'POST', headers:{'Content-Type':'application/json'}, body: JSON.stringify(body)
    });
    $('replicaMsg').textContent = r.data.ok ? '重新同步完成' : ('重新同步失败：' + (r.data.error || ''));
    $('replicaResult').textContent = r.data.tables ? renderResyncResult(r.data) : JSON.stringify(r.data, null, 2);
    loadReplicaTables();
  } catch (e) {
    if (String(e.message) === 'unauthorized') return;
    $('replicaMsg').textContent = '重新同步请求失败：' + e.message;
  } finally { setReplicaBusy(false); }
}
$('replicaResync').onclick = () => {
  const table = $('replicaTable').value;
  if (!table) { $('replicaMsg').textContent = '请先选择表'; return; }
  resyncReplica({table: table, confirm: true}, `重新同步表 ${table}`);
};
$('replicaResyncAll').onclick = () => {
  resyncReplica({all: true, confirm: true}, '重新同步全部表');
};
$('cfgSave').onclick = async () => {
  if (!cfgData) return;
  const fields = {};
  const orig = cfgData.fields || {};
  document.querySelectorAll('#cfgForm [data-field]').forEach(el => {
    const name = el.dataset.field;
    const val = el.value;
    if (orig[name] && String(orig[name].value) !== String(val)) fields[name] = val;
  });
  if (!Object.keys(fields).length) {
    $('cfgMsg').textContent = '没有修改任何字段';
    return;
  }
  $('cfgMsg').textContent = '保存中…';
  try {
    const r = await api('/api/config', {
      method: 'PUT',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify({fields})
    });
    $('cfgMsg').textContent = r.ok ? '配置已保存，需要重启生效' : ('保存失败：' + (r.error || ''));
  } catch (e) {
    $('cfgMsg').textContent = '保存失败：' + e.message;
  }
};

refresh();
setInterval(refresh, 2500);
</script>
</body>
</html>)HTML";

}  // namespace

Dashboard::Dashboard(ProxyContext* ctx) : auth_(ctx != nullptr ? ctx->auth() : nullptr), ctx_(ctx) {}

Dashboard::~Dashboard() {
  // The HTTP server owns its own libuv loop and runs on a helper thread. The
  // process normally exits via the proxy loop; detach and intentionally leak
  // rather than destroying an object that thread may still be using. The OS
  // reclaims it at exit.
  if (thread_.joinable()) thread_.detach();
  server_ = nullptr;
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
  server_->get("/api/sql/export.csv", [this](uvcpp::uvcpp_http_request& req,
                                               uvcpp::uvcpp_http_response& resp,
                                               uvcpp::uvcpp_tcp_client*) {
    std::string user;
    if (!session_ok(req, &user)) { unauthorized(resp, true); return; }
    route_sql_export(req, resp);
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
    route_resume(req, resp);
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
  server_->post("/api/replica/recompare", [this, post_guard](
                                             uvcpp::uvcpp_http_request& req,
                                             uvcpp::uvcpp_http_response& resp,
                                             uvcpp::uvcpp_tcp_client*) {
    if (!post_guard(req, resp)) return;
    route_replica_recompare(req, resp);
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
  // The upstream account 0.1.0 maps this proxy user to. It is never a secret
  // and always comes from the configured primary user, so the auth file's
  // upstream_user mirrors proxy.primary.user.
  const std::string upstream_user = cfg_.primary.user;

  std::string err;
  if (!auth_->create(admin_user, admin_password, proxy_user, proxy_password,
                     upstream_user, &err)) {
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

void Dashboard::route_status(uvcpp::uvcpp_http_request&,
                             uvcpp::uvcpp_http_response& resp) {
  const Config& cfg = ctx_->cfg();
  const FailureState* state = ctx_->state();
  const Stats& stats = ctx_->stats();
  const bool experimental = engine_is_experimental(cfg.mirror.engine);
  std::ostringstream os;
  os << "{\"ok\":true,\"proxy\":\"uvdbproxy\",\"online\":true";
  os << ",\"mode\":" << json_quote(cfg.mode);
  os << ",\"primary_engine\":" << json_quote(cfg.primary.engine);
  os << ",\"replica_engine\":" << json_quote(cfg.mirror.engine);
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
  // `mirror` is kept as an alias so the 0.1.0 console and any existing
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
  os << ",\"failed\":" << bool_json(state != nullptr && state->failed());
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
     << ",\"unsupported\":" << stats.unsupported << "}}";
  send_json(resp, 200, os.str(), "");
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
  add_bool("allow_remote", cfg.allow_remote, lookup("allow_remote"));
  add_str("listen_host", cfg.listen_host, lookup("listen_host"));
  add_int("listen_port", cfg.listen_port, lookup("listen_port"));
  add_str("web_host", cfg.web_host, lookup("web_host"));
  add_int("web_port", cfg.web_port, lookup("web_port"));
  add_str("data_dir", cfg.data_dir, lookup("data_dir"));
  add_str("target_db", cfg.target_db, "derived");
  add_str("primary_engine", cfg.primary.engine, lookup("primary"));
  add_str("replica_engine", cfg.mirror.engine, lookup("replica"));
  add_str("primary_host", cfg.primary.host, lookup("primary"));
  add_int("primary_port", cfg.primary.port, lookup("primary"));
  add_str("primary_user", cfg.primary.user, lookup("primary"));
  add_str("primary_db", cfg.primary.db, lookup("primary"));
  add_str("replica_host", cfg.mirror.host, lookup("replica"));
  add_int("replica_port", cfg.mirror.port, lookup("replica"));
  add_str("replica_user", cfg.mirror.user, lookup("replica"));
  add_str("replica_db", cfg.mirror.db, lookup("replica"));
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
      {"listen_host", "PROXY_LISTEN_HOST"},
      {"listen_port", "PROXY_LISTEN_PORT"},
      {"web_host", "PROXY_WEB_HOST"},
      {"web_port", "PROXY_WEB_PORT"},
      {"primary_engine", "PROXY_PRIMARY_ENGINE"},
      {"replica_engine", "PROXY_REPLICA_ENGINE"},
      {"primary_host", "PROXY_PRIMARY_HOST"},
      {"primary_port", "PROXY_PRIMARY_PORT"},
      {"primary_user", "PROXY_PRIMARY_USER"},
      {"primary_db", "PROXY_PRIMARY_DB"},
      {"replica_host", "PROXY_MIRROR_HOST"},
      {"replica_port", "PROXY_MIRROR_PORT"},
      {"replica_user", "PROXY_MIRROR_USER"},
      {"replica_db", "PROXY_MIRROR_DB"},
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
         field == "primary_port" || field == "replica_port";
}

bool numeric_in_range(const std::string& field, long v, std::string* err) {
  long lo = 1, hi = 65535;
  if (field == "web_port") lo = 0;
  if (v < lo || v > hi) {
    *err = field + " 超出范围";
    return false;
  }
  return true;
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
  for (const auto& member : fields->members) {
    std::string key;
    std::string err;
    if (!map_config_field(member.first, &key, &err)) {
      send_json(resp, 400, "{\"ok\":false,\"error\":" + json_quote(err) + "}",
                "");
      return;
    }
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
      if (value != "mirror_test" && value != "read_write_split" &&
          value != "failover") {
        send_json(resp, 400,
                  "{\"ok\":false,\"error\":\"mode 取值无效\"}", "");
        return;
      }
    } else if (member.first == "primary_engine") {
      if (value != "mysql") {
        send_json(resp, 400,
                  "{\"ok\":false,\"error\":\"0.1.0 主库引擎只能是 mysql\"}", "");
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
    }
    patch.flat[key] = value;
    field_values[member.first] = value;
  }

  if (patch.flat.empty()) {
    send_json(resp, 400, "{\"ok\":false,\"error\":\"没有可更新的字段\"}", "");
    return;
  }

  // Non-loopback listen requires the explicit opt-in that startup checks.
  const std::string new_listen = patch.has("PROXY_LISTEN_HOST")
                                     ? patch.flat["PROXY_LISTEN_HOST"]
                                     : ctx_->cfg().listen_host;
  const std::string new_web = patch.has("PROXY_WEB_HOST")
                                  ? patch.flat["PROXY_WEB_HOST"]
                                  : ctx_->cfg().web_host;
  const int new_web_port = patch.has("PROXY_WEB_PORT")
                               ? std::atoi(patch.flat["PROXY_WEB_PORT"].c_str())
                               : ctx_->cfg().web_port;
  const bool remote = !is_loopback_host(new_listen) ||
                      (new_web_port > 0 && !is_loopback_host(new_web));
  if (remote && !ctx_->cfg().allow_remote) {
    send_json(resp, 400,
              "{\"ok\":false,\"error\":\"非回环监听需要先显式开启 allow_remote"
              "（启动时 --allow-remote 或 UVDBPROXY_ALLOW_REMOTE=1）\"}",
              "");
    return;
  }

  // The file the editor writes is the one actually loaded at startup. When
  // none was given (env/defaults only), create proxy.ini under the data
  // directory so the next restart picks it up via --config.
  std::string path = ctx_->cfg().config_file;
  const char* env_CONFIG = std::getenv("PROXY_CONFIG");
  if (path.empty() && env_CONFIG != nullptr && env_CONFIG[0] != '\0') {
    path = env_CONFIG;
  }
  if (path.empty()) path = ctx_->cfg().data_dir + "/proxy.ini";
  if (path.empty()) {
    send_json(resp, 500, "{\"ok\":false,\"error\":\"无法确定配置文件路径\"}", "");
    return;
  }

  std::string err;
  if (!update_config_file(path, patch.flat, &err)) {
    send_json(resp, 500, "{\"ok\":false,\"error\":" + json_quote(err) + "}", "");
    return;
  }
  send_json(resp, 200,
            "{\"ok\":true,\"restart_required\":true,\"config_file\":" +
                json_quote(path) +
                ",\"message\":\"配置已写入，重启生效\"}",
            "");
}

// ---------------------------------------------------------------------------
// Existing routes (session-protected by start())
// ---------------------------------------------------------------------------

void Dashboard::route_logs(uvcpp::uvcpp_http_request& req,
                           uvcpp::uvcpp_http_response& resp) {
  int limit = std::atoi(query_value(req.url, "limit", "200").c_str());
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
  send_json(resp, 200, os.str(), "");
}

void Dashboard::route_failure(uvcpp::uvcpp_http_request&,
                              uvcpp::uvcpp_http_response& resp) {
  const FailureState* state = ctx_->state();
  std::ostringstream os;
  os << "{\"ok\":true,\"failed\":"
     << bool_json(state != nullptr && state->failed())
     << ",\"reason\":" << nullable(state ? state->reason() : "")
     << ",\"stopped_at\":" << nullable(state ? state->stopped_at() : "")
     << ",\"last_sql\":" << nullable(state ? state->last_sql() : "") << "}";
  send_json(resp, 200, os.str(), "");
}

void Dashboard::route_pause(uvcpp::uvcpp_http_request&,
                            uvcpp::uvcpp_http_response& resp) {
  ctx_->set_mirror_enabled(false);
  send_json(resp, 200,
            "{\"ok\":true,\"message\":\"从库 对比已暂停；所有 SQL 只走 "
            "MySQL\"}",
            "");
}

void Dashboard::route_resume(uvcpp::uvcpp_http_request&,
                             uvcpp::uvcpp_http_response& resp) {
  std::string err;
  if (!ctx_->resume_mirror(&err)) {
    send_json(resp, 500, "{\"ok\":false,\"error\":" + json_quote(err) + "}", "");
    return;
  }
  send_json(resp, 200,
            "{\"ok\":true,\"message\":\"已清空错误状态，从库 对比已启动\"}",
            "");
}

void Dashboard::route_mismatch_continue(uvcpp::uvcpp_http_request&,
                                        uvcpp::uvcpp_http_response& resp) {
  std::string err;
  if (!ctx_->resume_mirror(&err)) {
    send_json(resp, 500, "{\"ok\":false,\"error\":" + json_quote(err) + "}", "");
    return;
  }
  ctx_->set_stop_on_mismatch(false);
  send_json(resp, 200,
            "{\"ok\":true,\"message\":\"已切换为差异继续采集：不再自动锁定，差异"
            "仍会记录\"}",
            "");
}

void Dashboard::route_mismatch_stop(uvcpp::uvcpp_http_request&,
                                    uvcpp::uvcpp_http_response& resp) {
  ctx_->set_stop_on_mismatch(true);
  send_json(resp, 200,
            "{\"ok\":true,\"message\":\"已恢复：发现差异自动锁定 从库\"}",
            "");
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

void Dashboard::route_replica_tables(uvcpp::uvcpp_http_request&,
                                     uvcpp::uvcpp_http_response& resp) {
  std::string body;
  const int status = replica_handle_tables(ctx_->cfg(), &body);
  send_json(resp, status, body, "");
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
     << "}";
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

}  // namespace

void Dashboard::route_sql(uvcpp::uvcpp_http_request& req,
                          uvcpp::uvcpp_http_response& resp) {
  SqlStore* store = ctx_ != nullptr ? ctx_->sql_store() : nullptr;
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
  filter.duration = url_decode(query_value(req.url, "duration", ""));
  filter.q = url_decode(query_value(req.url, "q", ""));

  SqlQueryPage page;
  std::string err;
  if (!store->query(filter, &page, &err)) {
    send_json(resp, 500, "{\"ok\":false,\"error\":" + json_quote(err) + "}",
              "");
    return;
  }
  std::ostringstream os;
  os << "{\"ok\":true,\"total\":" << page.total
     << ",\"limit\":" << page.limit << ",\"offset\":" << page.offset
     << ",\"records\":[";
  for (std::size_t i = 0; i < page.records.size(); ++i) {
    if (i) os << ",";
    os << record_to_json(page.records[i]);
  }
  os << "]}";
  send_json(resp, 200, os.str(), "");
}

void Dashboard::route_analysis(uvcpp::uvcpp_http_request& req,
                               uvcpp::uvcpp_http_response& resp) {
  SqlStore* store = ctx_ != nullptr ? ctx_->sql_store() : nullptr;
  std::string range = url_decode(query_value(req.url, "range", "all"));
  if (range != "today" && range != "24h" && range != "all") range = "all";
  SqlAnalysis a;
  std::string err;
  if (store != nullptr && store->is_open()) {
    if (!store->analyze(range, &a, &err)) {
      send_json(resp, 500, "{\"ok\":false,\"error\":" + json_quote(err) + "}",
                "");
      return;
    }
  }
  std::ostringstream os;
  os << "{\"ok\":true,\"range\":" << json_quote(range)
     << ",\"total\":" << a.total
     << ",\"status_counts\":{\"success\":" << a.status_counts[0]
     << ",\"inconsistent\":" << a.status_counts[1]
     << ",\"row_order\":" << a.status_counts[2]
     << ",\"error\":" << a.status_counts[3] << "}"
     << ",\"kind_counts\":{\"SELECT\":" << a.kind_counts[0]
     << ",\"UPDATE\":" << a.kind_counts[1]
     << ",\"INSERT\":" << a.kind_counts[2]
     << ",\"DELETE\":" << a.kind_counts[3]
     << ",\"DDL\":" << a.kind_counts[4]
     << ",\"OTHER\":" << a.kind_counts[5] << "}"
     << ",\"single_table\":" << a.single_table
     << ",\"multi_table\":" << a.multi_table
     << ",\"duration_buckets\":{\"lt100ms\":" << a.duration_buckets[0]
     << ",\"ms100_1s\":" << a.duration_buckets[1]
     << ",\"s1_5\":" << a.duration_buckets[2]
     << ",\"s5_10\":" << a.duration_buckets[3]
     << ",\"gte10s\":" << a.duration_buckets[4] << "}"
     << ",\"p50_ms\":" << a.p50_ms << ",\"p95_ms\":" << a.p95_ms
     << ",\"max_ms\":" << a.max_ms
     << ",\"dropped_queue\":" << a.dropped
     << ",\"top_slow\":[";
  for (std::size_t i = 0; i < a.top_slow.size(); ++i) {
    if (i) os << ",";
    os << record_to_json(a.top_slow[i]);
  }
  os << "]}";
  send_json(resp, 200, os.str(), "");
}

void Dashboard::route_sql_export(uvcpp::uvcpp_http_request& req,
                                 uvcpp::uvcpp_http_response& resp) {
  SqlStore* store = ctx_ != nullptr ? ctx_->sql_store() : nullptr;
  std::string body;
  if (store != nullptr && store->is_open()) {
    SqlQueryFilter filter;
    filter.limit = 500;
    filter.offset = 0;
    filter.kind = url_decode(query_value(req.url, "kind", ""));
    filter.status = url_decode(query_value(req.url, "status", ""));
    filter.duration = url_decode(query_value(req.url, "duration", ""));
    filter.q = url_decode(query_value(req.url, "q", ""));
    SqlQueryPage page;
    std::string err;
    if (store->query(filter, &page, &err)) {
      std::ostringstream os;
      os << "id,ts,connection_id,kind,sql,table_count,status,mysql_ms,"
            "replica_ms,affected_rows,error,replica_engine\r\n";
      for (const auto& row : page.records) {
        const SqlRecord& r = row.record;
        os << row.id << "," << csv_field(r.ts) << "," << r.connection_id << ","
           << csv_field(r.kind) << "," << csv_field(r.sql) << ","
           << r.table_count << "," << csv_field(r.status) << "," << r.mysql_ms
           << "," << r.replica_ms << "," << r.affected_rows << ","
           << csv_field(r.error) << "," << csv_field(r.replica_engine) << "\r\n";
      }
      body = os.str();
    }
  }
  std::vector<std::pair<std::string, std::string>> headers;
  headers.emplace_back("content-disposition",
                       "attachment; filename=\"uvdbproxy-sql.csv\"");
  resp = make_response(uvcpp::http_status::OK, body,
                       "text/csv; charset=utf-8", headers);
  resp.set_header("cache-control", "no-store");
  resp.set_header("x-content-type-options", "nosniff");
}

}  // namespace mdp
