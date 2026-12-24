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

binlog 复制由外部 Wodenbase/MySQL 拓扑维护；代理不做故障切换，但 0.2.45 起提供只读监控、复制控制、同步源配置与持久化同步日志：

### 后台监控与告警（`mode=binlog_test`）

- 默认每 2000 ms（`PROXY_BINLOG_MONITOR_INTERVAL_MS` / `binlog_monitor_interval_ms`，范围 500..60000）在独立后台线程扫描，短连接短超时，不阻塞代理事件循环：
  - 主库：连接 + `SELECT 1` 延迟，并用 `SHOW MASTER STATUS`（回退 `SHOW BINARY LOG STATUS`）获取当前 binlog 文件名/位点；Wodenbase 未开启 `WB_LOG_BIN=ON` 时返回明确原因 `主库未开启 binlog/无法获取 binlog 位点`。只读、绝不写主库。
  - 从库：连接 + `SELECT 1` 延迟，`SHOW REPLICA STATUS`（旧版本回退 `SHOW SLAVE STATUS`），按列名解析默认通道（`Channel_Name` 为空或第一行），提取 Source_*、Source/Relay 日志文件、Read/Exec 位点、IO/SQL 线程状态、`Seconds_Behind_Source`、`Last_IO_Errno/Error`、`Last_SQL_Errno/Error`、`Auto_Position`、`gtid_mode` 等；无通道行报告 `从库未配置复制通道`。
  - 并行 applier 场景（MySQL 8 默认 4 worker）当 SQL 错误或 SQL 线程未运行时，额外读取 `performance_schema.replication_applier_status_by_worker` 与 `replication_applier_status_by_coordinator`，用真实 worker 错误（例如 `Worker 1 failed executing transaction 'UUID:14' ... Duplicate entry '3' for key ...`）替换 SHOW 中的通用 coordinator 文本，并提取失败 GTID（优先 worker/APPLYING_TRANSACTION，回退 Retrieved−Executed 的首个缺失 GTID）。
- 扫描结果通过 `GET /api/binlog/status` 与 `/api/status` 的 `binlog_sync` 字段（以及 WebSocket 推送）暴露：`primary_ok/primary_ms/primary_error`、`replica_ok/replica_ms/replica_error`、`delay_seconds`、`io_running/sql_running`、`last_io_errno/last_io_error`、`last_sql_errno/last_sql_error`、`primary_binlog_file/primary_binlog_pos`、`source_log_file/read_source_log_pos/exec_source_log_pos/relay_source_log_file`、`manual_stop`、`scan_ts`、同文件时 `log_gap_bytes`、失败 GTID、忽略规则与自动跳过状态等。
- 告警条件：主库连接或 binlog 位点失败、从库连接失败、无复制通道、IO/SQL 线程非 `Yes`（未手动停止时）、`Last_IO_Errno/Last_SQL_Errno != 0`、或复制延迟超过 `binlog_delay_alert_s`（默认 10 秒，范围 0..86400，0 关闭延迟告警）。告警文本包含线程、errno 与完整错误文本。`POST /api/binlog/stop` 设置 `manual_stop=true`，界面显示「已手动停止」，不按线程停止告警，也不会自动恢复。

### 控制接口与错误跳过语义

所有控制 POST/PUT 接口要求管理员会话 + 与其它写接口相同的 Host/Origin/Sec-Fetch-Site 校验，失败返回 200 JSON `{ok:false,error:...}`（鉴权/来源校验仍为 401/403）；密码不会出现在响应、日志或状态中。

- `POST /api/binlog/start`：在从库执行 `START REPLICA`（1064 回退 `START SLAVE`），清除 `manual_stop`，轮询约 1 秒后返回最新快照。
- `POST /api/binlog/stop`：`STOP REPLICA`（回退 `STOP SLAVE`），设置 `manual_stop=true`；不会自动恢复，必须手动开始。
- `POST /api/binlog/skip_error`：body 可选 `{"count":1}`（整数 1..100000）。当前无 SQL 错误返回 `当前没有 SQL 复制错误可跳过`；仅 IO/连接错误时说明跳过事件无法修复 IO 错误。
  - 从库 `gtid_mode=ON`：停止 SQL 线程（运行中时）后为失败 GTID 注入空事务：`SET GTID_NEXT='<uuid>:<seq>'; BEGIN; COMMIT; SET GTID_NEXT='AUTOMATIC';`，再恢复 SQL 线程并轮询；成功后 `Executed_Gtid_Set` 包含已跳过 GTID，复制继续后续事务。成功与失败路径都重置 `GTID_NEXT=AUTOMATIC`；GTID 语法非法时拒绝跳过并尽量恢复线程原状态。
  - 从库 `gtid_mode=OFF`：仅此模式使用 `STOP REPLICA SQL_THREAD` + `SET GLOBAL SQL_SLAVE_SKIP_COUNTER=N` + `START REPLICA SQL_THREAD`。GTID 模式下 `SQL_SLAVE_SKIP_COUNTER` 无效，不会使用。
- `POST /api/binlog/ignore_same_error`：捕获当前 SQL 失败签名（线程=`SQL`、errno、归一化消息：压缩空白并把带引号字符串/数字/0x 十六进制替换为 `?`，并保留原始示例）；之后监控每次扫描若遇到相同 SQL 错误签名，在每个扫描周期最多自动跳过 1 次（GTID 模式注入空事务），记录每次自动跳过动作；错误清除或签名变化时重置连续计数；连续自动跳过达到 20 次仍未恢复时暂停自动跳过并告警 `相同错误已自动跳过 N 次仍未恢复，已暂停自动跳过，请人工处理`。规则只保存在进程内存，重启后清除。`ignore_same_error` 支持 `{"enabled":false}` 或使用 `POST /api/binlog/clear_ignore` 取消规则并重置计数。
- `POST /api/binlog/fetch_primary`：使用主库后端凭据只读获取当前 binlog 文件名/位点，返回 `{ok,file,position,statement,...}`；主库未开 binlog 或权限不足时返回明确错误。
- `POST /api/binlog/config`（也支持 PUT）：body `{user, password?, log_file, log_pos, start?}`；用户不能为空、文件仅允许 `[A-Za-z0-9._-]`、位点为 ≥4 的整数，校验失败返回 200 `{ok:false,error}`。密码省略/留空且已有保存密码时沿用旧密码。

### 复制源配置与 GTID 约束

- 配置字段（环境变量 / INI，`[proxy]`/`[binlog]` 段均可）：`binlog_source_user`（`PROXY_BINLOG_SOURCE_USER`）、`binlog_source_password`（`PROXY_BINLOG_SOURCE_PASSWORD`，GET `/api/config` 仅显示掩码 `********`）、`binlog_source_log_file`（`PROXY_BINLOG_SOURCE_LOG_FILE`）、`binlog_source_log_pos`（`PROXY_BINLOG_SOURCE_LOG_POS`，默认 4）、`binlog_monitor_interval_ms`（默认 2000）、`binlog_delay_alert_s`（默认 10）。复制源 host/port 使用现有 `[primary] host/port`。
- 应用配置时先检查从库 `gtid_mode`；Wodenbase 在 `WB_LOG_BIN=ON` 时报告 `gtid_mode=ON`，因此 MySQL 8 从库必须设置 `gtid_mode=ON` + `enforce_gtid_consistency=ON`（需重启）。若从库 `gtid_mode=OFF`，接口返回明确的修复指引并拒绝修改/保存，避免只看到晦涩的 IO 线程错误；监控仍会记录原始 13117 IO 错误。
- 配置流程：从库执行 `STOP REPLICA`（容忍未运行）→ `CHANGE REPLICATION SOURCE TO SOURCE_HOST=..., SOURCE_PORT=..., SOURCE_USER=..., SOURCE_PASSWORD=..., SOURCE_LOG_FILE=..., SOURCE_LOG_POS=..., SOURCE_AUTO_POSITION=0, GET_SOURCE_PUBLIC_KEY=1`（1064 时依次回退省略 `GET_SOURCE_PUBLIC_KEY`、`CHANGE MASTER TO ... MASTER_* ... GET_MASTER_PUBLIC_KEY=1`）→ 成功后写入 `proxy.ini`（0600）再按 `start`（默认 true）执行 `START REPLICA` 并轮询约 1 秒。CHANGE 失败时不保存配置；启动后立即出现 IO/SQL 错误（例如密码错误）时配置仍保存，但响应 `ok=false` 并附带 `Last_IO_Error/Last_SQL_Error` 精确原因。成功后清除 `manual_stop`。
- 所需权限：Wodenbase 主库复制账号需 `REPLICATION SLAVE`；代理连接的主库账号需能执行 `SELECT 1` 与 `SHOW MASTER STATUS`/`SHOW BINARY LOG STATUS`；从库控制账号需能执行 `SHOW REPLICA STATUS`、`STOP/START REPLICA`、`CHANGE REPLICATION SOURCE TO`，GTID 跳过时需要 `SET GTID_NEXT`（通常 root 或含 `SYSTEM_VARIABLES_ADMIN`/`SESSION_VARIABLES_ADMIN`）。监控读取 `performance_schema` 复制表需要相应 SELECT 权限（权限不足时退回 SHOW 文本，不影响基本监控）。

### 持久化同步日志与查询

- 全部同步活动写入 `<data_dir>/binlog-logs.sqlite3`（WAL、busy_timeout、0600，有界异步队列 + 后台批量写入，重启保留）：
  - 每次监控扫描（`kind=monitor`，健康 info / 手动停止 warn / 异常 error），含主从延迟、IO/SQL 状态、延迟、位点与错误摘要；异常扫描含完整 `Last_IO_Errno/Error`、`Last_SQL_Errno/Error` 与位点。
  - 告警触发/恢复（`kind=alert`/`recovery`）、连接失败（`kind=connection`）、复制异常（`kind=replication`）。
  - 所有控制动作（start/stop/skip_error/ignore_same_error/clear_ignore/config/fetch_primary，`kind=action` 或 `config`）、自动跳过动作与暂停事件；配置只记录 user/文件/位点和密码掩码，**不记录明文密码**。
  - 结构化列：`id, ts, level, kind, thread, errno, message, detail_json, binlog_file, binlog_pos, source_log_file, source_log_pos, exec_log_pos, delay_seconds`，索引覆盖 ts/level/kind/errno/thread。保留策略：仅裁剪 30 天前的 info 级 `monitor` 扫描行，并将 info `monitor` 行上限设为 20 万条；error/warn/action/config/alert 等失败与控制证据不裁剪。
- `GET /api/binlog/logs`（管理员会话）：筛选 `range=today|24h|7d|30d|365d|all`（默认 today，本地零点语义）、`level`、`kind`、`thread`、`errno`、`q`（对 message、detail_json、位点/文件/errno 做 LIKE）、`page`（默认 1）、`page_size`（默认 50，上限 500）；按 `ts DESC, id DESC` 返回 `{ok,records,total,page,page_size,total_pages,filters,...}`，每条包含结构化字段、`detail_json` 与解析后的 `detail`。非法参数返回 400 和明确错误。
- `GET /api/binlog/logs/export.csv`：相同筛选条件导出 CSV。
- 控制台新增独立侧边栏页面「Binlog 同步」：告警横幅（可点击跳转到失败日志筛选）、主/从连接与位点卡片、复制线程与延迟卡片、启停/跳过/忽略控制与事件列表、同步源设置表单（含「从主库获取 binlog 点位」「保存并应用同步配置」及密码显示/隐藏）、以及带筛选/分页/详情抽屉/复制/CSV 导出的「同步日志」区；非 `binlog_test` 模式显示明确提示。

## 模式选择

0.2.45 接受 `mirror_test`（模式 A）与 `binlog_test`（模式 D）。模式 B/C 的配置字段可以预留，但启动/配置接口仍明确返回 `not implemented`，不能静默按其他模式运行。
