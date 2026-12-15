# uvdbproxy 0.2.3 Windows x64 quick start

1. Extract the zip into a writable folder, e.g. `D:\uvdbproxy`.
2. Double-click `run.bat`, or from cmd:
   ```
   uvdbproxy.exe --config proxy.ini --data-dir data
   ```
   `run.bat` copies `proxy.ini.example` on first run; the defaults are enough
   for the console to come up, no manual INI editing is required first.
3. Open the console at <http://127.0.0.1:3308/setup> and set the admin password
   and the proxy account first. MySQL clients are rejected with 1045 until this
   step completes (expected security behavior).
4. Log in, open 「设置」, fill in primary (MySQL 8) and replica connections
   including their passwords (password fields with show/hide), and save. Restart
   `uvdbproxy` so the new `proxy.ini` takes effect.
5. MySQL clients connect to `127.0.0.1:3307` with the **proxy account** created
   in step 3, not the upstream MySQL account.
6. WebSocket live refresh is opt-in: open 「代理控制」 and enable
   「实时推送 (WebSocket)」. It uses `/api/ws` with the login Cookie; when off
   or disconnected the page falls back to 5-second polling.
7. Validation guards reject primary/replica on the same host+port and any
   upstream pointing back at this service's listen/web port.

Notes for this build:
- All non-system DLLs are in this folder: `libuvcpp.dll`, `libmariadb.dll`,
  its auth plugins, and the MinGW runtime DLLs. Keep them next to `uvdbproxy.exe`.
- Default listeners are loopback-only. Do not use `--allow-remote` on an
  untrusted network without a firewall/TLS.
- 0.2.3 does not apply Windows NTFS ACL hardening to `data_dir` or credential
  files (POSIX 0600 checks are skipped on Windows); restrict folder access
  yourself.
- `replica_engine=mariadb` / `wodenbase` are experimental; only `mysql` is
  fully validated in 0.2.3.
