#!/usr/bin/env python3
"""Live probe for mode=binlog_test (Wodenbase primary + MySQL 8 replica).

Assumes local instances:
  Wodenbase 127.0.0.1:18799 root/viewtest123
  MySQL 8   127.0.0.1:13399 root/(empty)
Creates and drops the dedicated database `binlog_probe`.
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
from integration_test import MySQLConn, Proxy, wait_port  # noqa: E402

W_PORT = 18799
W_USER = "root"
W_PASS = "viewtest123"
M_PORT = 13399
M_USER = "root"
M_PASS = ""
DB = "binlog_probe"
READ_JOIN_MS = 10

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


def direct_mysql(port, password, sql, db=None, timeout=120):
    env = os.environ.copy()
    if password:
        env["MYSQL_PWD"] = password
    else:
        env.pop("MYSQL_PWD", None)
    cmd = ["mysql", "-h127.0.0.1", "-P", str(port), "-u" + W_USER,
           "-N", "-B", "-e", sql]
    if db:
        cmd.append(db)
    r = subprocess.run(cmd, env=env, capture_output=True, text=True,
                       timeout=timeout)
    if r.returncode != 0:
        raise RuntimeError("direct mysql :%d failed: %s" % (port, r.stderr))
    rows = []
    for line in r.stdout.splitlines():
        rows.append(line.split("\t"))
    return rows


def primary(sql):
    return direct_mysql(W_PORT, W_PASS, sql, DB)


def replica(sql):
    return direct_mysql(M_PORT, M_PASS, sql, DB)


def reset_db():
    direct_mysql(W_PORT, W_PASS,
                 "DROP DATABASE IF EXISTS %s; CREATE DATABASE %s;" % (DB, DB))
    direct_mysql(M_PORT, M_PASS,
                 "DROP DATABASE IF EXISTS %s; CREATE DATABASE %s;" % (DB, DB))


def drop_db():
    for port, pw in ((W_PORT, W_PASS), (M_PORT, M_PASS)):
        try:
            direct_mysql(port, pw, "DROP DATABASE IF EXISTS %s;" % DB)
        except Exception as e:  # noqa: BLE001
            print("cleanup drop error on :%d: %s" % (port, e))


def base_env(mode="binlog_test", proxy_enabled="1"):
    return {
        "PROXY_MODE": mode,
        "PROXY_ENABLED": proxy_enabled,
        "PROXY_TARGET_DB": DB,
        "PROXY_PRIMARY_HOST": "127.0.0.1",
        "PROXY_PRIMARY_PORT": str(W_PORT),
        "PROXY_PRIMARY_USER": W_USER,
        "PROXY_PRIMARY_PASSWORD": W_PASS,
        "PROXY_PRIMARY_DB": DB,
        "PROXY_PRIMARY_ENGINE": "mysql" if mode == "mirror_test" else "wodenbase",
        "PROXY_MIRROR_HOST": "127.0.0.1",
        "PROXY_MIRROR_PORT": str(M_PORT),
        "PROXY_MIRROR_USER": M_USER,
        "PROXY_MIRROR_PASSWORD": M_PASS,
        "PROXY_MIRROR_DB": DB,
        "PROXY_REPLICA_ENGINE": "mysql",
        "PROXY_READ_MODE": "replica",
        "PROXY_STOP_ON_READ_MISMATCH": "1",
        "PROXY_READ_JOIN_MS": str(READ_JOIN_MS),
    }


def start_proxy(binary, data_dir, env):
    p = Proxy(binary, data_dir, env=env)
    ok = p.start()
    if not ok:
        return p, False
    if not wait_port(p.port):
        return p, False
    st, _, body = p.setup()
    if st != 200:
        print("setup failed:", st, body[:200])
        return p, False
    return p, True


def login_cookie(p):
    st, headers, _ = p.login()
    if st != 200:
        raise RuntimeError("login failed: %d" % st)
    return p.cookie_from(headers)


def get_json(p, path, cookie):
    st, _, body = p.http("GET", path, cookie=cookie)
    return st, json.loads(body.decode("utf-8", "replace"))


def records(p, cookie, q=None):
    path = "/api/sql?range=all&limit=1000"
    if q:
        path += "&q=" + urllib.parse.quote(q)
    st, d = get_json(p, path, cookie)
    if st != 200:
        return []
    rs = d.get("records", [])
    rs.sort(key=lambda r: int(r.get("id") or 0))
    return rs


def wait_record(p, cookie, needle, pred=None, after_id=0, timeout=10.0):
    deadline = time.time() + timeout
    last = None
    while time.time() < deadline:
        for r in records(p, cookie, needle):
            if int(r.get("id") or 0) <= after_id:
                continue
            if needle not in (r.get("sql") or ""):
                continue
            last = r
            if pred is None or pred(r):
                return r
        time.sleep(0.1)
    return last


def max_record_id(p, cookie):
    rs = records(p, cookie)
    return max([int(r.get("id") or 0) for r in rs] + [0])


def pquery(conn, sql):
    return conn.query(sql)


def outbox_counts(data_dir):
    path = os.path.join(data_dir, "tx-outbox.sqlite3")
    if not os.path.exists(path):
        return 0, 0
    con = sqlite3.connect(path)
    try:
        counts = []
        for t in ("tx_outbox", "tx_outbox_stmts"):
            try:
                counts.append(con.execute("SELECT COUNT(*) FROM " + t).fetchone()[0])
            except sqlite3.Error:
                counts.append(0)
        return counts[0], counts[1]
    finally:
        con.close()


def test_dashboard_config(binary, tmp):
    print("\n== 1. config/dashboard accept binlog_test, reject invalid combos ==")
    env = base_env(mode="mirror_test", proxy_enabled="0")
    p = Proxy(binary, os.path.join(tmp, "cfg"), env=env)
    check(p.start() and wait_port(p.port), "config proxy starts (mirror_test)")
    if not p.proc:
        return
    try:
        p.setup()
        ck = login_cookie(p)
        st, body = get_json(p, "/api/config", ck)
        check(st == 200 and body["fields"]["mode"]["value"] == "mirror_test",
              "initial config reports mirror_test")
        st, _, rbody = p.http("PUT", "/api/config",
                              {"fields": {"mode": "binlog_test",
                                          "primary_engine": "wodenbase",
                                          "replica_engine": "mysql"}},
                              cookie=ck)
        check(st == 200 and json.loads(rbody).get("ok") is True,
              "dashboard PUT accepts mode=binlog_test + wodenbase/mysql (%d %s)" %
              (st, rbody[:160]))
        st, sbody = get_json(p, "/api/status", ck)
        check(sbody.get("mode") == "binlog_test" and
              sbody.get("primary_engine") == "wodenbase" and
              sbody.get("replica_engine") == "mysql" and
              sbody.get("effective_read_mode") == "primary" and
              sbody.get("failed") is False,
              "status reports binlog_test/wodenbase/mysql effective=primary")

        st, _, rbody = p.http("PUT", "/api/config",
                              {"fields": {"primary_engine": "mysql"}},
                              cookie=ck)
        check(st == 400 and "wodenbase" in rbody.decode("utf-8", "replace"),
              "dashboard rejects binlog_test with mysql primary (%d)" % st)
        st, _, rbody = p.http("PUT", "/api/config",
                              {"fields": {"replica_engine": "mariadb"}},
                              cookie=ck)
        check(st == 400 and "mysql" in rbody.decode("utf-8", "replace"),
              "dashboard rejects binlog_test with mariadb replica (%d)" % st)
        st, _, rbody = p.http("PUT", "/api/config",
                              {"fields": {"mode": "read_write_split"}},
                              cookie=ck)
        check(st == 400, "dashboard rejects unimplemented read_write_split (%d)" % st)
        st, _, rbody = p.http("PUT", "/api/config",
                              {"fields": {"mode": "failover"}},
                              cookie=ck)
        check(st == 400, "dashboard rejects unimplemented failover (%d)" % st)

        st, _, html = p.http("GET", "/", cookie=ck)
        text = html.decode("utf-8", "replace")
        check(st == 200 and
              "binlog_test" in text and
              "Wodenbase 主库 + MySQL 8 从库（binlog 同步；从库只读计时，全部以主库结果返回，不写从库）" in text and
              "options: ['mysql', 'wodenbase']" in text,
              "console HTML exposes binlog_test label and wodenbase primary_engine")
    finally:
        p.stop()


def test_runtime(binary, tmp):
    print("\n== 2-6. binlog_test runtime probe ==")
    reset_db()
    main_dir = os.path.join(tmp, "main")
    os.makedirs(main_dir, exist_ok=True)
    # Simulate a persisted failure latch from another mode; binlog_test must
    # ignore it and report failed=false.
    with open(os.path.join(main_dir, "proxy-state.json"), "w") as f:
        f.write('{"failed":true,"proxy":"uvdbproxy 0.2.45",'
                '"stopped_at":"2026-01-01T00:00:00Z","reason":"write_failed",'
                '"last_sql":"UPDATE legacy","mysql_binlog":null,'
                '"wodenbase_binlog":null}\n')
    env = base_env()
    p, ok = start_proxy(binary, main_dir, env)
    check(ok, "binlog_test proxy starts with valid Wodenbase/MySQL topology")
    if not ok:
        print(p.output())
        return
    try:
        ck = login_cookie(p)
        st, status = get_json(p, "/api/status", ck)
        check(status.get("mode") == "binlog_test" and
              status.get("primary_engine") == "wodenbase" and
              status.get("replica_engine") == "mysql" and
              status.get("read_mode") == "replica" and
              status.get("effective_read_mode") == "primary" and
              status.get("failed") is False and
              status.get("replica_locked") is False and
              status.get("mirror_enabled") is True and
              status.get("stop_on_mismatch") is True,
              "status: mode/engines/read_mode=replica ignored, effective=primary, "
              "failed=false despite persisted latch (%s)" %
              json.dumps({k: status.get(k) for k in (
                  "mode", "primary_engine", "replica_engine", "read_mode",
                  "effective_read_mode", "failed", "replica_locked",
                  "mirror_enabled", "stop_on_mismatch")}))
        # Raw self-check ledger; persisted latch ignored even though file exists.
        check(os.path.exists(os.path.join(main_dir, "proxy-state.json")),
              "persisted failure state file exists while routing continues")

        # ---------------- 2. writes primary only ----------------
        print("\n-- 2. writes never reach replica --")
        conn = MySQLConn(p.port, "app", "proxypass1")
        wsqls = [
            "CREATE TABLE bt_write (id INT PRIMARY KEY, v VARCHAR(64))",
            "INSERT INTO bt_write VALUES (1,'one')",
            "UPDATE bt_write SET v='two' WHERE id=1",
            "ALTER TABLE bt_write ADD COLUMN extra INT DEFAULT 0",
            "DELETE FROM bt_write WHERE id=1",
        ]
        for sql in wsqls:
            ok, res = pquery(conn, sql)
            check(ok, "write via proxy succeeds: %s (%s)" % (sql, res))
        conn.close()
        prows = primary("SHOW TABLES LIKE 'bt_write'")
        mrows = replica("SHOW TABLES LIKE 'bt_write'")
        check(len(prows) == 1, "primary has bt_write table")
        check(len(mrows) == 0, "replica has no bt_write table (writes/DDL absent)")
        pcols = primary("SHOW COLUMNS FROM bt_write LIKE 'extra'")
        check(len(pcols) == 1, "primary received ALTER TABLE column")
        prow = primary("SELECT COUNT(*) FROM bt_write")
        check(prow == [["0"]], "primary reflects INSERT/UPDATE/DELETE (%s)" % prow)
        for sql in wsqls:
            r = wait_record(p, ck, sql,
                            lambda x: x.get("status") == "success")
            check(r is not None and r.get("status") == "success" and
                  r.get("served_by") == "primary" and
                  r.get("read_mode") == "primary" and
                  int(r.get("replica_ms") or 0) == 0 and
                  int(r.get("mysql_ms") or 0) >= 0 and
                  "binlog_test 模式不写从库" in (r.get("error") or ""),
                  "write record success/primary/replica_ms=0/binlog note: %s -> %s" %
                  (sql, None if r is None else {k: r.get(k) for k in (
                      "status", "mysql_ms", "replica_ms", "served_by",
                      "read_mode", "error")}))

        # ---------------- 3. divergent reads ----------------
        print("\n-- 3. divergent reads return primary, record both timings, no compare/latch --")
        ok, _ = pquery(MySQLConn(p.port, "app", "proxypass1"),
                       "CREATE TABLE bt_read (id INT PRIMARY KEY, v VARCHAR(64))")
        check(ok, "create bt_read on primary via proxy")
        c = MySQLConn(p.port, "app", "proxypass1")
        pquery(c, "INSERT INTO bt_read VALUES (1,'from_wodenbase')")
        c.close()
        replica("CREATE TABLE bt_read (id INT PRIMARY KEY, v VARCHAR(64))")
        replica("INSERT INTO bt_read VALUES (1,'from_mysql')")

        before_sel = replica("SHOW GLOBAL STATUS LIKE 'Com_select'")[0][1]
        rid0 = max_record_id(p, ck)
        read_conn = MySQLConn(p.port, "app", "proxypass1")
        ok, rows = pquery(read_conn, "SELECT v FROM bt_read WHERE id=1")
        check(ok and rows == [["from_wodenbase"]],
              "divergent SELECT returns primary value from_wodenbase (%s)" % (rows,))
        r = wait_record(p, ck, "SELECT v FROM bt_read WHERE id=1",
                        lambda x: x.get("status") == "success" and
                        not (x.get("error") or ""), after_id=rid0)
        check(r is not None and r.get("status") == "success" and
              r.get("served_by") == "primary" and
              r.get("read_mode") == "primary" and
              r.get("replica_engine") == "mysql" and
              int(r.get("mysql_ms") or 0) >= 0 and
              "replica_ms" in r and r.get("replica_ms") is not None and
              int(r.get("replica_ms")) >= 0 and
              not (r.get("error") or ""),
              "divergent read record: success/primary/read_mode=primary/no error (%s)" %
              (None if r is None else {k: r.get(k) for k in (
                  "status", "mysql_ms", "replica_ms", "served_by",
                  "read_mode", "replica_engine", "error")}))
        after_sel = replica("SHOW GLOBAL STATUS LIKE 'Com_select'")[0][1]
        check(int(after_sel) > int(before_sel),
              "replica actually executed SELECT (Com_select %s -> %s)" %
              (before_sel, after_sel))

        # Slow replica witness: primary has 1 row, replica has 500k rows.
        c = MySQLConn(p.port, "app", "proxypass1")
        ok, _ = pquery(c, "CREATE TABLE bt_slow (id INT PRIMARY KEY, v INT)")
        ok2, _ = pquery(c, "INSERT INTO bt_slow VALUES (1,3)")
        c.close()
        check(ok and ok2, "create small bt_slow on primary")
        replica("SET SESSION cte_max_recursion_depth=600000;"
                "CREATE TABLE bt_slow (id INT PRIMARY KEY, v INT);"
                "INSERT INTO bt_slow WITH RECURSIVE seq(n) AS ("
                "SELECT 1 UNION ALL SELECT n+1 FROM seq WHERE n<500000) "
                "SELECT n,n FROM seq;")
        cnt = replica("SELECT COUNT(*) FROM bt_slow")
        check(cnt == [["500000"]], "replica bt_slow seeded with 500000 rows (%s)" % cnt)
        rid0 = max_record_id(p, ck)
        t0 = time.monotonic()
        ok, rows = pquery(read_conn, "SELECT COUNT(*) FROM bt_slow WHERE v % 7 = 3")
        client_ms = int((time.monotonic() - t0) * 1000)
        check(ok and rows == [["1"]],
              "slow divergent SELECT still returns primary count 1 (not replica 71429): %s" % (rows,))
        r = wait_record(p, ck, "SELECT COUNT(*) FROM bt_slow WHERE v % 7 = 3",
                        lambda x: x.get("status") == "success" and
                        int(x.get("replica_ms") or 0) > 0,
                        after_id=rid0, timeout=10)
        check(r is not None and r.get("status") == "success" and
              r.get("served_by") == "primary" and
              r.get("read_mode") == "primary" and
              int(r.get("mysql_ms") or 0) >= 0 and
              int(r.get("replica_ms") or 0) > READ_JOIN_MS and
              not (r.get("error") or ""),
              "slow read record has both real timings and no error (%s)" %
              (None if r is None else {k: r.get(k) for k in (
                  "status", "mysql_ms", "replica_ms", "served_by",
                  "read_mode", "error", "replica_attempts")}))
        if r is not None:
            print("EVIDENCE slow record mysql_ms=%s replica_ms=%s client_ms=%d join_ms=%d" %
                  (r.get("mysql_ms"), r.get("replica_ms"), client_ms, READ_JOIN_MS))
            check(client_ms < int(r.get("replica_ms") or 0),
                  "client answered from primary before slow replica finished "
                  "(client_ms=%d < replica_ms=%s; deferred background record)" %
                  (client_ms, r.get("replica_ms")))
        st, status = get_json(p, "/api/status", ck)
        check(status.get("failed") is False and
              status.get("replica_locked") is False,
              "divergent data + stop_on_mismatch=1 did not latch")
        allrec = records(p, ck)
        bad = [x for x in allrec if x.get("status") in
               ("inconsistent", "row_order", "tolerated", "skipped")]
        check(not bad, "no inconsistent/row_order/tolerated/skipped records (%d)" % len(bad))
        log_path = os.path.join(main_dir, "proxy-diff.jsonl")
        log_text = open(log_path, encoding="utf-8", errors="replace").read() \
            if os.path.exists(log_path) else ""
        check('"read_diff"' not in log_text and
              '"wodenbase_missing"' not in log_text,
              "no read_diff/wodenbase_missing diff log entries")

        # ---------------- 4. transaction path ----------------
        print("\n-- 4. transaction path --")
        replica("CREATE TABLE bt_tx (id INT PRIMARY KEY, v VARCHAR(64))")
        c = MySQLConn(p.port, "app", "proxypass1")
        sqls = [
            "CREATE TABLE bt_tx (id INT PRIMARY KEY, v VARCHAR(64))",
            "BEGIN",
            "INSERT INTO bt_tx VALUES (1,'tx_primary')",
            "UPDATE bt_tx SET v='tx_updated' WHERE id=1",
            "SELECT v FROM bt_tx WHERE id=1",
            "COMMIT",
        ]
        tx_results = []
        for sql in sqls:
            ok, res = pquery(c, sql)
            tx_results.append((sql, ok, res))
        for sql, ok, res in tx_results:
            check(ok, "tx command succeeds: %s (%s)" % (sql, res))
        check(tx_results[4][2] == [["tx_updated"]],
              "SELECT inside tx returns primary tx_updated (%s)" % (tx_results[4][2],))
        check(primary("SELECT v FROM bt_tx WHERE id=1") == [["tx_updated"]],
              "primary committed tx_updated")
        check(replica("SELECT COUNT(*) FROM bt_tx") == [["0"]],
              "replica bt_tx untouched by transaction writes")
        for sql in ("BEGIN", "INSERT INTO bt_tx", "UPDATE bt_tx", "COMMIT"):
            r = wait_record(p, ck, sql, lambda x: x.get("status") == "success")
            check(r is not None and int(r.get("replica_ms") or 0) == 0 and
                  r.get("served_by") == "primary" and
                  r.get("read_mode") == "primary",
                  "tx write/control record primary-only replica_ms=0: %s" % sql)
        r = wait_record(p, ck, "SELECT v FROM bt_tx WHERE id=1",
                        lambda x: x.get("status") == "success" and
                        not (x.get("error") or ""))
        c.close()
        check(r is not None and r.get("status") == "success" and
              r.get("served_by") == "primary" and
              r.get("read_mode") == "primary" and
              int(r.get("mysql_ms") or 0) >= 0 and
              "replica_ms" in r and r.get("replica_ms") is not None and
              int(r.get("replica_ms")) >= 0 and
              not (r.get("error") or ""),
              "tx SELECT record success primary with both timings on replica read conn (%s)" %
              (None if r is None else {k: r.get(k) for k in (
                  "status", "mysql_ms", "replica_ms", "served_by",
                  "read_mode", "error", "replica_attempts")}))
        o1, o2 = outbox_counts(main_dir)
        check(o1 == 0 and o2 == 0,
              "transaction outbox remains empty (tx_outbox=%d stmts=%d)" % (o1, o2))
        check(get_json(p, "/api/status", ck)[1].get("failed") is False,
              "transaction path did not latch")

        # ---------------- 5. replica SELECT failure ----------------
        print("\n-- 5. replica SELECT failure still answers primary --")
        c = MySQLConn(p.port, "app", "proxypass1")
        pquery(c, "CREATE TABLE bt_only_primary (id INT PRIMARY KEY, v VARCHAR(64))")
        pquery(c, "INSERT INTO bt_only_primary VALUES (1,'primary_only')")
        c.close()
        check(replica("SHOW TABLES LIKE 'bt_only_primary'") == [],
              "bt_only_primary absent on replica")
        rid0 = max_record_id(p, ck)
        ok, rows = pquery(read_conn, "SELECT v FROM bt_only_primary WHERE id=1")
        check(ok and rows == [["primary_only"]],
              "SELECT with replica error returns primary row (%s)" % (rows,))
        r = wait_record(p, ck, "SELECT v FROM bt_only_primary WHERE id=1",
                        lambda x: x.get("status") == "success" and
                        "从库计时失败" in (x.get("error") or ""),
                        after_id=rid0)
        check(r is not None and r.get("status") == "success" and
              r.get("served_by") == "primary" and
              r.get("read_mode") == "primary" and
              int(r.get("mysql_ms") or 0) >= 0 and
              int(r.get("replica_ms") or 0) >= 0 and
              "从库计时失败" in (r.get("error") or "") and
              ("1146" in (r.get("error") or "") or
               "doesn't exist" in (r.get("error") or "")),
              "replica failure record success + 从库计时失败 note + observed timing (%s)" %
              (None if r is None else {k: r.get(k) for k in (
                  "status", "mysql_ms", "replica_ms", "served_by",
                  "read_mode", "error")}))
        st, status = get_json(p, "/api/status", ck)
        check(status.get("failed") is False and status.get("replica_locked") is False,
              "replica SELECT error did not latch")
        rid0 = max_record_id(p, ck)
        ok, rows = pquery(read_conn, "SELECT v FROM bt_read WHERE id=1")
        check(ok and rows == [["from_wodenbase"]],
              "next read after replica failure still returns primary (%s)" % (rows,))
        r = wait_record(p, ck, "SELECT v FROM bt_read WHERE id=1",
                        lambda x: x.get("status") == "success" and
                        not (x.get("error") or "") and
                        int(x.get("replica_attempts") or 0) >= 1,
                        after_id=rid0)
        check(r is not None and r.get("status") == "success" and
              int(r.get("replica_attempts") or 0) >= 1 and
              not (r.get("error") or ""),
              "next read still attempted replica timing (%s)" %
              (None if r is None else {k: r.get(k) for k in (
                  "status", "replica_ms", "replica_attempts", "error")}))
        read_conn.close()

        # Final global assertions.
        allrec = records(p, ck)
        check(all(r.get("read_mode") == "primary" for r in allrec),
              "all SQL records have read_mode=primary")
        check(all(r.get("served_by") == "primary" for r in allrec),
              "all SQL records have served_by=primary")
        check(not any(r.get("status") in
                      ("inconsistent", "row_order", "tolerated", "skipped")
                      for r in allrec),
              "no comparison/latch/skipped statuses across probe")
        o1, o2 = outbox_counts(main_dir)
        check(o1 == 0 and o2 == 0,
              "outbox still empty after all operations (%d/%d)" % (o1, o2))
        st, status = get_json(p, "/api/status", ck)
        check(status.get("failed") is False and
              status.get("replica_locked") is False,
              "proxy never latched during entire probe")
    finally:
        p.stop()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default="/tmp/uvdbproxy-build/uvdbproxy")
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()
    tmp = tempfile.mkdtemp(prefix="uvdbproxy-binlog-probe-", dir="/tmp")
    try:
        test_dashboard_config(args.binary, tmp)
        test_runtime(args.binary, tmp)
    finally:
        drop_db()
        if not args.keep:
            shutil.rmtree(tmp, ignore_errors=True)
    print("\n%d checks, %d failures" % (CHECKS, len(FAILS)))
    for f in FAILS:
        print("  - " + f)
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
