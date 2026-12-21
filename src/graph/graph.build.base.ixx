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
import cg.db.schema;
import cg.db.schema.side;
import cg.db.store;
import cg.db.query.stats;
import cg.clang.compile_db.model;
import cg.extract.model;
import cg.extract.visitor.common;
import cg.analysis.model;
import cg.analysis.collect.common;
import cg.graph.traverse.include;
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
         * @brief 本运行必然退役与盘缺的计划清单（计划层算好，对账与提交段
         *        共用同一份清单）。
         *
         * @internal retired_fingerprints 与 retired_failures 按（文件编号，命令
         *           摘要）排序去重：指纹结算时逐条删指纹、整条目撤票并删失败
         *           记录；对账时直接把 retired_fingerprints 当作必然撤票条目
         *           清单。missing_main_fids 是既有主文件里盘上缺失的编号，提交
         *           段整文件撤票与对账共用。
         */
        struct PlannedRetirements
        {
            std::vector<std::pair<cg::db::FileId, std::string>>
                retired_fingerprints;
            std::vector<std::pair<cg::db::FileId, std::string>>
                                               retired_failures;
            std::unordered_set<cg::db::FileId> missing_main_fids;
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
            bool main_entries_retired = false;
            /** @brief 计划层算好的退役指纹、退役失败记录与盘缺主文件清单。 */
            const PlannedRetirements&           retirements;
            const cg::util::StringSet&          main_paths;
            std::unordered_set<cg::db::FileId>& ok_entries;
            std::unordered_set<cg::db::FileId>& failed_entries;
            std::unordered_set<cg::db::FileId>& all_failed_fids;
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

        /** @brief 幸存者判定的产物：四类条目存活面。 */
        struct SurvivorSets
        {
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

        /** @brief 提交段的消费视图族：批
         * TU、统一视图、选票集、重写面与对账结果。 */
        struct BatchViews
        {
            std::vector<RunTu>      batch;
            std::vector<TuView>     tu_views;
            std::vector<EntryVotes> entry_votes;
            /** @brief 归零仲裁候选：本批全部撤票动作触及的符号。 */
            std::unordered_set<cg::db::SymId>  retracted_votes;
            std::unordered_set<cg::db::FileId> rewrite;
            /**
             * @brief 从确死集经三锚收集的待删符号行编号。
             *
             * @internal 在提交前新鲜度复核之后按最终解析结果对账产出；提交
             *           段显式删行，外键级联清边/线索/站点/子成员。
             */
            std::vector<cg::db::SymId> dead_symbol_rows;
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
         *           重复观察时只写一行——occurrences 求和，confidence
         *           首写胜出，attrs 按 cg::db::merge_edge_attrs 合并（调用边
         *           只并入两个来源位，其余位首写胜出；与 upsert_edge 的
         *           "首插带列、冲突累加并同样合并属性位"逐行等价）。解析
         *           仍逐发射执行，sum.unresolved / syms_.unknown_names_
         *           的计数语义不变。参考语料实测 1,869,137 次边发射收敛为
         *           260,734 个唯一站点。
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
             * libstdc++ 在实例化下方的 unordered_map 时就检查哈希器能否抛出。
             * Clang 此时还没有解析完外层类的条件 noexcept，所以这里直接按
             * 编译器选择声明，策略与 cg::util::is_gcc 一致。
             */
            struct KeyHash
            {
                [[nodiscard]]
                auto operator()(const Key& k) const
#if !defined(__GNUC__) || defined(__clang__)
                    noexcept
#endif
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
             *        可写侧收尾，两分支共用）：首喂建槽（confidence
             *        首写胜出），后续按 cg::db::merge_edge_attrs 合并 attrs
             *        并按 accumulate 决定是否累加 occurrences——与 Row
             *        语义逐字段同构。
             */
            void feed(
                cg::db::SymId    s,
                cg::db::SymId    d,
                cg::db::EdgeType ty,
                cg::db::FileId   sf,
                int              ln,
                std::uint32_t    attrs,
                double           conf,
                std::int64_t     occ,
                bool             accumulate = true)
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
                    Row& row = slots[it->second];
                    row.attrs = cg::db::merge_edge_attrs(ty, row.attrs, attrs);
                    if (accumulate)
                    {
                        row.occurrences += occ;
                    }
                }
            }

            /**
             * @brief 幂等单次喂入：仅在站点槽尚不存在时建槽（occurrences 固定
             *        为 1），已存在时不累加，使模板依赖调用边在全量与增量定点
             *        同步下的 occurrences 保持逐行等价。
             */
            void feed_once(
                cg::db::SymId    s,
                cg::db::SymId    d,
                cg::db::EdgeType ty,
                cg::db::FileId   sf,
                int              ln,
                std::uint32_t    attrs,
                double           conf)
            {
                feed(s, d, ty, sf, ln, attrs, conf, 1, false);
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
            int                            site_col = 0;
            std::uint32_t                  attrs = 0;
            std::int64_t                   emissions = 1; // 解析失败的计数口径
            std::int64_t                   occurrences = 1; // 站点行的计数口径
        };

        /** @brief 阶段 B 模板实例证据刷新与增量定点同步的共享视图。 */
        using TemplateEvidenceSync = detail::TemplateEvidenceSync;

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

        /**
         * @brief 观察者增量合并的站点放行判定：重写集/新文件之外，计数
         *        增量合并选中的目标文件也放行。
         */
        [[nodiscard]]
        bool site_writable_(
            const BatchViews& views,
            const FileIdCtx&  reg,
            cg::db::FileId    f) const
        {
            return views.rewrite.contains(f) || reg.new_files.contains(f)
                   || hc_.bump_feed_.contains(f);
        }

        /**
         * @brief 判断文件是否在本批经历整文件清除重写或首次新建（排除仅做计数
         *        合并的头文件），用于模板依赖调用的重写与定点同步分界。
         */
        [[nodiscard]]
        bool site_rebuilt_(
            const BatchViews& views,
            const FileIdCtx&  reg,
            cg::db::FileId    f) const
        {
            return views.rewrite.contains(f) || reg.new_files.contains(f);
        }

        /**
         * @brief 符号编号当下是否存活（本批发射白名单与库内主键点查之并）。
         */
        [[nodiscard]]
        bool symbol_alive_(
            const std::unordered_set<cg::db::SymId>& known,
            cg::db::SymId                            id) const
        {
            return known.contains(id) || store_.symbol_exists(id);
        }

        /**
         * @brief 清理模板依赖调用站点上失去全部条目支撑的旧调用边（仅当同行
         *        其他列也无支撑时才调用删边；若同行存在普通非依赖调用来源位，
         *        底层只清模板证据位而不删除整行）。
         */
        void prune_stale_template_edges_(
            const cg::db::TemplateCallSite& site,
            std::span<const cg::db::SymId>  before,
            std::span<const cg::db::SymId>  after)
        {
            for (const cg::db::SymId old_dst : before)
            {
                if (!std::ranges::binary_search(after, old_dst)
                    && !store_.template_evidence_line_has_target(
                        site.src_id,
                        site.site_file_id,
                        site.site_line,
                        old_dst))
                {
                    store_.erase_exact_call_edge(
                        site.src_id,
                        old_dst,
                        site.site_file_id,
                        site.site_line);
                }
            }
        }

        /**
         * @brief 按唯一键解析当前存活的符号编号（先查批内键表，再查符号账本并
         *        确认行仍存活）。
         */
        [[nodiscard]]
        auto resolve_alive_sym_id_(
            std::string_view                              key,
            const cg::util::StringViewMap<cg::db::SymId>& key_id) const
            -> std::optional<cg::db::SymId>
        {
            std::optional<cg::db::SymId> id;
            if (const auto it = key_id.find(key); it != key_id.end())
            {
                id = it->second;
            }
            else
            {
                id = syms_.sym_index_.by_key(std::string{key});
            }
            if (id.has_value() && store_.symbol_exists(*id))
            {
                return id;
            }
            return std::nullopt;
        }

        /**
         * @brief 构建单个成功条目的定义文件域集合（供孪生过滤使用）。
         */
        [[nodiscard]]
        auto build_tu_def_scope_(
            std::size_t       t,
            const BatchViews& views,
            FileIdCtx&        reg,
            CommitState&      st) -> std::unordered_set<cg::db::FileId>
        {
            std::unordered_set<cg::db::FileId> out;
            if (fb_.fb_active_)
            {
                for (const std::uint32_t pid : fb_.fb_ledger_[t].def_paths)
                {
                    out.insert(file_id_of_(reg, st, *fb_.fb_path_list_[pid]));
                }
            }
            else
            {
                for (const cg::extract::SymbolRec& s :
                     views.batch[t].ex.symbols)
                {
                    out.insert(file_id_of_(reg, st, s.file));
                }
            }
            return out;
        }

        /** @brief 对有序值向量原地排序并去重。 */
        static void sort_unique_(auto& vec)
        {
            std::ranges::sort(vec);
            vec.erase(std::unique(vec.begin(), vec.end()), vec.end());
        }

        /**
         * @brief 本批需要清证据的陈旧文件集：退役清单里盘缺的主文件加上
         *        本批没有重新发射的全败文件，排序去重后返回。
         *
         * @internal 模板实例证据与回调形参证据共用同一"失败条目/盘缺主
         *           文件需要清证据"策略，收敛到这一份。
         */
        [[nodiscard]]
        auto stale_evidence_files_(
            const CommitState&                        st,
            const std::unordered_set<cg::db::FileId>& emitted_fids)
            -> std::vector<cg::db::FileId>
        {
            std::vector<cg::db::FileId> stale(
                st.retirements.missing_main_fids.begin(),
                st.retirements.missing_main_fids.end());
            for (const cg::db::FileId fid : st.all_failed_fids)
            {
                if (!emitted_fids.contains(fid))
                {
                    stale.push_back(fid);
                }
            }
            sort_unique_(stale);
            return stale;
        }

        /** @brief 单批模板实例证据刷库的内存装配结果。 */
        struct TemplateEvidenceBatch
        {
            struct EntryWrites
            {
                cg::db::FileId                                 fid = 0;
                std::string_view                               digest;
                std::vector<cg::db::TemplateCallEvidenceWrite> evs;
                std::vector<cg::db::TemplateSeenInstWrite>     seens;
                std::vector<cg::db::TemplateInstCallWrite>     inst_calls;
            };

            std::vector<EntryWrites>          entries;
            TemplateEvidenceSync::SiteSet     affected_set;
            std::unordered_set<cg::db::SymId> seen_srcs;
            TemplateEvidenceSync::FallbackMap cascaded_fallbacks;
            TemplateEvidenceSync::VirtMap     cascaded_virt_receivers;

            /** @brief 批量并入某条目或某文件的旧证据站点与已见主模板编号。 */
            void absorb_old(
                const std::vector<cg::db::TemplateCallSite>& sites,
                const std::vector<cg::db::SymId>&            srcs)
            {
                affected_set.insert(sites.begin(), sites.end());
                seen_srcs.insert(srcs.begin(), srcs.end());
            }
        };

        /**
         * @brief 装配本批模板实例证据写入载荷，并收集受影响站点与已见主模板。
         */
        [[nodiscard]]
        auto prepare_template_evidence_(
            CommitState& st,
            BatchViews&  views,
            PhaseAOut&   phase_a,
            FileIdCtx&   reg,
            LeaseBeat&   beat) -> TemplateEvidenceBatch
        {
            auto&                 sync = tpl_ev_sync_;
            TemplateEvidenceBatch out;
            out.cascaded_fallbacks = std::move(sync.pre_cascade_fallbacks);
            out.cascaded_virt_receivers =
                std::move(sync.pre_cascade_virt_receivers);
            sync.clear();
            sync.dirty_dispatch_files.clear();
            const bool        fb = fb_.fb_active_;
            const std::size_t tu_count =
                fb ? fb_.fb_ledger_.size() : views.batch.size();
            sync.entry_targets.resize(tu_count);
            out.entries.resize(tu_count);

            std::unordered_set<cg::db::FileId> emitted_fids;
            for (const auto& [file, keys] : phase_a.fresh_keys)
            {
                if (!keys.empty())
                {
                    emitted_fids.insert(file);
                }
            }

            for (std::size_t t = 0; t < tu_count; ++t)
            {
                lease_beat_(beat);
                auto&                            ew = out.entries[t];
                const cg::clang::CompileCommand* cmd =
                    fb ? fb_.fb_ledger_[t].cmd : views.batch[t].cmd;
                ew.fid = file_id_of_(reg, st, cmd->file);
                ew.digest = fb ? std::string_view{fb_.fb_ledger_[t].digest}
                               : std::string_view{views.batch[t].digest};
                emitted_fids.insert(ew.fid);

                const auto& evs = fb ? fb_.fb_ledger_[t].inst_evidence
                                     : views.batch[t].ex.inst_evidence;
                const auto& seens = fb ? fb_.fb_ledger_[t].inst_seen
                                       : views.batch[t].ex.inst_seen;
                const auto& call_sites = fb ? fb_.fb_ledger_[t].inst_call_sites
                                            : views.batch[t].ex.inst_call_sites;

                std::optional<std::unordered_set<cg::db::FileId>> tu_scope;
                for (const cg::extract::InstCallEvidence& ev : evs)
                {
                    const auto src_id =
                        resolve_alive_sym_id_(ev.src_key, phase_a.key_id);
                    if (!src_id.has_value())
                    {
                        continue;
                    }
                    const cg::db::TemplateCallSite site{
                        .src_id = *src_id,
                        .site_file_id = file_id_of_(reg, st, ev.site_file),
                        .site_line = ev.site_line,
                        .site_col = ev.site_col};
                    const std::unordered_set<cg::db::FileId>* scope_ptr =
                        nullptr;
                    if (syms_.sym_index_.name_spans_files(ev.dst_meta.name))
                    {
                        if (!tu_scope.has_value())
                        {
                            tu_scope = build_tu_def_scope_(t, views, reg, st);
                        }
                        scope_ptr = &*tu_scope;
                    }
                    const auto hit = syms_.sym_index_.resolve(
                        ev.dst_meta,
                        cg::extract::EdgeKind::Calls,
                        scope_ptr);
                    if (!hit.id.has_value() || !store_.symbol_exists(*hit.id))
                    {
                        continue;
                    }
                    ew.evs.push_back(
                        {.src_id = *src_id,
                         .site_file_id = site.site_file_id,
                         .site_line = ev.site_line,
                         .site_col = ev.site_col,
                         .dst_id = *hit.id,
                         .inst_display = ev.inst_display,
                         .inst_usr = ev.inst_usr,
                         .callee_text = ev.callee_text,
                         .unresolved_reason =
                             cg::extract::name_of(ev.unresolved_reason),
                         .is_virtual = ev.is_virtual,
                         .static_receiver_key = ev.static_receiver_key});
                    if (!ev.is_virtual)
                    {
                        sync.entry_targets[t][site].push_back(*hit.id);
                    }
                    out.affected_set.insert(site);
                }
                for (auto& [_, dsts] : sync.entry_targets[t])
                {
                    sort_unique_(dsts);
                }
                for (const cg::extract::InstSeenRec& seen : seens)
                {
                    if (const auto sid = resolve_alive_sym_id_(
                            seen.primary_key,
                            phase_a.key_id))
                    {
                        ew.seens.push_back(
                            {.src_id = *sid,
                             .inst_display = seen.inst_display,
                             .inst_usr = seen.inst_usr,
                             .truncated = seen.truncated});
                        out.seen_srcs.insert(*sid);
                    }
                }
                for (const cg::extract::InstCallSiteRec& cs : call_sites)
                {
                    const auto caller_id =
                        resolve_alive_sym_id_(cs.caller_key, phase_a.key_id);
                    const auto callee_id =
                        resolve_alive_sym_id_(cs.primary_key, phase_a.key_id);
                    if (caller_id.has_value() && callee_id.has_value())
                    {
                        ew.inst_calls.push_back(
                            {.caller_id = *caller_id,
                             .callee_id = *callee_id,
                             .site_file_id = file_id_of_(reg, st, cs.site_file),
                             .site_line = cs.site_line,
                             .site_col = cs.site_col,
                             .inst_display = cs.inst_display,
                             .inst_usr = cs.inst_usr});
                    }
                }
            }

            sync.erase_files = stale_evidence_files_(st, emitted_fids);
            auto& erase_files = sync.erase_files;

            for (const auto& [site, _] : out.cascaded_fallbacks)
            {
                out.affected_set.insert(site);
            }
            for (const auto& ew : out.entries)
            {
                out.absorb_old(
                    store_.template_evidence_sites_of_entry(ew.fid, ew.digest),
                    store_.template_seen_srcs_of_entry(ew.fid, ew.digest));
            }
            for (const auto& [fid, digest] :
                 st.retirements.retired_fingerprints)
            {
                out.absorb_old(
                    store_.template_evidence_sites_of_entry(fid, digest),
                    store_.template_seen_srcs_of_entry(fid, digest));
            }
            for (const cg::db::FileId fid : erase_files)
            {
                out.absorb_old(
                    store_.template_evidence_sites_of_file(fid),
                    store_.template_seen_srcs_of_file(fid));
            }
            sync.seen_affected_srcs.assign(
                out.seen_srcs.begin(),
                out.seen_srcs.end());
            return out;
        }

        /**
         * @brief 快照非重写站点旧态、刷新模板证据表、重算重写文件虚调用点并
         *        批量加载全项目目标视图。
         */
        void commit_template_evidence_(
            CommitState&          st,
            BatchViews&           views,
            PhaseAOut&            phase_a,
            FileIdCtx&            reg,
            LeaseBeat&            beat,
            TemplateEvidenceBatch batch)
        {
            auto& sync = tpl_ev_sync_;
            auto& non_writable = sync.affected_non_writable;
            for (const cg::db::TemplateCallSite& s : batch.affected_set)
            {
                if (!site_rebuilt_(views, reg, s.site_file_id))
                {
                    non_writable.push_back(s);
                }
            }
            std::ranges::sort(non_writable);
            sync.before_targets =
                store_.template_evidence_targets_of_sites(non_writable);
            sync.before_virt_receivers =
                store_.template_virtual_receivers_of_sites(non_writable);
            sync.before_present =
                store_.template_evidence_present_sites(non_writable);
            sync.before_fallbacks =
                store_.template_evidence_fallbacks_of_sites(non_writable);
            for (auto& [site, fb] : batch.cascaded_fallbacks)
            {
                if (!site_rebuilt_(views, reg, site.site_file_id))
                {
                    sync.before_present.insert(site);
                    if (!fb.callee_text.empty())
                    {
                        sync.before_fallbacks.try_emplace(site, std::move(fb));
                    }
                }
            }
            for (const auto& [site, virt] : batch.cascaded_virt_receivers)
            {
                if (!site_rebuilt_(views, reg, site.site_file_id))
                {
                    cg::db::merge_virtual_target_receivers(
                        sync.before_virt_receivers[site],
                        virt);
                }
            }

            for (const auto& [fid, digest] :
                 st.retirements.retired_fingerprints)
            {
                store_.erase_template_evidence_of_entry(fid, digest);
            }
            for (const cg::db::FileId fid : sync.erase_files)
            {
                store_.erase_template_evidence_of_file(fid);
            }
            for (const auto& ew : batch.entries)
            {
                lease_beat_(beat);
                store_.replace_template_evidence_of_entry(
                    ew.fid,
                    ew.digest,
                    ew.evs,
                    ew.seens,
                    ew.inst_calls);
            }

            sync.global_virt_receivers =
                store_.template_virtual_receivers_of_sites(non_writable);

            const bool fb = fb_.fb_active_;
            for (std::size_t t = 0; t < batch.entries.size(); ++t)
            {
                const auto& ucalls = fb ? fb_.fb_ledger_[t].unresolved_calls
                                        : views.batch[t].ex.unresolved_calls;
                for (const cg::extract::UnresolvedCallRec& u : ucalls)
                {
                    if (const auto sid =
                            resolve_alive_sym_id_(u.src_key, phase_a.key_id))
                    {
                        batch.affected_set.insert(
                            {.src_id = *sid,
                             .site_file_id = file_id_of_(reg, st, u.site_file),
                             .site_line = u.site_line,
                             .site_col = u.site_col});
                    }
                }
            }
            std::vector<cg::db::TemplateCallSite> query_list(
                batch.affected_set.begin(),
                batch.affected_set.end());
            sync.global_targets =
                store_.template_evidence_targets_of_sites(query_list);
            sync.global_present =
                store_.template_evidence_present_sites(query_list);
        }

        /**
         * @brief 刷新模板实例调用证据表并装配三路连边与定点同步视图。
         *
         * @internal 前半段在内存中解析本批证据并与旧证据站点求并，后半段在改
         *           写库前快照非重写站点的旧态，再刷库、重算虚调用点并加载全
         *           项目目标视图。
         */
        void refresh_template_evidence_(
            CommitState& st,
            BatchViews&  views,
            PhaseAOut&   phase_a,
            FileIdCtx&   reg,
            LeaseBeat&   beat)
        {
            commit_template_evidence_(
                st,
                views,
                phase_a,
                reg,
                beat,
                prepare_template_evidence_(st, views, phase_a, reg, beat));
        }

        /** @brief 从目标映射中按站点取只读符号切片（缺失返回空切片）。 */
        [[nodiscard]]
        static auto targets_span_(
            const TemplateEvidenceSync::TargetMap& map,
            const cg::db::TemplateCallSite&        site)
            -> std::span<const cg::db::SymId>
        {
            const auto it = map.find(site);
            return it != map.end() ? std::span<const cg::db::SymId>{it->second}
                                   : std::span<const cg::db::SymId>{};
        }

        /** @brief 从虚目标映射中按站点取只读目标接收者表（缺失返回空表）。 */
        [[nodiscard]]
        static auto virt_receivers_of_(
            const TemplateEvidenceSync::VirtMap& map,
            const cg::db::TemplateCallSite&      site)
            -> const cg::db::VirtualTargetReceivers&
        {
            static const cg::db::VirtualTargetReceivers empty;
            const auto                                  it = map.find(site);
            return it != map.end() ? it->second : empty;
        }

        /**
         * @brief 按非重写模板站点刷新前后的虚调用证据映射同步各虚调用点行：
         *        失去全部实例支撑的目标虚方法按 callee_key 精确删行，存活虚方
         *        法静态接收者集合变化时直接用持久化真实接收者键列表重算。
         *
         * @return 任一目标虚方法或其静态接收者集合发生变化、需要重跑所在文件
         *         派发分析时返回 true。
         */
        [[nodiscard]]
        auto sync_virtual_call_site_(
            const cg::db::TemplateCallSite&       site,
            const cg::db::VirtualTargetReceivers& before_virt,
            const cg::db::VirtualTargetReceivers& after_virt) -> bool
        {
            if (before_virt == after_virt)
            {
                return false;
            }
            for (const auto& [callee_key, _] : before_virt)
            {
                if (!after_virt.contains(callee_key))
                {
                    store_.erase_virtual_call_site(site, callee_key);
                }
            }
            for (const auto& [callee_key, after_keys] : after_virt)
            {
                const auto bit = before_virt.find(callee_key);
                if (bit != before_virt.end() && bit->second != after_keys)
                {
                    store_.refresh_virtual_call_site_static_types(
                        site,
                        callee_key,
                        after_keys);
                }
            }
            return true;
        }

        /** @brief 按主模板是否已有已走过函数体的实例决定依赖调用的未解析原因。
         */
        [[nodiscard]]
        auto dependent_unresolved_reason_(cg::db::SymId src_id)
            -> std::string_view
        {
            return cg::extract::name_of(
                store_.template_has_walked_instance(src_id)
                    ? cg::extract::UnresolvedCallReason::TargetNotIndexed
                    : cg::extract::UnresolvedCallReason::
                          DependentUninstantiated);
        }

        /** @brief 证据归零时按快照元信息为模板站点补回未解析调用行。 */
        void restore_unresolved_call_if_known_(
            const cg::db::TemplateCallSite&          site,
            const TemplateEvidenceSync::FallbackMap& fallbacks,
            IndexSummary&                            sum)
        {
            const auto fit = fallbacks.find(site);
            if (fit == fallbacks.end() || fit->second.callee_text.empty())
            {
                return;
            }
            const std::string_view raw = fit->second.reason;
            const bool dep = raw.empty()
                             || raw
                                    == cg::extract::name_of(
                                        cg::extract::UnresolvedCallReason::
                                            DependentUninstantiated);
            const std::string_view reason =
                dep ? dependent_unresolved_reason_(site.src_id) : raw;
            store_.upsert_unresolved_call(
                {.src_id = site.src_id,
                 .site_file_id = site.site_file_id,
                 .site_line = site.site_line,
                 .site_col = site.site_col,
                 .callee_text = fit->second.callee_text,
                 .reason = reason,
                 .is_dependent = dep});
            ++sum.unresolved_calls;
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
        TemplateEvidenceSync    tpl_ev_sync_;
    };
} // namespace cg::graph
