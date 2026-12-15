# Wodenbase 1.1.0 从库兼容性验证

日期：2026-12-15/16
主库：MySQL 8.0.46 `127.0.0.1:13306`
从库：Wodenbase 1.1.0 Linux（`8.0.46-wodenbase-1.1.0-20261215`）`127.0.0.1:18743`
代理：uvdbproxy `0.1.0`，配置 `replica_engine=wodenbase`。

## 结论

基础主从代理测试模式 **可用**：

- DDL / INSERT / UPDATE / DELETE 通过代理写入 MySQL 后，Wodenbase 行数据与 MySQL 一致
  （含引号、NULL、UTF-8、多行文本）。
- 显式事务 `START TRANSACTION` / `ROLLBACK` 在两边都正确回滚；提交也同步。
- 读取由 MySQL 返回；Wodenbase 对比状态为一致（`reads_equal` 增加、无差异）。
- 人为改坏 Wodenbase 后，代理正确锁定从库支路、继续服务主库；`recompare` 报告不一致，
  `resync` 可把 MySQL 表数据重新写入 Wodenbase，`resume` 后新写入继续同步。
- Wodenbase 表被删除时，主库写入仍成功并锁定从库；`resync` 能重建表并恢复一致。
- 数据列表/分析记录带 `replica_engine=wodenbase`，`/api/status` 标记 `experimental=true`。

原始实测输出：

```text
PRIMARY:   [['1','one',"O'Brien",'10'], ['2','TWO','NULL','21']]
WODENBASE: [['1','one',"O'Brien",'10'], ['2','TWO','NULL','21']]
read via proxy: [['1','one'], ['2','TWO']]
stats: reads_equal=1, reads_diff=0, writes_equal=4, writes_failed=0
transaction ROLLBACK: primary id=9 count=0, wodenbase id=9 count=0
SQL records: 10 条，replica_engine 均为 wodenbase
```

## 发现并修复的兼容性问题

**`CHECKSUM TABLE` 不能跨引擎比较。** 同一份数据和相同的表结构，MySQL 8 返回例如
`3094835306`，Wodenbase 返回 `2004088666`；原实现把 checksum 不相等当作数据不一致，
导致：

- `recompare` 对实际一致的数据报 `equal=false`；
- `resync` 虽然已把 4 行写入 Wodenbase，但复核仍报 `post-resync compare reports a difference`。

修复：`recompare`/`resync` 改为读取两边的 `SELECT *` 行数据，按列值做长度前缀编码、
排序后逐行比较；`CHECKSUM TABLE` 只作为参考信息保留在响应中，不再决定 `equal`。
修复后实测：

```text
RECOMPARE (tampered): equal=false, primary_rows=4, replica_rows=3
RESYNC: ok=true, rows_copied=4,
        compare.rows_equal=true, compare.equal=true,
        checksum_note="checksums differ between engines; row values equal"
WODENBASE after resync == PRIMARY after resync
RESUME + INSERT id=5 -> 两边都有 id=5
DROP TABLE on Wodenbase -> 主库写入成功并锁定 -> resync -> 两边一致
```


## 扩展矩阵（2026-12-16 补充）

在基础验证之后继续执行了更完整的 Wodenbase 1.1.0 对拍：

- 数据类型：TINYINT/SMALLINT/INT/BIGINT、DECIMAL(18,4)、FLOAT/DOUBLE、CHAR/VARCHAR/TEXT、
  DATE/DATETIME(3)/TIMESTAMP、BOOLEAN、NULL、负数、零、Emoji/UTF-8、引号/反斜杠、空字符串。
- 高级类型：JSON、ENUM、SET、VARBINARY、BLOB、BIGINT UNSIGNED 最大值
  `18446744073709551615`。
- 写入语义：多行 INSERT、`INSERT ... ON DUPLICATE KEY UPDATE`、`REPLACE INTO`、
  `AUTO_INCREMENT`。
- DDL 演进：`ALTER TABLE ADD COLUMN`、`MODIFY COLUMN`、`CREATE INDEX`、
  `DROP INDEX`。
- 批量数据：单表 300 行 INSERT、主从逐行一致；`resync all` 后每张表都 `rows_equal=true`。
- 故障恢复：停止 Wodenbase 进程后，主库 UPDATE 仍成功（0.05s 返回），从库支路锁定；
  Wodenbase 重启后 `recompare` 检出旧值 -> `resync` -> `resume` -> 新 INSERT 正常同步。
- 数据记录/分析：SQL 记录带 `replica_engine=wodenbase`，状态/类型统计正确；读差异按
  `inconsistent` 记录。

扩展测试结果（4 个本地脚本）：

```text
基础 CRUD / 事务 / 数据列表分析: 19 checks, 0 failures
不一致锁定 / 重比对 / 重同步 / 缺表恢复: 24 checks, 0 failures
数据类型 / JSON / ENUM / BLOB / UPSERT / DDL 演进 / 300 行 / resync all: 33 checks, 0 failures
Wodenbase 停机重启恢复: 17 checks, 0 failures
合计: 93 checks, 0 failures
```

注意：Wodenbase 的 `CHECKSUM TABLE` 与 MySQL 不同；当前比较逻辑已改为逐行值比较，
checksum 仅作为参考字段。`CHECKSUM` 字段不相同不代表数据不一致。

## 已知边界

- Wodenbase 目前只验证 MySQL 协议/常规 SQL 子集；MySQL 特有 DDL、触发器、存储过程、
  特殊数据类型/字符集没有逐项做矩阵测试。
- `recompare`/`resync` 的逐行比较会把整表读入内存；大表需要后续改成流式/分批哈希。
- Wodenbase 以 debug 构建（1.3GB）启动测试，性能不是本轮评估目标。
- 其他 MySQL 协议兼容库（MariaDB 等）未在本轮测试。
- `SAVEPOINT/ROLLBACK TO`、`SET autocommit=0` 仍未镜像；事务内读只走主库。

## 复现命令（本机）

```bash
# 1. 起 Wodenbase 1.1.0 Linux
systemd-run --user --unit=wodenbase-test --collect \
  /home/zwy/.hermes/cache/scratch/wb-305-target/debug/wodenbase \
  --host 127.0.0.1 --port 18743 --data-dir /tmp/wb-uvdb-test

# 2. 起代理（主库 MySQL 13306，从库 Wodenbase 18743）
PROXY_PRIMARY_HOST=127.0.0.1 PROXY_PRIMARY_PORT=13306 PROXY_PRIMARY_USER=root \
PROXY_PRIMARY_PASSWORD= PROXY_PRIMARY_DB=uvdb_wb PROXY_TARGET_DB=uvdb_wb \
PROXY_MIRROR_HOST=127.0.0.1 PROXY_MIRROR_PORT=18743 PROXY_MIRROR_USER=root \
PROXY_MIRROR_PASSWORD=root PROXY_MIRROR_DB=uvdb_wb PROXY_REPLICA_ENGINE=wodenbase \
/tmp/uvdbproxy-build/uvdbproxy --data-dir /tmp/uvdb-wb-data \
  --listen-port 13557 --web-port 13558 --config ''
```
