# cpp-code-graph v1 —— 架构与设计

cpp-code-graph（可执行文件 `ccg.exe`）通过 libclang 解析 C++ 代码库，
抽取语义图（符号 + 边），以节省存储的方式将其存入 SQLite，
并在命令行上回答代码智能查询。v1 以同等规模的参考语料库为目标
（约 660 个 TU，同一 clang64 工具链），把全保真解析与存储节省
作为一等要求。

v1 的范围：index、query、context、callers、callees、impact、trace、stats。
Schema v11 增加了静态虚派发推断（`cg.analysis`）：当局部类型证据支持时，
接口指针/引用调用会被解析到具体实现；不支持时则如实地降级
（候选集 + 置信度 + 回退）。查询命令默认使用该证据（precise 模式）：
置信度 >= 0.7 的证据（1.0 / 0.7）会在调用点上取代对重写家族的过近似；
0.4 的弱推断与 0.0 的标记不是证据，缺少实证证据的结果会被标注为
家族估计。查询命令同时消费两类解析结果：唯一目标的精确档间接调用
（`indirect_calls`，把握 0.8）作为一等推断调用关系参与六个查询命令
与钩子复用的摘要；有界多目标的候选档（把握 0.7）只在
`--dispatch-fallback` 降档披露且不计入风险分与直接计数；回调注册与交付
边（`callback_reg`）不是调用关系，只在 `context` 独立分组并在零调用者
提示中说明。`--no-dispatch` 是字节级一致的静态上界视图，不消费
`virtual_dispatch` 与 `indirect_calls` 边。
范围之外（记录备查、不要去实现）：FTS/进程/社区覆盖层、PDG/污点、
detect-changes、增量监听模式、MCP/serve。

## 1. 模块 DAG 与分层

100% 具名模块，C++23，处处 `import std;`。每个项目源文件都是扩展名为
`.ixx` 的模块单元。第三方头文件只出现在全局模块片段（GMF）内部，
且每个头文件恰由一个模块拥有（单一所有者规则，见 §10）。只含宏、不含
声明的头不受这条约束：宏不能跨模块导出，用到的单元各自在全局模块片段
里包含它，不会产生重复的声明；名字标签宏头
`sqlpp23/core/name/create_name_tag.h` 现在就同时出现在 `cg.db.tables`
的四个子模块与 `cg.msbuild.tables` 的全局模块片段里。模块接口保持
小巧；主体内容放在每个总接口（umbrella）模块之下的小型点分名子模块中
（它们曾是分区；点分名模块重构化解了分区语法）。

```
                 app.main  (src/app/main.ixx, export main)
                     |
                  cg.cli  (src/cli/cli.ixx)
                 /     \
           cg.graph    cg.db* (sqlpp23/sqlite3 imported directly, see below)
          /   |    \
   cg.extract cg.db cg.util
        |
    cg.clang  (libclang only via cg.clang)
        |
    cg.util   (yyjson only via cg.util.json)
```
严格分层：一个模块只能导入表中所在层严格低于它的模块。没有环；
构建系统事实上强制了这一点，因为模块 BMI 编码了导入图。

sqlpp23 的两个模块（`sqlpp23.core`、`sqlpp23.sqlite3`）不设包装，由用到
它的单元直接导入：数据库层的 `cg.db.tables` 四个子模块、`cg.db.store` 家族
的门面与 `cg.db.store.statements`、`.core`、`.base`、`.payload`、`.typehints`、
`.lease` 六个子单元、
`cg.db.query` 的五个子模块、`cg.db.hookjournal.connection`，`cg.msbuild`
层的 `cg.msbuild.tables`、`cg.msbuild.wrap`、`cg.msbuild.pipeline.wraplog`，
`cg.analysis.external`（在连接上执行一条删除语句），以及 tests 的
handle、schema-mirror、hookjournal、hookjournal.raw、hook.lookup 与
hook.lookup.journal 六个测试单元（只导入 `sqlpp23.sqlite3`，用它的
连接类；hook.lookup 与 hook.lookup.journal 同属一个测试程序，
hookjournal.raw 是它们和钩子库测试程序共用的裸连接助手）。
`sqlite3.h` 由 `cg.db.store` 家族的 `cg.db.store.statements`、`.core`、
`.base`、`.symbols`、`.sidecaches`、`.lease` 六个单元，加上
`cg.db.native`、`cg.db.hookjournal.connection`、`cg.msbuild.wrap`、
`cg.msbuild.pipeline.wraplog` 四个单元，共十个单元的全局模块片段包含
（tests 的
handle、schema-mirror、hookjournal、hookjournal.raw 与
hook.lookup.journal 五个测试单元、纯 C 冒烟测试 `sqlite_smoke.c` 也包含）。

| 模块 | 文件 | 导入（项目内） | GMF 第三方 include | 职责 |
|---|---|---|---|---|
| `cg.util` | `src/util/util.ixx`（+ `cg.util.json` = `src/util/util.json.ixx`、`cg.util.platform` = `src/util/util.platform.ixx`（聚合壳，再导出 `cg.util.platform.process`、`.environment`、`.cpu`、`.file`、`.exec`、`.childrun` 六个子模块，文件 `src/util/util.platform.<后缀>.ixx`）、`cg.util.handle` = `src/util/util.handle.ixx`、`cg.util.ownedptr` = `src/util/util.ownedptr.ixx`、`cg.util.xxhash` = `src/util/util.xxhash.ixx`，均由总接口模块再导出；另有 `cg.util.cpplex` = `src/util/util.cpplex.ixx`，不经总接口再导出） | `cg.util.xxhash` | `cpp_yyjson.hpp`（仅在 `cg.util.json` 中，带 §10.2 的 assert 垫片）；平台头（`io.h`/`windows.h`/`objbase.h` 或 `unistd.h`/`dirent.h`/`dlfcn.h`/`sys/mman.h`；封装单元清单里的单元，另有少数单元为了不涉及资源的系统调用而包含） | 版本串；签名哈希 `sig_hash_of`（xxh3，经 `cg.util.xxhash`）；限定名拆分/拼接；路径规范化（正斜杠、小写盘符）；`PathCaseCache` + 磁盘大小写重拼写；内存 `Interner` 缓存；基于 yyjson-cpp 的最小 JSON 读/写门面；字符串键哈希表的容器别名与哈希器 `string_hash`（xxh3）；`cg.util.cpplex`：轻量的 C++ 词法记号切分与规范化——把类型或模板实参的文字切成预处理记号序列并以单个空格连接，字面量（含编码前缀与原始字符串）、预处理数字与多字符运算符的边界完整保留，签名身份里依赖类型的回退文字与查询面的实例写法比对共用；`cg.util.handle` 的拥有型句柄与删除器、`cg.util.ownedptr` 的带删除器拥有型指针、`cg.util.platform` 的控制台与管道 stdin 探测（直接取用或释放操作系统资源的单元清单见下文“C 接口资源的持有规则与封装单元”） |
| `cg.util.xxhash` | `src/util/util.xxhash.ixx`（经总接口 `cg.util` 再导出） | — | `xxhash.h`（仅在 `cg.util.xxhash` 中） | xxHash 正式版之上的唯一门面：xxh3 一次算完的 64 位与 128 位两个函数（种子恒为零；64 位函数有一个直接收文本的重载，结果就是哈希值类型），外加一个带种子的 64 位一次算完函数，只给分析快照的文件整体摘要用，种子取自程序身份串。签名哈希、字符串键哈希表的哈希器、类型集区段与组合键里的字符串字段都走种子为零的那两个 |
| `cg.util.pcre2`、`cg.util.regex` | `src/util/util.pcre2.ixx`、`src/util/util.regex.ixx`（不经总接口 `cg.util` 再导出） | `cg.util.regex` 导入 `cg.util.pcre2` | `pcre2.h`（仅在 `cg.util.pcre2` 中，8 位码元宽度） | `cg.util.pcre2` 是 PCRE2 C 接口的纯再导出（函数、不透明类型、选项与返回值常量；不设包装类、不含实现）；`cg.util.regex` 是钩子受限正则路径的匹配层：一个编译好的模式对象拥有匹配数据块与匹配上下文，给出全名字匹配（首尾两个锚定选项）、部分匹配（不带选项位）与能否匹配空串（按部分匹配语义用空串试一次）三个查询，每次匹配带显式的步数上限，结局三分（命中、不命中、触限等错误；扫描层把第三类按不命中处理并累计其数目，交出口披露） |
| `cg.cli.scan.names` | `src/cli/cli.scan.names.ixx`（不经总接口 `cg.cli` 再导出） | `cg.util.regex`、`cg.db.schema`、`cg.db.store`、`cg.db.query.dumpkeys`；`cg.cli.hook.pretooluse` 导入它 | — | 钩子受限正则路径的符号名表扫描：按段物化符号名、逐名匹配，先按全匹配扫一遍，零命中且模式不能匹配空串时再按部分匹配重扫一遍，返回命中名与步数触限的名字数（属于产出最终命中名的那一遍）；段间与段内截止探针由调用方以可调用对象注入，触线即整体放弃。不读环境变量、不读时钟、不决定命中之后的出口 |
| `cg.cli.lookup.name` | `src/cli/cli.lookup.name.ixx`（不经总接口 `cg.cli` 再导出） | 只导入标准库；`cg.cli.hook.pretooluse` 导入它 | — | 钩子查找路径对符号名的两处形态判定：限定链在尖括号之外最后一个双冒号处切开（模板实参里的双冒号不是分隔符）；名字能否原样当作查找模式重查回来（裸标识符不受长度护栏约束，其余形态不超过模式长度上限、不含正则特殊字符与控制字符、尖括号之外没有双冒号；噪声词由调用方结合词表排除）。纯字符串判定，不碰库 |
| `cg.cli.render.disclose` | `src/cli/cli.render.disclose.ixx`（不经总接口 `cg.cli` 再导出） | `cg.util`；`cg.cli.hook.inject`、`cg.cli.hook.digest`、`cg.cli.hook.pretooluse` 导入它 | — | 钩子注入文本的纯字符串组装：字节上限的 UTF-8 序列安全前缀、显示截断、预算保险丝、超限分级信封（命中总数、能原样重查的名字里字典序最小的前几名、一行收窄建议，未判定数不为零时首行注明）、步数上限披露行与把它接在正文之后的预算内拼接。不碰库、不碰截止探针 |
| `cg.cli.hook.lookup` | `src/cli/cli.hook.lookup.ixx`（不经总接口 `cg.cli` 再导出） | `cg.util`、`cg.util.cstd`、`cg.db.hookjournal`、`cg.cli.layout`；`cg.cli.hook.childproc`、`cg.cli.hook.inject`、`cg.cli.hook.commands`、`cg.cli.hook.posttooluse`、`cg.cli.hook.pretooluse` 导入它 | — | 搜索前钩子受限正则查询的"启动器加工进程"协议：启动器（写票、派生、限时等待、认领或脱离）、工作进程的协议（读票、算文本、写记录或删票）、搜索后钩子的记录分支（认领、注入、限量轮询）、假工作进程的测试注入缝，以及开关与时限的环境变量读法。算文本与发送两件事经回调交给它；不导入 `cg.cli.hook` |
| `cg.db` | `src/db/db.ixx` + `cg.db.schema`（`db.schema.ixx`）、`cg.db.store`（`db.store.ixx`，聚合壳：门面 `GraphStore` 是一条公有继承链的最上层，自己只剩裸 SQL 执行与连接接缝两个成员，经 `export import` 租约层把整条链再导出；下分 `cg.db.store.statements`、`.core`、`.base`、`.files`、`.symbols`、`.typehints`、`.unresolved`、`.payload`、`.callback`、`.contrib`、`.sidecaches`、`.lease` 十二个子单元，文件 `src/db/db.store.<后缀>.ixx`；另有 `cg.db.schema.side`（`db.schema.side.ixx`，模板实例三张旁路表、未解析调用表与回调交付事实表的行类型，经存储层的未解析调用表层再导出）；链头 `GraphStoreBase` 持有数据成员与事务守卫 `Tx`，每层一个单元、只放成员函数并继承下一层，对外只有 `GraphStore` 这一个类名）、`cg.db.query`（`db.query.ixx`）；另有 `cg.db.native`（`db.native.ixx`）、`cg.db.hookjournal`（`db.hookjournal.ixx`）与它的连接层 `cg.db.hookjournal.connection`（`db.hookjournal.connection.ixx`），均不经总接口 `cg.db` 再导出 | — | `sqlite3.h` | 经 sqlpp23 使用 SQLite：打开/PRAGMA/DDL、字符串驻留表、upsert（files/symbols/edges/includes/imports）、按文件清除、全部查找与遍历形态的查询、stats。`cg.db.native` 是 SQLite 原生接口的拥有型封装（`NativeStatement`、`NativeText`、`exec_native`）：采集库的引导步骤经它的语句对象与执行助手；图存储的三张旁路表由图存储单元自己的拥有型指针持有，只从这里取库分配文本的拥有者。`cg.db.hookjournal` 是钩子摘要积压的存放库，一个主库旁边可以随时丢弃的旁路库（坏了、丢了只丢一轮结论，不碰索引）：记录、认领（至多一次、只看入口时刻的上限之内）、放回、老化、投递计数的各个动作；`cg.db.hookjournal.connection` 管它的连接：三档打开方式（读写不建，给不该建库的路径——冲刷入口与发完删行、状态命令、工作进程读票、搜索后钩子的记录分支；读写带建、坏库删掉重建，给写记录与记投递；读写带建、坏库原样报错，给启动器写票）、结构版本号的核对与重建、事务守卫、语句的惰性预编译与公共跑法。两者与图存储单元互不依赖。对 libclang 一无所知 |
| `cg.db.tables` | `src/db/db.tables.ixx`（入口，自身不声明任何内容，只再导出下面四个子模块；不经总接口 `cg.db` 再导出）+ `cg.db.tables.core`（`db.tables.core.ixx`）、`cg.db.tables.graph`（`db.tables.graph.ixx`）、`cg.db.tables.sites`（`db.tables.sites.ixx`）、`cg.db.tables.analysis`（`db.tables.analysis.ixx`） | — | `sqlpp23/core/name/create_name_tag.h`（仅宏） | sqlpp23 表模型（命名空间 `cg::db::tab`），手写形状，表与表互不引用：`core` 是元数据与字符串表、kind/边类型字典、sqlite 目录表的只读模型、文件登记、指纹、失败条目、实时变更协调各表，加聚合与连接用的全部别名标签；`graph` 是符号、边、包含、导入四张表；`sites` 是类型线索与调用点两张表；`analysis` 是传播槽、透传包装、实例桥传入侧与体内调用侧、回调形参证据、回调交付事实、编译条目映射与符号贡献登记八张表。用到表模型名字的单元自己 `import cg.db.tables;` |
| `cg.clang` | `src/clang/clang.ixx` + `cg.clang.loader`、`cg.clang.capi`（`clang.capi.ixx`）、`cg.clang.driver`、`cg.clang.tu`（`clang.tu.ixx`）、`cg.clang.compile_db`（`clang.compile_db.ixx`）、`cg.clang.bmi`（`clang.bmi.ixx`，聚合壳，只再导出：数据模型、清单与产物校验、工具链与标准库源发现、开关处理、依赖扫描、接口 BMI 构建六个纯搬移单元 `cg.clang.bmi.model`、`.manifest`、`.toolchain`、`.switches`、`.scan`、`.build`，以及自建流水线 `self_build_modules` 按阶段拆成的五个类单元 `.route`、`.plan`、`.cache`、`.graph`、`.compose`（路由、扫描、缓存、依赖图、合成；总编排与守卫、汇总在合成单元里），文件 `src/clang/clang.bmi.<后缀>.ixx`） | `cg.util` | `clang-c/Index.h`（仅在 `cg.clang.capi` 中） | `cg.clang.capi` 再导出 CX 类型 + RAII（`Str`、`Index`、`Tu`）+ 薄游标门面（kind/spelling/location/children/…）；`cg.clang.tu` 解析 + 诊断；`cg.clang.compile_db` 读取 compile_commands.json、对命令串分词、构建每 TU 的 argv |
| `cg.extract` | `src/extract/extract.ixx` + `cg.extract.model`（`extract.model.ixx`）、`cg.extract.visitor`（`extract.visitor.ixx`，家族顶层单元：放入口 `extract` 与走查器 `Walker` 的走查编排层，再导出公共辅助单元 `cg.extract.visitor.common`（选项、自由函数、`Ctx`）、链头 `cg.extract.visitor.base`（`WalkerBase`：数据成员、嵌套类型与被多层共用的小函数）与发射层 `cg.extract.visitor.emit`（`WalkerEmit`：按游标种类发射记录与边、不下潜子树）；`Walker` 是公有继承链的最上层，每层一个单元、继承下一层，文件 `src/extract/extract.visitor.<后缀>.ixx`） | `cg.clang`、`cg.util` | — | `cg.extract.model` 的纯记录类型（`SymbolRec`、`EdgeRec`、`IncludeRec`、`ImportRec`、`TuExtract`）+ 那个唯一的 `unique_key` 构建器（单一事实来源，§4）；`cg.extract.visitor` 遍历一个 TU 的游标树并产出记录（具名模块 import 来自 `CXCursor_ModuleImportDecl`、主文件过滤）。纯函数：无 DB、无 I/O |
| `cg.analysis` | `src/analysis/analysis.ixx` + `cg.analysis.model`（`analysis.model.ixx`）、`cg.analysis.collect`（`analysis.collect.ixx`，家族顶层单元：放入口 `collect` 与走查器 `Walker` 的走查编排层，再导出公共辅助单元 `cg.analysis.collect.common` 与走查器的继承链——链头 `cg.analysis.collect.base`（`WalkerBase`：数据成员、嵌套类型与被多层共用的小函数）及其上的 `.cursor`、`.shape`、`.resolve`、`.types`、`.decls`、`.receiver`、`.hint`、`.evidence`、`.flow`、`.callsite` 十层；`Walker` 是公有继承链的最上层，每层一个单元、继承下一层；各单元清点见下文"大家族的单元划分"）、`cg.analysis.points_to`（`analysis.points_to.ixx`）、`cg.analysis.propagate`（`analysis.propagate.ixx`，外壳：最上层的 `RunCtx` 与入口 `run` 留在这里，再导出四个叶子单元 `cg.analysis.propagate.model`、`.symbits`、`.slots`、`.symbollookup` 与上下文继承链——链头 `cg.analysis.propagate.base`（`RunCtxBase`：数据成员、嵌套类型与共用小函数）及其上的 `.family`、`.sites`、`.types`、`.load`、`.snapshot`、`.edges`、`.closure`、`.fixedpoint`、`.finalize` 九层，每层一个接口单元、继承下一层；闭包与不动点两个长函数各在自己的层里拆成编排加若干段函数）、`cg.analysis.snapshot`（`analysis.snapshot.ixx`）、`cg.analysis.typeorder`（`analysis.typeorder.ixx`）、`cg.analysis.dispatch`（`analysis.dispatch.ixx`） | `cg.clang`、`cg.db`、`cg.util` | — | 动态派发分析（schema v11）。`model`：纯数据 + 置信度阶梯 + 字节一致的 `unique_key` 构建器（analysis 不能导入 `cg.extract`）；`collect`：第二次定向 AST 遍历，产出 `TuAnalysis`（L0 线索：声明、`new T`、聚合、`make_unique/shared`、转型、`&obj`、实参；纯数据，无游标离开工作线程）；`points_to`：`TypeOracle` 接缝（今天是桩，全程序指针/别名分析将来只替换该模块）；`propagate`：L1 函数内别名/返回值流 + L2 对已持久化提示/调用点的全局工作列表不动点（有界、确定）；`snapshot`（`analysis.snapshot.ixx`）与 `typeorder`（`analysis.typeorder.ixx`）：传播槽侧状态的紧凑完整转储——144 字节的槽记录就是内存里的记录原样（身份用字符串表的稳定编号，初始集与上一轮结果共用一个去重的类型集区段数组，静态类型与源文件编号是扁平数组，少数没有编号的文本留一段原样字节），读回时映射文件、用带种子的 xxh3 对整个文件算一遍与元数据表里的哈希比对（种子是程序身份串：应用版本、格式版本、槽行版本、库结构版本与布局自述），然后整块拷贝加少量指针修正；快照里的指纹记录只有文件编号、命令摘要偏移与长度三个字段（16 字节、没有填充），读回时只比键（文件编号加命令摘要）在不在：新增文件、抹除文件与命令摘要变更由键的对称差报脏，既有文件的内容改动由调用方经脏文件集传入，只改修改时间不报脏（格式版本第四版）；上一轮结果只读地留在每条记录里，本轮值放在另外的成员里，新快照在写出时合成（快照只是加速器，删掉结果不变）；`typeorder`：本轮类型表与按名次截断；`dispatch`：重写家族 ∩ 动态类型集合 → `virtual_dispatch` 边 + 候选集 + 如实回退。**依赖栅栏（既定设计）：analysis → 仅 db/clang；graph/cli → analysis；extract/db/clang 绝不导入 analysis**（由 `tests/portability_scan.cmake` 强制） |
| `cg.graph` | `src/graph/graph.ixx` + `cg.graph.build`（`graph.build.ixx`，家族顶层单元：细节命名空间里的公共类型与自由函数分在 `cg.graph.build.model`、`.files`、`.digest`、`.diagnostics`、`.keepalive`、`.indirect`、`.dispatchcommit` 七个单元并由它再导出；索引器 `Indexer` 是一条公有继承链的最上层，链头 `IndexerBase`（`cg.graph.build.base`）持有数据成员、嵌套类型与被多层共用的小函数，各阶段的成员函数在 `cg.graph.build.plan`、`.pool`、`.closure`、`.survivors`、`.summary`、`.commitlease`、`.commitsymbols`、`.commitanalysis`、`.commitedges`、`.commitdispatch` 十个阶段单元，每层一个单元、继承下一层；继承链上的类名对导入方不可见，本单元只留最上层的 `Indexer` 与收敛函数；文件 `src/graph/graph.build.<后缀>.ixx`）、`cg.graph.traverse`（`graph.traverse.ixx`） | `cg.extract`、`cg.analysis`、`cg.db`、`cg.util` | — | `cg.graph.build` 批量导入（两阶段：先符号，后边解析级联）、真增量索引（指纹陈旧检查、include 闭包脏扩展、覆盖完备的按文件替换、带具名失败类别的模块 BMI 输入校验——SCHEMA.md §7）；`cg.graph.traverse` 面向 callers/callees/impact/trace 的 BFS/最短路径算法、变更集传播（changes）、include 环检查（在已解析 include 图上求 SCC；IncludeResolver 位于此模块，`cg.graph.build` 导入它，双方共享同一套解析规则） |
| `cg.cli.hook` | `src/cli/cli.hook.ixx`（聚合壳：自己不声明任何东西，只再导出下面 18 个子单元，名字都留在 `cg::cli::detail`；文件 `src/cli/cli.hook.<后缀>.ixx`）+ `cg.cli.hook.settings`、`.text`、`.childproc`、`.inject`、`.edit`、`.brief`、`.symbol`、`.digest`、`.locate`、`.impact`、`.changes`、`.inject.facts`、`.refs`、`.posttool.fast`、`.sessionstart`、`.pretooluse`、`.posttooluse`、`.commands` | `cg.util`、`cg.util.cstd`、`cg.util.regex`、`cg.db`（`schema`、`store`、`query` 的子模块、`hookjournal`）、`cg.graph.traverse`、`cg.cli.layout`、`cg.cli.parse`、`cg.cli.render`（`disclose`、`base`）；另导入不经总接口再导出的 `cg.cli.scan.names`、`cg.cli.lookup.name`、`cg.cli.render.disclose`、`cg.cli.hook.lookup`（各自的导入方见上面四行） | — | `ccg hook` 家族：安装、卸载、状态三个管理动作（编辑 settings.json 的 hooks 节，保区间的 JSONC 重写），搜索前、搜索后、会话开始、用户提示提交四个处理器动作（从标准输入读一份钩子事件 JSON，以文档化的形状应答于标准输出，其余一切静默、退出恒 0），以及启动器派生的工作进程动作。子单元大致三层：底层是互不依赖的工具件（`settings` 设置文件解析与保区间编辑、`text` 文本原语、`childproc` 子进程派生与预算、`inject` 注入文本渲染），中层是查询与分析件（`edit` 编辑落点、`brief` 查询意图简报、`symbol` 查询会话、`digest` 摘要积压、`locate` 符号定位、`impact` 影响面、`changes` 变更集合、`inject.facts` 注入事实、`refs` 引用行），上层是处理器与入口（`posttool.fast`、`sessionstart`、`pretooluse`、`posttooluse`、`commands`）；正则查询的启动器与工作进程协议在 `cg.cli.hook.lookup` |
| `cg.cli` | `src/cli/cli.ixx`（总接口：run_main，再导出整个家族）+ `cg.cli.parse`（`cli.parse.ixx`）、`cg.cli.render`（`cli.render.ixx`）、`cg.cli.runners`（`cli.runners.ixx`，共享主干：引擎准备、命令列表解析、索引收尾、store 打开与模块单元扫描管道）、`cg.cli.commands`（`cli.commands.ixx`：查询执行器 + 分发，它导入四个 runner 模块——即汇聚点）以及 runner 模块 `cg.cli.index`/`cg.cli.update`/`cg.cli.msbuild`/`cg.cli.config`（`index`、`update`、`config` 各自内联持有入口函数与私有辅助函数；`cg.cli.msbuild` 是聚合壳，再导出 `cg.cli.msbuild.setup`（准备：输入与列表、配置清单、工作区路径与工具链发现）、`cg.cli.msbuild.channel`（通道：求值与构建两条通道的产物、沙箱泄漏扫描）、`cg.cli.msbuild.run`（运行：入口 `run_msbuild`、翻译落盘、逐配置编排与注册表写回）三个子单元，文件 `src/cli/cli.msbuild.<后缀>.ixx`；入口不再内联，整条流程拆成六个按值持有数据的类，各阶段是这些类的成员函数） | `cg.graph`、`cg.db`、`cg.util`、（`cg.clang`、`cg.msbuild` 仅在 runner/主干模块中） | — | `cg.cli.parse`：argv → `Command` 变体 + 用法错误/exit 2；`cg.cli.render`：文本与 JSON 输出形态（JSON 经 `cg.util.json`）；`cg.cli.runners`：共享主干；`cg.cli.commands`：查询执行器 + 分发；runner 模块持有各自入口：`index`、`update`、`config` 三个内联持有，`msbuild` 与 `hook` 是聚合壳、再导出各自的子单元（它们曾是实现单元——点分名模块重构废除了这种无 BMI 的拆分后，现在全部是接口）。分层无环：commands → runner 模块 → runners → parse/render；总接口再导出一切，故 `import cg.cli;` 不变 |
| `app.main` | `src/app/main.ixx` | `cg.cli` | — | `export int main()`（已验证模式；clang 的 `-Wmain-attached-to-named-module` 是良性噪声）。顶层 try/catch、退出码映射 |
| `cg.test.harness` | `tests/test_harness.ixx` | `cg.util` | — | 微型断言/计数测试框架（`CG_CHECK`、`cg::test::run(name, fn)` 注册表）；允许的第三方集合中没有外部测试框架 |

拆分规则：当任何单个 `.ixx` 将超过约 300 行时，拆出一个新的点分名子模块
（`cg.util` -> `cg.util.json`）；总接口文件以 `export import cg.util.json;`
再导出子模块，自身不声明任何大块内容。（历史上这些是模块分区；点分名
模块重构把分区语法化解为普通点分名模块，因此总接口的 `import cg.util;`
表面不变。）

### 大家族的单元划分

一个家族的原文件名留作外壳（或家族的顶层单元），模块名不变；外壳只再导出放
公开接口的单元，内部名字继续不可见（原本就在导出块里的细节命名空间照旧全部
再导出）。外壳下的单元分两类：

- 纯搬移的单元：原文件里能按职责切开的自由函数、类型与常量，原文照搬、函数
  体不动地各归一个单元（如图构建的七个细节单元、模块接口的六个纯搬移单元、
  平台家族的六个子模块、钩子家族的十八个子单元、存储家族的语句表与实现结构
  两个单元）。
- 分层继承的单元：以一个大类为主的文件（图构建的 `Indexer`、采集与抽取两个
  `Walker`、传播的 `RunCtx`、存储的 `GraphStore`）拆成一条公有继承链——数据
  成员、嵌套类型与被多层共用的小函数放在链头那一层，每层一个接口单元并继承
  下一层，成员函数仍是成员函数，调用只能从上层到下层；全部公有继承、不新增
  虚函数，对外只有原类名。链头构造带参数时每层用 `using` 透传构造；跨层的
  同名重载，上层要为下层的同名函数补 `using`；改链头会连锁重编整条链。层单元
  只导入下一层加上本层真用到的模块，不把整条链都导入。函数体大的成员函数写
  成“类内声明、同一单元里的类外定义”，函数体不进接口产物。

采集器家族（`cg.analysis.collect`）的单元划分如下（箭头从被导入的单元指向
导入它的单元，继承链自下而上；每层的成员函数清单见各单元的模块说明）：

```mermaid
flowchart BT
    C["cg.analysis.collect.common<br/>选项、自由函数、常量表、记录结构体"] --> B
    B["cg.analysis.collect.base<br/>WalkerBase：数据成员、嵌套类型、共用小函数"] --> CU
    CU["cg.analysis.collect.cursor<br/>WalkerCursor：游标与键"] --> S
    S["cg.analysis.collect.shape<br/>WalkerShape：结构判据"] --> R
    R["cg.analysis.collect.resolve<br/>WalkerResolve：解析"] --> T
    T["cg.analysis.collect.types<br/>WalkerTypes：类型线索"] --> D
    D["cg.analysis.collect.decls<br/>WalkerDecls：声明期采集"] --> RC
    RC["cg.analysis.collect.receiver<br/>WalkerReceiver：接收者"] --> H
    H["cg.analysis.collect.hint<br/>WalkerHint：表达式线索推导"] --> EV
    EV["cg.analysis.collect.evidence<br/>WalkerEvidence：回调形参证据"] --> FL
    FL["cg.analysis.collect.flow<br/>WalkerFlow：赋值与局部变量"] --> CS
    CS["cg.analysis.collect.callsite<br/>WalkerCallsite：调用点采集"] --> W
    W["cg.analysis.collect（顶层单元与外壳）<br/>Walker：function、visit、run、walk_project_template_instances、collect_instance_virtual_call；入口 collect"]
```

| 单元 | 类 | 放了什么 |
|---|---|---|
| `cg.analysis.collect.common`（`analysis.collect.common.ixx`） | — | `CollectOptions`、细节命名空间的别名、自由函数与常量表、记录结构体与枚举 `AddressofChain` |
| `cg.analysis.collect.base` | `WalkerBase`（链头） | 数据成员、嵌套类型（`FieldTarget`、`SlotRef`、`ReceiverInfo`、`OutValueEvidence`）、构造函数、被多层共用的小函数 |
| `cg.analysis.collect.cursor` | `WalkerCursor` | 游标与键：表达式基础判读、键、被调者解析的叶子函数 |
| `cg.analysis.collect.shape` | `WalkerShape` | 结构判据：指针壳、透传 getter、成员链、运算符与接收者形态 |
| `cg.analysis.collect.resolve` | `WalkerResolve` | 解析：带缓存的判据、槽与函数目标键、iid 锁定结果、取址证据 |
| `cg.analysis.collect.types` | `WalkerTypes` | 类型线索：表达式类型键、槽引用、出参包装类判据、壳实参位、界外字段 |
| `cg.analysis.collect.decls` | `WalkerDecls` | 声明期采集：字段与形参、容器元素槽、初始化与存储消费、出参壳绑定、界外实例体 |
| `cg.analysis.collect.receiver` | `WalkerReceiver` | 接收者描述、工厂存储与运算符桥接、出参写回证据、间接调用、容器拷贝 |
| `cg.analysis.collect.hint` | `WalkerHint` | 表达式线索推导（`hint_from_expr` 与从它的调用表达式分支抽出的 `hint_from_call`）、iid 锁形态调用、壳存储与出参写回的消费 |
| `cg.analysis.collect.evidence` | `WalkerEvidence` | 回调形参证据：形参被存储与转交的站点识别、实例证据作用域、证据行发射与证据行键 |
| `cg.analysis.collect.flow` | `WalkerFlow` | 赋值与局部变量：赋值语句、局部与全局变量声明、容器写集、转型声称与容器元素流线索 |
| `cg.analysis.collect.callsite` | `WalkerCallsite` | 调用点采集：调用表达式分类、构造调用、工具写回的调用点 |
| `cg.analysis.collect`（`analysis.collect.ixx`） | `Walker`（最上层） | 入口 `collect`；走查编排 `function`、`visit`、`run`、`walk_project_template_instances`、`collect_instance_virtual_call` |

### 字符串键的哈希表

键是 `std::string` 或 `std::string_view` 的哈希表不直接写 `std::unordered_map` / `std::unordered_set`，一律用 `cg.util` 里的容器别名：`cg::util::StringMap<V>`、`cg::util::StringSet`、`cg::util::StringViewMap<V>`、`cg::util::StringViewSet`。别名的哈希器是 `cg::util::string_hash`，相等比较是透明的 `std::equal_to<>`，所以查表时可以直接传 `string_view`，不必先构造 `std::string`；要换哈希算法只改 `string_hash` 一处。`string_hash` 的哈希值取 xxh3（经门面 `cg.util.xxhash`，种子为零）。GCC 的标准库只在哈希器“登记成慢哈希”或“调用时可能抛出”时才把哈希值存进节点，其余哈希器在插入、查找走过桶内节点、扩容重排、删除时都要重算。登记要特化标准库的内部登记表，而只 `import std;` 的单元既看不到那个名字，也看不到 `__GLIBCXX__` 这类标准库头里的宏，所以不登记：GCC 编译器下（`__GNUC__` 且不是 `__clang__`，判别常量是 `cg::util::is_gcc`）本项目自己的哈希器（字符串键的 `string_hash`，整数键的 `SlotIdHash`、`SlotKeyHash`、`EdgeFeed::KeyHash`）调用运算符都写成 `noexcept(!cg::util::is_gcc)`（它们实际不会抛出），标准库因此把哈希值存进节点；另两个编译器下保持 `noexcept`。全仓的自定义哈希器统一这一条规则。透明删除（给 `erase` 传 `string_view`）不要用：clang 构建树自带的 libc++ 还没有它。键为其它类型的哈希表照旧用标准库容器。

### 查表哈希的来源

查表用的哈希有三类做法。字符串键、类型集区段（一段连续的整数数组）与组合键里的字符串字段用 xxh3，经门面 `cg.util.xxhash` 调 xxHash 正式版，种子一律为零。只含整数的组合键把整数原样揉进去，不过标准库哈希：提交段由五个整数组成的站点键逐个经 `cg.util` 的 `mix_hash`；两个编号组成的槽键只混合一次不够（小整数只落在结果的低位），用 `cg.util` 的 `pair_hash`（先把两个数拼进 64 位，再一次乘法摊开）。两者都比 xxh3 对十几字节的输入快，而有的标准库对整数做逐字节的乘法。带字符串的组合键（边身份、线索与调用点的去重键）把字符串字段各算一次 xxh3，整数与小标志原样，再逐个 `mix_hash`。库的流式接口不用。键就是一个整数的哈希表照旧用标准库哈希。文件内容、命令与清单的“变没变”判断用的是内容摘要 SHA-256，不属于查表哈希，不在这里的范围内。

哈希函数决定了哈希表的遍历顺序。凡是结果依赖遍历顺序的地方——遍历结果进了输出、写进了库、或者有“先到先得”的逻辑——都要显式排序，不能依赖遍历顺序：换哈希算法、换编译器的标准库都会让遍历顺序变。

### C 接口资源的持有规则与封装单元

C 库与操作系统接口交出来的资源——动态库句柄、文件与进程句柄、共享内存
的句柄与视图、预编译语句、引擎里的字符串与数组、接口指针、运行时上下
文……——一律由拥有它的对象管生命周期。这样的对象叫拥有型对象：可以是带
删除器的拥有型指针（`cg.util.handle` 的 `OwnedPtr`），也可以是专门的类；
析构时它把资源交还。
规则有六条：

1. **取用即接管。** 直接向 C 接口取资源的调用，只出现在该类资源的封装
   单元里；取到的资源立即交给拥有型对象，不留裸指针等人手配对。
2. **释放调用只出现在拥有者的生命周期函数里。** 即拥有者的析构函数、
   移动赋值、释放函数、构造失败时的回滚，以及只被这些位置调用的删除器
   或桥接释放函数的函数体。封装单元的普通函数里也不许有靠人手配对的
   取与放。
3. **业务代码两样都不做。** 封装单元之外的单元既不写释放调用，也不直
   接向 C 接口取资源，只能使用封装类与门面函数。
4. **按设计永不释放的进程级资源要显式交出、集中登记。** 装载或创建成
   功之后，由拥有型对象的 `release` 一类的成员把所有权显式交给进程级
   状态，在那里登记并写明为什么常驻；不要求在进程退出时释放。中途失
   败的路径仍由拥有型对象析构释放。
5. **测试只有在两种情形下允许直调 C 接口**：被测对象就是原语本身（协议
   测试），或被测对象是封装类与原始库的对照关系。这样的测试文件逐个登
   记理由；即使如此也不手写释放，资源由测试里的拥有型对象持有。
6. **例外。** 崩溃防护从硬件故障恢复时不运行析构函数（见
   `cg.util.guard`），防护点之内的资源不适用本规则；现有约定是防护下
   只运行可以整体丢弃的叶子工作，原样保留。

```mermaid
flowchart LR
    B["业务单元<br/>cli、graph、analysis、msbuild 等"] -->|"只用封装类与门面函数"| W["封装单元<br/>见下方清单"]
    W -->|"取资源"| C["C 库与操作系统接口"]
    W -->|"取到即交给它"| O["拥有型对象<br/>析构、移动赋值、释放函数、删除器"]
    O -->|"释放调用只在这些位置"| C
    O -.->|"按设计常驻：<br/>显式交出所有权"| P["进程级状态<br/>集中登记并写明理由"]
```

封装单元清单：每一类接口只在下列单元里直接出现，清单之外的单元都是业务
代码。

| 资源族 | 封装单元 | 要点 |
|---|---|---|
| 操作系统句柄、系统缓冲、动态库句柄、映射视图、接口指针 | `cg.util.handle`（`src/util/util.handle.ixx`）、`cg.util.platform` 家族（直接调用系统接口并取用、释放资源的是六个子模块 `cg.util.platform.process`（进程探针）、`.environment`（环境与文本转换）、`.cpu`（处理器探测）、`.file`（文件系统）、`.exec`（可移植的子进程捕获）、`.childrun`（仅 Windows 的配置化捕获），文件 `src/util/util.platform.<后缀>.ixx`；聚合壳在 `src/util/util.platform.ixx`，自己不声明任何东西） | `cg.util.handle` 给出通用拥有型句柄 `Owned` 与一组删除器，`cg.util.ownedptr` 给出带删除器的拥有型指针 `OwnedPtr`，C 接口经出参交回的指针直接写进它；两者都不分配堆内存，可以放在钩子与子进程派生的路径上；`cg.util.platform` 的函数取到句柄即接管。崩溃路径的系统调用归 `cg.util.crashdump`（`src/util/util.crashdump.ixx`），C 运行库差异归 `cg.util.cstd`（`src/util/util.cstd.ixx`） |
| LLVM 引擎库的装载 | `cg.clang.loader`（`src/clang/clang.loader.ixx`）、`cg.clang.capi.api`（`src/clang/clang.capi.api.ixx`） | `Library` 拥有动态库句柄，析构时卸载；装载成功后交出所有权，引擎库按设计常驻到进程退出（§9） |
| libclang 交出的字符串、翻译单元、索引、诊断、记号数组、覆写游标数组 | `cg.clang.capi.api`、`cg.clang.capi.model`、`cg.clang.capi.cursor`、`cg.clang.capi.type`（`src/clang/clang.capi*.ixx`） | `Str`、`Tu`、`Index`，以及门面模型与游标两个单元里放在 detail 命名空间的三个拥有者（单条诊断、记号数组、覆写游标数组）；取用与交还只在门面里出现 |
| SQLite 原生接口 | `cg.db.store` 家族里直接调 sqlite 接口或用它的宏的六个单元——`cg.db.store.statements`（语句下标与语句构造）、`cg.db.store.core`（实现结构 `Impl` 与参数绑定辅助）、`cg.db.store.base`（链头 `GraphStoreBase`：数据成员、事务守卫 `Tx`、连接引导、字符串驻留）、`cg.db.store.symbols`、`cg.db.store.sidecaches`（旁路缓存）、`cg.db.store.lease`（租约与协调事件），文件 `src/db/db.store.<后缀>.ixx`，各自在全局模块片段里包含 `<sqlite3.h>`；门面 `cg.db.store`（`src/db/db.store.ixx`）与其余六个层单元（`.files`、`.typehints`、`.unresolved`、`.payload`、`.callback`、`.contrib`）不含也不直接调——、`cg.db.native`（`src/db/db.native.ixx`）、`cg.db.hookjournal.connection`（`src/db/db.hookjournal.connection.ixx`）与它之上的 `cg.db.hookjournal`（`src/db/db.hookjournal.ixx`） | 三张旁路表（协调审计表与头缓存两张表）的原生惰性语句由拥有型指针持有；`NativeStatement`、`NativeText`、`exec_native` 供需要手写语句的单元使用。类型化查询库 sqlpp23 自身的连接类与预编译语句类就是拥有者。钩子库连接层的连接是 sqlpp23 连接类的成员，语句槽（`NativeStatement`）声明在它之后、先于它销毁；要判断结果码的语句（事务的开始与结束、版本号、各条查询与更新）一律从步进的结局拿结果码，文本参数经 `bind_text`，只有建库的整段文本走 `exec_native` |
| JSON（yyjson） | `cg.util.json`（`src/util/util.json.ixx`）与它的桥接层 `src/util/util.json.bridge.cpp` | 门面的析构函数与删除器各经配对的桥接释放函数恰好释放一次 |
| 语法解析（tree-sitter） | `cg.util.treesit`（`src/util/util.treesit.ixx`） | `Tree`、`Parser` |
| 正则（PCRE2） | `cg.util.regex`（`src/util/util.regex.ixx`）；`cg.util.pcre2` 只是纯再导出 | `Pattern` 拥有编译好的模式、匹配数据块与匹配上下文 |
| C# 对象宿主（hostfxr、组件对象、对象协议） | `cg.util.cshost` 家族的四个 Windows 单元：`cg.util.cshost.engine`（引擎状态、宿主接口自声明、拥有型别名）、`cg.util.cshost.hostfxr`（候选计划探测）、`cg.util.cshost.chain`（装载与择线）、`cg.util.cshost.channel`（通道与命令载荷），文件 `src/util/util.cshost.<后缀>.ixx`；都不经聚合壳 `src/util/util.cshost.ixx` 再导出，族外单元不得导入它们 | `CsRef` 按引用计数持有垫片侧对象；动态库、运行时上下文、接口指针、共享内存的句柄与视图、结果串取到即接管；对象协议的三个原语只导出给协议测试（`protocol_test` 命名空间）。`cg.util.cshost.protocol` 只经引用计数句柄与三个协议原语取用宿主，按清单口径属于清单之外；`cg.util.cshost.model` 只有协议类型 |

登记为直调接口的测试文件（规则 5 的例外登记）：

- `tests/shellscan.test.ixx`：对象协议测试，被测对象就是原语本身，经协议
  测试面直调三个原语；文件句柄由 `Owned` 持有，建出的垫片侧对象由测试
  内的拥有者持有，拆除的返回值照旧由断言检查。
- `tests/regex.test.ixx`：对照引擎的原始返回码，三项引擎资源由测试内的
  拥有型对象持有。
- `tests/cli.test.ixx`：文件描述符重定向夹具自带的描述符拥有者，关闭调
  用只在它的复位函数里。运行库的文件描述符不是内核句柄，通用拥有型句柄
  管不了它。
- `tests/handle.test.ixx`：被测对象是拥有型封装与原始接口的对照关系：
  资源计数探针要自己造句柄，释放一律经拥有者。
- `tests/clang.test.ixx`：动态库拥有者与原始接口的对照；引擎切换用例要按
  模块名取副本引擎的句柄，句柄交给 `Library` 持有、随它卸载。
- `tests/sqlite_smoke.c`：纯 C 冒烟测试，按测试数据对待。
- `tests/crashdump.probe.ixx`：崩溃转储矩阵的探针，按测试数据对待。多线
  程崩溃形态里建的两个工作线程句柄不设拥有者：进程紧接着崩溃，句柄随
  进程终止回收。

直接包含平台头的单元比上面两张清单略多：另有少数单元为了不涉及资源的
系统调用（取当前目录、读环境变量、探测文件属性、取模块文件名一类）而
包含它；取用与释放资源则只发生在封装单元里。

### CMake 目标结构

- `cmake/CcgUtils.cmake` —— 辅助函数（模块文件集添加器、模块目标终结器、
  DLL 拷贝、测试注册；代码见 §8.5）。
- 对象库 `cg_core` —— 拥有唯一一个 `PUBLIC FILE_SET CXX_MODULES` 文件集，
  包含所有 `src/**/*.ixx`，`SYSTEM` 关闭，链接第三方集合。被可执行文件
  消费的带 PUBLIC CXX_MODULES 的对象库是在本机已验证的形态（sqlpp23
  自己的 `sqlpp23::sqlite3_module` 正是如此）。若它哪天出问题，已文档化
  的回退是按可执行文件直接列出所需 `.ixx` 文件的文件集（该回退形态同样
  经过端到端验证）。
- 可执行文件 `ccg`、`cg_test_util`、`cg_test_db`、`cg_test_clang`、
  `cg_test_extract`、`cg_test_graph`、`cg_test_cli` —— 各自链接 `cg_core`，
  测试额外链接 tests 文件集中的 `test_harness.ixx`。

## 2. 数据流

```
compile_commands.json
        |  cg.clang.compile_db  (JSON via cg.util.json; tokenize "command",
        |                       keep argv[1:], drop "-c" and "-o <path>")
        v
 per-TU: cg.clang.tu parse(argv, CXTranslationUnit_DetailedPreprocessingRecord)
        |                       (+ diagnostics, severity >= error collected)
        v
 cg.extract.visitor        one TuExtract = {symbols, edges, includes, errors}
        |                       (records carry structured callee metadata,
        |                        unique_key built by the ONE shared function)
        v
 cg.graph.build            freshness: stat (mtime+size) fast path, sha256
        |                       confirm on stat change, per-entry command
        |                       digest (SCHEMA.md §7); dirty-set expansion
        |                       through the includes graph; parallel
        |                       parse+extract of dirty TUs (worker pool)
        |                  phase A: upsert ALL symbols of the whole batch
        |                       (stable sym_id via ON CONFLICT unique_key),
        |                       build in-memory name index
        |                  phase B: resolve + upsert edges (2-tier cascade, §5),
        |                       upsert includes, per-file purge for re-index
        |                       (coverage-complete files only)
        v
 SQLite (cg.db)  --- cg.graph.traverse <--- cg.cli.commands <--- render
```
抽取是纯函数 `(argv) -> TuExtract`；只有 `cg.graph.build` 与 DB 通信。
正是这条接缝使将来的多线程索引（§7）与单元测试保持廉价。

图中的 `cg.extract.visitor` 与 `cg.graph.build` 都是家族的顶层单元（模块名不变，
导入它们的写法照旧）：抽取走查器家族是四个单元——公共辅助单元、链头
`WalkerBase`、发射层 `WalkerEmit`、顶层 `Walker`，三层公有继承，入口 `extract`
在顶层单元里；图构建家族是十九个单元——细节命名空间的七个纯搬移单元由顶层
单元再导出，索引器 `Indexer` 是十一个单元的公有继承链的最上层（链头
`IndexerBase` 加十个阶段单元），`Indexer` 的入口 `run` 与收敛函数
`converge_dispatch` 在顶层单元里。

## 3. 错误处理

- 错误在内部是异常（`std::runtime_error` 子类型；v1 没有自定义异常层级
  ——乏味胜过取巧）。模块接口是异常中性的；跨层没有任何捕获并吞掉。
- `app.main` 最后兜底捕获 `std::exception`：向 stderr 打印
  `ccg: error: <what>`，退出码 1。用法错误（未知命令/旗标、缺操作数）
  由 `cg.cli.parse` 以 `UsageError` 抛出，随用法文本打印，退出码 2。
- 可恢复的单 TU 失败绝不中止索引运行：解析失败的 TU 在 `files` 中记录
  `parse_status = failed` 及 `error_count` 与 `last_error`，其（可能不完整
  的）抽取被丢弃，运行继续；摘要报告失败的 TU；运行仍以 0 退出（DB 可用）。
  这与参考项目的行为一致。
- CLI 诚实契约：带非空 `error` 或 `partial:true` 的载荷
  以 1 退出；仅 `truncated:true` 以 0 退出（计数/风险仍在完整集合上计算）；
  列表截断上限绝不截断所报告的计数。

## 4. 符号身份与解析（extract + graph.build）

- `unique_key`（格式在参考语料库上实测，节点侧与边侧字节一致，因为
  `cg.extract.model` 中的同一个函数构建它）：
  `kind|namespace|name|defining_file_path[|p<sig_hash>][|c]`
  （`|c` 标记 const 方法；参数后缀仅用于函数类 kind）。它驻留进 `str`
  表；`symbols.unique_key_id` 为 UNIQUE，因此 sym_id 跨重索引稳定——按文件
  替换依赖这一点。`sig_hash` 是各形参类型骨架写法（以逗号连接）的 xxh3
  值（64 位、种子为零，经 `cg.util.xxhash`）按有符号 64 位的重解释，全仓
  唯一实现是 `cg::util::sig_hash_of`；换了哈希算法，重载符号的唯一键会变，
  已有库要重建。
- 签名身份按类型的骨架写法算（`cg::clang::arg_type_skeletons`）：骨架按
  类型的规范结构递归编码——指针、引用、数组与函数类型取下层，记录与
  枚举取声明的唯一编号，内建类型取种类编号（C 的 `_Bool` 与 C++ 的
  `bool` 是同一个编号），限定词单独记；函数形参最外层的 `const`、
  `volatile` 先剥掉再编码（声明写 `std::string_view`、定义写
  `const std::string_view` 是同一个函数）。依赖类型（模板参数等）取不到
  结构，落回引擎印出的文字并按词法记号序列规范化（空白不是记号，
  `decltype(&C::X)` 与 `decltype(& C::X)` 是同一个类型；字符串字面量里
  的空白原样保留）。于是同一个声明在 C 与 C++ 翻译单元、命名空间写法或
  类型别名写法不同、声明与定义形参顶层限定词不同的场合都落到同一个
  唯一键。仍然分两行的情况：`wchar_t`、`char16_t`、`char32_t`（C 与
  C++ 的种类编号不同）与无原型的函数指针形参（两种语言的语义本就不同）。
- 显示拼写（`symbols.param_types`）只用于展示，不参与解析：拼写取 C++
  翻译单元的那一种（符号标志位 `from_cxx`），一个声明只要被任何 C++
  翻译单元观察到，增量批里只有 C 发射者时就不覆写库里的拼写与标志位。
  已知边界：把全部 C++ 观察者从编译数据库里拿掉之后，头文件与 C 文件都
  没改动时，库里留着旧的 C++ 拼写，直到下一次全量索引或头文件改动。
- 两阶段导入（§2）之所以存在，是因为 TU A 的调用目标位于 TU B；对着完整
  的符号索引解析消除了 TU 顺序敏感性。
- CALLS 解析规则：
  - 静态调用边（`calls`）只认精确匹配，不再按名字猜测，其 `confidence`
    恒为 `1.0`：常规调用要求名字、父类、命名空间、签名哈希与 `const` 属性
    全部精确匹配；模板体内的依赖调用按模板实例函数体中采集到的精确证据
    连边（`1.0`）。
  - 认不出精确目标的调用点不再按名猜边、不连符号行、不参与贡献记账，
    而是将源码中书写的被调表达式文字与原因（`dependent_uninstantiated`、
    `generic_lambda`、`target_not_indexed`、`macro_or_unrecognized` 四类
    之一）写入旁路表 `unresolved_calls`，并在索引摘要中单列计数
    （`unresolved calls recorded: N`），不混入 `unresolved edges dropped`。
    查询侧由 `callees` 与 `context` 在已解析调用之后单列一段展示（JSON
    提供 `unresolvedCalls` 字段，仅有未解析调用时 `callees` 正常返回退出
    码 0）；`callers` 与钩子注入不展示该段。
  - 其余延迟边中，使用边与类型别名边的目标按声明取身份：目标看得到
    定义时直接带精确键连上（`1.0`），只有项目内的前置声明才按名延迟
    ——名字、命名空间、父类都取自声明。目标取不到声明（内建类型、函
    数类型、模板形参）或声明在项目根之外时两种边都不发；类型别名边另
    在提取阶段计一次目标在项目之外的丢弃，使用边不计数。这类提取阶段
    的丢弃汇总在索引摘要的 `edges dropped, target outside project: N`
    一行里（同一行还数根外的被调用函数与基类；只数本次运行解析过的翻
    译单元；不进 `unresolved edges dropped`）。类型别名的
    目标是从类模板的成员实例化出来的别名或枚举时（类模板实例的成员
    别名、成员枚举），走查器只登记模板里写出来的那一份，库里没有这个
    目标的节点，同样不发边；目标在项目之内，不计丢弃。
  - 按名延迟的边（覆写、类型别名、使用）按两档级联解析（精确 `1.0` /
    命名空间尾部匹配 `0.7`），两档都不中就是解析不到并计入丢弃数，不
    按裸名认库内唯一同名的符号。候选符号的类别必须等于目标元数据里取
    自声明的类别（类型别名边是记录或枚举，使用边恒为记录）；候选的定
    义文件不在发射这条边的翻译单元之内时，别的文件里若有同身份的另
    一份定义就不选它，这个判定也只在同类别候选里做。C 语言惯用的同名
    句柄（`typedef struct lua_State lua_State;`）的别名与记录同名、同
    命名空间、同父类，只差类别：别名既不是自己的目标，也不是记录在别
    的文件里的另一份定义。虚派发边（`virtual_dispatch`）仍使用 `1.0` /
    `0.7` / `0.4` / `0.0` 四档置信度。
- 调用边卫生规则（在参考项目上实测）：跳过 `operator` 重载调用、非调用
  语法表达式（如依赖成员字段访问）、显式转型关键字、编译器内部前缀
  （`_M_`、`__`、`_X`）、标准库容器方法；按项目路径允许清单对被调方做
  门控（定义文件位于已索引根之下的符号）。
- 调用方解析：先经 `semantic_parent` 链找外围函数，其次用最小外围行范围
  映射（MEMBER_REF_EXPR 的链可能跳过方法本身——在参考项目上实测）。行
  范围映射在同一次遍历中按 TU 构建。
- 仅定义节点（`is_definition()`），纯虚方法除外（天然只有声明）——防止
  .h 声明 + .cpp 定义产生双份节点。跨 TU 重复（每个 TU 重新解析共享头）
  先在按批的内存 unique_key 去重中收敛，再在 UPSERT 中再收敛一次。
- 命名空间不是节点类别（对参考项目的一个有意偏差）：
  符号携带 `ns_id`（驻留的完整命名空间路径）。命名空间节点会为一个对 v1
  查询零价值的节点类别增加节点和成员边；第 2 级中的命名空间尾部匹配就
  工作在驻留字符串上。记录成员关系同样不是边：`symbols.parent_id`（在
  参考项目上实测的一项经济性变通）。
  边表达语义关系（calls/extends/overrides/alias/friend），不表达作用域。

## 5. 边语义

| type | src → dst | notes |
|---|---|---|
| `calls` | 调用函数 → 被调函数 | CALL_EXPR.referenced 加 MEMBER_REF_EXPR.referenced（过滤到函数/方法 kind；补上接口/代理缺口）。每个不同调用点一行（`UNIQUE(src,dst,type,site_file,site_line)`；来自参考语料库的证据：合并调用点曾丢掉一个函数内 7/7 个调用点）；`occurrences` 计同一调用点跨 TU 的重复观测 |
| `extends` | 派生记录 → 基类记录 | 来自 CXXBaseSpecifier 子节点；attrs 位：访问权限（public/protected/private）、is_virtual |
| `overrides` | 方法 → 基类虚方法 | 沿 extends 链按虚签名匹配；析构函数名映射 `~D`→`~B` |
| `type_alias` | typedef/别名 → 目标类型 | 目标按声明取身份，与使用边同一份目标认定：底层类型所指的声明剥掉指针、引用、数组与 elaborated 关键字后，看得到定义就写精确键——记录、枚举或另一个别名（走到另一个别名就停在别名本身，不穿透到它背后的记录），类模板的特化折回主模板；项目内只有前置声明才按名延迟，解析时候选只认与声明同类别的符号（记录或枚举），同名句柄的别名不会连到自己；取不到声明（内建类型、函数类型、模板形参）或声明在项目根之外不发边，提取阶段计一次目标在项目之外的丢弃；目标是从类模板的成员实例化出来的别名或枚举时（类模板实例的成员别名、成员枚举，库里只有模板里写出来的那一份）不发边、不计丢弃；目标就是别名自己这个符号时（同一作用域里重复声明的同名别名）同样不发边、不计丢弃；这类丢弃汇总在索引摘要的 `edges dropped, target outside project: N` 一行里，不进 `unresolved edges dropped` |
| `friend_of` | 友元函数/类 → 授权记录 | |
| `specializes` | 显式特化/偏特化 → 主模板 | 仅当 §6 的探针证明干净时；否则 v1 不产出 |
| `uses` | 声明符号 → 被引用记录 | 声明类型引用：字段自身的类型、函数的参数/返回类型、函数体内的局部变量/命名空间作用域变量（函数拥有它们）。规范化：剥离 cv/引用/指针/数组、解析 typedef、特化折叠到主模板、遍历模板实参（std::vector<Widget> → Widget）。外部记录（std、系统头）不建边；不完整的项目类型按名延迟（同名句柄 `typedef struct lua_State lua_State;` 的别名不算记录在别的文件里的另一份定义，使用边照常连到定义）。attrs 位 0-2：出现位置类别（字段/参数/返回值/局部变量/变量）。支撑记录级影响面查询（CLI.md 中的 §5 注记） |
| `virtual_dispatch` | 调用者 → 具体覆写目标 | 静态类型分析推导的虚派发证据；attrs 携带派发位与推断位，把握 1.0 / 0.7 为正面证据，0.4 为弱推断，0.0 为家族级标记；查询默认消费正面证据（详见 CLI.md 动态派发证据一节） |
| `callback_reg` | 回调交付者 → 回调目标 | 回调注册与交付线索（派发提交段统一清除后重发），把握 0.7；`attrs` 位 0-3 为来源位：平台系统接口名单（被调名字在平台名单里且被调函数的声明在项目根之外，`call_sites.callee_external` 为 1；项目内自己写的同名函数不算平台接口，调用点照常解析成库内符号并走行为归纳，不按具体头文件名判）、形参在函数体内被调用、形参被存储、形参被转交，多来源按位或；存储与转交事实来自 `callback_param_evidence`，证据按事实主体（函数符号，模板实例编号）归属，空实例是全部实例共用的父节点；转交关系按目标主体求反向闭包传给转交来源，边发射按调用点在 `template_inst_calls` 里对应的实际实例取事实主体节点；行为来源的边是站点粒度、主体粒度的回调交付事实表 `callback_handoff_sites` 按边的自然键折叠、来源位按位或的行粒度投影（边表身份只到行，比行更细的事实存在站点粒度的事实表里，不引用自增的边编号）；交付者不是调用者，不进入 `callers`/`callees`/`impact`/`trace`/`changes`，只在 `context` 按独立边类分组展示（平台来源用 `registered by`/`registers`，行为来源用 `handed off by`/`hands off`），并在零调用者提示里点明交付者；查询 JSON 可带证据贡献条目（按边的自然键读交付事实，证据按事实主体（接收方函数、形参位、实例编号）连接并按事实行的来源位过滤，经 `contrib_entries` 得主文件与命令摘要，实例字段非空时带 `instUsr`/`relatedInstUsr`）供解释多条路径 |
| `indirect_calls` | 调用者 → 解析出的调用目标 | 函数指针、成员指针与实例桥的间接调用关系；attrs 的档位位取 `indirect_exact`（把握 0.8，目标唯一）或 `indirect_candidate`（把握 0.7，有界多目标之一）。查询按属性位判档：精确档默认作为一等推断调用关系参与六个查询的多跳走查（文本标 `[indirect call 0.80]`，JSON 带 `dispatchSource: "indirect_calls"`、`indirectTier: "exact"`、`dispatchConfidence`）；候选档只在 `--dispatch-fallback` 降档披露并沿链传播候选标记，不计入风险分与直接计数；未解析的间接调用只留在 `call_sites`（`indirect=1`、`fallback_reason=indirect_call`），不发出边 |

查询消费规则：间接调用边与静态 `calls` 边是不同来源，不做替换，只在
同一对端同一点上沿用现有去重与合并规则；候选档间接链路只作回退模式
的降档披露；回调注册边绝不冒充调用关系。间接调用的档位判定、候选
过滤与标注词汇各只有一份实现，查询核心与渲染层共用。

文件关系不是边（文件不是符号）：DEFINES 由 `symbols.file_id` 隐含；
include 关系放在自己独立的小表 `includes` 中（一个在参考语料库上实测的
形态），该表将来还支撑 `check` 式环查询。

## 6. 模板实例化策略

选定：**方案 1——仅主模板**（该策略经先行工程实测验证——它发布的
正是这一方案，并把实例化抽取器当死代码删除了）：

- 模板自身的游标就是节点；`flags.is_template` 加 `template_params`
  （JSON，来自 TEMPLATE_TYPE_PARAMETER 子节点）；偏特化打上
  `is_partial_spec` 标志。
- 隐式特化（`Foo<int>`）在 libclang 遍历中不产生游标——从 TYPE_REF 拼写
  合成节点（方案 2）已被参考项目证明徒劳；完整实例化图（方案 4）违反
  存储经济性。两者均被否决。
- 带守卫的探针（M3 期间）：在参考语料库上测量
  `clang_getSpecializedCursorTemplate`；若它对显式实例化与偏特化干净地
  解析，则以实参数量为边属性产出 `specializes` 边——仍是零合成节点。若
  噪声大或慢：放弃并记录偏差。理由：当下零风险的声明保真，外加一次廉价
  的 C API 调用换来 libclang 真正能看到的唯一实例化关系。
- 实例级依赖调用证据与查询面：不合成实例符号节点，而是在主走查结束后统一
  从翻译单元语法树收集全部项目内模板实例使用点（涵盖函数体、全局变量与静态
  成员初始化、类成员默认初始化器与形参默认实参等），再按先进先出的广度优先
  次序逐层排空队列去走查实例函数体（单翻译单元默认预算 2,000 个实例体），
  把依赖调用点的真实目标按实例写入旁路证据表 `template_call_evidence`，把
  见到的实例与预算截断标记写入 `template_seen_instances`，把调用者命中具体
  实例的使用点写入 `template_inst_calls`。回调形参行为证据
  `callback_param_evidence` 复用同一套实例编号，按事实主体（函数符号，实例
  编号）归属，空实例作为全部实例共用的父节点；调用方的回调交付事实表
  `callback_handoff_sites` 用同一套主体，与证据表主体对主体。查询侧（`callees`、`callers`、
  `context`）支持主模板名（默认返回全部实例的并集且不截断，首行输出模板
  提示并在 JSON 中附带 `template` 字段）与 `名字<实参>` 写法（在深度为零的
  尖括号处切开，按词法记号规范化比对实例，仅返回该实例的调用目标或调用者；
  未命中时列出已知实例）；`callers` 的深度 1 调用点同时标注所调实例。实例
  写法每个实例一个样子：函数模板与成员函数模板的实例都带自己的模板实参
  （`blend<int>`、`Plain::tmpl_member<double>`、`Box<int>::tmpl_member<int>`，
  实参取自引擎对实例声明的精简打印并经词法切分定位平衡尖括号），首行提示
  给出的是已知实例的真实写法，照着它查一定对得上。
- 走查实现与预算只有一份：抽取层与分析层共用 `cg.clang.capi.instwalk` 里
  同一套两阶段广度优先走查器（同源种子扫描、折回主模板、去重、逐层排空次序
  与单翻译单元预算都在此唯一实现里），两层各自只提供遇到实例与体内调用点时
  的处理回调，因此发现的实例集合、次序与截断点完全一致。无函数体定义的仅
  声明实例不入队、不参与实例记账。被预算截断的实例两层都不走函数体——既不
  产出证据，也不在分析层落下虚调用点与派发边，按“本源文件没有实例”处理。
  已知边界：头缓存开启时抽取层对命中缓存的头文件只回放分区、跳过对应头文件
  的种子扫描，分析层照常走查，两层的发现面在这些头文件里不相同（头缓存默认
  关闭）。
- 一个模板调用点被多个实参类型实例化成不同虚方法时，在 `call_sites`
  表里按 `(caller_id, file_id, line, col, callee_key)` 各自独立成行，
  不再把不同虚方法合并成单行（每行保留各自目标虚方法的被调方各列，与
  实例入库的先后次序无关，编译数据库的两种顺序、增量与全量落出同一组
  行）；只有命中同一目标虚方法的多个实例会在对应行上合并静态接收者类型
  集合（`receiver_static`）。实例新增、缩减或归零时，按目标虚方法分别
  重算存活行的静态接收者类型集合或删除失去全部实例支撑的对应行。

## 7. 线程策略

索引并行解析、串行入库：

- 一个工作线程池（`std::jthread`、`--jobs N`、默认 auto =
  `min(cores-2, 12)`）运行纯函数的每 TU 抽取；每个工作线程各自拥有自己
  的 `CXIndex` 与 `CXTranslationUnit` 生命周期（libclang：二者都不得跨
  线程），且每个 `CXString` 都在所属线程上于 `cg.clang`/`cg.extract`
  内部物化为 `std::string`，因此离开工作线程的只有纯 `TuExtract` 数据；
- 任务按最长优先（主文件大小）分发——语料分布是重尾的，最大的 TU 必须
  最先启动；
- 所有 DB 写入发生在调用线程上、线程池汇合之后，按 compile-db 顺序、
  在单个批量事务内——对任意工作线程数，存储的行都与串行运行一致（有一
  个 ctest 钉住这一点）；
- SQLite 以 threadsafe=1 编译（已验证）并以 WAL 打开；将来的多读者查询
  路径无需 schema 变更。

## 8. 第三方接线（3rdParty/CMakeLists.txt）

参考项目的函数风格（每包一个 `_cpm_add_*` / `_config_*` 函数、STATUS
消息、静态最小配置、版本钉住），CPM 形态。顶层 CMakeLists 依次执行：
`cmake_minimum_required(3.28)` → 版本条件的
`CMAKE_EXPERIMENTAL_CXX_IMPORT_STD` 门（§10.1）→
`project(cpp-code-graph LANGUAGES C CXX)`（yyjson 需要 C）→ C++23 全局
设置 → CPM 引导（缓存在 `.cpm-cache`，已预热）→ `add_subdirectory(3rdParty)`
→ `add_subdirectory(src)` → `include(CTest)` + tests。

```cmake
# 3rdParty/CMakeLists.txt — sketch; the full proven recipes live in the
# committed 3rdParty/CMakeLists.txt itself
set(GITHUB_MIRROR_URL "https://github.com" CACHE STRING "GitHub prefix override")

# System libs resolve through the ADAPTIVE discovery policy (section 8.6):
# compiler-derived root -> standard find_* search -> CCG_*_ROOT override
# (which wins when set) -> FATAL_ERROR naming the override. Sketch:

function(_config_sqlite3)               # system sqlite3 STATIC (user decision)
    # Raw file name beats find_package(SQLite3): the find module resolves
    # libsqlite3.dll.a on this MinGW-style toolchain (probe-measured).
    set(CCG_SQLITE3_ROOT "" CACHE PATH "sqlite3 prefix override")
    set(CG_SQLITE3_ROOT "" CACHE PATH "deprecated alias of CCG_SQLITE3_ROOT")
    # override set -> search ONLY under it; else CCG_TOOLCHAIN_ROOT (derived
    # from CMAKE_CXX_COMPILER) with NO_DEFAULT_PATH, else plain find_*.
    # Still not found -> FATAL_ERROR naming CCG_SQLITE3_ROOT.
    # sqlpp23's own find_package(SQLite3) picks these cache entries up:
    set(SQLite3_INCLUDE_DIR "${SQLITE3_INCLUDE_DIR}" CACHE PATH "" FORCE)
    set(SQLite3_LIBRARY "${SQLITE3_STATIC_LIBRARY}" CACHE FILEPATH "" FORCE)
    add_library(cg_sqlite3 INTERFACE); add_library(cg::sqlite3 ALIAS cg_sqlite3)
    target_include_directories(cg_sqlite3 INTERFACE "${SQLITE3_INCLUDE_DIR}")
    target_link_libraries(cg_sqlite3 INTERFACE "${SQLITE3_STATIC_LIBRARY}")
endfunction()

function(_config_libclang)              # system libclang via import lib (NOT libclang.a!)
    set(CCG_LLVM_ROOT "" CACHE PATH "LLVM/libclang prefix override")
    set(CG_LIBCLANG_ROOT "" CACHE PATH "deprecated alias of CCG_LLVM_ROOT")
    # same chain; import lib candidates libclang.dll.a (MSYS2) / libclang.lib
    # (LLVM layout); CCG_LIBCLANG_BIN (bin dir of the found prefix) feeds the
    # test PATH prepend and the opt-in DLL-copy closure.
    add_library(cg_libclang INTERFACE); add_library(cg::libclang ALIAS cg_libclang)
    target_include_directories(cg_libclang INTERFACE "${LIBCLANG_INCLUDE_DIR}")
    target_link_libraries(cg_libclang INTERFACE "${LIBCLANG_IMPLIB}")
endfunction()

# CPM packages — call order matters (pfr target must exist before cpp_yyjson
# validates CPPYYJSON_PFR_TARGET). Pins and OPTIONS verbatim below
# (all proven GREEN on this machine):
#   pfr        boostorg/pfr            boost-1.92.0                       -> Boost::pfr
#   yyjson     ibireme/yyjson          0.13.0 (static, tests/doc/misc/fuzzer OFF)
#   cpp_yyjson BombaxCeiba/yyjson-cpp  2ed9d20e485a5040e64165b8990ed0682dce458c (GIT_SUBMODULES "",
#              GIT_SHALLOW FALSE, CPPYYJSON_PFR_TARGET=Boost::pfr, CPPYYJSON_USE_STD_FORMAT=ON, test/bench OFF)
#   sqlpp23    rbock/sqlpp23           0.70
#              (BUILD_SQLITE3_CONNECTOR=ON, BUILD_WITH_MODULES=ON -> import sqlpp23.core / sqlpp23.sqlite3)
#   tree-sitter        tree-sitter/tree-sitter          v0.27.1 (DOWNLOAD_ONLY; lib/src/lib.c -> cg::treesitter)
#   tree-sitter-bash   tree-sitter/tree-sitter-bash     v0.25.1 (DOWNLOAD_ONLY; src/parser.c + src/scanner.c -> cg::treesitter_bash)
#   pcre2      PCRE2Project/pcre2 release archive pcre2-10.49 (URL + SHA256; static pcre2-8-static -> cg::pcre2, no JIT)
#   xxhash     Cyan4973/xxHash          v0.8.4 (DOWNLOAD_ONLY; xxhash.c -> cg::xxhash)
# All: SYSTEM YES, EXCLUDE_FROM_ALL YES; the git ones GIT_SHALLOW TRUE (cpp_yyjson: FALSE),
# URLs "${GITHUB_MIRROR_URL}/<org>/<repo>.git"

_config_sqlite3()
_config_libclang()
_cpm_add_pfr()
_cpm_add_yyjson()
_cpm_add_yyjson_cpp()
_cpm_add_sqlpp23()
_cpm_add_treesitter()
_cpm_add_treesitter_bash()
_cpm_add_pcre2()
_cpm_add_xxhash()
```
消费规则（单一所有者、GMF include 位置）：

- `cg_core` 链接 `cg::sqlite3`、`cg::libclang`、`sqlpp23::sqlite3_module`
  （连带拖入 `sqlpp23::core_module`）、`cpp_yyjson::cpp_yyjson`、
  `cg::pcre2`（PCRE2 10.49，静态库，解释器档、不开即时编译；目标公开
  头文件目录与静态链接宏）、`cg::xxhash`（xxHash v0.8.4，静态库；上游
  把构建清单放在 `build/cmake` 下、仓库根目录没有，内容包管理器只下载
  不配置，由接线脚本把 `xxhash.c` 编成静态库，头文件目录经目标公开）。
- sqlpp23 被直接 import（`import sqlpp23.core; import sqlpp23.sqlite3;`）
  ——在本工具链上已验证；不需要包装 .ixx。原生 DDL/PRAGMA 经连接的调用
  运算符 `db(R"(...)")` 走；手写的 schema 结构在 GMF 中使用仅宏头文件
  （正是 sqlpp23 自己的模块测试模式）。这些坑是铁律（探针命中）：
  用 `std::int64_t` 不用 `int64_t`；select 结果以非 const 存储；
  `order_by(col.asc())`。
- sqlite3.h 被 `cg.db.store` 家族的 `cg.db.store.statements`、
  `cg.db.store.core`、`cg.db.store.base`、`cg.db.store.symbols`、
  `cg.db.store.sidecaches`、`cg.db.store.lease` 六个单元，以及
  `cg.db.native`、`cg.db.hookjournal.connection`、
  `cg.msbuild.wrap`、`cg.msbuild.pipeline.wraplog`
  四个单元，共十个单元的全局模块片段包含（tests 的 handle、schema-mirror、
  hookjournal、hookjournal.raw 与 hook.lookup.journal 五个测试单元也包含）。
  宏不跨模块边界，所以用到 SQLITE_OPEN_* 旗标宏或结果码宏的单元只能自己
  包含；`cg.db.store` 家族里哪个单元的代码写了 sqlite3 接口或宏，哪个单元
  就自己包含（语句表单元只用旗标宏；门面与其余六个层单元不含）。
  `cg.db.store` 家族另有五个单元直接调用预编译语句的准备、绑定与执行、语句
  追踪等 sqlite3 C 接口（实现结构、链头、符号、旁路缓存、租约），它们与
  `cg.db.native` 同属封装单元清单里的 SQLite 封装单元；`cg.db.native` 是清单
  里供其它单元手写语句用的封装处，`cg.db.hookjournal.connection`
  只用旗标宏与结果码宏、语句经 `cg.db.native` 跑，`cg.msbuild.wrap`
  另执行裸 SQL 语句并调用
  `sqlite3_busy_timeout`，`cg.msbuild.pipeline.wraplog` 只调用
  `sqlite3_busy_timeout`。src 下实际用到的旗标只有
  `SQLITE_OPEN_READWRITE` 与 `SQLITE_OPEN_CREATE`。
- yyjson-cpp 只能经 `cg.util.json` 的门面触达。
- PCRE2 只能经 `cg.util.pcre2` 的再导出触达；只有 `cg.util.regex` 与
  它的测试导入该单元。
- xxHash 只能经 `cg.util.xxhash` 的门面触达：库头文件只出现在该单元的
  全局模块片段，库函数与库类型对导入方不可见；对外给种子为零的查表函数
  （64 位函数另有一个直接收文本的重载），另有一个带种子的 64 位函数只给
  分析快照的文件整体摘要用。
- libclang 只能经 `cg.clang.capi` 的导出触达。
- SQLite 3.54.0 amalgamation 只是已文档化的升级路径——v1 不要接线。

### 8.5 cmake/CcgUtils.cmake

```cmake
function(ccg_add_modules target base_dir)          # append .ixx files as one PUBLIC module file set
    target_sources(${target} PUBLIC FILE_SET CXX_MODULES
                   BASE_DIRS ${base_dir} FILES ${ARGN})
endfunction()

function(ccg_add_dir_modules target dir)            # 子目录清单 src/<层>/modules.cmake 用：文件名相对 dir；新增单元写进所属层的清单
    ccg_add_modules(${target} "${CMAKE_CURRENT_SOURCE_DIR}" ${dir}/${ARGN})
endfunction()

function(ccg_module_target target)                 # C++23 + import std, once per module-owning target
    set_target_properties(${target} PROPERTIES CXX_MODULE_STD ON)
    target_compile_features(${target} PUBLIC cxx_std_23)
endfunction()

# Toolchain derivation (section 8.6 step 1) — computed at include time:
get_filename_component(CCG_TOOLCHAIN_BIN "${CMAKE_CXX_COMPILER}" DIRECTORY)
get_filename_component(CCG_TOOLCHAIN_ROOT "${CCG_TOOLCHAIN_BIN}" DIRECTORY)

function(ccg_add_test name)                        # test exe: links cg_core + harness, PATH for runtime DLLs
    add_executable(${name} ${ARGN} tests/test_harness.ixx)
    ccg_add_modules(${name} "${CMAKE_SOURCE_DIR}" ${ARGN} tests/test_harness.ixx)
    # ... link cg_core; then prepend the DERIVED bin dirs (libclang bin +
    # compiler bin, normally the same directory):
    #   ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${CCG_LIBCLANG_BIN};..."
endfunction()

option(CCG_COPY_RUNTIME_DLLS "Copy toolchain runtime DLLs beside built executables" OFF)
# ccg_toolchain_dlls(out) globs the closure from the resolved LLVM prefix
# (libclang.dll / libc++.dll by name, libLLVM-* / libxml2-* / libffi-* /
# libiconv-* by pattern; missing entries skip with a STATUS line).
# ccg_copy_dlls_after_build(target dll...) — proven POST_BUILD copy_if_different loop,
# used only when CCG_COPY_RUNTIME_DLLS=ON.
```
（确切的函数体在仓库中；上面的形态是已验证的。）

### 8.6 工具链可移植性（发现策略）

任何构建输入或随附二进制都不含机器绝对的工具链路径（由
`ccg_portability_scan` ctest 钉住）。每个工具链位置都经同一个四步策略
解析：

1. **从实际使用的编译器推导。** configure 期：对 `${CMAKE_CXX_COMPILER}`
   做 `get_filename_component(... DIRECTORY)` 两次——编译器 `bin/` 的父
   目录即工具链根（cmake/CcgUtils.cmake 中的 `CCG_TOOLCHAIN_ROOT`）。
   这适用于任何 MSYS2 式前缀（clang64/ucrt64/mingw64）与标准 LLVM 布局；
   CMake 在 `project()` 期间把以 PATH 名字给出的编译器（CMakePresets.json
   里的 `"CMAKE_CXX_COMPILER": "clang++"`）解析为完整路径。运行期：已加载
   `libclang.dll` 的目录（Windows 模块 API；`windows.h` 的 include 位于
   `src/clang/clang.driver.ixx` 的全局模块片段中），然后一次 PATH 搜索。
2. **标准搜索回退。** configure 期：当第 1 步无命中时用普通
   `find_path`/`find_library`/`find_file`（不带 `NO_DEFAULT_PATH`）。
   运行期：`PATH` 上第一个 `clang++`/`clang`。
3. **覆盖变量优先。** configure 期：缓存变量 `CCG_LLVM_ROOT`、
   `CCG_SQLITE3_ROOT`（默认为空；一旦设置只搜索它们——不静默回退到另一
   个安装；`CG_LIBCLANG_ROOT` / `CG_SQLITE3_ROOT` 继续作为弃用别名工作）。
   运行期：环境变量 `CCG_LLVM_ROOT` 或 `ccg index --llvm-root DIR`——它们
   定位的是驱动器，绝不是裸 include 路径。
4. **失败要响亮。** 仍未解析 → 点名覆盖变量的可行动错误（configure：
   `message(FATAL_ERROR)`；运行期：抛出点名 `CCG_LLVM_ROOT` /
   `--llvm-root` 的错误）。绝不硬编码绝对路径，绝不带着错误猜测静默成功。

运行期的 include 知识来自**向驱动器询问**而非字面量：
`clang++ -print-resource-dir` 给出资源目录；`clang++ -E -v -x c++ -`
（以及 `-x c`）的 stderr 中 `#include <...> search starts here:` /
`End of search list.` 之间的块给出本安装的默认 include 搜索顺序。报告出的
列表喂给 `fallback_argv()`（逐字、按报告顺序）与 `driver_supplement` 的
隐式 include 注入（去掉资源 include 条目，它由 `-resource-dir` 旗标携带）。
结果在进程生命周期内缓存。

**机器本地的编译器逃生通道。** CMakePresets.json 按 PATH 名字解析编译器。
需要显式钉住的机器在项目根旁边创建自己的 `CMakeUserPresets.json`（绝不
提交；CMake 自动合并它），只覆盖编译器缓存变量：

```json
{
  "version": 6,
  "configurePresets": [
    {
      "name": "clang-dev-local",
      "inherits": "dev",
      "cacheVariables": {
        "CMAKE_C_COMPILER": "C:/opt/LLVM/bin/clang.exe",
        "CMAKE_CXX_COMPILER": "C:/opt/LLVM/bin/clang++.exe"
      }
    }
  ]
}
```
`cmake --preset clang-dev-local` 随即以该工具链配置；configure 期发现自动
跟上（第 1 步从钉住的编译器推导根），且当头文件/库位于别处时
`CCG_LLVM_ROOT`/`CCG_SQLITE3_ROOT` 仍可用。

### 8.7 AddressSanitizer 开关（CCG_USE_ASAN，cmake/CcgAsan.cmake）

sanitizer 是参考项目风格的构建选项（使用 ASAN 的惯用法），绝不是预设
旗标；任何旗标都不写入缓存 `CMAKE_*_FLAGS` 条目或工具链文件。一个三态
缓存 STRING 在 configure 时解析一次：

| `CCG_USE_ASAN` | 含义 |
|---|---|
| `''`（默认） | AUTO——当且仅当正在构建 `CCG_ASAN_CONFIGS` 之一时启用。单配置：`CMAKE_BUILD_TYPE` 不区分大小写比较；多配置：生成器配置集合中的任意一个。 |
| `ON` | 强制启用（仍只针对 `CCG_ASAN_CONFIGS` 配置）。 |
| `OFF` | 强制禁用（`clang-dev` 预设钉住此值：快速迭代树保持无 sanitizer；`cmake --preset clang-dev -DCCG_USE_ASAN=ON` 覆盖该钉住）。 |

`CCG_ASAN_CONFIGS`（默认 `Debug`）是被插桩集合，也是已文档化的逃生通道：
`cmake -G "Ninja Multi-Config" -DCCG_ASAN_CONFIGS="Debug;Release"` 也插桩
Release；仅强制 `CCG_USE_ASAN=ON` 绝不扩大集合（多配置的 ON 树仍只插桩
Debug，除非扩展列表；单配置的 ON 树若其构建类型不在列表中，会得到响亮的
WARNING，而不是静默未插桩、却号称"已消毒"的构建）。

编译旗标的传送方式：开关激活期间，旗标被追加到恰好 `CCG_ASAN_CONFIGS`
各项的按配置 `CMAKE_CXX_FLAGS_<CONFIG>` 变量——configure 期作用域使它们
不进入任何缓存条目、预设与工具链文件。它们最初以
`$<$<CONFIG:Debug>:...>` 生成器表达式搭载在项目目标上，但 CMake 4.4 按
消费者合成的模块 BMI 目标（`<provider>@synth_N`，为 `std.ixx` 与跨目录
消费的 sqlpp23 模块接口而建）在无配置的上下文中捕获消费目标的
`COMPILE_OPTIONS`，生成器表达式在那里错误求值为 TRUE，把
`/fsanitize=address` 泄漏到了 Release/RelWithDebInfo ninja 文件中的 6 条
合成 BMI 规则上（实测）。生成器即使对合成规则也按配置展开旗标变量，从而
恢复了该保证：

```cmake
set(CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG} -fsanitize=address -fno-omit-frame-pointer")
target_link_options(t   PRIVATE $<$<CONFIG:Debug>:-fsanitize=address>)  # clang executables
```

因此在多配置树（Ninja Multi-Config）中只有列出的配置被插桩，Release 产物
不含 `__asan` 符号。变量传送的作用域副作用：树中每个 C++ 目标都带这些
旗标编译（含第三方 C++；C 目标如 sqlite/yyjson amalgamation 不受影响）
——覆盖比旧的"仅项目目标"作用域更深，而那些模块 BMI 本来就已通过合成
规则泄漏被插桩。`ccg_module_target()`（cmake/CcgUtils.cmake）仍为每个
项目目标调用 `ccg_asan_target()` 以覆盖链接侧：clang 可执行文件在链接时
得到 sanitizer，外加下文的运行时 DLL 拷贝；MSVC 可执行文件每目标无需
任何处理。预设完全不带 sanitizer 旗标：`clang-dev-asan` 预设不钉开关，
让 AUTO 插桩其 Ninja Multi-Config 树的 Debug 配置（`cmake --build
--preset clang-dev-asan` 构建该配置）；`clang-dev` 钉住
`CCG_USE_ASAN=OFF`（开关状态而非旗标——旗标只来自上面的选项逻辑）。

运行时 DLL：被插桩的可执行文件动态链接 ASAN 运行时（本 ABI 上为
`libclang_rt.asan_dynamic-x86_64.dll`）。它经 8.6 节策略发现、编译器优先：
编译器的 bin 目录（MSYS2 式前缀把它放在那里），然后编译器前缀下的
`lib/clang/<version>/lib/windows|bin`，再然后 `CCG_LLVM_ROOT` 覆盖前缀
作为附加根——覆盖绝不能遮蔽编译器自带的运行时，因为运行时 ABI 必须与
给代码插桩的编译器匹配。DLL 缺失是 WARNING，绝不致命（PATH 仍是开发期
回退）。找到时，它在 POST_BUILD 拷贝到每个被插桩可执行文件旁（与
`ccg_copy_dlls_after_build` 同一 `copy_if_different` 机制，用同一
`$<CONFIG:...>` 生成器表达式 + `COMMAND_EXPAND_LISTS` 按配置守卫，因此
在多配置树中构建未被插桩的配置时不拷贝任何东西）。

**已知第三方交互（正当的缓解措施，探针实测）。** 在 ASAN 下，libclang
的 SEH 崩溃恢复会拦截 ASAN 运行时良性的第一机会访问违例（其惰性影子页
提交）并误报为 `CXError_Crashed`（"libclang: crash detected during
parsing"）——这是未插桩的 `libclang.dll` 跑在已插桩进程内的产物，不是
项目内存错误（从不产生 ASAN 报告；cdb 显示被吞掉的异常正是 ASAN 运行时
自己的影子内存写，且关闭恢复后同一解析成功）。因此插桩的测试运行经测试
的 `ENVIRONMENT_MODIFICATION`（cmake/CcgUtils.cmake 的
`ccg_test_path_mods`，仅在 `CCG_USE_ASAN` 激活时应用）设置
`LIBCLANG_DISABLE_CRASH_RECOVERY=set:1`；ASAN 自己的异常处理器仍处理那些
访问违例。

**生成器限制（探针实测）。** 本项目已验证的多配置情形是
`Ninja Multi-Config`，与 `import std` 模块构建的 Ninja 家族约束一致。普通
Visual Studio 生成器探针（`cmake -G "Visual Studio 17 2022"`）在本机上
于任何模块问题之前即失败，报
`Generator "Visual Studio 17 2022" could not find any instance of Visual
Studio.`——未安装任何 VS 实例；无论如何，Ninja 家族仍是此处唯一受支持
的生成器家族。

### 8.8 clang-tidy 门禁（`tidy` 目标，cmake/CcgTidy.cmake）

检查集位于源码根的 `.clang-tidy`，改编自一个同级项目的配置（唯一改动：
`HeaderFilterRegex` 匹配本树的 `cpp-code-graph/(src|tests)/` 而非那个项目
的源目录——第三方与运行历史/构建树永不匹配）。一条命令经构建树的
`compile_commands.json` 跑遍每个项目模块单元（`src/**/*.ixx`、
`tests/*.ixx`）：

```
cmake --build --preset clang-dev --target tidy
```
该目标先重建每个拥有模块的目标（`cg_core`、`ccg`、测试可执行文件——由
`ccg_module_target` 以 `CCG_MODULE_TARGETS` 全局属性跟踪），因为
clang-tidy 解析模块单元时要读取这些目标产出的 BMI；随后 runner
（cmake/ccg-tidy.cmake）以 `-p <build dir>` 调用一个 clang-tidy，并对任何
项目代码发现项让目标 FAIL（clang-tidy 本身对纯警告退出 0），附按检查的
汇总。clang-tidy 23 在该模式下原生解析具名模块单元：编译数据库中每单元
的 `@<unit>.modmap` 响应文件携带 `-x c++-module` + `-fmodule-file=`
旗标，因此 `import std;`、项目模块与 sqlpp23 模块 BMI 全部可解析
（`-extra-arg=-Wno-unused-command-line-argument` 抑制
`-fmodule-output` 在 syntax-only 模式下制造的驱动器噪声）。依赖再分析由
runner 去重。

二进制发现遵循 8.6 节策略的 ASAN 运行时变体：先编译器自己的 bin 目录，
然后默认搜索，再然后 `CCG_LLVM_ROOT` 覆盖的 bin 作为附加提示——编译器
前缀永远获胜，因为 BMI 有版本锁（另一个 LLVM 构建的 clang-tidy 读不了
本编译器的 .pcm 文件）；预置 `CCG_CLANG_TIDY_EXECUTABLE` 可跳过搜索。
运行有意设计为串行：本工具链的 clang-tidy（23.1.3）没有原生 `-j`
工作进程选项（探针实测：被拒绝并提示 "Did you mean '-h'?"），而随附的
`run-clang-tidy` 包装器会给门禁添加 python 依赖。

## 9. DLL 运行时策略与按库（per-db）的 LLVM 引擎

已验证事实：任何真实 C++ 可执行文件在 OS 组件之外
恰好只需要 `libc++.dll`（1.55 MB，msys2 clang64 的 bin 目录）；sqlite3
静态链接（零 sqlite DLL 导入——已在导入表层面验证）。**ccg.exe 完全不
导入 libclang**（既定设计）：LLVM 引擎——其解析产出某个数据库的那个
libclang——是按库的世界观，且是运行时加载的（cg.clang.loader：Windows 上
`LoadLibraryExW(..., LOAD_WITH_ALTERED_SEARCH_PATH)` / POSIX 上
`dlopen(RTLD_NOW|RTLD_LOCAL)`），经 cg.clang.capi 中的 clang-c 分发表调度
（其他任何地方零直接 clang-c 调用；每个可执行文件的导入表都验证了这一
缺席）。

- 引擎解析顺序：数据库的 `llvm-path` 配置（`ccg config set llvm-path
  <prefix-or-libclang-file>`），然后 `--llvm-root`，然后 `$CCG_LLVM_ROOT`，
  然后默认发现——PATH 上的 clang 驱动器点名工具链，其根提供
  `libclang.dll`/`libclang.so`（在驱动器旁边以及 `bin/` 或 `lib/` 之下；
  PATH 条目可能带尾部分隔符或点）。解析不到任何东西的已配置根、或加载
  失败的库，是点名旋钮的可行动错误——绝不静默回退到另一个引擎。
  `--llvm-root` 是会话级覆盖，仅当数据库未钉引擎时生效：数据库的
  `llvm-path` 永远压过旗标，败给钉住的旗标会以一条说明公布（习惯性旗标
  不得静默改变刻意钉住的数据库的世界观）。
- 补充驱动器跟随引擎（一个世界观 = 一个安装）：驱动器解析先锚定在已加载
  库的位置——其目录，然后按 `bin/` 与 `lib/` 布局取安装前缀——之后才回退
  到 `$CCG_LLVM_ROOT` 与 PATH（这些回退为仅有引擎的布局而存在，例如旁边
  没有驱动器的孤立 `libclang.dll`）。`--llvm-root` 覆盖仅当旗标确实选中了
  引擎时才引导驱动器；补充信息绝不静默描述与正在解析的安装不同的另一个
  安装。两条顺序不变量在每条路径上保证这一点（已审计）：引擎在本次运行
  中第一个驱动器消费者之前被解析并加载——包括自构建的每 TU 基线向量，
  它们由被钉住/被旗标选中的引擎自己的驱动器构建——并且 cg.clang.driver
  中的驱动器缓存以 `loaded_clang_library_path()` 为键，因此静息态切换引擎
  （一个进程索引多个数据库，例如 `ccg msbuild --all`）会重新解析驱动器，
  而不是沿用上一个引擎的补充信息。
- 引擎身份与 argv 摘要、TU 集合增量并列为索引新鲜度的第三支柱：每次索引
  运行把解析出的库路径 + 已加载引擎的版本串记入 meta（`llvm_engine_path`、
  `llvm_version`）；解析出的引擎在任一值上不同则强制全量（世界观变更）。
  特性之前的数据库没有记录的身份——引擎未知——因此升级后第一次运行重
  解析一次，然后记录。
- 生命周期：第一个 `cg.clang::Index`（或显式 CLI 加载）完成解析 + 加载。
  库句柄先由装载路径上的 `Library` 对象持有，全部步骤成功之后才显式交出
  所有权、登记进引擎状态，中途失败的装载由该对象的析构卸载。此后
  句柄在进程生命周期内保持映射——有意地永不释放，因为 libclang 的静态
  初始化器会安装进程级全局崩溃恢复状态（Windows 上的向量化 SEH 处理器），
  FreeLibrary/dlclose 不会撤除它：实测的加载/卸载/重载循环在启用崩溃恢复
  时让下一次解析段错误，只有 `LIBCLANG_DISABLE_CRASH_RECOVERY=1` 才正常。
  Index 对象存活期间拒绝在进程中途切换引擎；静息态切换保持前一个句柄
  映射（其处理器入口仍指向已映射代码，因此多份并存无害）。
- 运行时其余部分的策略：**开发用 PATH，打包用选择性拷贝。**
  - 开发构建、ctest 与工作流 shell 依赖工具链 bin 目录（例如 msys2
    clang64 的 bin 目录）已在 PATH 上（已在工作流环境中验证）。测试注册
    还经 `ENVIRONMENT_MODIFICATION` 前置该目录，因此 ctest 无论调用方
    shell 如何都稳健——这同时喂给默认引擎发现。
  - `CCG_COPY_RUNTIME_DLLS=ON`（默认 OFF）启用 POST_BUILD 的
    `copy_if_different`，把 ccg 自己的运行时（`libc++.dll` 等）拷到每个
    可执行文件旁，得到可发布、独立可运行的 `ccg.exe`——绝不默认开启。
    以前的 ~194 MiB libclang.dll + libLLVM-* 闭包有意不再拷贝：引擎按
    数据库解析，绝不通过可执行文件旁的文件。
  - ASAN 运行时 DLL 是唯一常设例外（8.7 节）：凡 `CCG_USE_ASAN` 给某次
    构建插桩，约 0.6 MiB 的 `libclang_rt.asan_dynamic-x86_64.dll` 总会拷
    到每个被插桩可执行文件旁（按配置守卫），因为没有它，加载器会在启动时
    杀死进程，PATH 查找来不及帮忙。
  - sqlite3 在两种模式下都保持静态（经济性）。
  - 逃生通道保留在文档中、不接线：`-static-libstdc++` 可把 libc++ 并入
    exe，万一将来需要完全自包含的产物。

### 崩溃转储防护（进程级）

`main` 的第一行（先于一切 ccg 初始化）读一次 `CCG_CRASH_DUMP_DIR`：
有值才武装全套崩溃回调——零配置等于零行为变化，没有值时崩溃行为与
不挂载逐位一致。武装内容：dbghelp 预加载（崩溃现场再加载要过
loader lock 且堆可能已坏）、常驻转储线程、`SetUnhandledExceptionFilter`
（主拦截层）、`signal(SIGABRT)` 与 `std::set_terminate`（abort 家族的
唯一出口与 terminate 双保险）、主线程 `SetThreadStackGuarantee`；MSVC
侧另挂纯虚调用与 UCRT 非法参数处理器（后者不挂则默认走快速失败）。
MSVC 与 clang64（LLVM-mingw 纯 Win32 程序，无 POSIX 仿真层）双构建的
崩溃形态矩阵全部实测通过（见 tests/ 的 ccg_crashdump_matrix 闸门）；
矩阵覆盖面含 MSVC 的 Debug 配置——Debug 版 CRT 的 `abort()` 默认先弹
模态消息框，挂载侧须同时清 `_CALL_REPORTFAULT` 与 `_WRITE_ABORT_MSG`
两个行为位，abort 才静默进入 SIGABRT 处理器；同因的非法参数校验在进
处理器之前还前置一个默认模态的 `_CRT_ASSERT` 断言报告，须改道非模态
通道。

- **为什么是专用转储线程**：栈溢出时崩溃线程只剩残栈——探针实测
  单线程原地写转储（含 dbghelp 预加载、栈余量预留两种救法）五连
  全部只留 0 字节文件；改为崩溃线程只发一个事件、由栈完好的常驻
  线程写盘后十连全成——CrashPad/Breakpad 的同款架构。崩溃线程侧的
  处理逻辑压到几个系统调用（原子闸 + `SetEvent`）；30 秒回执上限防
  写盘卡死留下僵尸进程；并发崩溃由原子闸收敛——多线程同秒崩溃
  恰好产生一份转储（multiav 竞态十连实测）。写完以原异常码
  `TerminateProcess`，退出码语义与不挂载时一致。
- **可拦面（如实定界，不夸大）**：拦得住——访问违例、栈溢出、堆
  破坏（0xC0000374）、未捕获 C++ 异常（0xE06D7363）、abort、纯虚
  调用、UCRT 非法参数（须挂处理器，不挂则属快速失败）；拦不住——
  快速失败族（`__fastfail` / `RaiseFailFastException`、MSVC 栈保护
  cookie 校验失败），它们按 Windows 设计绕过一切用户态回调（实测
  连向量化异常处理器也拦不到），退出码 0xC0000409/0xC0000602。
  退出码口径：多数形态以原系统异常码终止；纯虚调用与 UCRT 非法
  参数两形态本无系统异常码，以可辨析的应用自定义码终止——
  0xE0000002（纯虚）/ 0xE0000003（非法参数）。
- **与既有恢复层的边界**：`cg.util.guard` 的 run_guarded 帧内吞掉的
  first-chance 硬件故障到不了进程级过滤器（不误转储）；栈溢出不在
  其白名单、会传播过来（正确转储）；libclang 的向量化恢复层只在
  PARSE 上下文内吞异常，上下文外放行——零冲突。
- **与系统级 WER 的互补**：WER LocalDumps 走内核路径，能收快速
  失败族（应用内拦不到的那部分）；本机制收其余全部且不依赖机器
  配置。两者并存无冲突：本机制写完转储以原异常码终止，异常已被
  处理，WER 不会再介入同一次崩溃。
- **崩溃态写盘纪律**：处理器与写盘路径只用系统 API + 静态/栈上
  缓冲（CRT 堆可能已被堆破坏波及，std::string/malloc 一律禁入）；
  转储文件名 `ccg-<进程号>-<年月日>-<时分秒>.dmp`（进程号 + 秒级
  时间戳保证跨进程不撞名）；目录逐级自动创建；写失败把 GetLastError
  报到 stderr。
- **ASAN 构建**：ASAN 拦截器先于本机制报告并终止，ASAN 构建下本
  机制大概率收不到——ASAN 自己的报告即是诊断材料。

## 10. 裁决与偏差

1. **CMake 是 4.4.4 而非 4.2.1**（探针实测）。import-std 门的 UUID 必须
   在 `project()` 之前按版本条件选择：

   ```cmake
   if(CMAKE_VERSION VERSION_GREATER_EQUAL 4.3)
       set(CMAKE_EXPERIMENTAL_CXX_IMPORT_STD "f35a9ac6-8463-4d38-8eec-5d6008153e7d")
   else()
       set(CMAKE_EXPERIMENTAL_CXX_IMPORT_STD "d0edc3af-4c50-42ea-a356-e2862fe7a444")
   endif()
   ```

   随之而来的 `(experimental)` configure 警告是预期噪声。按目标的
   `CXX_MODULE_STD ON` + 显式 `CMAKE_CXX_STANDARD 23` +
   `CMAKE_CXX_STANDARD_REQUIRED ON` 仍然必需。

2. **`cg.util.json` 中的 assert 垫片**：`cpp_yyjson.hpp` 使用 `assert`
   约 70 次却不 include `<cassert>`，而 `import std;` 无法导出宏。在
   `util.json.ixx` 的 GMF 中、include 之前放

   ```cpp
   #ifndef assert
   #define assert(expr) ((void)0)   // no-op, matches NDEBUG builds
   #endif
   ```

   第三方 assert 保持禁用（等价于 release 的行为）；项目代码任何地方都
   没有 `#include <assert.h>`。

3. **测试夹具是数据，不是源码。** `tests/fixtures/**` 下的文件是
   libclang 的解析输入（传统基于 `#include` 的 C++，因此不带 `-fmodules`
   也能解析），绝不参与我们的构建编译，绝不 import。全 `.ixx` 规则适用
   于编入项目的代码。夹具作为普通数据文件提交。

4. **`app.main` 内的 `export int main()`** 是纯模块可执行文件的已验证
   模式（良性的 `-Wmain-attached-to-named-module`）。

5. **不用 git，不写项目树之外**；`make` 若真要用，是 msys2 usr/bin 的
   `make.exe`（仍不在 Git Bash PATH 上——两次实测）。

6. **libclang 解析基线**（TU 没有可用条目时的每 TU 基线）：`-std=c++23`
   加本安装的 clang 驱动器报告的 include 搜索列表（`-E -v` 的 stderr
   询问，8.6 节；运行时发现并缓存——绝不烘焙路径）；资源目录来自
   `-print-resource-dir`，仅当某个树需要时加入重放。首选策略是逐字重放
   compile_commands。该基线不是目录回退扫描：`ccg index` 需要编译数据
   库，没有就报错退出（C++ 没有有意义的简单回退；错误的图比缺失的图更
   糟）。基线只服务自构建中被改路由绕开重放的单元（例如 cl 路由的模块
   单元）与 PCH 影子路径。

7. **按文件唯一抽取已结案——永远不要再规划。** 混合方案"对每个 TU 先做
   轻量计数遍历，再按唯一文件抽取一次符号/边"曾在来自四个项目的 14 个
   真实 TU 上实测（相同解析选项、`DetailedPreprocessingRecord |
   KeepGoing`、3 次热重复 + 1 次冷遍历）并被否决。相对
   `parse + extract` 的完整抽取模拟实测开销：两个真实参考语料库上 5.0%
   与 6.7%，ccg 自己的树上 8.1%。轻量遍历本身热态花费该抽取的 28%、冷态
   33%，却不产出任何图数据，因此最好情形的净节省约 0.64×E，即索引墙钟
   时间的 3–5%——而代价是改变 `occurrences` 语义，它在条件编译下的正确性
   无法证明。解析占墙钟的 92–95%；精力应花在那儿（PCH 支持），不是这儿。
   模块密集仓库（解析由 BMI 供给、抽取占墙钟 52%）是唯一实测到的例外，
   它们同样证明不了这个语义风险值得冒。若将来重访抽取工作，唯一可接受
   的形式是为 USR / 拼写 / 类型拼写查找做 `(file, offset)` 缓存，且不
   触碰出现计数。

## 11. 测试策略

- 每层一个测试可执行文件（`cg_test_*`），各是纯模块 exe，以
  `export int main()` 驱动 `cg.test.harness`。ctest 经预设运行。
- 纯层（util、带 `:memory:` 的 db、基于夹具的 extract、基于预置数据的
  存储的 graph、cli parse/render）直接做单元测试；端到端路径由 ctest
  `add_test` 调用真实 `ccg.exe` 来测试（参数列表、
  `PASS_REGULAR_EXPRESSION`、退出码 1 情形的 `WILL_FAIL`）。
- 夹具迷你项目（M3，传统 C++ 数据文件）：一个小型头/源文件树，覆盖 v1
  的每种节点类别与边类型，包括需要第 1 级解析的跨文件调用、一对重载、
  一个虚函数重写、一个模板 + 偏特化，以及放在单独夹具目录中的 include
  环，使普通夹具保持无环。
- 参考语料库（只读！）是 M3/M4 规模的冒烟测试：手工索引一个子集（例如
  某个目录的 TU）；完整 ~660 TU 索引是可选浸泡测试，绝不做 CI 门禁。

## 12. 存储经济性原则（完整细节见 SCHEMA.md）

每个重复字节都驻留（`str` 表）：名字、限定键、命名空间、文件路径、
include 目标。结构化事实放类型化列，绝不用 JSON（JSON 只用于真正稀疏的
按类别载荷：`param_types`、`template_params`）。枚举是微型 INTEGER id，
由预置数据的查找表支撑。作用域关系（成员、命名空间）是列，不是边。每个
不同调用点一行边，跨 TU 由 UNIQUE + 出现计数器去重。10 万行代码库的
行数与字节预算：见 SCHEMA.md §6。
