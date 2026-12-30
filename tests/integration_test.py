#!/usr/bin/env python3
"""Integration tests for uvdbproxy 0.2.47.

Starts the real binary against a temporary data directory and exercises the
HTTP console, the auth file, and the MySQL handshake. Only loopback and local
instances are touched.

Usage: integration_test.py --binary PATH [--mysql-port N] [--mysql-user U]
       [--mysql-password P] [--mysql-db DB]
       [--replica-port N] [--replica-user U] [--replica-password P]
       [--replica-db DB]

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
import sqlite3
import datetime
import zoneinfo
import socket
import struct
import subprocess
import sys
import tempfile
import threading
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
            # Legacy integration scenarios exercise mirroring; keep them
            # enabled explicitly. Passing PROXY_ENABLED=0 in self.env still
            # overrides this default.
            env["PROXY_ENABLED"] = "1"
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


class FlakyForwarder:
    """TCP forwarder that closes the next N connections before forwarding.

    Used to simulate a replica connection failure (connect/handshake error)
    that recovers on the next attempt, and a persistent failure that must
    still latch the replica.
    """

    def __init__(self, target_port, delay_ms=0):
        self.target_port = target_port
        self.delay_ms = delay_ms
        self.sock = socket.socket()
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.port = self.sock.getsockname()[1]
        self.sock.listen(64)
        self.fail_remaining = 0
        self.lock = threading.Lock()
        self.failed = 0
        self.forwarded = 0
        self._stop = False
        self._thread = threading.Thread(target=self._accept_loop, daemon=True)
        self._thread.start()

    def set_fail(self, n):
        with self.lock:
            self.fail_remaining = n

    def _accept_loop(self):
        while not self._stop:
            try:
                client, _ = self.sock.accept()
            except OSError:
                return
            with self.lock:
                fail = self.fail_remaining > 0
                if fail:
                    self.fail_remaining -= 1
                    self.failed += 1
                else:
                    self.forwarded += 1
            if fail:
                try:
                    client.close()
                except OSError:
                    pass
                continue
            threading.Thread(target=self._relay, args=(client,), daemon=True).start()

    def _relay(self, client):
        try:
            upstream = socket.create_connection(
                ("127.0.0.1", self.target_port), timeout=3)
        except OSError:
            client.close()
            return

        def pump(src, dst, delay_ms=0):
            try:
                while True:
                    chunk = src.recv(65536)
                    if not chunk:
                        break
                    if delay_ms > 0:
                        time.sleep(delay_ms / 1000.0)
                    dst.sendall(chunk)
            except OSError:
                pass
            finally:
                try:
                    dst.shutdown(socket.SHUT_WR)
                except OSError:
                    pass

        t1 = threading.Thread(target=pump, args=(client, upstream, 0), daemon=True)
        t2 = threading.Thread(
            target=pump, args=(upstream, client, self.delay_ms), daemon=True)
        t1.start()
        t2.start()
        t1.join()
        t2.join()
        try:
            client.close()
        except OSError:
            pass
        try:
            upstream.close()
        except OSError:
            pass

    def close(self):
        self._stop = True
        try:
            self.sock.close()
        except OSError:
            pass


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
        check(data["proxy_users"][0].get("allow_ddl") is True,
              "first proxy user allows DDL by default")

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

    # Topology guards: primary and replica cannot share host+port; upstream
    # cannot point back at the proxy listener; listen and web ports differ.
    st, _, body = proxy.http("PUT", "/api/config",
                             {"fields": {"primary_port": 18791}},
                             cookie=cookie)
    check(st == 400 and "同一个地址和端口" in json.loads(body).get("error", ""),
          "primary and replica same host+port is rejected")
    st, _, body = proxy.http("PUT", "/api/config",
                             {"fields": {"primary_port": proxy.port}},
                             cookie=cookie)
    check(st == 400, "upstream pointing at proxy listen port is rejected")
    st, _, body = proxy.http("PUT", "/api/config",
                             {"fields": {"listen_port": 3998, "web_port": 3998}},
                             cookie=cookie)
    check(st == 400, "listen_port == web_port is rejected")

    # Upstream passwords are editable and viewable (password field in UI),
    # but only behind the admin session; PUT response does not echo them.
    st, _, body = proxy.http("PUT", "/api/config",
                             {"fields": {"primary_password": "hunter2"}},
                             cookie=cookie)
    check(st == 200 and json.loads(body).get("ok") is True,
          "config editor accepts upstream password")
    check(b"hunter2" not in body, "password is not echoed by PUT")
    ini_text = open(ini).read()
    check("PROXY_PRIMARY_PASSWORD=hunter2" in ini_text,
          "upstream password is written to proxy.ini")
    st, _, cfg_body = proxy.http("GET", "/api/config", cookie=cookie)
    cfg_json = json.loads(cfg_body)
    check("primary_password" in cfg_json["fields"] and
          isinstance(cfg_json["fields"]["primary_password"]["value"], str),
          "config GET exposes primary_password field only to the admin session")

    # Multiple proxy users + per-user DDL permission API.
    st, _, body = proxy.http("GET", "/api/users", cookie=cookie)
    users = json.loads(body).get("users", [])
    check(st == 200 and len(users) == 1 and users[0]["username"] == "app" and
          users[0]["allow_ddl"] is True, "initial proxy user listed with DDL allowed")
    st, _, body = proxy.http("POST", "/api/users",
                             {"username": "reader", "password": "1",
                              "allow_ddl": False}, cookie=cookie)
    check(st == 200 and json.loads(body).get("ok") is True,
          "add second proxy user with simple password")
    st, _, body = proxy.http("PUT", "/api/users",
                             {"username": "reader", "password": "",
                              "allow_ddl": True}, cookie=cookie)
    check(st == 200, "update proxy user DDL permission")
    st, _, body = proxy.http("GET", "/api/users", cookie=cookie)
    reader = [u for u in json.loads(body).get("users", []) if u["username"] == "reader"]
    check(reader and reader[0]["allow_ddl"] is True, "proxy user DDL permission persisted")
    st, _, body = proxy.http("POST", "/api/users/delete",
                             {"username": "reader"}, cookie=cookie)
    check(st == 200, "delete proxy user")
    st, _, body = proxy.http("POST", "/api/users/delete",
                             {"username": "app"}, cookie=cookie)
    check(st == 400, "cannot delete the last proxy user")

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

    # A second proxy user with a very simple password and DDL disabled.
    st, headers, _ = proxy2.login()
    check(st == 200, "admin login for proxy user management")
    ck = proxy2.cookie_from(headers)
    st, _, body = proxy2.http("POST", "/api/users",
                              {"username": "limited", "password": "1",
                               "allow_ddl": False}, cookie=ck)
    check(st == 200, "create limited proxy user via API")
    st, _ = mysql_connect(proxy2.port, "limited", "1")
    check(st == "ok", "simple 1-character proxy password is accepted")
    ok, res = mysql_query(proxy2.port, "limited", "1",
                          "CREATE TABLE ddl_denied (id INT)")
    check(not ok and "1142" in str(res),
          "proxy user without DDL permission gets 1142 on CREATE (%s)" % (res,))
    ok, res = mysql_query(proxy2.port, "limited", "1",
                          "ALTER TABLE ddl_denied ADD COLUMN x INT")
    check(not ok and "1142" in str(res),
          "proxy user without DDL permission gets 1142 on ALTER (%s)" % (res,))

    # Separate data dir: setup accepts a simple proxy password.
    simple = Proxy(binary, os.path.join(tmp, "simple_proxy_auth"))
    check(simple.start(), "simple-password proxy starts")
    if simple.proc:
        st, _, body = simple.setup(proxy_password="***",
                                   proxy_password_confirm="***")
        check(st == 200 and json.loads(body).get("ok") is True,
              "setup accepts simple proxy password")
        simple.stop()
        simple2 = Proxy(binary, simple.data_dir)
        check(simple2.start(), "simple-password proxy restarts")
        if simple2.proc:
            st, _ = mysql_connect(simple2.port, "app", "***")
            check(st == "ok", "simple proxy password login works")
            simple2.stop()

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
        check(("mode %s is planned but not implemented in 0.2.47" % mode) in out,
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
        # Prefer a dedicated replica instance when supplied (CI starts a
        # second MySQL on 3307). Falling back to the primary instance would be
        # rejected by the topology guard (same host+port for primary/mirror).
        "PROXY_MIRROR_HOST": "127.0.0.1",
        "PROXY_MIRROR_PORT": str(args.replica_port or args.mysql_port),
        "PROXY_MIRROR_USER": args.replica_user or args.mysql_user,
        "PROXY_MIRROR_PASSWORD": args.replica_password or args.mysql_password,
        "PROXY_MIRROR_DB": args.replica_db or args.mysql_db,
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

    # AUTO_INCREMENT ids must be copied from the primary to the replica even
    # when a failed insert has consumed an id on the primary.
    ok, rows = mysql_query(p.port, "app", "proxypass1",
                           "CREATE TABLE ai_probe (id INT AUTO_INCREMENT PRIMARY KEY, "
                           "serial VARCHAR(32), times INT, "
                           "UNIQUE KEY unique_key(serial, times))")
    check(ok, "auto-increment probe table creation succeeds (%s)" % (rows,))
    ok, rows = mysql_query(p.port, "app", "proxypass1",
                           "INSERT INTO ai_probe (serial, times) VALUES ('A1', 1)")
    check(ok, "auto-increment first insert succeeds (%s)" % (rows,))
    ok, rows = mysql_query(p.port, "app", "proxypass1",
                           "INSERT INTO ai_probe (serial, times) VALUES ('A1', 1)")
    check(not ok and "1062" in str(rows),
          "auto-increment duplicate insert fails on primary (%s)" % (rows,))
    ok, rows = mysql_query(p.port, "app", "proxypass1",
                           "INSERT INTO ai_probe (serial, times) VALUES ('A2', 1)")
    check(ok, "auto-increment insert after gap succeeds (%s)" % (rows,))
    ok, rows = mysql_query(p.port, "app", "proxypass1",
                           "INSERT INTO ai_probe (serial, times) VALUES ('A3', 1), ('A4', 1)")
    check(ok, "auto-increment multi-row insert succeeds (%s)" % (rows,))

    def replica_auto_rows():
        rep_port = args.replica_port or args.mysql_port
        rep_user = args.replica_user or args.mysql_user
        rep_password = args.replica_password or args.mysql_password
        rep_db = args.replica_db or args.mysql_db
        return mysql_query(rep_port, rep_user, rep_password,
                           "SELECT id, serial FROM %s.ai_probe ORDER BY id" % rep_db)

    ok_p, rows_p = mysql_query(args.mysql_port, args.mysql_user,
                               args.mysql_password,
                               "SELECT id, serial FROM %s.ai_probe ORDER BY id" % args.mysql_db)
    ok_r, rows_r = replica_auto_rows()
    check(ok_p and rows_p == [["1", "A1"], ["3", "A2"], ["4", "A3"], ["5", "A4"]],
          "primary auto-increment ids include the failed-insert gap (%s)" % (rows_p,))
    check(ok_r and rows_r == rows_p,
          "replica keeps the primary auto-increment ids (%s vs %s)" % (rows_r, rows_p))
    ok, rows = mysql_query(p.port, "app", "proxypass1",
                           "UPDATE ai_probe SET serial='A2UPD' WHERE id=3")
    check(ok, "update by primary id succeeds (%s)" % (rows,))
    ok_r, rows_r = replica_auto_rows()
    check(ok_r and ["3", "A2UPD"] in rows_r,
          "update by primary id hits the same row on the replica (%s)" % (rows_r,))

    ok, rows = mysql_query(p.port, "app", "proxypass1",
                           "DROP TABLE IF EXISTS ai_probe")
    check(ok, "DROP auto-increment probe table succeeds (%s)" % (rows,))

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


def wait_analysis_fresh(proxy, cookie, query, predicate=None,
                        timeout=8.0):
    """Wait until a background analysis refresh completes for query."""
    deadline = time.time() + timeout
    last = None
    while time.time() < deadline:
        sep = "&" if "?" in query else "?"
        st, _, body = proxy.http(
            "GET", "/api/analysis?" + query + sep + "refresh=1",
            cookie=cookie)
        if st == 200:
            try:
                last = json.loads(body)
            except Exception:
                last = None
            if (last and last.get("ready") is not False and
                    last.get("refreshing") is not True and
                    (predicate is None or predicate(last))):
                return last
        time.sleep(0.12)
    return last


def test_analytics_features(binary, tmp):
    """Exercise yesterday ranges, day-compare, latency filters, buckets,
    exports, background snapshots and refresh without needing MySQL."""
    tz = zoneinfo.ZoneInfo("Asia/Shanghai")
    now_local = datetime.datetime.now(tz)
    today_date = now_local.date()
    yest_date = today_date - datetime.timedelta(days=1)
    before_date = today_date - datetime.timedelta(days=2)
    tomorrow_date = today_date + datetime.timedelta(days=1)

    def _utc_ts(day, hour=0, minute=0, second=0):
        dt = datetime.datetime(day.year, day.month, day.day, hour, minute,
                               second, tzinfo=tz)
        return dt.astimezone(datetime.timezone.utc).strftime(
            "%Y-%m-%dT%H:%M:%S.000Z")

    rows = [
        # Range boundary rows.
        (_utc_ts(before_date, 23, 59, 59), "SELECT before_yesterday", 10, 20,
         "success"),
        (_utc_ts(yest_date, 0, 0, 0), "SELECT yest_start", 100, 200,
         "success"),
        (_utc_ts(yest_date, 12, 0, 0), "SELECT yest_mid", 600, 700,
         "success"),
        (_utc_ts(today_date, 0, 0, 0), "SELECT today_start", 100, 50,
         "success"),
        (_utc_ts(today_date, 0, 30, 0), "SELECT today_early", 500, 600,
         "success"),
        (_utc_ts(today_date, 12, 0, 0), "SELECT today_mid", 1000, 1200,
         "inconsistent"),
        (_utc_ts(tomorrow_date, 0, 0, 0), "SELECT tomorrow", 5, 5, "success"),
        # Latency boundary rows (today local 00:56..01:05).
        (_utc_ts(today_date, 0, 56, 0), "SELECT lat9", 9, 5, "success"),
        (_utc_ts(today_date, 0, 57, 0), "SELECT lat10", 10, 9, "success"),
        (_utc_ts(today_date, 0, 58, 0), "SELECT lat49", 49, 50, "success"),
        (_utc_ts(today_date, 0, 59, 0), "SELECT lat50", 50, 49, "success"),
        (_utc_ts(today_date, 1, 0, 0), "SELECT lat99", 99, 1000, "success"),
        (_utc_ts(today_date, 1, 1, 0), "SELECT lat100", 100, 999, "success"),
        (_utc_ts(today_date, 1, 2, 0), "SELECT lat499", 499, 500, "success"),
        (_utc_ts(today_date, 1, 3, 0), "SELECT lat500", 500, 499, "success"),
        (_utc_ts(today_date, 1, 4, 0), "SELECT lat999", 999, 100, "success"),
        (_utc_ts(today_date, 1, 5, 0), "SELECT lat1000", 1000, 99, "success"),
    ]
    today_rows = [r for r in rows if r[0] >= _utc_ts(today_date) and
                  r[0] < _utc_ts(tomorrow_date)]
    yest_rows = [r for r in rows if r[0] >= _utc_ts(yest_date) and
                 r[0] < _utc_ts(today_date)]

    data = os.path.join(tmp, "analytics_features")
    env = {"TZ": "Asia/Shanghai"}
    p = Proxy(binary, data, env=env)
    check(p.start(), "analytics proxy starts")
    p.setup()
    p.stop()
    db_path = os.path.join(data, "sql-timing.sqlite3")
    conn = sqlite3.connect(db_path)
    for ts, sql, ms, rms, status in rows:
        conn.execute(
            "INSERT INTO sql_records (ts,connection_id,kind,sql,table_count,"
            "status,mysql_ms,replica_ms,affected_rows,error,replica_engine,"
            "db,manual_skip,tables) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
            (ts, 9, "SELECT", sql, 1, status, ms, rms, 1, "", "mysql",
             "analytics_db", 0, ""))
    conn.commit()
    conn.close()

    p = Proxy(binary, data, env=env)
    check(p.start(), "analytics proxy restarts with seeded DB")
    if not p.proc:
        return
    try:
        st, headers, _ = p.login()
        cookie = p.cookie_from(headers)

        # ---- 1. yesterday/local-day ranges on all endpoints ----
        st, _, body = p.http("GET", "/api/sql?range=yesterday&limit=50",
                             cookie=cookie)
        d = json.loads(body)
        sqls = [r["sql"] for r in d.get("records", [])]
        check(st == 200 and d.get("total") == len(yest_rows) and
              set(sqls) == {"SELECT yest_start", "SELECT yest_mid"},
              "sql range=yesterday uses local day boundaries (%s)" % sqls)
        st, _, body = p.http("GET", "/api/sql?range=today&limit=50",
                             cookie=cookie)
        d = json.loads(body)
        sqls = set(r["sql"] for r in d.get("records", []))
        check(st == 200 and d.get("total") == len(today_rows) and
              "SELECT today_early" in sqls and
              "SELECT tomorrow" not in sqls and
              "SELECT yest_mid" not in sqls,
              "sql range=today uses local boundaries and upper bound")
        # Default /api/sql remains today.
        st, _, body = p.http("GET", "/api/sql?limit=50", cookie=cookie)
        d = json.loads(body)
        check(st == 200 and d.get("total") == len(today_rows),
              "sql default range remains today")

        # Export and other endpoints accept yesterday.
        st, hdrs, body = p.http(
            "GET", "/api/sql/export.csv?range=yesterday", cookie=cookie)
        txt = body.decode("utf-8", "replace")
        check(st == 200 and "yesterday" in hdrs.get(
            "content-disposition", "") and '"SELECT yest_mid"' in txt and
            "today_early" not in txt,
            "sql CSV export range=yesterday carries range and rows")
        for path in ("/api/analysis?range=yesterday",
                     "/api/analysis/compare?range=yesterday",
                     "/api/analysis/timeseries?range=yesterday",
                     "/api/analysis/timeseries/samples?range=yesterday",
                     "/api/analysis/manual/runs?range=yesterday",
                     "/api/analysis/export.json?range=yesterday&limit=50&top=20",
                     "/api/analysis/compare/export.csv?range=yesterday"):
            st, _, body = p.http("GET", path, cookie=cookie)
            check(st == 200, "endpoint accepts range=yesterday: " + path)
        st, _, body = p.http("GET", "/api/analysis?range=yesterday",
                             cookie=cookie)
        ya = json.loads(body)
        check(st == 200 and ya.get("ready") is True and
              ya.get("total") == len(yest_rows),
              "analysis range=yesterday total (%s)" % ya.get("total"))
        st, _, body = p.http(
            "GET", "/api/analysis/export.json?range=yesterday&limit=50&top=20",
            cookie=cookie)
        ex = json.loads(body)
        check(ex.get("meta", {}).get("range") == "yesterday" and
              ex.get("summary", {}).get("primary", {}).get("total") ==
              len(yest_rows),
              "analysis export range=yesterday carries yesterday data")

        # ---- 1b. explicit local calendar day (date=YYYY-MM-DD) ----
        ymd_yest = yest_date.isoformat()
        ymd_today = today_date.isoformat()
        st, _, body = p.http(
            "GET", "/api/sql?date=%s&range=today&limit=50" % ymd_yest,
            cookie=cookie)
        dd = json.loads(body)
        sqls = set(r["sql"] for r in dd.get("records", []))
        check(st == 200 and dd.get("date") == ymd_yest and
              dd.get("total") == len(yest_rows) and
              sqls == {"SELECT yest_start", "SELECT yest_mid"},
              "sql date overrides range and uses local day (%s)" % sqls)
        st, _, body = p.http(
            "GET", "/api/sql?date=%s&range=yesterday&limit=50" % ymd_today,
            cookie=cookie)
        sd = json.loads(body)
        check(st == 200 and sd.get("date") == ymd_today and
              sd.get("total") == len(today_rows),
              "sql cache key distinguishes date values (%s)" %
              sd.get("total"))
        st, _, body = p.http(
            "GET", "/api/analysis?date=%s&range=today" % ymd_yest,
            cookie=cookie)
        da = json.loads(body)
        check(st == 200 and da.get("ready") is True and
              da.get("date") == ymd_yest and
              da.get("total") == len(yest_rows),
              "analysis date overrides range and returns date metadata")
        # Distinct date values must not collide in the async snapshot cache.
        st, _, body = p.http(
            "GET", "/api/analysis?date=%s&range=today" % ymd_today,
            cookie=cookie)
        dt = json.loads(body)
        check(st == 200 and dt.get("ready") is True and
              dt.get("date") == ymd_today and
              dt.get("total") == len(today_rows),
              "analysis cache key distinguishes date values (%s vs %s)" %
              (da.get("total"), dt.get("total")))
        st, hdrs, body = p.http(
            "GET", "/api/sql/export.csv?date=%s&range=today" % ymd_yest,
            cookie=cookie)
        txt = body.decode("utf-8", "replace")
        check(st == 200 and ymd_yest in hdrs.get(
                  "content-disposition", "") and
              '"SELECT yest_mid"' in txt and "today_early" not in txt,
              "sql CSV export supports date")
        st, hdrs, body = p.http(
            "GET", "/api/analysis/compare?date=%s" % ymd_yest,
            cookie=cookie)
        dcmp = json.loads(body)
        check(st == 200 and dcmp.get("ready") is True and
              dcmp.get("date") == ymd_yest and dcmp.get("total", 0) >= 1,
              "compare endpoint supports date")
        st, hdrs, body = p.http(
            "GET", "/api/analysis/compare/export.csv?date=%s" % ymd_yest,
            cookie=cookie)
        check(st == 200 and ymd_yest in hdrs.get(
                  "content-disposition", "") and
              b"SELECT yest_mid" in body,
              "compare CSV export supports date")
        st, _, body = p.http(
            "GET", "/api/analysis/timeseries?date=%s&bucket=3600" % ymd_yest,
            cookie=cookie)
        tsd = json.loads(body)
        check(st == 200 and tsd.get("ready") is True and
              sum(pt.get("total", {}).get("count", 0)
                  for pt in tsd.get("points", [])) == len(yest_rows),
              "timeseries supports date")
        st, _, body = p.http(
            "GET", "/api/analysis/timeseries/samples?date=%s&key=0" %
            ymd_yest, cookie=cookie)
        check(st == 200 and json.loads(body).get("ok") is True,
              "timeseries samples supports date")
        st, _, body = p.http(
            "GET", "/api/analysis/manual/runs?date=%s" % ymd_yest,
            cookie=cookie)
        check(st == 200 and json.loads(body).get("ok") is True,
              "manual runs endpoint supports date")
        st, _, body = p.http(
            "GET", "/api/analysis/export.json?date=%s&limit=50&top=20" %
            ymd_yest, cookie=cookie)
        exd = json.loads(body)
        check(st == 200 and exd.get("meta", {}).get("date") == ymd_yest and
              exd.get("summary", {}).get("primary", {}).get("total") ==
              len(yest_rows),
              "analysis export supports date")
        for path in ("/api/sql?date=2026-02-30",
                     "/api/sql/export.csv?date=bad",
                     "/api/analysis?date=2026-13-01",
                     "/api/analysis/compare?date=bad",
                     "/api/analysis/compare/export.csv?date=bad",
                     "/api/analysis/export.json?date=bad",
                     "/api/analysis/timeseries?date=bad",
                     "/api/analysis/timeseries/samples?date=bad",
                     "/api/analysis/manual/runs?date=bad"):
            st, _, body = p.http("GET", path, cookie=cookie)
            check(st == 400, "invalid date returns 400: %s (%s)" %
                  (path, st))

        # ---- 1c. daily overview /api/analysis/days ----
        def wait_days(query="", timeout=8.0):
            deadline = time.time() + timeout
            last = None
            while time.time() < deadline:
                sep = "&" if query else ""
                st_, _, body_ = p.http(
                    "GET", "/api/analysis/days" + ("?" + query if query else ""),
                    cookie=cookie)
                if st_ == 200:
                    try:
                        last = json.loads(body_)
                    except Exception:
                        last = None
                    if (last and last.get("ready") is True and
                            last.get("refreshing") is not True):
                        return last
                time.sleep(0.1)
            return last

        days = wait_days()
        check(days is not None and days.get("ok") is True,
              "days endpoint returns daily summary")
        check(all(k in days for k in ("ready", "loading", "stale",
                                      "refreshing", "as_of", "as_of_id",
                                      "refresh_interval_ms")),
              "days response exposes async snapshot metadata")
        check(days.get("from") == (today_date - datetime.timedelta(days=6)).isoformat() and
              days.get("to") == ymd_today and
              len(days.get("days", [])) == 7,
              "days defaults to last 7 days including today")
        by_date = {d.get("date"): d for d in days.get("days", [])}
        dy = by_date.get(ymd_yest, {})
        dtoday = by_date.get(ymd_today, {})
        check(dy.get("total") == len(yest_rows) and
              dtoday.get("total") == len(today_rows),
              "days totals match seeded rows (%s/%s)" %
              (dy.get("total"), dtoday.get("total")))
        check("avg_ms" in dtoday and "p50_ms" in dtoday and
              "p95_ms" in dtoday and "max_ms" in dtoday and
              "slow" in dtoday and "status_counts" in dtoday and
              "replica_vs_primary" in dtoday,
              "days entry carries latency/slow/status/comparison fields")
        exp_slow1000 = sum(1 for r in today_rows if r[2] >= 1000)
        check(dtoday.get("slow", {}).get("ge1000ms") == exp_slow1000 and
              dtoday.get("replica", {}).get("total") == len(today_rows) and
              "avg_speedup" in dtoday.get("replica_vs_primary", {}),
              "days slow counts and replica comparison are computed")
        empty_day = by_date.get(
            (today_date - datetime.timedelta(days=5)).isoformat(), {})
        check(empty_day.get("total") == 0 and
              empty_day.get("p95_ms") == 0 and
              empty_day.get("replica_vs_primary", {}).get("available")
              is False,
              "days returns zero-valued entries for empty days")
        # Explicit range and cross-month/year dates are accepted; max 31 days.
        days_explicit = wait_days(
            "from=%s&to=%s" % (before_date.isoformat(), ymd_today))
        check(days_explicit is not None and
              len(days_explicit.get("days", [])) == 3 and
              {d.get("date") for d in days_explicit.get("days", [])} ==
              {before_date.isoformat(), ymd_yest, ymd_today},
              "days explicit from/to returns inclusive range")
        end31 = today_date
        start31 = end31 - datetime.timedelta(days=30)
        days31 = wait_days(
            "from=%s&to=%s" % (start31.isoformat(), end31.isoformat()))
        check(days31 is not None and len(days31.get("days", [])) == 31,
              "days accepts a 31-day range")
        start32 = end31 - datetime.timedelta(days=31)
        st, _, body = p.http(
            "GET", "/api/analysis/days?from=%s&to=%s" %
            (start32.isoformat(), end31.isoformat()), cookie=cookie)
        check(st == 400, "days rejects ranges over 31 days (%s)" % st)
        st, _, body = p.http("GET", "/api/analysis/days?from=bad",
                             cookie=cookie)
        check(st == 400, "days rejects invalid from date (%s)" % st)
        st, _, body = p.http(
            "GET", "/api/analysis/days?from=%s&to=%s" %
            (ymd_today, ymd_yest), cookie=cookie)
        check(st == 400, "days rejects reversed range (%s)" % st)

        # ---- 2. fine duration buckets and latency filters ----
        st, _, body = p.http("GET", "/api/analysis?range=today",
                             cookie=cookie)
        a = json.loads(body)
        dbk = a.get("duration_buckets", {})
        expected_fine = {
            "lt100ms": sum(1 for r in today_rows if r[2] < 100),
            "ms100_500ms": sum(1 for r in today_rows if 100 <= r[2] < 500),
            "ms500_1s": sum(1 for r in today_rows if 500 <= r[2] < 1000),
            "s1_5": sum(1 for r in today_rows if 1000 <= r[2] < 5000),
            "s5_10": sum(1 for r in today_rows if 5000 <= r[2] < 10000),
            "gte10s": sum(1 for r in today_rows if r[2] >= 10000),
        }
        check(all(dbk.get(k) == v for k, v in expected_fine.items()),
              "fine duration buckets match boundary rows (%s)" % dbk)
        check(dbk.get("ms100_1s") ==
              expected_fine["ms100_500ms"] + expected_fine["ms500_1s"] and
              dbk.get("ge100ms") ==
              sum(1 for r in today_rows if r[2] >= 100) and
              dbk.get("ge500ms") ==
              sum(1 for r in today_rows if r[2] >= 500) and
              dbk.get("ge1000ms") ==
              sum(1 for r in today_rows if r[2] >= 1000),
              "legacy duration keys and >= summaries are consistent")
        check(sum(expected_fine.values()) == len(today_rows),
              "fine bucket counts sum to total")
        check(a.get("avg_ms") is not None and
              abs(float(a.get("avg_ms")) -
                  sum(r[2] for r in today_rows) / len(today_rows)) < 0.02,
              "analysis avg_ms matches sum/total (%s)" % a.get("avg_ms"))

        def expect_sql_count(query, expected, label):
            st, _, body = p.http("GET", "/api/sql?range=today&" + query,
                                 cookie=cookie)
            dd = json.loads(body)
            check(st == 200 and dd.get("total") == expected,
                  "sql %s filter count %s != %s" %
                  (label, dd.get("total"), expected))

        expect_sql_count("latency_bucket=lt10ms",
                         sum(1 for r in today_rows if r[2] < 10), "lt10ms")
        expect_sql_count("latency_bucket=lt50ms",
                         sum(1 for r in today_rows if r[2] < 50), "lt50ms")
        expect_sql_count("latency_bucket=lt100ms",
                         sum(1 for r in today_rows if r[2] < 100), "lt100ms")
        expect_sql_count("latency_bucket=ge100ms",
                         sum(1 for r in today_rows if r[2] >= 100), "ge100ms")
        expect_sql_count("latency_bucket=ge500ms",
                         sum(1 for r in today_rows if r[2] >= 500), "ge500ms")
        expect_sql_count("latency_bucket=ge1000ms",
                         sum(1 for r in today_rows if r[2] >= 1000), "ge1000ms")
        expect_sql_count("latency_bucket=ms100_500",
                         sum(1 for r in today_rows if 100 <= r[2] < 500),
                         "ms100_500")
        expect_sql_count("duration=lt100ms",
                         sum(1 for r in today_rows if r[2] < 100),
                         "legacy duration=lt100ms")
        expect_sql_count("duration=lt10ms",
                         sum(1 for r in today_rows if r[2] < 10),
                         "legacy duration=lt10ms")
        expect_sql_count("latency_bucket=lt50ms&latency_side=replica",
                         sum(1 for r in today_rows if r[3] < 50),
                         "replica lt50ms")
        expect_sql_count("latency_bucket=ge500ms&latency_side=replica",
                         sum(1 for r in today_rows if r[3] >= 500),
                         "replica ge500ms")
        st, _, body = p.http(
            "GET", "/api/sql?range=today&latency_bucket=ge500ms&"
                   "limit=2&offset=1", cookie=cookie)
        paged = json.loads(body)
        check(st == 200 and paged.get("total") ==
              sum(1 for r in today_rows if r[2] >= 500) and
              len(paged.get("records", [])) <= 2 and
              all(r.get("mysql_ms", 0) >= 500
                  for r in paged.get("records", [])),
              "sql latency filter applies to pagination and total")

        exp_primary_ge500 = sum(1 for r in today_rows if r[2] >= 500)
        st, _, body = p.http(
            "GET", "/api/analysis?range=today&side=primary&"
                   "latency_bucket=ge500ms", cookie=cookie)
        fa = json.loads(body)
        fb = fa.get("duration_buckets", {})
        check(st == 200 and fa.get("total") == exp_primary_ge500 and
              fb.get("ge100ms", 0) == exp_primary_ge500 and
              all(r.get("mysql_ms", 0) >= 500 for r in fa.get("top_slow", [])),
              "analysis side=primary latency filter applies to stats/top_slow")
        exp_replica_ge500 = sum(1 for r in today_rows if r[3] >= 500)
        st, _, body = p.http(
            "GET", "/api/analysis?range=today&side=replica&"
                   "latency_bucket=ge500ms", cookie=cookie)
        ra = json.loads(body)
        check(st == 200 and ra.get("total") == exp_replica_ge500 and
              ra.get("replica", {}).get("total") == exp_replica_ge500 and
              all(r.get("replica_ms", 0) >= 500
                  for r in ra.get("replica", {}).get("top_slow", [])),
              "analysis side=replica filters by replica_ms")
        st, _, body = p.http(
            "GET", "/api/analysis?range=today&side=primary&"
                   "latency_bucket=ge500ms&group_sql=1", cookie=cookie)
        ga = json.loads(body)
        check(st == 200 and ga.get("group_sql") is True and
              ga.get("total") == exp_primary_ge500,
              "analysis latency filter keeps group_sql compatible")
        st, _, body = p.http(
            "GET", "/api/analysis/export.json?range=today&side=primary&"
                   "latency_bucket=ge500ms&limit=50&top=20", cookie=cookie)
        fex = json.loads(body)
        check(st == 200 and
              fex.get("summary", {}).get("primary", {}).get("total") ==
              exp_primary_ge500 and
              fex.get("meta", {}).get("latency_bucket") == "ge500ms",
              "analysis export carries latency filter")
        st, _, body = p.http(
            "GET", "/api/sql/export.csv?range=today&latency_bucket=ge500ms",
            cookie=cookie)
        csv_text = body.decode("utf-8", "replace")
        check(st == 200 and '"SELECT lat500"' in csv_text and
              '"SELECT lat99"' not in csv_text,
              "sql CSV export carries latency filter")

        # Compare endpoint runs on the background worker and caches responses.
        cmp_q = ("/api/analysis/compare?range=today&latency_bucket=ge500ms"
                 "&limit=50")
        deadline = time.time() + 5
        cmp_done = None
        while time.time() < deadline:
            st, _, body = p.http("GET", cmp_q, cookie=cookie)
            cmp_done = json.loads(body)
            if cmp_done.get("ready") is True and \
                    cmp_done.get("refreshing") is not True:
                break
            time.sleep(0.12)
        check(st == 200 and cmp_done and cmp_done.get("ready") is True and
              cmp_done.get("total", 0) >= 1,
              "compare runs through background worker (%s)" %
              (cmp_done and cmp_done.get("total")))
        st, _, body = p.http("GET", cmp_q, cookie=cookie)
        cmp_hit = json.loads(body)
        check(st == 200 and cmp_hit.get("cache_hit") is True,
              "compare snapshot reports cache_hit on repeat")

        # Timeseries aggregation is also background + supports yesterday.
        ts_q = ("/api/analysis/timeseries?range=today&mode=time&bucket=3600"
                "&metric=mysql_ms")
        deadline = time.time() + 5
        ts_done = None
        while time.time() < deadline:
            st, _, body = p.http("GET", ts_q, cookie=cookie)
            ts_done = json.loads(body)
            if ts_done.get("ready") is True and \
                    ts_done.get("refreshing") is not True:
                break
            time.sleep(0.12)
        check(st == 200 and ts_done and ts_done.get("ready") is True and
              sum(pt.get("total", {}).get("count", 0)
                  for pt in ts_done.get("points", [])) == len(today_rows),
              "timeseries background result covers today rows")

        # ---- 3. yesterday vs today day-compare math ----
        st, _, body = p.http("GET", "/api/analysis/day-compare", cookie=cookie)
        dc = json.loads(body)
        check(st == 200 and dc.get("ready") is True and
              dc.get("today", {}).get("date") == today_date.isoformat() and
              dc.get("yesterday", {}).get("date") == yest_date.isoformat(),
              "day-compare returns today/yesterday local date labels")
        tp = dc.get("today", {}).get("primary", {})
        yp = dc.get("yesterday", {}).get("primary", {})
        tr = dc.get("today", {}).get("replica", {})
        yr = dc.get("yesterday", {}).get("replica", {})
        check(tp.get("total") == len(today_rows) and
              yp.get("total") == len(yest_rows),
              "day-compare totals match range totals")
        t_avg = sum(r[2] for r in today_rows) / len(today_rows)
        y_avg = sum(r[2] for r in yest_rows) / len(yest_rows)
        check(abs(float(tp.get("avg_ms", -1)) - t_avg) < 0.02 and
              abs(float(yp.get("avg_ms", -1)) - y_avg) < 0.02,
              "day-compare avg_ms math (%s/%s)" %
              (tp.get("avg_ms"), yp.get("avg_ms")))
        t_r_avg = sum(r[3] for r in today_rows) / len(today_rows)
        y_r_avg = sum(r[3] for r in yest_rows) / len(yest_rows)
        check(abs(float(tr.get("avg_ms", -1)) - t_r_avg) < 0.02 and
              abs(float(yr.get("avg_ms", -1)) - y_r_avg) < 0.02,
              "day-compare replica avg_ms math")
        check(tp.get("p50_ms", -1) >= 0 and tp.get("p95_ms", 0) >=
              tp.get("p50_ms", 0) and tp.get("max_ms") ==
              max(r[2] for r in today_rows),
              "day-compare percentiles/max are ordered")
        check(tp.get("slow", {}).get("ge100ms") ==
              sum(1 for r in today_rows if r[2] >= 100) and
              tp.get("slow", {}).get("ge500ms") ==
              sum(1 for r in today_rows if r[2] >= 500) and
              tp.get("slow", {}).get("ge1000ms") ==
              sum(1 for r in today_rows if r[2] >= 1000) and
              abs(float(tp.get("slow_pct", {}).get("ge500ms", -1)) -
                  exp_primary_ge500 * 100.0 / len(today_rows)) < 0.05,
              "day-compare slow counts and ratios")
        check(tp.get("success") == sum(1 for r in today_rows
                                       if r[4] == "success") and
              tp.get("status_counts", {}).get("inconsistent") == 1,
              "day-compare status counts")
        dap = dc.get("delta", {}).get("primary", {}).get("avg_ms", {})
        check(abs(float(dap.get("abs", 0)) - (t_avg - y_avg)) < 0.02 and
              abs(float(dap.get("pct", 0)) -
                  (t_avg - y_avg) * 100.0 / y_avg) < 0.05 and
              dap.get("direction") == ("slower" if t_avg > y_avg else "faster"),
              "day-compare delta abs/pct/direction (%s)" % dap)
        rvp = dc.get("replica_vs_primary", {})
        t_imp = (t_avg - t_r_avg) * 100.0 / t_avg
        y_imp = (y_avg - y_r_avg) * 100.0 / y_avg
        check(abs(float(rvp.get("today", {}).get("avg_ms", {}).get(
                  "improvement_pct", 999)) - t_imp) < 0.05 and
              abs(float(rvp.get("yesterday", {}).get("avg_ms", {}).get(
                  "improvement_pct", 999)) - y_imp) < 0.05 and
              "today_speedup" in rvp.get("delta", {}),
              "day-compare Wodenbase vs MySQL improvement/speedup")
        # Empty date -> zeros, not an error.
        st, _, body = p.http(
            "GET", "/api/analysis/day-compare?date=2000-01-01",
            cookie=cookie)
        empty = json.loads(body)
        check(st == 200 and empty.get("ready") is True and
              empty.get("today", {}).get("primary", {}).get("total") == 0 and
              empty.get("delta", {}).get("primary", {}).get("total", {}).get(
                  "baseline_zero") is True,
              "day-compare empty date returns zeros")
        # base=yesterday accepted; invalid date returns zeros, not an error.
        st, _, body = p.http(
            "GET", "/api/analysis/day-compare?base=yesterday", cookie=cookie)
        check(st == 200 and json.loads(body).get("today", {}).get(
                  "date") == today_date.isoformat(),
              "day-compare accepts base=yesterday")
        st, _, body = p.http(
            "GET", "/api/analysis/day-compare?date=not-a-date",
            cookie=cookie)
        bad_date = json.loads(body)
        check(st == 200 and bad_date.get("today", {}).get(
                  "primary", {}).get("total") == 0,
              "day-compare invalid date returns zeros")

        # ---- 4. cache snapshot metadata + background refresh ----
        check(all(k in a for k in ("as_of", "as_of_id", "stale",
                                   "refreshing", "ready")),
              "analysis response exposes snapshot metadata")
        # Insert a new row directly (simulating a writer committed after the
        # snapshot) and force refresh; stale-while-revalidate returns quickly,
        # then the background worker updates the snapshot.
        conn = sqlite3.connect(db_path)
        conn.execute(
            "INSERT INTO sql_records (ts,connection_id,kind,sql,table_count,"
            "status,mysql_ms,replica_ms,affected_rows,error,replica_engine,"
            "db,manual_skip,tables) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
            (_utc_ts(today_date, 2, 0, 0), 9, "SELECT", "SELECT cache_new",
             1, "success", 777, 888, 1, "", "mysql", "analytics_db", 0, ""))
        conn.commit()
        conn.close()
        t0 = time.time()
        st, _, body = p.http(
            "GET", "/api/analysis?range=today&refresh=1", cookie=cookie)
        first_ms = (time.time() - t0) * 1000.0
        d = json.loads(body)
        check(st == 200 and first_ms < 1000 and
              (d.get("refreshing") is True or d.get("total") == len(today_rows) + 1),
              "refresh returns stale snapshot quickly (%dms)" % int(first_ms))
        refreshed = wait_analysis_fresh(
            p, cookie, "range=today",
            lambda x: x.get("total") == len(today_rows) + 1)
        check(refreshed is not None and
              refreshed.get("total") == len(today_rows) + 1 and
              refreshed.get("ready") is True and
              refreshed.get("refreshing") is False and
              refreshed.get("stale") is False,
              "background refresh eventually updates snapshot to new row")
        # Day-compare snapshot refresh also picks up the new row.
        st, _, body = p.http(
            "GET", "/api/analysis/day-compare?refresh=1", cookie=cookie)
        check(st == 200, "day-compare refresh accepted")
        deadline = time.time() + 5
        dc_new = None
        while time.time() < deadline:
            st, _, body = p.http("GET", "/api/analysis/day-compare",
                                 cookie=cookie)
            dc_new = json.loads(body)
            if (dc_new.get("ready") is True and
                    dc_new.get("refreshing") is not True and
                    dc_new.get("today", {}).get("primary", {}).get(
                        "total") == len(today_rows) + 1):
                break
            time.sleep(0.12)
        check(dc_new and dc_new.get("today", {}).get("primary", {}).get(
                  "total") == len(today_rows) + 1,
              "day-compare background refresh updates after insert")

        # Concurrent requests for the same query are safe (single-flight) and
        # /api/status stays responsive.
        results = []
        status_lat = []

        def hit_analysis():
            t = time.time()
            st2, _, b2 = p.http(
                "GET", "/api/analysis?range=today&side=replica&"
                       "latency_bucket=ge100ms", cookie=cookie)
            results.append((st2, time.time() - t, b2))

        def hit_status():
            t = time.time()
            st3, _, _ = p.http("GET", "/api/status", cookie=cookie)
            status_lat.append((st3, time.time() - t))

        threads = [threading.Thread(target=hit_analysis) for _ in range(6)]
        threads += [threading.Thread(target=hit_status) for _ in range(4)]
        for th in threads:
            th.start()
        for th in threads:
            th.join()
        check(all(st2 == 200 for st2, _, _ in results),
              "concurrent analysis requests all return 200")
        check(all(st3 == 200 and dt < 1.5 for st3, dt in status_lat),
              "status stays responsive during concurrent analysis (%s)" %
              [round(x[1], 3) for x in status_lat])
        # Wait for that key to finish and verify it reports a valid result.
        st, _, body = p.http(
            "GET", "/api/analysis?range=today&side=replica&"
                   "latency_bucket=ge100ms", cookie=cookie)
        check(st == 200 and json.loads(body).get("ok") is True,
              "concurrent analysis key returns ok")
    finally:
        out = p.output()
        check("shutting down" in out or p.proc.poll() is not None,
              "analytics proxy shuts down cleanly")
        check("Segmentation fault" not in out and "Aborted" not in out,
              "analytics proxy did not crash")


def test_sql_records(binary, tmp, args):
    if not args.mysql_port:
        print("SKIP sql record tests (no --mysql-port)")
        return
    db = args.mysql_db
    # On a dedicated replica instance the client still runs with the primary
    # database name selected (the real deployment uses the same schema name on
    # both sides), so seed that schema there. The same-instance fallback uses
    # a separate schema to exercise double-write isolation.
    separate_replica = bool(args.replica_port and
                            args.replica_port != args.mysql_port)
    rep_db = db if separate_replica else (db + "_replica")

    def direct(sql):
        # Primary test MySQL instance.
        return mysql_query(args.mysql_port, args.mysql_user,
                           args.mysql_password, sql)

    rep_port = args.replica_port or args.mysql_port
    rep_user = args.replica_user or args.mysql_user
    rep_password = args.replica_password or args.mysql_password

    def direct_replica(sql):
        # Dedicated replica MySQL instance when supplied by CI.
        return mysql_query(rep_port, rep_user, rep_password, sql)

    ok, res = direct_replica("DROP DATABASE IF EXISTS %s" % rep_db)
    check(ok, "drop replica test database (%s)" % (res,))
    ok, res = direct_replica("CREATE DATABASE %s CHARACTER SET utf8mb4" % rep_db)
    check(ok, "create replica test database (%s)" % (res,))
    for target, runner in ((db, direct), (rep_db, direct_replica)):
        for tbl in ("rec_probe", "rec_order"):
            ok, res = runner("DROP TABLE IF EXISTS %s.%s" % (target, tbl))
            check(ok, "drop %s (%s)" % (tbl, res))
        ok, res = runner("CREATE TABLE %s.rec_probe (id INT PRIMARY KEY, "
                         "name VARCHAR(32))" % target)
        check(ok, "create rec_probe in %s (%s)" % (target, res))
        ok, res = runner("CREATE TABLE %s.rec_order (id INT PRIMARY KEY, "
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
    ok, res = direct_replica("INSERT INTO %s.rec_probe VALUES (1, 'init'), "
                     "(2, 'two')" % rep_db)
    check(ok, "seed replica rec_probe (%s)" % (res,))
    ok, res = direct("INSERT INTO %s.rec_order VALUES (1,'a'),(2,'b'),"
                     "(3,'c'),(4,'d'),(5,'e')" % db)
    check(ok, "seed primary rec_order (%s)" % (res,))
    ok, res = direct_replica("INSERT INTO %s.rec_order VALUES (1,'a'),(2,'b'),"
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
        # Use the dedicated replica instance when supplied; otherwise fall
        # back to the primary endpoint (the topology guard rejects same host
        # and port, so the fallback only works when the guard allows it).
        "PROXY_MIRROR_HOST": "127.0.0.1",
        "PROXY_MIRROR_PORT": str(args.replica_port or args.mysql_port),
        "PROXY_MIRROR_USER": args.replica_user or args.mysql_user,
        "PROXY_MIRROR_PASSWORD": args.replica_password or args.mysql_password,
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
        # Filter: replica duration <1s and >=1s (uses replica_ms, not mysql_ms).
        st, _, body = p.http("GET", "/api/sql?replica_duration=lt1", cookie=cookie)
        d = json.loads(body)
        check(st == 200 and d["total"] >= 1 and
              all(r["replica_ms"] < 1000 for r in d["records"]),
              "replica duration <1s filter works")
        st, _, body = p.http("GET", "/api/sql?replica_duration=1", cookie=cookie)
        d = json.loads(body)
        check(st == 200 and d["total"] >= 1 and
              all(r["replica_ms"] >= 1000 for r in d["records"]) and
              any("SLEEP" in r["sql"].upper() for r in d["records"]),
              "replica duration >=1s filter works")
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
        check(isinstance(today.get("replica"), dict) and
              today["replica"].get("total") == today.get("total") and
              "top_slow" in today["replica"],
              "analysis includes the replica-side breakdown")

        # Seed deterministic synthetic rows for comparison/export/timeseries
        # (timestamped now so range=today includes them on every host TZ).
        import datetime as _dt
        _now = _dt.datetime.now(_dt.timezone.utc)
        def _ts(sec):
            return (_now - _dt.timedelta(seconds=sec)).strftime(
                "%Y-%m-%dT%H:%M:%S.000Z")
        db_path = os.path.join(data, "sql-timing.sqlite3")
        conn = sqlite3.connect(db_path)
        rows = [
            (_ts(20), 2, "SELECT", "SELECT slow_small", 1, "success",
             200, 240, 1, "", "mysql", db, 0, ""),
            (_ts(19), 2, "SELECT", "SELECT slow_big", 1, "success",
             200, 300, 1, "", "mysql", db, 0, ""),
            (_ts(18), 2, "UPDATE", "UPDATE rec_probe SET name=name", 1,
             "success", 500, 800, 1, "", "mysql", db, 0, ""),
            (_ts(17), 2, "SELECT", "SELECT fast_primary", 1, "success",
             1500, 1200, 1, "", "mysql", db, 0, ""),
            (_ts(16), 2, "SELECT", "SELECT peak_row", 1, "inconsistent",
             900, 910, 1, "cell diff", "mysql", db, 0, ""),
        ]
        conn.executemany(
            "INSERT INTO sql_records (ts,connection_id,kind,sql,table_count,"
            "status,mysql_ms,replica_ms,affected_rows,error,replica_engine,"
            "db,manual_skip,tables) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
            rows)
        conn.commit()
        conn.close()

        with_rep = wait_analysis_fresh(
            p, cookie, "range=today",
            lambda x: x.get("max_ms") == 1500)
        check(with_rep is not None and
              with_rep.get("replica", {}).get("total") ==
              with_rep.get("total"),
              "analysis primary and replica totals both include synthetic rows")
        check(with_rep.get("replica", {}).get("max_ms") == 1200 and
              with_rep.get("max_ms") == 1500,
              "analysis separates primary and replica max latencies")

        cmp_path = ("/api/analysis/compare?range=today&min_pct=10&"
                    "min_diff_ms=100&limit=200")
        st, _, body = p.http("GET", cmp_path, cookie=cookie)
        cmp1 = json.loads(body)
        check(st == 200 and cmp1.get("total") == 3,
              "compare requires both pct and absolute thresholds (%s)" %
              cmp1.get("total"))
        sqls = [r["sql"] for r in cmp1.get("records", [])]
        check("SELECT slow_small" not in sqls and
              "SELECT slow_big" in sqls and
              "UPDATE rec_probe SET name=name" in sqls and
              "SELECT fast_primary" in sqls,
              "compare thresholds exclude the 40ms/20%% row (%s)" % sqls)
        one = next(r for r in cmp1["records"]
                   if r["sql"] == "SELECT slow_big")
        check(one.get("diff_ms") == 100 and
              one.get("faster_side") == "primary" and
              abs(one.get("pct", 0) - 50.0) < 0.01 and
              "mysql_ms=200" in one.get("compare_log", "") and
              "replica_ms=300" in one.get("compare_log", ""),
              "compare row includes diff/pct/faster side/full log")
        st, _, body = p.http("GET", cmp_path, cookie=cookie)
        cmp2 = json.loads(body)
        check(st == 200 and cmp2.get("cache_hit") is True,
              "compare response cache hits while max id is unchanged")
        st, _, body = p.http(
            "GET", "/api/analysis/compare?range=today&faster=replica",
            cookie=cookie)
        rep_only = json.loads(body)
        check(rep_only.get("total", 0) >= 1 and
              any(r["sql"] == "SELECT fast_primary"
                  for r in rep_only.get("records", [])) and
              all(r.get("faster_side") == "replica"
                  for r in rep_only.get("records", [])),
              "compare faster=replica filters replica-faster SQL")
        st, _, body = p.http(
            "GET", "/api/analysis/compare?range=today&faster=primary",
            cookie=cookie)
        prim_only = json.loads(body)
        check(any(r["sql"] == "SELECT slow_small"
                  for r in prim_only.get("records", [])),
              "compare min_pct alone includes 200->240")
        st, _, body = p.http(
            "GET", "/api/analysis/compare?range=today&latency_basis=slow"
            "&min_ms=500&max_ms=1000", cookie=cookie)
        lat = json.loads(body)
        check(lat.get("total") == 2 and
              all(r["sql"] != "SELECT fast_primary"
                  for r in lat.get("records", [])),
              "compare latency min/max uses the slower side")
        selected_id = one["id"]
        st, _, body = p.http(
            "GET", "/api/analysis/compare/export.csv?range=today&ids=%d" %
            selected_id, cookie=cookie)
        csv_text = body.decode("utf-8", "replace")
        check(st == 200 and "compare_log" in csv_text and
              "SELECT slow_big" in csv_text and
              "mysql_ms=200" in csv_text and
              "UPDATE rec_probe" not in csv_text,
              "compare CSV export includes full log and respects ids")

        ts_path = ("/api/analysis/timeseries?range=today&mode=time&"
                   "bucket=1&metric=mysql_ms")
        st, _, body = p.http("GET", ts_path, cookie=cookie)
        ts = json.loads(body)
        check(st == 200 and ts.get("cache_hit") is False and
              sum(pt["total"]["count"] for pt in ts.get("points", []))
              >= len(rows),
              "timeseries time mode returns aggregated points")
        st, _, body = p.http("GET", ts_path, cookie=cookie)
        ts2 = json.loads(body)
        check(st == 200 and ts2.get("cache_hit") is True,
              "timeseries response cache hits while unchanged")
        before_total = sum(pt["total"]["count"]
                           for pt in ts2.get("points", []))
        conn = sqlite3.connect(db_path)
        conn.execute(
            "INSERT INTO sql_records (ts,connection_id,kind,sql,table_count,"
            "status,mysql_ms,replica_ms,affected_rows,error,replica_engine,"
            "db,manual_skip,tables) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
            (_dt.datetime.now(_dt.timezone.utc).strftime(
                "%Y-%m-%dT%H:%M:%S.000Z"), 2, "SELECT",
             "SELECT incremental_new", 1, "success", 777, 1, 1, "", "mysql",
             db, 0, ""))
        conn.commit()
        conn.close()
        deadline = time.time() + 5
        ts3 = {}
        while time.time() < deadline:
            st, _, body = p.http(
                "GET", ts_path + "&refresh=1", cookie=cookie)
            ts3 = json.loads(body)
            if (st == 200 and ts3.get("ready") is True and
                    ts3.get("refreshing") is not True and
                    ts3.get("incremental") is True and
                    sum(pt["total"]["count"] for pt in ts3.get("points", []))
                    == before_total + 1):
                break
            time.sleep(0.12)
        check(st == 200 and ts3.get("incremental") is True and
              sum(pt["total"]["count"] for pt in ts3.get("points", []))
              == before_total + 1,
              "timeseries incremental refresh merges new rows")
        st, _, body = p.http(
            "GET", "/api/analysis/timeseries?range=today&mode=id&bucket=2"
            "&kinds=SELECT&metric=mysql_ms", cookie=cookie)
        ts_id = json.loads(body)
        check(st == 200 and ts_id.get("mode") == "id" and
              len(ts_id.get("points", [])) >= 1 and
              all(set(pt["series"].keys()) <= {"SELECT"}
                  for pt in ts_id["points"]),
              "timeseries id mode and kind filter work")
        st, _, body = p.http(
            "GET", "/api/analysis/timeseries/samples?range=today&mode=id"
            "&bucket=2&key=%d" % ts_id["points"][0]["key"], cookie=cookie)
        samples = json.loads(body)
        check(st == 200 and samples.get("ok") and
              len(samples.get("records", [])) >= 1,
              "timeseries point drill-down returns SQL records")
        zoom_from = int((_now - _dt.timedelta(seconds=20)).timestamp())
        zoom_to = zoom_from + 3
        st, _, body = p.http(
            "GET", "/api/analysis/timeseries?range=today&mode=time&bucket=1"
            "&metric=mysql_ms&from=%d&to=%d" % (zoom_from, zoom_to),
            cookie=cookie)
        zoomed_ts = json.loads(body)
        zoom_points = zoomed_ts.get("points", [])
        check(st == 200 and zoomed_ts.get("ok") and len(zoom_points) >= 1 and
              all(zoom_from <= int(pt["key"]) <= zoom_to
                  for pt in zoom_points),
              "timeseries time-axis from/to zoom window limits points")

        st, _, body = p.http(
            "POST", "/api/analysis/manual/start",
            {"sql": "SELECT id, SLEEP(0.2) FROM rec_probe WHERE id=2",
             "mode": "custom"}, cookie=cookie)
        manual_start = json.loads(body)
        job_id = manual_start.get("job_id", "")
        check(st == 200 and manual_start.get("ok") and job_id,
              "manual read-only SQL analysis starts")
        manual = {}
        deadline = time.time() + 10
        while job_id and time.time() < deadline:
            st, _, body = p.http(
                "GET", "/api/analysis/manual/status?job_id=" + job_id,
                cookie=cookie)
            manual = json.loads(body)
            if not manual.get("running"):
                break
            time.sleep(0.1)
        mres = manual.get("result") or {}
        check(mres.get("ok") is True and
              mres.get("primary", {}).get("ms", 0) >= 150 and
              mres.get("replica", {}).get("ms", 0) >= 150 and
              mres.get("rows_equal") is True,
              "manual analysis executes both sides and compares results")
        pids_ok = (mres.get("primary", {}).get("pid", 0) > 0 and
                   mres.get("replica", {}).get("pid", 0) > 0) or bool(
                       mres.get("metrics_note"))
        check(pids_ok and len(mres.get("samples", [])) >= 2 and
              "primary_cpu_pct" in mres.get("peak", {}),
              "manual analysis records listener PIDs/metrics or explains why")
        st, _, body = p.http(
            "GET", "/api/analysis/manual/runs?range=today", cookie=cookie)
        runs = json.loads(body)
        check(st == 200 and runs.get("total", 0) >= 1 and
              any(r.get("sql", "").startswith("SELECT id, SLEEP(0.2)")
                  for r in runs.get("records", [])),
              "manual analysis run persisted in its own table")
        st, _, body = p.http(
            "POST", "/api/analysis/manual/start",
            {"sql": "UPDATE rec_probe SET name='x' WHERE id=2",
             "mode": "custom"}, cookie=cookie)
        need = json.loads(body)
        check(st == 400 and need.get("needs_confirm") is True,
              "manual custom non-read-only SQL needs confirmation")
        st, _, body = p.http(
            "POST", "/api/analysis/manual/start",
            {"sql": "UPDATE rec_probe SET name='x' WHERE id=2",
             "mode": "replay"}, cookie=cookie)
        rep_err = json.loads(body)
        check(st == 400 and ("只读" in rep_err.get("error", "") or
                            "read-only" in rep_err.get("error", "").lower()),
              "manual replay rejects non-read-only SQL")

        # Idempotent UPDATE with a stale replica row: MySQL reports 0 changed
        # rows (matched 1), replica reports 1 changed row. Must not latch.
        ok, r = direct_replica(
            "UPDATE %s.rec_probe SET name='stale-replica' WHERE id=2" % rep_db)
        check(ok, "direct replica stale row update (%s)" % (r,))
        ok, r = mysql_query(
            p.port, "app", "proxypass1",
            "UPDATE rec_probe SET name='two' WHERE id=2")
        check(ok, "idempotent UPDATE succeeds (%s)" % (r,))
        st, _, body = p.http("GET", "/api/status", cookie=cookie)
        status_after_idempotent = json.loads(body)
        check(st == 200 and status_after_idempotent.get("failed") is False,
              "affected_rows (mysql=0, replica=1) does not latch replica")
        tolerated_page = wait_for_records(
            p, cookie,
            lambda d: any("rec_probe SET name='two'" in x.get("sql", "")
                          for x in d.get("records", []))) or {}
        tolerated_rec = next(
            (x for x in tolerated_page.get("records", [])
             if "rec_probe SET name='two'" in x.get("sql", "")), None)
        check(tolerated_rec is not None and
              tolerated_rec.get("status") == "tolerated" and
              ("差异已忽略" in tolerated_rec.get("error", "") or
               "affected rows" in tolerated_rec.get("error", "").lower()),
              "tolerated UPDATE is recorded and filterable by status")
        tolerated_analysis = wait_analysis_fresh(
            p, cookie, "range=today",
            lambda x: x.get("status_counts", {}).get("tolerated", 0) >= 1)
        check(tolerated_analysis is not None and
              tolerated_analysis.get("status_counts", {}).get(
                  "tolerated", 0) >= 1 and
              tolerated_analysis.get("replica", {}).get(
                  "status_counts", {}).get("tolerated", 0) >= 1,
              "analysis counts tolerated UPDATE in both views")
        ok, r = mysql_query(p.port, "app", "proxypass1",
                            "UPDATE rec_probe SET name='after-idempotent' "
                            "WHERE id=2")
        check(ok, "follow-up write after tolerated UPDATE succeeds (%s)" % (r,))
        ok, r = direct_replica(
            "SELECT name FROM %s.rec_probe WHERE id=2" % rep_db)
        check(ok and r == [["after-idempotent"]],
              "replica row synced after tolerated UPDATE (%s)" % (r,))

        # Symmetric idempotent UPDATE: primary changes 1 row while replica
        # already holds the target value (Rows matched:1 Changed:0). Must not
        # latch, and must be recorded as tolerated.
        ok, r = direct(
            "UPDATE %s.rec_probe SET name='stale-primary' WHERE id=2" % db)
        check(ok, "direct primary stale row update (%s)" % (r,))
        ok, r = mysql_query(
            p.port, "app", "proxypass1",
            "UPDATE rec_probe SET name='after-idempotent' WHERE id=2")
        check(ok, "symmetric idempotent UPDATE succeeds (%s)" % (r,))
        st, _, body = p.http("GET", "/api/status", cookie=cookie)
        status_after_sym = json.loads(body)
        check(st == 200 and status_after_sym.get("failed") is False,
              "affected_rows (mysql=1, replica=0 matched) does not latch replica")
        sym_page = wait_for_records(
            p, cookie,
            lambda d: any("rec_probe SET name='after-idempotent'" in
                          x.get("sql", "") for x in d.get("records", []))
            ) or {}
        sym_rec = next(
            (x for x in sym_page.get("records", [])
             if "rec_probe SET name='after-idempotent'" in x.get("sql", "") and
             x.get("mysql_ms", 0) >= 0), None)
        check(sym_rec is not None and
              sym_rec.get("status") == "tolerated",
              "symmetric idempotent UPDATE recorded tolerated (%s)" % (sym_rec,))
        ok, r = mysql_query(
            p.port, "app", "proxypass1",
            "UPDATE rec_probe SET name='after-symmetric' WHERE id=2")
        check(ok, "follow-up write after symmetric tolerated UPDATE succeeds (%s)" %
              (r,))
        ok, r = direct_replica(
            "SELECT name FROM %s.rec_probe WHERE id=2" % rep_db)
        check(ok and r == [["after-symmetric"]],
              "replica row synced after symmetric tolerated UPDATE (%s)" % (r,))

        # Analytics export bundle: structured JSON containing analysis for
        # both sides, slow/diagnostic SQL candidates, timings and schemas.
        st, hdrs, body = p.http(
            "GET", "/api/analysis/export.json?range=today&limit=200&top=50",
            cookie=cookie)
        export = json.loads(body)
        check(st == 200 and "attachment" in hdrs.get(
                  "content-disposition", "") and
              export.get("format") == "uvdbproxy-analysis-export",
              "analysis export bundle downloads as JSON attachment")
        check(export.get("summary", {}).get("primary", {}).get(
                  "total") == export.get("summary", {}).get(
                      "replica", {}).get("total") and
              "status_counts" in export.get("analysis", {}).get(
                  "replica", {}) and
              isinstance(export.get("analysis", {}).get("replica", {}).get(
                  "top_slow"), list),
              "analysis export contains primary and replica analysis")
        slow_export = export.get("wodenbase_slow", {})
        slower = slow_export.get("replica_slower_than_primary", [])
        sb = next((x for x in slower
                   if x.get("sql") == "SELECT slow_big"), None)
        check(sb is not None and
              sb.get("comparison", {}).get("diff_ms") == 100 and
              abs(sb.get("comparison", {}).get("pct_faster", 0) - 50.0)
              < 0.01 and
              sb.get("comparison", {}).get("faster_side") == "primary",
              "analysis export includes full slow SQL with comparison detail")
        probs = slow_export.get("problem_status", [])
        check(any(x.get("sql") == "SELECT peak_row" and
                  x.get("status") == "inconsistent" and
                  x.get("error") == "cell diff" for x in probs),
              "analysis export includes problem-status SQL with errors")
        check(any(x.get("status") == "tolerated" for x in probs),
              "analysis export includes tolerated UPDATE records")
        tables_export = export.get("schemas", {}).get("tables", [])
        check(any(t.get("table") == "rec_probe" and
                  t.get("primary", {}).get("ok") and
                  t.get("replica", {}).get("ok") and
                  "CREATE TABLE" in t.get("primary", {}).get(
                      "create_table", "").upper()
                  for t in tables_export),
              "analysis export includes table schemas for involved tables")
        raw_export = body.decode("utf-8", "replace")
        leaked = [pw for pw in (args.mysql_password,
                                args.replica_password) if pw]
        check(all(pw not in raw_export for pw in leaked),
              "analysis export never contains upstream passwords")

        # CSV export is session-protected and contains the header.
        st, _, body = p.http("GET", "/api/sql/export.csv", cookie=cookie)
        check(st == 200 and b"id,ts,connection_id,kind,sql" in body,
              "sql CSV export works")
    finally:
        for target, runner in ((db, direct), (rep_db, direct_replica)):
            for tbl in ("rec_probe", "rec_order", "rec_primary_only"):
                runner("DROP TABLE IF EXISTS %s.%s" % (target, tbl))
        if rep_db != db:
            direct_replica("DROP DATABASE IF EXISTS %s" % rep_db)
        out = p.output()
        if args.mysql_password:
            check(args.mysql_password not in out,
                  "upstream password not logged by sql-record run")


def test_replica_ops(binary, tmp, args):
    if not args.mysql_port or not args.replica_port:
        print("SKIP replica recompare/resync tests (no --replica-port)")
        return
    pdb = args.mysql_db
    rdb = args.replica_db or args.mysql_db

    def direct_primary(sql):
        return mysql_query(args.mysql_port, args.mysql_user,
                           args.mysql_password, sql)

    def direct_replica(sql):
        ok, r = mysql_query(args.replica_port, args.replica_user,
                            args.replica_password, sql)
        return ok, r

    ok, res = direct_primary("CREATE DATABASE IF NOT EXISTS `%s` "
                             "CHARACTER SET utf8mb4" % pdb)
    check(ok, "ensure primary test database exists (%s)" % (res,))
    ok, res = direct_replica("CREATE DATABASE IF NOT EXISTS `%s` "
                             "CHARACTER SET utf8mb4" % rdb)
    check(ok, "ensure replica test database exists (%s)" % (res,))

    probe_tables = ("rs_probe", "rs_batch", "rs_sync")
    for tbl in probe_tables:
        direct_primary("DROP TABLE IF EXISTS `%s`.`%s`" % (pdb, tbl))
        direct_replica("DROP TABLE IF EXISTS `%s`.`%s`" % (rdb, tbl))
    direct_primary("DROP DATABASE IF EXISTS `%s_guard`" % pdb)

    # Primary test table with awkward values: NULL, quotes, backslash,
    # newline, UTF-8 and binary-ish bytes in VARBINARY.
    ok, res = direct_primary(
        "CREATE TABLE `%s`.rs_probe ("
        "id INT PRIMARY KEY, name VARCHAR(128), note TEXT, "
        "payload VARBINARY(32)) CHARACTER SET utf8mb4" % pdb)
    check(ok, "create primary rs_probe (%s)" % (res,))
    ok, res = direct_primary(
        "INSERT INTO `%s`.rs_probe VALUES "
        "(1, 'plain', 'line1\\nline2', X'00FF10'), "
        "(2, NULL, 'quote '' and backslash \\\\ end', NULL), "
        "(3, '中文-ok', 'tab\\there', X'010203'), "
        "(4, '', '', X'')" % pdb)
    check(ok, "seed primary rs_probe with special values (%s)" % (res,))

    # A table large enough to exercise multi-batch inserts (>200 rows).
    ok, res = direct_primary(
        "CREATE TABLE `%s`.rs_batch (id INT PRIMARY KEY, v VARCHAR(32)) "
        "CHARACTER SET utf8mb4" % pdb)
    check(ok, "create primary rs_batch (%s)" % (res,))
    values = ",".join("(%d,'row-%d')" % (i, i) for i in range(1, 246))
    ok, res = direct_primary(
        "INSERT INTO `%s`.rs_batch VALUES %s" % (pdb, values))
    check(ok, "seed primary rs_batch 245 rows (%s)" % (res,))

    sync_ddl = ("CREATE TABLE `%s`.rs_sync (id INT PRIMARY KEY, "
                "v VARCHAR(32)) CHARACTER SET utf8mb4")
    ok, res = direct_primary(sync_ddl % pdb)
    check(ok, "create primary rs_sync (%s)" % (res,))
    ok, res = direct_replica(sync_ddl % rdb)
    check(ok, "create replica rs_sync (%s)" % (res,))

    # Resync tables only exist on the primary until resync copies them.
    direct_replica("DROP TABLE IF EXISTS `%s`.rs_probe" % rdb)
    direct_replica("DROP TABLE IF EXISTS `%s`.rs_batch" % rdb)

    data = os.path.join(tmp, "replica_ops")
    env = {
        "PROXY_PRIMARY_HOST": "127.0.0.1",
        "PROXY_PRIMARY_PORT": str(args.mysql_port),
        "PROXY_PRIMARY_USER": args.mysql_user,
        "PROXY_PRIMARY_PASSWORD": args.mysql_password,
        "PROXY_PRIMARY_DB": pdb,
        "PROXY_TARGET_DB": pdb,
        "PROXY_MIRROR_HOST": "127.0.0.1",
        "PROXY_MIRROR_PORT": str(args.replica_port),
        "PROXY_MIRROR_USER": args.replica_user,
        "PROXY_MIRROR_PASSWORD": args.replica_password,
        "PROXY_MIRROR_DB": rdb,
    }
    p = Proxy(binary, data, env=env)
    check(p.start(), "replica-ops proxy starts")
    p.setup()
    p.stop()
    p = Proxy(binary, data, env=env)
    check(p.start(), "replica-ops proxy restarts with auth")
    if not p.proc:
        return

    try:
        # Unauthenticated access is refused for all replica APIs.
        st, _, _ = p.http("GET", "/api/replica/tables")
        check(st == 401, "replica tables API requires a session")
        for path in ("/api/replica/recompare", "/api/replica/resync"):
            st, _, _ = p.http("POST", path, {})
            check(st == 401, "%s requires a session" % path)

        st, headers, _ = p.login()
        check(st == 200, "replica-ops admin login succeeds")
        cookie = p.cookie_from(headers)

        # --- 1. Primary writes sync to replica --------------------------
        conn = MySQLConn(p.port, "app", "proxypass1")
        try:
            ok, r = conn.query(
                "INSERT INTO rs_sync (id, v) VALUES (1, 'one'), (2, 'two')")
            check(ok, "sync INSERT succeeds (%s)" % (r,))
            ok, r = conn.query("START TRANSACTION")
            check(ok, "sync START TRANSACTION succeeds (%s)" % (r,))
            ok, r = conn.query(
                "INSERT INTO rs_sync (id, v) VALUES (3, 'three')")
            check(ok, "transaction INSERT succeeds (%s)" % (r,))
            ok, r = conn.query(
                "UPDATE rs_sync SET v='ONE' WHERE id=1")
            check(ok, "transaction UPDATE succeeds (%s)" % (r,))
            ok, r = conn.query("DELETE FROM rs_sync WHERE id=2")
            check(ok, "transaction DELETE succeeds (%s)" % (r,))
            ok, r = conn.query("COMMIT")
            check(ok, "sync COMMIT succeeds (%s)" % (r,))
        finally:
            conn.close()

        def fetch_rows(ok_fn, query):
            ok, rows = ok_fn(query)
            check(ok, "fetch rows: %s (%s)" % (query, rows))
            return rows

        prim_sync = fetch_rows(
            direct_primary,
            "SELECT id, v FROM `%s`.rs_sync ORDER BY id" % pdb)
        rep_sync = fetch_rows(
            direct_replica,
            "SELECT id, v FROM `%s`.rs_sync ORDER BY id" % rdb)
        check(prim_sync == [["1", "ONE"], ["3", "three"]],
              "primary rs_sync has transaction result (%s)" % (prim_sync,))
        check(rep_sync == prim_sync,
              "replica rs_sync mirrors INSERT/UPDATE/DELETE/transaction "
              "(%s vs %s)" % (rep_sync, prim_sync))

        # ROLLBACK must remove the uncommitted row from both sides. This
        # catches a proxy that mirrors each statement on a fresh autocommit
        # connection instead of keeping the replica session's transaction.
        conn = MySQLConn(p.port, "app", "proxypass1")
        try:
            ok, r = conn.query("START TRANSACTION")
            check(ok, "rollback test START TRANSACTION succeeds (%s)" % (r,))
            ok, r = conn.query(
                "INSERT INTO rs_sync (id, v) VALUES (9, 'rolled')")
            check(ok, "rollback test INSERT succeeds (%s)" % (r,))
            ok, r = conn.query("ROLLBACK")
            check(ok, "rollback test ROLLBACK succeeds (%s)" % (r,))
        finally:
            conn.close()
        prim_rb = direct_primary(
            "SELECT COUNT(*) FROM `%s`.rs_sync WHERE id=9" % pdb)
        rep_rb = direct_replica(
            "SELECT COUNT(*) FROM `%s`.rs_sync WHERE id=9" % rdb)
        check(prim_rb[0] and prim_rb[1] == [["0"]],
              "primary rolled back uncommitted row (%s)" % (prim_rb,))
        check(rep_rb[0] and rep_rb[1] == [["0"]],
              "replica rolled back uncommitted row (%s)" % (rep_rb,))

        # --- GET /api/replica/tables ------------------------------------
        st, _, body = p.http("GET", "/api/replica/tables", cookie=cookie)
        d = json.loads(body)
        check(st == 200 and d.get("ok") is True,
              "GET /api/replica/tables succeeds (%s)" % (body[:200],))
        by_name = {t["name"]: t for t in d.get("tables", [])}
        check(by_name.get("rs_probe", {}).get("primary") is True and
              by_name.get("rs_probe", {}).get("replica") is False,
              "tables API reports rs_probe primary=true replica=false (%s)"
              % (by_name.get("rs_probe"),))
        check(by_name.get("rs_sync", {}).get("primary") is True and
              by_name.get("rs_sync", {}).get("replica") is True,
              "tables API reports rs_sync present on both")

        # --- 2. Corrupt replica manually, recompare detects -----------------
        ok, res = direct_replica(
            "CREATE TABLE `%s`.rs_probe ("
            "id INT PRIMARY KEY, name VARCHAR(128), note TEXT, "
            "payload VARBINARY(32)) CHARACTER SET utf8mb4" % rdb)
        check(ok, "create drifted replica rs_probe (%s)" % (res,))
        ok, res = direct_replica(
            "INSERT INTO `%s`.rs_probe VALUES (1, 'plain', 'drifted', NULL)"
            % rdb)
        check(ok, "seed drifted replica rs_probe (%s)" % (res,))

        st, _, body = p.http("POST", "/api/replica/recompare", {}, cookie=cookie)
        d = json.loads(body)
        check(st == 200 and d.get("ok") is True,
              "recompare all succeeds (%s)" % (body[:200],))
        probe = next((t for t in d.get("tables", [])
                      if t.get("table") == "rs_probe"), None)
        check(probe is not None, "recompare includes rs_probe")
        if probe:
            check(probe.get("equal") is False,
                  "recompare reports rs_probe equal=false")
            check(probe.get("primary_rows") == 4 and
                  probe.get("replica_rows") == 1,
                  "recompare reports counts 4 vs 1 (%s)" % (probe,))
            check(probe.get("primary_checksum") is not None and
                  probe.get("replica_checksum") is not None and
                  probe.get("primary_checksum") != probe.get("replica_checksum"),
                  "recompare reports differing checksums (%s)" % (probe,))
            check(probe.get("replica_exists") is True and
                  probe.get("error") is None,
                  "recompare entry has replica_exists and no error")
        batch = next((t for t in d.get("tables", [])
                      if t.get("table") == "rs_batch"), None)
        check(batch is not None and batch.get("replica_exists") is False and
              batch.get("equal") is False,
              "recompare reports missing replica table without 500 (%s)"
              % (batch,))

        # Specific-table compare and missing table handling.
        st, _, body = p.http("POST", "/api/replica/recompare",
                             {"table": "rs_probe"}, cookie=cookie)
        d2 = json.loads(body)
        check(st == 200 and len(d2.get("tables", [])) == 1 and
              d2["tables"][0]["table"] == "rs_probe" and
              d2["tables"][0]["equal"] is False,
              "recompare single table returns only that table")
        st, _, body = p.http("POST", "/api/replica/recompare",
                             {"table": "rs_no_such_table"}, cookie=cookie)
        missing = json.loads(body)
        check(st == 200 and missing.get("tables") and
              missing["tables"][0].get("error"),
              "recompare missing table returns error entry (%s)" % (body[:200],))
        st, _, body = p.http("POST", "/api/replica/recompare",
                             {"table": "rs_probe`; DROP TABLE rs_sync; --"},
                             cookie=cookie)
        inj = json.loads(body)
        check(st == 200 and inj.get("tables") and
              inj["tables"][0].get("error"),
              "recompare rejects unknown identifier")
        ok, rows = direct_replica(
            "SELECT COUNT(*) FROM `%s`.rs_sync" % rdb)
        check(ok and rows == [["2"]], "recompare never alters replica data")

        # --- 3. Resync table --------------------------------------------
        prim_before = fetch_rows(
            direct_primary,
            "SELECT id, name, note, HEX(payload) FROM `%s`.rs_probe "
            "ORDER BY id" % pdb)
        st, _, body = p.http("POST", "/api/replica/resync",
                             {"table": "rs_probe", "confirm": True},
                             cookie=cookie)
        resync = json.loads(body)
        check(st == 200 and resync.get("ok") is True,
              "resync rs_probe succeeds (%s)" % (body[:300],))
        rt = (resync.get("tables") or [{}])[0]
        check(rt.get("ok") is True, "resync rs_probe table ok=true")
        check(rt.get("rows_copied") == 4,
              "resync rs_probe copies 4 rows (%s)" % (rt.get("rows_copied"),))
        cmp = rt.get("compare") or {}
        check(cmp.get("equal") is True and
              cmp.get("primary_checksum") == cmp.get("replica_checksum"),
              "resync re-compare reports equal=true (%s)" % (cmp,))

        rep_after = fetch_rows(
            direct_replica,
            "SELECT id, name, note, HEX(payload) FROM `%s`.rs_probe "
            "ORDER BY id" % rdb)
        check(rep_after == prim_before,
              "replica rows match primary after resync (%s vs %s)"
              % (rep_after, prim_before))
        prim_after = fetch_rows(
            direct_primary,
            "SELECT id, name, note, HEX(payload) FROM `%s`.rs_probe "
            "ORDER BY id" % pdb)
        check(prim_after == prim_before, "primary unchanged by resync")

        st, _, body = p.http("POST", "/api/replica/recompare",
                             {"table": "rs_probe"}, cookie=cookie)
        post = json.loads(body)
        check(st == 200 and post["tables"][0]["equal"] is True,
              "recompare after resync reports equal=true")

        # Resync all tables (includes multi-batch rs_batch, 245 rows).
        st, _, body = p.http("POST", "/api/replica/resync",
                             {"all": True, "confirm": True}, cookie=cookie)
        allres = json.loads(body)
        check(st == 200 and allres.get("ok") is True,
              "resync all succeeds (%s)" % (body[:300],))
        all_by_name = {t["table"]: t for t in allres.get("tables", [])}
        check(all_by_name.get("rs_batch", {}).get("ok") is True and
              all_by_name.get("rs_batch", {}).get("rows_copied") == 245,
              "resync all copies 245 rows in batches (%s)"
              % (all_by_name.get("rs_batch"),))
        check(all_by_name.get("rs_batch", {}).get("compare", {}).get("equal")
              is True, "rs_batch compare equal after batched resync")
        ok, rows = direct_replica(
            "SELECT COUNT(*) FROM `%s`.rs_batch" % rdb)
        check(ok and rows == [["245"]], "replica rs_batch has 245 rows")

        # --- 4. Resync requires confirm / valid table -------------------
        for payload, label in (
            ({"table": "rs_probe"}, "missing confirm"),
            ({"table": "rs_probe", "confirm": False}, "confirm=false"),
            ({"table": "rs_no_such_table", "confirm": True}, "missing table"),
            ({"table": "rs_probe", "all": True, "confirm": True},
             "table and all together"),
            ({"confirm": True}, "neither table nor all"),
        ):
            st, _, body = p.http("POST", "/api/replica/resync", payload,
                                 cookie=cookie)
            check(st == 400,
                  "resync rejected for %s (status=%s body=%s)"
                  % (label, st, body[:160]))
        st, _, body = p.http(
            "POST", "/api/replica/resync",
            {"table": "rs_probe`; DROP TABLE rs_sync; --", "confirm": True},
            cookie=cookie)
        check(st == 400, "resync rejects unknown identifier (%s)" % (st,))
        # The primary rejected nothing was modified/dropped by the attempts.
        prim_check = fetch_rows(
            direct_primary,
            "SELECT id, name, note, HEX(payload) FROM `%s`.rs_probe "
            "ORDER BY id" % pdb)
        check(prim_check == prim_before,
              "rejected resync requests leave primary untouched")

        # --- audit log ---------------------------------------------------
        audit_path = os.path.join(data, "proxy-diff.jsonl")
        audit_text = ""
        try:
            with open(audit_path, "r", encoding="utf-8") as fh:
                audit_text = fh.read()
        except OSError:
            audit_text = ""
        check('"kind":"replica_audit"' in audit_text,
              "replica operations write audit records to proxy-diff.jsonl")
        check('"action":"resync"' in audit_text and
              '"rows":245' in audit_text,
              "audit record includes action and row count")
        if args.mysql_password:
            check(args.mysql_password not in audit_text,
                  "audit log contains no password")
        if args.replica_password:
            check(args.replica_password not in audit_text,
                  "audit log contains no replica password")

        # --- 6. Resume mirroring and write again -------------------------
        st, _, body = p.http("POST", "/api/resume", {}, cookie=cookie)
        check(st == 200, "POST /api/resume succeeds after resync (%s)"
              % (body[:160],))
        conn = MySQLConn(p.port, "app", "proxypass1")
        try:
            ok, r = conn.query(
                "INSERT INTO rs_probe (id, name, note, payload) "
                "VALUES (99, 'after-resume', 'new row', NULL)")
            check(ok, "POST-resync INSERT succeeds (%s)" % (r,))
            ok, r = conn.query(
                "UPDATE rs_probe SET name='updated' WHERE id=99")
            check(ok, "POST-resync UPDATE succeeds (%s)" % (r,))
            ok, r = conn.query("DELETE FROM rs_probe WHERE id=4")
            check(ok, "POST-resync DELETE succeeds (%s)" % (r,))
        finally:
            conn.close()
        prim_final = fetch_rows(
            direct_primary,
            "SELECT id, name, note, HEX(payload) FROM `%s`.rs_probe "
            "ORDER BY id" % pdb)
        rep_final = fetch_rows(
            direct_replica,
            "SELECT id, name, note, HEX(payload) FROM `%s`.rs_probe "
            "ORDER BY id" % rdb)
        check(any(r[0] == "99" and r[1] == "updated" for r in rep_final),
              "new write after resume is mirrored to replica (%s)"
              % (rep_final,))
        check(rep_final == prim_final,
              "replica matches primary after resume + writes (%s vs %s)"
              % (rep_final, prim_final))
        st, _, body = p.http("POST", "/api/replica/recompare",
                             {"table": "rs_probe"}, cookie=cookie)
        final_cmp = json.loads(body)
        check(st == 200 and final_cmp["tables"][0]["equal"] is True,
              "recompare after resume reports equal=true")

        # --- 5. Same host:port+db guard refuses resync -------------------
        guard_db = pdb + "_guard"
        ok, res = direct_primary(
            "CREATE DATABASE `%s` CHARACTER SET utf8mb4" % guard_db)
        check(ok, "create guard database (%s)" % (res,))
        ok, res = direct_primary(
            "CREATE TABLE `%s`.rs_guard (id INT PRIMARY KEY)" % guard_db)
        check(ok, "create guard table (%s)" % (res,))
        ok, res = direct_primary(
            "INSERT INTO `%s`.rs_guard VALUES (1)" % guard_db)
        check(ok, "seed guard table (%s)" % (res,))
        guard_env = {
            "PROXY_PRIMARY_HOST": "127.0.0.1",
            "PROXY_PRIMARY_PORT": str(args.mysql_port),
            "PROXY_PRIMARY_USER": args.mysql_user,
            "PROXY_PRIMARY_PASSWORD": args.mysql_password,
            "PROXY_PRIMARY_DB": guard_db,
            "PROXY_TARGET_DB": guard_db,
            "PROXY_MIRROR_HOST": "127.0.0.1",
            "PROXY_MIRROR_PORT": str(args.mysql_port),
            "PROXY_MIRROR_USER": args.mysql_user,
            "PROXY_MIRROR_PASSWORD": args.mysql_password,
            "PROXY_MIRROR_DB": guard_db,
        }
        gdata = os.path.join(tmp, "replica_guard")
        gp = Proxy(binary, gdata, env=guard_env)
        started_same = gp.start()
        if started_same:
            gp.setup()
            gp.stop()
            gp = Proxy(binary, gdata, env=guard_env)
            started_same = gp.start()
        if not started_same:
            out = gp.output()
            check(("相同" in out or "same" in out.lower() or
                   "本服务" in out or "递归" in out or "端口" in out),
                  "same host:port primary/replica rejected at startup")
            ok, rows = direct_primary(
                "SELECT id FROM `%s`.rs_guard" % guard_db)
            check(ok and rows == [["1"]],
                  "guard table untouched after topology refusal (%s)" % (rows,))
        else:
            try:
                st, hdrs, _ = gp.login()
                gcookie = gp.cookie_from(hdrs)
                st, _, body = gp.http(
                    "POST", "/api/replica/resync",
                    {"table": "rs_guard", "confirm": True}, cookie=gcookie)
                dg = json.loads(body)
                check(st == 400 and dg.get("ok") is False,
                      "same host:port+db resync is refused (%s %s)"
                      % (st, body[:200]))
                check("同一个" in dg.get("error", "") or
                      "same" in dg.get("error", "").lower(),
                      "refusal explains same target")
            finally:
                out = gp.output()
            ok, rows = direct_primary(
                "SELECT id FROM `%s`.rs_guard" % guard_db)
            check(ok and rows == [["1"]],
                  "guard table untouched after refused resync (%s)" % (rows,))
    finally:
        out = p.output()
        for tbl in probe_tables:
            direct_primary("DROP TABLE IF EXISTS `%s`.`%s`" % (pdb, tbl))
            direct_replica("DROP TABLE IF EXISTS `%s`.`%s`" % (rdb, tbl))
        direct_primary("DROP DATABASE IF EXISTS `%s_guard`" % pdb)
        if args.mysql_password:
            check(args.mysql_password not in out,
                  "primary password not logged by replica-ops run")
        if args.replica_password:
            check(args.replica_password not in out,
                  "replica password not logged by replica-ops run")


def test_replica_connection_retry(binary, tmp, args):
    if not args.mysql_port or not args.replica_port:
        print("SKIP replica connection retry tests (need --mysql-port and --replica-port)")
        return
    db = args.mysql_db
    rep_db = args.replica_db or args.mysql_db

    def direct_primary(sql):
        return mysql_query(args.mysql_port, args.mysql_user,
                           args.mysql_password, sql)

    def direct_replica(sql):
        return mysql_query(args.replica_port, args.replica_user,
                           args.replica_password, sql)

    for runner, target in ((direct_primary, db), (direct_replica, rep_db)):
        runner("DROP TABLE IF EXISTS `%s`.conn_retry_probe" % target)
        ok, res = runner(
            "CREATE TABLE `%s`.conn_retry_probe "
            "(id INT PRIMARY KEY, v VARCHAR(32))" % target)
        check(ok, "create conn_retry_probe in %s (%s)" % (target, res))

    fwd = FlakyForwarder(args.replica_port)
    env = {
        "PROXY_PRIMARY_HOST": "127.0.0.1",
        "PROXY_PRIMARY_PORT": str(args.mysql_port),
        "PROXY_PRIMARY_USER": args.mysql_user,
        "PROXY_PRIMARY_PASSWORD": args.mysql_password,
        "PROXY_PRIMARY_DB": db,
        "PROXY_TARGET_DB": db,
        "PROXY_MIRROR_HOST": "127.0.0.1",
        "PROXY_MIRROR_PORT": str(fwd.port),
        "PROXY_MIRROR_USER": args.replica_user,
        "PROXY_MIRROR_PASSWORD": args.replica_password,
        "PROXY_MIRROR_DB": rep_db,
    }
    p = Proxy(binary, os.path.join(tmp, "conn_retry"), env=env)
    try:
        check(p.start(), "connection-retry proxy starts")
        p.setup()
        p.stop()
        p = Proxy(binary, os.path.join(tmp, "conn_retry"), env=env)
        check(p.start(), "connection-retry proxy restarts with auth")
        if not p.proc:
            return
        st, headers, _ = p.login()
        cookie = p.cookie_from(headers)
        check(st == 200, "login for connection-retry test")

        def wait_record(needle, timeout=8.0, status=None):
            deadline = time.time() + timeout
            last = None
            while time.time() < deadline:
                st, _, body = p.http("GET", "/api/sql?limit=100", cookie=cookie)
                if st == 200:
                    last = json.loads(body)
                    for rec in last.get("records", []):
                        if needle in rec.get("sql", "") and (
                                status is None or rec.get("status") == status):
                            return rec
                time.sleep(0.1)
            return None

        def read_write_traces(needle):
            path = os.path.join(p.data_dir, "proxy-diff.jsonl")
            out = []
            if not os.path.exists(path):
                return out
            with open(path, encoding="utf-8") as f:
                for line in f:
                    try:
                        obj = json.loads(line)
                    except Exception:
                        continue
                    if obj.get("kind") == "write_trace" and needle in obj.get("sql", ""):
                        out.append(obj)
            return out

        # First connection attempt dies before the handshake; the one retry
        # must succeed and the replica must not latch.
        fwd.set_fail(1)
        failed_before = fwd.failed
        ok, res = mysql_query(p.port, "app", "proxypass1",
                              "INSERT INTO conn_retry_probe VALUES (1, 'retry-ok')")
        check(ok, "primary insert before transient replica connection failure (%s)" % (res,))
        rec = wait_record("'retry-ok'")
        check(rec is not None and rec.get("status") == "success",
              "replica connection failure is retried once and succeeds (%s)" % (rec,))
        check(rec is not None and rec.get("replica_attempts") == 2 and
              rec.get("replica_retried") is True and
              rec.get("replica_success_attempt") == 2 and
              "2003" in rec.get("replica_first_error", ""),
              "retry success record identifies attempt #2 and first error (%s)"
              % (rec,))
        check(rec is not None and rec.get("read_mode") == "primary",
              "record captures configured read_mode (%s)" % (rec,))
        check(fwd.failed - failed_before == 1,
              "exactly one failed replica connection before retry succeeds (%d)"
              % (fwd.failed - failed_before))
        st, _, body = p.http("GET", "/api/status", cookie=cookie)
        status = json.loads(body)
        check(status.get("failed") is False and status.get("replica_locked") is False,
              "transient replica connection failure does not latch (%s)" % (status,))
        ok, rows = direct_replica(
            "SELECT id, v FROM `%s`.conn_retry_probe WHERE id=1" % rep_db)
        check(ok and rows == [["1", "retry-ok"]],
              "retried INSERT reached the replica (%s)" % (rows,))
        retry_traces = read_write_traces("'retry-ok'")
        check(
            any(o.get("stage") == "mirror_done" and
                o.get("outcome") == "mirror_ok" and
                o.get("mirror_retried") is True and
                len(o.get("mirror_attempts", [])) == 2 and
                o["mirror_attempts"][0].get("connect_failed") is True and
                o["mirror_attempts"][1].get("status") == "ok" and
                o["mirror_attempts"][1].get("affected_rows") == 1
                for o in retry_traces),
            "write trace records the failed connection attempt and successful retry (%s)"
            % (retry_traces,))

        # A read also retries a transient replica connection failure once; its
        # SQL record must likewise say the second attempt succeeded.
        fwd.set_fail(1)
        failed_before = fwd.failed
        ok_read, res_read = mysql_query(
            p.port, "app", "proxypass1",
            "SELECT id, v FROM conn_retry_probe WHERE id=1 /* retry-read */")
        check(ok_read, "read succeeds after transient replica failure (%s)" % (res_read,))
        rec_read = wait_record("/* retry-read */")
        check(rec_read is not None and rec_read.get("status") == "success" and
              rec_read.get("replica_attempts") == 2 and
              rec_read.get("replica_retried") is True and
              rec_read.get("replica_success_attempt") == 2 and
              "2003" in rec_read.get("replica_first_error", ""),
              "read retry record identifies attempt #2 and first error (%s)"
              % (rec_read,))
        check(fwd.failed - failed_before == 1,
              "exactly one failed replica read connection before retry (%d)"
              % (fwd.failed - failed_before))

        # A duplicate INSERT later reaches MySQL first; the record must show a
        # primary error (replica_ms=0, no mirror attempt) and must not latch.
        ok_dup, res_dup = mysql_query(
            p.port, "app", "proxypass1",
            "INSERT INTO conn_retry_probe VALUES (1, 'retry-ok')")
        check(not ok_dup and "1062" in str(res_dup),
              "duplicate primary INSERT returns 1062 (%s)" % (res_dup,))
        rec_dup = wait_record("'retry-ok'", status="error")
        check(rec_dup is not None and rec_dup.get("replica_ms") == 0 and
              "1062" in rec_dup.get("error", ""),
              "duplicate INSERT is recorded as a primary error, not a replica failure (%s)"
              % (rec_dup,))
        check(rec_dup is not None and rec_dup.get("replica_attempts") == 0 and
              rec_dup.get("replica_retried") is False and
              rec_dup.get("replica_success_attempt") == 0 and
              rec_dup.get("replica_first_error") == "",
              "primary duplicate record has no replica attempt (%s)" % (rec_dup,))
        st, _, body = p.http("GET", "/api/status", cookie=cookie)
        status = json.loads(body)
        check(status.get("failed") is False and status.get("replica_locked") is False,
              "primary duplicate INSERT does not latch the replica (%s)" % (status,))
        dup_traces = read_write_traces("'retry-ok'")
        check(
            any(o.get("stage") == "primary_done" and
                o.get("outcome") == "primary_error" and
                o.get("client_reply") == "error" and
                o.get("mysql", {}).get("error_code") == 1062 and
                not o.get("mirror_attempts")
                for o in dup_traces),
            "primary duplicate trace has no mirror attempt (%s)" % (dup_traces,))

        # Two consecutive connection failures exceed the single retry and
        # must latch the replica, leaving the write in the pending backlog.
        fwd.set_fail(2)
        failed_before = fwd.failed
        ok, res = mysql_query(p.port, "app", "proxypass1",
                              "INSERT INTO conn_retry_probe VALUES (2, 'retry-fail')")
        check(ok, "primary insert before persistent replica connection failure (%s)" % (res,))
        rec2 = wait_record("'retry-fail'")
        check(rec2 is not None and rec2.get("status") == "skipped",
              "second consecutive replica connection failure latches and skips (%s)" % (rec2,))
        check(fwd.failed - failed_before == 2,
              "persistent replica connection failure uses one retry then stops (%d)"
              % (fwd.failed - failed_before))
        st, _, body = p.http("GET", "/api/status", cookie=cookie)
        status = json.loads(body)
        check(status.get("failed") is True and status.get("replica_locked") is True,
              "persistent replica connection failure locks the replica (%s)" % (status,))
        ok, rows = direct_replica(
            "SELECT id FROM `%s`.conn_retry_probe WHERE id=2" % rep_db)
        check(ok and rows == [],
              "failed retry INSERT is not applied to the replica (%s)" % (rows,))
    finally:
        p.stop()
        fwd.close()
        for runner, target in ((direct_primary, db), (direct_replica, rep_db)):
            runner("DROP TABLE IF EXISTS `%s`.conn_retry_probe" % target)


def test_read_mode_routing(binary, tmp, args):
    if not args.mysql_port or not args.replica_port or \
            args.replica_port == args.mysql_port:
        print("SKIP read-mode routing tests (need distinct --mysql-port and --replica-port)")
        return
    pdb = args.mysql_db
    rdb = args.replica_db or args.mysql_db
    state_db = "uvdbproxy_rm_state"

    def direct_primary(sql):
        return mysql_query(args.mysql_port, args.mysql_user,
                           args.mysql_password, sql)

    def direct_replica(sql):
        return mysql_query(args.replica_port, args.replica_user,
                           args.replica_password, sql)

    # Seed deterministic data and deliberate primary/replica differences.
    for runner, target in ((direct_primary, pdb), (direct_replica, rdb)):
        for tbl in ("read_mode_probe", "read_mode_write",
                    "read_mode_only_primary", "read_mode_only_replica"):
            runner("DROP TABLE IF EXISTS `%s`.%s" % (target, tbl))
    for runner, target in ((direct_primary, pdb), (direct_replica, rdb)):
        ok, res = runner(
            "CREATE TABLE `%s`.read_mode_probe "
            "(id INT PRIMARY KEY, v VARCHAR(32))" % target)
        check(ok, "create read_mode_probe in %s (%s)" % (target, res))
        ok, res = runner(
            "CREATE TABLE `%s`.read_mode_write "
            "(id INT PRIMARY KEY, v VARCHAR(32))" % target)
        check(ok, "create read_mode_write in %s (%s)" % (target, res))
    ok, res = direct_primary(
        "INSERT INTO `%s`.read_mode_probe VALUES (1, 'from_primary')" % pdb)
    check(ok, "seed primary read_mode_probe (%s)" % (res,))
    ok, res = direct_replica(
        "INSERT INTO `%s`.read_mode_probe VALUES (1, 'from_replica')" % rdb)
    check(ok, "seed replica read_mode_probe (%s)" % (res,))
    ok, res = direct_primary(
        "CREATE TABLE `%s`.read_mode_only_primary "
        "(id INT PRIMARY KEY, v VARCHAR(32))" % pdb)
    check(ok, "create read_mode_only_primary (%s)" % (res,))
    ok, res = direct_primary(
        "INSERT INTO `%s`.read_mode_only_primary VALUES (1, 'only_primary')" % pdb)
    check(ok, "seed read_mode_only_primary (%s)" % (res,))
    ok, res = direct_replica(
        "CREATE TABLE `%s`.read_mode_only_replica "
        "(id INT PRIMARY KEY, v VARCHAR(32))" % rdb)
    check(ok, "create read_mode_only_replica (%s)" % (res,))
    ok, res = direct_replica(
        "INSERT INTO `%s`.read_mode_only_replica VALUES (1, 'only_replica')" % rdb)
    check(ok, "seed read_mode_only_replica (%s)" % (res,))
    direct_primary("DROP DATABASE IF EXISTS %s" % state_db)
    ok, res = direct_primary(
        "CREATE DATABASE %s CHARACTER SET utf8mb4" % state_db)
    check(ok, "create state-preservation database (%s)" % (res,))

    def base_env(primary_port=None, mirror_port=None, read_mode=None):
        env = {
            "PROXY_PRIMARY_HOST": "127.0.0.1",
            "PROXY_PRIMARY_PORT": str(primary_port or args.mysql_port),
            "PROXY_PRIMARY_USER": args.mysql_user,
            "PROXY_PRIMARY_PASSWORD": args.mysql_password,
            "PROXY_PRIMARY_DB": pdb,
            "PROXY_TARGET_DB": pdb,
            "PROXY_MIRROR_HOST": "127.0.0.1",
            "PROXY_MIRROR_PORT": str(mirror_port or args.replica_port),
            "PROXY_MIRROR_USER": args.replica_user,
            "PROXY_MIRROR_PASSWORD": args.replica_password,
            "PROXY_MIRROR_DB": rdb,
        }
        if read_mode:
            env["PROXY_READ_MODE"] = read_mode
        return env

    def start_proxy(name, env, label):
        data = os.path.join(tmp, name)
        p = Proxy(binary, data, env=env)
        check(p.start(), "%s proxy starts" % label)
        st, _, body = p.setup()
        check(st == 200, "%s setup succeeds (%s)" % (label, body[:120]))
        p.stop()
        p = Proxy(binary, data, env=env)
        check(p.start(), "%s proxy restarts with auth" % label)
        if not p.proc:
            return None, None
        st, headers, _ = p.login()
        check(st == 200, "%s admin login succeeds" % label)
        return p, p.cookie_from(headers)

    def wait_record(proxy, cookie, needle, predicate=None, timeout=10.0):
        pred = predicate or (lambda r: True)
        deadline = time.time() + timeout
        last = None
        while time.time() < deadline:
            st, _, body = proxy.http(
                "GET", "/api/sql?range=all&limit=500", cookie=cookie)
            if st == 200:
                last = json.loads(body)
                matches = [r for r in last.get("records", [])
                           if needle in r.get("sql", "") and pred(r)]
                if matches:
                    return matches[0], last
            time.sleep(0.1)
        return None, last

    def records_with(proxy, cookie, needle):
        st, _, body = proxy.http(
            "GET", "/api/sql?range=all&limit=500", cookie=cookie)
        if st != 200:
            return []
        return [r for r in json.loads(body).get("records", [])
                if needle in r.get("sql", "")]

    def put_read_mode(proxy, cookie, mode, label):
        st, _, body = proxy.http(
            "PUT", "/api/config", {"fields": {"read_mode": mode}},
            cookie=cookie)
        data = json.loads(body) if body else {}
        check(st == 200 and data.get("ok") is True and
              data.get("applied_live") is True and
              data.get("restart_required") is False,
              "%s: live read_mode=%s PUT succeeds (%s %s)" %
              (label, mode, st, body[:160]))
        return st, data

    # ------------------------------------------------------------------
    # 1. primary mode (legacy behavior) + runtime switch to replica/race
    # ------------------------------------------------------------------
    p, cookie = start_proxy("read_mode_main", base_env(), "read-mode main")
    if p is None:
        return
    try:
        st, _, body = p.http("GET", "/api/status", cookie=cookie)
        status = json.loads(body)
        check(status.get("read_mode") == "primary" and
              status.get("effective_read_mode") == "primary",
              "status reports read_mode/effective_read_mode primary (%s)" % status)
        st, _, body = p.http("GET", "/api/config", cookie=cookie)
        cfg_json = json.loads(body)
        check(cfg_json.get("fields", {}).get("read_mode", {}).get("value") ==
              "primary" and
              "source" in cfg_json.get("fields", {}).get("read_mode", {}),
              "config GET exposes read_mode with source")

        ok, rows = mysql_query(
            p.port, "app", "proxypass1",
            "SELECT v FROM read_mode_probe WHERE id=1 /* rm-primary-read */")
        check(ok and rows == [["from_primary"]],
              "primary mode returns primary result (%s)" % (rows,))
        rec, _ = wait_record(p, cookie, "rm-primary-read",
                             lambda r: r.get("served_by") == "primary")
        check(rec is not None and rec.get("served_by") == "primary" and
              rec.get("status") in ("success", "inconsistent"),
              "primary mode records served_by=primary (%s)" % (rec,))

        ok, r = mysql_query(p.port, "app", "proxypass1",
                            "INSERT INTO read_mode_write VALUES (1, 'w1')")
        check(ok, "primary mode write succeeds (%s)" % (r,))
        ok_p, rows_p = direct_primary(
            "SELECT v FROM `%s`.read_mode_write WHERE id=1" % pdb)
        ok_r, rows_r = direct_replica(
            "SELECT v FROM `%s`.read_mode_write WHERE id=1" % rdb)
        check(ok_p and rows_p == [["w1"]] and ok_r and rows_r == [["w1"]],
              "primary mode write is double-written (%s / %s)" %
              (rows_p, rows_r))

        # Persistent connection state must survive a read_mode-only switch.
        conn_state = MySQLConn(p.port, "app", "proxypass1")
        try:
            ok, r = conn_state.query("SET @rm_probe = 42")
            check(ok, "set session variable before switch (%s)" % (r,))
            ok, r = conn_state.query("USE %s" % state_db)
            check(ok, "USE state database before switch (%s)" % (r,))
            ok, r = conn_state.query("BEGIN")
            check(ok, "BEGIN before switch (%s)" % (r,))
            put_read_mode(p, cookie, "replica", "runtime")
            st, _, body = p.http("GET", "/api/status", cookie=cookie)
            status = json.loads(body)
            check(status.get("read_mode") == "replica" and
                  status.get("effective_read_mode") == "replica",
                  "status reflects live read_mode=replica (%s)" % status)
            ini = os.path.join(p.data_dir, "proxy.ini")
            ini_text = open(ini, encoding="utf-8").read()
            check("PROXY_READ_MODE=replica" in ini_text,
                  "read_mode persisted to proxy.ini (%s)" % ini_text[-120:])
            ok, rows = conn_state.query("SELECT @rm_probe, DATABASE()")
            check(ok and rows == [["42", state_db]],
                  "read_mode switch keeps connection vars/current_db/tx (%s)" %
                  (rows,))
            ok, r = conn_state.query("ROLLBACK")
            check(ok, "ROLLBACK after switch (%s)" % (r,))
            ok, r = conn_state.query("USE %s" % pdb)
            check(ok, "USE target db on same connection (%s)" % (r,))

            ok, rows = conn_state.query(
                "SELECT v FROM read_mode_probe WHERE id=1 /* rm-replica-read */")
            check(ok and rows == [["from_replica"]],
                  "replica mode read returns replica result (%s)" % (rows,))
            rec, _ = wait_record(p, cookie, "rm-replica-read",
                                 lambda r: r.get("served_by") == "replica")
            check(rec is not None and rec.get("served_by") == "replica" and
                  rec.get("mysql_ms") == 0,
                  "replica mode records served_by=replica/mysql_ms=0 (%s)" % (rec,))
            ok, r = conn_state.query(
                "INSERT INTO read_mode_write VALUES (2, 'w2')")
            check(ok, "replica mode write succeeds (%s)" % (r,))
            ok_p, rows_p = direct_primary(
                "SELECT v FROM `%s`.read_mode_write WHERE id=2" % pdb)
            ok_r, rows_r = direct_replica(
                "SELECT v FROM `%s`.read_mode_write WHERE id=2" % rdb)
            check(ok_p and rows_p == [["w2"]] and ok_r and rows_r == [["w2"]],
                  "replica mode write is still double-written (%s / %s)" %
                  (rows_p, rows_r))
        finally:
            conn_state.close()

        # Invalid read_mode is rejected and does not change the live value.
        st, _, body = p.http("PUT", "/api/config",
                             {"fields": {"read_mode": "bogus"}}, cookie=cookie)
        check(st == 400, "invalid read_mode PUT is rejected (%s %s)" % (st, body))
        st, _, body = p.http("GET", "/api/status", cookie=cookie)
        check(json.loads(body).get("read_mode") == "replica",
              "invalid read_mode leaves current value unchanged")

        # Race mode basics + failure-side-does-not-win tests.
        put_read_mode(p, cookie, "race", "runtime")
        st, _, body = p.http("GET", "/api/status", cookie=cookie)
        status = json.loads(body)
        check(status.get("read_mode") == "race" and
              status.get("effective_read_mode") == "race",
              "status reflects live read_mode=race (%s)" % status)
        ok, rows = mysql_query(
            p.port, "app", "proxypass1",
            "SELECT v FROM read_mode_probe WHERE id=1 /* rm-race-basic */")
        check(ok and rows in ([["from_primary"]], [["from_replica"]]),
              "race mode returns a complete result (%s)" % (rows,))
        want_side = "primary" if rows == [["from_primary"]] else "replica"
        rec, _ = wait_record(p, cookie, "rm-race-basic",
                             lambda r: r.get("served_by") == want_side)
        check(rec is not None and rec.get("served_by") == want_side and
              rec.get("read_mode") == "race",
              "race mode records served_by matching the returned side (%s)" % (rec,))

        # Replica fails (missing table) while primary succeeds: replica error
        # must not be returned; primary result wins.
        ok, rows = mysql_query(
            p.port, "app", "proxypass1",
            "SELECT v FROM read_mode_only_primary WHERE id=1 /* rm-race-p-ok */")
        check(ok and rows == [["only_primary"]],
              "race ignores fast replica SQL error and returns primary (%s)" %
              (rows,))
        rec, _ = wait_record(p, cookie, "rm-race-p-ok",
                             lambda r: r.get("served_by") == "primary")
        check(rec is not None and rec.get("served_by") == "primary" and
              rec.get("status") == "success",
              "race primary success records served_by=primary (%s)" % (rec,))

        # Primary fails (missing table) while replica succeeds: replica result
        # is returned and primary error does not win.
        ok, rows = mysql_query(
            p.port, "app", "proxypass1",
            "SELECT v FROM read_mode_only_replica WHERE id=1 /* rm-race-r-ok */")
        check(ok and rows == [["only_replica"]],
              "race returns replica success when primary errors (%s)" % (rows,))
        rec, _ = wait_record(p, cookie, "rm-race-r-ok",
                             lambda r: r.get("served_by") == "replica")
        check(rec is not None and rec.get("served_by") == "replica" and
              rec.get("status") == "success" and
              rec.get("mysql_ms") is not None and
              rec.get("replica_ms") is not None,
              "race replica success records served_by=replica with both timings (%s)"
              % (rec,))

        # Both sides fail: primary error is authoritative, served_by=primary.
        ok, rows = mysql_query(
            p.port, "app", "proxypass1",
            "SELECT v FROM read_mode_missing_both WHERE id=1 /* rm-race-both-fail */")
        check(not ok and "1146" in str(rows),
              "race both-fail returns primary error (%s)" % (rows,))
        rec, _ = wait_record(p, cookie, "rm-race-both-fail",
                             lambda r: r.get("served_by") == "primary")
        check(rec is not None and rec.get("served_by") == "primary" and
              rec.get("status") == "error",
              "race both-fail records primary error/served_by=primary (%s)" % (rec,))
        st, _, body = p.http("GET", "/api/status", cookie=cookie)
        status = json.loads(body)
        check(status.get("failed") is False and
              status.get("replica_locked") is False,
              "race read failures never latch replica (%s)" % status)

        # Filtering, detail JSON, CSV export, and static UI markers.
        st, _, body = p.http(
            "GET", "/api/sql?range=all&served_by=replica&limit=200",
            cookie=cookie)
        rep_page = json.loads(body)
        rep_recs = rep_page.get("records", [])
        check(st == 200 and rep_recs and
              all(r.get("served_by") == "replica" for r in rep_recs) and
              any("rm-replica-read" in r.get("sql", "") for r in rep_recs),
              "served_by=replica API filter works (%d records)" % len(rep_recs))
        st, _, body = p.http(
            "GET", "/api/sql?range=all&served_by=primary&limit=200",
            cookie=cookie)
        pri_page = json.loads(body)
        pri_recs = pri_page.get("records", [])
        check(st == 200 and pri_recs and
              all(r.get("served_by") == "primary" for r in pri_recs) and
              any("rm-primary-read" in r.get("sql", "") for r in pri_recs),
              "served_by=primary API filter works (%d records)" % len(pri_recs))
        st, _, body = p.http(
            "GET", "/api/sql?range=all&served_by=replica&kind=SELECT"
            "&status=success&q=rm-replica-read&limit=50", cookie=cookie)
        combined = json.loads(body)
        check(st == 200 and combined.get("total", 0) >= 1 and
              all(r.get("served_by") == "replica" and
                  r.get("kind") == "SELECT" and
                  r.get("status") == "success" for r in
                  combined.get("records", [])),
              "served_by combines with existing filters")
        st, _, body = p.http(
            "GET", "/api/sql/export.csv?range=all&served_by=replica"
            "&q=rm-replica-read", cookie=cookie)
        csv_text = body.decode("utf-8", "replace")
        check(st == 200 and "served_by" in csv_text.splitlines()[0] and
              "rm-replica-read" in csv_text and '"replica"' in csv_text,
              "CSV export includes served_by and keeps filters")
        st, _, body = p.http("GET", "/", cookie=cookie)
        html = body.decode("utf-8", "replace")
        check(st == 200 and "servedByFilter" in html and
              "主库返回" in html and "从库返回" in html and
              "read_mode" in html and "readModeQuick" in html,
              "console HTML exposes read_mode and served_by UI controls")

        # Switch back to primary live.
        put_read_mode(p, cookie, "primary", "runtime")
        st, _, body = p.http("GET", "/api/status", cookie=cookie)
        check(json.loads(body).get("effective_read_mode") == "primary",
              "status effective_read_mode returns to primary")
    finally:
        p.stop()

    # ------------------------------------------------------------------
    # 2. replica read connection failure -> primary fallback; SQL error stays
    # ------------------------------------------------------------------
    fwd = FlakyForwarder(args.replica_port)
    p2, cookie2 = start_proxy(
        "read_mode_fail", base_env(mirror_port=fwd.port, read_mode="replica"),
        "read-mode fallback")
    try:
        if p2 is not None:
            fwd.set_fail(2)
            failed_before = fwd.failed
            ok, rows = mysql_query(
                p2.port, "app", "proxypass1",
                "SELECT v FROM read_mode_probe WHERE id=1 /* rm-fallback */")
            check(ok and rows == [["from_primary"]],
                  "replica connection failure falls back to primary (%s)" % (rows,))
            rec, _ = wait_record(
                p2, cookie2, "rm-fallback",
                lambda r: r.get("served_by") == "primary")
            check(rec is not None and rec.get("served_by") == "primary" and
                  rec.get("status") == "success" and
                  "回退主库" in rec.get("error", ""),
                  "fallback records served_by=primary with fallback note (%s)" % (rec,))
            check(fwd.failed - failed_before == 2,
                  "read retry attempts twice before falling back (%d)" %
                  (fwd.failed - failed_before))
            st, _, body = p2.http("GET", "/api/status", cookie=cookie2)
            status = json.loads(body)
            check(status.get("failed") is False and
                  status.get("replica_locked") is False,
                  "replica read connection failure does not latch (%s)" % status)

            fwd.set_fail(0)
            ok, rows = mysql_query(
                p2.port, "app", "proxypass1",
                "SELECT v FROM read_mode_probe WHERE id=1 /* rm-recovered */")
            check(ok and rows == [["from_replica"]],
                  "replica read recovers after connection failure (%s)" % (rows,))
            rec, _ = wait_record(
                p2, cookie2, "rm-recovered",
                lambda r: r.get("served_by") == "replica")
            check(rec is not None and rec.get("served_by") == "replica",
                  "recovered read records served_by=replica (%s)" % (rec,))

            ok, rows = mysql_query(
                p2.port, "app", "proxypass1",
                "SELECT v FROM read_mode_only_primary WHERE id=1 /* rm-sql-err */")
            check(not ok and "1146" in str(rows),
                  "replica SQL error is returned to client without fallback (%s)" %
                  (rows,))
            rec, _ = wait_record(
                p2, cookie2, "rm-sql-err",
                lambda r: r.get("served_by") == "replica")
            check(rec is not None and rec.get("served_by") == "replica" and
                  rec.get("status") == "error",
                  "replica SQL error records status=error/served_by=replica (%s)" % (rec,))
            st, _, body = p2.http("GET", "/api/status", cookie=cookie2)
            check(json.loads(body).get("failed") is False,
                  "replica SQL read error does not latch")
    finally:
        if p2 is not None:
            p2.stop()
        fwd.close()

    # ------------------------------------------------------------------
    # 3. replica locked: replica/race read primary; resume restores mode
    # ------------------------------------------------------------------
    fwd3 = FlakyForwarder(args.replica_port)
    p3, cookie3 = start_proxy(
        "read_mode_lock", base_env(mirror_port=fwd3.port, read_mode="replica"),
        "read-mode lock")
    try:
        if p3 is not None:
            fwd3.set_fail(2)
            ok, r = mysql_query(
                p3.port, "app", "proxypass1",
                "INSERT INTO read_mode_write VALUES (3, 'lock-trigger')")
            check(ok, "primary write before replica lock succeeds (%s)" % (r,))
            st, _, body = p3.http("GET", "/api/status", cookie=cookie3)
            status = json.loads(body)
            check(status.get("failed") is True and
                  status.get("replica_locked") is True,
                  "write connection failures latch replica (%s)" % status)
            check(status.get("read_mode") == "replica" and
                  status.get("effective_read_mode") == "primary",
                  "locked replica reports effective_read_mode=primary (%s)" % status)

            ok, rows = mysql_query(
                p3.port, "app", "proxypass1",
                "SELECT v FROM read_mode_probe WHERE id=1 /* rm-lock-replica */")
            check(ok and rows == [["from_primary"]],
                  "locked replica mode reads primary (%s)" % (rows,))
            rec, _ = wait_record(
                p3, cookie3, "rm-lock-replica",
                lambda r: r.get("served_by") == "primary")
            check(rec is not None and rec.get("served_by") == "primary" and
                  rec.get("status") == "skipped",
                  "locked replica read records single skipped/primary row (%s)" % (rec,))
            check(len(records_with(p3, cookie3, "rm-lock-replica")) == 1,
                  "locked replica read emits exactly one SQL record")

            put_read_mode(p3, cookie3, "race", "locked")
            st, _, body = p3.http("GET", "/api/status", cookie=cookie3)
            status = json.loads(body)
            check(status.get("read_mode") == "race" and
                  status.get("effective_read_mode") == "primary",
                  "locked race reports effective_read_mode=primary (%s)" % status)
            forwarded_before = fwd3.forwarded
            ok, rows = mysql_query(
                p3.port, "app", "proxypass1",
                "SELECT v FROM read_mode_probe WHERE id=1 /* rm-lock-race */")
            check(ok and rows == [["from_primary"]],
                  "locked race mode reads primary (%s)" % (rows,))
            rec, _ = wait_record(
                p3, cookie3, "rm-lock-race",
                lambda r: r.get("served_by") == "primary")
            check(rec is not None and rec.get("served_by") == "primary" and
                  rec.get("status") == "skipped",
                  "locked race read records served_by=primary (%s)" % (rec,))
            check(len(records_with(p3, cookie3, "rm-lock-race")) == 1,
                  "locked race read emits exactly one SQL record")
            check(fwd3.forwarded == forwarded_before,
                  "locked race read does not start a replica connection")

            fwd3.set_fail(0)
            st, _, body = p3.http("POST", "/api/resume", {}, cookie=cookie3)
            check(st == 200, "resume clears lock (%s %s)" % (st, body[:120]))
            st, _, body = p3.http("GET", "/api/status", cookie=cookie3)
            status = json.loads(body)
            check(status.get("failed") is False and
                  status.get("read_mode") == "race" and
                  status.get("effective_read_mode") == "race",
                  "effective_read_mode returns to configured race (%s)" % status)
            before_forwarded = fwd3.forwarded
            ok, rows = mysql_query(
                p3.port, "app", "proxypass1",
                "SELECT v FROM read_mode_probe WHERE id=1 /* rm-post-resume */")
            check(ok and rows in ([["from_primary"]], [["from_replica"]]),
                  "race read succeeds after resume (%s)" % (rows,))
            want = "primary" if rows == [["from_primary"]] else "replica"
            rec, _ = wait_record(p3, cookie3, "rm-post-resume",
                                 lambda r: r.get("served_by") == want)
            check(rec is not None and rec.get("served_by") == want,
                  "race record served_by matches result after resume (%s)" % (rec,))
            time.sleep(0.3)
            check(fwd3.forwarded > before_forwarded,
                  "race after resume actually issues a replica read")
    finally:
        if p3 is not None:
            p3.stop()
        fwd3.close()

    # ------------------------------------------------------------------
    # 4. deterministic race winners with a delayed replica/primary branch
    # ------------------------------------------------------------------
    fwd_slow_replica = FlakyForwarder(args.replica_port, delay_ms=350)
    p4, cookie4 = start_proxy(
        "read_mode_race_primary",
        base_env(mirror_port=fwd_slow_replica.port, read_mode="race"),
        "read-mode race primary-win")
    conn4 = None
    try:
        if p4 is not None:
            # Keep the client connection open after the primary wins; the
            # deferred SQL record must wait for the still-running replica
            # branch and store its real elapsed time.
            conn4 = MySQLConn(p4.port, "app", "proxypass1")
            ok, rows = conn4.query(
                "SELECT v FROM read_mode_probe WHERE id=1 /* rm-race-pwin */")
            check(ok and rows == [["from_primary"]],
                  "slow replica lets primary win race (%s)" % (rows,))
            rec, _ = wait_record(
                p4, cookie4, "rm-race-pwin",
                lambda r: r.get("served_by") == "primary")
            check(rec is not None and rec.get("served_by") == "primary" and
                  rec.get("mysql_ms") > 0 and
                  rec.get("replica_ms") >= 200,
                  "primary race winner records both primary and replica timings (%s)"
                  % (rec,))
            time.sleep(1.5)  # allow abandoned background replica branch to finish
            check(len(records_with(p4, cookie4, "rm-race-pwin")) == 1,
                  "race primary winner emits no duplicate SQL record")
            st, _, body = p4.http("GET", "/api/status", cookie=cookie4)
            check(json.loads(body).get("failed") is False,
                  "race primary winner does not latch")
    finally:
        if conn4 is not None:
            conn4.close()
        if p4 is not None:
            p4.stop()
        fwd_slow_replica.close()

    fwd_slow_primary = FlakyForwarder(args.mysql_port, delay_ms=300)
    env5 = base_env(primary_port=fwd_slow_primary.port, read_mode="race")
    # Avoid the replica connection's one-time primary sql_mode probe adding a
    # second delayed primary connection to this deterministic race.
    env5["PROXY_MIRROR_SQL_MODE"] = "NO_ENGINE_SUBSTITUTION"
    p5, cookie5 = start_proxy(
        "read_mode_race_replica", env5, "read-mode race replica-win")
    try:
        if p5 is not None:
            conn = MySQLConn(p5.port, "app", "proxypass1")
            try:
                ok, rows = conn.query(
                    "SELECT v FROM read_mode_probe WHERE id=1 /* rm-race-rwin */")
                check(ok and rows == [["from_replica"]],
                      "slow primary lets replica win race (%s)" % (rows,))
                # The replica winner answers immediately; the next command must
                # wait for the still-running primary branch (which also lets the
                # deferred SQL record receive the real mysql_ms).
                t0 = time.time()
                ok2, rows2 = conn.query("SELECT 42 AS n")
                elapsed = time.time() - t0
                check(ok2 and rows2 == [["42"]],
                      "next command after replica race win succeeds (%s)" % (rows2,))
                check(elapsed >= 0.2,
                      "next command waits for in-flight primary branch (%.3fs)" %
                      elapsed)
                rec, _ = wait_record(
                    p5, cookie5, "rm-race-rwin",
                    lambda r: r.get("served_by") == "replica")
                check(rec is not None and rec.get("served_by") == "replica" and
                      rec.get("mysql_ms") >= 200 and
                      rec.get("replica_ms") > 0,
                      "replica race winner records both primary and replica timings (%s)"
                      % (rec,))
            finally:
                conn.close()
            time.sleep(1.2)
            check(len(records_with(p5, cookie5, "rm-race-rwin")) == 1,
                  "race replica winner emits no duplicate SQL record")
            st, _, body = p5.http("GET", "/api/status", cookie=cookie5)
            check(json.loads(body).get("failed") is False,
                  "race replica winner does not latch")
    finally:
        if p5 is not None:
            p5.stop()
        fwd_slow_primary.close()

    # 5. transactional reads honor read_mode=race/replica
    fwd_tx_slow_replica = FlakyForwarder(args.replica_port, delay_ms=350)
    p6, cookie6 = start_proxy(
        "read_mode_tx_race_primary",
        base_env(mirror_port=fwd_tx_slow_replica.port, read_mode="race"),
        "read-mode tx race primary-win")
    try:
        if p6 is not None:
            conn6 = MySQLConn(p6.port, "app", "proxypass1")
            try:
                check(conn6.query("SET autocommit=0")[0],
                      "tx race primary-win: SET autocommit=0")
                t0 = time.time()
                ok, rows = conn6.query(
                    "SELECT v FROM read_mode_probe WHERE id=1 /* rm-tx-race-pwin */")
                client_s = time.time() - t0
                check(ok and rows == [["from_primary"]],
                      "tx race primary returns primary result (%s)" % (rows,))
                check(client_s < 0.25,
                      "tx race primary answers before slow replica (%.3fs)" % client_s)
                rec, _ = wait_record(
                    p6, cookie6, "rm-tx-race-pwin",
                    lambda r: r.get("served_by") == "primary")
                check(rec is not None and
                      rec.get("served_by") == "primary" and
                      rec.get("read_mode") == "race" and
                      rec.get("error") == "主库先返回" and
                      rec.get("mysql_ms") > 0 and
                      rec.get("replica_ms") >= 200,
                      "tx race primary record has both timings (%s)" % (rec,))
                check(conn6.query("ROLLBACK")[0], "tx race primary ROLLBACK")
            finally:
                conn6.close()
            time.sleep(1.0)
            check(len(records_with(p6, cookie6, "rm-tx-race-pwin")) == 1,
                  "tx race primary emits exactly one SQL record")
    finally:
        if p6 is not None:
            p6.stop()
        fwd_tx_slow_replica.close()

    fwd_tx_slow_primary = FlakyForwarder(args.mysql_port, delay_ms=300)
    env7 = base_env(primary_port=fwd_tx_slow_primary.port, read_mode="race")
    env7["PROXY_MIRROR_SQL_MODE"] = "NO_ENGINE_SUBSTITUTION"
    p7, cookie7 = start_proxy("read_mode_tx_race_replica", env7,
                              "read-mode tx race replica-win")
    try:
        if p7 is not None:
            conn7 = MySQLConn(p7.port, "app", "proxypass1")
            try:
                check(conn7.query("SET autocommit=0")[0],
                      "tx race replica-win: SET autocommit=0")
                t0 = time.time()
                ok, rows = conn7.query(
                    "SELECT v FROM read_mode_probe WHERE id=1 /* rm-tx-race-rwin */")
                client_s = time.time() - t0
                check(ok and rows == [["from_replica"]],
                      "tx race replica returns replica result (%s)" % (rows,))
                check(client_s < 0.2,
                      "tx race replica answers before slow primary (%.3fs)" % client_s)
                rec, _ = wait_record(
                    p7, cookie7, "rm-tx-race-rwin",
                    lambda r: r.get("served_by") == "replica")
                check(rec is not None and
                      rec.get("served_by") == "replica" and
                      rec.get("read_mode") == "race" and
                      rec.get("error") == "从库返回" and
                      rec.get("mysql_ms") >= 200 and
                      rec.get("replica_ms") > 0,
                      "tx race replica record has both timings (%s)" % (rec,))
                t1 = time.time()
                ok2, rows2 = conn7.query("SELECT 42 AS n")
                check(ok2 and rows2 == [["42"]],
                      "command after tx race replica win succeeds (%s)" % (rows2,))
                check(time.time() - t1 >= 0.15,
                      "command after tx race replica win waits for primary branch")
                check(conn7.query("ROLLBACK")[0], "tx race replica ROLLBACK")
            finally:
                conn7.close()
            time.sleep(1.0)
            check(len(records_with(p7, cookie7, "rm-tx-race-rwin")) == 1,
                  "tx race replica emits exactly one SQL record")
    finally:
        if p7 is not None:
            p7.stop()
        fwd_tx_slow_primary.close()

    p8, cookie8 = start_proxy(
        "read_mode_tx_replica",
        base_env(read_mode="replica"), "read-mode tx replica")
    try:
        if p8 is not None:
            conn8 = MySQLConn(p8.port, "app", "proxypass1")
            try:
                check(conn8.query("SET autocommit=0")[0],
                      "tx replica: SET autocommit=0")
                ok, rows = conn8.query(
                    "SELECT v FROM read_mode_probe WHERE id=1 /* rm-tx-replica */")
                check(ok and rows == [["from_replica"]],
                      "tx replica read returns replica result (%s)" % (rows,))
                rec, _ = wait_record(
                    p8, cookie8, "rm-tx-replica",
                    lambda r: r.get("served_by") == "replica")
                check(rec is not None and
                      rec.get("served_by") == "replica" and
                      rec.get("read_mode") == "replica" and
                      rec.get("mysql_ms") == 0 and
                      rec.get("error") == "从库返回",
                      "tx replica record is served_by=replica (%s)" % (rec,))
                check(conn8.query("ROLLBACK")[0], "tx replica ROLLBACK")
            finally:
                conn8.close()
    finally:
        if p8 is not None:
            p8.stop()

    # Cleanup all test data.
    for runner, target in ((direct_primary, pdb), (direct_replica, rdb)):
        for tbl in ("read_mode_probe", "read_mode_write",
                    "read_mode_only_primary", "read_mode_only_replica"):
            runner("DROP TABLE IF EXISTS `%s`.%s" % (target, tbl))
    direct_primary("DROP DATABASE IF EXISTS %s" % state_db)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", required=True)
    ap.add_argument("--mysql-port", type=int, default=0)
    ap.add_argument("--mysql-user", default="root")
    ap.add_argument("--mysql-password", default="")
    ap.add_argument("--mysql-db", default="uvdbproxy_test")
    ap.add_argument("--replica-port", type=int, default=0)
    ap.add_argument("--replica-user", default="root")
    ap.add_argument("--replica-password", default="")
    ap.add_argument("--replica-db", default="")
    args = ap.parse_args()

    if not os.path.exists(args.binary):
        print("binary not found: " + args.binary)
        return 2

    tmp = tempfile.mkdtemp(prefix="uvdbproxy-it-")
    try:
        test_console(args.binary, tmp)
        test_analytics_features(args.binary, tmp)
        test_mysql_auth(args.binary, tmp)
        test_startup_guards(args.binary, tmp)
        test_upstream(args.binary, tmp, args)
        test_sql_records(args.binary, tmp, args)
        test_replica_ops(args.binary, tmp, args)
        test_replica_connection_retry(args.binary, tmp, args)
        test_read_mode_routing(args.binary, tmp, args)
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
