# 旧版源码调研与本机核验

调研日期：2026-11-27。只读查看外部项目，未修改其源码或数据库。

## 来源与范围

旧版：`~/Projects/xunsearch/xunsearch-dev`，HEAD `8460da3`（`update dockerfile.alpine to support linux/arm64`），调研时工作区干净。

补丁项目：`~/Projects/xapian-scws2`，HEAD `8e39d4c`（`feat: publish source releases to GitHub with version tags`），调研时工作区干净。

重点阅读了 `src/indexd.c`、`import.cc`、`searchd.cc`、`task.cc`、`conn.c`、`tpool.c`、`user.c` 的关键路径及相关头文件；同时阅读 PHP SDK 的 `XSFieldScheme.class.php`、`XSIndex.class.php`、`XSSearch.class.php`、示例配置及 `logging.cc` 的日志模型。不是对整个旧项目逐行审计，也未运行旧服务回归测试。

## 旧版执行链路

```text
PHP SDK（INI、字段编号、部分分词与索引选项）
  ├─ 二进制写协议 → xs-indexd → .rcv/.snd → xs-import → Xapian
  └─ 二进制查协议 → xs-searchd master → worker → pthread pool → Xapian
                                                        └─ 查询日志 → xs-logging
```

### 接收队列与单点写入

- `indexd.c:save_conn_request()` 将一条完整写入命令或批量命令写入接收文件，更新有效长度，再返回请求完成。
- `db_import_call()` 按库将接收文件转为发送文件，启动独立 `xs-import`；库状态记录 importer PID，同库不重复启动，其他库可并行。
- 默认队列阈值 3000；定时提交检查另有 100 条、180 秒等条件，手工 commit 可推动导入。这些是旧版默认值，不建议直接成为新项目参数。
- `import.cc` 锁住输入文件，并通过 `WritableDatabase` 写入；按数量或数据量提交，提交后更新已处理记录数，以供续跑。
- 普通 update 通过唯一词项调用 `replace_document()`，是整篇替换；add 使用 `add_document()`，不能据此保证主键唯一。
- 接收端关键路径未见 `fsync`/`fdatasync`；“请求完成”不能解释成断电后必然可恢复，也不表示查询已经可见。
- 当前代码连续导入失败后将输入保存为 `.bad.<timestamp>`，重建失败时也保留目录。头文件关于“discarding”的注释与实际实现不同，以实现为准。

保留价值：接收与索引解耦、按库顺序、批量事务、故障隔离、失败材料保留。新设计还需解决崩溃时提交与进度记录之间的窗口、请求重试幂等和失败后的顺序保障，不能仅复制文件轮转实现。

### 搜索并发与连接生命周期

- `searchd.cc:worker_zcmd_exec()` 将重操作暂停并投递线程池；网络事件处理与查询计算分离。
- `conn.c:conn_server_push_back()` 用 pipe 把连接交还事件线程。
- `task.cc` 创建请求相关 QueryParser/Enquire，缓存数据库句柄并 `reopen()`，失败时尝试重新创建句柄。某些缺库路径甚至打开 WritableDatabase 创建库；新设计应让创建归属管理/写入链路。
- `tpool.c:tpool_exec()` 使用链表排队，未见队列长度上限；超时处理调用 `pthread_cancel()`。代码本身对取消时清理和连接回交竞态有提示。
- 现有 master/worker 多进程隔离有价值，但共享内存、连接命令状态、可选共享缓存与旧协议高度耦合。

建议保留线程池与事件线程交接原则，重新设计有界队列、请求所有权、客户端断开后的清理和安全停机，不直接移植整个 conn/tpool 实现。

### 字段配置实际分布

- `XSFieldScheme::addField()` 根据配置顺序分配 value slot，body 有特殊编号；SDK 将字段名转换为编号。
- `XSIndex::update()` 决定 mixed/self 索引、位置、权重、数值编码标志，并执行部分自定义 tokenizer，发送底层 term/value/index 命令。
- `XSSearch` 负责编码字段、范围、排序、facets、collapse 等查询选项。
- 服务端主要存储项目目录和库列表，不拥有完整声明式字段模型。

因此新服务需同时承担 schema 校验、稳定 slot/prefix 分配、文档类型检查、索引生成、查询字段解析与返回字段序列化。只把 INI 放到服务端不够。

### 功能盘点

| 旧版能力 | 新版需要作出的选择 |
| --- | --- |
| 项目内多个库、联合查询、归档库 | 是否首版保留逻辑多库；归档策略是否仍有必要 |
| 全量重建 `.re` 并切换 | 保留在线查询目标；切换恢复流程重新设计 |
| 字段全文、布尔词、范围、排序、collapse、facets | 建议构成首版搜索核心；明确多值与统计精确度 |
| 同义词、用户词典、分词诊断 | 使用 scws2 新接口，区分查询变更与需重建的索引变更 |
| 拼音、纠错、相关词、热搜与建议 | 依赖日志聚合及专用索引，不能当成普通 query API 的免费附属能力 |
| SDK 自定义 tokenizer、额外 term/文本 | 是否提供有限内置 analyzer 或预分词输入；不直接执行 SDK 代码 |
| 地理排序 | 是否首版提供，独立约定坐标与距离语义 |

旧版重建完成路径先删除旧目录，再 rename 新目录，不构成可直接复用的原子代际切换方案。

## xapian-scws2 对设计的影响

根据补丁项目 README、测试源码和已安装头文件：

- TermGenerator/QueryParser 默认可直接处理中文；旧 scws 的 multi、TXT 字典与句柄配置不能原样套到 scws2。
- 同义词倍率与分词补词倍率独立；`SYNONYM_GLOBAL`、`SYNONYM_MULTIWORD` 可用于字段回退与多词目标。
- 复制的解析器等对象共享内部状态/分词上下文；不同并发任务应持有独立对象，同一分词句柄不能交给两个所有者。
- `QueryParser::clear()` 不重置全部环境；如复用对象，必须按完整请求默认值重设，避免跨项目或跨请求污染。
- `get_main_terms_begin/end()` 可用于展示/日志；实际文档命中词用 `get_matching_terms_begin()`。
- `MSet::snippet()` 使用默认词典，不继承解析器自定义词典；项目词典一致的高亮不能直接承诺由该方法完成。
- 词典和分词/位置策略改变可能需要重建；同义词查询倍率调整无需重建。
- 安装头文件明确说明 `Enquire::set_time_limit()` 仅在超时后关闭 `check_at_least`，不能强制查询终止。HTTP 超时与计算终止必须分开设计。

## 本机核验

实测工具链：xapian-scws2 `2.1.0`、libevent `2.1.12-stable`。

使用临时 C++17 程序链接 `/usr/local/xapian2`、`/usr/local/scws2` 和 Homebrew libevent：创建临时磁盘库、索引“南京市长江大桥 中文全文检索”、查询“南京大桥”，命中 1 条；验证 TermGenerator/QueryParser 的默认 scws2 上下文、两种倍率与同义词策略 API 可用，创建/释放 libevent HTTP 对象成功。

输出：`xapian=2.1.0 libevent=2.1.12-stable hits=1 http=1`。

这只证明当前本机的基本编译、链接、中文索引查询和 HTTP 对象初始化可用；未验证真实 HTTP 请求、吞吐、多线程、故障恢复或 Linux 构建，也未重跑补丁项目全部测试。

## 许可证记录

旧版 `COPYING` 声明 GPL-3.0-or-later；xapian-scws2 项目声明其补丁/脚本/测试 GPL-2.0-or-later。此处仅记录仓库中的声明。新项目许可证、版权署名及实际复用范围尚待确认，当前未移植旧代码、未创建最终 LICENSE。

## 补充核验：字段级 tokenizer（2026-11-27）

已核对旧版 PHP SDK 的 `XSTokenizer.class.php`、`XSFieldScheme.class.php`、`XSIndex.class.php`、`XSSearch.class.php` 与 `doc/guide/ini.guide.txt`、`ini.tokenizer.txt`。旧默认使用 SCWS；SDK 每字段可指定 full、none、split、xlen、xstep、scws 或自定义 XSTokenizer 类。

本地调用旧类验证：full(ABCDEF) 返回 [ABCDEF]；none 返回 []；split(-) 将 red-green-blue 拆成三个词，split(/[,-]/) 也能将 red,green-blue 拆成三个词；xlen(2) 返回 [AB,CD,EF]；xstep(2) 返回 [AB,ABCD,ABCDEF]。后两者是 strlen/substr 的字节运算，默认参数 2，范围 1～255；末段/最终前缀保留不足长度的数据。xstep 不是滑动窗口。

旧版字段自定义词列表默认使用布尔 term；non_bool 可改变评分方式。字段级查询会在 SDK 使用同一 tokenizer 重写；mixed 区会将 token 拼成文本重新走默认分词。自定义词列表不带位置，不能保证短语/NEAR。SCWS 自定义类可以向旧服务取词并设置复合等级，不能与新版 scws2 默认链路混称。

当前 xunsearch2 只有 text 的 scws2 默认分词与非 text 的整值/数值条件，字段配置不接受 tokenizer；keyword 只覆盖部分整值匹配用途，不能替代 split/xlen/xstep，也不完整等价于旧 full。用户确认字段级 tokenizer 实现留到下一步，本轮完善帮助文档，不把尚未移植的能力写成已支持。
