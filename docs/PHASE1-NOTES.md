# 0.1.0 Phase 1 notes — identity, setup, authentication, safe defaults

> 后续 Phase 2/3 已补上 SQLite 计时、数据列表/分析、重新比对和表重同步，见
> `docs/PHASE2-NOTES.md` 与 `docs/VERIFICATION-0.1.0.md`。本文件保留 Phase 1 时的范围记录。

日期：2026-12-15。范围：首个可运行基础；不包含 SQLite 计时、完整前端重设计、
模式 B/C、故障切换、持久化 outbox 和全表重同步。

## 已完成

- 项目从 `mysql-dual-proxy` 迁移到 `uvdbproxy`，版本 `0.1.0`，MIT，README/CI/贡献/安全文档。
- 新增 `--data-dir`、`--listen-host/port`、`--web-host/port`、`--mode`、`--allow-remote`；
  默认 `127.0.0.1:3307`（代理）和 `127.0.0.1:3308`（控制台）。
- 首次启动 `/setup`：设置管理员 + 代理访问账号；`auth.json` 原子写入并强制 `0600`。
- 管理员密码 PBKDF2-HMAC-SHA256（16 字节盐，210000 次迭代）；代理密码只保存
  `mysql_native_password` 双 SHA1 哈希。
- 控制台登录会话：`uvdbproxy_session` Cookie（HttpOnly、SameSite=Strict、12 小时），
  所有 `/api/*`（除 setup/login/logout/healthz）和页面都需要会话。
- 未初始化时 MySQL 客户端一律 1045 拒绝；初始化后校验 `mysql_native_password`
  scramble，错误/未知用户/空密码均返回通用 1045。
- 非回环监听必须显式 `--allow-remote` 或 `UVDBPROXY_ALLOW_REMOTE=1`，否则拒绝启动。
- 模式仅接受 `mirror_test`；`read_write_split`/`failover` 启动时明确拒绝。
- `primary_engine` 只接受 `mysql`；`replica_engine` 接受 `mysql`/`mariadb`/`wodenbase`，
  非 `mysql` 在状态中标记 `experimental=true`、`engine_status=experimental`。
- `GET /api/config` 返回非敏感有效配置和字段来源；`PUT /api/config` 写 `proxy.ini`
  （`0600`，要求重启），拒绝密码字段，拒绝未允许的非回环监听。
- `scramble` 使用 OpenSSL 随机字节，不再按 connection id 生成。

## 本地验证证据

构建：

```text
$ cmake -S . -B /tmp/uvdbproxy-build -DCMAKE_BUILD_TYPE=Debug \
    -DUVCPP_ROOT=/home/zwy/.local/uvcpp-1.9.1/usr \
    -DMYSQLCLIENT_ROOT=/home/zwy/.local/mysqlclient-dev/usr
$ cmake --build /tmp/uvdbproxy-build -j2
BUILD=0
```

CTest：

```text
$ ctest --test-dir /tmp/uvdbproxy-build --output-on-failure
1/2 Test #1: unit_tests ....................... Passed 0.41 sec
2/2 Test #2: integration_tests ................ Passed 50.89 sec
100% tests passed, 0 tests failed out of 2
```

完整集成（含本地 MySQL 8 上游）：

```text
$ TMPDIR=/tmp python3 tests/integration_test.py \
    --binary /tmp/uvdbproxy-build/uvdbproxy \
    --mysql-port 13306 --mysql-user root --mysql-password '' --mysql-db test
96 checks, 0 failures
```

真实 `mysql` 8 客户端（启用主库 13306，独立 MySQL 从库 13316，同库 `test`）：

```text
错误密码:
ERROR 1045 (28000): Access denied for user (using password: YES)

正确代理账号:
CREATE TABLE dual_probe ...; INSERT ...; UPDATE ...; SELECT * FROM dual_probe;
id  v
1   b

主库 SELECT: id=1, v=b
从库 SELECT: id=1, v=b
```

不一致隔离实测：手工把从库改为 `REPLICA` 后通过代理查询，代理记录 `read_diff`
并锁定从库支路；随后通过代理执行 `UPDATE ... SET v='after'`：

```text
主库: id=1, v=after   （业务继续成功）
从库: id=1, v=REPLICA （不再收到写入）
proxy-diff.jsonl: kind=read_diff, first_diff.mysql='b', first_diff.wodenbase='REPLICA'
proxy-state.json: failed=true, reason=read_diff
```

## 未验证 / 已知限制

- **MinGW/Windows 构建未在本轮验证**；本轮只完成 Linux 构建和本地测试。
- 控制台仍是旧版内嵌页面；`proxy-console-redesign.html` 设计稿尚未合入。
  SQLite 计时、数据分析页和新的“成功/错误/不一致/排序差异”状态筛选尚未实现。
- 管理员会话只在内存中，进程重启后需要重新登录；没有会话持久化。
- 没有登录/Setup 速率限制；默认只监听回环，部署到远端前必须加 TLS/反向代理。
- 上游 MySQL TLS 仍沿用基线行为（`SSL_MODE_DISABLED`），非回环上游的 TLS 加固尚未完成。
- 从库同步仍是基线行为：主库响应可能等待从库；独立 worker/有界队列尚未改造。
- 模式 B/C 只做了配置拒绝和文档计划；没有实现读写分离或故障切换。
- 从库引擎 `mariadb`/`wodenbase` 只有显式选择/实验性标记，没有各自兼容性测试。
- 全表重同步、持久化 outbox、ON UPDATE 时间同步、SQLite 计时均未实现。

## 下一步

1. 控制台配置页把主库/从库、引擎、模式和监听地址接到 `/api/config`；合入新前端。
2. 从库同步支路独立线程/有界队列，主库响应不等待从库。
3. 上游 TLS 选项和非回环安全默认值。
4. SQLite SQL 计时 + 明细/分析。
5. MySQL-protocol 兼容引擎的矩阵测试（MariaDB/Wodenbase）。
