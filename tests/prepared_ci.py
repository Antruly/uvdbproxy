#!/usr/bin/env python3
"""Protocol-level prepared-statement probe used by CI (libmysqlclient)."""
import argparse, os, subprocess, sys, tempfile, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import integration_test as t

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", required=True)
    ap.add_argument("--mysql-port", type=int, required=True)
    ap.add_argument("--mysql-user", required=True)
    ap.add_argument("--mysql-password", required=True)
    ap.add_argument("--mysql-db", required=True)
    ap.add_argument("--replica-port", type=int, required=True)
    ap.add_argument("--replica-user", required=True)
    ap.add_argument("--replica-password", required=True)
    ap.add_argument("--replica-db", required=True)
    ap.add_argument("--probe", default="/tmp/prepared_probe")
    a = ap.parse_args()
    tmp = tempfile.mkdtemp(prefix="uvdb-ps-ci-", dir="/tmp")
    env = {
        "PROXY_PRIMARY_HOST": "127.0.0.1", "PROXY_PRIMARY_PORT": str(a.mysql_port),
        "PROXY_PRIMARY_USER": a.mysql_user, "PROXY_PRIMARY_PASSWORD": a.mysql_password,
        "PROXY_PRIMARY_DB": a.mysql_db, "PROXY_TARGET_DB": a.mysql_db,
        "PROXY_MIRROR_HOST": "127.0.0.1", "PROXY_MIRROR_PORT": str(a.replica_port),
        "PROXY_MIRROR_USER": a.replica_user, "PROXY_MIRROR_PASSWORD": a.replica_password,
        "PROXY_MIRROR_DB": a.replica_db, "PROXY_REPLICA_ENGINE": "mysql",
    }
    p = t.Proxy(a.binary, os.path.join(tmp, "data"), env=env)
    assert p.start(), "proxy did not start"
    p.setup()
    p.stop()
    p = t.Proxy(a.binary, os.path.join(tmp, "data"), env=env)
    assert p.start(), "proxy did not restart"
    try:
        for sql in ("DROP TABLE IF EXISTS ps_ci", "CREATE TABLE ps_ci (id INT PRIMARY KEY, v VARCHAR(64))"):
            ok, out = t.mysql_query(p.port, "app", "proxypass1", sql)
            assert ok, (sql, out)
        for sql, expect in (
            ("INSERT INTO ps_ci (id,v) VALUES (?,?)", "execute ok affected=1"),
            ("SELECT id,v FROM ps_ci WHERE id=? AND v=?", "row: 101 hello-ps"),
        ):
            r = subprocess.run([a.probe, str(p.port), "app", "proxypass1", a.mysql_db, sql],
                               capture_output=True, text=True)
            assert r.returncode == 0, (sql, r.stderr)
            assert expect in r.stdout, (sql, r.stdout, r.stderr)
            if sql.startswith("SELECT"):
                assert "meta=yes fields=2" in r.stdout, r.stdout
        ok, rows = t.mysql_query(p.port, "app", "proxypass1", "SELECT id,v FROM ps_ci")
        assert ok and rows == [["101", "hello-ps"]], rows
        print("prepared statements CI probe: PASS")
    finally:
        p.stop()

if __name__ == "__main__":
    main()
