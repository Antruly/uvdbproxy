# MySQL 场景覆盖与验证（2026-12-16）

## 已自动化/实测通过

- MySQL 8.0.46 主库 + MySQL 从库：253 checks, 0 failures；CTest 2/2。
- Wodenbase 1.1.0 本地矩阵：140 checks, 0 failures（基础/扩展/ON UPDATE/事务缓冲/大数据并发）。
- SQL 场景矩阵（`tests` 外的本地脚本，MySQL 主从）：
  - 生成列（STORED）创建、插入、更新
  - 视图创建与查询
  - 多表 UPDATE 与多表 DELETE（修复了 `ON chi.pid` 被误判为 schema 引用的问题）
  - `INSERT ... SELECT`、`INSERT IGNORE`
  - `UPDATE ... ORDER BY ... LIMIT`
  - CTE、窗口函数 `ROW_NUMBER()`
  - utf8mb4 / 中文 / emoji / 引号
  - 触发器 AFTER UPDATE 审计表
  - `ALTER TABLE ADD/DROP COLUMN`、`RENAME TABLE`
  - 临时表（单连接内）
- 预处理语句（libmysqlclient C 客户端实测）：
  - `COM_STMT_PREPARE` / `EXECUTE` / `CLOSE`
  - SELECT 预处理响应返回列元数据（libmysqlclient `mysql_stmt_result_metadata` 读到 2 列）；
    DML 语句没有结果集，`meta=null` 属正常
  - 整型、字符串、NULL、DOUBLE、DECIMAL、DATETIME、DATE、VARBINARY 参数的二进制结果读取
  - 参数化 INSERT / SELECT 正确同步到 Wodenbase
- 上游 TLS：`PROXY_PRIMARY_TLS=required` 与 `verify_ca`（`PROXY_PRIMARY_TLS_CA=/tmp/mysql-test/ca.pem`）
  连接 MySQL 8 实测 `Ssl_cipher=TLS_AES_256_GCM_SHA384`。
- 废弃/拒绝命令：COM_SLEEP/0x00、COM_FIELD_LIST、COM_CREATE_DB、COM_DROP_DB、COM_REFRESH、
  COM_SHUTDOWN、COM_STATISTICS、COM_PROCESS_INFO、COM_CONNECT、COM_PROCESS_KILL、COM_DEBUG、
  COM_TIME、COM_DELAYED_INSERT、COM_CHANGE_USER 均返回 ERR 包（不静默丢弃）。

## 已知边界（尚未覆盖）

- `COM_STMT_FETCH`/服务端游标不支持，预处理语句的 `COM_STMT_EXECUTE` 走文本 SQL 代入而非主库
  原生 prepared statement，非幂等表达式在从库重放时可能与主库不同；PREPARE 元数据依赖主库
  `mysql_stmt_prepare`，会额外占用一次主库往返。
- `LOAD DATA`、`SELECT ... INTO OUTFILE`、存储过程多结果集/游标、XA、LOCK/UNLOCK 等未完整验证。
- 事务内 DDL 失败路径、outbox prepared 崩溃窗口、从库重放成功后/标记 applied 前崩溃需人工恢复。
- MySQL 兼容范围明确为 **8.0 / 8.4**（不做 5.7 兼容与测试）；MariaDB 未验证；Wodenbase 仍为实验性。
- TLS 支持 `required` / `verify_ca` / `verify_identity`；未启用 TLS 时允许 libmysqlclient 获取服务端 RSA 公钥以兼容 caching_sha2_password（MySQL 8/8.4 默认认证）。
- 大表 recompare/resync 仍整表读入内存；没有长稳/压测。
- Wodenbase 矩阵脚本仍是本机验证，不在 GitHub Actions 中自动运行。

## 复现

```bash
ctest --test-dir build --output-on-failure
python3 tests/integration_test.py --binary build/uvdbproxy \
  --mysql-port 3306 --mysql-user uvdb --mysql-password ... --mysql-db uvdbproxy_test \
  --replica-port 3307 --replica-user uvdb --replica-password ... --replica-db uvdbproxy_test
```
