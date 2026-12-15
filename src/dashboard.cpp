#include "dashboard.h"

#include <algorithm>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <sstream>
#include <string>

#include "compare.h"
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

void send_json(uvcpp::uvcpp_http_response& resp, const std::string& body) {
  resp = uvcpp::uvcpp_http_response::ok(body.data(), body.size(),
                                        "application/json; charset=utf-8");
}

void send_text(uvcpp::uvcpp_http_response& resp, const std::string& body,
               const char* content_type) {
  resp = uvcpp::uvcpp_http_response::ok(body.data(), body.size(), content_type);
}

const char kDashboardHtml[] = R"HTML(<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>MySQL 双库代理控制台</title>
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
</style>
</head>
<body>
<div class="wrap">
<header>
  <div>
    <h1>MySQL 双库代理控制台</h1>
    <div class="sub">MySQL 是结果权威；只有 target_db 的 SQL 会在两边执行，其他 SQL 直接走 MySQL。</div>
  </div>
  <div class="badge"><span id="healthDot" class="dot"></span><span id="healthText">连接中…</span></div>
</header>

<div class="grid">
  <div class="card"><div class="k">target_db</div><div id="targetDb" class="v">-</div></div>
  <div class="card"><div class="k">MySQL（权威）</div><div id="primary" class="v small">-</div></div>
  <div class="card"><div class="k">Wodenbase（对比）</div><div id="mirror" class="v small">-</div></div>
  <div class="card"><div class="k">代理监听</div><div id="listen" class="v small">-</div></div>
</div>

<div class="actions">
  <button id="pauseBtn" class="danger">暂停 Wodenbase 对比</button>
  <button id="startBtn" class="good">启动/继续对比</button>
  <button id="resumeBtn" class="primary">继续代理（清错误状态）</button>
  <button id="mismatchBtn">差异不停止</button>
  <button id="testMirrorBtn">测试 Wodenbase 连接</button>
  <button id="refreshBtn">刷新</button>
  <span id="actionMsg" class="muted"></span>
</div>

<div id="banner" class="banner">
  <h3>Wodenbase 对比已暂停 / 已锁定</h3>
  <div id="bannerReason" class="muted"></div>
  <div id="bannerSql" class="sql"></div>
  <button id="bannerResume" class="primary">继续代理</button>
</div>

<section>
  <div class="sec-head"><h2>运行状态</h2><span class="muted" id="stateFile"></span></div>
  <div class="stats">
    <div class="stat"><div id="sReadsEqual" class="n">0</div><div class="l">一致读</div></div>
    <div class="stat"><div id="sReadsDiff" class="n">0</div><div class="l">数据差异</div></div>
    <div class="stat"><div id="sReadsMissing" class="n">0</div><div class="l">Wodenbase 查询失败</div></div>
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
        <option value="wodenbase_missing">Wodenbase 查询失败</option>
        <option value="write_failed">Wodenbase 写入失败</option>
        <option value="stopped">代理已锁定</option>
      </select>
      <input id="search" placeholder="筛选 SQL 关键字…">
      <button id="copyLogs">复制当前日志</button>
    </div>
  </div>
  <div class="table">
    <table>
      <thead><tr><th style="width:150px">时间</th><th style="width:130px">类型</th><th>发生了什么（说明 / SQL）</th><th style="width:95px">MySQL</th><th style="width:150px">Wodenbase</th></tr></thead>
      <tbody id="logBody"><tr><td colspan="5" class="muted">加载中…</td></tr></tbody>
    </table>
  </div>
  <div id="detail" class="detail">
    <div class="sec-head"><h4 style="margin:0">详情</h4><div><button id="copyDetailSql">复制 SQL</button> <button id="copyDetail">复制这条</button> <button id="closeDetail">关闭</button></div></div>
    <div id="detailContent"></div>
  </div>
  <div class="footer">日志文件：<span id="logFile">-</span><br>页面每 2.5 秒自动刷新。SHOW DATABASES / SHOW VARIABLES / SELECT 1 等全局 SQL 不会写入差异日志。</div>
</section>
<div class="footer">mysql-dual-proxy · 本地控制台仅绑定 127.0.0.1</div>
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
  if (c === 1055) return 'Wodenbase 的 GROUP BY 检查比 MySQL 严格（ONLY_FULL_GROUP_BY）';
  if (c === 3065) return 'Wodenbase 不允许 DISTINCT 按未出现在 SELECT 中的列排序';
  if (c === 2003) return 'Wodenbase 连接失败或连接已断开';
  if (c === 2006) return 'Wodenbase 连接已断开';
  if (c === 2013) return 'Wodenbase 查询过程中连接丢失';
  if (c === 2055) return 'Wodenbase 网络读取失败';
  if (c === 3024) return 'Wodenbase 执行超时';
  if (c === 1317) return 'Wodenbase 查询被取消';
  if (c === 1064) return 'Wodenbase SQL 语法错误';
  return message ? `Wodenbase 错误：${shortText(message, 100)}` : 'Wodenbase 返回错误';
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
    wodenbase_missing: 'Wodenbase 查询失败',
    write_failed: 'Wodenbase 写入失败',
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
    wodenbase_missing: 'Wodenbase 查询失败',
    write_failed: 'Wodenbase 写入失败',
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
      return `行数不同：MySQL ${x.mysql_result?.rows_total ?? '?'} 行，Wodenbase ${x.wodenbase_result?.rows_total ?? '?'} 行`;
    }
    if (fd.reason === 'column_count') {
      return `列数不同：MySQL ${x.mysql_result?.columns?.length ?? '?'} 列，Wodenbase ${x.wodenbase_result?.columns?.length ?? '?'} 列`;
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
    return `MySQL 已执行（影响 ${x.mysql?.affected_rows ?? 0} 行），Wodenbase 错误 ${code || '?'}：${errorMeaning(code, msg)}${note}` + (msg ? `（${shortText(msg, 120)}）` : '');
  }
  return logSummary(x);
}
function summarizeProblems(logs) {
  const groups = new Map();
  for (const x of logs) {
    if (!isProblemLog(x)) continue;
    const type = x.kind === 'read_diff'
      ? (isRowOrderLog(x) ? '排序不一致' : '数据不一致')
      : (x.kind === 'wodenbase_missing' ? 'Wodenbase 查询失败' : 'Wodenbase 写入失败');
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
      out.push(`第 ${Number(d.row) + 1} 行「${columnName(x, d.col)}」：MySQL=${shortText(d.mysql, 70)}；Wodenbase=${shortText(d.wodenbase, 70)}`);
    }
  }
  if (Array.isArray(fd.column_diffs)) {
    for (const d of fd.column_diffs) {
      out.push(`第 ${Number(d.index) + 1} 列：MySQL=${shortText(d.mysql_name, 30)}(${d.mysql_type})；Wodenbase=${shortText(d.wodenbase_name, 30)}(${d.wodenbase_type})`);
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
      return `行数不同：MySQL ${x.mysql_result?.rows_total ?? '?'} 行，Wodenbase ${x.wodenbase_result?.rows_total ?? '?'} 行。`;
    }
    if (fd.reason === 'column_count') {
      return `列数不同：MySQL ${x.mysql_result?.columns?.length ?? '?'} 列，Wodenbase ${x.wodenbase_result?.columns?.length ?? '?'} 列。`;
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
    return `Wodenbase 查询失败：${errorMeaning(code, errorMessage(x.wodenbase))}。MySQL 已正常返回${rows != null ? ` ${rows} 行` : ''}，应用拿到的仍是 MySQL 结果。`;
  }
  if (kind === 'write_failed') {
    const affected = x.mysql?.affected_rows ?? 0;
    const wbAffected = x.wodenbase?.affected_rows;
    if (x.wodenbase_note === 'affected_rows_mismatch') {
      return `两边 SQL 都成功，但 affected_rows 不一致：MySQL 影响 ${affected} 行，Wodenbase 影响 ${wbAffected != null ? wbAffected : '?'} 行（不是 Wodenbase SQL 报错）。代理已锁定，处理后再继续。`;
    }
    return `MySQL 已执行（影响 ${affected} 行），但 Wodenbase 写入失败：${errorMeaning(x.wodenbase?.error_code, errorMessage(x.wodenbase))}。代理已锁定，处理后再继续。`;
  }
  if (kind === 'stopped') {
    const reason = x.reason === 'write_failed' ? '上一次 Wodenbase 写入失败'
      : (x.reason === 'read_diff' ? '上一条查询数据不一致' : (x.reason || '出现差异'));
    return `代理已停止向 Wodenbase 发送 SQL；原因：${reason}。`;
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
  setHealth(!bad && !paused, bad ? 'Wodenbase 已锁定' : (paused ? '对比已暂停' : '正常'));
  $('healthDot').className = 'dot ' + (bad ? 'red' : (paused ? 'amber' : ''));
  $('banner').classList.toggle('show', bad || paused);
  $('bannerReason').textContent = bad
    ? `原因：${s.reason === 'write_failed' ? 'Wodenbase 写入失败' : (s.reason === 'read_diff' ? '数据不一致' : (s.reason || '未知'))} · ${formatTime(s.stopped_at)}`
    : '当前已暂停 Wodenbase 对比，所有 SQL 只走 MySQL。';
  $('bannerSql').textContent = bad ? shortText(s.last_sql || '', 500) : '';
  $('pauseBtn').disabled = paused;
  $('startBtn').disabled = !paused && !bad;
  $('resumeBtn').disabled = !bad && !paused;
  $('mismatchBtn').textContent = s.stop_on_mismatch === false
    ? '恢复：差异后停止'
    : '差异不停止（继续采集）';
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
    return `<h4>哪里不同（按行/列）</h4><div class="diffbox"><table><thead><tr><th>行</th><th>字段</th><th>MySQL</th><th>Wodenbase</th></tr></thead><tbody>${rows}</tbody></table></div>`;
  }
  if (Array.isArray(fd.column_diffs) && fd.column_diffs.length) {
    const rows = fd.column_diffs.map(d =>
      `<tr><td>${Number(d.index) + 1}</td><td>${esc(d.mysql_name)}</td><td>${esc(d.mysql_type)}</td><td>${esc(d.wodenbase_name)}</td><td>${esc(d.wodenbase_type)}</td></tr>`
    ).join('');
    return `<h4>列结构不同</h4><div class="diffbox"><table><thead><tr><th>序号</th><th>MySQL 列名</th><th>MySQL 类型</th><th>Wodenbase 列名</th><th>Wodenbase 类型</th></tr></thead><tbody>${rows}</tbody></table></div>`;
  }
  if (fd.reason === 'row_count') {
    return `<div class="callout warn"><div class="k">行数不同</div>MySQL ${x.mysql_result?.rows_total ?? '?'} 行，Wodenbase ${x.wodenbase_result?.rows_total ?? '?'} 行。</div>`;
  }
  if (fd.reason === 'column_count') {
    return `<div class="callout warn"><div class="k">列数不同</div>MySQL ${x.mysql_result?.columns?.length ?? '?'} 列，Wodenbase ${x.wodenbase_result?.columns?.length ?? '?'} 列。</div>`;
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
    html += `<h4>执行结果</h4><pre>MySQL: ${esc(statusFull(x.mysql, x.kind === 'write_failed'))}\nWodenbase: ${esc(statusFull(x.wodenbase, x.kind === 'write_failed'))}${x.wodenbase_note ? '\n说明: ' + esc(x.wodenbase_note) : ''}${x.detail ? '\n详情: ' + esc(x.detail) : ''}</pre>`;
    const fullError = errorMessage(x.wodenbase);
    if (fullError) html += `<h4>Wodenbase 完整错误</h4><pre>${esc(fullError)}</pre>`;
  }
  html += resultBlock('MySQL 结果', x.mysql_result);
  html += resultBlock('Wodenbase 结果', x.wodenbase_result);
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
  if (x.wodenbase) lines.push(`Wodenbase: ${statusFull(x.wodenbase, x.kind === 'write_failed')}`);
  if (x.wodenbase && errorMessage(x.wodenbase)) lines.push(`Wodenbase 完整错误: ${errorMessage(x.wodenbase)}`);
  if (x.wodenbase_note) lines.push(`Wodenbase 说明: ${x.wodenbase_note}`);
  if (x.detail) lines.push(`详情: ${x.detail}`);
  if (x.mysql_result) lines.push(`MySQL 结果:\n${resultTextForCopy(x.mysql_result)}`);
  if (x.wodenbase_result) lines.push(`Wodenbase 结果:\n${resultTextForCopy(x.wodenbase_result)}`);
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
  $('actionMsg').textContent = '正在连接 Wodenbase…';
  try {
    const r = await api('/api/mirror/test', {method:'POST'});
    $('actionMsg').textContent = r.ok
      ? 'Wodenbase 连接正常，可以继续对比'
      : `Wodenbase 连接失败：${r.error || '未知错误'}`;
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
refresh();
setInterval(refresh, 2500);
</script>
</body>
</html>)HTML";
}  // namespace

Dashboard::Dashboard(ProxyContext* ctx) : ctx_(ctx) {}

Dashboard::~Dashboard() {
  // The HTTP server owns its own libuv loop and runs on a helper thread. The
  // process normally exits via the proxy loop; detach and intentionally leak
  // rather than destroying an object that thread may still be using. The OS
  // reclaims it at exit.
  if (thread_.joinable()) thread_.detach();
  server_ = nullptr;
}

bool Dashboard::start(const Config& cfg, std::string* err) {
  if (cfg.web_port <= 0) return true;

  server_ = new uvcpp::uvcpp_http_server();
  server_->get("/", [this](uvcpp::uvcpp_http_request& req,
                          uvcpp::uvcpp_http_response& resp, uvcpp::uvcpp_tcp_client*) {
    route_index(req, resp);
  });
  server_->get("/api/status", [this](uvcpp::uvcpp_http_request& req,
                                    uvcpp::uvcpp_http_response& resp,
                                    uvcpp::uvcpp_tcp_client*) {
    route_status(req, resp);
  });
  server_->get("/api/logs", [this](uvcpp::uvcpp_http_request& req,
                                  uvcpp::uvcpp_http_response& resp,
                                  uvcpp::uvcpp_tcp_client*) {
    route_logs(req, resp);
  });
  server_->get("/api/failure", [this](uvcpp::uvcpp_http_request& req,
                                     uvcpp::uvcpp_http_response& resp,
                                     uvcpp::uvcpp_tcp_client*) {
    route_failure(req, resp);
  });
  server_->post("/api/mirror/pause", [this](uvcpp::uvcpp_http_request& req,
                                           uvcpp::uvcpp_http_response& resp,
                                           uvcpp::uvcpp_tcp_client*) {
    route_pause(req, resp);
  });
  server_->post("/api/mirror/resume", [this](uvcpp::uvcpp_http_request& req,
                                            uvcpp::uvcpp_http_response& resp,
                                            uvcpp::uvcpp_tcp_client*) {
    route_resume(req, resp);
  });
  server_->post("/api/resume", [this](uvcpp::uvcpp_http_request& req,
                                     uvcpp::uvcpp_http_response& resp,
                                     uvcpp::uvcpp_tcp_client*) {
    route_resume(req, resp);
  });
  server_->post("/api/mismatch/continue", [this](uvcpp::uvcpp_http_request& req,
                                                 uvcpp::uvcpp_http_response& resp,
                                                 uvcpp::uvcpp_tcp_client*) {
    route_mismatch_continue(req, resp);
  });
  server_->post("/api/mismatch/stop", [this](uvcpp::uvcpp_http_request& req,
                                             uvcpp::uvcpp_http_response& resp,
                                             uvcpp::uvcpp_tcp_client*) {
    route_mismatch_stop(req, resp);
  });
  server_->post("/api/mirror/test", [this](uvcpp::uvcpp_http_request& req,
                                          uvcpp::uvcpp_http_response& resp,
                                          uvcpp::uvcpp_tcp_client*) {
    route_mirror_test(req, resp);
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

void Dashboard::route_index(uvcpp::uvcpp_http_request&,
                            uvcpp::uvcpp_http_response& resp) {
  send_text(resp, std::string(kDashboardHtml), "text/html; charset=utf-8");
}

void Dashboard::route_status(uvcpp::uvcpp_http_request&,
                             uvcpp::uvcpp_http_response& resp) {
  const Config& cfg = ctx_->cfg();
  const FailureState* state = ctx_->state();
  const Stats& stats = ctx_->stats();
  std::ostringstream os;
  os << "{\"ok\":true,\"proxy\":\"mysql-dual-proxy\",\"online\":true";
  os << ",\"target_db\":" << json_quote(cfg.target_db);
  os << ",\"config_file\":" << nullable(cfg.config_file);
  os << ",\"listen\":" << json_quote(cfg.listen_host + ":" +
                                     std::to_string(cfg.listen_port));
  os << ",\"dashboard\":" << json_quote("http://" + cfg.web_host + ":" +
                                        std::to_string(cfg.web_port));
  os << ",\"primary\":" << json_quote(cfg.primary.user + "@" +
                                      cfg.primary.host + ":" +
                                      std::to_string(cfg.primary.port) +
                                      " db=" + cfg.primary.db);
  os << ",\"mirror\":" << json_quote(cfg.mirror.user + "@" +
                                     cfg.mirror.host + ":" +
                                     std::to_string(cfg.mirror.port) +
                                     " db=" + cfg.mirror.db);
  os << ",\"log_file\":" << json_quote(cfg.log_file);
  os << ",\"state_file\":" << json_quote(cfg.state_file);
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
  send_json(resp, os.str());
}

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
  send_json(resp, os.str());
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
  send_json(resp, os.str());
}

void Dashboard::route_pause(uvcpp::uvcpp_http_request&,
                            uvcpp::uvcpp_http_response& resp) {
  ctx_->set_mirror_enabled(false);
  send_json(resp, "{\"ok\":true,\"message\":\"Wodenbase 对比已暂停；所有 SQL 只走 MySQL\"}");
}

void Dashboard::route_resume(uvcpp::uvcpp_http_request&,
                             uvcpp::uvcpp_http_response& resp) {
  std::string err;
  if (!ctx_->resume_mirror(&err)) {
    send_json(resp, "{\"ok\":false,\"error\":" + json_quote(err) + "}");
    return;
  }
  send_json(resp, "{\"ok\":true,\"message\":\"已清空错误状态，Wodenbase 对比已启动\"}");
}

void Dashboard::route_mismatch_continue(uvcpp::uvcpp_http_request&,
                                        uvcpp::uvcpp_http_response& resp) {
  std::string err;
  if (!ctx_->resume_mirror(&err)) {
    send_json(resp, "{\"ok\":false,\"error\":" + json_quote(err) + "}");
    return;
  }
  ctx_->set_stop_on_mismatch(false);
  send_json(resp, "{\"ok\":true,\"message\":\"已切换为差异继续采集：不再自动锁定，差异仍会记录\"}");
}

void Dashboard::route_mismatch_stop(uvcpp::uvcpp_http_request&,
                                    uvcpp::uvcpp_http_response& resp) {
  ctx_->set_stop_on_mismatch(true);
  send_json(resp, "{\"ok\":true,\"message\":\"已恢复：发现差异自动锁定 Wodenbase\"}");
}

void Dashboard::route_mirror_test(uvcpp::uvcpp_http_request&,
                                  uvcpp::uvcpp_http_response& resp) {
  const Config& cfg = ctx_->cfg();
  UpstreamConnection conn;
  std::string err;
  if (!conn.connect(cfg.mirror, cfg, &err)) {
    send_json(resp, "{\"ok\":false,\"error\":" + json_quote(err) + "}");
    return;
  }
  QueryResult result = conn.run_query("SELECT 1", "", nullptr);
  if (!result.ok) {
    std::ostringstream os;
    os << "{\"ok\":false,\"error_code\":" << result.error_code
       << ",\"error\":" << json_quote(result.error_message) << "}";
    send_json(resp, os.str());
    return;
  }
  send_json(resp, "{\"ok\":true,\"message\":\"Wodenbase 连接正常\"}");
}

}  // namespace mdp
