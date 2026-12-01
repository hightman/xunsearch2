# 拼音资源

`py.txt` 与 `yj.txt` 来自 Xunsearch 源码包 `sdk/php/dev/data/`，分别保存汉字/词组读音和拼音音节。保留随源码包发布的版权及 GPL-3.0-or-later 许可声明，见 COPYING。

项目来源：https://github.com/hightman/xunsearch

构建时将文本资源内嵌到服务端，不依赖旧 SCWS 的 XDB 运行库。词组使用首选读音；单字可提供多个读音，运行时限制组合数量。维护资源后需重新构建服务，候选完整刷新负责更新派生索引。

来源快照：Xunsearch commit `8460da36048d78d666e4e422114cc5121c08a093`，路径 `sdk/php/dev/data/`。

SHA-256：

- py.txt: `0097eafb51f62d4b20e6384c18e252b071b7b7671b952f89d8d08fce074cad83`
- yj.txt: `e508fdac053853bb1b9af287b79cbb9e659235cfb67b92a8d9e98791f3d59082`

音节表缺少的完整音节由单字读音补齐；不依赖旧版的 XDB 构建或加载。
scws2 的 XDB2 schema 4 使用固定 cost/flags/POS 值，不支持任意字符串映射，不能直接承载拼音表。分词词典仍由 scws2 加载/编译为 XDB2。
