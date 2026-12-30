<p align="center">
  <img src="docs/logo.svg" width="320" alt="uvdbproxy">
</p>

# uvdbproxy

一个用 C++ 写的 **MySQL 主从代理与从库验证服务**。应用连接 uvdbproxy，主库负责完整读写；
同一个写操作同步到从库/测试库，用来验证从库的数据一致性、稳定性和性能。

构建在 [libuvcpp](https://github.com/Antruly/libuvcpp) 之上：代理协议、事件循环和上游 MySQL
客户端来自 libuvcpp，uvdbproxy 负责路由、鉴权、主从同步支路、对比和运维控制台。

- 许可证：**MIT**
- 状态：**0.2.47 正式发布**，支持主从测试模式与 binlog 计时模式
- 首个开发版本：**0.1.0**；当前正式版本：**0.2.47**
- 当前数据库：**MySQL 8.0 / 8.4**（不做 5.7 兼容与测试）；`mirror_test` 主库为 MySQL 8、从库引擎可显式选择 `mysql` / `mariadb` / `wodenbase`；`binlog_test` 主库为 `wodenbase`、从库为 `mysql`
- 仓库：<https://github.com/Antruly/uvdbproxy>
- 设计 issue：<https://github.com/Antruly/uvdbproxy/issues/1>

> 从库只用于**测试、一致性验证（mirror_test）或只读计时（binlog_test）**，不作为生产读库，也不承诺故障接管。
> 从库异常不会影响主库业务；`mirror_test` 下从库与主库不一致时可停止从库支路，`binlog_test` 下不比较结果、不锁定。

---

## 它是什么，不是什么

| 是 | 不是 |
|---|---|
| MySQL 主库读写代理 | 不是通用数据库网关 |
| 主库写入到从库/测试库的同步验证工具 | 不是 MySQL 原生复制的替代品 |
| 默认只监听 `127.0.0.1` 的本地服务 | 不是默认对公网开放的服务 |
| 带管理员初始化、登录和配置控制台 | 不是无认证的裸转发器 |
| 主库权威，从库支路可随时降级 | 0.2.47 不做自动故障切换 |

## 数据库引擎

引擎通过 `engine` 字段显式选择，不做协议嗅探。`mirror_test` 的主库固定为 MySQL 8；
`binlog_test` 要求主库为 Wodenbase、从库为 MySQL 8：

| engine | 状态 | 说明 |
|---|---|---|
| `mysql` | 支持 | MySQL 8；`mirror_test` 主库/从库、`binlog_test` 从库 |
| `mariadb` | 实验性 | `mirror_test` 从库可选；走 MySQL 协议，需按 MariaDB 版本单独验证 |
| `wodenbase` | 实验性 | MySQL 协议兼容库；`mirror_test` 从库可选，`binlog_test` 主库必选 |
| 其他 | 保留 | 必须提供协议/兼容性声明，不能静默按 `mysql` 处理 |

选择非 `mysql` 引擎时，控制台必须显示「实验性/未验证」，并记录到 SQL 日志的
`replica_engine` 字段。后续版本会维护兼容性矩阵和自动化测试。

## 模式

### 模式 A：主从测试模式（0.2.47）

```text
应用 -> uvdbproxy -> MySQL 主库（读 + 写，权威）
                       └── 写 SQL -> 从库/测试库（同步验证；可选读分流）
```

- 写始终双写：主库写成功后，从库支路按顺序执行同一份写 SQL。
- 读策略 `read_mode` 默认 `primary`：主库返回，从库并行比对，从库结果不返回给应用；从库失败、超时、数据不一致时按原逻辑停止从库支路，主库继续。
- `read_mode=replica`：目标库读语句走从库并直接返回；从库连接不可用/连接丢失（重试一次后）自动回退主库，不锁从库；从库 SQL 级错误按从库错误返回；从库锁定或代理关闭时所有读无条件走主库。事务内（含 `SET autocommit=0`）的 SELECT 自 0.2.47 起直接在从库当前镜像事务连接执行并返回，不再先执行主库。
- `read_mode=race`：主从同时读取，先得到成功结果的一侧返回并记录来源；失败一侧不能抢答，两侧都失败返回主库错误；从库锁定或代理关闭时不发起从库读。事务内 SELECT 自 0.2.47 起同样并发竞速：主库连接与从库当前镜像事务连接同时执行，先成功侧立即返回，另一侧完成后异步补记双端耗时；下一条命令等待两条分支都完成并归还连接后再执行。
- 读策略可随时切换：`PROXY_READ_MODE=primary|replica|race` / INI `read_mode=`，控制台设置页或 `/api/config` PUT 修改后立即生效，无需重启，且只改 `read_mode` 不会重置现有上游连接、当前库或事务。`primary` 模式下事务内读保持主库执行 + 从库事务连接串行比对；全局 `SHOW`/无表 `SELECT 1`、`SET`/DDL/写语句保持原路径。
- SQL 记录中的 `served_by` 标记客户端结果实际来源（`primary`/`replica`）；数据列表可按来源筛选，详情与 CSV 导出包含该字段。
- `GET /api/status` 返回 `read_mode` 与 `effective_read_mode`；从库锁定、代理关闭或 `binlog_test` 时 `effective_read_mode` 为 `primary`。

### 模式 D：binlog 计时模式（`mode=binlog_test`）

```text
应用 -> uvdbproxy -> Wodenbase 主库（读 + 写，唯一权威）
                       └── 只读 SELECT（专用读连接，仅计时）-> MySQL 8 从库
外部：Wodenbase ---- binlog 复制 ---> MySQL 8（不经过代理写入）
```

- 拓扑要求：`primary_engine=wodenbase`、`replica_engine=mysql`；其他组合在启动与控制台保存时拒绝。
- 代理绝不向从库发送写、DDL、事务控制、`SET`、backlog 或 outbox；从库只接收只读 SELECT 计时查询（及专用读连接自身的连接/session 设置）。
- 目标库读语句在主库与从库专用读连接并发执行，不比较结果、不产生 `inconsistent`/`row_order`/`tolerated`、不写 `read_diff`、不因差异锁定；即使 `stop_on_read_mismatch=1` 也不锁定。
- 客户端始终收到主库结果/主库错误；SQL 记录 `served_by=primary`、`read_mode=primary`、`replica_engine=mysql`，`mysql_ms` 为主库（Wodenbase）真实耗时，`replica_ms` 为从库（MySQL）真实耗时。
- `read_mode` 配置仍可保存但在此模式下被忽略，`/api/status` 的 `effective_read_mode=primary`；已有的 `read_mode=replica/race` 不会阻止切换到 `binlog_test`。
- 从库计时失败/超时/连接失败时仍返回主库结果，记录为 `success` 且 `error` 为 `从库计时失败：<原因>`（保留已观测 `replica_ms`），后续读继续尝试从库计时，不进入 skipped/积压，不锁定。
- 不读取/不在意的历史 `FailureState` 锁不会阻塞 `binlog_test` 路由，`/api/status` 报 `failed=false`；不写事务 outbox、不建立镜像从库事务。
- 事务内读（显式事务、`SET autocommit=0`）仍只在主库执行事务写入，读语句仍会在从库专用读连接上做只读计时（独立快照、不比对）。
- 代理关闭（`proxy_enabled=0`）时仅主库直连，不做从库计时。
- 后台监控（默认每 2000 ms，`binlog_monitor_interval_ms` 500..60000）：独立线程短连接检查主库连接/`SELECT 1`/binlog 位点与从库连接/`SHOW REPLICA STATUS`，解析 IO/SQL 线程、延迟 `Seconds_Behind_Source`、`Last_IO_Errno/Error`、`Last_SQL_Errno/Error`；并行 applier 时从 `performance_schema` 提取真实 worker 错误和失败 GTID。异常（连接/无通道/线程停止/错误码/延迟超过 `binlog_delay_alert_s` 默认 10s）产生告警与明确失败原因；`manual_stop` 手动停止不按失败告警。快照经 `GET /api/binlog/status` 与 `/api/status` 的 `binlog_sync`、WebSocket 推送及控制台「Binlog 同步」独立页面展示。
- 复制控制：`POST /api/binlog/start`（`START REPLICA`，清除 manual_stop）、`/stop`（`STOP REPLICA`，设置 manual_stop 不自动恢复）、`/skip_error`（GTID 模式注入空事务跳过失败 GTID，非 GTID 用 `SQL_SLAVE_SKIP_COUNTER`，无 SQL 错误/仅 IO 错误时明确拒绝）、`/ignore_same_error`（按归一化错误签名自动跳过相同错误，每扫描周期最多 1 次，连续 20 次未恢复暂停并告警；内存规则，重启清除）、`/clear_ignore`、`/fetch_primary`（只读获取主库 binlog 名称与位点）。
- 同步源设置：`binlog_source_user/password/log_file/log_pos`（`PROXY_BINLOG_*` / INI，host/port 用主库设置），`POST|PUT /api/binlog/config` 校验 user/文件名字符 `[A-Za-z0-9._-]`/位点 ≥4；密码留空沿用已存密码，`GET /api/config` 仅显示掩码；从库执行 `STOP REPLICA` + `CHANGE REPLICATION SOURCE TO ... SOURCE_AUTO_POSITION=0, GET_SOURCE_PUBLIC_KEY=1`（1064 回退 `CHANGE MASTER TO`）+ 保存 `proxy.ini` + `START REPLICA`；Wodenbase `WB_LOG_BIN=ON` 报告 `gtid_mode=ON`，从库 `gtid_mode=OFF` 时返回明确修复指引并拒绝应用。复制账号需 `REPLICATION SLAVE`（主库），从库控制账号需复制控制/`SET GTID_NEXT` 权限。
- 持久化同步日志：`<data_dir>/binlog-logs.sqlite3`（WAL/异步批量/重启保留）记录每次扫描、告警/恢复、连接失败、复制异常、控制/配置/自动跳过动作（不记录密码）；`GET /api/binlog/logs` 支持 `range/level/kind/thread/errno/q/page/page_size` 最新优先分页查询并可 `GET /api/binlog/logs/export.csv` 导出；控制台「Binlog 同步」页提供筛选、分页、详情 JSON 抽屉/复制与 CSV 导出，告警横幅可点击跳转失败日志。保留策略仅裁剪 30 天前/超过 20 万条的 info 级 monitor 扫描行，失败与控制证据不裁剪。

```ini
[proxy]
mode = binlog_test
proxy_enabled = 1
target_db = appdb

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

### 模式 B：读写分离（计划）

写走主库，读按权重在主库/从库之间负载均衡；权重 1–10，默认 1:1。
需要处理复制延迟、事务边界和读己之写。

### 模式 C：容灾模式（计划）

写走主库，读走负载均衡；主库故障时从库接管全部功能并邮件告警。
需要明确的故障判定、提升流程和 RPO/RTO。

详见 [`docs/MODES.md`](docs/MODES.md)；完整计划见 [issue #1](https://github.com/Antruly/uvdbproxy/issues/1)。

## 快速开始

依赖：CMake ≥ 3.20、C++17 编译器、libuvcpp（含 Web/DB 模块）、libmariadb/libmysqlclient。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
      -DUVCPP_ROOT=$HOME/.local/opt/libuvcpp
cmake --build build -j
```

上游主库/从库可以用环境变量或 `proxy.ini` 配置（示例见 `proxy.ini.example`）：

```bash
export PROXY_PRIMARY_HOST=127.0.0.1 PROXY_PRIMARY_PORT=3306
export PROXY_PRIMARY_USER=root PROXY_PRIMARY_PASSWORD=change-me PROXY_PRIMARY_DB=appdb
export PROXY_TARGET_DB=appdb
export PROXY_MIRROR_HOST=127.0.0.1 PROXY_MIRROR_PORT=3307
export PROXY_MIRROR_USER=root PROXY_MIRROR_PASSWORD=change-me PROXY_MIRROR_DB=appdb
export PROXY_REPLICA_ENGINE=mysql   # 0.2.47 仅 mysql 完整验收
```

首次启动会在数据目录创建配置，并要求在浏览器中完成管理员初始化：

```bash
./build/uvdbproxy --data-dir ~/.local/share/uvdbproxy
# 打开 http://127.0.0.1:3308/ 完成 setup
```

默认监听：

```text
MySQL 代理：127.0.0.1:3307
管理控制台：127.0.0.1:3308
```

只有显式配置 `--listen-host 0.0.0.0 --allow-remote`（或 `UVDBPROXY_ALLOW_REMOTE=1`）才会监听所有地址；否则拒绝启动。

## 控制台设置分组与刷新方式

- 「设置」页的配置编辑按 **通用设置 / 主库设置（权威）/ 从库设置（同步/只读计时库）**
  分组显示，字段带来源标签（default / cli / env / file），降低把主从参数写反的概率；
- 0.2.47 的运行模式下拉提供 `mirror_test` 与 `binlog_test`，主库引擎提供 `mysql` 与 `wodenbase`；读写分离/容灾尚未实现的模式不在界面中提供；
- 前端默认使用 5 秒 HTTP 轮询刷新状态与日志；可在「代理控制」页显式打开 **实时推送 (WebSocket)** 开关：
  - 浏览器连接同源 `/api/ws`（需要已登录 Cookie，跨站/未登录连接会被拒绝）；
  - 开启后服务端每秒推送 `{"type":"update","status":..., "logs":...}`，前端停止 5 秒轮询；
  - 连接断开时自动回退到 5 秒轮询并重连；关闭开关即停止 WebSocket；
  - 开关状态保存在浏览器 localStorage，默认关闭，不会自动开启。
- 设置页已暴露 TLS 模式/CA、主/从 sql_mode、`read_join_ms`、`write_timeout_ms` 等配置；密码仍只在配置文件/环境变量中维护。

## 从库异常后的恢复流程

主库正常、从库报错被锁定（`failed=true`）或对比被暂停（`mirror_enabled=false`）时，
可以在控制台「从库数据比对与重新同步」中直接处理，不需要重启代理：

1. 先修复从库进程/网络/磁盘等环境，确认从库已能连接；
2. 点击「重新比对」（`POST /api/replica/recompare`）查看差异，只读主库与从库；
3. 点击单表「重新同步」或「重新同步全部」（`POST /api/replica/resync`，`confirm=true`）：
   只读主库、只写从库，从库对应表会被 DROP 后按主库结构重建；
4. 再次「重新比对」确认结果一致（`equal=true`）；
5. 回到代理控制页：
   - 锁定状态点击「清除错误状态并继续」（`POST /api/resume`）；
   - 仅暂停状态点击「启动/继续」（`POST /api/mirror/resume`），锁定状态该接口会返回 409，避免把忽略错误和普通恢复混在一起。

判断起点（pending marker）：代理第一次无错误启动时记录一个时间点；之后出错，待执行 SQL 列表、重试追平与追平强校验都以这个时间点为起点判断。
普通重试/重启不会移动该起点；只有点击「清除错误状态并继续」才会把起点更新为当前时间，并直接忽略此前的未执行 SQL：
不修改历史 SQL 记录的状态/错误内容、不会补执行，之后新产生的未执行 SQL 才按新起点统计。
需要补执行旧 SQL 时请使用「重试积压并继续」（`POST /api/replica/retry`），两者不要混用。
待执行列表中可对某一条点击「跳过」（`POST /api/replica/skip`，body `{"id":<sql id>}`），标记后该条不再进入待执行列表、重试和追平判定，历史记录仍保留；
也可以在重试运行中跳过当前执行 SQL（失败时自动跳过继续）。
「重新同步全部」成功后会清理待处理的事务 outbox，避免旧事务在新数据上重复重放。
若只是单表重同步，其他表仍可能不一致，恢复后仍会由读取比对重新发现差异。

## 安全

- 首次启动必须设置管理员账号密码。
- MySQL 客户端连接代理必须使用代理访问账号，不能接受任意用户名/密码。
- 默认仅回环监听。
- 上游连接可选 TLS：`PROXY_PRIMARY_TLS` / `PROXY_MIRROR_TLS` 支持 `disabled`（默认）、`required`、
  `verify_ca`、`verify_identity`；`verify_*` 需配合 `PROXY_PRIMARY_TLS_CA` /
  `PROXY_MIRROR_TLS_CA` 指定 CA 文件。`verify_ca` 已用 MySQL 自签 CA 实测通过。
- 凭据只保存在服务端 `0600` 文件中，日志和控制台不回显明文。
- 详细边界见 [`SECURITY.md`](SECURITY.md)。

## 数据与日志

- 配置、管理员哈希、代理用户和差异日志默认放在 `--data-dir`。
- 0.2.47 把 SQL 差异/失败写入 `proxy-diff.jsonl`；所有经过代理的语句（含成功）写入
  `<data_dir>/sql-timing.sqlite3`（有界内存队列 + 后台线程批量事务写入，队列满时丢弃最旧记录并计数）。
- `proxy-diff.jsonl` 同时为 DML（INSERT/UPDATE/DELETE/REPLACE）记录详细 `write_trace` 行：包含主库结果（受影响行数、错误码/错误信息、耗时）、从库每一次执行尝试（首次失败与重试后的结果、是否新建连接、连接错误、受影响行数、自增值、耗时）、`mirror_retried`、最终 `outcome` 与 `client_reply`（`ok`/`error`）；命令执行或响应写出期间客户端断开时记录 `client_closed`。用于区分“主库失败”“从库 SQL 错误”“从库连接失败后重试”“假失败后客户端重试导致主库 1062”等情况；排查完成后可清理该文件。
- SQL 记录（数据列表/API/CSV/导出）新增从库尝试信息：`replica_attempts`（`0`=未执行，`1`=首次尝试，`2`=重试一次）、`replica_success_attempt`（第几次尝试成功，`0`=未成功）、`replica_first_error`（首次尝试失败原因）；JSON 另含派生 `replica_retried`。列表对发生重试的记录标注「第2次成功/失败」，详情显示「从库尝试」与「首次从库错误」；主库失败记录尝试次数为 `0`。
- UPDATE 写结果比对按两侧 OK 包 `Rows matched/Changed` 判断幂等性：主库匹配到行且变更、从库匹配同一批行但 `Changed:0`（或反向）时记为 `tolerated`（「行数差异」），不锁库；从库 `Rows matched: 0` 或缺少信息仍按不一致锁库。错误信息保留两侧 `Rows matched/Changed` 以便排查。
- 竞速读（`read_mode=race`）仍先返回先成功的一侧给客户端，但 SQL 记录会挂起等待主库、从库两条分支都结束再写入，保证 `mysql_ms` 与 `replica_ms` 都是各自真实耗时（两个分支先后完成都会补齐）；从库模式回退主库时保留 `replica_ms`，主库读出错时也记录真实 `mysql_ms`。0.2.47 起事务内竞速读同样适用（从库分支使用当前镜像事务连接）。
- SQL 记录新增 `read_mode` 字段（命令开始时的配置读策略 `primary`/`replica`/`race`，旧记录为空），详情/API/CSV/导出展示，用于排查一条读为什么由主库返回；0.2.47 起事务内与 `autocommit=0` 的读也按 `read_mode` 路由（`race` 记录带 `主库先返回`/`从库返回`，`replica` 记录 `served_by=replica`、`mysql_ms=0`），不再固定走主库。
- 控制台提供「总览」「代理控制」「数据比对」「查询与分析」「Binlog 同步」「日志与告警」「用户管理」「设置」页面，兼容旧入口 `#data`/`#analytics`（映射到查询与分析的 SQL 列表/概览子视图）与 `#logs`；对应接口为 `/api/status`、`/api/sql`、`/api/analysis`、`/api/analysis/days`、`/api/config`、`/api/binlog/*`。`binlog_test` 模式下概览/侧边栏显示 binlog 告警指示，独立「Binlog 同步」页集中提供状态卡片、启停/跳过/忽略控制、同步源配置与同步日志筛选导出。
- 控制台整体重设计（单文件嵌入、无外链资源）：共享顶部日期/范围与筛选栏的「查询与分析」工作区将 KPI、昨日 vs 今日、每日执行概览（点击日期切换全局选中日）、概览/慢 SQL/主从比对/耗时趋势/手动执行/SQL 数据列表合并在同一区域，详情与复制通过抽屉完成；数据比对页改为按表前缀自动分组的语义化树形视图（`j_*`/`s_*`/`c_*`/`t_*`/`l_*`/`e_*`/其他，支持搜索/状态筛选/展开折叠/单表内联进度/视图跳过无操作）；新增独立日志与告警页；响应式适配 1024/720，异步分析 `ready=false/refreshing/stale` 自动短间隔轮询并显示数据截至时间。
- 0.2.47 的控制台已集成视觉重设计：侧边栏折叠、亮色/暗色/跟随系统主题、实时状态与日志、SQL 明细/分析、配置编辑和从库比对/重同步；页面数据全部来自真实接口。
- 数据比对页支持按表卡片勾选、单表/全表/自定义表比对与同步、逐表内联进度、持久化状态（刷新/重启不丢）、内联查看差异行数与 SQL 预览、导出单表/全表/自定义表同步 SQL；代理关闭时主库写入会按表标记为不一致并可点详情核对；概览页卡片可点击跳转到对应模块。
- 0.2.47 起「比对/同步进度与详情」作为独立卡片显示在表列表上方（不再 sticky 悬浮遮挡表卡片）；视图（VIEW）完全跳过比对/同步/导出/重建，不执行任何 SQL，不读取或同步视图数据，状态显示为「视图跳过」。
- 数据分析页右上角「导出分析包」可导出当前时间范围的自包含 JSON（`/api/analysis/export.json`）：包含主/从基本分析汇总与 Top 慢 SQL、Wodenbase 慢 SQL 候选（按 `replica_ms`、主从差值排序）、问题状态记录（error/inconsistent/row_order/tolerated，含完整错误）、最近完整 SQL 记录、每条记录的主从耗时对比字段，以及涉及表的 MySQL/Wodenbase `SHOW CREATE TABLE` 结构与索引、两侧版本/引擎（不含密码）；带截断与总数标记，可直接发送用于分析 Wodenbase 慢 SQL 原因。
- 0.2.47 数据分析模块增强：主库/从库双视角基本 SQL 分析（可切换视角）；主从耗时比对支持百分比阈值、绝对值阈值、较快方、较慢方延时区间及类型/状态/关键字筛选，结果可批量导出 CSV（含完整比对日志 `compare_log`）；按时间（最小 1 秒，支持拖拽框选/滚轮/按钮放大缩小时间轴与双击重置）或执行 ID（1/10/50/100/500/1000 桶）聚合的耗时折线图，可按 SQL 类型/状态/延时区间筛选，点击数据点查看该桶 SQL 明细并回放只读 SQL；分析响应带缓存与基于最大记录 ID 的增量刷新，避免大表重复扫描卡死；新增手动 SQL 执行/回放分析区（独立 `manual_sql_runs` 表），默认只读、自定义写入需二次确认，回放仅允许只读 SQL，记录主库/从库耗时、监听端口进程 PID、执行前后及过程 RSS/CPU/系统内存采样与峰值增量并绘制折线图。
- 数据分析性能与稳定性增强：新增 `range=yesterday`（本地服务器时区自然日，含 CST 00:00–08:00 边界）、`GET /api/analysis/day-compare` 昨日 vs 今日对比（总数/平均/P50/P95/最大、慢 SQL ≥100ms/≥500ms/≥1s 及占比、成功等状态计数、昨日→今日绝对/百分比变化与方向、MySQL vs Wodenbase 倍率/提升）及数据分析页对比卡片；耗时区间新增 `100ms–500ms`/`500ms–1s` 细分档位（保留旧 key，新增 `ge100ms`/`ge500ms`/`ge1000ms`）；数据列表与数据分析支持 `<10ms`/`<50ms`/`<100ms`/`≥100ms`/`≥500ms`/`≥1s` 及区间快速筛选（`latency_bucket`/`min_ms`/`max_ms`/`side`，兼容 `duration`/`replica_duration`），筛选作用于统计、Top 慢 SQL、分页与导出；`/api/analysis`、`/api/analysis/day-compare`、`/api/analysis/compare`、`/api/analysis/timeseries`、`/api/sql` 改为后台单 worker + 有界快照缓存（`ready/loading/stale/refreshing/as_of/as_of_id/cache_hit`，single-flight，stale-while-revalidate，首次无快照返回 loading 骨架，不阻塞 HTTP 事件循环）；SQLite 分析使用独立只读连接与 `sqlite3_progress_handler` 超时/取消保护（默认 8s），`top_slow` 的窗口函数改为有界候选扫描（超 5000 条时 `top_slow_group_estimated=true`，详见 [`docs/ANALYTICS.md`](docs/ANALYTICS.md)）。
- 新增按天查看能力：所有时间范围接口（`/api/sql`、`/api/sql/export.csv`、`/api/analysis`、`/api/analysis/compare`、`/api/analysis/compare/export.csv`、`/api/analysis/export.json`、`/api/analysis/timeseries`、`/api/analysis/timeseries/samples`、`/api/analysis/manual/runs`）支持 `date=YYYY-MM-DD`（服务器本地自然日 `[date 00:00, 次日 00:00)`，`date` 优先于 `range`，非法日期返回 400，缓存 key 含 `date`）；新增 `GET /api/analysis/days?from=&to=`（默认最近 7 天含今天，最多 31 天，本地自然日，无数据日补 0，返回每日总量/平均/P50/P95/最大/慢 SQL ≥100ms/≥500ms/≥1s/状态计数/主从加速比与提升百分比，后台 worker + 快照缓存并提供 `ready/loading/stale/refreshing` 元数据，覆盖索引单次聚合扫描 + 有序索引流式分位，详见 [`docs/ANALYTICS.md`](docs/ANALYTICS.md)）。
- 0.2.47 数据列表与数据分析新增「按 SQL 归类」（接口 `group_sql=1`，页面默认开启；关闭为逐条明细）：按 `SqlStore::sql_fingerprint` 归一空白/注释/大小写及字符串、数值字面量，只差查询条件值的相同 SQL 合并为一类，显示同类条数并可点击展开同类明细（`/api/sql`、`/api/analysis`、`/api/analysis/compare` 均支持 `group_sql` 与 `group_key`）；慢 SQL 排行/主从比对返回每类计数与耗时差值聚合，比对 CSV 仍导出逐条明细。
- 事务写入先进入内存缓冲；COMMIT/DDL 提交前写入持久化 outbox（`tx-outbox.sqlite3`，0600/WAL），
  主库成功后标记 committed 并按顺序重放到从库；启动时自动恢复 committed 记录。
- 0.2.47 的从库同步是**尽力而为 + 告警**，不是跨库事务；outbox 重放失败会锁定从库并要求 recompare/resync。
- 0.2.47 从库连接失败（无法连接/连接丢失，MySQL 客户端错误 2003/2006/2013/2055）时会自动重建连接并重试当前语句一次：重试成功不锁库，仍失败才按原逻辑锁定并进入待执行队列；事务内语句、事务控制与批量回放不自动重试，SQL 级错误（1062/1146 等）不重试。
- 0.2.47 数据列表把原耗时筛选标注为主库耗时（`mysql_ms`），并新增从库耗时筛选（`replica_duration`，按 `replica_ms` 过滤）；待执行 SQL 列表支持双击查看详情及复制 SQL。
- 0.2.47 起镜像 `INSERT` 会把主库生成的 `AUTO_INCREMENT` 值显式写入从库 SQL，主库因失败 INSERT 消耗自增号造成的跳号不会导致主从 id 不一致；改写覆盖单行/多行 `VALUES`、无列名插入、显式 NULL/0 自增列与单行 ON DUPLICATE KEY UPDATE 插入，事务/积压/outbox 重放同样保留主库 id。`INSERT ... SELECT`、`REPLACE` 等暂不改写。
- 显式事务、`SAVEPOINT`/`ROLLBACK TO`、`SET autocommit=0` 均已支持（代理内存缓冲，COMMIT 时按顺序重放；0.2.47 起事务内读按 `read_mode` 路由，`race` 并发竞速、`replica` 直接走从库镜像事务连接、`primary` 保持主库执行后从库串行比对）。
- 预处理语句（COM_STMT_PREPARE / EXECUTE / CLOSE / RESET / SEND_LONG_DATA）提供兼容模式支持：
  代理把参数代入 SQL 走主库，并以二进制结果协议返回；SELECT 的 PREPARE 响应通过主库
  `mysql_stmt_prepare` 取得列元数据。
- 已弃用/拒绝/与代理无关的命令（COM_FIELD_LIST、COM_PROCESS_INFO/KILL、COM_REFRESH、
  COM_CREATE_DB/DROP_DB、COM_DEBUG、COM_SHUTDOWN、COM_SLEEP、COM_CONNECT/TIME/DELAYED_INSERT 等）统一返回 ERR。
- 失败恢复：`POST /api/replica/recompare` 重新比对表、`POST /api/replica/resync` 从主库重建从库表（只写从库，需 `confirm=true`，主库只读），完成后 `POST /api/resume` 恢复镜像。

## 开发

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure
```

贡献前请阅读 [`CONTRIBUTING.md`](CONTRIBUTING.md)。提交、PR、issue 使用维护者本人身份。

## 版本规则

- 第一位：大版本迭代，暂不计划。
- 第二位：正式发布 / 大功能更新。
- 第三位：小功能、修复、测试版；每次打包递增。

当前：`VERSION` = `0.2.47`。

## 发布

发布由 GitHub Actions 的 [`Release`](.github/workflows/release.yml) 工作流完成，推送
`vX.Y.Z` 标签即出包；标签必须与 `VERSION` 一致：

- `uvdbproxy-<version>-linux-x64.zip`：Ubuntu 22.04 构建，包含二进制与 `lib/` 运行库，`$ORIGIN/lib` RPATH；
- `uvdbproxy-<version>-win64.zip`：MinGW64 交叉构建，包含 `uvdbproxy.exe`、运行时 DLL 与 MariaDB 认证插件；
- 两个 zip 各带 `.zip.sha256`，连同 CHANGELOG 摘要发布到 GitHub Release。

也可以在 Actions 页面手动指定已存在的 tag 重跑；`dry_run` 只上传 artifact，不创建 Release。
工作流先做 Linux/Windows 两腿构建与打包自检，再在 `publish` job 创建或更新 Release。

```bash
git tag v0.2.47
git push origin v0.2.47
```

## 许可证

MIT，见 [`LICENSE`](LICENSE)。
