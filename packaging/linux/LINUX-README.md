# uvdbproxy 0.2.3 Linux x64 quick start

1. Extract the zip to a writable directory, e.g. `/opt/uvdbproxy`.
2. Start:
   ```
   ./run.sh
   ```
   or directly:
   ```
   ./uvdbproxy --config proxy.ini --data-dir data
   ```
   On the very first start you do not need to edit `proxy.ini` first; the
   defaults are enough for the console to come up.
3. Open `http://127.0.0.1:3308/setup` and create the admin password and proxy
   account first. MySQL clients are rejected with 1045 until this step is
   complete (expected security behavior).
4. Log in at `http://127.0.0.1:3308/login`, open 「设置」, fill in the
   primary (MySQL 8) and replica connection fields including their passwords
   (passwords show/hide in password fields), save, then restart `uvdbproxy` so the new
   `proxy.ini` takes effect.
5. MySQL clients connect to `127.0.0.1:3307` with the **proxy account** you
   created in step 3 (not the upstream MySQL account).
6. WebSocket live refresh is opt-in in 「代理控制」 («实时推送 (WebSocket)»).
   It uses `/api/ws` with the login Cookie; when off or disconnected the page
   falls back to 5-second polling.
7. Validation guards reject primary/replica on the same host+port and any
   upstream pointing back at this service's listen/web port.

Notes for this build:
- `lib/` contains the bundled non-glibc shared libraries and `uvcpp` itself;
  the binary uses `$ORIGIN/lib` RPATH. Do not move `uvdbproxy` away from `lib/`.
- Default listeners are loopback-only. Do not use `--allow-remote` on an
  untrusted network without a firewall/TLS.
- Built on Ubuntu 22.04 (glibc 2.35) for Linux x86_64 compatibility; older
  glibc systems may not run it.
- `replica_engine=mariadb` / `wodenbase` are experimental; only `mysql` is fully
  validated in 0.2.3.
