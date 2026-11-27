# xunsearch2

基于 xapian-scws2 和 libevent2 的内网 HTTP 全文检索服务。

当前为 `0.1.0` 开发预览：已有可运行的索引/检索闭环，尚未完成旧版全部功能迁移。

## 已确定的方向

- 后端使用 xapian-scws2；本地源码位于 `~/Projects/xapian-scws2`，安装前缀为 `/usr/local/xapian2`。
- 对外统一为 HTTP 接口，使用 libevent2，不再分别部署 indexd/searchd 两套协议服务。
- 帮助文档与接口说明随 HTTP 服务提供，支持本地浏览。
- 面向内网，鉴权保持简单，可用 Basic Authorization 区分全局管理与项目权限。
- 项目及字段配置存放于服务端，SDK 不再负责字段编号、索引布局和搜索字段管理。
- 运行中支持新增与改名字段；字段内部标识保持稳定。新增不自动回填旧文档，改变类型或删除已有字段按重建流程处理。
- 通过 REST API 管理项目、写入文档和执行检索，封装 Xapian 操作；搜索线程池纳入设计。
- 保留独立 importer，单库单点写入、多库并行。
- 保留一项目多库及联合检索。
- 不提供索引提交历史、历史版本查询或回滚；重建由调用方全量提交数据。
- 重建沿用旧版方式：开始后该库所有写入转向临时新库，检索继续读取旧库，结束并完成导入后切换。
- 默认写入持久化入队后返回 `202 Accepted`，不表示已经可检索。
- 待处理写入不阻塞检索；查询读取已提交索引，允许暂时搜不到新数据，不要求等待写入可检索。
- 无需兼容旧版；首版以尽可能完整迁移旧版功能为目标，不合理或难以实现的功能经评估后可以延缓或取消。

## 设计材料

- [旧版源码调研与本机核验](docs/legacy-review.md)
- [架构建议与待协商事项](docs/design-discussion.md)

文档中的“建议”均为讨论提案，不能作为已经确认的 API 或实现契约。后续确认结果应更新到同一份讨论文档，避免相互冲突的设计记录。

## 构建与运行

需要 C++17、CMake 3.20+、pkg-config、libevent 2.1+、SQLite3，以及启用 scws2 的 Xapian。scws2 核心需提供 `scws2_clone`（本机已验证 0.1.3），不能仅根据版本号推断接口存在。nlohmann/json 已固定版本随源码提供，正常构建无需联网。不引入 Autotools/Libtool；后续可按发行需要接入 Autoconf。

```sh
cmake -S . -B build -DXAPIAN_ROOT=/usr/local/xapian2 -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
ctest --test-dir build --output-on-failure
./build/xunsearch2 --data ./data --host 127.0.0.1 --port 8384
```

`XAPIAN_ROOT` 指向安装前缀，不是补丁源码目录；不指定时从 PATH 查找 `xapian-config`。可用 `-DSCWS2_ROOT=/path/to/scws2` 显式指定核心库安装前缀；Xapian 与本服务必须加载同一份 scws2 动态库，不能混用不一致的核心实例。配置阶段检查补丁 API 及 `scws2_clone` 的声明/链接，运行时检查默认词典加载与克隆。服务启动后访问 [本机帮助](http://127.0.0.1:8384/docs/) 和 [OpenAPI](http://127.0.0.1:8384/openapi.json)，资源内嵌在二进制中。

默认不启用鉴权，监听 IPv4 回环地址。设置 `XS_ADMIN_USER` 与 `XS_ADMIN_PASSWORD` 可启用全局 Basic；项目级权限尚未实现。`--help` 列出线程、队列容量和 importer 数量选项；SIGTERM/SIGINT 停止接收请求、排空工作线程并等待/停止 importer，未完成队列在重启后继续处理。

## 已实现范围

- 服务端项目与字段定义；字段新增、改名保持 slot/prefix 不变。当前类型为 text、keyword、integer、float、boolean，默认 stored=true，null 视为缺失，拒绝未知字段和数组。
- 一项目多库、库内唯一文档 ID；整篇 upsert、幂等 delete、读取已提交的存储字段及整批校验/事务写入。
- 中文查询、基本布尔/短语语法、字段全文查询、多库联合查询、精确/范围过滤、非文本单字段排序和分页。默认 AND，未选库时只查 default，结果包含库名与计数估计上下界。
- SQLite WAL/FULL 持久队列；每库一个独立 importer、不同库并行。Xapian 提交与内部检查点同事务，已提交队列回收；失败阻塞该库后续写入，支持状态查看与显式重试。
- 沿用旧版写入路由的同结构重建；查询一直读旧库，finish 后切换，cancel 不发布新库，旧目录使用结束后清理。
- libevent 事件线程与查询/控制线程池分离；有界排队、字节预算、503 背压、断连清理、数据目录单实例锁。
- 进程内默认分词词典仅加载一次，各查询通过 `scws2_clone` 共享只读词典，保持上下文独立；模板克隆加锁，分词不持锁。importer 全程复用 TermGenerator，并为每篇文档重置位置。

详细请求示例、限制与实现契约见 [HTTP 帮助源码](docs/http-help.html) 和 [OpenAPI](docs/openapi.json)。

## 当前限制与下一步

尚未实现类型变更/字段删除所需的待生效 schema 与跨库升级；当前接口明确拒绝这些修改。同义词、项目词典管理、高亮、facets/collapse、地理排序、拼音/热搜/建议、项目/库删除和项目级权限仍待迁移，不代表取消。

SQLite 负责配置和短队列事务，HTTP 事件线程不执行磁盘操作。当前仍有全局 SQLite 写锁，尚未做写入组提交或大规模项目公平调度。库与查询句柄暂按请求打开，无共享可变 QueryParser。查询没有进程隔离与硬计算超时；HTTP I/O 超时不能代替计算取消。尚未验证 Linux、真实断电、长时间持续负载、大库容量或文件系统故障。

## 验证

原生分词上下文测试覆盖 mmap/内存词典共享、模板释放后的克隆生命周期、并发克隆及配置隔离；HTTP 集成测试覆盖字段映射、中文索引、精确 int64、联合检索、批量原子性、并发顺序、连接复用与提前断开、过载背压、多库独立写入、崩溃后队列恢复、导入失败/重试及重建切换/取消。可用以下方式启用本项目代码的 AddressSanitizer/UndefinedBehaviorSanitizer：

```sh
cmake -S . -B build-asan -DXAPIAN_ROOT=/usr/local/xapian2 -DXS_SANITIZE=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build build-asan -j4
ctest --test-dir build-asan --output-on-failure
python3 tests/load_smoke.py build/xunsearch2 --concurrency 64 --requests 1200
```

并发冒烟的环境、请求量与结果见 [本机验证记录](docs/validation.md)，不作为生产容量承诺。
