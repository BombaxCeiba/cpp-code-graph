/**
 * @module cg.graph.build.model
 *
 * @brief 索引器的公共类型：声明被偷的异常、一次运行的选项、运行汇总，
 *        以及边类型到存储层枚举的映射与阶段计时换算。
 *
 * @internal cg.graph.build 再导出本单元，细节命名空间的
 *           名字对导入方照旧可见。
 */
export module cg.graph.build.model;

import std;
import cg.util;
import cg.db.schema;
import cg.db.schema.side;
import cg.extract.model;

export namespace cg::graph
{
    /**
     * @brief 声明在运行中被偷走（提交段事务内心跳匹配零行）。
     *
     * 提交段发现租约已被改写时抛出：~Tx 先行 ROLLBACK，本批一行业务行都
     * 不落库（把"双写者"降级为"干净让位"）。索引路径让它一路成为命令行
     * 失败（消息可行动）；增量持有者（`ccg update` 传入 caller_holder）
     * 捕获它优雅停轮——队列的未来归偷取者。专设类型是为了让调用方能与
     * 普通运行时错误区分捕获，绝不靠消息文本匹配。
     */
    struct ClaimStolenError : std::runtime_error
    {
        explicit ClaimStolenError(const std::string& what)
            : std::runtime_error(what)
        {
        }
    };

    /** @brief 一次索引运行的选项。 */
    struct IndexOptions
    {
        std::vector<std::string> roots;         // 规范化的绝对项目根
        bool                     force = false; // --force/--full：重解析每个 TU
        bool                     progress = true; // stderr 上的逐 TU 进度行
        std::string              compile_db_path; // 非空时记入 meta
        std::string              db_path; // 仅报告用（":memory:" -> 不计大小）
        /**
         * @brief 解析段工人池的期望规模；0 = 自动按核。
         *
         * 统一并发上限的解析段消费点：CLI 侧由 resolve_jobs 合成生效值
         * （--jobs 旗标 > 库配置键 index-jobs > 自动），BMI 自建段经
         * SelfBuildOptions.jobs 吃同一合成值——两段时间上先后发生不叠加，
         * 峰值并发即该值。此处直接构造 IndexOptions 的调用方（测试等）
         * 沿用 0 = 自动（cg::util::pool::auto_worker_count）。
         */
        int  jobs = 0;
        bool dry_run = false; // 只打印计划，不写库
        /**
         * @brief 提交段写锁仲裁（分段认领 + 事务内心跳 + 排队）。
         *
         * 解析段只读、不持锁不参与；协调只发生在提交段（单一大事务）取
         * 写锁之前：claim_update 排队等待 → 提交段事务内每 ~60s 心跳
         * （零行 = 被偷 → 干净 ROLLBACK）→ COMMIT 后释放。默认 none：
         * `ccg update` 复用本引擎时调用方自持协议，绝不能再入。
         */
        enum class Coordination : std::uint8_t
        {
            none,      ///< 不参与（update 复用引擎、内存库、干跑）
            wait,      ///< 排队等待（--wait [ms]，默认 30 分钟上界）
            fail_fast, ///< 有活声明即失败（--no-wait）
        };
        Coordination coordination = Coordination::none;
        /**
         * @brief 调用方自持的声明记号（caller-held 模式；排队租约协议）。
         *
         * 非空时提交段不自行取声明（不排队、不等待、不建 RAII 守卫），
         * 只做两件事：事务内心跳按本记号续租（heartbeat_in_tx 的
         * WHERE holder=? 保证绝不改写偷取者的行）；心跳匹配零行时抛
         * ClaimStolenError 干净回滚。供两类调用方使用：`ccg update` 的
         * 引擎批（持有者循环自己拥有声明，批间 peek / 批后出队是让位点，
         * 批内让位靠这里）；`ccg index`/`ccg msbuild` 的索引尾部（进程
         * 一开始就主动偷取了租约——db 层 steal_update，本字段让提交段
         * 复用同一行而不是再排队认领自己）。空串 = 既有三种 Coordination
         * 语义原样。
         */
        std::string caller_holder;
        /** @brief caller-held 模式的心跳续租时长（毫秒；0 = 自适应公式）。 */
        std::int64_t caller_lease_ms = 0;
        /** @brief wait 模式的排队等待上界（毫秒；超时诚实失败）。 */
        std::int64_t wait_limit_ms = 1'800'000;
        /** @brief 全量 sha256 扫描（保 mtime 的拷贝会击穿 stat 快路径）。 */
        bool paranoid = false;
        /**
         * @brief 外部播种的脏文件（ccg update；已规范化）。
         *
         * 每个种子在新鲜度扫描判定之前强制进入脏集——主文件种子重解析，
         * 非主文件种子视为内容变脏并传播到其包含者闭包——因此即使编辑
         * 保持了 mtime+size，本运行也得出与普通索引运行对同一树状态
         * 完全相同的结论。
         */
        std::vector<std::string> seed_files;
        /** @brief 动态派发分析（schema v10；默认开）。 */
        bool dispatch = true;
        /**
         * @brief 挪时机设计：编辑批只落阶段 A 行 + 按文件粒度删 vd 边，
         *        RTA/类型传播/dispatch/写回整体推迟到独立收敛批
         *        （`ccg update --drain` / UserPromptSubmit 派生）。
         *
         * @internal 仅在 dispatch=true 时生效。脏期间 meta `dispatch_stale`
         * 记滞后文件数、`dispatch_stale_files` 记脏文件集，查询侧
         * DispatchIndex 感知并显式标注，绝不静默旧数据。收敛批（全量
         * dispatch_commit）或任何普通 `ccg index`/非延迟 update 运行都会
         * 清掉这两个键。租约 D 兼容：延迟收敛就是又一个 update 批次，
         * claim/心跳协议原样复用。
         */
        bool defer_dispatch = false;
    };

    /** @brief 一次索引运行的汇总统计。 */
    struct IndexSummary
    {
        std::int64_t tus = 0;
        std::int64_t fresh = 0;
        std::int64_t stale = 0;
        std::int64_t skipped = 0;
        std::int64_t failed = 0;
        std::int64_t purged_files = 0; // 删除的行（已删源/孤儿）
        /**
         * @brief 快路径跳过的可达性清扫批次数。
         *
         * @internal 无删除且无包含行净减少的提交批整场跳过全局清扫
         *           （判定输入=三种删除来源+覆盖差，见 commit_batch 内
         *           sweep_needed 的说明）；有删除的批照走全量清扫，
         *           此处保持 0。供增量测试断言与性能观测。
         */
        std::int64_t reachability_sweeps_skipped = 0;
        /** @brief 运行后整库总量（stats 形态）。 */
        std::int64_t symbols = 0;
        std::int64_t edges = 0;
        std::int64_t includes = 0;
        std::int64_t imports = 0; // 模块导入关系（schema v5）
        /**
         * @brief 本运行的命名失败类（模块 TU 失败分类学；经典解析错误归入
         *        "parse-failed"），计数降序再按名——failed > 0 时摘要
         *        始终展示的诚实聚合。
         */
        std::vector<std::pair<std::string, std::int64_t>> failure_classes;
        /** @brief PCH v2 规划/构建计数（无 PCH 工程全为 0）。 */
        std::int64_t pch_built = 0;
        std::int64_t pch_reused = 0;
        std::int64_t pch_fallbacks = 0;
        std::int64_t pch_replay_degraded = 0;
        std::int64_t pch_unusable = 0;
        /**
         * @brief PCH 文本回退的两种结局分账：fallback_ok=回退后解析成功
         *（含影子失败后文本重试成功），fallback_failed=回退后仍失败（失败
         * 类 pch-fallback-failed，与纯 pch-unusable 不混计）。
         *
         * @internal 只统计本轮真正解析过的回退 TU；规划面总数在
         * pch_fallbacks（增量轮里未被重解析的规划条目不出现在这两格）。
         */
        std::int64_t pch_fallback_ok = 0;
        std::int64_t pch_fallback_failed = 0;
        /** @brief 逐 TU 的 PCH 判定原因（"`<file>`: `<note>`"）。 */
        std::vector<std::string> pch_notes;
        /**
         * @brief cl 方言宽松特化的诊断驱动内存改写计数（cl 方言专属）。
         *
         * @internal clang 对 MSVC 接受的类外成员特化定义报
         * "template specialization requires 'template<>'" 且自带 FixItHint；
         * ccg 按编译器给定的插入点在内存源码缓冲定点插入 "template<> "
         * 后重解析一次（不落盘）。dialect_fixit_tus = 改写后解析转绿的
         * TU；dialect_fixit_failed_tus = 改写并重解析后仍失败（失败类
         * 口径不变，照常归 msvc-permissive-lenient-specialization）。
         * GNU 方言与无 FixIt 的形状零改动，两个计数恒 0。
         */
        std::int64_t dialect_fixit_tus = 0;
        std::int64_t dialect_fixit_failed_tus = 0;
        /** @brief 被改写 TU 的注记（"`<file>`: N fixit edit(s) in M file(s)
         * ..."）。
         */
        std::vector<std::string> dialect_fixit_notes;
        /**
         * @brief ANSI 编码消毒计数（cl 方言专属）。
         *
         * @internal 字符串/字符字面量内系统 ANSI 码页不可解码的字节
         * （如 GBK 未分配码点——MSVC 按原样透传、clang 在宽/Unicode 字面量
         * 上报 "illegal character encoding" 硬错）被改写为八进制转义后
         * 重解析一次（不落盘）。encoding_scrub_tus = 消毒后解析转绿的 TU；
         * encoding_scrub_failed_tus = 消毒并重解析后仍失败（残余场景照常
         * 归 msvc-lenient-source-encoding 失败类）。合法可解码文本、注释、
         * 原始字符串零改动，两个计数恒 0。
         */
        std::int64_t encoding_scrub_tus = 0;
        std::int64_t encoding_scrub_failed_tus = 0;
        /** @brief 被消毒 TU 的注记（"`<file>`: N encoding unit(s) in M file(s)
         * ..."）。 */
        std::vector<std::string> encoding_scrub_notes;
        /**
         * @brief "报错但 AST 完好"的良性错误索引计数（白名单家族，见
         *        benign_error_families）。
         *
         * @internal 全部 Error 级诊断命中白名单且 TU 有效时该 TU 按成功
         *           索引（不进失败类、不计入 failed），此处计数 + 注记
         *           留痕——AST 完好时的硬错误（如引用成员绑定临时对象的
         *           悬垂引用族，无旗标可压）不再令 TU 整只失败。与失败
         *           类分账：TU 无效/走查崩溃/清单外错误照常判失败，不
         *           出现在这两个字段里。
         */
        std::int64_t benign_errored_tus = 0;
        /** @brief 良性索引 TU 的注记（"`<file>`: ignored N benign error(s)
         * [<family>]: <首条拼写>"）。 */
        std::vector<std::string> benign_error_notes;
        /**
         * @brief 系统头来源标注（"auto-detected" 或空）。
         *
         * @internal 外来原生 MSVC cdb 的 vcvars 重建失败时如实标注；正常
         * 自包含 cdb 与无 cl 条目的工程保持为空（零变化门禁）。
         */
        std::string  system_includes;
        std::int64_t unresolved = 0; // 本运行阶段 B 的丢弃数
        /**
         * @brief 本运行解析并提取的翻译单元里，目标在项目之外（含取不到
         *        声明）而没有发边的条数。
         *
         * @internal 数值是各翻译单元提取结果 TuExtract 的同名卫生计数器
         *           之和：根外的被调用函数与基类，以及取不到声明或声明在
         *           根外的类型别名目标。一条没有发出来的边计一次：调用边
         *           按站点行计（成员调用走查到的调用表达式与成员引用两个
         *           游标算同一条），没有外围函数的调用本来就不成边、不计。
         *           这类边在提取阶段就不发，不进 unresolved（建库阶段的丢
         *           弃数），两者分账。
         */
        std::int64_t external_dropped = 0;
        /** @brief 本运行记入 unresolved_calls 表的未解析调用点数（与 unresolved
         * 分账）。 */
        std::int64_t unresolved_calls = 0;
        /** @brief 本运行见到的项目模板实例总数（含被走查预算截断的）。 */
        std::int64_t inst_bodies_seen = 0;
        /** @brief 本运行因单翻译单元走查预算耗尽而未进入函数体的实例数。 */
        std::int64_t inst_bodies_truncated = 0;
        /** @brief schema v10 动态派发分析计数。 */
        std::int64_t type_hints = 0;
        std::int64_t call_sites = 0;
        std::int64_t dispatch_edges = 0;
        std::int64_t dispatch_fallback_sites = 0;
        /**
         * @brief 本运行 escalation 判定为真的提交批数（派发全站点重解析腿）。
         *
         * @internal 触发面：传播增量态降级、继承/覆盖/特化边集摘要变化、
         *           `#external` 行集变化。> 0 证明该批真的走了派发边整类清
         *           空重建（vd 边删除 + 全站点重解析）——传播侧
         *           rounds/work_items 只量固定点传播（收敛态语料上
         *           escalation 批也可为 0，实测 rounds=1/work_items=0），
         *           幂等门要钉"重解析真发生"须用本计数。
         */
        std::int64_t dispatch_escalations = 0;
        std::int64_t analysis_failed_tus = 0;
        /** @brief 全局传播固定点迭代轮数/工作量（可观测性；触顶时
         * budget=true）。 */
        std::int64_t analysis_rounds = 0;
        std::int64_t analysis_work_items = 0;
        bool         analysis_budget_exhausted = false;
        /** @brief 外部边界 RTA 写入的 `#external` 行数（root set 线）。 */
        std::int64_t external_rta_hints = 0;
        /**
         * @brief 运行收尾时仍未收敛的派发滞后文件数（defer_dispatch
         * 延迟收敛）。
         *
         * @internal 0 = 派发数据与已提交行一致（全量分析刚跑过或从未延迟）。
         * 与 meta `dispatch_stale` 同源，供 update 渲染与 hook 注入显式标注。
         */
        std::int64_t dispatch_stale_files = 0;
        /**
         * @brief 指令哈希门槛的门控观测计数（只观测不改行为）。
         *
         * @internal 口径与观测实验一致：内容真变脏的文件里，
         * c1_normal_changes = 窄版指令摘要前后相同（普通改动可放行
         * 族）；c1_instr_changes = 摘要变化（指令改动，必须级联）；
         * c1_first_seen = 无基线可比（本运行首次收录，保守归指令侧观察）。
         * 计数同时写 meta 键 c1_normal_changes/c1_instr_changes。
         */
        std::int64_t c1_normal_changes = 0;
        std::int64_t c1_instr_changes = 0;
        std::int64_t c1_first_seen = 0;
        /**
         * @brief 头级缓存的启用判定观测计数（启用门槛：命中率≥40%、漂移=0）。
         *
         * @internal headcache_hits/lookups 命中率口径；headcache_records
         * 本运行落账分区数；headcache_enabled 为false 时全 0（CCG_HEADCACHE=0
         * 或 fb 波式分解在开——两者不兼容，记录面被搬空）。
         */
        std::int64_t             headcache_enabled = 0;
        std::int64_t             headcache_lookups = 0;
        std::int64_t             headcache_hits = 0;
        std::int64_t             headcache_records = 0;
        std::int64_t             edges_by_type[cg::db::edge_type_count] = {};
        double                   elapsed_seconds = 0;
        std::int64_t             db_size_bytes = 0;
        std::vector<std::string> roots;
        std::string              mode;            // "full" | "incremental"
        bool                     dry_run = false; // 仅计划，未写任何东西
        std::int64_t             dirty_bytes = 0; // 计划：待重解析的主文件字节
        /**
         * @brief 提交段租约协调的观测面（IndexOptions::coordination）。
         *
         * coord_waited_ms = claim 排队等待的实际墙钟；coord_holder = 本次
         * 持有的声明记号（含 pid）；coord_drain_pending = 释放时
         * pending_updates 仍非空（索引运行期间的编辑已入队）——调用方据此
         * detach 一个 `ccg update --drain` 收敛。coordination == none 时
         * 保持 0/空/false。
         */
        std::int64_t coord_waited_ms = 0;
        std::string  coord_holder;
        bool         coord_drain_pending = false;
        /**
         * @brief 解析期租约心跳的成功续租次数（0 = 未启用或一跳未成）。
         *
         * @internal caller-held 且非干跑/内存库时，解析段由伴随心跳线程
         *           周期续租（detail::ParseLeaseKeepalive）；此计数进
         *           --json 载荷，供 e2e 与真库实测证明解析期确实有人
         *           在续租（大库解析以十分钟计，租约只有百秒级）。
         */
        std::int64_t parse_lease_beats = 0;
        /**
         * @brief 本运行实际覆盖的规范化路径（`ccg update` 的批后清除集）。
         *
         * 组成：本次实际重解析（含尝试后失败）的主 TU 路径，加上包含
         * 闭包传播触及的每个既有文件（种子、内容脏文件、被传播到的
         * 包含者、抹除/缺失文件）。这是保守集合——只有引擎确确实实
         * 决定处理过的文件才在内；是否可出队还须由调用方叠加"批前
         * 快照哈希 == 当前哈希"的判定。dry-run 为空。
         */
        std::vector<std::string> covered_files;

        /**
         * @brief 把同一进程里主轮之后的一个追轮（索引收尾的排空批）的汇总
         *        并进本汇总。
         *
         * @internal 字段分三类。库统计（symbols、edges、edges_by_type、
         *           includes、imports、type_hints、call_sites、dispatch_edges、
         *           dispatch_stale_files、headcache_enabled）是提交后的库快
         *           照：取追轮的值，收尾行才对得上库里的现状（延迟批撤掉
         *           的派发边、滞后文件数都在内）。dispatch_fallback_sites
         *           保持主轮的：延迟批不跑派发决议，追轮那一份是 0 而不是
         *           "库里没有回退站点"，拿它覆盖会让分析行出现"N dispatch
         *           edges, 0 fallback sites"的自相矛盾。终态量（failed、
         *           failure_classes）同样取追轮的值：追轮对同一份命令清单
         *           逐条目重新分类过，历史失败跳过的条目两轮各记一次，累
         *           加会把同一个坏翻译单元记成两个；pch_unusable 是失败类
         *           的派生量，取两轮较大值（主轮那一份含规划面的计数）。
         *           工作量计数（fresh、stale、unresolved、external_dropped、
         *           elapsed_seconds、analysis_*、c1_*、pch 文本回退的三格、
         *           各类注记）按轮累加：fresh/stale 数的是解析次数，同一条
         *           目被两轮都解析的算两次，与复核重试的既有口径一致。
         *           skipped 取追轮的跳过数减去 parsed_only_in_main：追轮跳
         *           过的条目里，更早轮次已经解析过的那部分不是"从未解析"。
         *           parsed_only_in_main 由调用方数出来：命令清单的首条目
         *           （与引擎同一口径——同文件同摘要的重复条目只由首条目
         *           计数）里，主文件在本汇总的 covered_files（更早轮次的
         *           累计覆盖集）里而不在追轮 covered_files 里的那些。覆盖
         *           集对主文件而言就是"引擎对它做过终态判定"（解析、盘
         *           缺、历史失败跳过），所以这些主文件在追轮里的每个首条
         *           目都被跳过、各给追轮的 skipped 贡献 1，按首条目数的
         *           parsed_only_in_main 不会超过 round.skipped。同一文件带
         *           多条摘要、追轮只解析了其中几条时，其余几条若更早轮次
         *           解析过也会留在 skipped 里：覆盖集按文件记，分不出条目
         *           的命运，这是本粒度的边界。
         *           covered_files 并成整次运行的覆盖集（拼接、排序、去
         *           重）：后续追轮数 parsed_only_in_main 时要把更早追轮解
         *           析过的也算进去。tus、mode、roots、dry_run、
         *           system_includes 保持主轮的。
         */
        auto merge_round(
            const IndexSummary& round,
            std::int64_t        parsed_only_in_main) -> void
        {
            fresh += round.fresh;
            stale += round.stale;
            skipped = round.skipped - parsed_only_in_main;
            failed = round.failed;
            failure_classes = round.failure_classes;
            purged_files += round.purged_files;
            reachability_sweeps_skipped += round.reachability_sweeps_skipped;
            symbols = round.symbols;
            edges = round.edges;
            includes = round.includes;
            imports = round.imports;
            // 文本回退总数与两种结局一起按轮累加：索引路径上引擎每轮
            // 都把总数聚合成"回退成功 + 回退仍失败"，摘要行按同一恒等式
            // 展示，只累加结局会让两个口径打架。
            pch_fallbacks += round.pch_fallbacks;
            pch_fallback_ok += round.pch_fallback_ok;
            pch_fallback_failed += round.pch_fallback_failed;
            pch_unusable = std::max(pch_unusable, round.pch_unusable);
            pch_notes.insert(
                pch_notes.end(),
                round.pch_notes.begin(),
                round.pch_notes.end());
            dialect_fixit_tus += round.dialect_fixit_tus;
            dialect_fixit_failed_tus += round.dialect_fixit_failed_tus;
            dialect_fixit_notes.insert(
                dialect_fixit_notes.end(),
                round.dialect_fixit_notes.begin(),
                round.dialect_fixit_notes.end());
            encoding_scrub_tus += round.encoding_scrub_tus;
            encoding_scrub_failed_tus += round.encoding_scrub_failed_tus;
            encoding_scrub_notes.insert(
                encoding_scrub_notes.end(),
                round.encoding_scrub_notes.begin(),
                round.encoding_scrub_notes.end());
            benign_errored_tus += round.benign_errored_tus;
            benign_error_notes.insert(
                benign_error_notes.end(),
                round.benign_error_notes.begin(),
                round.benign_error_notes.end());
            unresolved += round.unresolved;
            external_dropped += round.external_dropped;
            unresolved_calls += round.unresolved_calls;
            inst_bodies_seen += round.inst_bodies_seen;
            inst_bodies_truncated += round.inst_bodies_truncated;
            type_hints = round.type_hints;
            call_sites = round.call_sites;
            dispatch_edges = round.dispatch_edges;
            dispatch_escalations += round.dispatch_escalations;
            analysis_failed_tus += round.analysis_failed_tus;
            analysis_rounds += round.analysis_rounds;
            analysis_work_items += round.analysis_work_items;
            analysis_budget_exhausted =
                analysis_budget_exhausted || round.analysis_budget_exhausted;
            external_rta_hints += round.external_rta_hints;
            dispatch_stale_files = round.dispatch_stale_files;
            c1_normal_changes += round.c1_normal_changes;
            c1_instr_changes += round.c1_instr_changes;
            c1_first_seen += round.c1_first_seen;
            headcache_enabled = round.headcache_enabled;
            headcache_lookups += round.headcache_lookups;
            headcache_hits += round.headcache_hits;
            headcache_records += round.headcache_records;
            for (int i = 0; i < cg::db::edge_type_count; ++i)
            {
                edges_by_type[i] = round.edges_by_type[i];
            }
            elapsed_seconds += round.elapsed_seconds;
            dirty_bytes += round.dirty_bytes;
            parse_lease_beats += round.parse_lease_beats;
            covered_files.insert(
                covered_files.end(),
                round.covered_files.begin(),
                round.covered_files.end());
            std::ranges::sort(covered_files);
            covered_files.erase(
                std::unique(covered_files.begin(), covered_files.end()),
                covered_files.end());
        }
    };

    namespace detail
    {
        /** @internal cg.extract 的 SymKind/EdgeKind 与播种 id 一一对应。 */
        constexpr auto to_db_kind(cg::extract::SymKind k) -> cg::db::SymbolKind
        {
            return cg::db::symbol_kind_of(
                static_cast<std::int64_t>(static_cast<int>(k)));
        }

        constexpr auto to_db_edge(cg::extract::EdgeKind k) -> cg::db::EdgeType
        {
            return cg::db::edge_type_of(
                static_cast<std::int64_t>(static_cast<int>(k)));
        }

        /**
         * @brief 两个 steady_clock 时间点之间的微秒差。
         *
         * @internal 支撑 -v 的逐阶段计时；steady_clock 读数是纳秒级精度，
         * 每阶段一对读数不构成可测开销。
         */
        [[nodiscard]]
        inline auto phase_us(
            std::chrono::steady_clock::time_point a,
            std::chrono::steady_clock::time_point b) -> double
        {
            return std::chrono::duration<double, std::micro>(b - a).count();
        }

        /**
         * @brief 阶段 B 模板实例证据刷新、未解析调用缓冲与增量定点同步的共享
         *        视图。
         *
         * @internal feed_edge_slots_ 开头填充，随后的
         * insert_edges_and_includes_ 消费
         * pending_unresolved、erase_files、before_targets、
         *           before_virt_receivers、before_fallbacks 与
         *           affected_non_writable 完成落表和双向定点同步后清空。
         */
        struct TemplateEvidenceSync
        {
            using TargetMap = std::unordered_map<
                cg::db::TemplateCallSite,
                std::vector<cg::db::SymId>,
                cg::db::TemplateCallSiteHash>;
            using FallbackMap = std::unordered_map<
                cg::db::TemplateCallSite,
                cg::db::TemplateSiteFallback,
                cg::db::TemplateCallSiteHash>;
            using VirtMap = std::unordered_map<
                cg::db::TemplateCallSite,
                cg::db::VirtualTargetReceivers,
                cg::db::TemplateCallSiteHash>;
            using SiteSet = std::unordered_set<
                cg::db::TemplateCallSite,
                cg::db::TemplateCallSiteHash>;

            std::vector<TargetMap>                 entry_targets;
            TargetMap                              global_targets;
            TargetMap                              before_targets;
            VirtMap                                before_virt_receivers;
            VirtMap                                global_virt_receivers;
            SiteSet                                before_present;
            SiteSet                                global_present;
            FallbackMap                            before_fallbacks;
            FallbackMap                            pre_cascade_fallbacks;
            VirtMap                                pre_cascade_virt_receivers;
            std::vector<cg::db::TemplateCallSite>  affected_non_writable;
            std::vector<cg::db::FileId>            erase_files;
            std::vector<cg::db::SymId>             seen_affected_srcs;
            std::unordered_set<cg::db::FileId>     dirty_dispatch_files;
            std::vector<cg::db::UnresolvedCallRow> pending_unresolved;
            cg::util::StringSet                    pending_unresolved_keys;

            void feed_unresolved(
                cg::db::SymId    src_id,
                cg::db::FileId   site_file_id,
                int              site_line,
                int              site_col,
                std::string      callee_text,
                std::string_view reason,
                bool             is_dependent = false)
            {
                const std::string key = std::format(
                    "{}|{}|{}|{}|{}",
                    src_id,
                    site_file_id,
                    site_line,
                    site_col,
                    callee_text);
                if (pending_unresolved_keys.insert(key).second)
                {
                    pending_unresolved.push_back(
                        cg::db::UnresolvedCallRow{
                            .src_id = src_id,
                            .site_file_id = site_file_id,
                            .site_line = site_line,
                            .site_col = site_col,
                            .callee_text = std::move(callee_text),
                            .reason = std::string{reason},
                            .is_dependent = is_dependent});
                }
            }

            void clear()
            {
                entry_targets.clear();
                global_targets.clear();
                before_targets.clear();
                before_virt_receivers.clear();
                global_virt_receivers.clear();
                before_present.clear();
                global_present.clear();
                before_fallbacks.clear();
                pre_cascade_fallbacks.clear();
                pre_cascade_virt_receivers.clear();
                affected_non_writable.clear();
                erase_files.clear();
                seen_affected_srcs.clear();
                pending_unresolved.clear();
                pending_unresolved_keys.clear();
            }
        };
    } // namespace detail
} // namespace cg::graph
