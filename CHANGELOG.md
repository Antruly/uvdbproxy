# 更新日志

## 0.1.0 — 开发中（未发布）

已实现的基础：

- 首次启动管理员初始化 `/setup`、管理员哈希、代理访问账号
- 控制台登录会话与未授权请求拦截
- MySQL 客户端 `mysql_native_password` 鉴权（错误账号 1045）
- 默认只监听 `127.0.0.1`；非回环需显式 `allow_remote`
- 仅接受 `mode=mirror_test`；模式 B/C 启动时明确拒绝
- 主库 `mysql`、从库引擎显式选择：`mysql` 已验收，`mariadb`/`wodenbase` 标记实验性
- 主库读写、从库写同步；从库不一致/失败时停止从库支路，主库继续
- 非敏感配置查询和 `proxy.ini` 配置写入（需重启）
- JSONL 差异日志和基础控制台（旧界面）
- SQLite 语句记录（`<data_dir>/sql-timing.sqlite3`，有界队列 + 后台批量写入）
- 控制台数据接口 `/api/sql`、`/api/analysis`、`/api/sql/export.csv`（需管理员会话）
- 控制台标签页：概览、数据列表、数据分析、设置（配置编辑，需重启生效）

尚未实现，计划在 0.1.x 后续完成：

- 新前端（视觉重设计、亮暗自动主题）
- 从库同步独立 worker/有界队列（目前主库响应可能等待从库）
- 上游 TLS 选项
- 模式 B 读写分离、模式 C 容灾
- 从库引擎兼容性矩阵（MariaDB/Wodenbase）
- 持久化 outbox 和全表重同步
