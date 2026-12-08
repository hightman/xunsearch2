# xunsearch2

面向内网的 HTTP 全文检索服务，基于 xapian-scws2 和 libevent2。通过 REST API 创建搜索项目、定义字段、提交文档并执行检索，使用手册和 Swagger UI 随服务提供。

## 能做什么

- 在服务端管理项目、字段和项目密码；每个项目独立定义主键与检索范围。
- 使用 id/string/numeric 字段，以及 title/body 默认值别名；分别配置全文、字段检索、分词、评分、短语匹配和排序。
- 提交单篇或批量完整文档，支持主键删除、批量删除及字段词项删除；通过 `_index` 补充检索词。
- 执行中文全文、字段、布尔和短语查询，支持有序值过滤、多字段与地理距离排序、结构化组合和可选加分。
- 命中结果提供 rank、weight、percent 和原始 fields，业务主键按项目声明名称包含在 fields 中。
- 返回纯文本摘要及命中范围，提供分类统计（Facets）、分组折叠（Collapse）、查询诊断与实际命中词。
- 维护项目同义词和自定义词典，查询热门搜索、输入建议、相关搜索及纠错建议。
- 在线全量重建时继续查询原有内容；重置立即清空文档；提供停机备份、校验与恢复工具。

写入返回 `202 Accepted` 表示已持久接收，未保证立即可检索。应用应保留 `sequence`，通过项目状态确认处理进度；等待期间仍可正常查询已生效内容。字段定义的任何实际变化都会清空原有文档和待处理业务写入，修改前须准备全量数据。

## 构建与安装

编译需要 C++17 编译器、POSIX make、pkg-config、libevent 2.1+、SQLite3 3.24+、OpenSSL Crypto 3.0+、启用 scws2/inmemory 的 xapian-scws2，以及提供 `scws2_clone` 的 scws2。nlohmann/json 随源码提供。

从 Git 取出的源码先执行准备脚本，额外需要 Autoconf 2.69+、Automake 1.16+、Libtool 2.4+ 和 Python 3.9+。脚本补齐 configure、Makefile.in、Libtool/Automake 支持文件，以及内嵌文档、Swagger 和拼音查找表；不下载依赖。

```sh
./bootstrap
mkdir -p build
cd build
../configure --enable-maintainer-mode --with-xapian=/usr/local/xapian2
make -j4
cd ..
./build/xunsearch2 --data ./data --host 127.0.0.1 --port 8380
```

普通开发统一使用 `build/`，原地重新编译；更新运行中的样例前先停止服务。`--enable-maintainer-mode` 使文档、词表和转换代码变化后自动重新生成资源；缺省关闭，供发布包普通编译使用。

**release 源码包已包含全部准备产物**，解压后直接执行以下命令，不需要 Autoconf、Automake、Libtool 的开发工具或 Python 生成脚本：

```sh
./configure --prefix=/usr/local --with-xapian=/usr/local/xapian2
make -j4
make install
```

`--with-xapian=DIR` 指向安装前缀，省略时从 PATH 查找 `xapian-config`，也可设置 `XAPIAN_CONFIG`。所选库必须是实际启用了 scws2 的 xapian-scws2，普通 Xapian 不可用。configure 从其编译/链接参数及实际 scws2 库目录查找配套头文件，不依赖目录名称，也支持两者共用安装前缀；缺失头文件、必要接口或 scws2 支持时直接报错。其他库通过 pkg-config 查找，可设置 `PKG_CONFIG_PATH`。支持 `--prefix`、`--bindir`、`--sysconfdir`、`--localstatedir` 和 `DESTDIR` 分阶段安装。

`make install` 安装服务、`xunsearch2ctl`、默认配置和可选备份工具 `xs-backup`；已有管理员配置不会被覆盖。备份工具运行时需要 Python 3，服务与控制脚本运行时不需要 Python。`--help` 或 `-h` 分组说明全部启动参数。

## 安装后的服务管理

默认配置为 `PREFIX/etc/xunsearch2.conf`，使用 POSIX shell 语法，包含数据目录、监听地址/端口、日志、启动/停止等待时间及额外服务参数。`set --` 可逐项安全配置全部启动参数；全局凭据和 TZ 通过配置中的 export 设置。默认数据保存在 `PREFIX/var/lib/xunsearch2`，使用有该目录权限的账号运行。

```sh
xunsearch2ctl start
xunsearch2ctl status
xunsearch2ctl reload
xunsearch2ctl stop
# 多实例使用不同配置、数据目录和 PID_FILE：
xunsearch2ctl -c /path/to/instance.conf start
```

`start` 等待 master 和全部 HTTP worker 就绪；`stop` 向核验过的 master 发送 SIGTERM，并等待退出，超时返回错误。`restart`/`reload` 都重新读取配置并优雅重启整个服务，监听会短暂中断，新的启动参数和全局凭据随新进程生效。状态码：运行中为 0，已停止为 3，发现不是本脚本启动的服务为 4。记录包含 PID 与进程启动时间，并核对 master 标题，过期记录不用于发送信号。

脚本只管理由它启动的服务；手动运行的服务先按原方式停止，再改用控制脚本。修改数据目录或 PID_FILE 前也应先停止原实例。配置属于管理员可信脚本；设置密码后应保持文件仅管理员可读。控制脚本不自动切换用户，不安装 systemd 文件。

## 发布源码包

```sh
make -C build dist
# 完整的解包、独立构建、安装与卸载检查：
make -C build distcheck DISTCHECK_CONFIGURE_FLAGS='--with-xapian=/usr/local/xapian2'
```

发布者需要 Python 3.9+；`make dist` 会重新生成当前资源后收入 `xunsearch2-0.1.0.tar.gz`。生成文件不进入 Git；发布包中的普通构建默认不运行资源脚本或 Autotools 重生成规则。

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

[服务端架构](docs/http-help.html#architecture)集中说明项目目录、`db/db_a/db_re/log` 组成、字段存储与编码、导入确认、归档和重建切换、词典共享、故障恢复，以及超时后默认排空 60 秒的 worker 退役机制。

## 验证与开发

```sh
make -C build -j4 check
make -C build check-configure
make -C build check-http
make -C build check-diagnostics
make -C build check-lifecycle
make -C build check-backup
make -C build check-controller
make -C build check-dist

mkdir -p build-asan
cd build-asan
../configure --enable-maintainer-mode --enable-sanitize --with-xapian=/usr/local/xapian2 CXXFLAGS='-O1 -g'
make -j4 check
cd ..
python3 tests/load_smoke.py build/xunsearch2 --concurrency 64 --requests 1200
# 4 项目、合计 10 万篇文档；逐级并发、重建/退役、故障与逐篇核对
make -C build check-stability
# macOS：仅向脚本自行创建的 64 MiB 镜像卷写满；需要挂载权限
make -C build check-filesystem
```

服务运行后可读取 `GET /status` 查看进程、线程池排队与耗时；`GET /api/v1/projects/{project}/diagnostics` 提供索引容量、导入批次和最近失败原因。权限、单位、采样周期和计数生命周期见 [运行诊断](docs/http-help.html#runtime-diagnostics)。

`make check` 包含原生检查；发现 Python 3.9+ 时再运行相关资源检查。HTTP、备份和控制脚本测试需要 Python，但不是发布包编译依赖。测试使用临时数据，不构成生产容量承诺；验证范围见 [验证记录](docs/validation.md)，后续工作见 [TODO](TODO.md)。手册为 [HTTP 帮助](docs/http-help.html)，接口规范为 [OpenAPI](docs/openapi.json)。
