# uvdbproxy 0.1.0 本地功能验证报告

日期：2026-12-15
环境：Linux Mint，MySQL 8.0.46 主库 `127.0.0.1:13306`，独立 MySQL 8.0.46 从库 `127.0.0.1:13316`，
uvdbproxy Debug 构建 `/tmp/uvdbproxy-build/uvdbproxy`。

## 1. 构建与自动化测试

```bash
cmake -S /home/zwy/projects/uvdbproxy -B /tmp/uvdbproxy-build \
  -DCMAKE_BUILD_TYPE=Debug \
  -DUVCPP_ROOT=/home/zwy/.local/uvcpp-1.9.1/usr \
  -DMYSQLCLIENT_ROOT=/home/zwy/.local/mysqlclient-dev/usr
cmake --build /tmp/uvdbproxy-build -j2
ctest --test-dir /tmp/uvdbproxy-build --output-on-failure
```

结果：

```text
BUILD=0
unit_tests        Passed (195 checks, 0 failures)
integration_tests Passed (50.8s)
100% tests passed, 0 tests failed out of 2
```

完整主从集成测试：

```bash
TMPDIR=/tmp python3 tests/integration_test.py \
  --binary /tmp/uvdbproxy-build/uvdbproxy \
  --mysql-port 13306 --mysql-user root --mysql-password '' --mysql-db uvdbproxy_test \
  --replica-port 13316 --replica-user root --replica-password '' --replica-db uvdbproxy_test
```

结果：`253 checks, 0 failures`。

## 2. 主从同步、事务与失败恢复实测

脚本来源：本地 E2E 验证（与 `tests/integration_test.py` 相同的代理认证/MySQL 协议）。

### 2.1 各种写入同步

```text
DDL CREATE、INSERT（多行，含引号/换行/UTF-8/NULL）、UPDATE、DELETE 经代理执行
主库: [['1','one',"O'Brien",'10'], ['2','TWO','NULL','21']]
从库: [['1','one',"O'Brien",'10'], ['2','TWO','NULL','21']]
结论: 主从完全一致
```

### 2.2 显式事务

同一客户端连接内：

```text
START TRANSACTION; INSERT id=9; ROLLBACK; SELECT COUNT(*) -> 0
主库 id=9 计数: 0
从库 id=9 计数: 0

START TRANSACTION; INSERT id=10; COMMIT; SELECT COUNT(*) -> 1
主库 id=10 计数: 1
从库 id=10 计数: 1
```

修复前发现并修复的问题：从库写连接在每条语句后被丢弃，导致事务各语句落在不同连接上，
ROLLBACK 后从库仍保留未提交行；同时从库读连接会误用写连接。修复后写连接复用、
读连接独立，并新增 `ROLLBACK` 回归测试（253 项集成测试内）。

### 2.3 数据不一致 -> 停止从库 -> 主库继续

```text
手工将从库 sync_items.id=1 改为 TAMPERED
经代理 SELECT: 返回主库值 one
/api/status: failed=true
随后代理 UPDATE id=1 -> after: 主库=after，从库仍 TAMPERED
```

### 2.4 重新比对与重新同步表

```text
POST /api/replica/recompare {"table":"sync_items"}
  => equal=false, primary_rows=3, replica_rows=3,
     primary_checksum=..., replica_checksum=...（不相等）

POST /api/replica/resync {"table":"sync_items","confirm":true}
  => ok=true, rows_copied=3,
     compare.equal=true, 两边 checksum 相等

POST /api/resume
  之后 INSERT id=4 -> 主库/从库都出现，重新比对 equal=true
```

表在从库被 DROP 的场景：

```text
从库 DROP TABLE sync_items
代理 UPDATE id=2 -> 主库成功，状态失败（write_failed），从库无该表
POST /api/replica/resync => rows_copied=4, compare.equal=true
```

### 2.5 从库宕机

```text
关闭从库 MySQL（mysqladmin shutdown）
代理 UPDATE -> 主库成功；从库路径锁定；SELECT 经由代理返回主库结果，耗时 0.02s
重启从库 -> recompare 检测到 checksum 不同（equal=false）
resync -> rows_copied=1, equal=true
resume -> 新 INSERT 同步到从库，计数=2
```

E2E 小结：

```text
主从/不一致/重同步/数据列表分析: 55 checks, 0 failures
从库宕机恢复:                     15 checks, 0 failures
```

## 3. 数据列表与数据分析

控制台页面（`GET /`，需管理员会话）包含四个标签：

```text
概览 / 数据列表 / 数据分析 / 设置
```

`/api/sql` 实测（本次 E2E 共 19 条记录）：

- `status=inconsistent`：只返回不一致记录
- `kind=UPDATE`：只返回 UPDATE 记录
- `duration=lt1`：全部 `mysql_ms < 1000`
- `duration=1`：包含 `SELECT SLEEP(1.05)` 的慢查询（`mysql_ms >= 1000`）
- `q=missing-case`：命中对应 SQL
- 返回字段含 `kind/status/table_count/mysql_ms/replica_ms/affected_rows/replica_engine`，不含密码

`/api/analysis?range=all` 实测：

```text
total=19
status_counts 之和 = 19
kind_counts 之和 = 19
single_table + multi_table = 19
p50=21ms, p95=1070ms, max=1070ms
```

SQLite 文件：`<data_dir>/sql-timing.sqlite3`，权限 `0600`（实测）。

## 4. 真实 mysql 8 客户端鉴权

```text
POST /api/setup -> {"ok":true,...}
mysql -uapp -pwrong -> ERROR 1045 (28000): Access denied for user (using password: YES)
mysql -uapp -p<正确密码> -> CREATE/INSERT/UPDATE/SELECT 成功；从库直接查询得到同一行
代理日志记录 "rejected at handshake: bad proxy credentials"，未记录密码
```

## 5. 控制台/接口回归

`tests/integration_test.py` 覆盖并通过：

- 初始化只能一次、登录/登出、Cookie 属性、401 要求
- 非回环监听需 allow_remote、模式 B/C 拒绝、未知引擎拒绝、实验性引擎标记
- 配置读取/写入、拒绝密码字段、跨域 Origin 拒绝
- 读差异（排序差异/内容差异/错误）状态分类
- `/api/sql` 过滤、分页、`/api/sql/export.csv`
- 从库表清单、重比对（含不存在表/注入名/同 host:port+db 拒绝）、重同步（245 行批量）、审计日志
- `ROLLBACK` 同步回归

## 6. 未验证 / 已知边界

- **新视觉前端**（独立设计稿）尚未合入当前控制台；当前为功能版标签页。未用浏览器做像素/主题验证。
- 上游 MySQL TLS 尚未实现；非回环部署需额外网络隔离。
- 从库同步仍是同步等待（最长 `write_timeout_ms` 默认 30s），独立 worker/有界队列未改造。
- 大表 resync 整表读入内存；BLOB 以 hex 处理，GEOMETRY 等特殊类型未逐一验证。
- `SAVEPOINT`/`ROLLBACK TO`、`SET autocommit=0` 不完整镜像（已文档标注）。
- MariaDB / Wodenbase 从库引擎仅有配置/状态标记，没有本轮兼容性实测。
