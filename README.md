# xunsearch2

> **实验性项目：xunsearch2 尚未最终稳定，目前仅建议用于开发、测试和评估，不建议用于生产环境。**

面向内网的 HTTP 全文检索服务，基于 [xapian-scws2](https://github.com/hightman/xapian-scws2) 和 libevent2。通过 REST API 创建搜索项目、定义字段、提交文档并执行检索，使用手册和 Swagger UI 随服务提供。

## 能做什么

- 在服务端管理项目、字段和项目密码；每个项目独立定义主键与检索范围。
- 使用 id/string/numeric 字段，以及 title/body 默认值别名；分别配置全文、字段检索、分词、评分、短语匹配和排序。
- 提交单篇或批量完整文档，支持主键删除、批量删除及字段词项删除；通过 `_index` 补充检索词。
- 执行中文全文、字段、布尔和短语查询，支持有序值过滤、多字段与地理距离排序、通过 `extras` 补充词项、子查询和可选加分。
- 命中结果提供 rank、weight、percent 和原始 fields，业务主键按项目声明名称包含在 fields 中。
- 返回纯文本摘要及命中范围，提供按整值或索引词分类统计（Facets）、分组折叠（Collapse）、查询诊断与实际命中词。
- 维护项目同义词和自定义词典，查询热门搜索、输入建议、相关搜索及纠错建议。热搜支持屏蔽和人工加权，保留真实次数。
- 在线全量重建时继续查询原有内容；重置立即清空文档；提供停机备份、校验与恢复工具。

写入返回 `202 Accepted` 表示已持久接收，未保证立即可检索。批量写入后可调用 `POST /api/v1/projects/{project}/flush` 提前触发导入。应用应保留 `sequence`，通过项目状态确认处理进度；等待期间仍可正常查询已生效内容。字段定义的任何实际变化都会清空原有文档和待处理业务写入，修改前须准备全量数据。

## Docker 部署

Dockerfile 使用 Ubuntu 22.04 多阶段构建，从 GitHub 下载最新正式 Release 及依赖，校验 SHA-256；不会编译当前工作区的服务源码。镜像内版本以 `xunsearch2 --version` 为准，依赖固定版本与来源记录在 `/opt/xunsearch2/share/xunsearch2/image-versions` 和 `sources/` 中。

```sh
docker build -t xunsearch2:local .
mkdir -p ./data
docker run -d --name xunsearch2 --stop-timeout 90 \
  --user "$(id -u):$(id -g)" \
  -p 127.0.0.1:8380:8380 -v "$PWD/data:/data" xunsearch2:local
```

数据与配置共用挂载目录：`./data/xunsearch2.conf` 保存配置，项目位于 `./data/projects/`。首次启动原子生成配置，后续启动、替换容器和升级镜像均不覆盖已有文件。编辑后执行 `docker restart --time 90 xunsearch2`；容器删除不会删除 bind mount 的内容。

初始配置启用 `data=/data`、`host=0.0.0.0`、`port=8380`，其余选项附完整注释。命令行覆盖配置，例如镜像名后加 `--query-threads 8`，不会改写配置文件。修改监听端口时也须调整 Docker 端口映射。需要内网访问时，将映射中的 127.0.0.1 换为宿主机内网地址。

镜像默认 UID/GID 为 10001，直接使用 named volume 时可省略 --user；bind mount 示例使用宿主机 UID/GID，便于直接编辑 0600 配置。已有目录须允许该 UID 读写；镜像不自动递归 chown。主程序以前台 PID 1 运行，docker stop 直接发送 SIGTERM，建议给 90 秒优雅退出时间。容器内不使用 xunsearch2ctl 转为后台。

默认版本 `latest` 在构建时解析；Docker 缓存可能复用旧层，获取新 Release 时加 `--no-cache`，或固定版本和摘要：

```sh
docker build -t xunsearch2:0.1.2 \
  --build-arg XUNSEARCH2_VERSION=0.1.2 \
  --build-arg XUNSEARCH2_SHA256=037d79811edbc73e4fc8eb81c463481301c54e46c19541820c7a0f586d0d6284 .
```

依赖可用 SCWS2_VERSION/SCWS2_SHA256、XAPIAN_VERSION/XAPIAN_SHA256、SCWS2_DICT_URL/SCWS2_DICT_SHA256 调整；更新时版本和摘要须匹配。BUILD_JOBS 默认 2；下载 Ubuntu 依赖较慢时，可指定 `--build-arg APT_MIRROR=http://mirrors.aliyun.com/ubuntu`，默认仍用 Ubuntu 官方源。完整源包、校验记录与许可证保留在镜像的 `sources/` 中，编译器和开发头文件不进入运行层。此处提供自行构建方式，不代表已发布公共镜像。

容器验收可执行 `python3 tests/docker.py IMAGE --ssh HOST`，在目标主机用 sudo -n docker 创建临时容器和卷，验证中文索引、PID 1、配置/数据/队列持久化、CLI 覆盖和优雅退出；只清理测试创建的资源。 d1 默认安全配置验收通过；d6 的旧 Docker 安全策略存在兼容限制，详见[验证记录](docs/validation.md#docker-部署验收2026-12-10)。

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

开发统一使用 `build/`；重新链接前停止运行中的服务。`--enable-maintainer-mode` 自动更新文档和词表资源，发布包构建默认关闭。

**release 源码包已包含全部准备产物**，解压后直接执行以下命令，不需要 Autoconf、Automake、Libtool 的开发工具或 Python 生成脚本：

```sh
./configure --prefix=/usr/local --with-xapian=/usr/local/xapian2
make -j4
make install
```

`--with-xapian=DIR` 指定 xapian-scws2 安装前缀；省略则查 PATH 中的 `xapian-config`，也可设 `XAPIAN_CONFIG`。configure 自动查找配套 scws2 头文件和库，缺少支持或必要接口时报错。其他依赖通过 pkg-config 查找，非标准路径设 `PKG_CONFIG_PATH`；支持标准安装目录选项和 `DESTDIR`。

`make install` 安装服务、`xunsearch2ctl`、默认配置和可选备份工具 `xs-backup`；已有管理员配置不会被覆盖。备份工具运行时需要 Python 3，服务与控制脚本运行时不需要 Python。`--help` 或 `-h` 分组说明全部启动参数。

## 安装后的服务管理

主程序和控制脚本共用 `PREFIX/etc/xunsearch2.conf`，安装目录可用 `--sysconfdir` 调整。主程序自动读取该路径；文件不存在时用内置默认值，`-c/--config FILE` 显式指定时文件必须可读。优先级为内置默认值 → 配置文件 → 命令行，命令行位置不影响覆盖。默认数据目录为 `PREFIX/var/lib/xunsearch2`。

配置采用 `key=value`，键与长选项同名（不带 `--`）。样例列全选项及默认值，去掉注释即可启用；不执行 shell 或展开环境变量。文件中的相对路径以配置所在目录为基准，命令行相对路径以工作目录为基准。完整语法、凭据和 Docker 用法见[启动配置](docs/http-help.html#server-config)。

```sh
xunsearch2 -c /etc/xunsearch2.conf --check-config
xunsearch2 -c /etc/xunsearch2.conf --host 0.0.0.0
```

首次安装以 0600 权限创建配置；升级保留已有文件及符号链接。最新样例始终安装在 `PREFIX/share/xunsearch2/xunsearch2.conf`，自行比较合并，不自动替换管理员设置。

```sh
xunsearch2ctl start
xunsearch2ctl status
xunsearch2ctl reload
xunsearch2ctl stop
# 多实例使用不同配置、数据目录和 pid-file：
xunsearch2ctl -c /path/to/instance.conf start
```

`start` 等待服务就绪；`stop` 优雅停止并等待退出。`restart`/`reload` 重读配置后重启整个服务，监听短暂中断。`status` 退出码：0 运行，3 停止，4 非本脚本启动。脚本核验 PID、启动时间和 master 身份后才发送信号。

脚本只管理由它启动的服务；手动运行的服务先按原方式停止，再改用控制脚本。修改数据目录或 pid-file 前也应先停止原实例。配置含密码时仅允许服务账号读取。控制脚本不自动切换用户，不安装 systemd 文件。

## 版本与发布

`VERSION` 是唯一版本来源：patch 奇数为开发版，偶数为正式发行版。首次开发版 `0.1.1` → 首次发行 `0.1.2` → 开发版 `0.1.3`。偶数版本表示可下载的发行包，项目仍处于实验阶段，不代表适合生产。

```sh
./release.sh --dry-run                 # 只检查版本与工作区
./release.sh                           # 验证并准备 dist/ 资产，不修改 Git 历史
./release.sh 0.2.0                     # 指定更高的偶数 patch 版本
./release.sh --publish                 # 验证、提交、打标签、推送、发布 GitHub Release
# 非默认依赖位置可指定：--xapian-config /path/to/xapian-config
```

脚本要求干净工作区，使用临时源码副本完成原生、启动、HTTP、控制脚本、运行诊断、生命周期和备份验证，再检查发布包在屏蔽 Python/Autotools 生成命令后可构建安装。输出源码包、`SHA256SUMS` 和由 [RELEASE.md](RELEASE.md) 渲染的发布说明；发布前更新该说明。

准备源码包时，脚本通过 GitHub API 检查 scws2 和 xapian-scws2 的最新正式版。仅当上游版本更高时，才同步更新 Dockerfile 中对应的版本和源码 SHA-256。新版缺少源码附件或有效摘要时停止发包。源码包和正式提交使用同一份 Dockerfile，xunsearch2 默认保持 `latest`。

只有 `--publish` 会创建正式版本提交和 `vX.Y.Z` 标签，推送 main/tag 并上传资产到 [GitHub Releases](https://github.com/hightman/xunsearch2/releases)，成功后提交下一奇数开发版本。需要已登录的 GitHub CLI `gh` 和仓库推送权限。网络失败保留已有标签和资产，先检查远端状态补齐失败步骤，不强制覆盖或移动已发布标签。

开发者也可直接打包和检查：

```sh
make -C build dist
make -C build distcheck DISTCHECK_CONFIGURE_FLAGS='--with-xapian=/usr/local/xapian2'
```

Git 源码的准备与发包需要 Python 3.9+ 和 Autotools；`make dist` 带入 configure、构建支持文件及文档/拼音生成产物。应下载 Release 附件的源码包；GitHub 自动生成的 Source code 归档不含这些产物，需先运行 bootstrap。Docker 镜像从正式 Release 源码构建，见上方 Docker 部署。

服务运行后可访问：

- [使用手册](http://127.0.0.1:8380/docs/)：创建、写入、检索、字段设计、重建和排障。
- [Swagger UI](http://127.0.0.1:8380/docs/api/)：查看参数并直接调用接口。
- [OpenAPI JSON](http://127.0.0.1:8380/openapi.json)：接口规范。

文档离线可用。首次启动不会自动创建项目。可按手册用尚未占用的 `catalog` 从零建库，或在 Swagger UI 中把示例项目名 `demo` 换成已有项目名。默认未配置账号；启用全局管理员或项目密码的方法见[鉴权说明](docs/http-help.html#authorization)。

## 日常操作

POST 接受文档对象或数组；PUT 从 URL 指定主键，均为整篇替换。操作流程、字段、删除顺序及重建边界见[使用手册](docs/http-help.html)。搜索 `diagnostics=0/1/2` 分别表示正常、附带诊断、仅诊断，耗时 `elapsed_ms` 始终在顶层。

查询请求默认时限为 60 秒，可通过 `--query-timeout-ms` 调整；繁忙时按错误响应及 `Retry-After` 退避。传输中断后写入结果可能未知，应先核对业务状态再决定后续操作。

向主进程发送 SIGTERM/SIGINT 可优雅停止服务；主进程 PID 可从数据目录的 `processes.json` 读取。备份前停止服务，使用 `python3 tools/xs-backup.py --help` 查看命令，安装后工具名为 `xs-backup`。详见[停机备份与恢复](docs/http-help.html#backup)。

## 服务端架构

服务由 master、多个 HTTP worker、一个写入协调进程和按需 importer 协作运行；默认 4 个常驻进程。各 worker 共用 HTTP 入口，查询与变更分别执行，项目业务索引和统计索引各自保持单点写入，不同写入单元可并行。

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
make -C build check-startup
make -C build check-release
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

## 许可证

Copyright (C) 2026 hightman。

本项目自有代码、脚本和文档采用 **GNU General Public License version 2 or later（GPL-2.0-or-later）**，完整条款见 [COPYING](COPYING)。允许依照该许可证使用、修改和再分发；不提供任何担保，包括适销性或特定用途保证。

xapian-scws2 同样采用 GPL-2.0-or-later；scws2 使用 BSD-3-Clause。第三方代码与数据保留各自版权和许可，包括 nlohmann/json、Swagger UI 及拼音词表；许可随源码包和安装内容提供。构建或分发包含依赖的二进制/镜像时，还应履行相应依赖的源码与许可义务，并为组合程序选用兼容的 GPL 版本。独立应用通过 HTTP 调用本服务，不会仅因此被要求采用 GPL。
