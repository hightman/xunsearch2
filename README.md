# xunsearch2

基于 xapian-scws2 和 libevent2 的内网 HTTP 全文检索服务。

当前处于设计讨论阶段，尚未实现可运行服务。

## 已确定的方向

- 后端使用 xapian-scws2；本地源码位于 `~/Projects/xapian-scws2`，安装前缀为 `/usr/local/xapian2`。
- 对外统一为 HTTP 接口，使用 libevent2，不再分别部署 indexd/searchd 两套协议服务。
- 帮助文档与接口说明随 HTTP 服务提供，支持本地浏览。
- 面向内网，鉴权保持简单，可用 Basic Authorization 区分全局管理与项目权限。
- 项目及字段配置存放于服务端，SDK 不再负责字段编号、索引布局和搜索字段管理。
- 通过 REST API 管理项目、写入文档和执行检索，封装 Xapian 操作；搜索线程池纳入设计。
- 保留独立 importer，单库单点写入、多库并行。
- 默认写入持久化入队后返回 `202 Accepted`，不表示已经可检索。
- 无需兼容旧版；首版以尽可能完整迁移旧版功能为目标，不合理或难以实现的功能经评估后可以延缓或取消。

## 设计材料

- [旧版源码调研与本机核验](docs/legacy-review.md)
- [架构建议与待协商事项](docs/design-discussion.md)

文档中的“建议”均为讨论提案，不能作为已经确认的 API 或实现契约。后续确认结果应更新到同一份讨论文档，避免相互冲突的设计记录。
