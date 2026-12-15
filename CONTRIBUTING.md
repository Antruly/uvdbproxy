# 参与 uvdbproxy

## 环境

- CMake ≥ 3.20、C++17 编译器（g++ 11+ / clang 14+）
- libuvcpp（DB + Web 模块）
- MySQL 8 客户端库（libmariadb 或 libmysqlclient）
- 测试：MySQL 8 主库 + 从库/测试库；SQLite 开发库

## 分支与提交

- 从 `master` 切分支：`feat/<短描述>`、`fix/<短描述>`、`docs/<短描述>`
- 提交信息用祈使句，说清「改了什么 + 为什么」，一次提交一件事
- 不提交 `build*/`、`data/`、日志、凭据、SQLite 运行文件
- 不使用任何工具署名；提交身份为维护者本人

## 本地门禁

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure
```

涉及代理协议、鉴权、TLS、主从隔离的改动，必须补充对应集成测试或明确说明未验证项。

## 版本

- 第三位：小功能/修复/测试构建
- 第二位：正式发布/大功能
- 第一位：大版本迭代

版本号同时更新 `VERSION`、`CMakeLists.txt`、`CHANGELOG.md`。

## 风格

- 转发 loop 只做协议和状态机；SQLite、元数据、重试、全表扫描放到独立线程/队列
- 主库 SQL 原样执行；从库支路不得阻塞或改变主库结果
- 错误用状态/返回值表达，不把上游密码写入日志
- 注释写「为什么」，不写「做了什么」
- 不宣称未经验证的能力；未完成的能力在 README 标 🚧 或 ❌
