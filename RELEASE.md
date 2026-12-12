# xunsearch2 @VERSION@

**实验性项目，尚未最终稳定，不建议用于生产环境。仅建议开发、测试和评估。**

## 从 0.1.2 升级

**搜索请求有不兼容变更。** 只传字符串 `query` 的调用无需修改。使用以下功能的客户端请同步更新，否则请求会返回 HTTP 400。

- 顶层 `filters` 和 `boost` 已移除。将过滤条件移入 `extras` 并指定 `op: "filter"`，将可选加分项移入同一数组并指定 `op: "maybe"`。省略 `op` 会按 `and` 限制命中。
- `query` 只接受字符串。原有 `op + args` 表达式树需按查询语义改写为查询字符串或一维 `extras`。先依次组合 `and` 和 `or`，再应用全局过滤和可选加分。

例如，检索“手机”，限定价格上限，同时给标题包含“旗舰”的结果加分。示例要求 price 支持有序值，title 已启用字段索引并参与评分。

```json
{"query":"手机","extras":[
  {"op":"filter","field":"price","to":3000},
  {"op":"maybe","query":"title:旗舰","weight":2}
]}
```

## 本版变化

- 分类统计支持按字段索引词计数，适用于多值标签。同一篇文档的重复词只计一次。
- 项目下的 `POST /flush` 可提前触发文档导入。返回 202 后，通过项目 status 的 `applied` 确认是否已达到目标 `sequence`。
- 项目下的 `GET /hot/rules` 读取热搜规则，`PUT /hot/rules` 整体替换。屏蔽和加权立即作用于热榜，可加入零次搜索的词，保留真实计数。
- 复用只读 Xapian 句柄，每次检索仍执行查询。改进多项目导入调度、索引切换恢复和队列重试。
- 提供 Dockerfile 和持久化配置示例。默认从 GitHub 下载最新正式版，构建指定版本时请设置 `XUNSEARCH2_VERSION=@VERSION@`。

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
本版提供源码包及 Dockerfile，可自行构建镜像。默认容量及超时不构成生产部署保证。

许可证：GPL-2.0-or-later；第三方组件保留各自许可，见 COPYING 和第三方说明。
