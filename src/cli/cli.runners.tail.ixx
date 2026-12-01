/**
 * @module cg.cli.runners.tail
 *
 * @brief 共享索引主干尾部 run_index_tail：命令消费、解析池驱动、汇总与收尾。
 */
export module cg.cli.runners.tail;

import std;
import cg.util;
import cg.util.cstd;
import cg.db.store;
import cg.db.schema;
import cg.db.query.stats;
import cg.clang.compile_db.model;
import cg.clang.pch.model;
import cg.graph.build;
import cg.cli.parse.model;
import cg.cli.render.stats;
import cg.cli.runners.engine;

namespace
{
    /**
     * @brief 让 std::format 一族在本单元的第一次实例化落在这段常量的初始化上。
     *
     * @internal clang 23.1.5 配 libc++ 时，本单元去掉这段常量，前端就在实例化
     *           std::format 一族的格式串检查模板（basic_format_string 的构造函
     *           数与 __handles_）时访问违例，重编五次结果相同。崩的位置是
     *           std::format 一族的一次普通调用（std::format 或 std::println），
     *           各单元的实参形态互不相同（单个 const char*、std::string、整数的
     *           引用等），有的在 lambda 里。
     *
     *           同项目里另有 15 个单元同样导入 std、同样直接或间接导入 sqlpp23
     *           的模块，不带这段常量能编过。与是否向 std::cerr 打印无关（不打印
     *           的单元也崩），与本单元全局模块片段里有没有标准库头文本也无关
     *           （带 `<cstdio>` 的单元也崩）。哪些单元会触发，规律没有查清，这
     *           里只记实测到的事实。
     *
     *           这段常量抢在一切使用之前，把 std::format 一族在本单元的第一次实
     *           例化固定成一次最简单的直接使用。在这套工具链上，别的单元若出现
     *           同类崩溃（调用栈里有 basic_format_string 与 __handles_），按同
     *           样的写法加一段；升级 clang 之后可以逐个单元去掉试编，不崩就删。
     */
    [[maybe_unused]]
    inline const std::string FORMAT_WARMUP_TEXT =
        std::format("{} {} {} {} {}", "a", std::string("b"), 1, 2.5, 'c');
} // namespace

export namespace cg::cli
{

    namespace detail
    {

        /**
         * @brief 编译数据库里有条目带自动探测标记时，把摘要的系统包含
         *        来源标成 auto-detected。
         *
         * @internal 外来 cl cdb 的 vcvars 重建失败时如实标注来源；自包含
         *           cdb 与无 cl 条目的工程保持空（零变化门禁）。
         */
        template <typename Summary>
        auto note_system_includes(
            const std::vector<cg::clang::CompileCommand>& commands,
            Summary&                                      summary) -> void
        {
            if (std::ranges::any_of(
                    commands,
                    [](const cg::clang::CompileCommand& c)
                    { return c.system_includes_auto; }))
            {
                summary.system_includes = "auto-detected";
            }
        }

        /**
         * @brief 干跑的计划段：只在已有库上算出逐条目的新鲜度计划，合并
         *        预编译头计划数后给出计划摘要。
         *
         * @internal 真干跑短路：任何引擎调用、驱动器解析与 PCH-BMI 规划
         *           之前返回——不加载 libclang、不跑模块自建扫描、不建影子
         *           PCH（实测这些在大仓上要几十分钟）。计划 = 已有库的逐
         *           条目新鲜度判定（打开只读，绝不写）；库不存在或打不开
         *           （schema 不匹配等——真跑路径自会重建/报错）时用内存
         *           替身，全部 TU 报为新工作。毫秒级，无引擎环境也能出
         *           计划。
         */
        class DryRunPlan
        {
        public:
            /** @brief 已有的库；不存在或打不开时为空，计划改用内存替身。 */
            std::optional<cg::db::GraphStore> existing;
            cg::graph::IndexOptions           opt;
            /** @brief 计划摘要。 */
            cg::graph::IndexSummary sum;

            /**
             * @brief 算出计划摘要：在已有库或内存替身上跑只读规划，再合并
             *        系统包含来源标注与预编译头计划数。
             *
             * @param pch 预编译头规划结果；为空指针时不合并。
             */
            DryRunPlan(
                const Invocation&                             inv,
                std::vector<std::string>                      roots,
                const std::string&                            db_file,
                const std::vector<cg::clang::CompileCommand>& commands,
                const cg::clang::PchPlanResult*               pch);

            /** @brief 按调用面把计划摘要输出成 JSON 或文本。 */
            void emit(const Invocation& inv) const;
        };

        DryRunPlan::DryRunPlan(
            const Invocation&                             inv,
            std::vector<std::string>                      roots,
            const std::string&                            db_file,
            const std::vector<cg::clang::CompileCommand>& commands,
            const cg::clang::PchPlanResult*               pch)
        {
            if (inv.db_path != ":memory:" && fs::exists(fs::path{inv.db_path}))
            {
                try
                {
                    existing.emplace(inv.db_path);
                }
                catch (const std::exception&)
                {
                    existing.reset();
                }
            }
            opt.roots = std::move(roots);
            opt.progress = inv.verbose;
            opt.compile_db_path = db_file;
            opt.db_path = inv.db_path;
            opt.dry_run = true;
            opt.force = inv.force || inv.full;
            if (existing.has_value())
            {
                cg::graph::Indexer planner{*existing, std::move(opt)};
                sum = planner.run(commands);
            }
            else
            {
                cg::db::GraphStore blank{":memory:"};
                cg::graph::Indexer planner{blank, std::move(opt)};
                sum = planner.run(commands);
            }
            note_system_includes(commands, sum);
            if (pch != nullptr)
            {
                sum.pch_built = static_cast<std::int64_t>(pch->built);
                sum.pch_reused = static_cast<std::int64_t>(pch->reused);
                sum.pch_fallbacks =
                    static_cast<std::int64_t>(pch->text_fallback);
                sum.pch_replay_degraded =
                    static_cast<std::int64_t>(pch->replay_degraded);
                sum.pch_unusable = std::max(
                    sum.pch_unusable,
                    static_cast<std::int64_t>(pch->unusable));
                sum.pch_notes = pch->tu_notes;
            }
        }

        void DryRunPlan::emit(const Invocation& inv) const
        {
            if (inv.json)
            {
                std::println("{}", render::index_json(sum));
            }
            else
            {
                std::print("{}", render::index_text(sum, inv.db_path));
            }
        }

        /**
         * @brief 启动接管租约（写命令主动偷取；租约仲裁协议）：`ccg index`
         *        与 `ccg msbuild` 这类重型权威写者一开写库就把 update_claim
         *        单例行改写为自己，持有到收尾。
         *
         * @internal 开写库之后立刻把 update_claim 单例行无条件改写为自己
         *           （db 层 steal_update——与既有"过期可偷"同款写，只是触发
         *           方变为主动）。常驻增量持有者在下一个心跳点（批间
         *           peek / 批内事务心跳 / 批后出队）优雅让位，多写者并存
         *           （真库第一杀手 BUSY 与删-插穿插 FOREIGN KEY 的共同温床）
         *           从此按设计消解。RAII 守卫兜底异常路径的释放；租约足够
         *           盖过整场运行（自适应公式），持有期间钩子事件只入队不
         *           派生——队列由索引尾的收尾清队循环就地消化。
         *           内存库（测试替身）不参与协调：四个阶段都不调用，成员
         *           保持默认值。
         */
        class ClaimTakeover
        {
        public:
            /** @brief 声明守卫：偷取完成后武装，析构时释放自己的声明行。 */
            std::optional<cg::db::UpdateClaimGuard> takeover_guard;
            /** @brief run-start/run-finish 审计对，接管完成后记账。 */
            std::optional<RunAuditGuard> run_audit;
            /** @brief 写入声明行的持有者记号。 */
            std::string takeover_holder;
            /** @brief 接管租约时长（毫秒）。 */
            std::int64_t takeover_lease_ms = 0;

            /**
             * @brief 定出租约时长（库旋钮的自适应公式，测试变量可覆盖）；
             *        --no-wait 下遇到活声明即拒绝；取持有者记号。
             */
            void size_lease(cg::db::GraphStore& store, const Invocation& inv);

            /** @brief 短探测加封顶退避地偷取声明。 */
            void steal(cg::db::GraphStore& store, const Invocation& inv);

            /** @brief 偷取完成后武装声明守卫并记 run-start 审计。 */
            void arm(cg::db::GraphStore& store, const Invocation& inv);

            /** @brief 只在顶替了当时仍活的声明时出注记。 */
            void note_displaced() const;

        private:
            /** @brief 库 meta 记的提交段实测耗时（毫秒），无记录为 0。 */
            std::int64_t recorded_commit_ms = 0;
            /**
             * @brief 被改写前的声明行（持有者，租约到期）；此前无声明时
             *        为空。
             */
            std::optional<std::pair<std::string, std::int64_t>> displaced;

            /** @brief 读库级旋钮（meta 键），解析不出时取兜底值。 */
            [[nodiscard]]
            static auto knob(
                cg::db::GraphStore& store,
                const char*         key,
                std::int64_t        fallback) -> std::int64_t;

            /** @brief 错误是否为"数据库被锁"（并发写者持有写锁）。 */
            [[nodiscard]]
            static auto busy_error(const std::exception& e) -> bool;
        };

        auto ClaimTakeover::knob(
            cg::db::GraphStore& store,
            const char*         key,
            std::int64_t        fallback) -> std::int64_t
        {
            return cg::util::parse_bounded(store.meta(key), fallback);
        }

        auto ClaimTakeover::busy_error(const std::exception& e) -> bool
        {
            const std::string_view msg = e.what();
            return msg.find("database is locked") != std::string_view::npos;
        }

        auto ClaimTakeover::size_lease(
            cg::db::GraphStore& store,
            const Invocation&   inv) -> void
        {
            takeover_lease_ms =
                knob(store, "update_lease_ms", cg::db::default_update_lease_ms);
            recorded_commit_ms = knob(store, "index_commit_ms", 0);
            takeover_lease_ms = std::max(
                takeover_lease_ms,
                2
                    * (recorded_commit_ms > 0
                           ? recorded_commit_ms
                           : cg::db::default_update_lease_ms));
            // 测试注入（生产零开销：无变量即原值）：把接管租约压到秒级，
            // 配 CCG_TEST_PARSE_HOLD_MS 复现"解析段远超租约时长"的现场
            // （真库实测事故的病根形态）。
            takeover_lease_ms = cg::util::parse_bounded(
                cg::util::cstd::get_env("CCG_TEST_TAKEOVER_LEASE_MS"),
                takeover_lease_ms);
            // --no-wait 保留快速失败语义：用户明确要求不打扰活持有者时，
            // 宁可失败也不偷（默认路径照偷不误）。
            if (inv.no_wait && store.claim_snapshot().live)
            {
                throw std::runtime_error(
                    "the database is held by a live update session (--no-wait) "
                    "- re-run later, or `ccg update --drain` to converge the "
                    "queue first");
            }
            takeover_holder = cg::db::update_claim_token();
        }

        auto ClaimTakeover::steal(
            cg::db::GraphStore& store,
            const Invocation&   inv) -> void
        {
            // 短探测 + 封顶退避（与提交段既有排队形态同款）：偷取事务的
            // BEGIN IMMEDIATE 会撞上对方在飞批的写锁，busy 耗尽按一次落败
            // 退避重试，--wait 上界内诚实失败。
            store.set_busy_timeout_ms(cg::db::default_coord_probe_busy_ms);
            const auto wait_started = std::chrono::steady_clock::now();
            const auto wait_deadline =
                wait_started + std::chrono::milliseconds{inv.wait_limit_ms};
            const std::chrono::milliseconds backoff_steps[] = {
                std::chrono::milliseconds{1000},
                std::chrono::milliseconds{2000},
                std::chrono::milliseconds{5000},
                std::chrono::milliseconds{10000}};
            std::size_t backoff_i = 0;
            for (;;)
            {
                try
                {
                    displaced = store.steal_update(
                        takeover_lease_ms,
                        takeover_holder,
                        std::format(
                            R"({{"takeoverLeaseMs":{},"commitMsBase":{}}})",
                            takeover_lease_ms,
                            recorded_commit_ms));
                    break;
                }
                catch (const std::exception& e)
                {
                    if (!busy_error(e))
                    {
                        throw;
                    }
                }
                cg::db::ClaimSnapshot snap;
                try
                {
                    snap = store.claim_snapshot();
                }
                catch (const std::exception&)
                {
                    // 快照只是诊断：读不到就报一行骨架继续等。
                }
                std::println(
                    std::cerr,
                    "ccg index: waiting to take over the update claim "
                    "(pid {}, queue {} file{})",
                    snap.pid,
                    snap.pending.size(),
                    snap.pending.size() == 1 ? "" : "s");
                if (std::chrono::steady_clock::now() >= wait_deadline)
                {
                    throw std::runtime_error(
                        std::format(
                            "still waiting to take over the update claim "
                            "after {} ms (--wait limit) - the concurrent "
                            "writer holds the lock; re-run later",
                            inv.wait_limit_ms));
                }
                std::this_thread::sleep_for(
                    backoff_steps[std::min(backoff_i, std::size_t{3})]);
                if (backoff_i < 3)
                {
                    ++backoff_i;
                }
            }
            store.set_busy_timeout_ms(cg::db::default_busy_timeout_ms);
        }

        auto ClaimTakeover::arm(
            cg::db::GraphStore& store,
            const Invocation&   inv) -> void
        {
            takeover_guard.emplace(store, takeover_holder);
            // run-start 放在接管完成之后记：持有者在飞批持有写锁时，
            // 任何同步审计写（30s 默认 busy）都会先把锁熬穿——偷取的
            // 探测退避循环（"waiting to take over"）就再也不会经历
            // 等待（e2e 实测）。ts 口径因此是"接管完成时刻"，等待
            // 接管的耗时不计入 durationMs；argv 摘要取位置参数（守卫
            // 内部拼接并按 UTF-8 码点边界截断）。
            run_audit.emplace(
                store,
                takeover_holder,
                inv.cmd == Invocation::Cmd::Msbuild ? "msbuild" : "index",
                inv.db_path,
                inv.positional);
        }

        auto ClaimTakeover::note_displaced() const -> void
        {
            // 只在顶替了"当时仍活"的声明时出注记（过期/空行的接管是普通
            // 自愈，不值得打扰）。
            const std::int64_t now_ms = cg::util::cstd::epoch_ms();
            if (displaced.has_value() && displaced->second > now_ms)
            {
                std::println(
                    std::cerr,
                    "ccg: note: took over the update lease from '{}' "
                    "- its holder yields at the next heartbeat",
                    displaced->first);
            }
        }

        /**
         * @brief 读出文件内容算 sha256 哈希（十六进制文本）；文件缺失或
         *        不可读时交回空串。
         *
         * @internal 出队判定的内容哈希单点，`ccg index` 收尾的追轮与
         *           `ccg update` 的持有者循环共用：批前给被跟踪的路径记
         *           一份快照，批后由库的出队判定在事务内重算，前后一致
         *           才删除队列行。
         *           缺失/不可读：记为 EMPTY。批前与批后都读不到即视为"未
         *           再变化"（删除事件本身已被引擎处理）；若是批后消失或
         *           批后才出现，空值会与快照不同而保留。
         */
        [[nodiscard]]
        inline auto content_hash_of(const std::string& path) -> std::string
        {
            try
            {
                return cg::util::sha256_file_hex(path);
            }
            catch (const std::exception&)
            {
                return {};
            }
        }

        /**
         * @brief 收尾清队（队列租约协议）：索引期间入队的事件在库还开着
         *        时就地追轮。
         *
         * @internal 启动偷取后钩子事件只入队不派生，队列的未来归本进程：
         *           主流程提交完毕、库还开着，就地做增量追轮（与 update
         *           的引擎批完全同款：种子强制变脏、快速批只落阶段 A）。
         *           上限双限（轮数 + 时间预算，库级旋钮 index_drain_rounds
         *           / index_drain_budget_ms），超限诚实退出并把残余交给
         *           常规机制（后台 --drain）。输出三段式：检测提示 + 全量
         *           文件列表（不截断——有什么列什么）+ 收尾结果行。
         *           只在持有接管声明时运行，由调用方把关。
         */
        class IndexDrain
        {
        public:
            /** @brief 声明在追轮途中被偷：残余事件归新持有者。 */
            bool drain_stolen = false;
            /** @brief 收尾时仍在队列里的事件数。 */
            std::size_t drain_leftover = 0;
            /** @brief 已跑的追轮数。 */
            std::int64_t drain_rounds = 0;

            /** @brief 读轮数与时间预算两个上限。 */
            void configure(cg::db::GraphStore& store);

            /**
             * @brief 建折叠的被跟踪文件视图（语料命令面 ∪ 库中已索引
             *        文件）。
             */
            void watch_tracked(
                cg::db::GraphStore&                           store,
                const std::vector<cg::clang::CompileCommand>& commands);

            /**
             * @brief 追轮循环：每轮一次心跳 peek，翻译单元行跑一批增量
             *        引擎批并出队；遇到项目文件行即停（重采集归 update
             *        侧）。
             *
             * @param store 打开的库。
             * @param inv 调用面。
             * @param takeover 进程级接管的声明（peek 与出队都按它续租）。
             * @param commands 本次索引的命令清单。
             * @param drain_roots 项目根（索引器的根集已被搬走，这里留
             *                    一份）。
             * @param db_file 编译数据库路径。
             * @param engine 已与库对齐的引擎（身份随追轮批记录）。
             * @param sum 本次运行的总汇总（主轮已填好；每个跑完的追轮
             *            并进去，收尾摘要据此报追轮的实际工作量与提交后
             *            的库统计）。
             */
            void run_rounds(
                cg::db::GraphStore&                           store,
                const Invocation&                             inv,
                const ClaimTakeover&                          takeover,
                const std::vector<cg::clang::CompileCommand>& commands,
                const std::vector<std::string>&               drain_roots,
                const std::string&                            db_file,
                const EnginePrepared&                         engine,
                cg::graph::IndexSummary&                      sum);

            /**
             * @brief 收尾：清点残余、出结果行，残余非空时派生后台
             *        `ccg update --drain`。
             */
            void settle(
                cg::db::GraphStore&  store,
                const Invocation&    inv,
                const ClaimTakeover& takeover);

        private:
            /** @brief 轮数上限（环境变量或库级旋钮）。 */
            std::int64_t max_rounds = 0;
            /** @brief 时间预算上限（毫秒）。 */
            std::int64_t budget_ms = 0;
            /** @brief 折叠的被跟踪文件视图。 */
            cg::util::StringSet tracked_fold;

            /** @brief 先读环境变量、再读库级旋钮，解析不出时取兜底值。 */
            [[nodiscard]]
            static auto drain_knob(
                cg::db::GraphStore& store,
                const char*         env_name,
                const char*         meta_key,
                std::int64_t        fallback) -> std::int64_t;

            /** @brief 折叠比较走 util 的比较规范化单点。 */
            [[nodiscard]]
            static auto fold(std::string_view path) -> std::string;

            /** @brief 路径列表的折叠键集合（覆盖集比对用）。 */
            [[nodiscard]]
            static auto folded_paths(const std::vector<std::string>& paths)
                -> cg::util::StringSet;

            /**
             * @brief 把跑完的追轮汇总并进本次运行的总汇总。
             *
             * @param sum 总汇总（原地并入；covered_files 随之并成整次
             *            运行的覆盖集）。
             * @param dsum 追轮自己的汇总（库统计与终态量取它的值；派发
             *            边数就地按库统计补齐）。
             * @param commands 本次索引的命令清单（首条目去重后数"更早
             *            轮次解析过、这一轮跳过"的条目数）。
             * @param covered_fold 追轮覆盖集的折叠键（本轮跑完时已构建，
             *            出队清点也用它）。
             */
            static void merge_drain_round(
                cg::graph::IndexSummary&                      sum,
                cg::graph::IndexSummary&                      dsum,
                const std::vector<cg::clang::CompileCommand>& commands,
                const cg::util::StringSet&                    covered_fold);
        };

        auto IndexDrain::drain_knob(
            cg::db::GraphStore& store,
            const char*         env_name,
            const char*         meta_key,
            std::int64_t        fallback) -> std::int64_t
        {
            return cg::util::parse_bounded(
                cg::util::cstd::get_env(env_name),
                cg::util::parse_bounded(store.meta(meta_key), fallback));
        }

        auto IndexDrain::fold(std::string_view path) -> std::string
        {
            return cg::util::path_compare_key(path);
        }

        auto IndexDrain::folded_paths(const std::vector<std::string>& paths)
            -> cg::util::StringSet
        {
            cg::util::StringSet folded;
            folded.reserve(paths.size());
            for (const std::string& path : paths)
            {
                folded.insert(fold(path));
            }
            return folded;
        }

        void IndexDrain::merge_drain_round(
            cg::graph::IndexSummary&                      sum,
            cg::graph::IndexSummary&                      dsum,
            const std::vector<cg::clang::CompileCommand>& commands,
            const cg::util::StringSet&                    covered_fold)
        {
            // 追轮的汇总并进本次运行的汇总：收尾摘要要报这一轮实际解析
            // 的条目数、终态失败数、耗时与提交后的库统计（派发延迟标注
            // 也在内），不能停在主轮的数字上。一个条目都没碰的追轮由调
            // 用方拦下（队列里只有未跟踪路径时库一个字节没变）。延迟批
            // 不跑派发决议，引擎把派发边数留在 0；按它的口径（库内当前
            // 派发边总数）从追轮自己的库统计补上，分析行才对得上撤边后
            // 的库。
            const cg::util::StringSet earlier_fold =
                folded_paths(sum.covered_files);
            // 更早的轮次解析过、这一轮跳过的条目数，逐首条目数：追轮的
            // skipped 按首条目计（与引擎同一口径——同文件同摘要的重复
            // 条目由首条目计数），减数与被减数同单位，同一文件带多条摘
            // 要时才不会多减。并入会把本汇总的覆盖集并上这一轮的，所以
            // 先数再并。
            std::set<std::pair<std::string, std::string>> first_entries;
            std::int64_t parsed_only_before = 0;
            for (const cg::clang::CompileCommand& cmd : commands)
            {
                if (!first_entries
                         .insert(
                             {cmd.file, cg::graph::detail::parse_digest(cmd)})
                         .second)
                {
                    continue;
                }
                const std::string key = fold(cmd.file);
                if (earlier_fold.contains(key) && !covered_fold.contains(key))
                {
                    ++parsed_only_before;
                }
            }
            dsum.dispatch_edges = dsum.edges_by_type[static_cast<int>(
                cg::db::EdgeType::VirtualDispatch)];
            sum.merge_round(dsum, parsed_only_before);
        }

        auto IndexDrain::configure(cg::db::GraphStore& store) -> void
        {
            // 轮数上限的显式 0 = 本次运行禁用追轮（测试/脚本形态；
            // parse_bounded 的"非正回退默认"语义对 0 有意保留给 meta
            // 键）。
            if (cg::util::cstd::get_env("CCG_TEST_INDEX_DRAIN_ROUNDS")
                == std::optional<std::string>{"0"})
            {
                max_rounds = 0;
            }
            else
            {
                max_rounds = drain_knob(
                    store,
                    "CCG_TEST_INDEX_DRAIN_ROUNDS",
                    "index_drain_rounds",
                    8);
            }
            budget_ms = drain_knob(
                store,
                "CCG_TEST_INDEX_DRAIN_BUDGET_MS",
                "index_drain_budget_ms",
                300'000);
        }

        auto IndexDrain::watch_tracked(
            cg::db::GraphStore&                           store,
            const std::vector<cg::clang::CompileCommand>& commands) -> void
        {
            for (const cg::clang::CompileCommand& c : commands)
            {
                tracked_fold.insert(fold(c.file));
            }
            for (const cg::db::FileRow& fr : cg::db::all_files(store))
            {
                tracked_fold.insert(fold(fr.path));
            }
        }

        auto IndexDrain::run_rounds(
            cg::db::GraphStore&                           store,
            const Invocation&                             inv,
            const ClaimTakeover&                          takeover,
            const std::vector<cg::clang::CompileCommand>& commands,
            const std::vector<std::string>&               drain_roots,
            const std::string&                            db_file,
            const EnginePrepared&                         engine,
            cg::graph::IndexSummary&                      sum) -> void
        {
            const auto drain_started = std::chrono::steady_clock::now();
            try
            {
                for (;;)
                {
                    if (drain_rounds >= max_rounds
                        || std::chrono::duration_cast<
                               std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - drain_started)
                                   .count()
                               >= budget_ms)
                    {
                        break;
                    }
                    const cg::db::PendingPeek peek = store.peek_pending(
                        takeover.takeover_lease_ms,
                        takeover.takeover_holder);
                    if (peek.claim_lost)
                    {
                        drain_stolen = true;
                        break;
                    }
                    if (peek.files.empty())
                    {
                        break;
                    }
                    std::println(
                        std::cerr,
                        "ccg: note: {} file{} changed while indexing - "
                        "re-processing (drain round {}):",
                        peek.files.size(),
                        peek.files.size() == 1 ? "" : "s",
                        drain_rounds + 1);
                    for (const std::string& f : peek.files)
                    {
                        std::println(std::cerr, "  {}", f);
                    }
                    std::vector<std::string> tu_files;
                    std::vector<std::string> project_files;
                    for (const std::string& f : peek.files)
                    {
                        (cg::util::is_project_file(f) ? project_files
                                                      : tu_files)
                            .push_back(f);
                    }
                    if (!tu_files.empty())
                    {
                        cg::util::StringMap<std::string> snapshot;
                        for (const std::string& f : tu_files)
                        {
                            if (tracked_fold.contains(fold(f)))
                            {
                                snapshot.emplace(f, content_hash_of(f));
                            }
                        }
                        if (const std::ptrdiff_t untracked =
                                std::ranges::count_if(
                                    tu_files,
                                    [&](const std::string& f)
                                    {
                                        return !tracked_fold.contains(fold(f));
                                    });
                            untracked > 0)
                        {
                            std::println(
                                std::cerr,
                                "ccg: note: {} queued file{} not tracked by "
                                "the database or the compile commands - "
                                "nothing to refresh for them",
                                untracked,
                                untracked == 1 ? "" : "s");
                        }
                        cg::graph::IndexOptions dopt;
                        dopt.roots = drain_roots;
                        dopt.progress = inv.verbose;
                        dopt.compile_db_path = db_file;
                        dopt.db_path = inv.db_path;
                        dopt.jobs = resolve_jobs(inv, &store);
                        dopt.seed_files = tu_files;
                        dopt.defer_dispatch = true;
                        dopt.caller_holder = takeover.takeover_holder;
                        dopt.caller_lease_ms = takeover.takeover_lease_ms;
                        dopt.wait_limit_ms = inv.wait_limit_ms;
                        cg::graph::Indexer      drainer{store, std::move(dopt)};
                        cg::graph::IndexSummary dsum = drainer.run(commands);
                        store.set_meta("llvm_engine_path", engine.path);
                        store.set_meta("llvm_version", engine.version);
                        const cg::util::StringSet covered_fold =
                            folded_paths(dsum.covered_files);
                        // 一个条目都没碰的追轮（队列里只有未跟踪路径）库
                        // 一个字节没变，不并进总汇总。
                        if (dsum.fresh + dsum.stale + dsum.failed > 0)
                        {
                            merge_drain_round(
                                sum,
                                dsum,
                                commands,
                                covered_fold);
                        }
                        std::vector<cg::db::PendingClearInput> clear_inputs;
                        clear_inputs.reserve(tu_files.size());
                        for (const std::string& f : tu_files)
                        {
                            cg::db::PendingClearInput input;
                            input.path = f;
                            const auto snap = snapshot.find(f);
                            if (snap == snapshot.end())
                            {
                                input.tracked = false;
                            }
                            else
                            {
                                input.tracked = true;
                                input.snapshot_hash = snap->second;
                                input.covered = covered_fold.contains(fold(f));
                            }
                            clear_inputs.push_back(std::move(input));
                        }
                        store.clear_covered(
                            clear_inputs,
                            content_hash_of,
                            takeover.takeover_holder,
                            takeover.takeover_lease_ms);
                        ++drain_rounds;
                    }
                    if (!project_files.empty())
                    {
                        // 项目文件行（.sln/.vcxproj/...）改的是语料来源，
                        // 其重采集联动（msbuild 注册表反查）是 update
                        // 的 领地：留给常规机制，如实计入剩余。
                        break;
                    }
                }
            }
            catch (const cg::graph::ClaimStolenError&)
            {
                drain_stolen = true;
            }
        }

        auto IndexDrain::settle(
            cg::db::GraphStore&  store,
            const Invocation&    inv,
            const ClaimTakeover& takeover) -> void
        {
            if (!drain_stolen)
            {
                const cg::db::PendingPeek fin = store.peek_pending(
                    takeover.takeover_lease_ms,
                    takeover.takeover_holder);
                if (!fin.claim_lost)
                {
                    drain_leftover = fin.files.size();
                }
            }
            if (drain_stolen)
            {
                std::println(
                    std::cerr,
                    "ccg: note: index drain stopped - the claim "
                    "was stolen; the new holder owns the remaining "
                    "events");
            }
            else if (drain_leftover > 0)
            {
                std::println(
                    std::cerr,
                    "ccg: note: index drain stopped after {} round{} - {} "
                    "event{} still queued (round/time budget or non-TU "
                    "lines); a background `ccg update --drain` will "
                    "converge them",
                    drain_rounds,
                    drain_rounds == 1 ? "" : "s",
                    drain_leftover,
                    drain_leftover == 1 ? "" : "s");
            }
            else if (drain_rounds > 0)
            {
                std::println(
                    std::cerr,
                    "ccg: note: index drain finished: {} round{}, "
                    "queue empty",
                    drain_rounds,
                    drain_rounds == 1 ? "" : "s");
            }
            if (drain_leftover > 0)
            {
                // 常规机制兜底：detach 派生、零等待零 kill，后台 update
                // 自己跑完（stdout/stderr 进 delete-on-close 临时文件，
                // 与 hook 的 detach 同款平台机制）。
                const fs::path ccg = cg::util::platform::executable_path();
                if (!ccg.empty())
                {
                    std::vector<std::string> drain_args{
                        "update",
                        "--drain",
                        "--json",
                        "-o",
                        inv.layout_root.empty() ? inv.output_dir
                                                : inv.layout_root,
                        "--config",
                        inv.config_name};
                    (void)cg::util::platform::capture_exec_timed(
                        ccg,
                        drain_args,
                        std::chrono::milliseconds{0});
                }
            }
        }

        /**
         * @brief `ccg index` 与 `ccg msbuild` 共享的索引尾部（msbuild
         *        运行器复用此接线而非重复之）。
         *
         * 引擎准备、干跑计划、存储打开/创建（schema 不匹配时 --force 重建）、
         * 索引器运行、关闭后尺寸测量、文本/JSON 摘要。commands 已对 db_file
         * 加载完毕。engine 携带调用方的准备（run_index 在模块路由的基线
         * 旗标之前解析引擎，使合成旗标描述将做解析的引擎）；默认构造的实参——
         * msbuild 运行器的情形——在此对不创建库而窥探到的钉做准备。
         *
         * @internal
         * LLVM 引擎解析（逐库解析世界观，既有口径）先于本尾部
         * 一切驱动器触点：优先级为库的 llvm_path 配置（`ccg config set
         * llvm-path`）> --llvm-root（会话覆盖；仅当库未钉引擎时生效）>
         * $CCG_LLVM_ROOT > PATH 发现。
         * 习惯性的 --llvm-root 不得静默改写刻意钉住的库的世界观，故配置胜出、
         * 落败旗标被宣告。引擎先于驱动器解析加载，使驱动器发现（下方干跑
         * 计划、索引器补充）偏向解析所经由的同一安装——调用方传入其准备时，
         * run_index 的模块路由已在该引擎下跑过。--dry-run 在一切引擎触点之前
         * 短路（不加载 libclang、不解析驱动器、不跑模块自建/影子 PCH 规划）：
         * 只读已有库计算逐条目新鲜度计划，毫秒级返回；缺失/打不开的库用内存
         * 替身（全部 TU 报为新工作），绝不创建、绝不写入。
         * 从打开的存储读权威钉：准备是对存储存在前窥探的钉做的；分歧（文件
         * 被 --force 重建、或被并发重钉）按真钉重新准备。与已记录引擎身份的
         * 路径或版本差强制全量重索引——引擎变化 = 世界观变化，无增量捷径
         * （argv 摘要与 TU 集差量之外的第三根新鲜度支柱）。引擎身份随其产出
         * 的结果一并记录；下一运行恰与这些值比较。先关闭再量尺寸：sqlite
         * 在关闭时把 WAL 折入主文件，故其后量到的才是真实的静置库大小
         * （摘要的关闭前数字数的是未折 WAL 页）。
         */
        inline auto run_index_tail(
            const Invocation&                             inv,
            std::vector<std::string>                      roots,
            const std::string&                            db_file,
            const std::vector<cg::clang::CompileCommand>& commands,
            EnginePrepared                                engine,
            const cg::clang::PchPlanResult*               pch = nullptr)
            -> cg::graph::IndexSummary
        {
            // 跨库并发时"看到一个 ccg.exe 不知道它在更新谁"的失认问题：
            // 启动即亮明目标库（index/msbuild 两条路径都汇到本尾部；stderr
            // 不进注入信封——钩子派生路径的 stderr 一律经
            // capture_exec_timed 的临时文件）。内存库（测试替身）除外。
            if (inv.db_path != ":memory:")
            {
                std::println(
                    std::cerr,
                    "ccg index: target database: {}",
                    inv.db_path);
            }
            if (inv.dry_run)
            {
                DryRunPlan plan(inv, std::move(roots), db_file, commands, pch);
                plan.emit(inv);
                return std::move(plan.sum);
            }
            if (!engine.valid)
            {
                engine = prepare_index_engine(inv, read_db_engine_pin(inv));
            }

            // 装箱进 unique_ptr 以支持收尾处的显式关库（量库文件大小前
            // 关闭连接，wal 合并落盘后主库文件大小才稳定）；GraphStore
            // 删除拷贝移动，不走 make_unique 的完美转发（prvalue 失去
            // 省略资格）——花括号直接初始化保证原地形化。
            std::unique_ptr<cg::db::GraphStore> store{
                new cg::db::GraphStore{open_store_create(inv)}};

            auto [synced_engine, engine_forced_full] =
                sync_engine_with_store(*store, inv, std::move(engine));
            engine = std::move(synced_engine);
            require_driver();

            ClaimTakeover takeover;
            if (inv.db_path != ":memory:")
            {
                takeover.size_lease(*store, inv);
                takeover.steal(*store, inv);
                takeover.arm(*store, inv);
                takeover.note_displaced();
            }

            cg::graph::IndexOptions opt;
            // 收尾清队还要用根集（opt 会整体 move 进索引器）。
            const std::vector<std::string> drain_roots = roots;
            opt.roots = std::move(roots);
            opt.force = inv.force || inv.full || engine_forced_full;
            opt.progress = inv.verbose;
            opt.compile_db_path = db_file;
            opt.db_path = inv.db_path;
            opt.jobs = resolve_jobs(inv, &*store);
            opt.dry_run = inv.dry_run;
            opt.paranoid = inv.paranoid;
            // 提交段复用进程级接管的声明（caller-held）：不再排队认领自己，
            // 只在提交事务内心跳续期、被偷时干净让位。`ccg update` 复用本
            // 尾部之外的引擎路径自持协议，不经过这里。
            opt.caller_holder = takeover.takeover_holder;
            opt.caller_lease_ms = takeover.takeover_lease_ms;
            opt.wait_limit_ms = inv.wait_limit_ms;
            cg::graph::Indexer      indexer{*store, std::move(opt)};
            cg::graph::IndexSummary sum = indexer.run(commands);
            note_system_includes(commands, sum);
            if (pch != nullptr)
            {
                sum.pch_built = static_cast<std::int64_t>(pch->built);
                sum.pch_reused = static_cast<std::int64_t>(pch->reused);
                // text fallbacks 总数不再取规划器的计划口径：索引器按运行口径
                // 恒等聚合（总数 = 回退解析成功 + 回退仍失败），否则计划数与运
                // 行数两个口径会在同一行打架（实测 333 vs 155+450）。
                sum.pch_replay_degraded =
                    static_cast<std::int64_t>(pch->replay_degraded);
                sum.pch_unusable = std::max(
                    sum.pch_unusable,
                    static_cast<std::int64_t>(pch->unusable));
                sum.pch_notes = pch->tu_notes;
            }
            if (!inv.dry_run)
            {
                store->set_meta("llvm_engine_path", engine.path);
                store->set_meta("llvm_version", engine.version);
            }
            if (inv.db_path != ":memory:")
            {
                IndexDrain drain;
                if (takeover.takeover_guard.has_value())
                {
                    drain.configure(*store);
                    drain.watch_tracked(*store, commands);
                    drain.run_rounds(
                        *store,
                        inv,
                        takeover,
                        commands,
                        drain_roots,
                        db_file,
                        engine,
                        sum);
                    drain.settle(*store, inv, takeover);
                }
                // run-finish 赶在关库之前显式收尾（带结果数据）；让位收场
                // 用 stolen 点名，被杀/异常由守卫析构与接管者补记兜底。
                if (takeover.run_audit.has_value())
                {
                    takeover.run_audit->finish(
                        drain.drain_stolen ? "stolen" : "done",
                        /*exit_code=*/0,
                        sum.tus,
                        std::format(
                            "{} mode, {} round{} drained",
                            sum.mode.empty() ? "full" : sum.mode,
                            drain.drain_rounds,
                            drain.drain_rounds == 1 ? "" : "s"));
                    takeover.run_audit.reset();
                }
                // 先释放声明再关库：守卫持有连接引用，让它赶在 GraphStore
                // 析构之前完成自己的释放（异常路径由守卫析构兜底）。连接
                // 赶在量库文件大小之前关闭（wal 合并落盘后主库文件大小
                // 才稳定）。
                takeover.takeover_guard.reset();
                store.reset();
                std::error_code ec;
                if (const auto size = fs::file_size(fs::path{inv.db_path}, ec);
                    !ec)
                {
                    sum.db_size_bytes = static_cast<std::int64_t>(size);
                }
            }
            if (inv.json)
            {
                std::println("{}", render::index_json(sum));
            }
            else
            {
                std::print("{}", render::index_text(sum, inv.db_path));
            }
            return sum;
        }

    } // namespace detail
} // namespace cg::cli
