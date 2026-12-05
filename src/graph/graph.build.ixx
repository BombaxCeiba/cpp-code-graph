/**
 * @module cg.graph.build
 *
 * @brief 真增量索引器：把编译数据库导入 SQLite（经 cg.db 仓储）。
 *
 * @internal
 * 一次运行：
 *   1. 新鲜度扫描——构建系统语义：先 stat（mtime+size），sha256 作决胜，
 *      逐条目规范化编译命令摘要；重复 TU（相同主文件 + 摘要）共享
 *      一次解析。
 *   2. 脏集扩展——内容变脏/删除的文件传播到其传递包含闭包（includes
 *      表）命中的每个 TU；直接变脏的主文件与内容变脏的头文件一样
 *      播种重写集（主文件自己的站点必须清除+重写，否则一次正文编辑
 *      把编辑前的旧行留下，而阶段 A 已刷新其符号）。
 *   3. 脏 TU 在工人池上解析+提取（每工人一个 CXIndex）；随后第二遍解析
 *      （配置变更域）把编译数据库/包含图/内容变更驱动的种子（抹除/失
 *      败/盘缺/摘要退役文件的前向闭包与包含差目标）的观察者闭包翻位
 *      补解析；失败与盘上缺失的主文件同被抹除者一样播种其前向闭包，
 *      使共享头的出现计数不再统计死 TU。
 *   4. 单一批次事务：阶段 A 符号 upsert（稳定 id）、仅限拥有完整 TU
 *      覆盖的文件的逐文件清除（其出现计数得以精确重建）、阶段 B
 *      三层边解析（被清除符号已退役）、包含、状态、指纹，以及抹除
 *      无当前 TU 可达行的孤儿清扫。
 * 全部写入发生在调用线程、按编译数据库顺序，故无论哪个工人先完成，
 * 存储的行都与串行全量运行完全一致；验收性质：同一树状态下每张表
 * incremental(db) == full-reindex(db)（计时与 meta 除外）。
 *
 * 模块 BMI 失败分类：逐 TU 的命名失败类（module-bmi-missing、
 * bmi-config-mismatch、module-not-found、partition-not-fed、
 * two-stdlib-clash、stale-cascade、module-attachment-conflict——同一
 * 声明两路归属的 MSVC 宽容形状，工程侧修法随失败文本携带）取代聚合
 * 的"N fatal errors"计数器；
 * 每条分类点名确切工件（模块名、pcm 路径、或 ccg 自记键的差异轴），
 * 使失败无需手工重跑 clang 即可行动。
 * cl 方言（MSVC permissive）的方言语义残余另记 msvc-permissive-*
 * 具名类（classify_dialect_diag_failure），与模块分类学正交。
 *
 * 单元家族：公共类型与细节命名空间的自由函数分在 cg.graph.build.model、
 * files、digest、diagnostics、keepalive、indirect、dispatchcommit 七个单元
 * 里，本单元再导出它们，名字对导入方照旧可见。索引器类走分层继承：数据
 * 成员、嵌套类型与共用小函数在 cg.graph.build.base，各阶段的成员函数在
 * cg.graph.build.<阶段>（plan、pool、closure、survivors、summary、
 * commitlease、commitsymbols、commitanalysis、commitedges、commitdispatch），
 * 每层继承下一层；本单元只留最上层的 Indexer 与收敛函数，继承链上的类名
 * 对导入方不可见。
 */
export module cg.graph.build;

import std;
import cg.util;
import cg.util.cstd;
import cg.db;
import cg.clang;
export import cg.graph.waveflush;
export import cg.graph.symledger;
export import cg.graph.headdomain;
export import cg.graph.incrcapture;
export import cg.graph.timing;

export import cg.graph.build.model;
export import cg.graph.build.files;
export import cg.graph.build.digest;
export import cg.graph.build.diagnostics;
export import cg.graph.build.keepalive;
export import cg.graph.build.indirect;
export import cg.graph.build.dispatchcommit;

import cg.graph.build.commitdispatch;

export namespace cg::graph
{
    /**
     * @brief 驱动一次对已加载编译数据库的完整索引过程。
     *
     * @internal 继承链的最上层：数据成员、嵌套类型与共用小函数在
     *           cg.graph.build.base，各阶段的成员函数在各自阶段单元；
     *           对外只有本类。
     */
    class Indexer : public IndexerCommitDispatch
    {
    public:
        using IndexerCommitDispatch::IndexerCommitDispatch;

        /**
         * @brief 执行一次索引过程并返回汇总。
         *
         * @internal
         * 【准备】根保持原样：提取把混合大小写路径重拼为盘上拼写、再恢复
         * 编译数据库自己教授的前缀（大小写漂移契约），使允许清单与锚定
         * 身份按构造一致。教授的拼写 = 每个主文件的祖先目录加运行的根，
         * 按折叠前缀首见（编译数据库顺序）、最长在前。一致重拼的数据库
         * 因此对其主目录下的一切保持自己的拼写，而仅由 -I 旗标携带的拼写
         * （异于库自身文件字段或盘上）每文件折叠为一个身份——唯一键内嵌
         * 路径，一个文件的两种拼写会铸造重复子图。
         *
         * 【状态快照】过期检查所需的一切只读一次：文件行、新鲜度指纹、
         * 已记录的包含图。折叠复行修复在快照之前跑：早期大小写漂移运行
         * 留下的行（一个文件的两种拼写，各带一份重复子图）经不区分大小写
         * 的包含解析器永远可达，普通运行——连 --full 在内——都除不掉，
         * 只有显式合并可以。同批行的折叠视图（首个拼写胜出）用于下方
         * 识别大小写漂移、并在存储阶段把重拼路径折到已索引行上；
         * folded_dups 标记未修复的伤（干跑不能修复），使计划仍反映该修复。
         * 指纹在库中按（文件, 命令摘要）键控：多编译数据库条目的文件每
         * 条目一行。
         *
         * 【大小写漂移】主文件未命中精确拼写映射但折到已索引行上的编译
         * 数据库条目是同一文件的重拼（Windows 文件系统不区分大小写；
         * POSIX 上可能的真正同名折叠文件由同文件检查分离）。条目复用该行
         * 的 id：行 id 即身份，既不复制新行，也不经新拼写的游标路径复制
         * 头子图。重拼本身不使内容过期，故不触发重解析（存储拼写在条目
         * 真正重解析时随存储阶段刷新）；把它升级为全量强制会让任何一次
         * 单文件 update 退化成整语料重析——这正是 PostToolUse 超时的根源。
         * 主文件判定同时按行 id 认这些条目，避免既有行被误当非主文件。
         *
         * 【实时种子】ccg update（实时变更队列）：外部事件点名为已改
         * 的文件，对规范化路径折叠（不区分大小写）——与包含解析器相同的
         * 身份纪律。空种子集（每个普通索引运行）使扫描与之前逐字节相同：
         * 下方各处用法在 seed_fold.empty() 上短路。
         *
         * 【pass 1：TU 新鲜度】逐编译数据库条目（按主文件 + 命令摘要去重）：
         * stat 快路径，stat 变化时 sha256 确认，摘要比较。重解析条件：强制
         * （大小写漂移或未修复折叠伤亦然——每行都须按当前拼写重建）、
         * 外部播种（ccg update 点名了此主文件；stat 快路径可能合法地什么
         * 都看不到——保 mtime 的编辑）、新、不可验证（崩溃运行）、
         * 或先前失败。stat 变化时先 sha256 确认再重解析（checkout 或切分支
         * 以相同内容触碰每个 mtime，解析代价以分钟计；确认在大语料上也只要
         * 秒级）。变脏主文件需记录新哈希（新主文件记首个）——此处一次算好，
         * 存储阶段复用。别名镜像首条目的决策；计数逐条目。计划字节只统计
         * 真正会重解析的 TU：给每个去重拥有者计数会使全跳过计划报出整个
         * 语料的大小（"0 of 6 TUs (~12 KB)"）。
         *
         * 【pass 1b：非主新鲜度】其余被跟踪文件（头）：同一 stat/哈希纪律，
         * 无命令摘要。离开编译数据库的源文件与盘上删除的文件并入抹除集
         * （其行删除，其包含的目标失去一个观察者）。从构建移除（移出构建、
         * EXCLUDE_FROM_BUILD、或不再传入编译数据库）的源文件与盘删除完全
         * 同样地清除；被其他 TU 包含的源文件走普通头处理——可达性清扫
         * 保留它，不得抹除（否则其包含者每次运行都重解析）。快照包含图
         * 先于非主扫描构建：当前某 TU 仍 `#include` 的缺失源文件不算删除
         * ——它是普通非主数据，命运由可达性清扫裁定。无指纹或状态
         * 非 ok 的行为脏——不可验证即重解析。变脏时指纹必须推进到新 stat，
         * 否则下一运行永远重复判脏。外部播种的非主文件（ccg update）：事件
         * 流对其自己的文件是权威——无视 stat 快路径直接内容变脏（保 mtime
         * 的编辑不得漏网）、记录哈希，下方闭包走查重解析每个包含者。
         *
         * 【包含闭包扩展】包含闭包（经已记录 includes 表）触及脏文件的 TU
         * 主文件必须重解析：头变更传播。walked 守卫 BFS 本身；文件可能已在
         * reached 中（更早阶段播过种）而其包含者仍需走查，故已访问检查不得
         * 兼作入队判定。直接变脏的主文件（内容编辑、摘要变化、先前失败、
         * 或强制）与内容变脏的非主文件一样是重写种子：没有这条，pass 1 把
         * 主文件标为过期、阶段 A 刷新其符号，但其编辑前站点行以旧行号存活、
         * 新边/新包含永不写入——指纹随后还把该发散记录为最新。后向走查也
         * 拉入包含该主文件的 TU（罕见，但免费）。强制级覆盖（含大小写漂移/
         * 折叠伤）：每 TU 重解析，故每个被跟踪文件拥有完整批次覆盖——全部
         * 播种使运行就地重写每行，即 --full 等于重建库的 CLI 契约，也是
         * --full 运行能治愈早期（有缺陷或崩溃的）运行遗留行的唯一途径。
         * 已达主文件从跳过转为解析（内容未变；存储哈希仍有效）。
         *
         * 【pass 2：解析+提取】producer_std_of：库为每个模块接口单元记录的
         * -std，按其构建产出的 pcm 键控——喂给这些 pcm 而用不同 -std 的
         * 消费者是分类器在 rc=4 上点名的 bmi-config-mismatch 轴。每个工人
         * 拥有一个 CXIndex 与其领取的每个 TU 的完整解析->提取生命周期
         * （libclang：CXIndex/CXTranslationUnit 绝不跨线程；cg.clang 在调用
         * 线程把每个 CXString 物化为 std::string，离开工人的只有纯 TuExtract
         * 数据）。作业最长先行（LPT）：语料分布重尾，最大 TU 必须最先启动，
         * 否则它独自封顶完工时间（并列时按编译数据库顺序稳定决胜）。池进度
         * 只计池内作业（跳过的 TU 由新鲜度 pass 上报）：计数器必须精确到达
         * 分母，增量运行亦然。工人的 PathCaseCache 是路径大小写探针缓存的
         * 显式继任（原为 canonical_case_spelling 的函数局部 thread_local
         * 状态）：每工人一份跑全程，目录列表在该工人提取的每个 TU 间摊销。
         * 命令合成已知的失败（自构建降级：std BMI 不可建、模块 DAG 环、
         * 扫描洞）逐字上报——不尝试解析，TU 降级到第 1 层。否则先做模块
         * BMI 喂给前校验（模块喂给契约）：拒绝喂给不能解析的 pcm（盘上缺失、
         * 生产者版本 != 引擎）并预先点名类别 + 轴，而不是放任 clang 静默
         * 失败。被分类的 TU 计为失败、同他人一样被清除/标记；运行继续
         * （逐 TU 降级）。engine_token 是失败分类器点名轴所用的 BMI 键的
         * 一半：已加载引擎的版本记号；另一半是 -std 轴，均已从
         * 编译数据库按运行构建——每个比较的两侧都是 ccg 记录的事实。
         * NULL-TU 加固（对任何未来引擎形态的廉价保险）：Index::parse 已经
         * 抛异常而非返回 NULL 翻译单元，但消费侧不得把进程押在该内部契约
         * 上——某解析若仍交回无 TU，在此降级为命名失败，绝不把 NULL
         * CXTranslationUnit 交给任何 libclang 调用。解析带错时先试命名模块
         * 失败类（分类学的高声类点名模块/分区/pcm，使行可行动）；再试
         * 缺头类：点名重放实际喂给了多少包含目录，使过短搜索清单直接可见
         * 于失败文本（不再读作被静默丢弃的包含路径）。CCG_DEBUG_DIAGS 的
         * 输出在队列锁下打印：DIAG 行不得与锁定的进度输出行内交错。
         * 遍历阶段引擎崩溃守卫：单个 TU 的整个游标走查跑在平台硬件故障
         * 守卫之后——libclang 自身的崩溃恢复只武装 PARSE 阶段、从不武装
         * 此走查，走查中 libclang 内部的故障（C API 无法筛掉的输入上的
         * 引擎缺陷）对该 TU 降级为命名的 engine-visit-crash 失败类；池
         * 继续、运行其余部分不受扰。已知故障形态已在各自调用点围栏（声明
         * 类型走查中依赖成员指针的类类型查询自带细粒度守卫），此处是纵深
         * 防御网。恢复跳过提取在途帧的析构——部分结果整体丢弃（仅该一次
         * 提取的分配存活到进程退出）。硬 libclang 失败按模块分类学分类：
         * 模块喂给 TU 上的 rc=4（ASTReadError）是静默 bmi-config-mismatch
         * 类——从 ccg 自记键点名轴；rc=2（Crashed）是过期 BMI 集的崩溃
         * 恢复残渣（过期下游 BMI 引用已删声明是已知成因）。喂给缺失硬失败
         * 类：携带导入但重放完全没带 -fmodule-file 的 TU 以零诊断死 rc=4
         * ——什么都没喂时点名缺失而非原始码。进度打印为尽力而为：抛异常的
         * stderr 写（管道关闭）既不得逃出线程入口（std::terminate）也不得
         * 进入上方 catch（那会把成功解析的 TU 误标为失败）；CCG_DEBUG_DIAGS
         * 的打印刻意留在 try 内——那里的抛出只影响已带解析错误的 TU。
         * 干跑在库持行时也解析脏集：计划必须陈述真实运行将重解析的确切
         * 内容，且包含差种子只能从新提取导出；对空库每个 TU 按构造都是
         * 新工作，计划不解析也已精确。
         *
         * 【解析范围封死】解析范围=包含闭包∪（引擎/配置变更），封死于
         * 此：首遍翻位处理包含闭包；第二遍翻位只处理配置/内容变更驱
         * 动的种子（抹除/失败/盘缺/摘要退役的前向闭包、包含差目标——
         * 编译数据库与包含图的世界变化）。解析完成后的一切分析层判定
         * （悬垂边、覆盖末日、名字桶警报）无权再把文件塞进解析范围——
         * 旧的 existing_files 全塞+翻位+二跑链（曾以 670 TU 重做全库解
         * 析去抢救一个名字桶）与死者社会关系种子（doomed 的边站点/定义
         * 文件）已删。解析重数变化（实测发现）：出现计数按（主文件, 命
         * 令摘要）解析各计一次 bump。已索引主文件的存活条目数变化——
         * 两条发散重复条目之一被丢弃、第二条加入、或最后一条消失而另有
         * TU 仍包含该文件——该主文件整个包含闭包中的站点会永远多计死
         * 解析（或少计新解析）：把重数变化当作被抹除主文件的观察者退出
         * 处理（播前向闭包进第二遍）。批次中带新鲜包含行的文件：逐文件
         * 对已记录行做差；每个新增或移除目标的闭包都改变观察者集合。
         *
         * 【覆盖末日】doomed 集来自已解析主文件的缺失键、抹除/失败/缺失
         * 文件与同文件级联（级联子：父键死子键失配）。覆盖末日的对账域
         * 收死在本批 fresh 提取并集覆盖的文件内，判死分两档：文件在重写
         * 集 reached（与下文【重写规则】同一集合）内，键缺席并集即是死
         * 亡证据——观察它的每个翻译单元都在本批重新提取过；重写集外的
         * 文件，键缺席只有给它投票的条目全是本批成功条目（主文件编号加
         * 命令摘要）时才是死亡证据——有一个批外投票条目，缺席就是伪前
         * 提（键的发射者没有重新提取，不代表死亡；判死即退役，解析会跳
         * 过它、边换落点，差集撤票撤走它在本批条目上的票）。跨文件扩散
         * （死者社会关系经边站点/定义文件引新文件入域）整体删除，跨文件
         * 影响由分析层全站点重做兜住。随后探测清除提升歧义：第 3 层因被
         * 调用者名字匹配多候选而丢弃的调用点，在本运行清除到只剩一个时
         * 变得可解析——但丢弃的站点没留存储行，无行可循。复核闸（终态
         * 三档）放行的真触发不再升级解析，而是置分析层升级开关：commit
         * 段 dispatch 走全站点决议重做+派发边整类清空重写（既有
         * escalation 机制；延迟批经 meta dispatch_name_escalation 跨批传
         * 递）。反方向（新添符号使干净文件的边变得可解析）不做重试——
         * 未解析的 callee 本不入库，无行可循，这是文档化的已知边界。
         *
         * 【计划输出】计划级 purgedFiles：已提交计数来自批次后状态的孤儿
         * 清扫，故计划模拟该状态。文件：快照加每个成功提取点名的文件
         * （运行会创建的行用临时负 id；重拼路径折到其复用的行）。包含
         * 链接：重写覆盖被提及文件的新鲜行、行将被整体清除的文件（失败
         * 与盘缺主文件）无行、其余存行。根：每个计划的主文件。决策核是
         * 清扫自己的助手（unreachable_files），不是平行重实现。
         *
         * 【pass 3：按编译数据库顺序收集】失败标记、成功按库序入批，
         * 故 id 与行序精确匹配串行运行。
         *
         * 【重写规则】文件的站点边/包含只在观察它的每个 TU 都在批次中时
         * （reached = 种子加全部传递包含者——后向闭包把观察者与被观察者
         * 一起访问）、或该文件无先行行时清除并重写。未达文件保留其行：
         * 内容与观察者集合未变，其存储出现计数已等于全量重索引的。
         *
         * 【退役】解析不得落到本运行删除的行上；阶段 A 复活它重新 upsert
         * 的 id（upsert_entry 从 retired_ 抹除）。过期键 doomed 集覆盖已解析
         * 主文件的内容编辑；重写集另退役清除可删行的文件的每个运行前符号
         * ——强制级覆盖（大小写漂移改变每个唯一键内的路径拼写）下即重写
         * 覆盖文件曾有的一切行，死 id 上的解析命中会插入 FK 必拒的边。
         * 保留的行在任何解析运行前于阶段 A 复活。
         *
         * 【单一批次事务】重建专属批量调优：为 upsert
         * 风暴设 64 MB 页缓存，提交后立即恢复；journal/synchronous 保持
         * 打开时的值——批次本就是单事务，没有额外 fsync 可省。页缓存在
         * 每个退出路径恢复：抛异常的批次（upsert 失败、盘错误）不得把
         * 64 MiB 缓存留在连接上过其寿命；恢复在异常经此作用域退栈时也
         * 运行，故其 PRAGMA 的守卫方式与 ~Tx 守卫 ROLLBACK（db.store.ixx）
         * 相同：第二个失败不得逃出析构。BEGIN IMMEDIATE：DEFERRED 批次会
         * 在首个 upsert 处竞速把 WAL 读快照升级为写锁，协调入队（或任何
         * 其他写者）在该窗口内提交会使升级以 busy_timeout 等不到的 BUSY
         * 失败（SQLITE_BUSY_SNAPSHOT）；在 BEGIN 处取写锁使每个并发写者
         * 成为 busy_timeout 可等的普通锁持有者。存储阶段大小写漂移：新
         * 提取把已索引文件拼成不同拼写时复用行（同文件同 id——符号、
         * 站点、包含、指纹保住链接）并刷新存储拼写；新行会在旧旁复制该
         * 文件及其整个子图。阶段 A：整批符号 upsert；逐 TU 键->id 映射
         * （边源是 TU 局部的）、批次级新鲜键集合。对批次联合的逐文件替换，
         * 一次、先于任何边（重）写：只碰拥有完整 TU 覆盖（重写集）或首见
         * 的文件——其余已精确持有全量重索引会产生的行。失败与盘缺 TU：
         * 整体清除其行（同树全量重索引一个都不产）并标记。多摘要语料每
         * 路径共享一个文件行：仅当该文件每个作业都失败时清除才正确——
         * 同文件幸存的 ok 作业（多配置编译数据库在多条记录命令下索引同
         * 一路径）刚在本批重新 upsert 过该文件的符号，照样清除会从边阶段
         * 脚下删掉它们、其 upsert 随即引用悬垂符号 id 并死于外键。部分
         * 失败的文件保留其行：ok 作业的 upsert 正是全量重索引所写，仅失败
         * 作业产出的行留待该文件再无作业成功的运行中老去。降级模块 TU 的
         * 第 1 层导入：从未解析的 TU 仍贡献其撰写的导入——
         * 命令携带的 P1689 扫描 requires，落于行 0 使扫描来源的行可与游标
         * 提取的（带真实行号）区分；其导入行被覆盖层替换掉（std 伞、
         * 头单元包含）的已解析 TU 同样落法——重写移走了它们的导入游标。
         * 盘缺主文件保留其行、保持 Failed；id 被记住，使下方 Ok 状态清扫
         * 不能把从未索引过的缺失主文件翻回 Ok（其行在此创建时进入
         * file_ids），而摘要仍报其失败；内容哈希清除：同树从零全量运行
         * 从未给该文件写过哈希（缺失主文件从不解析），已索引主文件哈希
         * 背后的字节已不存在。阶段 B：解析 + upsert 边、然后包含——只为
         * 重写集内的站点（其余保留其有效行：内容与观察者集合未变，存储行
         * 已等于全量重索引会写的）。模块导入与包含同一逐文件替换纪律
         * （导入主文件拥有其行）。已解析主文件的内容哈希：每个解析被尝试
         * 过的主文件记录其尝试时所依据字节的哈希——含失败解析，因为同树
         * 从零全量运行哈希的恰是那些字节；保留编辑前值会使下一运行的
         * stat 确认对着已不存在的内容比较。第二遍解析加入者（哈希为空）不
         * 碰：内容未变、存储哈希仍立。确保每个被跟踪文件带哈希：stat
         * 确认路径需要参照，无哈希的文件不可验证（checkout 后第一次
         * mtime 变化会重解析每个观察者而非按内容确认）。指纹：每个 TU
         * 主文件带其命令摘要，其余被跟踪文件 ''；别名条目共享拥有者的
         * stat 与摘要；stat 变而内容同的文件刷新 stat 使下一运行走快路径。
         * 退役摘要：库必须精确持有从零全量索引会写的指纹——每个存活
         * 编译数据库条目每主文件一行（多命令下的主文件保多行）、其余被
         * 跟踪文件 ''。变更的命令、丢弃的条目、或缺失主文件留下的
         * （文件, 摘要）行此前的运行从未移除（--full 也不）；修剪它，使
         * 表收敛到全量重索引状态而非累积历史。孤儿清扫：经（现已当前的）
         * includes 表无当前 TU 可达的 files 行抹除——已删源、移出编译
         * 数据库的 TU、无人再包含的头；同树同库的全量重索引一个都不产，
         * 故删除是保等价的删除语义；决策核与干跑计划共享。
         *
         * 【收尾】失败命名类聚合（逐文件存于 files.last_error；摘要使类名
         * 无需 -v 即可见），计数降序、名字升序。库 + WAL 字节：批量提交
         * 后多数页仍在预写日志中（关闭时折入主文件），只算主文件会少计。
         */
        auto run(const std::vector<cg::clang::CompileCommand>& commands)
            -> IndexSummary
        {
            const auto         t0 = std::chrono::steady_clock::now();
            IndexSummary       sum;
            const RunIdentity  identity = reset_run_state_(commands);
            const std::string& engine_token = identity.engine_token;
            const std::string& roots_digest = identity.roots_digest;

            sum.tus = static_cast<std::int64_t>(commands.size());
            sum.roots = opt_.roots;
            sum.dry_run = opt_.dry_run;

            // 批内通道：heal 清票的受影响集只属于本批（同 Indexer 多批
            // 场景防跨批污染）。
            syms_.heal_vote_affected_.clear();
            bool folded_damage = false;
            if (!opt_.dry_run)
            {
                if (auto healed = detail::heal_folded_duplicate_files(store_);
                    healed.has_value())
                {
                    folded_damage = true;
                    syms_.heal_vote_affected_ = std::move(*healed);
                }
            }
            // ===== 解析期租约心跳（启用判定与构造见 start_parse_lease_）=====
            std::optional<detail::ParseLeaseKeepalive> parse_keepalive =
                start_parse_lease_();
            RunSnapshot snap = load_run_snapshot_(commands, folded_damage);
            const std::vector<cg::db::FileRow>& existing_files =
                snap.existing_files;
            cg::util::StringMap<cg::db::FileRow>& row_by_path =
                snap.row_by_path;
            cg::util::StringMap<cg::db::FileRow>& fold_row = snap.fold_row;
            const std::unordered_map<
                cg::db::FileId,
                std::vector<cg::db::FingerprintRow>>& fp_by_file =
                snap.fp_by_file;
            const std::unordered_map<
                cg::db::FileId,
                std::vector<cg::db::FailureRow>>& fail_by_file =
                snap.fail_by_file;
            // 只读路径身份单点（折叠纪律见 detail::PathLookup 的说明）。
            const detail::PathLookup fid_of{
                .exact = &row_by_path,
                .folded = &fold_row};
            BatchPlans batch = plan_batch_entries_(
                commands,
                snap,
                engine_token,
                roots_digest,
                sum);
            std::vector<MainPlan>& plans = batch.plans;
            std::map<std::pair<std::string, std::string>, std::size_t>& dedup =
                batch.dedup;

            FileGraph graph = build_file_graph_(plans, commands, snap, fid_of);
            cg::util::StringSet& main_paths = graph.main_paths;
            std::unordered_map<cg::db::FileId, std::string>& path_of =
                graph.path_of;
            std::unordered_map<cg::db::FileId, std::vector<cg::db::FileId>>&
                rev = graph.rev;
            build_import_reverse_graph_(commands, fid_of, path_of, rev);

            ContentScan content_scan = scan_content_dirty_(snap, graph);
            std::unordered_set<cg::db::FileId>& content_dirty =
                content_scan.content_dirty;
            std::unordered_set<cg::db::FileId>& erased =
                content_scan.erased; // 缺失主文件 + 已删文件
            std::vector<cg::db::FingerprintRow>& fp_writes =
                content_scan.fp_writes;
            std::unordered_map<cg::db::FileId, std::string>& hash_writes =
                content_scan.hash_writes;

            std::unordered_set<cg::db::FileId> reached; // 种子 + 包含者
            std::unordered_set<cg::db::FileId> walked;

            // ===== 头级缓存与指令门槛的公共输入 =====
            std::unordered_map<cg::db::FileId, std::vector<cg::db::FileId>>
                fwd =
                    prepare_headcache_inputs_(snap, graph, content_dirty, sum);

            expand_rewrite_closure_(
                plans,
                dedup,
                snap,
                rev,
                content_dirty,
                erased,
                sum,
                walked,
                reached);

            std::vector<StaleTu>  jobs;
            std::vector<TuResult> results;
            for (std::size_t i = 0; i < plans.size(); ++i)
            {
                const auto key = std::pair{plans[i].cmd->file, plans[i].digest};
                if (dedup.at(key) == i && add_job_(jobs, results, plans[i]))
                {
                    sum.dirty_bytes += plans[i].st.size;
                }
            }

            const cg::util::StringMap<std::string> producer_std_of =
                collect_producer_std_of_(commands);
            prepare_wave_and_headcache_(
                snap,
                graph,
                plans,
                dedup,
                hash_writes,
                fwd,
                engine_token,
                roots_digest,
                sum);
            // 干跑绝不解析（真干跑契约：任何引擎调用之前短路——已存库上
            // 曾照样把 stale TU 喂进解析池，大仓 27 分钟无输出）。计划的
            // stale/fresh 由主文件指纹与命令摘要判定，闭包扩展随解析消失。
            hold_parse_for_test_();
            if (!opt_.dry_run)
            {
                run_parse_pool_(
                    jobs,
                    results,
                    sum,
                    engine_token,
                    producer_std_of,
                    fid_of);
            }

            SurvivorSets survivors =
                collect_survivors_(plans, dedup, jobs, results, erased);
            std::unordered_set<cg::db::SymId>&  doomed = survivors.doomed;
            std::unordered_set<cg::db::FileId>& ok_entries =
                survivors.ok_entries;
            std::unordered_set<cg::db::FileId>& failed_entries =
                survivors.failed_entries;
            std::unordered_set<cg::db::FileId>& all_failed_fids =
                survivors.all_failed_fids;
            std::unordered_set<cg::db::FileId>& prune_seed_fids =
                survivors.prune_seed_fids;
            // 死者社会关系种子收集已删（见 expand_doomed_closure_ 的说
            // 明）；seeds 此后只收配置/内容变更驱动的种子。
            DoomedSeeds seed_domain = expand_doomed_closure_(
                plans,
                jobs,
                results,
                snap,
                dedup,
                erased,
                prune_seed_fids,
                fwd,
                reached);
            std::vector<cg::db::FileId>& seeds = seed_domain.seeds;
            std::unordered_map<cg::db::FileId, std::vector<std::string>>&
                       old_includes = seed_domain.old_includes;
            const bool main_entries_retired = seed_domain.main_entries_retired;
            std::unordered_set<cg::db::FileId>& retired_digest_fids =
                seed_domain.retired_digest_fids;
            collect_include_diff_seeds_(
                snap,
                graph,
                jobs,
                results,
                plans,
                erased,
                all_failed_fids,
                retired_digest_fids,
                content_dirty,
                fwd,
                reached,
                seed_domain);

            settle_fresh_union_(jobs, results, fid_of, reached, doomed);

            TerminalReview review = run_terminal_review_(
                plans,
                dedup,
                jobs,
                results,
                content_dirty,
                reached,
                seeds,
                erased,
                doomed);
            const bool name_lift_escalation = review.name_lift_escalation;
            std::vector<cg::db::SymId> dead_symbol_rows =
                escalate_name_buckets_(review, erased, doomed);
            if (const auto v = cg::util::cstd::get_env("CCG_DEBUG_PURGE");
                v.has_value())
            {
                try
                {
                    std::println(
                        std::cerr,
                        "PURGE lifted_ambiguity={} -> analysis escalation "
                        "(full-site dispatch resolve) existing_files={} "
                        "seeds={} reached={}",
                        name_lift_escalation,
                        existing_files.size(),
                        seeds.size(),
                        reached.size());
                }
                catch (...)
                {
                }
            }

            // 配置变更域的第二遍解析（解析范围封死规则的合法扩张，见
            // run_config_change_pass2_ 的说明）。
            run_config_change_pass2_(
                plans,
                dedup,
                jobs,
                results,
                rev,
                walked,
                reached,
                seeds,
                engine_token,
                producer_std_of,
                fid_of,
                sum);

            if (opt_.dry_run)
            {
                dry_run_summary_(
                    plans,
                    jobs,
                    results,
                    snap,
                    fid_of,
                    reached,
                    sum,
                    t0);
                return sum;
            }

            // ===== 提交段（租约协调 → 提交前新鲜度复核 → 单事务写库 →
            // 释放与记账）整体落在 commit_batch 成员函数 =====
            commit_batch(
                {.sum = sum,
                 .plans = plans,
                 .dedup = dedup,
                 .jobs = jobs,
                 .results = results,
                 .existing_files = existing_files,
                 .row_by_path = row_by_path,
                 .fold_row = fold_row,
                 .fp_by_file = fp_by_file,
                 .fail_by_file = fail_by_file,
                 .path_of = path_of,
                 .fwd = fwd,
                 .erased = erased,
                 .old_includes = old_includes,
                 .main_entries_retired = main_entries_retired,
                 .main_paths = main_paths,
                 .ok_entries = ok_entries,
                 .failed_entries = failed_entries,
                 .all_failed_fids = all_failed_fids,
                 .doomed = doomed,
                 .reached = reached,
                 .dead_symbol_rows = dead_symbol_rows,
                 .name_lift_escalation = name_lift_escalation,
                 .fp_writes = fp_writes,
                 .hash_writes = hash_writes,
                 .roots_digest = roots_digest,
                 .engine_token = engine_token,
                 .producer_std_of = producer_std_of,
                 .fid_of = fid_of,
                 .keepalive = parse_keepalive.has_value() ? &*parse_keepalive
                                                          : nullptr});

            // ===== 头级缓存与指令摘要旁路落盘、统计与失败类汇总、批后
            // 出队覆盖集（见 persist_run_counters_ 的说明）=====
            persist_run_counters_(
                snap,
                graph,
                content_scan,
                batch,
                jobs,
                results,
                reached,
                sum);

            finalize_run_summary_(t0, sum);
            return sum;
        }

        /**
         * @brief 提交段：租约协调 → 提交前新鲜度复核 → 单事务写库（阶段
         *        A/B、孤儿清扫、dispatch）→ 释放与记账。
         *
         * @internal 从 run 的同段整体搬迁（行为不变），run 头注释的
         * 【单一批段事务】【计划输出】【重写规则】【退役】与【收尾】
         * 段落描述的逻辑在此落地。可达性清扫与事务内心跳是并发保护的
         * 承重对象，逐字保留。事务体按执行序分派到 vote/purge/emit/
         * settle/sweep/contrib/dispatch 各段函数，各段开头把消费的共享
         * 状态解包回同名局部引用（段体零改名）；store A/purge/store B/
         * commit 四分段的计时点留在本函数的调用序上。状态体按值收
         * （成员皆引用，拷贝即浅拷贝引用本身）。
         */
        void commit_batch(CommitState st)
        {
            IndexSummary&          sum = st.sum;
            std::vector<MainPlan>& plans = st.plans;
            // ===== 提交段租约协调（分段认领 + 事务内心跳 + 排队）=====
            CommitLease lease;
            claim_commit_lease_(sum, lease);
            const bool coordinate = lease.coordinate;
            std::optional<cg::db::UpdateClaimGuard>& coord_guard = lease.guard;
            std::string&  coord_holder = lease.holder;
            std::int64_t& coord_lease_ms = lease.lease_ms;
            if (coordinate)
            {
                verify_freshness_and_rerun_(st, sum);
            }

            // ===== 统一消费视图与贡献记账选票集 =====
            BatchViews          views = build_tu_views_(st, sum);
            std::vector<RunTu>& batch = views.batch;

            if (!batch.empty() || !plans.empty())
            {
                store_.set_bulk_cache(true);
                const struct BulkCacheRestore
                {
                    cg::db::GraphStore& store;
                    ~BulkCacheRestore()
                    {
                        try
                        {
                            store.set_bulk_cache(false);
                        }
                        catch (...)
                        {
                        }
                    }
                } bulk_restore{store_};
                erase_test_victim_before_commit_(st);
                // 解析期心跳功成身退（真库实测事故的修复）：提交段即将拿
                // 写锁，续租职责交还事务内的 heartbeat_in_tx——独立连接的
                // 心跳若继续跑，只会与自己的写锁互撞空转。停机后先问一次
                // 偷取判定：被偷就按既有语义干净让位（本批一行业务行都不
                // 落库），绝不带着死租约进入提交事务白做一场。
                if (st.keepalive != nullptr)
                {
                    st.keepalive->stop();
                    sum.parse_lease_beats = st.keepalive->beats();
                    if (st.keepalive->stolen())
                    {
                        throw ClaimStolenError(
                            "ccg index: claim stolen while parsing (lease "
                            "expired) - nothing written; the thief owns the "
                            "queue; re-run when idle");
                    }
                }
                std::optional<cg::db::GraphStore::Tx> tx_opt =
                    open_commit_tx_(coordinate, coord_lease_ms, coord_holder);
                cg::db::GraphStore::Tx& tx = *tx_opt;
                LeaseBeat               beat{
                    .holder = coord_holder,
                    .lease_ms = coord_lease_ms,
                    .interval_ms = cg::util::parse_bounded(
                        cg::util::cstd::get_env("CCG_TEST_COMMIT_HEARTBEAT_MS"),
                        60'000)};
                lease_beat_(beat);
                hold_commit_for_test_(coord_holder, beat);
                const auto        t_store0 = std::chrono::steady_clock::now();
                const std::string now = cg::util::cstd::iso8601_utc_timestamp();

                FileIdCtx reg;

                // ===== 陈旧快照核对（并发删除的插入侧兜底）=====
                verify_snapshot_liveness_(st, views, reg);

                // ===== 阶段 A：符号批量去重 upsert =====
                PhaseAOut phase_a =
                    upsert_symbols_phase_a_(st, views, reg, beat);
                const auto t_a1 = std::chrono::steady_clock::now();

                vote_symbol_faces_(st, views, phase_a, reg, beat);
                purge_failed_and_ghost_args_(st, views, phase_a, beat);

                emit_batch_analysis_(st, views, phase_a, reg, beat);
                if (fb_.fb_active_)
                {
                    emit_slotted_analysis_(st, views, phase_a, reg, beat);
                }
                upsert_import_rows_(st, reg);
                std::unordered_set<cg::db::FileId> missing_fids;
                settle_failure_records_(
                    st,
                    views,
                    reg,
                    beat,
                    now,
                    missing_fids);
                const auto t_purge1 = std::chrono::steady_clock::now();

                EdgeFeed feed;
                feed_edge_slots_(st, views, phase_a, reg, beat, feed);
                insert_edges_and_includes_(st, views, phase_a, reg, beat, feed);

                write_file_status_(st, reg, beat, now, missing_fids);
                const auto t_b1 = std::chrono::steady_clock::now();

                settle_fingerprints_(st, views, reg, beat);

                // 延迟批的脏文件集（规范化路径）：本批行发生替换/新增/
                // 清除/抹除的文件并入 meta dispatch_stale_files。fid 形态的
                // 同一集合供增量消费（非延迟批的 dispatch_commit 直接消费）。
                cg::util::StringSet                dirty_paths;
                std::vector<std::string>           erased_paths;
                std::unordered_set<cg::db::FileId> dirty_fids;
                // 提交后待写的槽侧快照（延迟分支不产生；dispatch 分支在事
                // 务内序列化）。
                detail::DispatchCommitOut commit_out;
                sweep_unreachable_files_(
                    st,
                    views,
                    phase_a,
                    reg,
                    beat,
                    missing_fids,
                    dirty_paths,
                    erased_paths,
                    dirty_fids);

                // ===== 贡献差集撤票/续票 + 归零删行（schema v18；位置
                // 纪律见 settle_contributions_ 的说明）=====
                settle_contributions_(st, views, reg, beat);

                // schema v10 阶段 B：全局传播固定点 + dispatch（时机纪律
                // 见 finalize_dispatch_ 的说明）。
                finalize_dispatch_(
                    st,
                    views,
                    phase_a,
                    reg,
                    beat,
                    missing_fids,
                    dirty_paths,
                    erased_paths,
                    dirty_fids,
                    commit_out);

                tx.commit();
                commit_tx_epilogue_(
                    coord_holder,
                    commit_out,
                    t_store0,
                    t_a1,
                    t_purge1,
                    t_b1,
                    batch.size(),
                    sum);
            }

            if (coord_guard.has_value())
            {
                // 释放前看一眼队列：索引运行期间的编辑已入队时留给调用方
                // detach `ccg update --drain` 收敛（Stop 钩子默认未装，
                // 事件流之外由索引运行主动收一次尾）。快照失败不阻塞退出。
                try
                {
                    sum.coord_drain_pending =
                        !store_.claim_snapshot().pending.empty();
                }
                catch (const std::exception&)
                {
                    sum.coord_drain_pending = false;
                }
                coord_guard.reset(); // RAII 释放（只删自己的行）
            }
        }
    };

    /**
     * @brief 收敛批：不解析任何 TU，只重跑类型传播+dispatch 提交段并撤掉
     *        dispatch_stale 标注。
     *
     * @internal 调用方（`ccg update --drain`）已按租约协议持有声明——延迟
     * 收敛就是又一个 update 批次，claim/心跳协议原样复用；长计算开始前的
     * 续约由调用方的 peek_pending 心跳完成（与 update 路径引擎批一致，本
     * 函数内部无协调心跳）。窗口量化（先前性能核查已确认窗口量级，维持空的
     * 心跳状态不动）：drain 循环每个批间点都以 lease_ms 续约，引擎批的协调租约
     * 下限 max(update_lease_ms, 2*max(index_commit_ms, 默认 300s)) 默认 300
     * 秒级起，本函数整批 8.5-13.5 秒远在窗口内，批内再挂心跳属重复防御
     * （设计复核同结论）；若未来收敛批时长逼近租约量级，再把
     * dispatch_commit 的心跳状态接到 claim
     * 心跳上。符号/文件解析走库查（等价于批内内存映射的 miss
     * 兜底路径）：dispatch 边的 caller/target 键与站点文件路径都来自
     * 库内已提交行。空库（无 call_sites）时与普通批一样自然产出空结果并
     * 清掉 stale 标注。dispatch=false 的库不适用（编辑批也不会延迟）。
     */
    [[nodiscard]]
    inline auto converge_dispatch(
        cg::db::GraphStore& store,
        const IndexOptions& opt) -> IndexSummary
    {
        const auto   t0 = std::chrono::steady_clock::now();
        IndexSummary sum;
        sum.mode = "dispatch-converge";
        sum.roots = opt.roots;
        store.set_bulk_cache(true);
        const struct BulkRestore
        {
            cg::db::GraphStore& store;
            ~BulkRestore()
            {
                try
                {
                    store.set_bulk_cache(false);
                }
                catch (...)
                {
                }
            }
        } bulk{store};
        cg::db::GraphStore::Tx              tx{store, /*immediate=*/true};
        cg::util::StringMap<cg::db::FileId> file_of_map;
        file_of_map.reserve(1024);
        for (const cg::db::FileRow& fr : cg::db::all_files(store))
        {
            file_of_map.emplace(fr.path, fr.id);
        }
        // 增量：脏文件集来自延迟批落盘的 dispatch_stale_files（编辑批
        // 已抹除的文件行不再存在——查不到即跳过，其行已随 FK 级联消失）。
        std::unordered_set<cg::db::FileId> dirty_fids;
        for (const std::string& line :
             detail::read_meta_lines(store, "dispatch_stale_files"))
        {
            if (const auto it = file_of_map.find(line); it != file_of_map.end())
            {
                dirty_fids.insert(it->second);
            }
        }
        const detail::DispatchCommitOut commit_out = detail::dispatch_commit(
            {.store = &store,
             .roots = &opt.roots,
             .sum = &sum,
             .db_path = opt.db_path,
             .converge_file_ids = &file_of_map,
             .dirty_files = &dirty_fids});
        tx.commit();
        // 收敛批不解析任何 TU、不发射任何边：悬解丢弃计数归零，防止编辑批
        // 落下的旧值在收敛后冒充当前态（跨运行对比时此键只描述最后一次
        // 真正跑过阶段 B 的运行）。
        store.set_meta("edges_unresolved_dropped", "0");
        // 先库后快照：提交成功后原子替换（协议见 dispatch_commit 的落盘注
        // 释；写失败只丢加速，下一批哈希对不上自弃）。
        persist_dispatch_snapshot(store, commit_out);
        const cg::db::Stats st = cg::db::stats(store);
        sum.symbols = st.symbols;
        sum.edges = st.edges;
        sum.includes = st.includes;
        sum.imports = st.imports;
        sum.type_hints = st.type_hints;
        sum.call_sites = st.call_sites;
        for (int i = 0; i < cg::db::edge_type_count; ++i)
        {
            sum.edges_by_type[i] = st.edges_by_type[i];
        }
        if (!opt.db_path.empty() && opt.db_path != ":memory:")
        {
            std::int64_t    bytes = 0;
            std::error_code ec;
            if (const auto size = std::filesystem::file_size(opt.db_path, ec);
                !ec)
            {
                bytes += static_cast<std::int64_t>(size);
            }
            ec.clear();
            if (const auto size =
                    std::filesystem::file_size(opt.db_path + "-wal", ec);
                !ec)
            {
                bytes += static_cast<std::int64_t>(size);
            }
            sum.db_size_bytes = bytes;
        }
        sum.elapsed_seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
                .count();
        return sum;
    }

} // namespace cg::graph
