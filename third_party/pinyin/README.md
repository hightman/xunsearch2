# 拼音资源与只读查找表

拼音转换独立于 scws2 分词。服务运行时只访问可执行文件内的紧凑 Unicode trie，不解析文本、不构建哈希表，也不需要外部拼音服务、额外动态库或 Python。各 HTTP worker 与短生命周期 importer 使用同一程序文件的只读映射；节点及读音池之间使用整数偏移，没有需要各进程修正的指针。转换过程中产生的字符串、候选数组仍由各请求单独持有。

## 数据与许可

| 文件 | 来源 | 固定提交 | 许可 |
| --- | --- | --- | --- |
| characters.txt | [pinyin-data/pinyin.txt](https://github.com/mozillazg/pinyin-data/blob/056e333e26926c3f532519264ec32a6c71aafed2/pinyin.txt) | 056e333e26926c3f532519264ec32a6c71aafed2 | MIT，见 pinyin-data.LICENSE |
| phrases.txt | [phrase-pinyin-data/pinyin.txt](https://github.com/mozillazg/phrase-pinyin-data/blob/99b9fa87503f6598c94dd7c083c170b71675410b/pinyin.txt) | 99b9fa87503f6598c94dd7c083c170b71675410b | MIT，见 phrase-pinyin-data.LICENSE |
| phrases-extra.txt | [phrase-pinyin-data/large_pinyin.txt](https://github.com/mozillazg/phrase-pinyin-data/blob/99b9fa87503f6598c94dd7c083c170b71675410b/large_pinyin.txt) | 同上 | MIT，同上 |
| overrides.txt | 本项目人工校正 | 随源码版本管理 | 本项目维护 |

上游版权及许可原文随包保存。sources.json 记录每份输入的 SHA-256、来源及提交；生成前严格校验，不在构建时联网。单字源覆盖基础及扩展汉字；词组源提供多音字上下文。词组优先、最长匹配；词组使用上游首选读音，单字最多取四个不同读音，整段结果最多八种。无法确定读音的字符保留原样。转换只处理汉字范围及“〇”，部分源数据的私用区字符不参与汉字转换。专名、句子上下文和所有多音字组合不保证完全正确。

基础词组全部保留。large_pinyin.txt 的补充项仅在其首选读音不同于逐字首选读音、或单字没有读音时加入；不重复存储按单字即可正确得到首选读音的普通词。源文件保留完整，过滤可复现。overrides.txt 最后覆盖，例如“还款”应读 huán kuǎn，修正上游采用 hái kuǎn 的条目。单字的不同声调在去声调后去重，ü 统一为 v；词组使用显式音节边界。

[cpp-pinyin](https://github.com/wolfgitpr/cpp-pinyin/tree/3ca0d99008e796de8917874a99b28ffe7d7119a0) 作为实现参考完成比较；该版本 README 将汉字支持范围限定为 U+4E00～U+9FFF，并需要单独部署运行词典。这里直接采用固定文本数据及本项目转换接口，覆盖扩展汉字，并避免增加运行依赖。

## 生成与构建

Git 只维护词表源数据、来源清单和生成脚本；table.inc、table.json 及 pinyin_data.hpp 是构建产物，不进入 Git。

当前从 Git 源码进行开发构建需要 Python 3.9+ 标准库。正常执行 CMake 构建时，先按依赖生成 build/generated/pinyin/ 下的表、统计和资源指纹头文件，再编译进程序；输入不变的增量构建不会重新生成。修改源词表、来源清单、生成脚本或转换代码后自动更新。生成过程离线进行，严格校验 sources.json 中的 SHA-256。

```sh
cmake --build build
python3 scripts/generate_pinyin.py --output-dir build/generated/pinyin --check
```

手动生成到其他开发目录时，使用明确的 --output-dir，避免将产物写回词表源目录：

```sh
python3 scripts/generate_pinyin.py --output-dir /tmp/xs-pinyin
```

更新输入时一并更新 sources.json 的来源提交和 SHA-256。相同输入的产物不包含时间戳或平台相关字节。生成器保证读音和词长对齐、字段范围有效，输出按 Unicode 码点排序的紧凑节点、连续子节点范围、根节点页索引、去重读音池及音节表。节点均为四个 uint32_t，不持有指针。

后续引入 Autoconf/Libtool 时，生成步骤归入开发者/maintainer 构建及发布打包流程，release 源码包携带生成好的查找表；发布包的普通编译不要求 Python 或重新生成词表。该发布打包规则尚待 Autoconf 改造实施。服务运行时不生成、不校验外部词表，直接访问可执行文件内的只读数据。

当前产物包含 44,440 个单字映射、64,724 个词组、155,157 个节点和 425 个音节，数据共 3,255,042 字节（约 3.10 MiB，不含段对齐）。table.json 记录产物校验值和容量。开发构建的生成步骤将表 SHA-256 与 src/pinyin.cpp SHA-256 一并组成候选资源指纹；表或转换逻辑变化后自动完整校准候选派生词与 spelling，不重置业务文档、来源频次或真实搜索次数。

二进制分词词典继续采用 scws2 的 XDB2；其固定 cost/flags/POS 记录不适合任意拼音字符串映射，拼音表不引入 XDB/XDB2 读取器。

## 验证与性能

- tests/data/pinyin-cases.tsv：52 项人工指定读音，含地名、姓名、多音词、ü、声调、中英混输及扩展汉字。
- tests/pinyin_test.cpp：正确读音、八线程并发读取、模糊音及输入/组合预算。
- tests/pinyin_resources.py：重生成字节一致性；全部 109,094 个受支持源词条经 C++ 查找后的首选全拼和首字母与输入数据逐项一致。这检查表的编码与查找，不等于上游读音均正确。
- HTTP 候选测试覆盖普通及 ASan 构建；资源指纹变化自动刷新，清理旧派生和拼写引用，历史次数不增加，重启结果一致。

性能记录环境：2026-12-05，本机 macOS arm64，Apple Clang、C++17、-O2；基线为提交 8d101f7。两版使用相同 tests/pinyin_bench.cpp，交替运行九个新进程取中位数；每进程八种输入各调用 20,000 次，两版输出校验和均为 1,340,000。首次访问是新进程中的第一次调用，不是清空系统页缓存后的冷磁盘测试。

| 测量 | 基线 | 当前 |
| --- | ---: | ---: |
| 第一次转换 | 4,803 μs | 29.916 μs |
| 第一次转换前后已分配堆增量 | 5,036,352 B | 160 B |
| 后续每次转换平均耗时的中位数 | 0.494 μs | 0.498 μs |
| 单进程峰值 RSS 中位数 | 9,224,192 B | 3,063,808 B |
| 52 项固定读音至少包含预期读法 | 44/52 | 52/52 |

稳态耗时相近；主要收益是移除首次建表以及每进程约 4.80 MiB 的词表堆分配。当前 160 B 增量来自转换结果等对象，词表本身没有运行时堆分配。通过 nm 核对节点、根页、读音池和音节表均在 __TEXT,__const 中；RSS 是每进程指标，不能相加当作共享页的实际物理占用，也不是服务容量结论。固定读音集的命中率不代表任意业务文本准确率。

本地重复测量：

```sh
cmake --build build --target pinyin_bench
./build/pinyin_bench 20000
ctest --test-dir build -R '^pinyin' --output-on-failure
```

pinyin_bench 是 EXCLUDE_FROM_ALL 的开发测量目标，不作为业务命令行导入或检索工具安装。macOS 的 heap_delta 使用分配器已使用字节，其他平台未提供此项时返回 0；RSS 按平台统一转换为字节。吞吐、驻留页及首次访问受优化参数、系统缓存和机器负载影响，应在目标环境重新测量。
