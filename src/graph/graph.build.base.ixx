/**
 * @module cg.graph.build.base
 *
 * @brief 索引器继承链的链头：数据成员、嵌套类型与被多个阶段共用的
 *        小函数。
 *
 * @internal 各阶段单元继承本单元或更上层的单元，对外只有 cg.graph.build
 *           的 Indexer。
 */
export module cg.graph.build.base;

import std;
import cg.util;
import cg.db;
import cg.clang;
import cg.extract;
import cg.analysis;
import cg.graph.traverse;
import cg.graph.waveflush;
import cg.graph.symledger;
import cg.graph.headdomain;
import cg.graph.incrcapture;
import cg.graph.timing;
import cg.graph.build.model;
import cg.graph.build.files;
import cg.graph.build.keepalive;
import cg.graph.build.indirect;

export namespace cg::graph
{
    /**
     * @brief 索引器的链头：数据成员、嵌套类型与被多个阶段共用的
     *        小函数；成员函数照原样搬入，供上层层与 Indexer 调用。
     */
    class IndexerBase
    {
    public:
        IndexerBase(cg::db::GraphStore& store, IndexOptions options)
            : store_(store), opt_(std::move(options))
        {
        }

        // 值语义域成员不可拷贝不可搬移（见尾部成员区说明），整条继承
        // 链随之删除拷贝与移动。
        IndexerBase(const IndexerBase&) = delete;
        IndexerBase& operator=(const IndexerBase&) = delete;
        IndexerBase(IndexerBase&&) = delete;
        IndexerBase& operator=(IndexerBase&&) = delete;

        /**
         * @brief 逐编译数据库条目的新鲜度计划（pass 1 的产物）。
         *
         * @internal 每条目一行：去重后首个条目持有完整决策，别名条目
         *           （同文件同摘要）复用首条的指针级状态。
         */
        struct MainPlan
        {
            const cg::clang::CompileCommand* cmd = nullptr;
            cg::db::FileId                   fid = 0; // 0 = 尚未索引
            std::string                      digest;
            detail::FileStat                 st;
            bool                             parse = false; // TU 须重提取
            bool        missing = false; // stat 失败：记失败 + 清除
            std::string hash;            // 本运行算得的内容哈希
            /**
             * @brief 非空 = 该条目世界状态未变，按上次失败跳过。
             *
             * @internal 指向 pass 1 前的 failures 快照（快照在其后
             * 不再增长，指针稳定）。failure_skip 不产生 job、不 doom、
             * 不播种前向闭包。
             */
            const cg::db::FailureRow* failure_skip = nullptr;
        };

        /** @brief 一个待重解析 TU 的计划载荷（解析代价代理与失败键）。 */
        struct StaleTu
        {
            const cg::clang::CompileCommand* cmd = nullptr;
            cg::db::FileId                   fid = 0; // 0 = 新
            std::string                      hash;
            std::string                      digest; // 失败记录键的一部分
            std::int64_t   mtime_ns = 0;             // 失败记录里的 stat 身份
            std::uintmax_t size = 0;                 // 主文件字节；解析代价代理
        };

        /** @brief 一个解析作业的多阶段产物（提取、分析、失败与计时）。 */
        struct TuResult
        {
            cg::extract::TuExtract   ex;
            cg::analysis::TuAnalysis analysis;
            std::string              failure;
            bool                     analysis_failed = false;
            double                   parse_us = 0.0;
            double                   visit_us = 0.0;
            std::string dialect_fixit_note;  // 非空 = 发生过诊断驱动改写
            std::string encoding_scrub_note; // 非空 = 发生过编码消毒
            /// 非空 = 错误全为良性白名单家族、TU 照常索引（成功侧注记，
            /// 只在走查成功后写下——失败 TU 绝不携带）。
            std::string benign_error_note;
            /**
             * @brief 失败诊断定位到的文件（绝对、规范化、去重；仅模块 TU
             *        收集）。
             *
             * @internal 失败 TU 的 includes 行无从产生（提取只在零诊断解析后
             * 运行），诊断定位是"哪个依赖文件杀死了本次解析"的直接证词——
             * 失败记录把它们冻结进 deps_json，修复这些文件即触发重试。
             */
            std::vector<std::string> failure_files;
            /** @brief analysis.collect 走查墙钟（微秒；性能观测面）。 */
            double analysis_us = 0.0;
        };

        /**
         * @brief 单次解析尝试的产物。
         *
         * @internal result 以初值线程化承载重试轮间的观测字段残留
         *           （调用方每轮只重置 failure 与 ex，其余字段在下一轮
         *           未重写时保留上一轮的值），计时与注记字段的消费面
         *           只读终局轮。
         */
        struct AttemptOut
        {
            /** @brief 是否真正发起过 parse（影子 PCH 文本回退的重试门槛）。 */
            bool did_parse = false;
            /** @brief 本次尝试的解析产物（失败文本在 failure）。 */
            TuResult result{};
            /**
             * @brief 错误级诊断条数（未发起 parse、装载失败/引擎异常时
             *        为 0）。
             *
             * 影子 PCH 回退的注记文案用它区分触发形态：有诊断=影子装载
             * 成功但 TU 自身诊断失败；零诊断=影子装载本身失败。
             */
            std::size_t error_count = 0;
        };

        /**
         * @brief 提交段的共享状态：run 的计划/解析产物与库快照以引用
         *        打包过给 commit_batch（纯搬迁，无所有权转移）。
         *
         * @internal 复核段会重排 jobs/results、重算存活判定并撤销部分
         *           整体清除，故若干成员是可变引用。
         */
        struct CommitState
        {
            IndexSummary&          sum;
            std::vector<MainPlan>& plans;
            const std::map<std::pair<std::string, std::string>, std::size_t>&
                                                  dedup;
            std::vector<StaleTu>&                 jobs;
            std::vector<TuResult>&                results;
            const std::vector<cg::db::FileRow>&   existing_files;
            cg::util::StringMap<cg::db::FileRow>& row_by_path;
            cg::util::StringMap<cg::db::FileRow>& fold_row;
            const std::unordered_map<
                cg::db::FileId,
                std::vector<cg::db::FingerprintRow>>& fp_by_file;
            const std::unordered_map<
                cg::db::FileId,
                std::vector<cg::db::FailureRow>>&                  fail_by_file;
            const std::unordered_map<cg::db::FileId, std::string>& path_of;
            const std::
                unordered_map<cg::db::FileId, std::vector<cg::db::FileId>>& fwd;
            /** @brief pass 1b 抹除集（盘上消失/离开编译库的既有文件）。 */
            const std::unordered_set<cg::db::FileId>& erased;
            /**
             * @brief 快照包含图的原始目标串（包含者 -> 旧包含目标）。
             *
             * @internal 快路径的覆盖差检查输入：重写文件被 purge 的旧
             *           包含行必须被本批回写目标集覆盖，否则照走全量清扫。
             */
            const std::unordered_map<cg::db::FileId, std::vector<std::string>>&
                old_includes;
            /**
             * @brief 主文件条目整组退役（有主指纹的文件当前编译库零条目）。
             *
             * @internal 根集失守信号：头形态主文件离开编译库时不进抹除集
             *           也无人包含，行还在、根已失——在场则不可跳过清扫。
             */
            bool                                main_entries_retired = false;
            const cg::util::StringSet&          main_paths;
            std::unordered_set<cg::db::FileId>& ok_entries;
            std::unordered_set<cg::db::FileId>& failed_entries;
            std::unordered_set<cg::db::FileId>& all_failed_fids;
            std::unordered_set<cg::db::SymId>&  doomed;
            /**
             * @brief 重写集（首遍解析的包含闭包 ∪
             * 配置变更域第二遍种子的闭包）。
             *
             * @internal 行清除面=本批将重解析的观察者闭包。名字桶全塞
             *           与死者社会关系种子已删——分析层判定无权把文件
             *           升格进此面（升格文件的行清除将无重提取回填）。
             */
            const std::unordered_set<cg::db::FileId>& reached;
            /**
             * @brief 终态确证真死的键行（挂在行清除面够不到的文件上）。
             *
             * @internal 复核闸同一判据收集（编辑/模板实例档精确比对）；
             *           提交段显式删行，外键级联清边/线索/站点/子成员。
             */
            const std::vector<cg::db::SymId>& dead_symbol_rows;
            /**
             * @brief 名字桶真触发（复核闸放行）置位的分析层升级开关。
             *
             * @internal 消费点是 commit 段 dispatch 的 escalation 判定
             *           （全站点决议重做+派发边整类清空）；延迟批落 meta
             *           dispatch_name_escalation 跨批传递。
             */
            bool name_lift_escalation = false;
            /**
             * @brief 新鲜度扫描攒下的指纹/哈希载荷（引用 run 局部向量）。
             *
             * @internal 非常量引用：提交段开头的陈旧快照核对发现行已被
             *           并发写者删除时，死 id 的载荷在此整体丢弃（行没了，
             *           旧 id 的指纹无主可挂——复活只救"本批正在写入"的
             *           路径引用，不救快照旁路载荷）。
             */
            std::vector<cg::db::FingerprintRow>&             fp_writes;
            std::unordered_map<cg::db::FileId, std::string>& hash_writes;
            const std::string&                               roots_digest;
            /** @brief 本运行的引擎记号（复核与第二遍补解析重跑解析池的输入）。
             */
            const std::string& engine_token;
            /** @brief 本运行的产出条目标准版本表（重跑解析池的输入）。 */
            const cg::util::StringMap<std::string>& producer_std_of;
            /** @brief 只读路径身份单点（重跑解析池的输入）。 */
            const detail::PathLookup& fid_of;
            /**
             * @brief 解析期租约心跳线程（可空；caller-held 时非空）。
             *
             * @internal 提交段拿写锁之前必须先停掉它（事务内的
             *           heartbeat_in_tx 从此接管续租）：独立连接的心跳
             *           在写事务期间只会与自己的写锁互撞空转。
             */
            detail::ParseLeaseKeepalive* keepalive = nullptr;
        };

    protected:
        /**
         * @brief 解析池的观测计数（工人线程原子累加，收尾并入摘要）。
         *
         * @internal 文本回退计回退成功与仍失败两结局；诊断驱动改写与
         *           编码消毒各计转绿与仍失败两结局（仍失败照常归各自
         *           具名失败类）；"报错但 AST 完好"的良性白名单家族只有
         *           成功端一种结局（失败侧照常走 failed）。
         */
        struct PoolCounters
        {
            std::atomic<std::int64_t> pch_fallback_ok{0};
            std::atomic<std::int64_t> pch_fallback_failed{0};
            std::atomic<std::int64_t> dialect_fixit_ok{0};
            std::atomic<std::int64_t> dialect_fixit_failed{0};
            std::atomic<std::int64_t> encoding_scrub_ok{0};
            std::atomic<std::int64_t> encoding_scrub_failed{0};
            std::atomic<std::int64_t> benign_errored_ok{0};
        };

        /** @brief 运行身份：引擎令牌与根集摘要。 */
        struct RunIdentity
        {
            std::string engine_token;
            std::string roots_digest;
        };

        /**
         * @brief run 的库快照：过期检查所需的一切只读一次的产物。
         *
         * @internal 指纹在库中按（文件, 命令摘要）键控：多编译数据库条目
         *           的文件每条目一行。fold_row 键为 path_compare_key 折叠
         *           键（与查询侧 ascii_lower 的分工见 PathLookup）。
         */
        struct RunSnapshot
        {
            std::vector<cg::db::FileRow>         existing_files;
            cg::util::StringMap<cg::db::FileRow> row_by_path;
            cg::util::StringMap<cg::db::FileRow> fold_row;
            std::unordered_map<
                cg::db::FileId,
                std::vector<cg::db::FingerprintRow>>
                fp_by_file;
            std::unordered_map<cg::db::FileId, std::vector<cg::db::FailureRow>>
                                                 fail_by_file;
            std::vector<cg::db::IncludeLink>     include_links;
            cg::util::StringMap<cg::db::FileRow> drift_row;
            bool                                 force_all = false;
            cg::util::StringSet                  seed_fold;
        };

        /** @brief pass 1 计划批：逐条目计划与 (主文件, 摘要) 去重表。 */
        struct BatchPlans
        {
            std::vector<MainPlan>                                      plans;
            std::map<std::pair<std::string, std::string>, std::size_t> dedup;
        };

        /**
         * @brief run 的文件身份图：主文件集、包含解析器与反向包含边。
         *
         * @internal 漂移条目的库内拼写与命令拼写不同：按路径文本比较会把
         *           那条既有行误当成"非主文件"（stat/内容脏检查、甚至抹
         *           除集）。fid 是身份，故主文件判定同时认计划里解析到的
         *           行 id（main_file_ids）。rev 是保守解析的反向边（目标
         *           → 包含者）；失败 TU 的 includes 行在失败时已被清除，
         *           靠 includes 表无法传播其依赖变化，失败记录里的依赖闭
         *           包并入反向边，使依赖内容变脏/消失时该失败 TU 进入
         *           reached 并强制重试。
         */
        struct FileGraph
        {
            cg::util::StringSet                             main_paths;
            std::unordered_set<cg::db::FileId>              main_file_ids;
            detail::IncludeResolver                         resolver;
            std::unordered_map<cg::db::FileId, std::string> path_of;
            std::unordered_map<cg::db::FileId, std::vector<cg::db::FileId>> rev;
        };

        /** @brief pass 1b 的新鲜度扫描产物（脏集、抹除集与写回载荷）。 */
        struct ContentScan
        {
            std::unordered_set<cg::db::FileId>              content_dirty;
            std::unordered_set<cg::db::FileId>              erased;
            std::vector<cg::db::FingerprintRow>             fp_writes;
            std::unordered_map<cg::db::FileId, std::string> hash_writes;
        };

        /** @brief 幸存者判定的产物：末日集与四类条目存活面。 */
        struct SurvivorSets
        {
            std::unordered_set<cg::db::SymId>  doomed;
            std::unordered_set<cg::db::FileId> ok_entries;
            std::unordered_set<cg::db::FileId> failed_entries;
            std::unordered_set<cg::db::FileId> all_failed_fids;
            std::unordered_set<cg::db::FileId> prune_seed_fids;
        };

        /** @brief 死者播种域：第二遍解析的种子与包含差原料。 */
        struct DoomedSeeds
        {
            std::vector<cg::db::FileId> seeds;
            std::unordered_map<cg::db::FileId, std::vector<std::string>>
                                               old_includes;
            std::unordered_set<cg::db::FileId> seeded;
            bool                               main_entries_retired = false;
            std::unordered_set<cg::db::FileId> retired_digest_fids;
        };

        /** @brief 终态复核的判定输入与结论（存活判定的单一数据面）。 */
        struct TerminalReview
        {
            bool                               name_lift_escalation = false;
            std::unordered_set<cg::db::FileId> edited_fids;
            std::unordered_set<cg::db::FileId> rewrite_will;
            cg::util::StringSet                successful_tu_fresh_keys;
            cg::util::StringSet                failed_entry_revived_keys;
        };

        /** @brief 提交段租约协调的产物（认领守卫与协调参数）。 */
        struct CommitLease
        {
            bool                                    coordinate = false;
            bool                                    caller_held = false;
            std::optional<cg::db::UpdateClaimGuard> guard;
            std::string                             holder;
            std::int64_t                            lease_ms = 0;
        };

        /** @brief 批 TU：关波形态下提交段消费的解析产物（整体搬移）。 */
        struct RunTu
        {
            const cg::clang::CompileCommand* cmd = nullptr;
            cg::db::FileId                   fid = 0;
            std::string                      hash;
            std::string              digest; // 条目命令摘要（贡献票的条目身份）
            cg::extract::TuExtract   ex;
            cg::analysis::TuAnalysis analysis;
        };

        /**
         * @brief 统一消费视图：波式=账本 TU（搬运序=jobs 序）；否则=批
         *        TU（现状）。四类循环（包含/分析载荷/边域/清扫差）共用。
         */
        struct TuView
        {
            const cg::clang::CompileCommand* cmd = nullptr;
            cg::db::FileId                   fid = 0;
            // 条目命令摘要视图（贡献票的条目身份；指向账本/批 TU 的串）。
            std::string_view                            digest;
            const cg::analysis::TuAnalysis*             analysis = nullptr;
            const std::vector<cg::extract::IncludeRec>* includes = nullptr;
            const std::vector<cg::extract::ImportRec>*  imports = nullptr;
        };

        /**
         * @brief 条目选票集：本批每个成功条目一张（schema v18 行生老
         *        死记账制）。
         *
         * @internal 符号发射面（定义级名字）∪ 边解析命中的目标面（引用
         *           级名字——前置声明+指针/引用使用的浅引用经 uses 边的
         *           延迟解析命中也投活票）。条目重解析后与历史贡献做
         *           差：不再贡献的行撤票、仍贡献的续票；未重解析条目的
         *           票按增量契约默认有效。票数归零的行在 dispatch 装载
         *           前删除。
         */
        struct EntryVotes
        {
            const cg::clang::CompileCommand*  cmd = nullptr;
            std::string_view                  digest;
            std::unordered_set<cg::db::SymId> votes;
        };

        /** @brief 提交段的消费视图族：批 TU、统一视图、选票集与重写面。 */
        struct BatchViews
        {
            std::vector<RunTu>      batch;
            std::vector<TuView>     tu_views;
            std::vector<EntryVotes> entry_votes;
            /** @brief 归零仲裁候选：本批全部撤票动作触及的符号。 */
            std::unordered_set<cg::db::SymId>  retracted_votes;
            std::unordered_set<cg::db::FileId> rewrite;
        };

        /** @brief 事务内心跳状态（跨段共享的节流视图；定义在细节命名空间，
         *        派发提交族经它直接心跳）。 */
        using LeaseBeat = detail::LeaseBeat;

        /** @brief 提交段的文件行注册表（路径 → id 的写侧缓存状态；定义在
         *        细节命名空间，派发提交族经它直接找文件编号）。 */
        using FileIdCtx = detail::FileIdCtx;

        /** @brief 阶段 A 的发射产物：键→id 映射与逐文件新鲜键集。 */
        struct PhaseAOut
        {
            cg::util::StringViewMap<cg::db::SymId> key_id;
            std::unordered_map<cg::db::FileId, std::vector<cg::db::StrId>>
                fresh_keys;
            /** @brief 本批符号写入触及的文件（含 PCH 装载域：影子 PCH
             *         的伞头闭包不产生 include 边，符号是它仍属解析闭包
             *         的唯一在库证据）。可达性清扫把它并入种子——删除
             *         刚写入符号的文件行等于级联清掉本批成果，随后的贡
             *         献票发射即引用死符号 id 而外键失败。 */
            std::unordered_set<cg::db::FileId> symbol_sink_files;
        };

        /**
         * @brief 阶段 B 批量去重的站点槽账本：发射期喂入、去重收口后
         *        统一落库。
         *
         * @internal 同一 (src,dst,type,site_file,line) 站点被多个 TU
         *           重复观察时只写一行——occurrences 求和，attrs/
         *           confidence 首写胜出（与 upsert_edge 的"首插带列、
         *           冲突只 bump"逐行等价）。解析仍逐发射执行，
         *           sum.unresolved / syms_.unknown_names_ 的计数语义不变。
         *           参考语料实测 1,869,137 次边发射收敛为 260,734 个
         *           唯一站点。
         */
        struct EdgeFeed
        {
            /** @brief 站点身份键（去重维度）。 */
            struct Key
            {
                cg::db::SymId    src = 0;
                cg::db::SymId    dst = 0;
                cg::db::EdgeType type = cg::db::EdgeType::Calls;
                cg::db::FileId   site_file = 0;
                int              site_line = 0;
                bool             operator==(const Key&) const = default;
            };

            /**
             * @brief 站点键的哈希：五个整数字段原样逐个经 mix_hash 揉进
             *        种子（不过标准库哈希：有的标准库对整数做逐字节的
             *        乘法，慢好几倍）。
             *
             * 调用运算符在 GCC 编译器下不承诺不抛出，原因见
             * cg::util::is_gcc。
             */
            struct KeyHash
            {
                [[nodiscard]]
                auto operator()(const Key& k) const noexcept(!cg::util::is_gcc)
                    -> std::size_t
                {
                    std::size_t h = cg::util::mix_hash(
                        static_cast<std::size_t>(k.src),
                        static_cast<std::size_t>(k.dst));
                    h = cg::util::mix_hash(h, static_cast<std::size_t>(k.type));
                    h = cg::util::mix_hash(
                        h,
                        static_cast<std::size_t>(k.site_file));
                    return cg::util::mix_hash(
                        h,
                        static_cast<std::size_t>(k.site_line));
                }
            };

            /** @brief 落库行（首写胜出载荷 + occurrences 累加器）。 */
            struct Row
            {
                cg::db::SymId    src = 0;
                cg::db::SymId    dst = 0;
                cg::db::EdgeType type = cg::db::EdgeType::Calls;
                cg::db::FileId   site_file = 0;
                int              site_line = 0;
                std::uint32_t    attrs = 0;
                double           confidence = 1.0;
                std::int64_t     occurrences = 0;
            };
            std::vector<Row>                              slots;
            std::unordered_map<Key, std::size_t, KeyHash> slot_of{8};

            /**
             * @brief 解析后站点键的喂入器（emit_edge_observation_ 的
             *        可写侧收尾，两分支共用）：首喂建槽（attrs/conf
             *        首写胜出），后续只累 occurrences——与 Row 语义逐
             *        字段同构。
             */
            void feed(
                cg::db::SymId    s,
                cg::db::SymId    d,
                cg::db::EdgeType ty,
                cg::db::FileId   sf,
                int              ln,
                std::uint32_t    attrs,
                double           conf,
                std::int64_t     occ)
            {
                const Key slot_key{
                    .src = s,
                    .dst = d,
                    .type = ty,
                    .site_file = sf,
                    .site_line = ln};
                const auto [it, fresh] =
                    slot_of.try_emplace(slot_key, slots.size());
                if (fresh)
                {
                    slots.push_back(
                        Row{.src = s,
                            .dst = d,
                            .type = ty,
                            .site_file = sf,
                            .site_line = ln,
                            .attrs = attrs,
                            .confidence = conf,
                            .occurrences = occ});
                }
                else
                {
                    slots[it->second].occurrences += occ;
                }
            }
        };

        /**
         * @brief 一次边发射观察：波式账本回放与逐 TU 记录两分支的公共
         *        数据面（emit_edge_observation_ 的输入）。
         *
         * @internal dst_key/dst_meta 存指针：源槽（波式的
         * detail::WaveFlush::FlushEdgeSlot 或抽取记录的
         * EdgeDst）在发射循环内存活，指针形态让 精确键直查（by_key 收 string
         * 引用）与解析元数据都 零拷贝。
         */
        struct EdgeObservation
        {
            cg::db::FileId   site = 0; // 拥有该站点的文件
            std::size_t      tu = 0;   // 发射条目（投票与作用域解析的键）
            std::string_view src_key;  // 源符号键（key_id 直查）
            bool             dst_is_key = false; // 目标形态：精确键或解析元数据
            const std::string* dst_key = nullptr; // dst_is_key 时的精确键
            const cg::extract::CalleeMeta* dst_meta = nullptr; // 延迟形态
            cg::extract::EdgeKind          kind = cg::extract::EdgeKind::Calls;
            int                            site_line = 0;
            std::uint32_t                  attrs = 0;
            std::int64_t                   emissions = 1; // 解析失败的计数口径
            std::int64_t                   occurrences = 1; // 站点行的计数口径
        };

        /**
         * @brief 把一个待解析条目装载进解析批次（jobs 与 results 同步
         *        追加）。
         *
         * @return 是否装载（不解析或盘缺的条目返回 false）。
         */
        auto add_job_(
            std::vector<StaleTu>&  jobs,
            std::vector<TuResult>& results,
            MainPlan&              p) -> bool
        {
            if (!p.parse || p.missing)
            {
                return false;
            }
            jobs.push_back(
                {.cmd = p.cmd,
                 .fid = p.fid,
                 .hash = p.hash,
                 .digest = p.digest,
                 .mtime_ns = p.st.mtime_ns,
                 .size = static_cast<std::uintmax_t>(p.st.size)});
            results.emplace_back();
            return true;
        }

        /** @brief 事务内租约心跳拍（节流与被偷让位语义见 LeaseBeat）；
         *        实现在细节命名空间，派发提交族直接调它。 */
        void lease_beat_(LeaseBeat& beat) { detail::lease_beat(store_, beat); }

        /**
         * @brief 写侧路径身份单点：新行登记属提交事务（读侧见
         *        detail::PathLookup）；实现在细节命名空间，派发提交族直接
         *        调它。
         *
         * @internal 精确命中直取；未命中按折叠键复用既有行并重拼存储
         *           拼写（set_file_path + 两张表同步改写）；再未命中登
         *           记新行（upsert_file）并入 new_files。
         */
        auto file_id_of_(
            FileIdCtx&         reg,
            CommitState&       st,
            const std::string& path) -> cg::db::FileId
        {
            return detail::file_id_of(
                store_,
                reg,
                st.row_by_path,
                st.fold_row,
                path);
        }

        /**
         * @brief 分析载荷的 owner 符号解析（key_id 直查 + 活性预检 +
         *        库查兜底）；实现在细节命名空间，派发提交族直接调它。
         *
         * @internal key_id 键型即 string_view：零拷贝直查。key_id 在
         *           符号发射段填充，其行随后可能被逐文件 purge 的
         *           doomed 删除（源不再发射该符号、全败清除误伤等）；
         *           owner 行缺席即丢弃引用它的派生行（线索/站点/契约
         *           边），与边发射的 known_symbol_ids 预检同一防线语义
         *           （实测事故先例）。库查分支天然只返回当下存活的行。
         */
        [[nodiscard]]
        std::optional<cg::db::SymId> analysis_owner_id_(
            const cg::util::StringViewMap<cg::db::SymId>& key_id,
            std::string_view                              key)
        {
            return detail::owner_id_of(store_, &key_id, key);
        }

        /**
         * @brief 把一个文件的全部既有符号并入末日集合（run 的符号末日段
         *        与提交段的重写覆盖共用）。
         */
        void doom_symbols_of_file_(
            std::unordered_set<cg::db::SymId>& doomed,
            cg::db::FileId                     fid) const
        {
            if (fid == 0)
            {
                return;
            }
            for (const cg::db::FileSymbolKey& k :
                 cg::db::file_symbol_keys(store_, fid))
            {
                doomed.insert(k.id);
            }
        }

        /**
         * @brief 供父链接使用的 "scope|name" 别名。
         *
         * @internal 前序走查先于成员压入记录，故该映射是完备的。
         */
        [[nodiscard]]
        static auto record_alias(const cg::extract::SymbolRec& s) -> std::string
        {
            return s.scope.empty() ? s.name
                                   : std::format("{}|{}", s.scope, s.name);
        }

        /**
         * @brief 从本符号的 scope 与父名推导父记录的 "scope|name" 别名
         *        （'scope' 以 "::parent" 结尾）。记录链不一致/无父时返回
         *        空串（不链接）。
         */
        [[nodiscard]]
        static auto parent_alias_of(const cg::extract::SymbolRec& s)
            -> std::string
        {
            if (s.parent.empty())
            {
                return {};
            }
            std::string       parent_scope;
            const std::string tail = "::" + s.parent;
            if (s.scope.ends_with(tail))
            {
                parent_scope = s.scope.substr(0, s.scope.size() - tail.size());
            }
            else if (s.scope == s.parent)
            {
                parent_scope.clear();
            }
            else
            {
                return {};
            }
            return parent_scope.empty()
                       ? s.parent
                       : std::format("{}|{}", parent_scope, s.parent);
        }

        /**
         * @brief 把撤票返回的受影响符号收进归零仲裁候选集。
         *
         * @internal 全败清除/盘缺/条目退役/抹除清扫的共同收口：受影响
         *           集先于删除物化（store 的 retract_* 内部"先读后删"），
         *           归零仲裁在提交段最后以该候选集为输入。
         */
        void retract_votes_into_(
            std::vector<cg::db::SymId>&&       affected,
            std::unordered_set<cg::db::SymId>& candidates)
        {
            candidates.insert(affected.begin(), affected.end());
        }

        cg::db::GraphStore& store_;
        IndexOptions        opt_;
        /**
         * @brief 根 + 编译数据库自身的目录拼写，每运行构建一次；每个工人
         *        的提取都把身份锚定到它们上。
         */
        cg::extract::ExtractOptions  extract_opt_;
        cg::analysis::CollectOptions collect_opt_;

        /** @brief 已消费的池结果数（run 解析池与复核回路共享的事务游标，
         *         决定复核后 run_parse_pool_ 只重跑的尾部起点）。 */
        std::size_t result_base_ = 0;

        /**
         * @brief 值语义域对象（波式分解/符号账目/头级缓存/增量捕获/计时）：
         *        成员直接嵌入，域间互不持有引用、互不调用。
         *
         * @internal 域对象删除拷贝与移动——fb_.fb_key_list_/fb_.fb_path_list_
         * 持有 指向同域 intern map 节点的指针，头级缓存构造注入指向
         *           同域兄弟成员的指针，对象一旦搬移这些指针即悬垂；
         *           链头同步删除拷贝与移动，各层与 Indexer 随之。
         */
        detail::WaveFlush       fb_;
        detail::SymLedger       syms_;
        detail::HeadCacheDomain hc_;
        detail::IncrCapture     incr_;
        detail::Timing          timing_;
    };
} // namespace cg::graph
