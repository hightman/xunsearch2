# 本机验证记录

验证日期：2026-11-30。本文记录当前实现的验证范围、复现命令及实际限制；API 契约见 HTTP 手册与 OpenAPI。

## 环境与构建

- macOS arm64；AppleClang 21.0.0，C++17；CMake 3.31.10。
- xapian-scws2 2.1.0：`/usr/local/xapian2`；scws2：`/usr/local/scws2`，提供 `scws2_clone`。
- libevent 2.1.12；系统 SQLite3，所选 SDK 头文件版本为 3.54.0；nlohmann/json 3.12.0。
- 本机 CMake、clang-format 位于 `/private/tmp/xunsearch2-build-tools/bin/`；正常构建只要求工具可用，不依赖该临时目录。

```sh
cmake -S . -B build-release -DXAPIAN_ROOT=/usr/local/xapian2 -DCMAKE_BUILD_TYPE=Release
cmake --build build-release -j4
ctest --test-dir build-release --output-on-failure

cmake -S . -B build-asan -DXAPIAN_ROOT=/usr/local/xapian2 -DXS_SANITIZE=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build build-asan -j4
ctest --test-dir build-asan --output-on-failure
```

ASan/UBSan 覆盖本项目编译的代码；外部已安装库未重新插桩。当前没有使用线程竞态或泄漏检测器。

## 字段、查询与写入

- 256 字段上限、A～P 编码容量和 Q 主键命名空间；主键保留大小写，普通词项统一 Unicode 小写；最后一个字段的检索和原生编码边界。
- id/string/numeric、title/body 默认值及显式覆盖；index/index_field/index_pos/weight/sortable 独立；id/numeric 不适用属性拒绝。
- GET 精简默认值、返回只读 vno/prefix；GET→PUT 往返保持配置等价；实际字段变化同步重置并重新分配 VNO。
- default/full/none/split/xlen/xstep、码点长度、补充 terms/texts、分词与字段查询一致性；位置与评分独立。
- 中文、短语、字段及布尔查询；有序值等值/范围、缺失值、空字符串与排序；数值原始 JSON 返回与 double 比较边界。
- 整批验证后事务入队，异步返回 202；整篇 upsert、幂等 delete、并发同 ID 操作按已接受序号执行。

## 同义词维护与检索

- 全局原生词表增删改查、批量替换、联合分页和即时 TSV 导出；小写、空白规范化、单向及非递归语义。
- 普通及字段查询默认扩展，默认倍率 0.8；可关闭，倍率 0 保留召回。覆盖中文、多词源与目标、自定义 tokenizer、主键及过滤精确匹配。
- 两组件定义的删除、替换及中断重放；在线重建发布前同步最新完整词表，已删除关系不复活，发布后的排队修改作用于新在线组合。
- reset 保留已接受的同义词配置，丢弃旧文档队列；归档冻结、切换及新旧队列组合，缺失 db_a 时不提前创建空归档库。

## 项目词典与诊断

- 原生文本格式校验、上传失败保留副本；空文本安排清除叠加层，项目隔离及符号链接拒绝。
- 上传与直接修改 dict.txt 不改变在线分词；空索引、重启不隐式激活。reset 激活后查询、字段检索与导入分词一致。
- rebuild 固定开始时快照，重启后沿用；构建中再次上传留待下一次激活，cancel 保留原在线版本。
- 归档保持在线词典身份；旧读者保护退役视图的词典快照，释放后回收，无引用临时文件可清理。
- 默认词典与项目叠加层通过 scws2_clone 共享；8 线程并发克隆、模板缓存淘汰后克隆存活。
- 诊断 standard/search、中文词性/来源、UTF-8 字节与码点跨度、Unicode 小写；混用自定义字段时默认 QueryParser 仍使用在线快照。

## 搜索日志与热门搜索

- QueryParser 解析后的无字段主词规范化：空白、分隔符、引号、负条件、字段及子表达式、中文主词和同义词扩展排除。
- 只记录实际有命中的首页；纯计数、翻页、零命中、空查询、仅字段/filters 不记录，热搜与诊断不递归计数。
- 并发搜索次数聚合、同 worker 多项目轮转；IPC 批次去重、项目实例隔离、业务 reset 保留日志、优雅停机后恢复。
- 原生计数与检查点提交后、SQL 确认前的中断重放；累计不重复，队列按检查点回收。
- 逐日 30 天边界及缩短配置后的无流量清理，累计保留、本周与上周独立；UTC/local、ISO 跨年周、闰日和夏令时日历运算。
- worker 缓冲/持久入队/放弃诊断，日志 importer 失败单独展示，不影响正常业务搜索。

## 项目隔离与进程生命周期

- 每项目独立 metadata.sqlite3、队列、状态、锁；目录发现、实例身份和元数据文件身份核对。
- importer 绑定已打开的原目录，项目移除或同名重建后不复活目录、不进入替代目录；逐文档及提交前核对资格。
- 每次 importer 登记独立 writer_nonce；旧进度、发布、失败及启动失败报告不污染新运行；真实失败保留显式 retry 路径。
- 多 HTTP worker、worker/协调进程重启、协调进程退出后的 importer 失效、进程标题与 PID 注册。
- 缺失运行锁不会被读请求创建；启动恢复锁。项目内发布锁与独立回收线程避免全局发布锁和调度等待回收。

## 索引组织、调度与恢复

- 新项目直接建立可用 db；联合 db/db_a，内部日志不参与业务查询；在线 rebuild 写 db_re，发布为 db_a 与空 db，取消保留在线组合。
- 更新删除 db_a 旧主键后写 db；删除覆盖两库。直接检查原生文档数，确认没有长期墓碑或旧版本重复。
- 跨库提交先持久恢复日志，先提交存量库删除，再提交实时库与检查点；队列幂等重放。模拟删旧已提交、写新未提交时，查询返回恢复中，恢复后新记录唯一。
- 持久发布计划、物理索引身份和元数据事务切换；模拟只完成部分目录移动、队列为空的中断后继续恢复。旧视图按身份保持完整，读者释放后回收临时目录，目录同步后裁剪清理记录。
- reset/字段变化停止 importer、丢弃旧业务队列、同步发布空视图；组合原生同义词、项目元数据、dict.txt 副本及日志保留。
- 文档量、编码容量、空闲或最长等待任一触发；控制操作推动前序队列；持续提交、追加、半个 HTTP 批次及跨重启等待年龄。
- 自动归档按实时有效文档量或文件容量触发，默认 100000 篇或 256 MiB，可独立关闭；全服务一个归档 actor，其他库继续普通导入。
- 首次/连续 compact、同义词保留、重启重新应用阈值、切换前后队列重定向、旧视图查询、rebuild 互斥、无队列的预留任务恢复和 reset 中断归档。
- 子进程明确恢复终止信号默认状态；停止有超时与强制结束边界，覆盖 SIGSTOP 暂停的 importer。compact 期间独立检查父进程和项目目录存活。

## HTTP 接收与结果发送

- 首批输入字节捕获接收版本；半个请求头、Content-Length/分块正文和缓冲 pipeline 不跨 reset 改用新字段，返回 409/project_changed。
- 当前字段 revision 配合旧接收版本的内部转发仍被拒绝；其他项目 reset 不误伤当前项目，空闲 keepalive 连接可发起新请求。
- master 匿名共享时钟、每项目持久屏障；fork 可见性、提交前后边界、未提交变更及新 master 会话隔离。
- 查询结果在交给 HTTP 前通过非阻塞发布锁和异步版本复核，结果自身不长期持有快照锁。
- 连接上下文随过滤器销毁；延迟回调保护生命周期，输出链引用保留到实际排空。正常响应及 libevent 自行生成的 413 错误均刷新。
- keepalive、提前断开、慢客户端大响应的字节预算及断开后恢复；有界控制队列、503/Retry-After、查询线程隔离、全局 Basic。
- 内嵌手册、离线 Swagger UI、OpenAPI 引用及手册中的 API 深链接。

网络适配使用的过滤器与输出回调行为核对过 [libevent 2.1.12 上游实现](https://github.com/libevent/libevent/blob/release-2.1.12-stable/bufferevent_filter.c)。已交给网络的数据无法撤回，HTTP I/O 超时不表示查询计算被强制终止。

## 当前结果

Release 和 ASan/UBSan 均通过完整回归的 89 项 HTTP 集成测试及 scws_context、import_policy、fields、runtime、log_calendar 五项原生检查；CTest 总耗时分别为 292.20 秒、299.21 秒。日志聚合实现复验全部 14 项日志专项，分别为 50.68 秒、50.67 秒，覆盖默认 60 秒、配置间隔、固定等待边界、批量提前发送、多项目轮转及停机刷出。通用 HTTP 测试显式采用 1 秒聚合，另以默认配置专项验证 60 秒行为。当前测试集共 93 项 HTTP 测试。

64 并发、1200 请求（80% 中文搜索、20% 持久异步写入）的本机混合冒烟全部成功：960 个 200、240 个 202，无 503；接受的 240 次唯一主键写入全部导入，命中数上下界覆盖接受数。约 4437.7 请求/秒，P50 11.88 ms、P95 21.71 ms、最大 39.68 ms。原始结果见 [并发冒烟 JSON](load-smoke-runtime-2026-11-30.json)。

## 验证边界

本机测试不构成生产容量承诺。Linux、真实断电、磁盘满/文件系统故障、长期持续负载、大库归档收益及一致在线备份尚待目标环境验证。ASan/UBSan 的结果不替代 Release 构建的功能回归。

业务候选、拼音、纠错、相关搜索和建议等未实现项以 [TODOs](../TODO.md) 为准。
