# xunsearch2

面向内网的 HTTP 全文检索服务，基于 xapian-scws2 和 libevent2。通过 REST API 创建搜索项目、定义字段、提交文档并执行检索，使用手册和 Swagger UI 随服务提供。

## 能做什么

- 在服务端管理项目、字段和项目密码；每个项目独立定义主键与检索范围。
- 使用 id/string/numeric 字段，以及 title/body 默认值别名；分别配置全文、字段检索、分词、评分、短语匹配和排序。
- 提交单篇或批量完整文档，支持主键删除、批量删除及字段词项删除；通过 `_index` 补充检索词。
- 执行中文全文、字段、布尔和短语查询，支持有序值过滤、多字段与地理距离排序、结构化组合和可选加分。
- 返回纯文本摘要及命中范围，提供分类统计（Facets）、分组折叠（Collapse）、查询诊断与实际命中词。
- 维护项目同义词和自定义词典，查询热门搜索、输入建议、相关搜索及纠错建议。
- 在线全量重建时继续查询原有内容；重置立即清空文档；提供停机备份、校验与恢复工具。

写入返回 `202 Accepted` 表示已持久接收，未保证立即可检索。应用应保留 `sequence`，通过项目状态确认处理进度；等待期间仍可正常查询已生效内容。字段定义的任何实际变化都会清空原有文档和待处理业务写入，修改前须准备全量数据。

## 构建与启动

从 Git 源码开发构建需要 C++17、CMake 3.20+、Python 3.9+、pkg-config、libevent 2.1+、SQLite3、OpenSSL Crypto 3.0+、启用 scws2/inmemory 的 xapian-scws2，以及提供 `scws2_clone` 的 scws2。nlohmann/json 随源码提供。

```sh
cmake -S . -B build -DXAPIAN_ROOT=/usr/local/xapian2 -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
./build/xunsearch2 --data ./data --host 127.0.0.1 --port 8380
```

`XAPIAN_ROOT` 指向安装前缀；省略时从 PATH 查找 `xapian-config`。scws2 位于其他安装目录时，添加 `-DSCWS2_ROOT=/path/to/scws2`，服务和 Xapian 应使用同一套 scws2 库。默认监听 `127.0.0.1:8380`，`--help` 或 `-h` 按功能分组说明全部启动参数。普通开发构建统一使用 `build/`，直接重新编译当前代码；`build-asan/` 仅用于 ASan/UBSan 检查。更新运行中的本地样例时，先停止服务，再直接重新编译 `build/` 并启动。

服务运行后可访问：

- [使用手册](http://127.0.0.1:8380/docs/)：创建、写入、检索、字段设计、重建和排障。
- [Swagger UI](http://127.0.0.1:8380/docs/api/)：查看参数并直接调用接口。
- [OpenAPI JSON](http://127.0.0.1:8380/openapi.json)：接口规范。

文档离线可用。本地 `demo` 项目可直接查询；手册的从零示例使用 `catalog`，避免覆盖样例。默认未配置账号；启用全局管理员或项目密码的方法见[鉴权说明](docs/http-help.html#authorization)。

## 日常操作

先创建项目并定义字段，再提交文档。POST 接受一个文档对象或文档数组；PUT 文档使用 URL 指定主键，均为整篇替换。重建时由调用方重新提交完整数据集；字段配置不变可在线重建，字段变化则立即重置。

查询请求默认时限为 60 秒，可通过 `--query-timeout-ms` 调整；繁忙时按错误响应及 `Retry-After` 退避。传输中断后写入结果可能未知，应先核对业务状态再决定后续操作。

向主进程发送 SIGTERM/SIGINT 可优雅停止服务；主进程 PID 可从数据目录的 `processes.json` 读取。备份前停止服务，使用 `python3 tools/xs-backup.py --help` 查看命令，安装后工具名为 `xs-backup`。详见[停机备份与恢复](docs/http-help.html#backup)。

## 服务端架构

服务由 master、多个 HTTP worker、一个写入协调进程和按需 importer 协作运行；正常默认 4 个常驻进程。各 worker 共用 HTTP 入口，查询与变更分别执行，项目业务索引和统计索引各自保持单点写入，不同写入单元可并行。

[服务端架构](docs/http-help.html#architecture)集中说明项目目录、`db/db_a/db_re/log` 组成、字段存储与编码、导入确认、归档和重建切换、词典共享、故障恢复，以及超时后默认排空 30 秒的 worker 退役机制。

## 验证与开发

```sh
ctest --test-dir build --output-on-failure

cmake -S . -B build-asan -DXAPIAN_ROOT=/usr/local/xapian2 -DXS_SANITIZE=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build build-asan -j4
ctest --test-dir build-asan --output-on-failure

python3 tests/load_smoke.py build/xunsearch2 --concurrency 64 --requests 1200
```

测试使用临时数据。验证范围及实际边界见[验证记录](docs/validation.md)，不构成生产容量承诺；后续工作见 [TODO](TODO.md)。手册源码为 [HTTP 帮助](docs/http-help.html)，接口源码规范为 [OpenAPI](docs/openapi.json)。
