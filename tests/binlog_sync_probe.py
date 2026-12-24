#!/usr/bin/env python3
"""Live probe for binlog_test replication monitoring/control/logs.

Assumes local instances:
  Wodenbase 1.1.4 with WB_LOG_BIN=ON  127.0.0.1:18800 root/viewtest123,
                                      replication user repl/replpass
  MySQL 8.0.46 GTID replica           127.0.0.1:13398 root/(empty)
  MySQL 8.0.46 non-GTID instance      127.0.0.1:13399 root/(empty)
  Wodenbase 1.1.4 without binlog      127.0.0.1:18799 root/viewtest123

Uses dedicated databases (binlog_sync_probe / binlog_ignore_probe) and cleans
them up. 13398's replication channel may be reconfigured; at the end it is
left pointing at 18800 and running (or as close as the last test left it).
"""

import argparse
import json
import os
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import time
import urllib.parse

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from integration_test import Proxy, wait_port  # noqa: E402

W_PORT = 18800
W_USER = "root"
W_PASS = "viewtest123"
M_GTID = 13398
M_OFF = 13399
W_NOBIN = 18799
DB = "binlog_sync_probe"
DB2 = "binlog_ignore_probe"

CHECKS = 0
FAILS = []


def check(cond, msg):
    global CHECKS
    CHECKS += 1
    if cond:
        print("PASS:", msg)
    else:
        print("FAIL:", msg)
        FAILS.append(msg)
    return bool(cond)


def mysql(port, password, sql, db=None, timeout=60):
    env = os.environ.copy()
    if password:
        env["MYSQL_PWD"] = password
    else:
        env.pop("MYSQL_PWD", None)
    cmd = ["mysql", "-h127.0.0.1", "-P", str(port), "-uroot", "-N", "-B",
           "-e", sql]
    if db:
        cmd.append(db)
    r = subprocess.run(cmd, env=env, capture_output=True, text=True,
                       timeout=timeout)
    if r.returncode != 0:
        raise RuntimeError("mysql :%d failed: %s" % (port, r.stderr.strip()))
    return [line.split("\t") for line in r.stdout.splitlines()]


def base_env(mode="binlog_test", mirror_port=M_GTID, primary_port=W_PORT,
             mirror_password=""):
    return {
        "PROXY_MODE": mode,
        "PROXY_ENABLED": "1",
        "PROXY_TARGET_DB": DB,
        "PROXY_PRIMARY_HOST": "127.0.0.1",
        "PROXY_PRIMARY_PORT": str(primary_port),
        "PROXY_PRIMARY_USER": W_USER,
        "PROXY_PRIMARY_PASSWORD": W_PASS,
        "PROXY_PRIMARY_DB": DB,
        "PROXY_PRIMARY_ENGINE": "wodenbase",
        "PROXY_MIRROR_HOST": "127.0.0.1",
        "PROXY_MIRROR_PORT": str(mirror_port),
        "PROXY_MIRROR_USER": "root",
        "PROXY_MIRROR_PASSWORD": mirror_password,
        "PROXY_MIRROR_DB": DB,
        "PROXY_REPLICA_ENGINE": "mysql",
        "PROXY_BINLOG_SOURCE_USER": "repl",
        "PROXY_BINLOG_SOURCE_PASSWORD": "replpass",
        "PROXY_BINLOG_SOURCE_LOG_FILE": "wodenbase-bin.000001",
        "PROXY_BINLOG_SOURCE_LOG_POS": "4",
        "PROXY_BINLOG_MONITOR_INTERVAL_MS": "600",
        "PROXY_BINLOG_DELAY_ALERT_S": "10",
    }


def start_proxy(binary, data_dir, env, setup=True):
    p = Proxy(binary, data_dir, env=env)
    if not p.start() or not wait_port(p.port):
        return p, None
    if setup:
        st, _, body = p.setup()
        if st != 200 and st != 409:
            print("setup failed", st, body[:200])
            return p, None
    st, headers, _ = p.login()
    if st != 200:
        print("login failed", st)
        return p, None
    return p, p.cookie_from(headers)


def get_json(p, path, cookie):
    st, _, body = p.http("GET", path, cookie=cookie)
    try:
        return st, json.loads(body)
    except Exception:
        return st, {"raw": body.decode("utf-8", "replace")}


def post_json(p, path, cookie, body=None, headers=None):
    st, _, raw = p.http("POST", path, body if body is not None else {},
                        headers=headers, cookie=cookie)
    try:
        return st, json.loads(raw)
    except Exception:
        return st, {"raw": raw.decode("utf-8", "replace")}


def wait_until(fn, timeout=10.0, interval=0.2):
    deadline = time.time() + timeout
    last = None
    while time.time() < deadline:
        last = fn()
        if last:
            return last
        time.sleep(interval)
    return last


def recreate_db(db):
    try:
        mysql(M_GTID, "", "STOP REPLICA; RESET REPLICA ALL;")
    except Exception:
        pass
    for port, pw in ((M_GTID, ""), (W_PORT, W_PASS)):
        mysql(port, pw, "DROP DATABASE IF EXISTS %s;" % db)
    for port, pw in ((M_GTID, ""), (W_PORT, W_PASS)):
        mysql(port, pw, "CREATE DATABASE %s;" % db)
    for port, pw in ((M_GTID, ""), (W_PORT, W_PASS)):
        mysql(port, pw, "CREATE TABLE t (id INT PRIMARY KEY, v VARCHAR(64))",
              db)


def drop_db(db):
    for port, pw in ((M_GTID, ""), (W_PORT, W_PASS)):
        try:
            mysql(port, pw, "DROP DATABASE IF EXISTS %s;" % db)
        except Exception as e:  # noqa: BLE001
            print("cleanup drop error :%d %s" % (port, e))


def configure(p, cookie, user="repl", password="replpass", start=True):
    st, fp = post_json(p, "/api/binlog/fetch_primary", cookie)
    if not fp.get("ok"):
        return fp, fp
    body = {"user": user, "log_file": fp["file"],
            "log_pos": fp["position"], "start": start}
    if password is not None:
        body["password"] = password
    st, r = post_json(p, "/api/binlog/config", cookie, body)
    return fp, r


def create_conflict(p, cookie, mid, db, timeout=10):
    """Insert conflict row on replica, same id on primary, wait for 1062."""
    mysql(M_GTID, "", "INSERT INTO t VALUES (%d, 'replica_%d')" % (mid, mid),
          db)
    mysql(W_PORT, W_PASS, "INSERT INTO t VALUES (%d, 'primary_%d')" % (mid, mid),
          db)
    def found():
        _, d = get_json(p, "/api/binlog/status", cookie)
        return d if d.get("last_sql_errno") == 1062 else None
    return wait_until(found, timeout=timeout)


def test_console_and_validation(binary, tmp):
    print("\n== 1. console DOM, auth/origin, config validation ==")
    env = base_env()
    p, ck = start_proxy(binary, os.path.join(tmp, "console"), env)
    check(p.proc is not None and ck is not None, "proxy starts and login works")
    if ck is None:
        return
    try:
        st, _, html = p.http("GET", "/", cookie=ck)
        text = html.decode("utf-8", "replace")
        for needle in ['data-page="binlog"', 'id="page-binlog"',
                       "Binlog 同步", "同步日志", "跳过错误", "忽略相同错误",
                       "取消忽略", "从主库获取 binlog 点位",
                       "保存并应用同步配置", "开始/继续同步", "停止同步",
                       "binlogSourcePassword", "binlogLogRange",
                       "binlogLogLevel", "binlogLogKind", "binlogLogThread",
                       "binlogLogErrno", "binlogLogQ", "导出 CSV",
                       "binlogLogsExport"]:
            check(needle in text, "console HTML contains %r" % needle)

        st, _, _ = p.http("GET", "/api/binlog/status")
        check(st == 401, "GET /api/binlog/status requires session")
        st, _, _ = p.http("GET", "/api/binlog/logs?range=all")
        check(st == 401, "GET /api/binlog/logs requires session")
        for path, body in (("/api/binlog/start", {}),
                           ("/api/binlog/stop", {}),
                           ("/api/binlog/skip_error", {}),
                           ("/api/binlog/ignore_same_error", {}),
                           ("/api/binlog/clear_ignore", {}),
                           ("/api/binlog/fetch_primary", {}),
                           ("/api/binlog/config",
                            {"user": "repl", "log_file": "x", "log_pos": 4})):
            st, _, _ = p.http("POST", path, body)
            check(st == 401, "POST %s requires session" % path)
        for path, body in (("/api/binlog/stop", {}),
                           ("/api/binlog/skip_error", {}),
                           ("/api/binlog/config",
                            {"user": "repl", "log_file": "x", "log_pos": 4})):
            st, _, _ = p.http("POST", path, body,
                              headers={"Origin": "http://evil.example"},
                              cookie=ck)
            check(st == 403, "cross-origin POST %s rejected" % path)
        st, _, _ = p.http("PUT", "/api/binlog/config",
                          {"user": "repl", "log_file": "x", "log_pos": 4},
                          headers={"Origin": "http://evil.example"},
                          cookie=ck)
        check(st == 403, "cross-origin PUT /api/binlog/config rejected")

        # Config validation returns HTTP 200 + ok=false with clear errors.
        cases = [
            ({"user": "", "log_file": "x", "log_pos": 4}, "同步用户不能为空"),
            ({"user": "repl", "log_file": "", "log_pos": 4},
             "binlog 文件名称不能为空"),
            ({"user": "repl", "log_file": "../bad", "log_pos": 4},
             "只能包含字母"),
            ({"user": "repl", "log_file": "ok.000001", "log_pos": 2},
             "大于等于 4"),
        ]
        for body, needle in cases:
            st, r = post_json(p, "/api/binlog/config", ck, body)
            check(st == 200 and r.get("ok") is False and
                  needle in (r.get("error") or ""),
                  "config validation rejects %r (%s)" % (body, r.get("error")))

        st, cfg = get_json(p, "/api/config", ck)
        f = cfg.get("fields", {})
        check(st == 200 and f.get("binlog_source_password", {}).get("value")
              == "********", "GET /api/config masks binlog source password")
        check("replpass" not in json.dumps(cfg),
              "GET /api/config never returns binlog plaintext password")
        check("binlog_source_log_file" in f and
              "binlog_monitor_interval_ms" in f,
              "GET /api/config exposes binlog fields")
        st, status = get_json(p, "/api/status", ck)
        bs = status.get("binlog_sync") or {}
        check(st == 200 and bs.get("enabled") is True and
              bs.get("mode") == "binlog_test",
              "GET /api/status embeds binlog_sync snapshot")
        check(bs.get("primary_binlog_file") == "wodenbase-bin.000001" and
              int(bs.get("primary_binlog_pos") or 0) > 0,
              "monitor reports primary binlog file/position")
        check("replpass" not in json.dumps(status),
              "GET /api/status snapshot never contains password")
        # Logs parameter validation.
        for q, needle in (("range=bogus", "range"),
                          ("level=bogus", "level"),
                          ("kind=bogus", "kind"),
                          ("thread=bogus", "thread"),
                          ("errno=abc", "errno"),
                          ("page=0", "page"),
                          ("page_size=0", "page_size")):
            st, r = get_json(p, "/api/binlog/logs?" + q, ck)
            check(st == 400 and r.get("ok") is False,
                  "bad log filter %s rejected with 400" % q)
        st, fp = post_json(p, "/api/binlog/fetch_primary", ck)
        check(st == 200 and fp.get("ok") is True and
              fp.get("file") == "wodenbase-bin.000001" and
              fp.get("position", 0) > 0 and fp.get("statement"),
              "fetch_primary returns file/position/statement")
    finally:
        p.stop()


def test_replication_and_controls(binary, tmp):
    print("\n== 2. real replication, monitor status, stop/start, config apply ==")
    recreate_db(DB)
    env = base_env()
    data_dir = os.path.join(tmp, "main")
    p, ck = start_proxy(binary, data_dir, env)
    check(p.proc is not None and ck is not None, "main proxy starts")
    if ck is None:
        return
    try:
        fp, r = configure(p, ck)
        check(r.get("ok") is True and r.get("saved") is True,
              "apply config via fetch_primary + /api/binlog/config (%s)" %
              r.get("error"))
        # Status healthy.
        def healthy():
            _, d = get_json(p, "/api/binlog/status", ck)
            return d if (not d.get("alert") and d.get("io_running") == "Yes"
                         and d.get("sql_running") == "Yes") else None
        d = wait_until(healthy, 6.0)
        check(d is not None, "monitor reports healthy IO/SQL Yes after config")
        if d:
            check(d.get("primary_ok") is True and
                  d.get("replica_ok") is True and
                  d.get("primary_binlog_file") == "wodenbase-bin.000001" and
                  d.get("delay_seconds") is not None and
                  int(d.get("delay_seconds")) <= 2,
                  "status has primary/replica ok, binlog file, low delay")
            check(d.get("source_log_file") == "wodenbase-bin.000001" and
                  int(d.get("exec_source_log_pos") or 0) > 0 and
                  d.get("log_gap_bytes") is not None,
                  "status has replica read/exec positions and log gap")
        # Real row replication.
        mysql(W_PORT, W_PASS, "INSERT INTO t VALUES (1, 'one')", DB)
        rows = wait_until(
            lambda: mysql(M_GTID, "", "SELECT id,v FROM t ORDER BY id", DB)
            if mysql(M_GTID, "", "SELECT COUNT(*) FROM t", DB)[0][0] == "1"
            else None, 8.0)
        check(rows == [["1", "one"]], "Wodenbase row replicates to MySQL 8")
        # /api/status embeds live snapshot.
        _, status = get_json(p, "/api/status", ck)
        check((status.get("binlog_sync") or {}).get("sql_running") == "Yes",
              "/api/status live binlog_sync shows sql_running=Yes")

        # Stop -> manual_stop, not failure alert; no auto-resume; start resumes.
        st, sr = post_json(p, "/api/binlog/stop", ck)
        check(st == 200 and sr.get("ok") is True and
              (sr.get("snapshot") or {}).get("manual_stop") is True,
              "stop API sets manual_stop")
        time.sleep(1.4)
        _, d = get_json(p, "/api/binlog/status", ck)
        check(d.get("manual_stop") is True and d.get("alert") is False and
              d.get("io_running") == "No" and d.get("sql_running") == "No",
              "manual stop shows stopped state without failure alert")
        st, sr = post_json(p, "/api/binlog/start", ck)
        check(st == 200 and sr.get("ok") is True and
              (sr.get("snapshot") or {}).get("manual_stop") is False,
              "start API clears manual_stop")
        d = wait_until(healthy, 5.0)
        check(d is not None, "replication threads resume after start")

        # Wrong replication password -> ok=false, saved=true, exact IO error,
        # alert, no password leak; restore.
        st, r = post_json(p, "/api/binlog/config", ck,
                          {"user": "repl", "password": "WRONG-SECRET-77",
                           "log_file": fp["file"], "log_pos": fp["position"],
                           "start": True})
        check(isinstance(r, dict) and r.get("ok") is False and
              r.get("saved") is True and "1045" in (r.get("error") or "") and
              "WRONG-SECRET-77" not in json.dumps(r),
              "wrong source password returns clear IO error, saved, no leak")
        def io_alert():
            _, d = get_json(p, "/api/binlog/status", ck)
            return d if d.get("alert") and d.get("last_io_errno") == 1045 else None
        d = wait_until(io_alert, 6.0)
        check(d is not None and
              "WRONG-SECRET-77" not in json.dumps(d),
              "monitor raises IO 1045 alert without leaking password")
        st, r = post_json(p, "/api/binlog/config", ck,
                          {"user": "repl", "password": "replpass",
                           "log_file": fp["file"], "log_pos": fp["position"],
                           "start": True})
        check(r.get("ok") is True, "correct password config restores replication")
        d = wait_until(healthy, 6.0)
        check(d is not None, "replication healthy after restore")
        st, logs = get_json(p, "/api/binlog/logs?range=all&kind=connection", ck)
        check(logs.get("total", 0) >= 1 and
              any(x.get("thread") == "replica" or x.get("kind") == "connection"
                  for x in logs.get("records", [])),
              "connection failure logged")
    finally:
        p.stop()


def test_skip_and_ignore(binary, tmp):
    print("\n== 3. skip_error (1062 GTID) and ignore_same_error auto-skip ==")
    recreate_db(DB)
    env = base_env()
    p, ck = start_proxy(binary, os.path.join(tmp, "skip"), env)
    check(p.proc is not None and ck is not None, "skip proxy starts")
    if ck is None:
        return
    try:
        fp, r = configure(p, ck)
        check(r.get("ok") is True, "configure for skip test")
        d = wait_until(
            lambda: get_json(p, "/api/binlog/status", ck)[1]
            if get_json(p, "/api/binlog/status", ck)[1].get("sql_running")
            == "Yes" else None, 6.0)
        check(d is not None, "replication running before error test")

        # skip_error on healthy returns exact message.
        st, sr = post_json(p, "/api/binlog/skip_error", ck, {"count": 1})
        check(st == 200 and sr.get("ok") is False and
              "当前没有 SQL 复制错误可跳过" in (sr.get("error") or ""),
              "skip_error on healthy returns exact no-error message")

        d = create_conflict(p, ck, 2, DB)
        check(d is not None, "duplicate-key 1062 detected by monitor")
        if d:
            check("Duplicate entry" in (d.get("last_sql_error") or "") and
                  "Worker" in (d.get("worker_error") or "") and
                  "Duplicate entry" not in (d.get("coordinator_sql_error") or "")
                  or "See error log" in (d.get("coordinator_sql_error") or ""),
                  "worker error used instead of generic coordinator text")
            check(bool(d.get("failed_gtid")),
                  "failed GTID extracted (%s)" % d.get("failed_gtid"))
            check(any("1062" in x for x in (d.get("alert_reasons") or [])),
                  "alert reason includes 1062 and SQL thread")
        st, logs = get_json(
            p, "/api/binlog/logs?range=today&level=error&kind=replication&page_size=5",
            ck)
        check(logs.get("total", 0) >= 1 and
              any(x.get("errno") == 1062 and "Duplicate entry" in
                  (x.get("message") or "") + (x.get("detail_json") or "")
                  for x in logs.get("records", [])),
              "persistent log has error row with 1062 + exact Last_SQL_Error")

        st, sr = post_json(p, "/api/binlog/skip_error", ck, {"count": 1})
        check(st == 200 and sr.get("ok") is True and
              sr.get("method") == "gtid" and sr.get("gtid"),
              "skip_error injects empty GTID transaction (%s)" %
              (sr.get("message") or sr.get("error")))
        d = wait_until(
            lambda: get_json(p, "/api/binlog/status", ck)[1]
            if (not get_json(p, "/api/binlog/status", ck)[1].get("alert")
                and get_json(p, "/api/binlog/status", ck)[1].get("sql_running")
                == "Yes") else None, 6.0)
        check(d is not None and d.get("last_sql_errno") == 0,
              "SQL thread resumes and alert clears after skip")
        mysql(W_PORT, W_PASS, "INSERT INTO t VALUES (3, 'three')", DB)
        rows = wait_until(
            lambda: mysql(M_GTID, "", "SELECT id FROM t WHERE id=3", DB)
            if mysql(M_GTID, "", "SELECT id FROM t WHERE id=3", DB) else None,
            8.0)
        check(rows == [["3"]], "replication continues with subsequent rows")
        st, logs = get_json(
            p, "/api/binlog/logs?range=all&kind=action&q=" +
            urllib.parse.quote("跳过"), ck)
        check(logs.get("total", 0) >= 1, "skip action logged")

        # ignore_same_error auto-skip: queue two duplicate-key errors.
        mysql(M_GTID, "", "INSERT INTO t VALUES (4, 'r4')", DB)
        mysql(M_GTID, "", "INSERT INTO t VALUES (5, 'r5')", DB)
        mysql(W_PORT, W_PASS, "INSERT INTO t VALUES (4, 'p4')", DB)
        mysql(W_PORT, W_PASS, "INSERT INTO t VALUES (5, 'p5')", DB)
        d = create_conflict_or_wait(p, ck, 4, 5, DB)
        check(d is not None and d.get("last_sql_errno") == 1062,
              "first repeated 1062 error detected")
        st, ir = post_json(p, "/api/binlog/ignore_same_error", ck, {})
        check(st == 200 and ir.get("ok") is True and
              (ir.get("ignored") or {}).get("signature") and
              (ir.get("ignored") or {}).get("errno") == 1062,
              "ignore_same_error captures normalized SQL error signature")
        def auto_done():
            _, d = get_json(p, "/api/binlog/status", ck)
            return d if (d.get("auto_skipped_count", 0) >= 2 and
                         d.get("sql_running") == "Yes" and
                         not d.get("alert")) else None
        d = wait_until(auto_done, 12.0, 0.25)
        check(d is not None and d.get("auto_skipped_count", 0) >= 2,
              "auto-skip cleared repeated 1062 errors (count=%s)" %
              (d.get("auto_skipped_count") if d else None))
        mysql(W_PORT, W_PASS, "INSERT INTO t VALUES (6, 'six')", DB)
        rows = wait_until(
            lambda: mysql(M_GTID, "", "SELECT id FROM t WHERE id=6", DB)
            if mysql(M_GTID, "", "SELECT id FROM t WHERE id=6", DB) else None,
            8.0)
        check(rows == [["6"]], "replication continues after auto-skip")
        st, cr = post_json(p, "/api/binlog/clear_ignore", ck, {})
        check(cr.get("ok") is True, "clear_ignore resets rule")
        _, d = get_json(p, "/api/binlog/status", ck)
        check(d.get("ignored") is None and d.get("auto_skipped_count") == 0 and
              d.get("auto_skip_paused") is False,
              "status shows cleared ignore rule/counters")
        st, logs = get_json(
            p, "/api/binlog/logs?range=all&kind=action&q=" +
            urllib.parse.quote("自动跳过"), ck)
        check(logs.get("total", 0) >= 2, "auto-skip actions logged")
        st, logs = get_json(
            p, "/api/binlog/logs?range=all&kind=action&q=" +
            urllib.parse.quote("忽略"), ck)
        check(logs.get("total", 0) >= 1, "ignore action logged")

        # Cap/pause: queue 21 conflicts so 20 auto-skips happen then pause.
        print("  (cap/pause live check: queueing 21 duplicate rows)")
        ids = list(range(10, 31))
        for i in ids:
            mysql(M_GTID, "", "INSERT INTO t VALUES (%d,'r%d')" % (i, i), DB)
        for i in ids:
            mysql(W_PORT, W_PASS, "INSERT INTO t VALUES (%d,'p%d')" % (i, i), DB)
        d = wait_until(
            lambda: get_json(p, "/api/binlog/status", ck)[1]
            if get_json(p, "/api/binlog/status", ck)[1].get("last_sql_errno")
            == 1062 else None, 8.0)
        check(d is not None, "queued repeated conflicts detected")
        st, ir = post_json(p, "/api/binlog/ignore_same_error", ck, {})
        check(ir.get("ok") is True, "ignore_same_error enabled for cap test")
        def paused():
            _, d = get_json(p, "/api/binlog/status", ck)
            return d if d.get("auto_skip_paused") is True else None
        d = wait_until(paused, 45.0, 0.3)
        # 20 skips * 600ms + overhead -> allow 30s.
        check(d is not None and d.get("auto_skip_consecutive", 0) >= 20 and
              "相同错误已自动跳过" in (d.get("auto_skip_pause_reason") or "") and
              "已暂停自动跳过，请人工处理" in (d.get("auto_skip_pause_reason") or ""),
              "auto-skip cap pauses at 20 and raises alert (%s)" %
              (None if d is None else str(
                  (d.get("auto_skip_consecutive"),
                   d.get("auto_skip_pause_reason")))))
        st, logs = get_json(p, "/api/binlog/logs?range=today&kind=alert&page_size=20",
                            ck)
        check(logs.get("total", 0) >= 1 and
              any("已暂停自动跳过" in (x.get("message") or "")
                  for x in logs.get("records", [])),
              "cap/pause alert logged")
        post_json(p, "/api/binlog/clear_ignore", ck, {})
    finally:
        p.stop()


def create_conflict_or_wait(p, cookie, first_id, second_id, db):
    """Wait for a 1062 error after rows were already created on both sides."""
    def found():
        _, d = get_json(p, "/api/binlog/status", cookie)
        return d if d.get("last_sql_errno") == 1062 else None
    return wait_until(found, timeout=10.0)


def test_off_and_nologbin(binary, tmp):
    print("\n== 4. gtid_mode=OFF rejection and primary without binlog ==")
    env = base_env(mirror_port=M_OFF)
    p, ck = start_proxy(binary, os.path.join(tmp, "gtidoff"), env)
    check(p.proc is not None and ck is not None, "gtid-mode-off proxy starts")
    if ck is not None:
        try:
            d = wait_until(
                lambda: get_json(p, "/api/binlog/status", ck)[1]
                if get_json(p, "/api/binlog/status", ck)[1].get("has_scan")
                else None, 5.0)
            check(d is not None and d.get("alert") is True and
                  d.get("gtid_mode") == "OFF",
                  "monitor reports gtid_mode OFF and alert")
            st, r = post_json(p, "/api/binlog/config", ck,
                              {"user": "repl", "password": "replpass",
                               "log_file": "wodenbase-bin.000001",
                               "log_pos": 4, "start": True})
            check(st == 200 and r.get("ok") is False and
                  r.get("saved") is False and
                  "gtid_mode=ON" in (r.get("error") or "") and
                  "enforce_gtid_consistency" in (r.get("error") or ""),
                  "config on gtid_mode=OFF returns actionable error and is not saved")
        finally:
            p.stop()

    env2 = base_env(primary_port=W_NOBIN)
    p2, ck2 = start_proxy(binary, os.path.join(tmp, "nologbin"), env2)
    check(p2.proc is not None and ck2 is not None, "no-binlog primary proxy starts")
    if ck2 is not None:
        try:
            d = wait_until(
                lambda: get_json(p2, "/api/binlog/status", ck2)[1]
                if get_json(p2, "/api/binlog/status", ck2)[1].get("has_scan")
                else None, 5.0)
            check(d is not None and d.get("alert") is True and
                  d.get("primary_ok") is False and
                  "主库未开启 binlog/无法获取 binlog 位点" in
                  (d.get("primary_error") or ""),
                  "primary with log_bin OFF gives clear binlog reason")
            st, fp = post_json(p2, "/api/binlog/fetch_primary", ck2)
            check(st == 200 and fp.get("ok") is False and
                  "主库未开启 binlog" in (fp.get("error") or ""),
                  "fetch_primary surfaces clear no-binlog error")
        finally:
            p2.stop()


def test_logs_and_persistence(binary, tmp):
    print("\n== 5. persistent binlog logs: filters, pagination, CSV, restart ==")
    recreate_db(DB)
    env = base_env()
    data_dir = os.path.join(tmp, "logs")
    p, ck = start_proxy(binary, data_dir, env)
    check(p.proc is not None and ck is not None, "logs proxy starts")
    if ck is None:
        return
    try:
        fp, r = configure(p, ck)
        check(r.get("ok") is True, "configure for logs test")
        d = create_conflict(p, ck, 7, DB)
        check(d is not None, "1062 for logs test")
        post_json(p, "/api/binlog/skip_error", ck, {"count": 1})
        time.sleep(0.8)

        st, allp = get_json(p, "/api/binlog/logs?range=all&page_size=5&page=1", ck)
        check(st == 200 and allp.get("total", 0) >= 5 and
              len(allp.get("records", [])) == 5 and
              allp.get("page") == 1 and allp.get("page_size") == 5 and
              isinstance(allp.get("filters"), dict),
              "logs API pagination metadata/records")
        recs = allp.get("records", [])
        desc = all(r.get("ts", "") >= recs[i + 1].get("ts", "")
                   for i, r in enumerate(recs[:-1]))
        check(desc, "logs are newest-first")
        for key in ("id", "ts", "level", "kind", "thread", "errno",
                    "message", "detail_json", "detail", "binlog_file",
                    "binlog_pos", "source_log_file", "source_log_pos",
                    "exec_log_pos", "delay_seconds"):
            check(key in recs[0], "log record has field %s" % key)
        st, p2 = get_json(p, "/api/binlog/logs?range=all&page_size=5&page=2", ck)
        check(p2.get("page") == 2 and len(p2.get("records", [])) >= 1 and
              p2["records"][0]["id"] != recs[0]["id"],
              "logs page 2 returns next page")
        st, errs = get_json(
            p, "/api/binlog/logs?range=today&level=error&thread=sql&errno=1062&kind=replication",
            ck)
        check(errs.get("total", 0) >= 1 and
              all(x.get("errno") == 1062 and x.get("thread") == "sql"
                  for x in errs.get("records", [])) and
              any("Duplicate entry" in (x.get("message") or "")
                  for x in errs.get("records", [])),
              "logs level/kind/thread/errno filters narrow to 1062 SQL errors")
        st, qlogs = get_json(
            p, "/api/binlog/logs?range=all&q=" +
            urllib.parse.quote("wodenbase-bin"), ck)
        check(qlogs.get("total", 0) >= 1, "logs keyword filter matches positions")
        st, acts = get_json(p, "/api/binlog/logs?range=all&kind=action&thread=control",
                            ck)
        check(acts.get("total", 0) >= 1, "action/control logs filter")
        for rng in ("today", "24h", "7d", "30d", "365d", "all"):
            st, rr = get_json(p, "/api/binlog/logs?range=" + rng, ck)
            check(st == 200 and rr.get("ok") is True,
                  "logs range=%s accepted" % rng)
        st, _, csv = p.http("GET", "/api/binlog/logs/export.csv?range=all&errno=1062",
                            cookie=ck)
        ctext = csv.decode("utf-8", "replace")
        check(st == 200 and ctext.startswith("id,ts,level,kind,thread,errno,")
              and "1062" in ctext, "logs CSV export with filters")
        check("replpass" not in ctext, "logs CSV never contains password")
        # Inspect SQLite directly and verify persistence after restart.
        db_path = os.path.join(data_dir, "binlog-logs.sqlite3")
        check(os.path.exists(db_path), "binlog-logs.sqlite3 created in data_dir")
        con = sqlite3.connect(db_path)
        cols = [r[1] for r in con.execute("PRAGMA table_info(binlog_logs)")]
        idx = [r[1] for r in con.execute("PRAGMA index_list(binlog_logs)")]
        rows_count = con.execute("SELECT COUNT(*) FROM binlog_logs").fetchone()[0]
        blob = "\n".join(str(r) for r in con.execute("SELECT * FROM binlog_logs"))
        con.close()
        check(all(c in cols for c in (
            "id", "ts", "level", "kind", "thread", "errno", "message",
            "detail_json", "binlog_file", "binlog_pos", "source_log_file",
            "source_log_pos", "exec_log_pos", "delay_seconds")),
            "binlog_logs schema has all required columns")
        check(any("ts" in i for i in idx) and any("level" in i for i in idx)
              and any("kind" in i for i in idx) and
              any("errno" in i for i in idx),
              "binlog_logs indexes cover ts/level/kind/errno")
        check(rows_count >= 5, "binlog_logs received scan/action/failure rows")
        check("replpass" not in blob, "no password stored in any binlog log row")
        check("Duplicate entry" in blob, "failure detail stored with exact error")
    finally:
        p.stop()

    # Restart with the same data directory: logs must survive.
    p2, ck2 = start_proxy(binary, data_dir, env, setup=False)
    check(p2.proc is not None and ck2 is not None, "proxy restarts on same data_dir")
    if ck2 is not None:
        try:
            st, rr = get_json(p2, "/api/binlog/logs?range=all&page_size=100", ck2)
            check(st == 200 and rr.get("total", 0) >= 5 and
                  "replpass" not in json.dumps(rr),
                  "persistent binlog logs survive restart")
            st, stt = get_json(p2, "/api/binlog/status", ck2)
            check(stt.get("alert") is False and
                  stt.get("io_running") == "Yes",
                  "monitor resumes healthy after restart")
        finally:
            p2.stop()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default="/tmp/uvdbproxy-build/uvdbproxy")
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()
    tmp = tempfile.mkdtemp(prefix="uvdbproxy-binlog-sync-probe-", dir="/tmp")
    try:
        test_console_and_validation(args.binary, tmp)
        test_replication_and_controls(args.binary, tmp)
        test_skip_and_ignore(args.binary, tmp)
        test_off_and_nologbin(args.binary, tmp)
        test_logs_and_persistence(args.binary, tmp)
    finally:
        drop_db(DB)
        drop_db(DB2)
        if not args.keep:
            shutil.rmtree(tmp, ignore_errors=True)
    print("\n%d checks, %d failures" % (CHECKS, len(FAILS)))
    for f in FAILS:
        print("  - " + f)
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
