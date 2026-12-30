#!/usr/bin/env python3
"""Performance / stress probe for the SQL analytics endpoints.

Generates a synthetic sql_records SQLite database (default 1,000,000 rows in
the local Asia/Shanghai day), starts a proxy binary, and measures:

  * cold / cached / stale-while-revalidate /api/analysis response times
  * event-loop responsiveness: /api/status latency while an analysis runs
  * day-compare cold + cached response times
  * concurrent stress with continuous direct SQLite inserts
  * clean worker shutdown under load

With --baseline-binary it also runs the same cold/status measurements against
an older binary for before/after evidence. Everything is written under /tmp
and removed unless --keep is passed.
"""
import argparse
import copy
import datetime
import http.client
import json
import os
import shutil
import signal
import socket
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
import zoneinfo

COOKIE = ""


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def wait_port(port, timeout=15.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.25):
                return True
        except OSError:
            time.sleep(0.05)
    return False


def http_req(web_port, method, path, body=None, cookie=None, timeout=90.0):
    conn = http.client.HTTPConnection("127.0.0.1", web_port, timeout=timeout)
    headers = {}
    if cookie:
        headers["Cookie"] = cookie
    payload = None
    if body is not None:
        payload = json.dumps(body).encode()
        headers["Content-Type"] = "application/json"
    try:
        conn.request(method, path, body=payload, headers=headers)
        resp = conn.getresponse()
        data = resp.read()
        return resp.status, {k.lower(): v for k, v in resp.getheaders()}, data
    finally:
        conn.close()


class Proxy:
    def __init__(self, binary, data_dir, web_port=None, listen_port=None,
                 extra_env=None):
        self.binary = binary
        self.data_dir = data_dir
        self.web_port = web_port or free_port()
        self.listen_port = listen_port or free_port()
        self.extra_env = extra_env or {}
        self.proc = None

    def start(self):
        cmd = [
            self.binary, "--data-dir", self.data_dir,
            "--listen-port", str(self.listen_port),
            "--web-port", str(self.web_port), "--config", "",
        ]
        env = dict(os.environ)
        for k in list(env):
            if k.startswith("PROXY_") or k.startswith("UVDBPROXY_"):
                del env[k]
        env["TZ"] = "Asia/Shanghai"
        env.update(self.extra_env)
        self.proc = subprocess.Popen(
            cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            env=env, text=True)
        return wait_port(self.web_port)

    def stop(self, timeout=10.0):
        if self.proc is None:
            return 0, ""
        rc = None
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                rc = self.proc.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                rc = self.proc.wait()
        else:
            rc = self.proc.returncode
        out, _ = self.proc.communicate()
        return rc, out or ""


def setup_auth(web_port):
    st, headers, body = http_req(
        web_port, "POST", "/api/setup", {
            "admin_user": "admin",
            "admin_password": "correct-horse-battery",
            "admin_password_confirm": "correct-horse-battery",
            "proxy_username": "app",
            "proxy_password": "proxypass1",
            "proxy_password_confirm": "proxypass1",
        })
    if st != 200:
        raise RuntimeError("setup failed: %s %s" % (st, body[:200]))


def login(web_port):
    st, headers, body = http_req(
        web_port, "POST", "/api/login",
        {"username": "admin", "password": "correct-horse-battery"})
    if st != 200:
        raise RuntimeError("login failed: %s %s" % (st, body[:200]))
    return headers["set-cookie"].split(";", 1)[0].strip()


def seed_database(db_path, rows):
    tz = zoneinfo.ZoneInfo("Asia/Shanghai")
    now = datetime.datetime.now(tz)
    start_local = datetime.datetime(now.year, now.month, now.day, 0, 0, 0,
                                    tzinfo=tz)
    start_utc = start_local.astimezone(datetime.timezone.utc)
    ts_strings = []
    for sec in range(0, 86400, 1):
        ts_strings.append((start_utc + datetime.timedelta(seconds=sec)).strftime(
            "%Y-%m-%dT%H:%M:%S.000Z"))
    yest_utc = start_utc - datetime.timedelta(days=1)
    yest_ts_strings = []
    for sec in range(0, 86400, 1):
        yest_ts_strings.append(
            (yest_utc + datetime.timedelta(seconds=sec)).strftime(
                "%Y-%m-%dT%H:%M:%S.000Z"))
    conn = sqlite3.connect(db_path)
    conn.execute("PRAGMA journal_mode=OFF")
    conn.execute("PRAGMA synchronous=OFF")
    conn.execute("PRAGMA temp_store=MEMORY")
    conn.execute("BEGIN")
    batch = []
    sql = ("INSERT INTO sql_records (ts,connection_id,kind,sql,table_count,"
           "status,mysql_ms,replica_ms,affected_rows,error,replica_engine,"
           "db,manual_skip,tables) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?)")
    for i in range(rows):
        if i % 5 == 4:
            ts = yest_ts_strings[(i * 86400) // rows % 86400]
        else:
            ts = ts_strings[(i * 86400) // rows % 86400]
        if i % 10000 == 0:
            ms = 10000 + (i % 1000)
            status = "error" if i % 30000 == 0 else "success"
        elif i % 100 == 0:
            ms = 1000 + (i % 4000)
            status = "success"
        elif i % 20 == 0:
            ms = 500 + (i % 500)
            status = "inconsistent" if i % 2000 == 0 else "success"
        elif i % 5 == 0:
            ms = 100 + (i % 400)
            status = "success"
        else:
            ms = i % 100
            status = "success"
        rms = max(1, (ms * 8) // 10 + (i % 17))
        sql_text = "SELECT * FROM perf_table WHERE id=%d" % (i % 2000)
        batch.append((ts, 1, "SELECT", sql_text, 1, status, ms, rms, 1, "",
                      "mysql", "perf", 0, ""))
        if len(batch) >= 5000:
            conn.executemany(sql, batch)
            batch.clear()
    if batch:
        conn.executemany(sql, batch)
    conn.commit()
    conn.close()


def timed_get(web_port, cookie, path, timeout=120.0):
    t0 = time.time()
    try:
        st, _, body = http_req(web_port, "GET", path, cookie=cookie,
                               timeout=timeout)
        dt = (time.time() - t0) * 1000.0
        data = None
        try:
            data = json.loads(body)
        except Exception:
            data = None
        return st, dt, data, body[:160]
    except Exception as e:
        return 0, (time.time() - t0) * 1000.0, None, repr(e).encode()


def wait_ready(web_port, cookie, path, timeout=90.0):
    deadline = time.time() + timeout
    first = None
    while time.time() < deadline:
        st, dt, d, raw = timed_get(web_port, cookie, path, timeout=30.0)
        if first is None:
            first = (st, dt, d, raw)
        if st == 200 and d and d.get("ready") is True and \
                d.get("refreshing") is not True:
            return first, (st, dt, d)
        time.sleep(0.15)
    return first, None


def rss_mb(pid):
    try:
        with open("/proc/%d/status" % pid) as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    return float(line.split()[1]) / 1024.0
    except OSError:
        return -1.0
    return -1.0


def status_during_analysis(web_port, cookie, analysis_path, timeout=120.0):
    result = {}

    def run_analysis():
        t0 = time.time()
        st, _, body = http_req(web_port, "GET", analysis_path, cookie=cookie,
                               timeout=timeout)
        result["analysis_status"] = st
        result["analysis_ms"] = (time.time() - t0) * 1000.0
        try:
            result["analysis_json"] = json.loads(body)
        except Exception:
            result["analysis_json"] = None

    th = threading.Thread(target=run_analysis)
    th.start()
    time.sleep(0.08)
    status_times = []
    status_codes = []
    for _ in range(5):
        t0 = time.time()
        try:
            st, _, _ = http_req(web_port, "GET", "/api/status", cookie=cookie,
                                timeout=timeout)
        except Exception:
            st = 0
        status_codes.append(st)
        status_times.append((time.time() - t0) * 1000.0)
        time.sleep(0.1)
    th.join(timeout + 5)
    result["status_codes"] = status_codes
    result["status_ms"] = status_times
    result["status_max_ms"] = max(status_times) if status_times else -1
    return result


def insert_row(conn, ts):
    conn.execute(
        "INSERT INTO sql_records (ts,connection_id,kind,sql,table_count,"
        "status,mysql_ms,replica_ms,affected_rows,error,replica_engine,"
        "db,manual_skip,tables) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
        (ts, 2, "SELECT", "SELECT * FROM perf_table WHERE id=9999", 1,
         "success", 123, 100, 1, "", "mysql", "perf", 0, ""))
    conn.commit()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", required=True)
    ap.add_argument("--baseline-binary", default="")
    ap.add_argument("--rows", type=int, default=1000000)
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()

    tmp = tempfile.mkdtemp(prefix="uvdbproxy-perf-", dir="/tmp")
    data = os.path.join(tmp, "data")
    web_port = free_port()
    listen_port = free_port()
    print("rows=%d data_dir=%s" % (args.rows, data))
    try:
        # 1) Create schema + auth once through the new binary.
        p = Proxy(args.binary, data, web_port, listen_port)
        if not p.start():
            raise RuntimeError("proxy failed to start for schema init")
        setup_auth(web_port)
        p.stop()
        db_path = os.path.join(data, "sql-timing.sqlite3")
        t0 = time.time()
        seed_database(db_path, args.rows)
        print("seed_seconds=%.2f" % (time.time() - t0))
        print("db_size_mb=%.1f" % (os.path.getsize(db_path) / 1048576.0))

        tz = zoneinfo.ZoneInfo("Asia/Shanghai")
        now_local = datetime.datetime.now(tz)
        ts_now = now_local.astimezone(datetime.timezone.utc).strftime(
            "%Y-%m-%dT%H:%M:%S.000Z")
        write_conn = sqlite3.connect(db_path, timeout=30.0,
                                     check_same_thread=False)
        write_conn.execute("PRAGMA busy_timeout=10000")
        write_conn.execute("PRAGMA journal_mode=WAL")

        # 2) Baseline measurements (older binary).
        if args.baseline_binary:
            bp = Proxy(args.baseline_binary, data, free_port(), free_port())
            if not bp.start():
                raise RuntimeError("baseline proxy failed to start")
            try:
                cookie = login(bp.web_port)
                res = status_during_analysis(
                    bp.web_port, cookie,
                    "/api/analysis?range=today&group_sql=1")
                print("baseline_analysis_status=%s analysis_ms=%.1f "
                      "status_max_ms=%.1f status=%s" %
                      (res.get("analysis_status"), res.get("analysis_ms", -1),
                       res.get("status_max_ms", -1), res.get("status_codes")))
                st, dt, d, raw = timed_get(
                    bp.web_port, cookie, "/api/analysis?range=today")
                print("baseline_cached_analysis status=%s ms=%.1f total=%s" %
                      (st, dt, (d or {}).get("total")))
                # Simulate continuous writes: baseline invalidates cache on
                # every max_id change and recomputes synchronously.
                for i in range(2):
                    insert_row(write_conn, ts_now)
                    st, dt, d, raw = timed_get(
                        bp.web_port, cookie,
                        "/api/analysis?range=today")
                    print("baseline_after_write_%d status=%s ms=%.1f total=%s"
                          % (i, st, dt, (d or {}).get("total")))
            finally:
                rc, out = bp.stop()
                print("baseline_shutdown_rc=%s clean=%s crash=%s" %
                      (rc, "shutting down" in out,
                       ("Segmentation fault" in out or "Aborted" in out)))

        # 3) New binary measurements.
        p = Proxy(args.binary, data, web_port, listen_port,
                  extra_env={"UVDBPROXY_ANALYSIS_REFRESH_MS": "2000"})
        if not p.start():
            raise RuntimeError("new proxy failed to start")
        try:
            cookie = login(web_port)
            pid = p.proc.pid
            rss_before = rss_mb(pid)
            # Cold group_sql=1 analysis with status latency sampling.
            cold_started = time.time()
            res = status_during_analysis(
                web_port, cookie,
                "/api/analysis?range=today&group_sql=1")
            aj = res.get("analysis_json") or {}
            print("new_cold_analysis status=%s response_ms=%.1f "
                  "status_max_ms=%.1f ready=%s refreshing=%s total=%s" %
                  (res.get("analysis_status"), res.get("analysis_ms", -1),
                   res.get("status_max_ms", -1), aj.get("ready"),
                   aj.get("refreshing"), aj.get("total")))
            first, done = wait_ready(
                web_port, cookie,
                "/api/analysis?range=today&group_sql=1")
            if done:
                st, dt, d = done
                print("new_analysis_complete elapsed_ms=%.1f stale=%s "
                      "refreshing=%s as_of_id=%s total=%s top_ms=%s "
                      "group_estimated=%s" %
                      ((time.time() - cold_started) * 1000.0,
                       d.get("stale"), d.get("refreshing"),
                       d.get("as_of_id"), d.get("total"),
                       (d.get("top_slow") or [{}])[0].get("mysql_ms"),
                       d.get("top_slow_group_estimated")))
            else:
                print("new_analysis_complete TIMEOUT")
            # Cached / repeated request.
            times = []
            for _ in range(5):
                st, dt, d, raw = timed_get(
                    web_port, cookie,
                    "/api/analysis?range=today&group_sql=1")
                times.append(dt)
            print("new_cached_analysis_ms=%s max=%.1f status=%s" %
                  ([round(x, 1) for x in times], max(times), st))
            # Continuous writes: stale-while-revalidate stays responsive.
            swr_times = []
            for i in range(4):
                insert_row(write_conn, ts_now)
                st, dt, d, raw = timed_get(
                    web_port, cookie,
                    "/api/analysis?range=today&group_sql=1")
                swr_times.append(dt)
                time.sleep(0.15)
            time.sleep(2.2)  # let refresh interval expire
            st, dt, d, raw = timed_get(
                web_port, cookie, "/api/analysis?range=today&group_sql=1")
            print("new_swr_after_writes_ms=%s stale_refresh_ms=%.1f "
                  "stale=%s refreshing=%s" %
                  ([round(x, 1) for x in swr_times], dt, (d or {}).get("stale"),
                   (d or {}).get("refreshing")))
            # Day compare cold + cached.
            dc_started = time.time()
            st, dt, d, raw = timed_get(
                web_port, cookie, "/api/analysis/day-compare")
            print("new_day_compare_cold status=%s response_ms=%.1f ready=%s "
                  "refreshing=%s" %
                  (st, dt, (d or {}).get("ready"),
                   (d or {}).get("refreshing")))
            first_dc, done_dc = wait_ready(
                web_port, cookie, "/api/analysis/day-compare")
            if done_dc:
                st2, dt2, dc = done_dc
                print("new_day_compare_complete_ms=%.1f total_today=%s "
                      "total_yesterday=%s avg_today=%s avg_yesterday=%s" %
                      ((time.time() - dc_started) * 1000.0,
                       dc.get("today", {}).get("primary", {}).get("total"),
                       dc.get("yesterday", {}).get("primary", {}).get("total"),
                       dc.get("today", {}).get("primary", {}).get("avg_ms"),
                       dc.get("yesterday", {}).get("primary", {}).get("avg_ms")))
            times = []
            for _ in range(5):
                st, dt, d, raw = timed_get(
                    web_port, cookie, "/api/analysis/day-compare")
                times.append(dt)
            print("new_day_compare_cached_ms=%s max=%.1f" %
                  ([round(x, 1) for x in times], max(times)))
            # Filtered analysis + list timings (cold -> ready -> cached).
            for label, path in [
                ("sql_today", "/api/sql?range=today&limit=50"),
                ("sql_yesterday", "/api/sql?range=yesterday&limit=50"),
                ("analysis_yesterday",
                 "/api/analysis?range=yesterday&side=primary"),
                ("analysis_latency_ge500",
                 "/api/analysis?range=today&latency_bucket=ge500ms"
                 "&side=primary"),
                ("timeseries_today",
                 "/api/analysis/timeseries?range=today&mode=time&bucket=300"
                 "&metric=mysql_ms"),
            ]:
                started = time.time()
                st, dt, d, raw = timed_get(
                    web_port, cookie, path, timeout=30.0)
                cold_fields = {}
                if isinstance(d, dict):
                    cold_fields["ready"] = d.get("ready")
                    cold_fields["refreshing"] = d.get("refreshing")
                    cold_fields["total"] = d.get("total")
                first, done = wait_ready(web_port, cookie, path, timeout=60.0)
                if done:
                    st2, dt2, d2 = done
                    done_fields = {
                        "total": d2.get("total"),
                        "records": len(d2.get("records", []))
                        if isinstance(d2.get("records"), list) else None,
                        "points": len(d2.get("points", []))
                        if isinstance(d2.get("points"), list) else None,
                        "stale": d2.get("stale"),
                    }
                    elapsed = (time.time() - started) * 1000.0
                else:
                    done_fields = {"timeout": True}
                    elapsed = -1
                st3, dt3, _, _ = timed_get(web_port, cookie, path, timeout=30.0)
                print("new_%s cold_status=%s cold_ms=%.1f cold=%s "
                      "ready_elapsed_ms=%.1f done=%s cached_ms=%.1f" %
                      (label, st, dt, cold_fields, elapsed, done_fields, dt3))

            # Stress: continuous writes + concurrent mixed endpoint access.
            stop_stress = threading.Event()
            errors = []
            status_ms = []

            def writer():
                idx = 0
                while not stop_stress.is_set():
                    try:
                        insert_row(write_conn, ts_now)
                    except Exception as e:
                        errors.append("write:" + repr(e))
                    idx += 1
                    time.sleep(0.2)

            def reader(worker_id):
                paths = [
                    "/api/status",
                    "/api/sql?range=today&limit=20",
                    "/api/analysis?range=today&group_sql=1",
                    "/api/analysis?range=yesterday&side=replica",
                    "/api/analysis?range=today&latency_bucket=ge500ms",
                    "/api/analysis?range=today&latency_bucket=lt100ms",
                    "/api/analysis/day-compare",
                    "/api/analysis/timeseries?range=today&mode=time"
                    "&bucket=300&metric=mysql_ms",
                ]
                i = worker_id
                while not stop_stress.is_set():
                    path = paths[i % len(paths)]
                    i += 1
                    t0 = time.time()
                    try:
                        st2, _, body2 = http_req(
                            web_port, "GET", path, cookie=cookie, timeout=10.0)
                        dt2 = (time.time() - t0) * 1000.0
                        if st2 != 200 or (path == "/api/status" and
                                          b'"ok":true' not in body2):
                            errors.append("reader:%s:%s" % (path, st2))
                        if path == "/api/status":
                            status_ms.append(dt2)
                    except Exception as e:
                        errors.append("reader:%s:%r" % (path, e))
                    time.sleep(0.05)

            wt = threading.Thread(target=writer)
            readers = [threading.Thread(target=reader, args=(i,))
                       for i in range(6)]
            wt.start()
            for th in readers:
                th.start()
            time.sleep(6.0)
            stop_stress.set()
            wt.join()
            for th in readers:
                th.join()
            status_ms.sort()
            p95 = status_ms[int(len(status_ms) * 0.95)] if status_ms else -1
            rss_after = rss_mb(pid)
            print("stress_requests_status=%d status_ms_max=%.1f "
                  "status_ms_p95=%.1f errors=%d rss_before_mb=%.1f "
                  "rss_after_mb=%.1f alive=%s" %
                  (len(status_ms), max(status_ms) if status_ms else -1, p95,
                   len(errors), rss_before, rss_after,
                   p.proc.poll() is None))
            if errors:
                print("stress_errors_sample=%s" % errors[:5])
            # Final health + shutdown while requesting a refresh.
            hit = threading.Thread(
                target=lambda: timed_get(
                    web_port, cookie,
                    "/api/analysis?range=today&group_sql=1&refresh=1"))
            hit.start()
            time.sleep(0.05)
            rc, out = p.stop(timeout=10.0)
            hit.join()
            print("new_shutdown_rc=%s clean=%s crash=%s" %
                  (rc, "shutting down" in out,
                   ("Segmentation fault" in out or "Aborted" in out)))
            write_conn.close()
        finally:
            if p.proc is not None and p.proc.poll() is None:
                rc, out = p.stop()
                print("new_final_stop_rc=%s clean=%s" %
                      (rc, "shutting down" in out))
    finally:
        if args.keep:
            print("kept=%s" % tmp)
        else:
            shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
