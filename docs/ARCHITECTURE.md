# 架构

```text
┌──────────────────────────────────────────────┐
│ Web 控制台（静态页面 + JSON API）            │
│  setup / login / config / status / SQL 分析  │
└───────────────┬──────────────────────────────┘
                │
┌───────────────▼──────────────────────────────┐
│ uvdbproxy core                               │
│  - config store（0600）                      │
│  - auth（admin + proxy users）               │
│  - router（模式 A/B/C）                      │
│  - primary pool（权威）                      │
│  - replica pool（镜像）                      │
│  - comparator / status classifier            │
│  - bounded mirror queue + worker             │
│  - SQL timing queue + SQLite writer          │
└───────┬───────────────────────┬──────────────┘
        │                       │
   MySQL 主库               MySQL 协议从库/测试库（引擎可选）
```

## 不变量

1. 主库是唯一权威；应用拿到的结果来自主库。
2. 主库 SQL 原样执行；从库支路不能改变主库结果。
3. 从库不能阻塞主库；从库异常只降级从库支路。
4. 转发 loop 不做 SQLite、元数据查询、重试、全表扫描。
5. 凭据只存服务端 `0600` 文件，日志不回显。
6. 默认只监听 `127.0.0.1`。

## 0.2.45 组件

- MySQL 协议前端：握手、认证、COM_QUERY、结果集、OK/ERR、ping、quit、init db
- 主库连接池：读写权威
- 从库镜像队列：写 SQL 顺序执行、超时、错误隔离
- 结果对比：内容、行数、排序差异、affected_rows
- 读策略：`read_mode=primary|replica|race`（主库读/从库读/主从竞速；锁定或代理关闭时强制主库）
- 配置存储：管理员哈希、代理用户、主库/从库、监听、模式、读策略
- 控制台：初始化、登录、总览/代理控制、数据比对树形视图、查询与分析（日期/范围联动）、Binlog 同步、日志与告警、用户、设置四组
- SQL 计时：有界队列、独立 worker、批量 SQLite（含 `served_by` 返回来源字段）
- 分析查询：dashboard 独立后台单 worker + 有界快照缓存（stale-while-revalidate / single-flight），分析只读连接与列表读连接分离，SQLite 进度超时/取消保护；支持本地自然日 `date=YYYY-MM-DD` 与 `/api/analysis/days` 每日概览（覆盖索引单次聚合 + 有序索引流式分位）；详见 [`docs/ANALYTICS.md`](ANALYTICS.md)
