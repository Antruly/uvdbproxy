# 模式

## 模式 A：主从测试模式（0.2.45）

```text
应用 -> uvdbproxy -> 主库（MySQL 8，读 + 写，权威）
                       └── 写 SQL -> 从库（仅同步验证）
```

- 默认 `read_mode=primary`：应用结果只来自主库，从库读取用于一致性对比；不一致时停止从库支路，主库继续。
- `read_mode=replica`：目标库非事务读走从库，连接失败自动回退主库且不锁从库；SQL 级错误按从库错误返回；锁定/关闭时全部走主库。
- `read_mode=race`：主从同时读，先成功返回者返回并记录 `served_by`；失败侧不抢答，两侧失败返回主库错误；锁定/关闭时只走主库。
- 读策略写入配置（`PROXY_READ_MODE` / `read_mode=`），可在代理运行中通过控制台或 `/api/config` 切换并立即生效；只改 `read_mode` 不重置现有连接/当前库/事务。
- 写始终双写；从库写支路按顺序执行，队列有界，超时/失败按原逻辑降级并记录。
- 从库不作为生产读库，不承诺故障接管；事务内读、`autocommit=0`、DDL、SET 与全局查询仍走主库路径。

## 模式 B：读写分离（计划）

- 写 -> 主库。
- 读 -> 主库与从库按权重分配，权重 1–10，默认 1:1。
- 事务内、写后读会话可选粘性主库。
- 从库延迟超阈值自动摘除。
- 需要单独设计复制延迟和读己之写。

## 模式 C：容灾模式（计划）

- 写 -> 主库；读 -> 主库/从库。
- 主库故障判定后从库接管全部功能并邮件告警。
- 必须明确 RPO/RTO、脑裂防护和恢复流程；不能宣称零丢失。

## 模式 D：binlog 计时模式（`mode=binlog_test`）

适用于“Wodenbase 当主库、MySQL 8 当从库，主从由外部 binlog 复制同步”的部署：

```text
应用 -> uvdbproxy -> 主库（Wodenbase，读 + 写，唯一权威）
                       └── 只读 SELECT（专用读连接，仅计时）-> 从库（MySQL 8）
外部：Wodenbase ---- binlog 复制 ---> MySQL 8（不经由代理写入）
```

- 拓扑要求：`primary_engine=wodenbase`、`replica_engine=mysql`，启动与配置校验会拒绝其他组合。
- 所有写语句（INSERT/UPDATE/DELETE/REPLACE、DDL、SET、USE、事务控制、存储过程/管理语句等）**只在主库执行**，代理绝不向从库发送任何写、DDL、事务控制、SET、backlog 或 outbox；从库仅接收只读 SELECT 计时查询（以及该专用读连接自身的连接/session 设置）。
- 目标库读语句（与既有目标库/系统库/共享规则一致）在主库和从库专用读连接上并发执行，但**不比较结果**：不产生 `inconsistent`/`row_order`/`tolerated`，不写 `read_diff` 日志，不因读差异锁定。
- 客户端始终收到主库结果（主库错误也原样返回），SQL 记录为 `served_by=primary`、`read_mode=primary`、`replica_engine=mysql`；`mysql_ms` 记录主库（Wodenbase）真实耗时，`replica_ms` 记录从库（MySQL）真实耗时。
- 配置中的 `read_mode` 仍可解析/保存，但在 `binlog_test` 下被忽略：`/api/status` 的 `effective_read_mode` 恒为 `primary`，切换模式时 persisted `read_mode=replica/race` 不会阻断。
- 从库计时失败/超时/连接失败不影响主库结果：记录仍为 `success`，`error` 给出 `从库计时失败：<原因>`，保留已观测的 `replica_ms`；后续读继续尝试从库计时，不进入 skipped/积压，不锁定。
- `binlog_test` 不锁定任何支路：其他模式遗留的 `FailureState`/锁文件不会阻挡主库读写或从库计时，`/api/status` 报告 `failed=false`；不写入事务 outbox。
- 事务内读（显式事务、`SET autocommit=0`）同样只在主库执行事务语句，读语句仍会在从库专用读连接上做只读计时（独立快照，不比较结果）；不创建镜像从库事务。
- 代理关闭（`proxy_enabled=0`）时保持仅主库直连，不发起从库计时。

配置示例：

```ini
[proxy]
mode = binlog_test
proxy_enabled = 1
target_db = appdb
read_mode = primary   # 可保留任意值；binlog_test 固定按主库返回

[primary]
engine = wodenbase
host = 127.0.0.1
port = 18799
user = root
password = change-me
db = appdb

[replica]
engine = mysql
host = 127.0.0.1
port = 13399
user = root
password = change-me
db = appdb
```

binlog 复制由外部 Wodenbase/MySQL 拓扑维护；代理不启动复制，不校验 binlog 位置，也不做故障切换。

## 模式选择

0.2.45 接受 `mirror_test`（模式 A）与 `binlog_test`（模式 D）。模式 B/C 的配置字段可以预留，但启动/配置接口仍明确返回 `not implemented`，不能静默按其他模式运行。
