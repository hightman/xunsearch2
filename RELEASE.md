# xunsearch2 @VERSION@

**实验性项目，尚未最终稳定，不建议用于生产环境。仅建议开发、测试和评估。**

首个源码发行版，提供基于 xapian-scws2 的内网 HTTP 全文检索服务。

- REST API 管理项目与字段，支持单篇/批量文档覆盖写入、读取和有序删除。
- 中文分词、字段查询、布尔/短语/邻近查询、范围过滤、相关性加权及查询诊断。
- 多字段/地理距离排序、折叠、分类统计、纯文本摘要及命中范围。
- 同义词、项目词典、搜索统计、输入建议、相关搜索与拼写/拼音纠错。
- 多 HTTP worker、有界线程池、单点 importer、持久队列与故障恢复。
- 在线全量重建、实时库归档、立即重置、运行诊断及停机备份恢复。
- 主程序/控制脚本共用配置文件，支持命令行覆盖；离线手册和 Swagger UI 随服务提供。

## 下载与安装

下载附件 `xunsearch2-@VERSION@.tar.gz`，使用 `SHA256SUMS` 验证。
此源码包已包含 configure、构建支持文件和预生成资源；普通编译不需要 Autotools 开发工具或 Python。
GitHub 自动生成的 Source code 归档是 Git 源码快照，需要先运行 bootstrap。

```sh
tar xf xunsearch2-@VERSION@.tar.gz
cd xunsearch2-@VERSION@
./configure --prefix="$HOME/.local" --with-xapian=/usr/local/xapian2
make -j4
make install
```

依赖：C++17 编译器、libevent 2.1+、SQLite3 3.24+、OpenSSL Crypto 3.0+，以及包含 scws2/inmemory 和所需接口的 [xapian-scws2](https://github.com/hightman/xapian-scws2)。当前验证基线为 Xapian 2.1.0 补丁版本；普通 Xapian 不适用。scws2 需提供 scws2_clone，依赖和默认词典须预先安装。

运行后访问 `/docs/` 和 `/docs/api/`。默认仅监听 `127.0.0.1:8380`；配置位置由 prefix/sysconfdir 决定，已有配置不会被安装覆盖。

## 使用边界

写入返回 202 表示持久接收，通过项目 status 确认处理进度。字段定义的实际变化会立即清空文档及待处理业务写入，须重新提交全量数据。
本版提供源码包，不提供 Dockerfile、容器镜像或语言 SDK。默认容量及超时不构成生产部署保证。

许可证：GPL-2.0-or-later；第三方组件保留各自许可，见 COPYING 和第三方说明。
