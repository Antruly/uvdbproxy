# 更新日志

## 0.2.47 — 2026-12-30

- 数据分析与数据列表的延时快速筛选新增 `<10ms`（`lt10ms`，0–9ms）和 `<50ms`（`lt50ms`，0–49ms），排在 `<100ms` 之前；支持主库/从库视角（`latency_bucket` / `latency_side`）、数据列表主/从耗时筛选与快捷 chips，并兼容旧 `duration` / `replica_duration` 参数；补充 0/9/10/49/50/99/100ms 边界单元测试与集成测试。
- 版本号升级至 0.2.47。

## 0.2.46 — 2026-12-30

- 按天查看执行数据：
  - 所有时间范围接口（`/api/sql`、`/api/sql/export.csv`、`/api/analysis`、`/api/analysis/compare`、`/api/analysis/compare/export.csv`、`/api/analysis/export.json`、`/api/analysis/timeseries`、`/api/analysis/timeseries/samples`、`/api/analysis/manual/runs`）新增 `date=YYYY-MM-DD`：按服务器本地时区自然日 `[date 00:00, 次日 00:00)` 换算 UTC 边界；与 `range` 同时给出时 `date` 优先；非法日期返回 400；异步快照/缓存 key 包含 `date`。
  - 新增 `GET /api/analysis/days?from=YYYY-MM-DD&to=YYYY-MM-DD`：默认最近 7 天（含今天）、最多 31 天、本地自然日；返回每日 `date/total/avg_ms/p50_ms/p95_ms/max_ms/slow(ge100ms/ge500ms/ge1000ms)/success/status_counts`、完整 `primary`/`replica` 分块与 `replica_vs_primary` 加速比/提升百分比，无数据日补 0；复用后台单 worker + 有界快照，带 `ready/loading/stale/refreshing/as_of/as_of_id/refresh_interval_ms/cache_hit`，支持 `refresh=1`；新增覆盖索引 `idx_sql_records_days`，一次聚合扫描 + 两次按耗时有序索引流式计算每日 P50/P95。
- 控制台 UI 整体重做（仍为单文件 `web/console.html` 嵌入、无外链资源）：
  - 一级导航调整为 总览 / 代理控制 / 数据比对 / 查询与分析 / Binlog 同步 / 日志与告警 / 用户管理 / 设置；保留旧 hash 入口（`#analytics`/`#data` 映射到查询与分析的概览/数据列表子视图，`#logs` 映射日志与告警）。
  - 「查询与分析」合并为共享顶部固定日期/范围与筛选栏的工作区：日期选择（前一天/后一天/今天/昨天/自定义日期）、最近 7/30/365 天/全部、主从视角、延时档位、类型/状态/关键字/归类模式与刷新；顶部 KPI（总数/P50/P95/慢 SQL ≥1s/≥500ms/≥100ms/多表占比）、昨日 vs 今日（按选中日期对比前一日，涨跌用箭头+文字+颜色）、每日执行概览表（点击日期切换全局日期）、概览/慢 SQL 排行/主从耗时比对/耗时趋势/手动执行回放/SQL 数据列表标签页；SQL 详情/复制/回放统一抽屉，嵌入 `servedByFilter`/`readModeQuick`/`dataRange` 等兼容控件。
  - 数据比对页改为按 `j_*`/`s_*`/`c_*`/`t_*`/`l_*`/`e_*` 等前缀分组的语义化树形视图（`role=tree`、分组折叠/展开全部、搜索、状态 chips 含待处理/运行中、节点内联单表进度与详情、视图跳过无操作、长表名换行不溢出）；全局进度/详情卡片位于正常文档流；保留全部比对/同步/重新同步/导出/待执行 SQL/手动跳过/重试积压/清除错误状态接口语义。
  - 新增「日志与告警」页（代理事件统计/筛选/搜索/详情抽屉 + Binlog 告警/操作列表）；Binlog 同步页重排为状态条/连接/线程/延迟位点/控制/源设置/事件/日志区；设置页仅保留代理/主库/从库/通用四组，保留密码掩码切换、测试连接、sql_mode 与锁定提示。
  - 前端统一设计系统（CSS 变量/亮暗主题/响应式 1440/1024/720）、无重复 DOM id、异步接口骨架与短间隔轮询（页面隐藏/切换停止）、`ready=false` 自动收敛、图表使用校验通过的分类色板并提供数据表视图、Esc 关闭抽屉与焦点恢复。
- 测试与文档：补充 `date`/`days` 单元与集成测试、控制台静态与真实浏览器（Firefox headless BiDi）回归；更新 [`docs/ANALYTICS.md`](docs/ANALYTICS.md)、README、`docs/ARCHITECTURE.md` 与 CHANGELOG。

- 新增 `yesterday` 时间范围与本地自然日边界：`today`/`yesterday` 按服务器本地时区换算为 UTC `ts >= ? AND ts < ?`（覆盖 CST 00:00–08:00 记录），`/api/sql`、`/api/sql/export.csv`、`/api/analysis`、`/api/analysis/compare`、`/api/analysis/compare/export.csv`、`/api/analysis/export.json`、`/api/analysis/timeseries`、`/api/analysis/timeseries/samples`、`/api/analysis/manual/runs` 均支持；默认范围仍为今天。
- 新增 `GET /api/analysis/day-compare` 昨日 vs 今日对比接口：返回本地日期标签、主库/从库两侧 `total/sum_ms/avg_ms/p50_ms/p95_ms/max_ms/success/status_counts`、慢 SQL 计数与占比（≥100ms/≥500ms/≥1s）、昨日→今日绝对变化/百分比/方向（避免除零，`baseline_zero`），以及 Wodenbase vs MySQL 的 `speedup`/`improvement_pct`（今日、昨日及变化）；无效日期或无数据返回 0；数据分析页新增「昨日 vs 今日」卡片。
- 延时分析增强：`SqlAnalysis` 增加 `sum_ms`/`avg_ms` 与六档细粒度分桶（`lt100ms`/`ms100_500ms`/`ms500_1s`/`s1_5`/`s5_10`/`gte10s`，保留 `ms100_1s` 等旧 key，新增 `ge100ms`/`ge500ms`/`ge1000ms`）；`/api/sql`、`/api/sql/export.csv`、`/api/analysis`、`/api/analysis/export.json`、`/api/analysis/compare` 支持 `latency_bucket`（`lt100ms`/`ms100_500`/`ms500_1s`/`ge100ms`/`ge500ms`/`ge1000ms`）、`min_ms`/`max_ms`、`side=primary|replica`，兼容 `duration`/`replica_duration`；数据列表与分析页新增快速筛选并随导出携带；筛选作用于统计、Top 慢 SQL、分页与导出。
- 性能与稳定性：`/api/analysis`、`/api/analysis/day-compare`、`/api/analysis/compare`、`/api/analysis/timeseries`、`/api/sql` 改为 dashboard 单后台 worker 执行（single-flight、在途上限 32、快照最多 64 项/约 32 MiB、worker 随 Dashboard 关闭 join），采用有界快照 + stale-while-revalidate（默认 5s，`UVDBPROXY_ANALYSIS_REFRESH_MS`；结合 writer `written_max_id()` 检测新写入），响应增加 `ready/loading/stale/refreshing/as_of/as_of_id/age_ms/cache_hit`，首次无快照最多等待 80ms（`UVDBPROXY_ANALYSIS_COLD_WAIT_MS`，worker 忙时不等待）后返回空骨架，UI 自动重试，不阻塞 libuv 事件循环。
- 查询优化与保护：分析使用独立只读 SQLite 连接（不与列表查询互锁）；分析/对比/导出/列表/时序查询增加 `sqlite3_progress_handler` 超时与关闭取消保护（默认 8s，`UVDBPROXY_ANALYSIS_TIMEOUT_MS`），失败保留旧快照并记录慢日志（不输出 SQL 文本）；`analyze_locked()` 单次覆盖索引扫描完成总量/状态/类型/细分桶/和/最大值，`top_slow` 的 `group_sql`/`per_sql_limit` 由全量窗口函数改为按耗时序最多 5000 条候选扫描 + C++ 聚合（截断时 `top_slow_group_estimated=true`，小结果集精确）。
- 测试与文档：新增单元测试（本地昨日/今日边界与 CST 00:00–08:00、99/100/499/500/999/1000ms 主从分桶与过滤、分组/导出兼容、分析超时）、独立集成测试（无需 MySQL 的 range=yesterday/day-compare 数学/快照刷新/并发/关闭）与 100 万行性能/压力探针 `tests/analytics_perf_probe.py`；补充 [`docs/ANALYTICS.md`](docs/ANALYTICS.md)、README 与架构说明。版本号升级至 0.2.46。

## 0.2.45 — 2026-12-24

- 新增 `binlog_test` 主从 binlog 复制监控、控制与同步日志（Wodenbase 主库 + MySQL 8 从库）：
  - 后台监控线程默认每 2000 ms（`binlog_monitor_interval_ms` 500..60000）短连接扫描主库连接/`SELECT 1`/binlog 位点与从库连接/`SHOW REPLICA STATUS`/IO/SQL 线程/延迟/`Last_*_Errno/Error`；并行 applier 时读取 `performance_schema.replication_applier_status_by_worker/by_coordinator` 返回真实 worker 错误与失败 GTID；无通道、主库未开 binlog（明确提示 `主库未开启 binlog/无法获取 binlog 位点`）、线程停止、错误码或延迟超 `binlog_delay_alert_s`（默认 10s）产生告警；`manual_stop` 区分手动停止与失败。快照写入 `GET /api/binlog/status` 与 `/api/status` 的 `binlog_sync`（随 WebSocket 推送）。
  - 控制接口（管理员会话 + 来源校验）：`POST /api/binlog/start`、`/stop`、`/skip_error`（GTID 模式 `GTID_NEXT` 注入空事务，非 GTID 用 `SQL_SLAVE_SKIP_COUNTER`；无 SQL 错误/仅 IO 错误明确拒绝并恢复线程状态）、`/ignore_same_error`（归一化错误签名自动跳过相同错误，每扫描周期最多 1 次，连续 20 次未恢复暂停并告警；内存规则）、`/clear_ignore`、`/fetch_primary`。
  - 同步源配置：新增 `binlog_source_user/password/log_file/log_pos`、`binlog_monitor_interval_ms`、`binlog_delay_alert_s`（`PROXY_BINLOG_*` / INI，GET 配置密码掩码、不落日志）；`POST|PUT /api/binlog/config` 校验参数，检测从库 `gtid_mode=OFF` 给出可操作错误；从库执行 `STOP REPLICA`/`CHANGE REPLICATION SOURCE TO ... GET_SOURCE_PUBLIC_KEY=1`（1064 回退 `CHANGE MASTER TO`）/`START REPLICA`，成功才保存 `proxy.ini`，启动即失败时保留配置并返回精确 IO/SQL 错误。
  - 持久化同步日志 `binlog-logs.sqlite3`（异步有界队列/WAL/重启保留）：每次扫描、告警/恢复、连接失败、复制异常、控制/配置/自动跳过与暂停事件；`GET /api/binlog/logs`（range/level/kind/thread/errno/q/page/page_size）与 `/api/binlog/logs/export.csv`；控制台新增独立侧边栏「Binlog 同步」页（告警横幅、状态卡片、启停/跳过/忽略控制、同步源设置与从主库获取位点、带筛选分页详情抽屉复制的同步日志与 CSV 导出），概览页显示 binlog 告警摘要。
  - 补充单元测试（配置解析/校验、错误签名归一化、GTID 解析、持久化日志存储）与真实 Wodenbase→MySQL 8 复制探针（复制验证、配置应用/gtid_mode=OFF 拒绝/错误密码、停止/开始、1062 跳过错误、忽略相同错误自动跳过、日志筛选与导出一致性）。
- 新增运行模式 `mode=binlog_test`（binlog 计时模式），用于 Wodenbase 主库 + MySQL 8 binlog 从库拓扑：
  - 配置校验要求 `primary_engine=wodenbase`、`replica_engine=mysql`，其他组合在启动与控制台保存时明确拒绝；`mirror_test` 保持原规则；`read_write_split`/`failover` 仍返回未实现；`/api/status` 报 `mode`/`primary_engine`/`replica_engine`，`effective_read_mode` 固定为 `primary`。
  - 客户端所有写语句（DML/DDL/SET/USE/事务控制/存储过程与管理语句）只发送主库，绝不写从库、不建立镜像从库事务、不写 outbox/backlog、不锁定；记录 `status=success/error`、`mysql_ms`=主库真实耗时、`replica_ms=0`、`served_by=primary`、`read_mode=primary`，`error` 说明 `binlog_test 模式不写从库（仅主库执行）`（代理关闭时为仅主库直连说明）。
  - 目标库读在主库与从库专用读连接并发执行，只记录双端真实耗时（`mysql_ms`/`replica_ms`），不比较结果、不写 `read_diff`、不产生 `inconsistent`/`row_order`/`tolerated`、即使 `stop_on_read_mismatch=1` 也不锁定；客户端始终返回主库结果/错误，`served_by=primary`、`read_mode=primary`；`read_mode` 配置保留但被忽略。
  - 从库计时失败/超时/连接失败时仍返回主库结果并记录 `status=success`、`error=从库计时失败：<原因>` 与已观测 `replica_ms`，不进入 skipped/积压、不锁定，后续读继续尝试计时；事务内/`autocommit=0` 读仍走主库事务并在从库专用连接只读计时。
  - 忽略其他模式遗留的 persisted `FailureState` 锁，`/api/status` 报 `failed=false`；代理关闭（`proxy_enabled=0`）时仅主库直连；控制台新增 `binlog_test` 模式选项与 `wodenbase` 主库引擎选项，并更新状态/控制/设置/表格文案避免在 binlog 模式误导为 MySQL 主库或写双写。
- 补充单元测试（模式解析/引擎组合校验）与真实 Wodenbase 1.1.4 主库 + MySQL 8 从库探针测试（写入不触达从库、主从数据分叉仍返回主库且不锁、事务路径、从库失败降级、慢从库延迟记录）。
- 版本号升级至 0.2.45。

## 0.2.44 — 2026-12-23

- 修复 UPDATE 行数比对误锁从库：当主库 `affected_rows>0`（OK 包 `Rows matched: N  Changed: M`，M>0）而从库 Wodenbase 返回 `affected_rows=0`、但状态包信息为 `Rows matched: N  Changed: 0`（同一批行已存在且已是目标值）时，视为对称幂等 UPDATE，记为 `tolerated`（「行数差异（未锁库）」），不锁定从库、不进入待执行队列，后续 SQL 正常执行；原有 `mysql=0/wodenbase>0` 幂等方向保持。若从库 `Rows matched: 0`（缺行）或缺少 `Rows matched` 信息，仍按 `affected_rows` 不一致锁库，避免掩盖数据漂移。
- 写结果不一致错误信息补齐两侧 `Rows matched/Changed` 原始信息，并把「从库首次执行失败」改为「从库执行成功但结果与主库不一致」，避免误判为连接失败或超时。
- 补充单元测试与真实 MySQL 主从（以及 Wodenbase）集成验证：主库改 1 行、从库已持有目标值（matched=1/changed=0）不锁库并记录 `tolerated`；从库缺行（matched=0）仍锁库；版本号升级至 0.2.44。

## 0.2.43 — 2026-12-23

- 修复事务内读（显式事务、`SET autocommit=0`、`tx_buffer_mode`）不遵循 `read_mode` 的问题：此前连接在事务中时即使 `read_mode=race`，SELECT 也会先执行主库、再串行在从库事务连接比对，最后固定返回主库（记录 `read_mode=race` 但 `served_by=primary`、`error` 为空，客户端等待主库耗时）。
  - `read_mode=race`：事务内 SELECT 在主库连接与从库当前镜像事务连接上并发执行；先成功的一侧立即返回客户端（失败侧不抢答），另一侧完成后挂起异步补齐 SQL 记录的双端真实 `mysql_ms`/`replica_ms`；记录带 `error=主库先返回` 或 `从库返回`。从库分支复用镜像事务连接，能看到本事务未提交写入；下一条命令在该事务读的两条分支都完成并归还连接后再执行，保证后续事务写入/提交安全。从库事务连接丢失或超时会锁定从库并走主库回答，保持原有事务镜像失败语义。
  - `read_mode=replica`：事务内 SELECT 直接在从库当前镜像事务连接执行并返回（`mysql_ms=0`、`served_by=replica`），不再先执行主库；从库连接不可用/超时可回退主库执行并记录 `replica_ms` 与回退原因；从库 SQL 级错误按从库错误返回且不破坏从库事务。
  - `read_mode=primary`：事务内读保持原有主库执行 + 从库事务连接串行比对行为。
  - 补充真实 MySQL 主从集成测试：事务内竞速慢从库（主库先返回）、慢主库（从库先返回）、下一条命令等待另一分支、`read_mode=replica` 事务内直接走从库及记录字段。
  - 版本号升级至 0.2.44。

## 0.2.42 — 2026-12-23

- 新增可随时切换的读策略 `read_mode`（环境变量 `PROXY_READ_MODE`、INI `read_mode=`，默认 `primary`）：
  - `primary`：保持原有行为，主库返回权威结果，从库并行比对并按 `read_join_ms` / 后台超时记录；
  - `replica`：目标库、非事务、可双写读语句走从库专用读连接并直接返回结果；从库连接不可用/连接丢失（重试一次后）自动回退主库且不锁定从库；从库 SQL 级错误按从库错误返回不自动回退；从库锁定或代理关闭时无条件走主库；
  - `race`：主从同时读取，第一个成功结果立即返回并记录返回来源；失败一侧不能抢答，两侧都失败返回主库错误；从库锁定或代理关闭时只走主库；从库先返回时延迟该连接下一条命令直到主库分支完成并回收连接，主库先返回时从库分支后台完成回收且不重复记录；
  - 事务内读、`autocommit=0`、全局 `SHOW`/无表 `SELECT 1`、`SET`/DDL/写语句保持原主库/事务/双写路径。
- 配置 API 与控制台支持运行中切换 `read_mode` 并立即生效（不触发会话上游连接重置/当前库重置），`/api/status` 新增 `read_mode` 与 `effective_read_mode`（锁定或关闭时为 `primary`）；设置页代理设置与代理控制卡片显示当前/生效读策略并提供快捷切换。
- SQL 记录新增 `served_by` 字段（`primary`/`replica`/空），旧 SQLite 库自动 `ALTER TABLE` 迁移；`/api/sql` 支持 `served_by=` 过滤，详情 JSON 与 CSV 导出包含该字段；数据列表与详情显示「主库返回 / 从库返回」标签并新增来源筛选，重置筛选会清空来源。
- 新增 DML 详细写入追踪日志：`proxy-diff.jsonl` 为 INSERT/UPDATE/DELETE/REPLACE 记录 `kind=write_trace` 行，包含主库结果、从库每次执行尝试（含连接重试前失败与第二次结果）、`mirror_retried`、`outcome` 与 `client_reply`；客户端在命令或响应写出期间断开记录 `client_closed`。用于判断 1062 是主库重复、从库错误还是连接假失败后重试导致。
- SQL 记录新增从库尝试次数与成功尝试序号（`replica_attempts`/`replica_success_attempt`/`replica_first_error`，JSON 含 `replica_retried`），读写重试后可区分“第1次成功”还是“第2次成功”及首次失败原因；列表/详情/CSV/导出均已展示。
- 竞速读（`read_mode=race`）SQL 记录延迟到主从两个分支都结束后再写入（客户端仍先收到先成功侧的数据），`mysql_ms` 和 `replica_ms` 都记录真实耗时，不再出现先返回一侧已记录、另一侧为 0/旧值的情况；从库回退主库保留从库耗时，主库错误记录真实耗时。
- 系统库查询（`INFORMATION_SCHEMA` / `PERFORMANCE_SCHEMA` / `mysql` / `sys`）继续仅主库执行，并在记录中明确说明原因（元数据/会话状态不参与主从数据同步），不再笼统显示其他 schema 引用。
- SQL 记录新增 `read_mode` 字段（命令开始时的读策略 `primary`/`replica`/`race`，旧记录为空），详情/API/CSV/导出均可查看；用于确认读语句为何走主库（如 `primary` 模式固定主库返回，事务/`autocommit=0` 内读走主库路径）。
- 版本号升级至 0.2.44，补充单元测试与真实 MySQL 主从集成测试（读策略切换、连接失败回退、锁定/恢复、竞速先后与失败不抢答、来源过滤/导出/迁移）。
- 数据分析新增「同类仅 3 条」筛选（`/api/analysis` 与 `/api/analysis/compare` 的 `per_sql_limit=3/1/5/10/0`，默认页面 3、接口 0 兼容）：`SqlStore::sql_fingerprint` 将字符串/数值字面量归一为 `?`、忽略空白/注释/大小写差异，按 SQL 模板对慢 SQL 排行和主从耗时比对每类最多返回指定条数；比对分页 `total`、缓存键、CSV 导出同步支持，页面顶部新增下拉框并在摘要/备注显示当前每类上限。
- 数据列表与数据分析新增「按 SQL 归类」视图（默认开启，接口 `group_sql=1` 显式开启，关闭时保持原逐条行为）：同一 SQL 模板（仅查询条件字面量/空白/大小写不同）归并为一类，只显示一条代表记录和同类条数 `group_count`，避免重复 SQL 刷屏；慢 SQL 排行和主从耗时比对返回同类聚合（最小/最大/平均耗时或差值）并支持点击展开同类明细（`group_key` 精确筛选）；数据列表分页 `total` 按类计数，导出 CSV 仍输出逐条明细；归类模式与原有 `per_sql_limit` 兼容，关闭归类后按原上限逐条展示。
- 写入时间字段同步加强：单表 `UPDATE` 的 `update_time=NOW()` / `CURRENT_TIMESTAMP` 显式时钟赋值及无 WHERE 的 UPDATE 也会在主库执行后回读主库实际值并改写镜像 SQL；单行 `INSERT` 的省略 `DEFAULT CURRENT_TIMESTAMP` / `ON UPDATE` 列、显式 `DEFAULT` / `NOW()` 时间值同样回读主库结果并写入镜像 SQL（按主库自增 ID 或主键定位），避免两库各自执行时钟跨秒导致 1 秒差异。多行 INSERT、ODKU 更新/多表 UPDATE 仍保持原 SQL，待后续扩展。

## 0.2.40 — 2026-12-21

- 从库连接失败自动重试一次后再锁库：从库执行语句遇到无法连接/连接丢失（MySQL 客户端错误 2003/2006/2013/2055）时，代理会丢弃旧连接、重建连接并重试当前语句一次；重试成功记为正常成功且不锁库，第二次仍然失败才按原有逻辑锁定从库并进入待执行队列。
  - SQL 级错误（如 1062/1146）不重试，仍按原有失败路径锁定；
  - 事务内语句、事务控制、批量回放和 `pre_sql`/BEGIN 相关语句不自动重试（连接丢失会导致从库事务状态回滚，继续重试会破坏事务原子性，仍按原逻辑锁定并走积压）；
  - 补充单元测试覆盖连接错误码分类，集成测试通过临时 flaky TCP 转发器验证「一次连接失败后重试成功不锁库」以及「连续两次失败才锁库并保留待执行 SQL」。

## 0.2.39 — 2026-12-19

- 修复幂等 UPDATE 触发 `affected_rows (mysql=0, wodenbase=1)` 被误判为从库写失败并锁定从库的问题：
  - `QueryResult` 捕获 OK packet 的服务器信息（`Rows matched: N Changed: M Warnings: K`），`compare_write` 对 UPDATE 按匹配行/变更行语义判断；
  - 当 SQL 为单条 UPDATE、主库匹配到行但值未变化（matched>0, changed=0 / affected_rows=0）、从库报告变更或匹配行数 >0 时，视为跨引擎 affected_rows 语义/从库旧值收敛差异，记录为独立状态 `tolerated`（数据列表显示「行数差异」，不锁库、不进入待执行队列），并在错误/日志字段保留 `mysql=0, wodenbase=N` 与两侧 `Rows matched/Changed` 原始信息；
  - 数据列表状态下拉/快捷筛选新增「行数差异（未锁库）」，折线图状态筛选与主/从视角分析的执行结果分布同步包含 `tolerated` 统计；`/api/sql?status=tolerated`、`/api/analysis` 均可查询该类型；
  - 主库 matched=0（主库未命中行）或其他 SQL/受影响行数不匹配仍按原逻辑锁定；手动执行分析的写入结果比对同步采用该判定规则；补充单元测试与集成回归测试。
- 数据分析模块新增「导出分析包」（`GET /api/analysis/export.json?range=...&limit=...&top=...`，页面数据分析右上角「导出分析包」按钮）：
  - 导出单个自包含 JSON 文件，包含主库/从库基本分析汇总与 Top 慢 SQL、按 `replica_ms` 排序的 Wodenbase 最慢 SQL、按主从耗时差排序的 Wodenbase 慢于主库 SQL、问题状态 SQL（error/inconsistent/row_order/tolerated，含完整错误说明）、最近 SQL 记录；
  - 每条 SQL 记录保留完整 `sql`、`mysql_ms`、`replica_ms`、`status`、`error`，两侧均有耗时的记录附带 `comparison`（`diff_ms`、`pct_faster`、`faster_side`、`replica_slower`）；
  - 自动采集慢 SQL/问题 SQL 涉及的表的 MySQL 与 Wodenbase `SHOW CREATE TABLE` 结构与索引信息，并附带两侧服务器版本、引擎、配置（不含密码）及导出截断/总数标记，便于直接发送分析 Wodenbase 慢 SQL 原因。
- 耗时折线图支持时间轴放大缩小：
  - 在图表上拖拽框选时间范围放大；鼠标滚轮以光标位置为中心缩放；提供「放大 / 缩小 / 重置缩放」按钮，双击图表恢复完整时间轴；
  - 缩放通过 `/api/analysis/timeseries` 新增的 `from`/`to`（Unix 秒）时间窗口向服务端重新聚合，并同步作用于点击数据点查看 SQL 明细的筛选；缩放区间超出当前范围自动恢复全量，ID 模式下禁用时间轴缩放并提示。

## 0.2.38 — 2026-12-18

- 数据分析模块扩展：
  - 基本 SQL 分析同时给出主库与从库视图：可切换主库视角/从库视角查看总数、状态分布、SQL 类型、单表/多表、耗时区间、P50/P95/最大耗时与慢 SQL Top 10；`/api/analysis` 新增 `replica` 分块。
  - 新增主从耗时比对接口/页面 `/api/analysis/compare`：仅比较两侧都执行成功的 SQL，支持快出百分比 `min_pct` 与绝对差值 `min_diff_ms` 同时生效（如 ≥10% 且 ≥100ms），并可叠加较快方（主库/从库）、较慢方/较快方/指定侧的延时上下限 `min_ms`/`max_ms`、SQL 类型、状态与关键字筛选；每行给出 `diff_ms`、`pct`、`faster_side` 与完整 `compare_log`。
  - 支持批量导出比对结果为 CSV（当前筛选或勾选选中行，`/api/analysis/compare/export.csv`），包含完整 SQL、主从耗时、差值、较快方、状态、错误与比对执行日志。
  - 新增耗时折线图 `/api/analysis/timeseries`：按时间（最小 1 秒粒度）或执行 ID（1/10/50/100/500/1000 聚合桶）展示总计及 SELECT/UPDATE/INSERT/DELETE/DDL/OTHER 各线，可按指标（主库/从库/差值）、状态、类型、关键字与延时范围筛选；点击数据点通过 `/api/analysis/timeseries/samples` 查看该桶 SQL 明细并打开详情/回放只读 SQL。
  - 分析、比对与折线图增加内存缓存（按最大记录 ID 失效并可增量合并新记录），避免大表数据量下重复分析与刷新卡死。
  - 新增手动 SQL 执行/回放分析接口与独立 `manual_sql_runs` 表：支持自定义只读 SQL 直接执行分析、自定义非只读 SQL 二次确认后执行，历史回放仅允许只读 SQL；分别记录主库/从库耗时、PID（按监听端口解析）、执行前/过程中/结束的进程 RSS、进程 CPU、系统 CPU 与系统内存采样，计算峰值增量内存与 CPU 峰值并绘制主从对比折线图；默认代理流量不进入该模块。

## 0.2.37 — 2026-12-18

- 数据列表新增「从库耗时」筛选（`replica_duration`，按 `replica_ms` 过滤 `<1s` / `≥1s` / `≥2s` … `≥10s`）；原有耗时筛选明确标注为「主库耗时」（`mysql_ms`），并新增「从库 ≥1s」快捷筛选芯片；CSV 导出同样支持从库耗时筛选，从库耗时 ≥1s 在列表中红色显示。
- 数据比对页「待执行 SQL 列表」支持双击行（或回车）打开详情抽屉，展示完整 SQL、错误信息、原始 JSON 并支持一键复制 SQL；操作列新增「复制 SQL」按钮。
## 0.2.36 — 2026-12-18

- 修复镜像 `INSERT` 未保留主库自增 ID 导致主从 `id` 偏移、按主库 id 更新时从库撞唯一键（1062）的问题：
  - 主库执行 INSERT 成功后读取主库生成的 `last_insert_id`，在发给从库的镜像 SQL 中显式写入 AUTO_INCREMENT 列及主库生成的 id，从库不再用自己的自增序列；
  - 支持普通单行/多行 `INSERT ... VALUES`、无列名 `INSERT INTO t VALUES (...)`、列名列表含自增列（含 `NULL`/`0`/`DEFAULT`）以及单行 `INSERT ... ON DUPLICATE KEY UPDATE` 实际插入新行；多行按主库 `auto_increment_increment` 展开 id；显式 id 插入保持原值；
  - 改写后的 SQL 同步用于实时事务、锁定积压和 outbox，积压重试和崩溃恢复时也从库保持与主库相同的 id；
  - 仅当自增列值为 `NULL`/`0`/`DEFAULT` 等占位形式时替换为生成 id，显式非零 id 或表达式保持原值；
  - 主库失败 INSERT 消耗自增号造成的跳号不会再让从库产生不同的 id；`INSERT IGNORE` 部分跳过、`INSERT ... SELECT`、`REPLACE` 等未改写形状仍保留原 SQL；若主库存在自增跳号，这类语句可能仍导致从库 id 偏移，需要用数据比对/重建修复。
## 0.2.34 — 2026-12-18

- 数据比对页「比对/同步进度与详情」改为独立卡片显示在表列表上方，取消 sticky 悬浮定位，不再随滚动遮挡或错位覆盖表卡片；单表任务仍只在对应表卡片内显示行内进度。
- 视图（VIEW）彻底跳过比对/同步：
  - 比对任务遇到视图直接返回 `skipped_view`，不执行任何视图数据查询，不参与一致/不一致统计；
  - 同步差异、重建、详情、导出 SQL 对视图均不执行 SQL（导出仅写注释说明）；
  - 表卡片对视图不显示比对/同步/详情/导出/重建按钮，状态统一标记「视图跳过」，新增「视图跳过」筛选与汇总计数；
  - 持久化状态把视图记为 `skipped`，不再写为一致或错误。
## 0.2.33 — 2026-12-18

- 加固事务边界异常情况（客户端乱发事务控制/主库报错），确保主从一致、从库不残留错误事务：
  - 主库事务因死锁（1213）或连接断开而被回滚时，关闭从库事务连接并清理事务状态；`COMMIT`/`ROLLBACK` 失败时同样结束从库事务，避免从库残留未提交事务；
  - `ROLLBACK TO SAVEPOINT` / `RELEASE SAVEPOINT` 失败只返回主库错误，不再误清空当前事务状态；事务继续、后续保存点回滚与主库一致；
  - 主库 DDL/维护/锁表等会隐式提交事务的语句执行失败时（如建表冲突、表不存在、`LOCK TABLES` 失败；语法错误 1064 除外），同步提交从库事务并正确返回主库错误；
  - `LOCK TABLES`、`FLUSH`、`ANALYZE`、`OPTIMIZE`、`REPAIR` 等仅主库执行的隐式提交语句不再被误当作普通写入镜像到从库，事务提交前会把已有从库事务同步提交；
  - 修正 `SET autocommit` 边界：显式事务中 `SET autocommit=0` 不重置/提交当前事务；`SET autocommit=1` 在 autocommit 已为 1 的显式事务中是空操作、不再错误提交从库事务；`SET GLOBAL/PERSIST autocommit` 不再影响会话事务跟踪；
  - 从库锁定状态下提交/隐式提交/DLL 切换：未同步的事务写入会生成待执行积压记录供重试，并丢弃从库未提交连接；`ROLLBACK`、嵌套 `BEGIN` 同样关闭残留从库事务连接；
  - 支持 `COMMIT AND CHAIN` / `ROLLBACK AND CHAIN`（从库沿用延迟开启的新事务）；
  - 事务内读取超时或从库连接断开时锁定从库并保留事务积压；SQL 级读取错误保持从库事务不变；
  - 锁定从库时重置镜像写连接，防止旧事务跨恢复阶段残留。
## 0.2.32 — 2026-12-17

- 事务实时同步到从库：显式 `BEGIN`/`START TRANSACTION` 与 `SET autocommit=0` 期间的事务语句不再等到 `COMMIT` 才批量回放，而是按顺序在从库同一写连接上同步执行：
  - 事务内 SELECT 在从库同一事务连接上执行并与主库结果比对（读到本事务未提交写入的 read-your-writes 语义一致）；事务内 INSERT/UPDATE/DELETE 立即在从库事务执行并比对 affected_rows；DDL 按隐式提交规则同步并结束事务；
  - `SAVEPOINT` / `ROLLBACK TO SAVEPOINT` / `RELEASE SAVEPOINT` 同步到从库同一事务连接；`COMMIT` / `ROLLBACK` 先完成主库再同步执行从库提交/回滚，返回客户端前确认从库结果；从库事务使用延迟 `BEGIN`（首条事务内语句时开启），未提交数据对外不可见；
  - 事务内从库失败仍按原策略处理（数据写入失败/事务提交失败锁定从库并保留 outbox 恢复，读失败记录错误不锁库）；原 `tx_buffer_` 仅保留作 outbox/恢复元数据。
## 0.2.31 — 2026-12-17

- 启动时把 libuv 线程池设置为本进程可用 CPU 核心数：调用 `uvcpp::uvcpp_set_threadpool_size(uvcpp::uvcpp_default_threadpool_size())`（在任何 libuv 线程池投递之前），遵循 cpuset/亲和性；避免默认 4 线程被阻塞的 MySQL 建连/查询占满导致上游转发排队。启动输出增加 `uv threadpool: N (cpu cores)`，设置失败时打印 WARNING。
## 0.2.30 — 2026-12-17

- 数据比对页按表卡片支持内联进度、持久化状态与逐表操作：
  - 单表「比对/同步差异」改用该表卡片内的进度条，顶部进度条只在全部表或自定义多表任务时显示；
  - 每表支持勾选，工具栏新增比对选中、同步选中、导出选中 SQL、导出全部 SQL；单表也支持导出同步 SQL；
  - 每表状态与最近结果持久化到 SQLite（`replica_table_state`），刷新、重启、切换同步另一个表不会刷掉已有状态；未比对/未同步的表显示「未知状态」；新增 `/api/replica/states`；
  - 每表「查看详情」内联展开差异统计（主库/从库行数、INSERT/UPDATE/DELETE 行数、结构是否变化）与差异 SQL 预览，新增 `/api/replica/table_detail?table=` 实时计算；
  - 新增 `/api/replica/export_sql`：支持 `{table}` / `{tables:[...]}` / `{all:true}` 生成可直接执行的同步 SQL（结构不同会 DROP+CREATE+INSERT）；比对与差异同步任务均支持 `tables` 自定义表集合；
  - 代理关闭（仅主库直连）或从库锁定时，主库写入会按表标记为「不一致」并保留未同步说明，周期刷新状态；点击详情可查看精确待同步行数与 SQL。
- 概览页 KPI 卡片与「同步健康」「SQL 类型分布」卡片支持点击跳转到对应模块（数据列表/代理控制/数据比对/数据分析），卡片内提供「查看详情」入口。
- 修正 SQL 耗时/镜像统计：
  - 从库耗时改为 worker 实际执行上游查询的耗时（含建连，不再使用从命令开始到完成的墙钟时间）；整数毫秒下 0 表示 <1 ms（界面显示 <1 ms）；
  - 未走镜像的 SQL（仅主库执行的 SELECT/非 target_db/代理关闭等）在记录中明确标注「未镜像：仅主库执行…」，数据列表与 SQL 详情显示「未镜像 / —（未镜像）」，不再误显示成从库成功且耗时 <1 ms。
## 0.2.29 — 2026-12-17

- 数据比对页列表改为表卡片布局：表名/状态标签/行数详情在主区直接展示，操作按钮固定在右侧且不随详情横向滚动；每张表可直接展开「查看详情」（最近比对/同步结果内联显示，无需来回滚动）；新增顶部汇总（一致/不一致/失败/待处理）、状态筛选和表名搜索；批量结果汇总默认折叠。
- 修复错误锁定可见性与清除竞态：
  - `/api/status` 的 `failed` 在 `failure_pending_`（binlog 位置捕获中）期间也立即为 true，并返回 `failure_pending`/`replica_locked` 字段；避免新 SQL 已进入待执行队列但控制台仍显示未锁定的窗口；
  - 引入失败代次（failure generation）：点击「清除错误状态并继续」后，旧的 binlog 捕获回调返回时不会再写回 FAILED 状态或重新锁定从库。
## 0.2.28 — 2026-12-17

- 「差异时停止」默认改为关闭（`PROXY_STOP_ON_READ_MISMATCH` 默认 `0`）：读差异只记录 `inconsistent`，不再默认锁定从库支路；需要读差异即锁定时可在代理控制页打开该开关。
- 只有**写入数据类 SQL**（INSERT/UPDATE/DELETE/DDL 等）失败才会中断追平并保持锁定；非写入数据操作（所有 SET、USE、SELECT/SHOW 等）失败只把该条自动标记跳过（`status=skipped`+`manual_skip=1`，错误说明原因），继续后续 SQL，绝不锁死从库代理。
- 重试待执行队列时，所有 `SET` 设置类 SQL **仍按顺序在从库实际执行**；若从库不支持该设置（如 `SET PROFILING`、`SET @@...` 返回 1193 等），自动标记跳过并继续，不中断重试、不锁死从库代理。

## 0.2.27 — 2026-12-17

- 修复从库重试被 MySQL-only 会话设置卡死：重放 `SET ...` 时若从库返回 1193/1191（如 Connector/J 的 `SET PROFILING = 1` → Unknown system variable 'profiling'），自动将该条记为成功并跳过继续，不再中断整个待执行队列。
- 修复 `SHOW CREATE TABLE` 跨引擎文本差异导致误判不一致并锁死从库：`SHOW CREATE` 元数据改为 MySQL-only（仅主库返回，不镜像比对）；`SHOW TABLES`/业务查询比对保持不变。
- 单元测试新增 SHOW 路由断言；配合 0.2.26 的待执行队列、手动跳过与筛选功能。

## 0.2.26 — 2026-12-17

- 新增「手动跳过」待执行 SQL：
  - 待执行 SQL 列表每行新增「跳过」按钮，也可在重试过程中点击「跳过当前 SQL」；`POST /api/replica/skip`（body `{"id":<sql id>}`，或省略 id 跳过当前重试 SQL）；
  - 新列 `sql_records.manual_skip` 标记后，该条 SQL 不再进入待执行列表、计数、重试与追平强校验（历史记录仍保留，错误原因注明手动跳过）；
  - 重试运行中对当前 SQL 标记跳过时，若该 SQL 执行失败会自动跳过并继续后续 SQL，不再中断整个重试。
- 修正「清除错误状态并继续」（`POST /api/resume`）与「启动/继续」（`POST /api/mirror/resume`）的语义：
  - 新增持久化判断起点（`sql_meta.pending_cutoff_ts/pending_cutoff_id`）：代理第一次无错误启动时记录判断起点；
  - 出错后待执行 SQL 列表、重试追平与追平判定都只统计判断起点之后的未执行 SQL；普通重试和重启不会移动判断起点；
  - 点击「清除错误状态并继续」只把判断起点更新为当前时间并忽略此前未执行 SQL：**不改写历史 SQL 的状态/错误**，也不补执行；
  - 「启动/继续」仅用于暂停恢复，不移动判断起点；锁定状态下拒绝并提示使用「清除错误状态并继续」或「重试积压并继续」；
  - 重试进行中拒绝清除错误状态（409），避免两种操作混用；
  - `/api/replica/pending` 返回 `cutoff_ts`，待执行列表显示当前判断起点，重试状态/响应消息说明起点与忽略数量。
- SQL 数据列表筛选新增「跳过」选项（状态 `manual_skip`，也可用快捷筛选「跳过」）：查询手动跳过/忽略的 SQL 记录；接口返回 `manual_skip` 字段，列表和详情以「跳过」标识；原「从库未执行」筛选继续可用。
- 首次启动默认关闭代理（`PROXY_ENABLED=0`）；控制台主页面/代理控制页提供「开始代理」/「关闭代理」，状态写入配置文件并跨重启记住；关闭仅停止到测试从库的代理模式，SQL 仍走 MySQL 主库，不影响主库直连，也不产生待执行积压。
- 代理开启时禁止修改/保存主库、从库设置（409）；关闭代理后可在设置页保存，且主库/从库/通用设置实时生效无需重启（监听/控制台地址端口修改仍需重启）；现有会话自动切换新后端配置。
- 单元/集成测试：新增判断起点持久化、历史状态不改写、手动跳过/清除错误语义及关闭代理/实时配置用例；本机 E2E 及筛选查询回归通过。

## 0.2.25 — 2026-12-17

- 修复锁定状态下的积压记录与“追平”判定：
  - 锁定期间记录**所有**客户端 SQL（SELECT、INSERT/UPDATE/DELETE、BEGIN/COMMIT/ROLLBACK、SET/USE 等 OTHER 类别），按到达顺序进入待执行队列，不再只记录写入或跳过读取；
  - 触发锁定的第一条失败 SQL（含写入失败、写入超时、读不一致）也会作为待执行队列的一条记录保存，重试从它开始；
  - 重试按 SQL id 升序逐条执行所有待执行 SQL（含读取、写入、事务提交和其他类别），每个分页 200 条游标读取，不再受 `LIMIT 2000` 限制；
  - “积压已追平”强校验：必须全部待执行 SQL 执行成功且 `COUNT(status='skipped') = 0` 才清除锁定并恢复实时同步；仍有任何类别剩余时保持锁定并显示剩余数量；
  - 重试失败的那条 SQL 保持待执行（带错误原因），下次重试从它开始，不会漏掉第一条失败 SQL；
- 数据比对页新增「待执行 SQL 列表」：显示总数、按 id 排序的分页列表（加载更多）、当前执行 SQL、重试进度；`GET /api/replica/pending?limit=&after_id=` 提供接口，`/api/replica/retry/status` 新增 `current_id/current_sql/current_kind/current_db/current_connection_id/total/remaining`；
- 待执行队列新增 `idx_sql_records_status_id` 索引，百万级积压按游标分页读取。

## 0.2.24 — 2026-12-16

- 代理设置新增“会话默认 sql_mode”多选（`PROXY_SQL_MODE` / 设置页 `proxy_sql_mode`）：可勾选多个 sql_mode 标志保存到 `proxy.ini`；
  - 未设置（空）：主库连接使用自身默认，从库连接自动探测主库会话 `sql_mode` 并原样设置到从库会话（保持 0.2.23 行为）；
  - 已设置：主库和从库新建连接都先执行该会话 `sql_mode`；主/从各自的显式 `sql_mode` 字段仍可覆盖；
  - 设置页保存时校验并标准化（去空格/转大写/去重），非法标志拒绝保存。
- 应用层连接后执行 `SET [SESSION|LOCAL] sql_mode = ...` / `SET @@[session.]sql_mode = ...` 时同步到从库：
  - 该 SET 作为双写同时执行到主库与从库写连接，从库失败会记录“执行失败”及原始错误；
  - 记录该会话设置，从库读连接会在后续查询重连并重放，主库/从库后续新连接也自动应用；
  - `SET GLOBAL/PERSIST sql_mode` 和多变量赋值不纳入同步，仍按主库会话语句处理。

## 0.2.23 — 2026-12-16

- 从库错误如实上报：移除 Wodenbase 专用 `strip_only_full_group_by`（不再擅自去掉 `ONLY_FULL_GROUP_BY`），从库 `sql_mode` 与主库完全一致；Wodenbase 无法执行而 MySQL 8 能执行的查询（如依赖主键函数依赖的 `GROUP BY`）会返回原始 1055 错误，SQL 详情状态为“执行失败”，并展示完整错误原因，不再误报成功
- 说明：该差异属于 Wodenbase 1.1.1 对 `ONLY_FULL_GROUP_BY` 函数依赖判定不完整；代理不再掩盖从库兼容性问题。

## 0.2.22 — 2026-12-16

- SQLite 数据分析性能优化（按百万行/天场景）：
  - 新增覆盖索引 `idx_sql_records_analytics(ts,status,kind,table_count,mysql_ms)`，统计/状态/类型/耗时分布合并为 **一次索引扫描**（原来 3 次全表范围扫描）；
  - 新增 `idx_sql_records_ms_id_ts(mysql_ms,id,ts)`，P50/P95 与 Top 慢 SQL 强制走该索引，避免对百万行做临时 B 树排序（本机 100 万行基准：P50 0.04s、P95 0.05s、Top 0.001s，原排序方式 0.43~0.63s）；
  - 数据列表筛选新增 `idx_sql_records_status_ts`、`idx_sql_records_kind_ts` 复合索引；老库启动自动 `CREATE INDEX IF NOT EXISTS` 一次性建索引（100 万行索引构建实测约 3s）；
- 上游连接耗时日志与 SET NAMES 本地应答保持 0.2.21 行为。

## 0.2.21 — 2026-12-16

- `SET NAMES utf8mb4` 本地快速应答：客户端连接后首个会话设置不再等待主库连接，所有上游连接本身就是 utf8mb4；避免主库连接慢/认证失败时连客户端连接初始化都被拖住或报错（实际业务 SQL 仍需主库连接成功）
- 上游连接耗时日志：连接主库/从库超过 300ms 成功或失败时输出 `[proxy] upstream connect host:port user=... ok/failed after N ms`，便于定位连接慢/2003 认证握手问题
- 排查建议：主库 2003 `reading authorization packet` + 约 12s 多为 MySQL 8 caching_sha2_password 与代理客户端库/TLS 问题，可在设置页将主库 TLS 设为 required 或改用 mysql_native_password 账号

## 0.2.20 — 2026-12-16

- 修复视图同步报错（MySQL 1288）：`replica_handle_tables` 通过 `SHOW FULL TABLES` 标记 VIEW；差异同步/强制重建跳过视图并返回 `skipped_view`/`skipped_view=true`，不再对视图执行 DROP/INSERT/UPDATE/DELETE
- 数据比对页表格重设计：表名 / 类型（表/视图）/ 从库是否存在 / 当前状态 / 差异与行数详情 / 操作列；比对或同步时当前表高亮并显示「比对中/同步中」，完成后逐表显示一致/不一致、主库行数/从库行数/行数差、插入/更新/删除行数、错误原因
- 进度条、当前表、暂停/停止/详情移到表列表上方并吸顶（sticky），不再需要滚到底部查看；单表新增「同步差异」按钮，视图禁用同步/重建只保留比对
- 本机验证视图：tables API `type=VIEW, view=true`；diffsync all/single 返回 `skipped_view` 无错误；resync all 返回 `skipped_view=true`

## 0.2.19 — 2026-12-16

- 修复 CI 红灯：
  - 代理链路测试改为优先使用 CI 提供的独立从库实例（`--replica-port` 等），不再用主库同 host+port 触发拓扑校验拒绝；同实例回退保持独立 schema 用例
  - 同 host:port 拓扑拒绝用例改为校验启动被拒绝、目标表未被改动
  - MySQL 容器就绪探测改为 TCP `127.0.0.1:3306`，避免把 init 临时 server（port=0）误判为就绪后立刻执行 SQL 遇到 socket 消失（MySQL 8.4 race）
- 本机用独立 MySQL 主库(13306)+从库(13316) 运行 integration_test：271 checks, 0 failures

## 0.2.18 — 2026-12-16

- 页面交互打磨：重试积压按钮在任务期间禁用并显示「重试中…」，与比对/同步按钮互斥；完成/失败后恢复
- 数据列表副标题明确说明默认当天、支持按时间/状态筛选；清理 banner 渲染内重复的 DOM id
- 复核菜单/页面/按钮 id 与事件引用一致，7 个页面（概览/控制/数据/分析/比对/用户/设置）与导航一一对应

## 0.2.17 — 2026-12-16

- 强校验追平：积压重试结束后在代理 loop 线程 flush SQL 队列并再次检查，只有 `skipped` 写入为 0 才解除从库锁定并恢复实时同步；仍有积压则继续锁定并报告剩余条数，防止实时 SQL 越过未追平写入先执行到从库
- 恢复动作与客户端 SQL 处理同在代理 loop 线程，检查/恢复期间不会插入新的实时语句；重放期间新写入仍会进入积压并被后续轮次继续追赶
- 新增 SqlStore::flush()；手工验证暂停从库→INSERT→重试显示「积压已追平并强校验」，从库行数 0→1，实时同步恢复；ctest 2/2、MinGW 构建通过

## 0.2.16 — 2026-12-16

- 修复「今天」时间边界按 UTC 导致本地 00:00–08:00（CST）记录被漏掉的问题：今天范围改为服务器本地零点换算到 UTC 存储前缀；周/月/年为滚动 7/30/365 天
- 积压重试：与比对/差异同步互斥，避免并发写从库；积压读取跳过计数只统计一次；重试可连续追赶重试期间新增的积压写入（最多 10 轮）
- 单元测试补充：SqlStore 的 skipped 积压读取、db 字段、状态更新、查询与分析中 skipped 状态计数

## 0.2.15 — 2026-12-16

- 事务中途锁定补齐：事务缓冲中已执行但未同步的写入，在 COMMIT / autocommit=1 / DDL flush 时若从库仍锁定，会补记为 `skipped` 积压记录，可被「重试积压并继续」重放
- SQL 记录新增 `db`（当前会话数据库）列并做自动迁移，积压重试按原 SQL 的数据库上下文执行；详情抽屉显示数据库
- SQL 记录长度上限从 8KB 提升到 64KB，减少长写入被截断导致重试失败的可能
- 实测：事务内 INSERT 在暂停从库时进入积压，重试后台积记录恢复为 success，从库行数 0→1；ctest 2/2、MinGW 构建通过

## 0.2.14 — 2026-12-16

- 补齐积压重试的边界：被锁定期间记录的 skipped 写入使用 ON UPDATE 重写后的实际同步 SQL（保留主库时间戳），避免重试时从库重新生成不同时间
- 数据分析新增「从库未执行」状态计数与条形展示，状态计数之和与总数保持一致
- 复核确认：时间筛选默认当天、积压重试、WebSocket 比对进度/详情、复制日志、sql_mode 对齐、默认 ini 等流程均通过 ctest 2/2 与 MinGW 构建

## 0.2.13 — 2026-12-16

- 从库锁定/失败期间，主库已执行但未同步到从库的 SQL 不再伪装成 success：写入和应比对的读取记录为 `skipped`（从库未执行），数据列表的从库列显示「未执行」，状态筛选与快捷筛选新增「从库未执行」
- 数据比对页新增「重试积压并继续」：按 SQL id 顺序重放 `skipped` 写入（INSERT/UPDATE/DELETE/DDL 等），SELECT 读取直接跳过并记录「读取跳过：非并发执行，无比对意义」；全部写入成功后自动清除从库锁定并恢复同步，失败则停止并保留错误记录
- 新增 `/api/replica/retry` 与 `/api/replica/retry/status`；SQL 记录保留重试前后状态，便于审计
- 说明：升级前已发生但未标记为 `skipped` 的历史写入无法自动识别，需先用「数据比对 → 同步差异」补齐历史差异；升级后新的未同步 SQL 会自动进入积压

## 0.2.12 — 2026-12-16

- 详情抽屉头部新增「复制日志」按钮：一次复制完整执行日志文本（事件、对象、结果、各字段、SQL、错误、原始 JSON），可直接粘贴给 Hermes 分析；原有 SQL/说明/错误/原始 JSON 单块复制保留

## 0.2.11 — 2026-12-16

- 读比对 `cell` 差异在 SQL 详情错误文本中直接给出首个不同列、主库/从库值（含 NULL 区分）、行号，例如 `cell · 列 f1_ep 主库='2' 从库='4' · 行 1`；不再只显示 `cell`
- `proxy-diff.jsonl` 仍保留完整 `cell_diffs` 供详细核对

## 0.2.10 — 2026-12-16

- SQL 数据列表新增时间范围筛选，默认查当天：今天 / 最近 24 小时 / 最近一周 / 最近一月 / 最近一年 / 全部时间；导出 CSV 跟随当前筛选；后端 SQLite 查询加 `ts >= ?` 条件并走既有 `idx_sql_records_ts` 索引，避免全表扫描卡顿
- 数据分析支持按当天（默认）/ 最近一周 / 最近一月 / 最近一年 / 全部查询分析，并同步更新界面范围标签；`/api/analysis` 默认从全部改为当天
- 时间边界按 UTC 存储的 `ts` 比较，最近一周/一月/一年为滚动 7/30/365 天

## 0.2.9 — 2026-12-16

- 修复 WebSocket 模式下数据比对/差异同步进度与详情不显示或刷新后被折叠：WebSocket 消息分别处理状态日志与比对快照，单个渲染异常不再阻断比对进度
- 比对/同步详情默认展开；实时推送刷新时保留用户已展开的日志/表详情，不再每秒把 `<details>` 折叠
- 比对/同步开始后同时保留 500ms 状态轮询兜底，WebSocket 关闭或断线时仍可看到进度

## 0.2.8 — 2026-12-16

- 修复 Wodenbase 从库报 1055 `only_full_group_by`、而主库 MySQL 能执行成功的真实差异：从库未显式配置 `replica_sql_mode` 时，连接会自动探测主库会话 `sql_mode` 并应用；Wodenbase 还会去掉 `ONLY_FULL_GROUP_BY`（主库已作为权威过滤，Wodenbase 的函数依赖判定较弱），探测失败时回退到不含 `ONLY_FULL_GROUP_BY` 的兼容模式
- 从库比对不再把整数宽度（LONG/LONGLONG）与 DECIMAL/NEWDECIMAL 的差异误报为 `column_metadata` 不一致（值比较仍严格进行）
- 设置页补充说明：`replica_sql_mode` 留空自动跟随主库

## 0.2.7 — 2026-12-16

- SQL 记录中从库执行失败明确标记为「执行失败」：列表从库耗时列不再显示 `<1 ms` 而显示红色「执行失败」（悬停可看错误），详情显示「从库结果=执行失败」与具体错误文本；后端仍以 `status=error` 和 `error` 字段记录失败原因

## 0.2.6 — 2026-12-16

- 菜单拆分：新增「数据比对」独立页面（表列表、比对、差异同步、强制重建、进度条/实时日志/展开详情）；新增「用户管理」独立页面（多代理用户、密码重置/更新、DDL 权限）
- 「设置」页面仅保留代理设置 / 主库设置 / 从库设置 / 通用设置四组配置；从库比对与用户管理不再混在设置页
- 读差异停止/继续切换会即时持久化到配置文件（`PROXY_STOP_ON_READ_MISMATCH`），并在设置页「代理设置」暴露为可编辑项；未显式指定 `--config` 时启动会自动读取 `data_dir/proxy.ini`，重启后保持上次选择

## 0.2.5 — 2026-12-16

- 默认 `proxy.ini.example` 不再包含主库/从库配置，只保留代理监听、模式和 data_dir；首次启动直接可用，主从连接全部在页面配置
- 「测试连接」在页面明确显示并 toast 成功/失败（成功返回数据库列表供下拉选择，失败显示具体错误）

## 0.2.4 — 2026-12-16

- 主库/从库支持别名备注（`primary_alias` / `replica_alias`），可在设置页编辑，概览/控制页优先显示别名与备注
- 详情抽屉的 SQL、说明、错误日志、原始 JSON 支持点击一键复制

## 0.2.3 — 2026-12-16

- SQL 耗时显示：0ms 改为 `<1 ms`（亚毫秒级耗时不再显示为 0）；分析页 P50/P95/最大耗时同步使用该格式
- 从库耗时来自实际 mirror job 的毫秒计时（整数毫秒）；主库耗时包含 MySQL 查询往返时间

## 0.2.2 — 2026-12-16

- 差异同步 `/api/replica/diffsync`：结构相同的表按主键做行级 INSERT/UPDATE/DELETE，不再 DROP 重建；只有结构不同的表才单独重建（参考 uvcat 的 diff/apply 思路）
- 差异同步异步化并显示进度条；进度、已完成表详情和实时同步日志（展开查看）默认经 WebSocket 推送，无需手动打开开关
- 对比/同步进度与日志默认开启 WebSocket；关闭后回退 5 秒轮询

## 0.2.1 — 2026-12-16

- 设置页分为四个区域：代理设置、主库设置、从库设置、通用设置（通用设置预留后续扩展）
- 主库/从库配置均支持「测试连接」并以下拉框选择数据库；主从密码以密码框显示，支持点击显示/隐藏、修改和保存
- 代理访问用户支持多个账号；每个账号可配置 DDL 权限（CREATE/ALTER/DROP/TRUNCATE/RENAME，禁止时返回 1142）；代理密码取消长度/复杂度规则
- 配置校验：主从不能指向同一 host+port，本机上游不能指向代理监听/控制台端口，listen_port 不能等于 web_port
- 从库比对改为异步任务：进度条、实时比对详情、暂停/继续、停止；旧同步接口保留
- 首次启动引导：先打开 /setup 设置管理员与代理账号；随后在设置页配置主从连接并重启生效

## 0.2.0 — 2026-12-16（首个正式发布）

0.1.0 开发版的功能汇总；Windows x64 与 Linux x64 发布包由 GitHub Actions 构建。

已实现的基础：

- 首次启动管理员初始化 `/setup`、管理员哈希、代理访问账号
- 控制台登录会话与未授权请求拦截
- MySQL 客户端 `mysql_native_password` 鉴权（错误账号 1045）
- 默认只监听 `127.0.0.1`；非回环需显式 `allow_remote`
- 仅接受 `mode=mirror_test`；模式 B/C 启动时明确拒绝
- 主库 `mysql`、从库引擎显式选择：`mysql` 已验收，`mariadb`/`wodenbase` 标记实验性
- 主库读写、从库写同步；从库不一致/失败时停止从库支路，主库继续
- 非敏感配置查询和 `proxy.ini` 配置写入（需重启）
- JSONL 差异日志和基础控制台
- SQLite 语句记录（`<data_dir>/sql-timing.sqlite3`，有界队列 + 后台批量写入）
- 控制台数据接口 `/api/sql`、`/api/analysis`、`/api/sql/export.csv`（需管理员会话）
- 控制台视觉重设计：侧边栏折叠 / 移动端抽屉、亮色/暗色/自动主题、实时状态与最近事件、
  SQL 数据列表（筛选/分页/详情抽屉）、数据分析图表、配置编辑（不展示密码，保存提示重启）
- 控制台页面：概览、代理控制、数据列表、数据分析、设置
- 从库重新比对与表重同步接口：`/api/replica/tables`、`/api/replica/recompare`、`/api/replica/resync`
  （逐行值比较，兼容 MySQL 与 Wodenbase 不同 checksum 实现）
  （只读主库、只写从库、需确认；主从同 host:port+db 时拒绝）
- 显式事务与 `SET autocommit=0` 写入采用代理内存缓冲，COMMIT 时按顺序重放到从库；事务内读只走主库
- 单表带 WHERE 的 UPDATE：主库 ON UPDATE 时间回读后显式写入从库 SQL（MariaDB/Wodenbase 不会生成不同时间）
- 显式事务与 `SET autocommit=0` 的写入先缓存在代理内存，COMMIT 时按顺序重放到从库；
  `SAVEPOINT` / `ROLLBACK TO` 通过缓存截断实现，不依赖从库支持 savepoint；ROLLBACK 丢弃缓存
  （修复 Wodenbase 不支持 savepoint 与 autocommit=0 回滚导致的从库差异锁定）
- 修复：从库写连接在语句后保持复用，事务 ROLLBACK 能同时回滚从库；从库读连接不再借用写连接（旧路径；缓冲事务不逐条写入从库）
- 事务缓冲加固：批量重放包在从库 BEGIN/COMMIT 中，失败自动 ROLLBACK 避免半截事务；缓冲上限 16 MiB/10000 条；事务内 DDL 会按隐式提交语义先重放缓冲再重放 DDL
- 持久化事务 outbox：`tx-outbox.sqlite3`（0600/WAL），主库提交前写 prepared、成功后标记 committed、从库重放成功后删除；启动时自动恢复 committed 记录
- 批量重放使用多语句往返（`CLIENT_MULTI_STATEMENTS`），减少从库 round trip；失败仍 BEGIN/ROLLBACK 保证原子性
- 新增 `/api/ws` WebSocket 实时推送（需登录 Cookie）；控制页提供显式开关，开启后每秒推送状态与日志，关闭/断开回退 5 秒轮询
- 设置页配置按通用/主库/从库分组；新增主从 TLS 模式/CA、sql_mode、read_join_ms、write_timeout_ms 配置项；mode 仅允许 mirror_test
- 预处理语句兼容支持（COM_STMT_PREPARE/EXECUTE/CLOSE/RESET/SEND_LONG_DATA），SELECT 返回列元数据；多表 UPDATE/DELETE 路由修复；上游 TLS 支持 required/verify_ca/verify_identity
- 配置写入增加拓扑校验：主库/从库相同 host+port 拒绝；listen_port=web_port 拒绝；上游指向本机监听/控制台端口拒绝（识别 localhost/127.x/::1/0.0.0.0）
- 设置页支持主/从密码 write-only 写入（留空不修改，不回显，写入 proxy.ini）；首次启动只要求先在 /setup 设置管理员/代理账号，之后可在设置页配置连接并重启生效

尚未实现，计划在 0.2.x 后续完成：

- 从库同步独立 worker/有界队列（目前主库响应可能等待从库）
- 模式 B 读写分离、模式 C 容灾
- 从库引擎兼容性矩阵（MariaDB/Wodenbase）
- 异步从库重放、超大事务/outbox 崩溃窗口自动恢复
