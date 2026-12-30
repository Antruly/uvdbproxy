# SQL 数据分析、昨日对比与后台缓存

本文件说明 0.2.45 之后新增的时间范围、昨日/今日对比、细粒度延时桶、快速延时筛选，以及后台分析 worker 与缓存语义。

## 1. 时间范围

公共时间范围参数支持：`today`、`yesterday`、`24h`、`7d`、`30d`、`365d`、`all`（默认 `today`）。

- `today` / `yesterday` 使用**服务器本地时区**自然日：`sql_records.ts` 存 UTC ISO 字符串，查询时用本地 00:00:00 / 次日 00:00:00 换算成 UTC 的 `ts >= ? AND ts < ?`（左闭右开）。例如 CST/UTC+8 主机本地 00:00–08:00 的记录 UTC 日期是前一天，仍归入本地当天。
- `24h` / `7d` / `30d` / `365d` 保持滚动窗口下界语义；`all` 不加时间条件。
- 所有相关接口均支持 `range=yesterday`：`/api/sql`、`/api/sql/export.csv`、`/api/analysis`、`/api/analysis/compare`、`/api/analysis/compare/export.csv`、`/api/analysis/export.json`、`/api/analysis/timeseries`、`/api/analysis/timeseries/samples`、`/api/analysis/manual/runs`。
- 列表类接口默认范围仍为 `today`。

## 2. 延时统计与筛选

### 分桶

`/api/analysis` 主库与 `replica` 分块的 `duration_buckets` 同时包含：

- 细分档位：`lt100ms`、`ms100_500ms`、`ms500_1s`、`s1_5`、`s5_10`、`gte10s`
- 兼容旧客户端的合并档位：`ms100_1s`（= `ms100_500ms` + `ms500_1s`），其余旧键不变
- 汇总计数：`ge100ms`、`ge500ms`、`ge1000ms`

六个细档位相加恒等于该侧 `total`。`/api/analysis/export.json` 的 `summary` 与 `analysis` 同样输出这些键。

### 筛选参数

`/api/sql`、`/api/sql/export.csv`、`/api/analysis`、`/api/analysis/export.json`、`/api/analysis/compare` 及其 CSV 导出支持：

- `latency_bucket`：`lt100ms`、`ms100_500`、`ms500_1s`、`ge100ms`、`ge500ms`、`ge1000ms`（兼容别名 `lt100`、`100-500ms`、`500ms-1s`、`ge1s`、`>=1s` 等）。
- `min_ms` / `max_ms`：显式闭区间（单位 ms，`0` 表示不设限），可与 `latency_bucket` 叠加取交集。
- `side` / `latency_side`：`primary`（默认，按 `mysql_ms`）或 `replica`（按 `replica_ms`）。
- 原有 `duration`（`lt1`、`1`..`10` 秒档）与 `replica_duration` 保持兼容；它们同样接受新的桶名。

筛选同时作用于统计计数/分桶/分位、`top_slow`、`/api/sql` 分页与 `COUNT`、以及分析包/CSV 导出。`group_sql`、`group_key`、`per_sql_limit` 与筛选组合继续生效。`/api/analysis?side=replica&latency_bucket=ge500ms` 会先用 `replica_ms >= 500` 过滤行集，再在该行集上统计主/从信息与 Top 慢 SQL。

## 3. 昨日 vs 今日对比

`GET /api/analysis/day-compare`（需管理员会话）：

- 默认：本地今天 vs 本地昨天。
- 参数：`date=YYYY-MM-DD` 指定目标自然日（对比前一天）；`base=yesterday`（默认）或 `base=YYYY-MM-DD` 指定基准日；日期无效或区间无数据时返回 200 与全 0 数值，不返回错误。
- 返回结构（节选）：

```json
{
  "ok": true,
  "target_date": "2026-12-30",
  "baseline_date": "2026-12-29",
  "today": {
    "date": "2026-12-30", "label": "今天",
    "window": {"start": "2026-12-29T16:00:00", "end": "2026-12-30T16:00:00"},
    "primary": {
      "total": 0, "sum_ms": 0, "avg_ms": 0.0,
      "p50_ms": 0, "p95_ms": 0, "max_ms": 0,
      "success": 0, "success_pct": 0.0,
      "slow": {"ge100ms": 0, "ge500ms": 0, "ge1000ms": 0},
      "slow_pct": {"ge100ms": 0.0, "ge500ms": 0.0, "ge1000ms": 0.0},
      "slow_ge100ms": 0, "slow_ge500ms": 0, "slow_ge1000ms": 0,
      "slow_pct_ge100ms": 0.0, "slow_pct_ge500ms": 0.0,
      "slow_pct_ge1000ms": 0.0,
      "status_counts": {"success": 0, "inconsistent": 0, "row_order": 0,
                        "error": 0, "skipped": 0, "tolerated": 0}
    },
    "replica": { "...same shape..." }
  },
  "yesterday": { "...same shape..." },
  "delta": {
    "from": "yesterday", "to": "today",
    "primary": {
      "avg_ms": {"yesterday": 0.0, "today": 0.0, "abs": 0.0,
                 "delta_abs": 0.0, "pct": 0.0, "delta_pct": 0.0,
                 "baseline_zero": true, "direction": "same",
                 "faster": false},
      "total": {"yesterday": 0, "today": 0, "abs": 0, "delta_abs": 0,
                "pct": 0.0, "delta_pct": 0.0, "baseline_zero": true,
                "direction": "same"},
      "p50_ms": {}, "p95_ms": {}, "max_ms": {},
      "slow_ge100ms": {}, "slow_ge500ms": {}, "slow_ge1000ms": {},
      "success": {}
    },
    "replica": { "...same shape..." }
  },
  "replica_vs_primary": {
    "today": {
      "available": true,
      "primary_avg_ms": 0.0, "replica_avg_ms": 0.0,
      "avg_speedup": 0.0, "avg_improvement_pct": 0.0,
      "avg_ms": {"primary": 0.0, "replica": 0.0, "diff_ms": 0.0,
                 "speedup": 0.0, "improvement_pct": 0.0},
      "p95_ms": {"primary": 0, "replica": 0, "diff_ms": 0,
                 "speedup": 0.0, "improvement_pct": 0.0}
    },
    "yesterday": { "...same shape..." },
    "delta": {"today_improvement_pct": 0.0,
              "yesterday_improvement_pct": 0.0,
              "avg_ms_improvement_pct_change": 0.0,
              "today_speedup": 0.0, "yesterday_speedup": 0.0,
              "avg_ms_speedup_change": 0.0}
  },
  "ready": true, "loading": false, "stale": false, "refreshing": false,
  "as_of": "...", "as_of_id": 0, "age_ms": 0, "cache_hit": false
}
```

语义：

- 耗时类 `delta.*.abs/pct` = 今日 − 昨日；`direction` 明确为 `faster`（今日更快）/`slower`/`same`；`faster` 布尔仅耗时项提供。基准为 0 时 `pct` 返回 0 并标记 `baseline_zero=true`，不除零。
- 慢 SQL 计数 `delta` 同样按昨日→今日给出绝对变化、百分比与 `increase/decrease/same`；慢查询占比在每日 `slow_pct` 中给出。
- `replica_vs_primary` 中 `improvement_pct = (MySQL 平均 − Wodenbase/从库平均) / MySQL 平均 × 100`，正数表示 Wodenbase/从库更快；`speedup = MySQL 平均 / 从库平均`（>1 表示从库更快）。`delta` 给出两日提升/倍率的变化。

## 4. 后台分析 worker、快照与超时

- dashboard HTTP/libuv 事件循环线程**不再同步执行** `/api/analysis`、`/api/analysis/day-compare`、`/api/analysis/compare`、`/api/analysis/timeseries`、`/api/sql` 的重型 SQLite 查询；它们提交给 dashboard 的单后台 worker 线程执行。
- 相同查询 key 并发请求合并（single-flight），队列在途任务上限 32；快照缓存最多 64 项且总字节预算约 32 MiB，超限按最旧构建时间淘汰。
- 快照采用 stale-while-revalidate：
  - 响应包含 `ready`、`loading`、`stale`、`refreshing`、`as_of`、`as_of_id`、`age_ms`、`refresh_interval_ms`、`cache_hit`（compare 保留既有 `cache_hit` 字段并补充其余元数据）。
  - 默认刷新周期 5000 ms（环境变量 `UVDBPROXY_ANALYSIS_REFRESH_MS` 可覆盖，200..60000）；有快照时立即返回；过期或检测到代理 writer 写入了更大的记录 ID（`SqlStore::written_max_id()`）时返回旧快照并后台刷新；`refresh=1` 可手动触发后台刷新，前端在 `refreshing=true`/`ready=false` 时自动轮询。
  - 首次无快照时最多等待 `UVDBPROXY_ANALYSIS_COLD_WAIT_MS`（默认 80 ms；worker 正忙时不等待）以兼容小库/测试快速返回；超时则返回 `ready=false, loading=true` 的空骨架（HTTP 200），UI 自动重试，绝不阻塞事件循环等待重型扫描。
  - 后台任务失败时保留旧快照并带 `last_error`（冷启动失败返回 500 JSON）；超时/取消不会破坏旧快照。
- SQLite 保护：
  - 分析使用独立只读连接（`analysis_db_` + `analysis_mu_`），不与 `/api/sql` 列表读连接（`read_db_` + `read_mu_`）互相阻塞；所有连接 `SQLITE_OPEN_FULLMUTEX`。
  - 分析/对比/导出/列表/时序查询设置 `sqlite3_progress_handler` 超时保护（默认 8000 ms，`UVDBPROXY_ANALYSIS_TIMEOUT_MS` 可在 10..120000 调整）；超时返回明确 `... timed out ...` 错误并中断查询。
  - 关闭时 `Dashboard::shutdown()` 停止并 join worker、请求取消在途分析，随后 `SqlStore::close()` 再关闭连接，避免析构后访问。
- 慢日志：超过 500 ms 的分析任务输出 `[dashboard-analytics] slow job=... range=... elapsed_ms=... as_of_id=... ok=...`；SQLite 内部分析超过 500 ms 输出 `[sql-analysis] slow query ...`，不包含 SQL 文本或用户查询内容。

## 5. 查询优化与已知限制

- `analyze_locked()` 的总量/状态/类型/表数量/细档位/总和/最大值在一次覆盖索引扫描完成；`p50/p95` 仍为 nearest-rank 精确值（基于 `mysql_ms`/`replica_ms` 有序覆盖索引）。
- `top_slow` 在 `group_sql=1` 或 `per_sql_limit>0` 时不再对全量匹配行执行 `ROW_NUMBER()/PARTITION` 窗口函数 + `uvdb_sql_fingerprint(sql)`，而是按耗时有序索引扫描最多 5000 条最慢候选行，在 C++ 中按模板聚合。
  - 小/中结果集扫描完整，`group_count/min/max/avg` 精确；当日匹配行超过 5000 且同一模板大量重复时，聚合覆盖最慢的 5000 条候选前缀，响应中 `top_slow_group_estimated` / `replica.top_slow_group_estimated` 为 `true`（兼容字段保留）。
- 未引入持久化 rollup 表：首次构建快照仍需在后台扫描所选范围（1M 行合成库实测约 1.2 s，800k 今日 + 200k 昨日）；后续请求命中快照为毫秒级；持续写入由刷新周期/`written_max_id` 触发后台刷新。
- `/api/analysis/timeseries/samples`、CSV/分析包导出仍为同步查询（带 8 s 进度超时与结果上限），但已从分析/折线图主路径移出；导出受 `limit`/`top` 上限约束。
- 快照是最终一致的：最新写入在刷新周期/下次请求触发刷新完成前可能不可见，响应中的 `stale/refreshing/as_of/as_of_id` 明确标记；需要立即看到最新数据可传 `refresh=1` 并轮询至 `refreshing=false`。
