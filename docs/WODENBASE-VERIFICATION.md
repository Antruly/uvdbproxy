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
合计: 93 checks, 0 failures（基础/扩展矩阵）；加上 ON UPDATE 11 项与大数据/并发 17 项，共 121 checks, 0 failures
```

注意：Wodenbase 的 `CHECKSUM TABLE` 与 MySQL 不同；当前比较逻辑已改为逐行值比较，
checksum 仅作为参考字段。`CHECKSUM` 字段不相同不代表数据不一致。


## ON UPDATE 时间同步（2026-12-16 补充）

测试表：

```sql
CREATE TABLE wb_on (
  id INT PRIMARY KEY,
  v VARCHAR(32),
  updated_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP,
  created_at DATETIME(6) DEFAULT CURRENT_TIMESTAMP(6),
  updated_dt DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP
);
CREATE TABLE wb_on6 (
  id INT PRIMARY KEY,
  v VARCHAR(16),
  ts TIMESTAMP(6) NOT NULL DEFAULT CURRENT_TIMESTAMP(6) ON UPDATE CURRENT_TIMESTAMP(6)
);
```

发现：代理未处理 ON UPDATE 时，MySQL 与 Wodenbase 各自执行 `ON UPDATE CURRENT_TIMESTAMP`，
`TIMESTAMP(6)` 会产生约 40ms 的差异（例如 MySQL `...36.657499`，Wodenbase `...36.698045`），
随后读取对比触发 `read_diff` 并锁定从库。

修复：在 MySQL 主库 UPDATE 成功后，代理读取主库 ON UPDATE 列的实际值，并把显式赋值追加到
发给 Wodenbase 的 UPDATE SQL；显式在 SET 中赋值的列不会被覆盖。修复后实测：

```text
before fix: ts6 MySQL=2026-12-16 03:20:36.657499
            ts6 Wodenbase=2026-12-16 03:20:36.698045  -> 不一致并被锁定

after fix:  updated_at/updated_dt: MySQL=2026-12-16 03:23:28
                                 Wodenbase=2026-12-16 03:23:28
            ts6 TIMESTAMP(6):     MySQL=2026-12-16 03:24:03.637830
                                 Wodenbase=2026-12-16 03:24:03.637830
            显式更新时间:        MySQL/Wodenbase 都是 2020-01-01 00:00:00
```

当前实现覆盖**单表 UPDATE**（带或不带 WHERE；`ON UPDATE` 列未赋值，或显式赋值为 `NOW()` / `CURRENT_TIMESTAMP` 等时钟表达式时，回读主库结果并改写为字面量；显式字面量赋值保持原样）以及**单行普通 INSERT**（省略的 `DEFAULT CURRENT_TIMESTAMP` / `ON UPDATE` 时间列或显式 `DEFAULT` / 时钟表达式，按主库自增 ID 或主键回读主库值并显式写入镜像 SQL）。
仍有限制：多行 INSERT、`INSERT ... ON DUPLICATE KEY UPDATE` 更新已有行、`REPLACE`、带 ORDER BY/LIMIT 的 UPDATE、别名/多表 UPDATE、`INSERT ... SET` 不保证同步时间；这类语句如果跨秒执行，两边时间字段仍可能相差 1 秒。实时测试（2026-12-22）已覆盖 UPDATE 显式 `NOW()`、UPDATE 自动 ON UPDATE、省略时间列的单行 INSERT 默认时间、显式 `NOW()` INSERT，均与 MySQL 一致。

## 其他未覆盖项实测结果

- **外键**：Wodenbase 与 MySQL 都拒绝违反外键的 INSERT 和删除被引用父行，行为一致；通过代理的
  `CREATE TABLE ... FOREIGN KEY`、插入、删除均正常。
- **触发器**：`CREATE TRIGGER ... AFTER INSERT` 能同步到 Wodenbase，插入源表时两边 audit 表
  结果一致。
- **存储过程**：`CREATE PROCEDURE` / `CALL` 走主库（primary-only），主库返回 42；不从库执行，
  行为符合当前路由设计。
- **SAVEPOINT / ROLLBACK TO**：已修复。代理在事务期间把写入语句缓存到内存，COMMIT 时按顺序
  重放到 Wodenbase；ROLLBACK TO 只保留 savepoint 之前的缓存语句，ROLLBACK 丢弃全部缓存。
  Wodenbase 本身不支持 SAVEPOINT（实测 `ERROR 1305 SAVEPOINT s1 does not exist`），所以不再
  向它发送 savepoint 语句。
- **SET autocommit=0**：已修复。代理记录 autocommit 状态并缓存之后的写入；COMMIT 时重放，
  ROLLBACK 丢弃，`SET autocommit=1` 时按 MySQL 隐含提交语义先重放未提交写入再切回自动提交。
  Wodenbase 实测 `SET autocommit=0` 后 ROLLBACK 不会回滚已写入行，所以不能依赖它自身的事务语义。
- **大数据**：单条 INSERT 2000 行（0.12s）、100KB/500KB LONGTEXT、2160 行表 resync（0.21s）
  两边一致；8 个并发客户端 × 20 次 INSERT（160 次）全部成功，最终 2160 行一致。
- **数据类型/DDL/批量**：扩展矩阵 33 项全部通过（见上）。

新增结果：

```text
ON UPDATE 时间同步测试: 11 checks, 0 failures（修复后）
事务缓冲测试（savepoint / 嵌套 savepoint / autocommit=0 / 回滚 / 重放）:
                        19 checks, 0 failures
大数据 / 并发测试:      0 failures
外键 / 触发器 / 存储过程 观察实验已完成
```


## 持久化事务 outbox（2026-12-16 补充）

事务缓冲新增 `tx-outbox.sqlite3`（数据目录，0600，WAL，`synchronous=NORMAL`）：

1. 在主库 COMMIT / 隐式提交的 DDL 前，worker 先把缓冲 SQL 以 `prepared` 状态写入 outbox
   （一个 SQLite 事务，包含全部语句）；
2. 主库成功后标记为 `committed`；主库失败则丢弃（DDL 失败保留 prepared，见下）；
3. 从库批量重放成功后再删除 outbox 记录；
4. 代理启动时 `recover_tx_outbox()` 会按入队顺序重放 `committed` 记录；`prepared` 记录说明
   代理在“主库 COMMIT 成功但尚未标记 committed”之间崩溃，属于语义不明确，启动时打印警告，
   不盲目重放，需人工 `recompare/resync` 确认。

已验证：手工向 outbox 注入一条 `committed` 记录（`INSERT INTO t VALUES (999,'recover')`）后重启
代理，启动恢复自动在 Wodenbase 重放成功，outbox 清理为 0 行。

批量重放改用多语句一次发送（mirror 写连接启用 `CLIENT_MULTI_STATEMENTS`）：`BEGIN + 全部缓冲
语句` 一次往返，再单独 `COMMIT`；失败仍 `ROLLBACK`。

## 性能对比（本机，MySQL 8.0.46 → Wodenbase 1.1.0 debug）

用同一持久连接、同一张表，100 次事务（每次 5 条 INSERT）+ 300 次主键 SELECT + 50 次自动提交
INSERT，直接连 MySQL 与经代理对比（第二轮预热后）：

```text
事务(5 条 INSERT): 直连约 1.4 ms/事务；经代理约 8.3~10.4 ms/事务
主键 SELECT:       直连约 0.07 ms；经代理约 0.6~0.7 ms
自动提交 INSERT:   直连约 1.1 ms；经代理约 3.0 ms
```

事务路径的额外时间主要是 Wodenbase 重放 5 条 INSERT 的执行时间（实测批量重放 replica_ms 约
7.5 ms；单条自动提交 INSERT 的 replica_ms 约 2 ms），不是代理解析或 SQLite 写入。outbox 写入
开销被批量多语句重放抵消，事务延迟与加 outbox 前基本持平；要在保持“从库必须真正写入并可比对”
的前提下继续接近直连，下一步需要异步重放（提交先返回、从库按 outbox 顺序追赶）或从库侧优化。

## 已知边界

- Wodenbase 目前验证了常规 SQL、JSON/ENUM/SET/BLOB、外键、基础触发器和存储过程调用；
  复杂 DDL/触发器组合、特殊字符集、存储过程内部写入等仍未做完整矩阵测试。
- `recompare`/`resync` 的逐行比较会把整表读入内存；大表需要后续改成流式/分批哈希。
- Wodenbase 以 debug 构建（1.3GB）启动测试，性能不是本轮评估目标。
- 其他 MySQL 协议兼容库（MariaDB 等）未在本轮测试。
- 事务内读只走主库；显式事务和 `SET autocommit=0` 的写入在代理内存中缓存，COMMIT 时按顺序重放。
- 事务缓冲上限：16 MiB / 10000 条，超限时在主库执行前返回错误 1105，不改变主库状态。
- 批量重放在 Wodenbase 上包一层 BEGIN/COMMIT；重放失败会 ROLLBACK（避免部分写入）并锁定从库，
  已实测重放冲突时前面的语句被回滚、从库不残留半截事务。
- 事务内 DDL：主库 DDL 会隐式提交，代理把缓冲的 DML 与该 DDL 一起按顺序重放，并结束当前缓冲事务；
  若 DDL 在从库失败，仍会锁定从库并需要 resync。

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
