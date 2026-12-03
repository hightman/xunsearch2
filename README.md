# xunsearch2

基于 xapian-scws2 和 libevent2 的内网 HTTP 全文检索服务。

当前版本为 `0.1.0`，支持项目管理、异步写入、全文检索和在线重建。

## 已确定的方向

- 后端使用 xapian-scws2；本地源码位于 `~/Projects/xapian-scws2`，安装前缀为 `/usr/local/xapian2`。
- 对外统一为 HTTP 接口，使用 libevent2；master 管进程生命周期，多个 HTTP worker 共用监听端口，独立协调进程负责变更与 importer 调度。
- 帮助文档与接口说明随 HTTP 服务提供，支持本地浏览。
- 面向内网，鉴权保持简单，可用 Basic Authorization 区分全局管理与项目权限。
- 项目及字段配置存放于服务端，SDK 不再负责字段编号、索引布局和搜索字段管理。
- 配置、库状态与进度等现有元数据暂时继续保留 SQLite；文档队列格式单独评估，不整体迁移存储。
- PUT 完整维护项目字段；相同定义幂等保留数据，任何实际字段变化立即重置业务数据和队列。支持独立 reset 与项目删除；在线 rebuild 保留旧库查询。
- 通过 REST API 管理项目、写入文档和执行检索，封装 Xapian 操作；搜索线程池纳入设计。
- 保留独立 importer，单库单点写入、多库并行。
- 项目对外是一个检索整体，内部保留多库及联合检索，不提供外部选库接口。
- 不提供索引提交历史、历史版本查询或回滚；重建由调用方全量提交数据。
- 在线重建：开始后该项目所有写入转向临时新库，检索继续读取旧库，结束并完成导入后切换。
- 默认写入持久化入队后返回 `202 Accepted`，不表示已经可检索。
- 待处理写入不阻塞检索；查询读取已提交索引，允许暂时搜不到新数据，不要求等待写入可检索。
- 通过 HTTP 管理项目、字段、文档及检索，复杂的 Xapian 操作和内部索引维护由服务端完成。

## 设计材料

- [旧版源码调研与本机核验](docs/legacy-review.md)
- [架构建议与待协商事项](docs/design-discussion.md)

文档中的“建议”均为讨论提案，不能作为已经确认的 API 或实现契约。后续确认结果应更新到同一份讨论文档，避免相互冲突的设计记录。

## 构建与运行

需要 C++17、CMake 3.20+、pkg-config、libevent 2.1+、SQLite3、OpenSSL Crypto 3.0+，以及启用 scws2 及 inmemory 后端的 Xapian。scws2 核心需提供 `scws2_clone`（本机已验证 0.1.3），不能仅根据版本号推断接口存在。nlohmann/json 已固定版本随源码提供，正常构建无需联网。不引入 Autotools/Libtool；后续可按发行需要接入 Autoconf。

```sh
cmake -S . -B build -DXAPIAN_ROOT=/usr/local/xapian2 -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
ctest --test-dir build --output-on-failure
./build/xunsearch2 --data ./data --host 127.0.0.1 --port 8380
```

`XAPIAN_ROOT` 指向安装前缀，不是补丁源码目录；不指定时从 PATH 查找 `xapian-config`。可用 `-DSCWS2_ROOT=/path/to/scws2` 显式指定核心库安装前缀；Xapian 与本服务必须加载同一份 scws2 动态库，不能混用不一致的核心实例。配置阶段检查补丁 API 及 `scws2_clone` 的声明/链接，运行时检查默认词典加载与克隆。服务启动后访问 [本机帮助](http://127.0.0.1:8380/docs/) 、[Swagger UI 调试台](http://127.0.0.1:8380/docs/api/) 和 [OpenAPI](http://127.0.0.1:8380/openapi.json)，资源内嵌在二进制中。当前本地 demo 使用 `data`。

默认监听 `127.0.0.1:8380`。默认启动 2 个 HTTP worker，每个 worker 为 4 查询线程、2 IPC 转发线程；协调进程有 1 个串行写线程，最多同时运行 4 个 importer。可用 `--workers` 等参数调整。默认不启用鉴权。设置 `XS_ADMIN_USER` 与 `XS_ADMIN_PASSWORD` 可启用全局 Basic；通过项目 PUT 的 `password` 设置项目 Basic，用户名固定为项目名，允许完整管理本项目；详见[鉴权说明](docs/http-help.html#authorization)。`--help` 列出线程、队列容量和 importer 数量选项；SIGTERM/SIGINT 先排空 HTTP worker，再停止协调进程/importer，未完成队列在重启后继续处理。master 自动补充退出的 worker/协调进程，替换启动失败时退避重试并保留健康进程；worker 与协调进程监测父进程退出，防止 master 异常退出后继续驻留。

进程标题按职责显示为 `xunsearch2: master 127.0.0.1:8380`、`xunsearch2: write coordinator`、`xunsearch2: http worker 1` 和 `xunsearch2: importer 项目名/内部库名`。worker 编号在重启替换后保持不变；协调进程约每 1 秒检查待写队列，importer 按文档数/容量/空闲/最长等待任一条件启动、批量处理后退出。默认 1000 篇文档操作、1 MiB、空闲 1 秒或最长等待 5 秒；可通过 --import-documents/--import-bytes/--import-idle-ms/--import-max-wait-ms 调整，控制操作推动前序队列。可用 `ps -axww -o pid,ppid,command` 查看完整标题。

## 已实现范围

- 服务端字段模型：id/string/numeric，title/body 为可显式覆盖的 string 默认值别名；最多 256 字段（含主键），创建或重置后按数组顺序分配 vno。普通字段使用 1～2 字节 A～P 前缀，业务主键使用 Q 前缀。index/index_field 两个布尔开关，与 tokenizer、index_pos、weight、sortable 独立，禁止业务字段以 `_` 开头。所有非 null 原值保存返回，没有 stored 配置。
- 内部多库、项目内唯一的字符串主键（1～180 UTF-8 字节，无控制字符）；首字段必须 type=id，业务名称任意。POST /documents 接受包含业务主键的单个对象或数组，PUT 正文主键可省略，提供时必须与 URL 一致。整篇 upsert、幂等 delete、读取已提交的存储字段及整批校验/事务写入。
- 全局同义词增删改查、批量维护、分页及 TSV 导出；普通与字段检索默认扩展，倍率 0.8，可关闭或调整。原生 db/db_a 词表为唯一持久源，reset 保留已接受的配置命令，在线重建同步最新完整词表。
- default/full/none/split(...)/xlen(...)/xstep(...) 字段分词、码点长度；`_index.terms/texts` 补充索引，texts 按字段 tokenizer 处理。中文布尔/位置查询、字段查询、词项过滤、有序值等值/范围过滤、单字段排序和分页。默认 AND，自动联合项目有效索引并排除内部日志，结果提供计数估计上下界，不暴露库名。
- 每个项目目录自包含配置、状态和队列，目录发现与实例身份隔离防止旧 importer 影响同名新项目；SQLite WAL/FULL 持久队列；SQLite 写事务集中在协调进程，HTTP worker 与 importer 只读元数据。每库一个独立 importer、不同库并行；Xapian 提交与内部检查点同事务，importer 报告提交进度后由协调进程回收队列。失败阻塞该库后续写入，支持状态查看与显式重试。
- 自动归档按实时库有效文档量或文件容量触发，默认 100000 篇或 256 MiB；最多一个 compact actor，计入 importer 上限。归档期间继续接收队列和查询旧视图，切换后按原顺序导入新实时库，支持失败重试与重启恢复。使用 --archive-documents/--archive-bytes 配置，0 关闭对应条件。
- 平级 db/db_a/db_re：新项目建立 db，同结构在线重建写入 db_re，查询继续使用旧组合；finish 发布 db_a 与空 db，cancel 保留在线数据。直接删除归档旧 ID，跨库提交日志和持久发布计划支持中断恢复，旧读者释放后回收临时目录。
- 多个 HTTP worker 各有 libevent 事件循环与查询/IPC 转发线程池。变更经 Unix socket 交给协调进程，持久化确认后由原 worker 返回 202；网络事件线程不等待 IPC。支持有界排队、字节预算、503 背压、断连清理与单实例锁。
- 查询请求时限默认 60 秒，协作取消等待默认 5 秒；失控时平滑替补 HTTP worker，旧进程默认排空 30 秒后由 master 强制回收。支持启动参数调节及 SIGUSR1 手动退役，详见[超时与退役](docs/http-help.html#query-deadlines)。
- 首批 HTTP 输入字节记录版本边界，跨 reset 的半包、排队请求返回 409；查询结果发送前复核版本，避免旧字段结果在重置后继续排队发送。其他项目及空闲 keepalive 连接不受影响。
- 项目内发布锁与跨进程索引读者锁保护重建回收，一个项目切换不锁住其他项目查询；查询进程退出自动释放读锁；运行目录的 `processes.json` 与响应头 `X-Xunsearch-Worker` 提供进程诊断。
- 文档批量主键删除和字段词项删除，有序异步执行，覆盖实时/存量索引与在线重建目标。
- 字符串或有界结构化查询、子查询倍率及可选加分、原生评分方案与百分比/权重截断；查询默认 AND/OR、多字段排序及相关度优先；可选查询诊断、实际命中词和匹配百分比，诊断中的字段前缀恢复业务名称。
- sortable 字段分类统计：默认有预算、可显式全量精确；统计在折叠和分页前进行，限制分类数量及内存。
- 按 sortable 字段折叠联合检索结果，支持每组保留数量、排序分页与折叠前后命中估算。
- 业务候选异步补充、全拼/首字母/模糊音、英文拼写纠错，以及 `/suggest`、`/related`、`/correct`；候选首次及重置/重建后完整刷新，日常默认半小时增量和每日校准。
- 搜索日志自动净化、首页有命中采集、异步聚合与累计/逐日/每周热搜；逐日默认保留 30 天，纯计数不计次；日志默认聚合 60 秒，可用 `--log-flush-seconds` 配置；worker 日志诊断与持久批次重放。
- 可选纯文本摘要及 UTF-8 字节/Unicode 码点命中范围，支持字段分词器、在线词典及同义词，由调用方渲染。
- 停机一致备份/验证/恢复工具：`python3 tools/xs-backup.py --help`；安装后为 `xs-backup`。包含全部项目、队列及索引，详见[备份手册](docs/http-help.html#backup)。
- 项目词典待生效副本管理、reset/rebuild 快照激活与在线分词诊断；详见 [词典手册](docs/http-help.html#dictionary)。
- 进程内默认分词词典仅加载一次，各查询通过 `scws2_clone` 共享只读词典，保持上下文独立；模板克隆加锁，分词不持锁。importer 全程复用 TermGenerator，并为每篇文档重置位置。

[使用手册](http://127.0.0.1:8380/docs/) 按目录说明项目与内部数据库、字段设计、类型和属性、分词器差异、完整操作步骤、重建、服务架构及排障；各 API 链接直接定位 Swagger UI 对应接口。源码见 [HTTP 帮助](docs/http-help.html) 和 [OpenAPI](docs/openapi.json)。

## 当前限制与下一步

完整待办统一维护在 [TODOs 总清单](TODO.md)，包括搜索辅助能力、检索增强、管理与稳定性工作，以及已实现的 `db + db_a` 自动归档及其后续容量验证。按 TODO 的依赖顺序分批落实。

字段变化通过同步重置生效，调用方重新提交全量数据。正则/任意自定义 tokenizer、写请求幂等与更多稳定性验证等工作仍在 TODO 中；已支持 facets、collapse、多字段排序和搜索辅助能力。

SQLite 负责配置和短队列事务，HTTP 事件线程不执行磁盘操作。当前由协调进程单线程执行 SQLite 变更，尚未给独立 HTTP 请求做组提交，也未完成大规模项目公平调度。Unix socket 采用长度分帧、请求 ID 和每个转发线程的持久连接；网络事件线程不等待，转发线程在非阻塞 socket 上通过 poll 等待结果。传输中断/超时后的写入结果可能未知，不自动重放，尚无持久请求幂等键。坏项目元数据不可读时保留协调进程已知的队列占用，其他项目继续使用剩余预算；重启后未知且不可读的占用会保守拒绝新的持久入队请求，修复或移除项目后恢复。库与查询句柄暂按请求打开，无共享可变 QueryParser。查询按 HTTP worker 进程隔离，一个 worker 崩溃会使其连接失败，其余 worker 继续服务；尚无每查询独立进程或计算硬超时，HTTP I/O 超时不能代替计算取消。尚未验证 Linux、真实断电、长时间持续负载、大库容量或文件系统故障。

## 验证

原生分词上下文测试覆盖 mmap/内存词典共享、模板释放后的克隆生命周期、并发克隆及配置隔离；HTTP 集成测试覆盖字段映射、中文索引、数值原值与 double 比较边界、联合检索、批量原子性、并发顺序、连接复用与提前断开、过载背压、多项目独立写入、崩溃后队列恢复、导入失败/重试及重建切换/取消。可用以下方式启用本项目代码的 AddressSanitizer/UndefinedBehaviorSanitizer：

```sh
cmake -S . -B build-asan -DXAPIAN_ROOT=/usr/local/xapian2 -DXS_SANITIZE=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build build-asan -j4
ctest --test-dir build-asan --output-on-failure
python3 tests/load_smoke.py build/xunsearch2 --concurrency 64 --requests 1200
```

SQLite 保留为当前持久队列实现，顺序由协调进程定义；是否改为追加日志仍待根据真实负载决定。可用 `cmake --build build-release --target storage_bench` 构建独立队列事务微基准；它不代表 HTTP 吞吐，也不表示已实现独立请求组提交。

并发冒烟的环境、请求量与结果见 [本机验证记录](docs/validation.md)，不作为生产容量承诺。
