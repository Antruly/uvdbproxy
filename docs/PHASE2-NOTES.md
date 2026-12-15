# 0.1.0 Phase 2/3 notes — SQL records, data list/analysis, replica recompare/resync

日期：2026-12-15。Phase 2 增加 SQLite 语句记录、数据列表与数据分析接口/标签页；Phase 3 增加从库重新比对和表重同步。

## SQL 记录

- 文件：`<data_dir>/sql-timing.sqlite3`，同一目录内 WAL 文件；数据目录和数据库文件权限 `0600/0700`。
- 表：`sql_records`，字段 `ts, connection_id, kind, sql, table_count, status, mysql_ms, replica_ms,
  affected_rows, error, replica_engine`。
- 写入路径：`SqlStore::enqueue()` 只入有界队列（默认 10000），独立线程批量事务写入；
  队列满时丢弃最旧记录并累计 `dropped_queue`，不阻塞转发。
- 状态：`success`、`inconsistent`、`row_order`、`error`。
- SQL 类型：`SELECT/UPDATE/INSERT/DELETE/DDL/OTHER`；单表/多表按语句扫描计数。
- 敏感值：`IDENTIFIED ... BY` / `PASSWORD` 片段做掩码；截断按 UTF-8 边界。

## 接口（均需管理员会话）

- `GET /api/sql?limit=&offset=&kind=&status=&duration=&q=`：
  - `duration=lt1` 表示 `<1s`，`duration=1..10` 表示 `>=N 秒`（按 `mysql_ms`）。
  - 新记录在前，返回 `total/limit/offset/records`。
- `GET /api/analysis?range=today|all`：总数、状态分布、SQL 类型分布、单表/多表、耗时桶、
  p50/p95/max、Top slow、队列丢弃数。
- `GET /api/sql/export.csv`：导出当前过滤结果。
- `GET /api/replica/tables`：目标库表清单及从库是否存在。
- `POST /api/replica/recompare`：`{"table":"t"}` 或全部表；逐行值比较（`CHECKSUM TABLE` 仅作参考，不跨引擎比较）。
- `POST /api/replica/resync`：`{"table":"t","confirm":true}` 或 `{"all":true,"confirm":true}`；
  只从主库 `SHOW CREATE TABLE` / `SELECT *`，只向从库 `DROP/CREATE/INSERT`；
  主从相同 `host:port+db` 拒绝，避免删除主库表。

## 数据列表 / 数据分析 / 设置页面

旧版内嵌控制台增加四个标签：概览、数据列表、数据分析、设置。

- 数据列表：类型、状态、耗时（含 `<1s`）、搜索、分页；显示两边耗时、状态、影响行数。
- 数据分析：总数/成功/不一致/错误、状态和 SQL 类型分布、单表/多表、耗时桶、p50/p95、Top slow。
- 设置：读取 `/api/config`，编辑非敏感字段并写入 `proxy.ini`（提示需重启），不接收密码。

## 事务与从库连接修复

- 显式事务（`START TRANSACTION`/`BEGIN`、`COMMIT`、`ROLLBACK`）按顺序镜像到从库写连接；
  事务内读只走主库，避免从库读连接看到未提交状态。
- 从库写连接在写语句完成后保持复用，ROLLBACK 能同时回滚从库。
- 从库读连接不再借用写连接，保证临时表/事务隔离（这也是 `rec_tmp_probe` 错误注入测试成立的前提）。
- `SAVEPOINT`/`ROLLBACK TO`、`SET autocommit=0` 仍未完整支持，文档已标注。

## 验证摘要

- `ctest`：2/2（unit 195 checks / integration console 50s）
- `tests/integration_test.py` 独立主从：`253 checks, 0 failures`
- 额外本地 E2E 脚本：主从同步/回滚/不一致/重比对/重同步/数据列表分析 55 checks；
  从库停机恢复 15 checks，全部通过
- 真实 `mysql` 8 客户端：错误密码 1045；正确账号 CRUD 成功，从库一致

详细证据见 `docs/VERIFICATION-0.1.0.md`。

## 已知限制

- resync/recompare 把主库整表读入内存（`SELECT *`），超大表需分批流式；BLOB 文本按 hex 字面量，
  GEOMETRY/特殊类型未逐一验证。
- resync 逐表持有进程级互斥锁，期间其他重比对/重同步请求串行等待。
- resync 的 CREATE 直接执行主库 DDL；如果 DDL 自带库名或依赖未选中的外键表，可能失败并回报。
- 从库同步仍是同步等待从库（`write_timeout_ms`），不是独立异步 worker。
- 控制台仍是功能版旧界面，新视觉设计尚未合入；无亮暗自动主题。
- 上游 MySQL TLS、持久化 outbox、模式 B/C、MariaDB/Wodenbase 兼容性矩阵尚未实现。
