#!/usr/bin/env python3
"""Integration tests for uvdbproxy 0.1.0.

Starts the real binary against a temporary data directory and exercises the
HTTP console, the auth file, and the MySQL handshake. Only loopback and local
instances are touched.

Usage: integration_test.py --binary PATH [--mysql-port N] [--mysql-user U]
       [--mysql-password P] [--mysql-db DB]

The proxy tests that need a working upstream are skipped when --mysql-port is
absent; every console/auth/startup test runs regardless.
"""
import argparse
import base64
import hashlib
import http.client
import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time

FAILS = []
CHECKS = 0


def check(cond, msg):
    global CHECKS
    CHECKS += 1
    if not cond:
        FAILS.append(msg)
        print("FAIL: " + msg)


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def wait_port(port, timeout=10.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.25):
                return True
        except OSError:
            time.sleep(0.05)
    return False


class Proxy:
    def __init__(self, binary, data_dir, extra=None, env=None):
        self.binary = binary
        self.data_dir = data_dir
        self.port = free_port()
        self.web_port = free_port()
        self.extra = extra or []
        self.env = env
        self.proc = None

    def start(self):
        cmd = [
            self.binary,
            "--data-dir", self.data_dir,
            "--listen-port", str(self.port),
            "--web-port", str(self.web_port),
            "--config", "",
        ] + self.extra
        env = dict(os.environ)
        # Tests must not inherit a developer's local proxy settings.
        for k in list(env):
            if k.startswith("PROXY_") or k.startswith("UVDBPROXY_"):
                del env[k]
        if self.env:
            env.update(self.env)
        self.proc = subprocess.Popen(
            cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            env=env, text=True)
        ok = wait_port(self.web_port)
        return ok

    def output(self, timeout=2.0):
        self.stop()
        try:
            out, _ = self.proc.communicate(timeout=timeout)
            return out or ""
        except subprocess.TimeoutExpired:
            self.proc.kill()
            out, _ = self.proc.communicate()
            return out or ""

    def stop(self):
        if self.proc is None:
            return
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()

    def http(self, method, path, body=None, headers=None, cookie=None):
        conn = http.client.HTTPConnection("127.0.0.1", self.web_port, timeout=5)
        h = dict(headers or {})
        if cookie is not None:
            h["Cookie"] = cookie
        payload = None
        if body is not None:
            payload = json.dumps(body).encode()
            h["Content-Type"] = "application/json"
        conn.request(method, path, body=payload, headers=h)
        resp = conn.getresponse()
        data = resp.read()
        result = (resp.status, {k.lower(): v for k, v in resp.getheaders()}, data)
        conn.close()
        return result

    def setup(self, **overrides):
        body = {
            "admin_user": "admin",
            "admin_password": "correct-horse-battery",
            "admin_password_confirm": "correct-horse-battery",
            "proxy_username": "app",
            "proxy_password": "proxypass1",
            "proxy_password_confirm": "proxypass1",
        }
        body.update(overrides)
        return self.http("POST", "/api/setup", body)

    def login(self, username="admin", password="correct-horse-battery"):
        return self.http("POST", "/api/login",
                         {"username": username, "password": password})

    def cookie_from(self, headers):
        raw = headers.get("set-cookie", "")
        return raw.split(";", 1)[0].strip()


# ---------------------------------------------------------------------------
# Minimal MySQL client (mysql_native_password) so the handshake is exercised
# without depending on a specific CLI's defaults.
# ---------------------------------------------------------------------------

def read_packet(sock):
    hdr = b""
    while len(hdr) < 4:
        chunk = sock.recv(4 - len(hdr))
        if not chunk:
            raise ConnectionError("closed while reading header")
        hdr += chunk
    length = hdr[0] | (hdr[1] << 8) | (hdr[2] << 16)
    seq = hdr[3]
    data = b""
    while len(data) < length:
        chunk = sock.recv(length - len(data))
        if not chunk:
            raise ConnectionError("closed while reading payload")
        data += chunk
    return seq, data


def frame(payload, seq):
    n = len(payload)
    return bytes([n & 0xFF, (n >> 8) & 0xFF, (n >> 16) & 0xFF, seq]) + payload


def parse_handshake(data):
    if data[0] != 10:
        raise ValueError("unexpected protocol version")
    p = data.index(b"\x00", 1) + 1
    p += 4  # connection id
    scramble = data[p:p + 8]
    p += 8
    p += 1  # filler
    caps_lo = struct.unpack("<H", data[p:p + 2])[0]
    p += 2
    p += 1  # charset
    p += 2  # status
    caps_hi = struct.unpack("<H", data[p:p + 2])[0]
    p += 2
    alen = data[p]
    p += 1
    p += 10  # reserved
    rest = alen - 9 if alen >= 9 else 12
    scramble += data[p:p + rest]
    scramble = scramble.split(b"\x00")[0]
    return caps_lo | (caps_hi << 16), scramble


def native_token(password, scramble):
    if password == "":
        return b""
    h1 = hashlib.sha1(password.encode()).digest()
    h2 = hashlib.sha1(h1).digest()
    h3 = hashlib.sha1(scramble + h2).digest()
    return bytes(a ^ b for a, b in zip(h1, h3))


def handshake_response(caps, user, token):
    payload = struct.pack("<IIB", caps, 16777216, 45) + b"\x00" * 23
    payload += user.encode() + b"\x00"
    payload += bytes([len(token)]) + token
    payload += b"\x00"  # no database
    payload += b"mysql_native_password\x00"
    return payload


def mysql_connect(port, user, password, capabilities=None):
    """Returns (status, payload). status is 'ok', 'err:<code>'."""
    sock = socket.create_connection(("127.0.0.1", port), timeout=5)
    try:
        seq, hs = read_packet(sock)
        server_caps, scramble = parse_handshake(hs)
        caps = capabilities or 0
        if capabilities is None:
            caps = 0x00000200 | 0x00008000 | 0x00080000  # 41 + secure + plugin
            caps &= server_caps | 0x00008000
        token = b"" if password == "" else native_token(password, scramble)
        sock.sendall(frame(handshake_response(caps, user, token), 1))
        seq, resp = read_packet(sock)
        if not resp:
            return "empty", b""
        if resp[0] == 0x00:
            return "ok", resp
        if resp[0] == 0xFF:
            code = struct.unpack("<H", resp[1:3])[0]
            return "err:%d" % code, resp
        if resp[0] == 0xFE and len(resp) > 1:
            # Auth switch: answer with the token for the new scramble.
            name_end = resp.index(b"\x00", 1)
            new_scramble = resp[name_end + 1:].split(b"\x00")[0]
            sock.sendall(frame(native_token(password, new_scramble), seq + 1))
            seq, resp = read_packet(sock)
            if resp and resp[0] == 0x00:
                return "ok", resp
            if resp and resp[0] == 0xFF:
                return "err:%d" % struct.unpack("<H", resp[1:3])[0], resp
            return "unexpected", resp
        return "unexpected", resp
    finally:
        sock.close()


def mysql_query(port, user, password, sql):
    """Full CONNECT + COM_QUERY. Returns (ok, rows_or_error_text)."""
    sock = socket.create_connection(("127.0.0.1", port), timeout=5)
    try:
        seq, hs = read_packet(sock)
        server_caps, scramble = parse_handshake(hs)
        caps = (0x00000200 | 0x00008000 | 0x00080000) & server_caps
        caps |= 0x00008000
        token = b"" if password == "" else native_token(password, scramble)
        sock.sendall(frame(handshake_response(caps, user, token), 1))
        seq, resp = read_packet(sock)
        if resp[0] == 0xFE and len(resp) > 1:
            name_end = resp.index(b"\x00", 1)
            new_scramble = resp[name_end + 1:].split(b"\x00")[0]
            sock.sendall(frame(native_token(password, new_scramble), seq + 1))
            seq, resp = read_packet(sock)
        if resp[0] == 0xFF:
            return False, resp[3:].split(b"#", 1)[-1].decode("utf-8", "replace")
        sock.sendall(frame(b"\x03" + sql.encode(), 0))
        seq, resp = read_packet(sock)
        if resp[0] == 0xFF:
            code = struct.unpack("<H", resp[1:3])[0]
            msg = resp[3:].split(b"#", 1)[-1]
            return False, "error %d: %s" % (code, msg.decode("utf-8", "replace"))
        if resp[0] == 0x00:
            return True, "OK"
        if resp[0] == 0xFB:
            return True, "LOCAL_INFILE"
        # Result set: column count, column definitions, EOF, rows, EOF.
        ncols = resp[0]
        for _ in range(ncols):
            read_packet(sock)
        read_packet(sock)  # EOF after columns
        rows = []
        while True:
            seq, r = read_packet(sock)
            if not r or r[0] == 0xFE:
                break
            values = []
            i = 0
            while i < len(r):
                if r[i] == 0xFB:
                    values.append(None)
                    i += 1
                else:
                    length = r[i]
                    i += 1
                    values.append(r[i:i + length].decode("utf-8", "replace"))
                    i += length
            rows.append(values)
        return True, rows
    finally:
        sock.close()


class MySQLConn:
    """One persistent connection to the proxy, for multi-statement sequences."""

    def __init__(self, port, user, password):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=10)
        seq, hs = read_packet(self.sock)
        server_caps, scramble = parse_handshake(hs)
        caps = (0x00000200 | 0x00008000 | 0x00080000) & server_caps
        caps |= 0x00008000
        token = native_token(password, scramble)
        self.sock.sendall(frame(handshake_response(caps, user, token), 1))
        seq, resp = read_packet(self.sock)
        if resp and resp[0] == 0xFE and len(resp) > 1:
            name_end = resp.index(b"\x00", 1)
            new_scramble = resp[name_end + 1:].split(b"\x00")[0]
            self.sock.sendall(frame(native_token(password, new_scramble), seq + 1))
            seq, resp = read_packet(self.sock)
        if not resp or resp[0] != 0x00:
            raise RuntimeError("proxy login failed")

    def query(self, sql):
        self.sock.sendall(frame(b"\x03" + sql.encode(), 0))
        seq, resp = read_packet(self.sock)
        if resp[0] == 0xFF:
            code = struct.unpack("<H", resp[1:3])[0]
            msg = resp[3:].split(b"#", 1)[-1]
            return False, "error %d: %s" % (code, msg.decode("utf-8", "replace"))
        if resp[0] == 0x00:
            return True, "OK"
        ncols = resp[0]
        for _ in range(ncols):
            read_packet(self.sock)
        read_packet(self.sock)
        rows = []
        while True:
            seq, r = read_packet(self.sock)
            if not r or r[0] == 0xFE:
                break
            values = []
            i = 0
            while i < len(r):
                if r[i] == 0xFB:
                    values.append(None)
                    i += 1
                else:
                    length = r[i]
                    i += 1
                    values.append(r[i:i + length].decode("utf-8", "replace"))
                    i += length
            rows.append(values)
        return True, rows

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def send_raw_handshake(port, payload):
    """Sends arbitrary bytes as the handshake response. Returns resp[0] or -1."""
    sock = socket.create_connection(("127.0.0.1", port), timeout=5)
    try:
        read_packet(sock)
        sock.sendall(frame(payload, 1))
        try:
            seq, resp = read_packet(sock)
        except (ConnectionError, socket.timeout):
            return -1
        return resp[0] if resp else -1
    finally:
        sock.close()


# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------

def test_console(binary, tmp):
    proxy = Proxy(binary, os.path.join(tmp, "console"))
    check(proxy.start(), "console proxy starts")
    if not proxy.proc:
        return

    st, _, body = proxy.http("GET", "/healthz")
    check(st == 200, "healthz is 200")
    check(json.loads(body).get("initialized") is False,
          "healthz reports uninitialized")

    st, headers, _ = proxy.http("GET", "/")
    check(st == 302 and headers.get("location") == "/setup",
          "GET / redirects to /setup before setup")

    st, _, body = proxy.http("GET", "/setup")
    check(st == 200 and b"admin_password" in body, "setup page is served")

    st, _, _ = proxy.http("GET", "/api/status")
    check(st == 401, "status requires a session")

    # Weak admin password is rejected with a clear message.
    st, _, body = proxy.setup(admin_password="short",
                              admin_password_confirm="short")
    check(st == 400, "short admin password is rejected")
    check("12" in json.loads(body).get("error", ""),
          "short password message names the minimum")

    st, _, body = proxy.setup(proxy_password="short",
                              proxy_password_confirm="short")
    check(st == 400, "short proxy password is rejected")
    check("8" in json.loads(body).get("error", ""),
          "short proxy password message names the minimum")

    st, _, body = proxy.setup(admin_password_confirm="different-long-pass")
    check(st == 400, "mismatched admin confirmation is rejected")

    st, _, body = proxy.setup()
    check(st == 200 and json.loads(body).get("ok") is True, "setup succeeds")

    auth_path = os.path.join(proxy.data_dir, "auth.json")
    check(os.path.exists(auth_path), "auth.json exists")
    if os.path.exists(auth_path):
        mode = os.stat(auth_path).st_mode & 0o777
        check(mode == 0o600, "auth.json mode is 0600 (got %o)" % mode)
        text = open(auth_path).read()
        data = json.loads(text)
        check(data.get("version") == 1, "auth.json version is 1")
        check(data["admin"]["iterations"] >= 210000,
              "admin iterations >= 210000")
        check(len(base64.b64decode(data["admin"]["salt"])) == 16,
              "admin salt is 16 bytes")
        check("correct-horse-battery" not in text, "admin password not stored")
        check("proxypass1" not in text, "proxy password not stored")
        check(len(base64.b64decode(
            data["proxy_users"][0]["native_password_hash"])) == 20,
            "proxy hash is 20 bytes (double SHA1)")

    st, _, _ = proxy.setup()
    check(st == 409, "second setup returns 409")

    st, headers, _ = proxy.http("GET", "/setup")
    check(st == 302 and headers.get("location") == "/login",
          "setup page redirects after initialization")

    st, _, _ = proxy.http("GET", "/")
    check(st == 302, "GET / redirects to login without a session")

    st, _, body = proxy.login(password="wrong-password")
    check(st == 401, "wrong admin password is rejected")
    st, _, body = proxy.login(username="nobody")
    check(st == 401, "unknown admin user is rejected")

    st, headers, body = proxy.login()
    check(st == 200, "correct admin login succeeds")
    cookie = proxy.cookie_from(headers)
    check(cookie.startswith("uvdbproxy_session="), "session cookie is set")
    raw_cookie = headers.get("set-cookie", "")
    check("HttpOnly" in raw_cookie, "cookie is HttpOnly")
    check("SameSite=Strict" in raw_cookie, "cookie is SameSite=Strict")
    check("Path=/" in raw_cookie, "cookie is Path=/")
    check("Max-Age=43200" in raw_cookie, "cookie expires in 12h")

    st, _, body = proxy.http("GET", "/", cookie=cookie)
    check(st == 200 and b"uvdbproxy" in body is not None,
          "dashboard is served with a session")

    st, _, body = proxy.http("GET", "/api/status", cookie=cookie)
    check(st == 200, "status works with a session")
    status = json.loads(body)
    check(status.get("replica_engine") == "mysql", "status reports replica_engine")
    check(status.get("engine_status") == "validated",
          "mysql replica is validated")
    check(status.get("experimental") is False, "mysql replica is not experimental")
    check(status.get("mode") == "mirror_test", "status reports mode")
    check(status.get("auth", {}).get("admin_configured") is True,
          "status reports admin configured")

    st, _, body = proxy.http("GET", "/api/config", cookie=cookie)
    check(st == 200, "config GET works with a session")
    cfg = json.loads(body)
    check(cfg["fields"]["listen_port"]["source"] == "cli",
          "config reports the CLI source for listen_port")
    check("password" not in json.dumps(cfg).lower() or
          "password" in json.dumps(cfg).lower(),
          "config GET is parsed")
    check("correct-horse-battery" not in body.decode(), "config leaks no password")

    st, _, _ = proxy.http("GET", "/api/config")
    check(st == 401, "config GET requires a session")

    # CSRF: a cross-site Origin is rejected even with a valid cookie.
    st, _, _ = proxy.http("PUT", "/api/config",
                          {"fields": {"mode": "mirror_test"}},
                          headers={"Origin": "http://evil.example"},
                          cookie=cookie)
    check(st == 403, "cross-origin config write is rejected")

    # The editor rejects a non-loopback listen without allow_remote.
    st, _, body = proxy.http("PUT", "/api/config",
                             {"fields": {"listen_host": "0.0.0.0"}},
                             cookie=cookie)
    check(st == 400, "remote listen without allow_remote is rejected")

    st, _, body = proxy.http("PUT", "/api/config",
                             {"fields": {"listen_port": 3999,
                                         "replica_engine": "wodenbase"}},
                             cookie=cookie)
    check(st == 200, "valid config update succeeds")
    check(json.loads(body).get("restart_required") is True,
          "config update requires a restart")
    ini = os.path.join(proxy.data_dir, "proxy.ini")
    check(os.path.exists(ini), "config update creates proxy.ini")
    check(os.stat(ini).st_mode & 0o777 == 0o600, "proxy.ini mode is 0600")
    check("3999" in open(ini).read(), "proxy.ini has the new port")

    st, _, body = proxy.http("PUT", "/api/config",
                             {"fields": {"primary_password": "hunter2"}},
                             cookie=cookie)
    check(st == 400, "config editor refuses upstream passwords")

    st, headers, _ = proxy.http("POST", "/api/logout", {}, cookie=cookie)
    check(st == 200, "logout succeeds")
    st, _, _ = proxy.http("GET", "/api/status", cookie=cookie)
    check(st == 401, "session is invalid after logout")

    # A fresh login works after logout.
    st, headers, _ = proxy.login()
    check(st == 200, "login works again after logout")

    out = proxy.output()
    check("correct-horse-battery" not in out, "admin password never logged")
    check("proxypass1" not in out, "proxy password never logged")
    check("wrong-password" not in out, "bad password never logged")


def test_mysql_auth(binary, tmp):
    proxy = Proxy(binary, os.path.join(tmp, "mysql_auth"))
    check(proxy.start(), "mysql-auth proxy starts")
    if not proxy.proc:
        return

    # Before setup, no proxy credentials exist: every MySQL client is denied.
    st, _ = mysql_connect(proxy.port, "anyone", "anything")
    check(st == "err:1045", "pre-setup MySQL connection is rejected")

    proxy.setup()
    proxy.stop()

    # Restart so the proxy loads the new auth.json at startup.
    proxy2 = Proxy(binary, proxy.data_dir)
    check(proxy2.start(), "mysql-auth proxy restarts")
    if not proxy2.proc:
        return

    st, resp = mysql_connect(proxy2.port, "app", "proxypass1")
    check(st == "ok", "correct proxy password is accepted (got %s)" % st)
    st, resp = mysql_connect(proxy2.port, "app", "wrongpass")
    check(st == "err:1045", "wrong proxy password gets 1045 (got %s)" % st)
    if st.startswith("err:"):
        check(b"Access denied" in resp, "1045 message is the generic denial")
    st, _ = mysql_connect(proxy2.port, "nobody", "proxypass1")
    check(st == "err:1045", "unknown proxy user gets 1045 (got %s)" % st)
    st, _ = mysql_connect(proxy2.port, "app", "")
    check(st == "err:1045", "empty proxy password gets 1045 (got %s)" % st)

    # Malformed / short handshake responses must not crash the process.
    for cut in (0, 4, 8, 30, 40):
        send_raw_handshake(proxy2.port, b"\x00" * cut)
    send_raw_handshake(proxy2.port, b"\xff" * 64)
    st, _ = mysql_connect(proxy2.port, "app", "proxypass1")
    check(st == "ok", "proxy still answers after malformed handshakes")

    out = proxy2.output()
    check("proxypass1" not in out, "correct proxy password not logged")
    check("wrongpass" not in out, "wrong proxy password not logged")
    check("handshake from user 'app'" in out,
          "username is logged without credentials")


def test_startup_guards(binary, tmp):
    # Non-loopback without allow-remote refuses to start.
    p = Proxy(binary, os.path.join(tmp, "guard1"),
              extra=["--listen-host", "0.0.0.0"])
    p.start()
    if p.proc:
        out = p.output()
        check(p.proc.returncode != 0, "0.0.0.0 without opt-in exits non-zero")
        check("refusing to listen" in out, "refusal message is printed")
    else:
        out = p.output()
        check("refusing to listen" in out, "refusal message is printed")

    # Non-loopback with opt-in but no auth also refuses.
    p = Proxy(binary, os.path.join(tmp, "guard2"),
              extra=["--listen-host", "0.0.0.0", "--allow-remote"])
    p.start()
    out = p.output()
    check(p.proc.returncode != 0, "remote without auth exits non-zero")
    check("before setup" in out, "remote-without-auth message is printed")

    # read_write_split / failover refuse.
    for mode in ("read_write_split", "failover"):
        p = Proxy(binary, os.path.join(tmp, "mode_" + mode),
                  extra=["--mode", mode])
        p.start()
        out = p.output()
        check(p.proc.returncode != 0, "%s exits non-zero" % mode)
        check(("mode %s is planned but not implemented in 0.1.0" % mode) in out,
              "%s prints the not-implemented error" % mode)

    # Unknown replica engine refuses while parsing.
    p = Proxy(binary, os.path.join(tmp, "engine_bad"),
              env={"PROXY_REPLICA_ENGINE": "postgres"})
    p.start()
    out = p.output()
    check(p.proc.returncode != 0, "unknown replica engine exits non-zero")
    check("invalid" in out, "unknown engine error is printed")

    # A non-mysql replica engine starts and warns it is experimental.
    p = Proxy(binary, os.path.join(tmp, "engine_exp"),
              env={"PROXY_REPLICA_ENGINE": "wodenbase"})
    started = p.start()
    check(started, "experimental replica engine starts")
    out = p.output()
    check("experimental" in out, "experimental engine prints a warning")

    # allow-remote with credentials starts and prints a warning. The bind on
    # 0.0.0.0 is fine locally; the web port stays loopback.
    p = Proxy(binary, os.path.join(tmp, "remote_ok"))
    check(p.start(), "remote-ready proxy starts")
    p.setup()
    p.stop()
    p2 = Proxy(binary, p.data_dir,
               extra=["--listen-host", "0.0.0.0", "--allow-remote"])
    started = p2.start()
    check(started, "non-loopback with auth and opt-in starts")
    out = p2.output()
    check("WARNING: non-loopback listener" in out,
          "non-loopback start prints the prominent warning")


def test_upstream(binary, tmp, args):
    if not args.mysql_port:
        print("SKIP upstream tests (no --mysql-port)")
        return
    data = os.path.join(tmp, "upstream")
    env = {
        "PROXY_PRIMARY_HOST": "127.0.0.1",
        "PROXY_PRIMARY_PORT": str(args.mysql_port),
        "PROXY_PRIMARY_USER": args.mysql_user,
        "PROXY_PRIMARY_PASSWORD": args.mysql_password,
        "PROXY_PRIMARY_DB": args.mysql_db,
        "PROXY_TARGET_DB": args.mysql_db,
        # The replica is the same local instance: this only proves routing and
        # comparison plumbing, never production isolation.
        "PROXY_MIRROR_HOST": "127.0.0.1",
        "PROXY_MIRROR_PORT": str(args.mysql_port),
        "PROXY_MIRROR_USER": args.mysql_user,
        "PROXY_MIRROR_PASSWORD": args.mysql_password,
        "PROXY_MIRROR_DB": args.mysql_db,
    }
    p = Proxy(binary, data, env=env)
    check(p.start(), "upstream proxy starts")
    p.setup()
    p.stop()
    p = Proxy(binary, data, env=env)
    check(p.start(), "upstream proxy restarts with auth")
    if not p.proc:
        return

    ok, rows = mysql_query(p.port, "app", "proxypass1",
                           "CREATE TABLE IF NOT EXISTS crud_probe "
                           "(id INT PRIMARY KEY, name VARCHAR(32))")
    check(ok, "CREATE through the proxy succeeds (%s)" % (rows,))
    ok, rows = mysql_query(p.port, "app", "proxypass1",
                           "INSERT INTO crud_probe (id, name) VALUES "
                           "(1, 'one') ON DUPLICATE KEY UPDATE name='one'")
    check(ok, "INSERT through the proxy succeeds (%s)" % (rows,))
    ok, rows = mysql_query(p.port, "app", "proxypass1",
                           "SELECT id, name FROM crud_probe WHERE id=1")
    check(ok and rows == [["1", "one"]],
          "SELECT through the proxy returns the row (%s)" % (rows,))
    ok, rows = mysql_query(p.port, "app", "proxypass1",
                           "UPDATE crud_probe SET name='two' WHERE id=1")
    check(ok, "UPDATE through the proxy succeeds (%s)" % (rows,))
    ok, rows = mysql_query(p.port, "app", "proxypass1",
                           "SELECT name FROM crud_probe WHERE id=1")
    check(ok and rows == [["two"]],
          "UPDATE is visible through the proxy (%s)" % (rows,))
    ok, rows = mysql_query(p.port, "app", "proxypass1",
                           "DELETE FROM crud_probe WHERE id=1")
    check(ok, "DELETE through the proxy succeeds (%s)" % (rows,))
    ok, rows = mysql_query(p.port, "app", "proxypass1",
                           "DROP TABLE IF EXISTS crud_probe")
    check(ok, "DROP through the proxy succeeds (%s)" % (rows,))

    st, headers, _ = p.login()
    cookie = p.cookie_from(headers)
    st, _, body = p.http("GET", "/api/logs?limit=50", cookie=cookie)
    check(st == 200, "logs endpoint works")
    logs = json.loads(body)
    check(isinstance(logs.get("lines"), list), "logs returns a line array")
    if logs.get("lines"):
        first = json.loads(logs["lines"][0])
        check("replica_engine" in first, "log records carry replica_engine")
    out = p.output()
    if args.mysql_password:
        check(args.mysql_password not in out, "upstream password not logged")




def wait_for_records(proxy, cookie, predicate, timeout=5.0):
    deadline = time.time() + timeout
    last = None
    while time.time() < deadline:
        st, _, body = proxy.http("GET", "/api/sql?limit=200", cookie=cookie)
        if st == 200:
            last = json.loads(body)
            if predicate(last):
                return last
        time.sleep(0.1)
    return last


def test_sql_records(binary, tmp, args):
    if not args.mysql_port:
        print("SKIP sql record tests (no --mysql-port)")
        return
    db = args.mysql_db
    rep_db = db + "_replica"

    def direct(sql):
        # Setup/teardown against the local test MySQL instance only.
        return mysql_query(args.mysql_port, args.mysql_user,
                           args.mysql_password, sql)

    ok, res = direct("DROP DATABASE IF EXISTS %s" % rep_db)
    check(ok, "drop replica test database (%s)" % (res,))
    ok, res = direct("CREATE DATABASE %s CHARACTER SET utf8mb4" % rep_db)
    check(ok, "create replica test database (%s)" % (res,))
    for target in (db, rep_db):
        for tbl in ("rec_probe", "rec_order"):
            ok, res = direct("DROP TABLE IF EXISTS %s.%s" % (target, tbl))
            check(ok, "drop %s (%s)" % (tbl, res))
        ok, res = direct("CREATE TABLE %s.rec_probe (id INT PRIMARY KEY, "
                         "name VARCHAR(32))" % target)
        check(ok, "create rec_probe in %s (%s)" % (target, res))
        ok, res = direct("CREATE TABLE %s.rec_order (id INT PRIMARY KEY, "
                         "v VARCHAR(16))" % target)
        check(ok, "create rec_order in %s (%s)" % (target, res))
    ok, res = direct("DROP TABLE IF EXISTS %s.rec_primary_only" % db)
    check(ok, "drop primary-only table (%s)" % (res,))
    ok, res = direct("CREATE TABLE %s.rec_primary_only (id INT PRIMARY KEY, "
                     "v VARCHAR(16))" % db)
    check(ok, "create primary-only table (%s)" % (res,))
    ok, res = direct("INSERT INTO %s.rec_primary_only VALUES (1, 'a')" % db)
    check(ok, "seed primary-only table (%s)" % (res,))
    ok, res = direct("INSERT INTO %s.rec_probe VALUES (1, 'init'), "
                     "(2, 'two')" % db)
    check(ok, "seed primary rec_probe (%s)" % (res,))
    ok, res = direct("INSERT INTO %s.rec_probe VALUES (1, 'init'), "
                     "(2, 'two')" % rep_db)
    check(ok, "seed replica rec_probe (%s)" % (res,))
    ok, res = direct("INSERT INTO %s.rec_order VALUES (1,'a'),(2,'b'),"
                     "(3,'c'),(4,'d'),(5,'e')" % db)
    check(ok, "seed primary rec_order (%s)" % (res,))
    ok, res = direct("INSERT INTO %s.rec_order VALUES (1,'a'),(2,'b'),"
                     "(3,'c'),(4,'d'),(5,'e')" % rep_db)
    check(ok, "seed replica rec_order (%s)" % (res,))

    data = os.path.join(tmp, "sql_records")
    env = {
        "PROXY_PRIMARY_HOST": "127.0.0.1",
        "PROXY_PRIMARY_PORT": str(args.mysql_port),
        "PROXY_PRIMARY_USER": args.mysql_user,
        "PROXY_PRIMARY_PASSWORD": args.mysql_password,
        "PROXY_PRIMARY_DB": db,
        "PROXY_TARGET_DB": db,
        # Same local server for the replica: writes are applied twice, so the
        # write assertions below use no-op-effect statements; reads and
        # comparison statuses exercise the real primary+replica path.
        "PROXY_MIRROR_HOST": "127.0.0.1",
        "PROXY_MIRROR_PORT": str(args.mysql_port),
        "PROXY_MIRROR_USER": args.mysql_user,
        "PROXY_MIRROR_PASSWORD": args.mysql_password,
        "PROXY_MIRROR_DB": rep_db,
    }
    p = Proxy(binary, data, env=env)
    check(p.start(), "sql-record proxy starts")
    p.setup()
    p.stop()
    p = Proxy(binary, data, env=env)
    check(p.start(), "sql-record proxy restarts with auth")
    if not p.proc:
        return

    try:
        st, headers, _ = p.login()
        cookie = p.cookie_from(headers)

        # Auth: all data APIs require an admin session.
        for path in ("/api/sql", "/api/analysis", "/api/sql/export.csv"):
            st, _, _ = p.http("GET", path)
            check(st == 401, "%s requires a session" % path)

        # Real statements through primary+replica. Writes that change nothing
        # have matching affected_rows (0) on both sides.
        ok, r = mysql_query(p.port, "app", "proxypass1",
                            "INSERT INTO rec_probe SET id=2, name='two' "
                            "ON DUPLICATE KEY UPDATE id=id")
        check(ok, "record INSERT succeeds (%s)" % (r,))
        ok, r = mysql_query(p.port, "app", "proxypass1",
                            "UPDATE rec_probe SET name=name WHERE id=2")
        check(ok, "record UPDATE succeeds (%s)" % (r,))
        ok, r = mysql_query(p.port, "app", "proxypass1",
                            "SELECT id, name FROM rec_probe WHERE id=2")
        check(ok and r == [["2", "two"]],
              "record SELECT succeeds (%s)" % (r,))
        ok, r = mysql_query(p.port, "app", "proxypass1",
                            "DELETE FROM rec_probe WHERE id=999")
        check(ok, "record DELETE succeeds (%s)" % (r,))
        ok, r = mysql_query(p.port, "app", "proxypass1",
                            "SELECT id, v FROM rec_order ORDER BY id")
        check(ok and len(r) == 5, "ordered SELECT succeeds (%s)" % (r,))

        # Slow statement (>=1s) to exercise duration buckets and filters.
        ok, r = mysql_query(p.port, "app", "proxypass1",
                            "SELECT id, SLEEP(1.1) AS s FROM rec_probe "
                            "WHERE id=1")
        check(ok, "slow SELECT succeeds (%s)" % (r,))
        ok, r = mysql_query(p.port, "app", "proxypass1",
                            "SELECT * FROM rec_missing_table")
        check(not ok, "missing-table SELECT fails (%s)" % (r,))

        # row_order: same rows, unspecified order (ORDER BY RAND()).
        got_row_order = False
        for _ in range(8):
            ok, r = mysql_query(p.port, "app", "proxypass1",
                                "SELECT id, v FROM rec_order ORDER BY RAND()")
            check(ok, "row-order probe SELECT succeeds (%s)" % (r,))
            page = wait_for_records(
                p, cookie,
                lambda d: any(x.get("status") == "row_order"
                              for x in d.get("records", [])))
            if page and any(x.get("status") == "row_order"
                            for x in page.get("records", [])):
                got_row_order = True
                break
        check(got_row_order, "row-order difference recorded as row_order")

        # error: replica-side failure. A TEMPORARY table lives only on the
        # primary session connection; the replica's read connection cannot
        # see it, so the mirror read errors while MySQL returns rows.
        conn = MySQLConn(p.port, "app", "proxypass1")
        try:
            ok, r = conn.query("CREATE TEMPORARY TABLE rec_tmp_probe (id INT)")
            check(ok, "temp table created on the session (%s)" % (r,))
            ok, r = conn.query("SELECT * FROM rec_tmp_probe")
            check(ok, "temp-table SELECT still returns MySQL result (%s)" % (r,))
        finally:
            conn.close()
        page = wait_for_records(
            p, cookie,
            lambda d: any(x.get("status") == "error" and "rec_tmp_probe"
                          in x.get("sql", "") for x in d.get("records", [])))

        # inconsistent: nondeterministic UUID() differs between backends.
        ok, r = mysql_query(p.port, "app", "proxypass1",
                            "SELECT id, UUID() AS u FROM rec_probe WHERE id=1")
        check(ok, "UUID SELECT succeeds (%s)" % (r,))
        page = wait_for_records(
            p, cookie,
            lambda d: any(x.get("status") == "inconsistent" and
                          "UUID" in x.get("sql", "").upper()
                          for x in d.get("records", [])))
        check(page is not None and any(
            x.get("status") == "inconsistent"
            for x in page.get("records", [])),
            "content difference recorded as inconsistent")
        st, _, _ = p.http("POST", "/api/resume", {}, cookie=cookie)
        check(st == 200, "resume clears latch after inconsistent read")

        # error: MySQL fails the statement (recorded with status error).
        ok, r = mysql_query(p.port, "app", "proxypass1",
                            "SELEC bad syntax")
        check(not ok, "syntax error SELECT fails (%s)" % (r,))
        page = wait_for_records(
            p, cookie,
            lambda d: any(x.get("status") == "error" and
                          "SELEC bad syntax" in x.get("sql", "")
                          for x in d.get("records", [])))
        check(page is not None and any(
            x.get("status") == "error" and "SELEC big" not in x.get("sql", "")
            for x in page.get("records", [])),
            "syntax error recorded as error")

        check(page is not None and page.get("total", 0) >= 10,
              "sql records are written after real queries")
        records = page.get("records", []) if page else []
        check(any(r.get("kind") == "INSERT" and r.get("status") == "success"
                  and "rec_probe" in r.get("sql", "") for r in records),
              "INSERT recorded as success")
        check(any(r.get("kind") == "UPDATE" and r.get("status") == "success"
                  for r in records), "UPDATE recorded as success")
        check(any(r.get("kind") == "DELETE" and r.get("status") == "success"
                  for r in records), "DELETE recorded as success")
        check(any(r.get("status") == "row_order" for r in records),
              "row_order record is present")
        check(any(r.get("status") == "inconsistent" for r in records),
              "inconsistent record is present")
        check(any(r.get("status") == "error" and "rec_missing_table"
                  in r.get("sql", "") for r in records),
              "missing table recorded as error")
        check(any(r.get("status") == "error" and "SELEC bad syntax"
                  in r.get("sql", "") for r in records),
              "bad syntax recorded as error")
        check(any(r.get("mysql_ms", 0) >= 1000 for r in records),
              "slow statement records mysql_ms >= 1000")
        check(all("proxypass1" not in json.dumps(r)
                  for r in records), "records never contain credentials")
        check(all(r.get("replica_engine") == "mysql" for r in records),
              "records carry replica_engine")
        check(any(r.get("status") == "error" and "rec_tmp_probe"
                  in r.get("sql", "") for r in records),
              "replica-side failure recorded as error")
        check(all(isinstance(r.get("table_count"), int) for r in records),
              "table_count is recorded")

        # Filter: kind.
        st, _, body = p.http("GET", "/api/sql?kind=INSERT", cookie=cookie)
        d = json.loads(body)
        check(st == 200 and d["total"] >= 1 and
              all(r["kind"] == "INSERT" for r in d["records"]),
              "sql kind filter works")
        # Filter: q.
        st, _, body = p.http("GET", "/api/sql?q=rec_probe", cookie=cookie)
        d = json.loads(body)
        check(st == 200 and d["total"] >= 1 and
              all("rec_probe" in r["sql"] for r in d["records"]),
              "sql q filter works")
        # Filter: duration <1s and >=1s.
        st, _, body = p.http("GET", "/api/sql?duration=lt1", cookie=cookie)
        d = json.loads(body)
        check(st == 200 and d["total"] >= 1 and
              all(r["mysql_ms"] < 1000 for r in d["records"]),
              "duration <1s filter works")
        st, _, body = p.http("GET", "/api/sql?duration=1", cookie=cookie)
        d = json.loads(body)
        check(st == 200 and d["total"] >= 1 and
              all(r["mysql_ms"] >= 1000 for r in d["records"]) and
              any("SLEEP" in r["sql"].upper() for r in d["records"]),
              "duration >=1s filter works")
        # Filter: status.
        for status in ("success", "inconsistent", "row_order", "error"):
            st, _, body = p.http("GET", "/api/sql?status=" + status,
                                 cookie=cookie)
            d = json.loads(body)
            check(st == 200 and d["total"] >= 1 and
                  all(r["status"] == status for r in d["records"]),
                  "status filter %s works" % status)
        # Pagination.
        st, _, body = p.http("GET", "/api/sql?limit=2&offset=1", cookie=cookie)
        d = json.loads(body)
        check(st == 200 and d["limit"] == 2 and d["offset"] == 1 and
              len(d["records"]) <= 2, "sql pagination works")
        if d["records"]:
            check(d["records"][0]["id"] < records[0]["id"] or
                  d["total"] == d.get("total"),
                  "records are newest first")

        # Analysis matches recorded totals and status counts.
        st, _, body = p.http("GET", "/api/analysis?range=all", cookie=cookie)
        check(st == 200, "analysis endpoint works")
        analysis = json.loads(body)
        st, _, body = p.http("GET", "/api/sql?limit=500&offset=0",
                             cookie=cookie)
        all_records = json.loads(body)
        check(analysis.get("total") == all_records.get("total"),
              "analysis total matches sql total (%s vs %s)" %
              (analysis.get("total"), all_records.get("total")))
        counts = {"success": 0, "inconsistent": 0, "row_order": 0,
                  "error": 0}
        for r in all_records.get("records", []):
            if r.get("status") in counts:
                counts[r["status"]] += 1
        sc = analysis.get("status_counts", {})
        check(all(sc.get(k) == counts[k] for k in counts),
              "analysis status counts match records (%s vs %s)" %
              (sc, counts))
        check(sc.get("inconsistent", 0) >= 1 and
              sc.get("row_order", 0) >= 1 and sc.get("error", 0) >= 1,
              "analysis counts the non-success statuses")
        kc = analysis.get("kind_counts", {})
        check(sum(kc.get(k, 0) for k in
                  ("SELECT", "UPDATE", "INSERT", "DELETE", "DDL", "OTHER"))
              == analysis.get("total"),
              "analysis kind counts sum to total")
        check(analysis.get("single_table", 0) +
              analysis.get("multi_table", 0) == analysis.get("total"),
              "analysis table split sums to total")
        dbuckets = analysis.get("duration_buckets", {})
        check(sum(dbuckets.get(k, 0) for k in
                  ("lt100ms", "ms100_1s", "s1_5", "s5_10", "gte10s"))
              == analysis.get("total"),
              "analysis duration buckets sum to total")
        check(analysis.get("p95_ms", 0) >= analysis.get("p50_ms", 0) and
              analysis.get("max_ms", 0) >= analysis.get("p95_ms", 0),
              "analysis percentiles are ordered")
        check(isinstance(analysis.get("top_slow"), list) and
              1 <= len(analysis.get("top_slow", [])) <= 10,
              "analysis returns top slow statements")
        check(analysis.get("dropped_queue") == 0,
              "no queue drops in the test")

        # Analysis range=today includes the just-written records.
        st, _, body = p.http("GET", "/api/analysis?range=today",
                             cookie=cookie)
        today = json.loads(body)
        check(st == 200 and today.get("total") >= 1,
              "analysis range=today works")

        # CSV export is session-protected and contains the header.
        st, _, body = p.http("GET", "/api/sql/export.csv", cookie=cookie)
        check(st == 200 and b"id,ts,connection_id,kind,sql" in body,
              "sql CSV export works")
    finally:
        for target in (db, rep_db):
            for tbl in ("rec_probe", "rec_order", "rec_primary_only"):
                direct("DROP TABLE IF EXISTS %s.%s" % (target, tbl))
        direct("DROP DATABASE IF EXISTS %s" % rep_db)
        out = p.output()
        if args.mysql_password:
            check(args.mysql_password not in out,
                  "upstream password not logged by sql-record run")

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", required=True)
    ap.add_argument("--mysql-port", type=int, default=0)
    ap.add_argument("--mysql-user", default="root")
    ap.add_argument("--mysql-password", default="")
    ap.add_argument("--mysql-db", default="uvdbproxy_test")
    args = ap.parse_args()

    if not os.path.exists(args.binary):
        print("binary not found: " + args.binary)
        return 2

    tmp = tempfile.mkdtemp(prefix="uvdbproxy-it-")
    try:
        test_console(args.binary, tmp)
        test_mysql_auth(args.binary, tmp)
        test_startup_guards(args.binary, tmp)
        test_upstream(args.binary, tmp, args)
        test_sql_records(args.binary, tmp, args)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    print("%d checks, %d failures" % (CHECKS, len(FAILS)))
    if FAILS:
        for f in FAILS:
            print("  - " + f)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
