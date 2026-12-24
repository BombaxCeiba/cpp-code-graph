/**
 * @module cg.cli.update
 *
 * @brief `ccg update` 实时刷新运行器。
 *
 * @internal
 * 曾为实现单元；模块布局扩展改为接口模块——无 BMI 单元触发 C2801 的规避
 * 手法随之退役（cmake/CcgC2801Workaround.cmake 持有该修复）。
 */
export module cg.cli.update;

import std;
import cg.util;
import cg.util.cstd;
import cg.db.schema;
import cg.db.store;
import cg.db.query.stats;
import cg.clang.compile_db.model;
import cg.clang.compile_db.load;
import cg.graph.build;
import cg.cli.parse.model;
import cg.cli.render.stats;
import cg.cli.runners;
import cg.cli.layout;
import cg.cli.update.refresh;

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
        namespace fs = std::filesystem;
        namespace json = cg::util::json;

        /**
         * @brief 写入声明行的持有者身份记号。
         *
         * @internal
         * `ccg update` 的库协调协议（排队租约 + 事务内心跳 +
         * 偷取仲裁）：数据库自身是协调者。 pending_updates
         * 是变更队列（每行一个规范化路径，PRIMARY KEY 把并发
         * 入队去重），update_claim 单例行（持有者 + Unix 纪元毫秒的租约到期）
         * 是独占声明。没有锁文件、没有 PID 启发式：租约已过期的声明会被下一
         * 个更新者偷走，故崩溃的持有者在下一个事件上自愈。每个协调步骤都是
         * 一个短 SQLite 事务（连接上武装了 busy_timeout，并发引擎批次被等走
         * 而非失败）；其间的引擎工作走普通增量路径、不开任何协调事务。
         * 一次性刷新流程：自己的文件入队 pending_updates，随后在一个短
         * IMMEDIATE 事务里取声明（他处有活声明则立即退出 0——持有者的排空
         * 循环会覆盖队列；过期声明被偷走，即崩溃自愈）。持有者循环重复
         * 「短 IMMEDIATE 事务：租约心跳 + peek 整个队列（不删除）」，并把
         * 每批经普通增量引擎以外部种子处理；批后只清除本次覆盖且内容哈希
         * 与批前快照一致的条目（见下），直到 peek 为空；随后释放声明、
         * 退出 0。落在最后一次空 peek 与释放之间的队列项是任何无守护队列
         * 的普通尾巴：下一个事件或 Stop 钩子的 --drain 会收敛它。等价契约：
         * 批次经普通增量引擎以外部种子运行，故静置的数据库等于 `ccg index`
         * 对同一树状态的结论（种子文件被强制变脏，即使编辑保持了
         * mtime+size——信号是事件而非 stat）。
         *
         * 不丢更新的出队规则（硬约束）：peek 返回后先给每个被跟踪条目记下
         * 内容哈希快照；引擎批次结束后，仅当路径在本批 IndexSummary::
         * covered_files 中（本次重解析的主 TU 或包含闭包传播触及）、且当前
         * 哈希仍等于快照哈希时才删除该队列行。当前哈希由 clear_covered 在
         * 其 IMMEDIATE 事务内重算（不在事务外预计算），删除后还会再核一次
         * 并在哈希已变时立即重新入队——判定与 DELETE 之间落地的编辑不会
         * 被删掉的队列行吞没。批运行期间的新编辑会改变哈希（或已由主键
         * 折叠进同一行），该条目保留给下一批——宁可多跑一次，绝不丢更新。不在
         * db/compile db 中的未跟踪条目永远无事可做： 按既有 note
         * 报告后直接从队列删除，避免永久堆积。身份记号含 pid （给人读）与一个
         * steady_clock
         * 滴答（使单进程的两次更新——测试、钩子风暴——持有不同声明）；仅作
         * 诊断——活性由租约时间戳裁定，从不由该字符串裁定。
         */
        using cg::db::update_claim_token;

        /**
         * @brief RAII 声明释放——已下沉 db 层（cg::db::UpdateClaimGuard，
         *        db.store.ixx；全量索引的提交段租约复用同一协议），此处仅引用。
         */
        using cg::db::UpdateClaimGuard;

        /**
         * @brief 规范化更新文件清单，与 ccg changes 完全一致（绝对化 +
         *        词典序规范化 + norm_path），按喂入顺序去重。
         */
        [[nodiscard]]
        auto normalize_update_files(const std::vector<std::string>& raw_files)
            -> std::vector<std::string>
        {
            std::vector<std::string> out;
            cg::util::StringSet      seen;
            for (const std::string& raw : raw_files)
            {
                std::error_code ec;
                fs::path        abs = fs::absolute(fs::path{raw}, ec);
                if (ec)
                {
                    abs = fs::path{raw};
                }
                const std::string norm = cg::util::norm_path(
                    abs.lexically_normal().generic_string());
                if (seen.insert(norm).second)
                {
                    out.push_back(norm);
                }
            }
            return out;
        }

        /** @brief 偷取回滚审计的明细串：本批编译单元数与队列长度。 */
        [[nodiscard]]
        auto rollback_audit_detail(std::size_t batch_tu, std::size_t queue)
            -> std::string
        {
            json::Object o;
            o.set("batchTu", static_cast<std::int64_t>(batch_tu));
            o.set("queue", static_cast<std::int64_t>(queue));
            return json::stringify(std::move(o));
        }

        /**
         * @brief 重查轮拒收审计的明细串：重查标记与被拒的路径（误投当场
         *        留痕）。
         */
        [[nodiscard]]
        auto recheck_reject_detail(const std::string& path) -> std::string
        {
            json::Object o;
            o.set("recheck", true);
            o.set("path", path);
            return json::stringify(std::move(o));
        }

        /**
         * @brief 折叠比较走 util 的比较规范化单点（输入已是存储规范化
         *        路径，分隔符折叠为空操作，集合语义不变）。
         */
        [[nodiscard]]
        inline auto fold_path(std::string_view path) -> std::string
        {
            return cg::util::path_compare_key(path);
        }

        /**
         * @brief 一次 `ccg update` 的会话：打开的库、自身文件的入队、
         *        持有者记号与租约旋钮、声明守卫与运行审计。
         *
         * @internal 声明守卫与审计守卫是按值持有的可选对象，声明在库之后：
         *           析构次序因此是先释放声明、再收尾审计、最后关库，与
         *           逐个局部变量退栈的次序一致。测试注入通道提前返回时，
         *           声明同样经本对象的析构释放。
         */
        class UpdateSession
        {
        public:
            /** @brief 调用面。 */
            const Invocation& inv;
            /** @brief 本次运行喂入的文件（规范化、去重后），启动时入队。 */
            std::vector<std::string> own;
            /** @brief 打开（必要时创建）的索引库。 */
            cg::db::GraphStore store;
            /** @brief 声明租约时长（毫秒）。 */
            std::int64_t lease_ms = 0;
            /** @brief 项目文件联动的静默窗（毫秒）。 */
            std::int64_t refresh_debounce_ms = 0;
            /** @brief 写入声明行的持有者记号。 */
            std::string holder;
            /** @brief 本进程协调事件的读侧下界（Unix 纪元毫秒）。 */
            std::int64_t coord_since_ms = 0;
            /** @brief run-start/run-finish 审计对，取声明之前就已记账。 */
            std::optional<detail::RunAuditGuard> run_audit;
            /** @brief 声明守卫：取到声明后武装，析构时释放自己的声明行。 */
            std::optional<UpdateClaimGuard> claim_guard;

            /**
             * @brief 打开库、读租约旋钮、把自身的文件入队，记 run-start
             *        审计。
             */
            explicit UpdateSession(const Invocation& inv_in);

            /**
             * @brief 取声明；落败时打印队列里的文件数并收尾审计。
             *
             * @return 落败时给出本次运行的退出码；取到声明时为空。
             */
            [[nodiscard]]
            auto claim() -> std::optional<int>;

            /**
             * @brief 测试注入通道：仅当对应的环境变量在场时才动作。
             *
             * @return 注入要求提前结束时给出退出码；否则为空。
             */
            [[nodiscard]]
            auto test_injections() -> std::optional<int>;

        private:
            /** @brief 读库级旋钮（meta 键），解析不出时取兜底值。 */
            [[nodiscard]]
            auto knob(const char* key, std::int64_t fallback) -> std::int64_t;
        };

        UpdateSession::UpdateSession(const Invocation& inv_in)
            : inv(inv_in), own{normalize_update_files(inv_in.positional)},
              store{open_store_create(inv_in)}
        {
            lease_ms = knob("update_lease_ms", cg::db::default_update_lease_ms);
            store.set_busy_timeout_ms(knob(
                "update_busy_timeout_ms",
                cg::db::default_update_busy_timeout_ms));
            // 项目文件联动的静默窗（见 refresh_project_files 的静默窗段）。
            refresh_debounce_ms = knob(
                "msbuild_refresh_debounce_ms",
                cg::db::default_msbuild_refresh_debounce_ms);

            if (!own.empty())
            {
                store.enqueue_pending(own);
            }

            holder = update_claim_token();
            // 本进程协调事件的读侧下界（--json 的 coordEvents 只报本会话
            // 触发的 steal/rollback/orphan-recover/run-*）。
            coord_since_ms = cg::util::cstd::epoch_ms();
            // run-start（每次运行一条；hook 派生与 detach 续跑的同一进程
            // 也在此记账）；actor 用 claim 记号使 update --json 的会话过滤
            // 天然包含这对事件。
            run_audit
                .emplace(store, holder, "update", inv.db_path, inv.positional);
        }

        auto UpdateSession::knob(const char* key, std::int64_t fallback)
            -> std::int64_t
        {
            return cg::util::parse_bounded(store.meta(key), fallback);
        }

        auto UpdateSession::claim() -> std::optional<int>
        {
            if (!store.claim_update(lease_ms, holder))
            {
                std::println(
                    std::cerr,
                    "ccg update: a live claim holds the database - {} "
                    "file{} queued (the holder drains the queue)",
                    own.size(),
                    own.size() == 1 ? "" : "s");
                if (inv.json)
                {
                    json::Object o;
                    o.set("queued", static_cast<std::int64_t>(own.size()));
                    o.set("claimed", false);
                    std::println("{}", json::stringify(std::move(o)));
                }
                run_audit->finish(
                    "queued",
                    0,
                    static_cast<std::int64_t>(own.size()),
                    "a live claim holds the database");
                return 0;
            }
            claim_guard.emplace(store, holder);
            return std::nullopt;
        }

        auto UpdateSession::test_injections() -> std::optional<int>
        {
            // 测试注入（生产零开销：无环境变量即什么都不做）：仅持声明睡 N
            // 毫秒、绝不碰写锁——复现"活租约持有者无在飞批"的现场，让写命令
            // 的启动接管（偷取后排队的队列形态）与钩子派生判定成为可断言的
            // 事实，而不是靠撞引擎批的时序。标记文件供测试轮询确认声明已到手。
            if (const long long claim_ms = cg::util::parse_bounded(
                    cg::util::cstd::get_env("CCG_TEST_CLAIM_HOLD_MS"),
                    0);
                claim_ms > 0)
            {
                if (const auto marker =
                        cg::util::cstd::get_env("CCG_TEST_CLAIM_MARKER"))
                {
                    std::ofstream out{
                        *marker,
                        std::ios::binary | std::ios::trunc};
                    if (out)
                    {
                        out << "claimed\n";
                    }
                }
                std::this_thread::sleep_for(
                    std::chrono::milliseconds{claim_ms});
                return 0;
            }

            // 测试注入（生产零开销：无环境变量即什么都不做）：持有一个真实的
            // 写事务，精确复现"批次正持有 SQLite 写锁"的现场，让钩子快速路径
            // 的 150 ms 忙超时与 journal 旁路成为可断言的事实，而不是靠运气
            // 撞上引擎批处理的时序。标记文件供测试轮询确认声明已到手。
            if (const long long hold_ms = cg::util::parse_bounded(
                    cg::util::cstd::get_env("CCG_TEST_HOLD_WRITE_LOCK_MS"),
                    0);
                hold_ms > 0)
            {
                cg::db::GraphStore::Tx writer{store, /*immediate=*/true};
                if (const auto marker =
                        cg::util::cstd::get_env("CCG_TEST_CLAIM_MARKER"))
                {
                    std::ofstream out{
                        *marker,
                        std::ios::binary | std::ios::trunc};
                    if (out)
                    {
                        out << "locked\n";
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{hold_ms});
                writer.rollback();
                return 0;
            }
            if (const auto marker =
                    cg::util::cstd::get_env("CCG_TEST_CLAIM_MARKER"))
            {
                std::ofstream out{*marker, std::ios::binary | std::ios::trunc};
                if (out)
                {
                    out << "claimed\n";
                }
            }
            return std::nullopt;
        }

        /**
         * @brief `ccg update` 的语料面：编译数据库与项目根的定位、命令
         *        清单的加载与解析、引擎身份同步，以及折叠的被跟踪文件
         *        视图。
         *
         * @internal 重采集成功会换掉命令面：命令清单与被跟踪文件视图随后
         *           重载，引擎不重载。
         */
        class UpdateCorpus
        {
        public:
            /** @brief 打开的库（读 meta 与已索引的文件）。 */
            cg::db::GraphStore& store;
            /** @brief 调用面。 */
            const Invocation& inv;

            /** @brief 编译数据库路径：本次运行覆盖，否则取库记录的那个。 */
            std::string db_file;
            /** @brief 项目根（库 meta、配置档案或锚推导）。 */
            std::vector<std::string> roots;
            /** @brief 库 meta 的 build_config 签名：拆分库只刷新自己的配置。 */
            std::string build_config;
            /** @brief 加载并解析后的命令清单；每次成功重采集后重载。 */
            ResolvedCommands resolved;
            /** @brief 与库对齐后的引擎，身份随引擎批的结果记录。 */
            EnginePrepared engine;
            /** @brief 库里记录的引擎身份与本次不同：须强制全量重索引。 */
            bool engine_forced_full = false;
            /**
             * @brief 折叠的被跟踪文件视图与语料同寿：重采集换掉命令面后
             *        一并重建。
             */
            cg::util::StringSet tracked_fold;

            UpdateCorpus(
                cg::db::GraphStore& store_in,
                const Invocation&   inv_in);

            /** @brief 定出编译数据库与项目根，加载并解析命令清单。 */
            void load();

            /** @brief 准备引擎，再与库里的权威钉和已记录的引擎身份对齐。 */
            void sync_engine();

            /** @brief 重建折叠的被跟踪文件视图。 */
            void rebuild_tracked();

            /** @brief 加载并解析命令清单（语料面可重跑的那一段）。 */
            void load_corpus();
        };

        UpdateCorpus::UpdateCorpus(
            cg::db::GraphStore& store_in,
            const Invocation&   inv_in)
            : store(store_in), inv(inv_in)
        {
        }

        void UpdateCorpus::load()
        {
            std::error_code ec;
            db_file = inv.compile_db;
            if (db_file.empty())
            {
                db_file = store.meta("compile_db_path").value_or(std::string{});
            }
            if (const auto root = store.meta("project_root"))
            {
                roots.push_back(*root);
            }
            if (roots.empty())
            {
                // meta 记账以前的库：配置档案（若有）是根的下一权威；再落空才退
                // 回锚推导（编译数据库目录，否则库的配置目录——布局改版后后
                // 者是布局文件夹、离项目根最远，故仅作末位兜底）。
                const auto profile =
                    layout::load_profile(layout::config_dir_of_db(inv.db_path));
                if (profile.has_value() && !profile->roots.empty())
                {
                    roots = profile->roots;
                }
                else
                {
                    const std::string anchor =
                        !db_file.empty() ? db_file : inv.db_path;
                    roots.push_back(
                        cg::util::norm_path(
                            fs::path{anchor}
                                .parent_path()
                                .lexically_normal()
                                .generic_string()));
                }
            }
            if (db_file.empty())
            {
                throw std::runtime_error(missing_compile_db_message(roots));
            }
            if (!fs::is_regular_file(fs::path{db_file}, ec) || ec)
            {
                throw std::runtime_error(
                    std::format(
                        "the compile database recorded for '{}' ({}) is "
                        "missing - re-run `ccg index` (or pass "
                        "--compile-commands) so the refresh can see the "
                        "corpus flags",
                        inv.db_path,
                        db_file));
            }

            // 拆分库只刷新自己的配置：库 meta 的 build_config 签名过滤
            // 全量编译数据库，其它配置的条目绝不混进本库。
            build_config = store.meta("build_config").value_or(std::string{});
            // 语料加载：项目文件联动会在持有者中途重写 compile_commands.json
            // （新 TU 进、移除 TU 出），本段必须可重跑——首次加载与每次成功
            // 重采集后各跑一遍。引擎身份不在重跑面内：解析世界观在运行中途不
            // 变，重载只换命令面。
            load_corpus();
        }

        void UpdateCorpus::load_corpus()
        {
            std::vector<cg::clang::CompileCommand> loaded =
                cg::clang::load(db_file, roots);
            std::vector<cg::clang::CompileCommand> coverage = loaded;
            ResolvedCommands fresh = resolve_loaded_commands(
                inv,
                roots,
                filter_by_build_config(std::move(loaded), build_config),
                coverage,
                db_file);
            if (fresh.commands.empty())
            {
                throw std::runtime_error(
                    std::format(
                        "no compile database entries to update under {} "
                        "(the recorded corpus is empty - re-run "
                        "`ccg index`)",
                        roots.front()));
            }
            resolved = std::move(fresh);
        }

        void UpdateCorpus::sync_engine()
        {
            engine = resolved.engine;
            if (!engine.valid)
            {
                engine = prepare_index_engine(inv, read_db_engine_pin(inv));
            }

            auto [synced_engine, forced_full] =
                sync_engine_with_store(store, inv, std::move(engine));
            engine = std::move(synced_engine);
            engine_forced_full = forced_full;
            require_driver();
        }

        void UpdateCorpus::rebuild_tracked()
        {
            tracked_fold.clear();
            for (const cg::clang::CompileCommand& c : resolved.commands)
            {
                tracked_fold.insert(fold_path(c.file));
            }
            for (const cg::db::FileRow& fr : cg::db::all_files(store))
            {
                tracked_fold.insert(fold_path(fr.path));
            }
        }

        /**
         * @brief 持有者的队列循环：每轮一次心跳 peek，翻译单元行走增量
         *        引擎批，项目文件行走重采集联动；排空后按 --drain 跑
         *        收敛批。
         *
         * @internal 累计结果（末批摘要、批数、声明是否被偷、联动结论）按值
         *           持有，收尾报告据此输出。库在会话对象里，语料面会随
         *           重采集重载：两者都持引用而不复制。
         */
        class UpdateQueueLoop
        {
        public:
            cg::db::GraphStore& store;
            const Invocation&   inv;
            UpdateCorpus&       corpus;
            const std::string&  holder;
            const std::int64_t  lease_ms;
            const std::int64_t  refresh_debounce_ms;

            cg::graph::IndexSummary last;
            std::int64_t            runs = 0;
            bool                    claim_lost = false;
            /**
             * @brief 重捕获后的重查轮标记（文件级门第二段）：仅该轮的未
             *        跟踪出队写 enqueue-reject 审计（detail 带 recheck
             *        标记）；一轮批后清零。
             */
            bool recheck_after_capture = false;
            /**
             * @brief 本轮联动结论（JSON/注入消费）："captured"（重采集 +
             *        增量索引进库）、"skipped-unchanged"（哈希门吸收：输入
             *        与上次采集全等，行出队、不派生采集）、"busy"（互斥锁
             *        活/子进程未启动/超时让行，行保留待下一事件）、"failed"
             *        （采集失败保旧，行保留待下一事件）。空 = 本轮没触发。
             */
            std::string project_refresh_state;

            UpdateQueueLoop(UpdateSession& session_in, UpdateCorpus& corpus_in);

            /** @brief 排空队列：循环到队列为空、声明被偷或联动停轮。 */
            void run();

            /** @brief 收敛批：--drain 下补跑快速批推迟的派发分析。 */
            void converge();

        private:
            /**
             * @brief 一批翻译单元行的增量引擎批与批后出队。
             *
             * @param peek 触发本批的心跳结果（审计要用整个队列的长度）。
             * @param tu_files 本批的翻译单元行。
             * @param content_hash 内容哈希单点（批前快照与出队复核共用）。
             *
             * @return true = 引擎批提交段发现声明被偷，循环须停；
             *         false = 本批已落地，继续循环。
             */
            template <typename Hash>
            [[nodiscard]]
            auto run_tu_batch(
                const cg::db::PendingPeek&      peek,
                const std::vector<std::string>& tu_files,
                const Hash&                     content_hash) -> bool;
        };

        UpdateQueueLoop::UpdateQueueLoop(
            UpdateSession& session_in,
            UpdateCorpus&  corpus_in)
            : store(session_in.store), inv(session_in.inv), corpus(corpus_in),
              holder(session_in.holder), lease_ms(session_in.lease_ms),
              refresh_debounce_ms(session_in.refresh_debounce_ms)
        {
        }

        auto UpdateQueueLoop::run() -> void
        {
            // 项目文件行重采集联动的参数面（管线本体见 detail 的
            // refresh_project_files 函数族）：一次构造、循环内复用；哈希
            // 回调与 TU 批的出队判定同一单点（直接引用具名函数
            // content_hash_of，不另包一层 std::function），claim_lost 为
            // 引用出参。
            const ProjectRefreshArgs<decltype(&content_hash_of)> refresh_args{
                store,
                inv,
                holder,
                lease_ms,
                refresh_debounce_ms,
                claim_lost,
                content_hash_of};

            for (;;)
            {
                const cg::db::PendingPeek peek =
                    store.peek_pending(lease_ms, holder);
                if (peek.claim_lost)
                {
                    std::println(
                        std::cerr,
                        "ccg update: claim stolen (lease expired) - "
                        "stopping; the new holder continues the queue");
                    claim_lost = true;
                    break;
                }
                if (peek.files.empty())
                {
                    break;
                }
                // 分类：项目文件行（.vcxproj/.sln/.props/...）改的是"语料从哪
                // 来"，不进 TU 解析批——交给重采集联动；TU 行照旧走增量引擎
                // 批。两类行可能同时在场（保存项目文件后紧跟保存源文件），TU
                // 批先跑，联动收尾后 peek 循环把窗口内的后续编辑收敛掉。
                std::vector<std::string> tu_files;
                std::vector<std::string> project_files;
                for (const std::string& f : peek.files)
                {
                    (cg::util::is_project_file(f) ? project_files : tu_files)
                        .push_back(f);
                }
                if (!tu_files.empty()
                    && run_tu_batch(peek, tu_files, content_hash_of))
                {
                    break;
                }
                if (!project_files.empty())
                {
                    const detail::ProjectRefreshOutcome project_refresh =
                        refresh_project_files(refresh_args, project_files);
                    project_refresh_state = project_refresh.outcome;
                    // 行仍在队列（busy/failed 重新入队）时停轮：继续 peek 只会
                    // 对同一行再触发一轮采集；声明已让出（yielded/captured 的
                    // 让位路径）时下一个 peek 自然以 claim_lost 停轮。所有停轮
                    // 路径都把收敛交给下一个事件（宁可多跑一次，绝不丢更新）。
                    if (project_refresh_state == "busy"
                        || project_refresh_state == "failed"
                        || project_refresh_state == "yielded")
                    {
                        break;
                    }
                    if (project_refresh_state == "captured")
                    {
                        // 采集成功换掉了命令面（corpus_stale）：语料与跟
                        // 踪集一并重载，重查轮的未跟踪判定基于新 cdb。
                        // 文件级门的第二段（重捕获后重查）：重采集成功后
                        // 声明已让位给采集子进程的索引尾；窗口期内入队的
                        // TU 行此刻必须按**新 cdb** 重判——新入工程的文件
                        // 此时已被 tracked_fold 认识（照常增量），仍不在
                        // 语料面的行在重查轮里拒收出队（enqueue-reject
                        // 审计），不再留给永不消化的队列。排队事件等重
                        // 捕获收尾的排序依赖就是这条重取声明的原子裁决：
                        // 抢回声明者获得重查权，抢不到者（下一个事件/
                        // 持有者）按同一语料结论处理。
                        if (project_refresh.corpus_stale)
                        {
                            corpus.load_corpus();
                            corpus.rebuild_tracked();
                        }
                        recheck_after_capture =
                            store.claim_update(lease_ms, holder);
                        if (!recheck_after_capture)
                        {
                            break;
                        }
                    }
                }
            }
        }

        template <typename Hash>
        auto UpdateQueueLoop::run_tu_batch(
            const cg::db::PendingPeek&      peek,
            const std::vector<std::string>& tu_files,
            const Hash&                     content_hash) -> bool
        {
            if (inv.verbose)
            {
                std::println(
                    std::cerr,
                    "ccg update: refreshing {} file{}",
                    tu_files.size(),
                    tu_files.size() == 1 ? "" : "s");
            }
            // 批前快照：只对真正会被引擎处理的（被跟踪）路径记内容哈
            // 希。未跟踪条目无论如何都从队列删除，无需付哈希成本。
            cg::util::StringMap<std::string> snapshot;
            for (const std::string& f : tu_files)
            {
                if (corpus.tracked_fold.contains(fold_path(f)))
                {
                    snapshot.emplace(f, content_hash(f));
                }
            }
            if (const std::ptrdiff_t untracked = std::ranges::count_if(
                    tu_files,
                    [&](const std::string& f)
                    { return !corpus.tracked_fold.contains(fold_path(f)); });
                untracked > 0)
            {
                std::println(
                    std::cerr,
                    "ccg: note: {} seeded file{} not tracked by the "
                    "database or the compile commands - nothing to "
                    "refresh for them",
                    untracked,
                    untracked == 1 ? "" : "s");
            }
            cg::graph::IndexOptions opt;
            opt.roots = corpus.roots;
            opt.force = corpus.engine_forced_full;
            opt.progress = inv.verbose;
            opt.compile_db_path = corpus.db_file;
            opt.db_path = inv.db_path;
            // 覆盖链同 index：--jobs 旗标（update 已放开）> 库配置
            // index_jobs > 自动按核；持有者连接已在手，直接读 meta。
            opt.jobs = resolve_jobs(inv, &store);
            opt.seed_files = tu_files;
            // 批内让位点（租约被偷即让位）：引擎批的提交段按本持有者的
            // 记号做事务内心跳——声明被偷（写命令启动接管等）时抛
            // ClaimStolenError 干净回滚，本循环据此优雅让位，绝不与
            // 偷取者并存写库。批间点（peek_pending）与批后点
            // （clear_covered）的让位是既有设计，此处补齐的是批内点。
            opt.caller_holder = holder;
            opt.caller_lease_ms = lease_ms;
            // 挪时机设计：带文件参数的快速批只做阶段 A + 按文件删 vd 边
            // （毫秒-秒级返回，编辑体感即阶段 A）；--drain 的批次同样快
            // 速，队列排空后统一跑一次收敛批（见 converge）。RTA/类型
            // 传播/dispatch 在快速批里不跑，meta dispatch_stale
            // 显式记录滞后。
            opt.defer_dispatch = !inv.drain;
            cg::graph::Indexer indexer{store, std::move(opt)};
            try
            {
                last = indexer.run(corpus.resolved.commands);
            }
            catch (const cg::graph::ClaimStolenError&)
            {
                // 引擎批提交段发现声明被偷：整批已干净回滚，队列行原样
                // 保留（clear_covered 未跑），偷取者拥有队列的未来。
                std::println(
                    std::cerr,
                    "ccg update: claim stolen mid-batch - "
                    "stopping; the thief owns the queue");
                // rollback 审计在回滚**之后**新开短事务写（回滚救不
                // 回它没包含的东西，独立事务的审计天然幸存——"回滚
                // 也不丢审计"）。对方记号补一次只读快照（=偷取者）；
                // 任何失败静默：审计绝不把优雅让位变成异常退出。
                try
                {
                    std::string                 thief;
                    std::int64_t                thief_pid = 0;
                    const cg::db::ClaimSnapshot now_snap =
                        store.claim_snapshot();
                    if (now_snap.has_claim)
                    {
                        thief = now_snap.holder;
                        thief_pid = now_snap.pid;
                    }
                    (void)store.log_coord_event(
                        cg::db::CoordEventInput{
                            .event = cg::db::CoordEvent::Rollback,
                            .actor_holder = holder,
                            .other_holder = thief,
                            .actor_pid = cg::util::platform::current_pid(),
                            .other_pid = thief_pid,
                            .reason = "mid-batch-heartbeat",
                            .detail = rollback_audit_detail(
                                tu_files.size(),
                                peek.files.size()),
                        });
                }
                catch (const std::exception&)
                {
                }
                claim_lost = true;
                return true;
            }
            store.set_meta("llvm_engine_path", corpus.engine.path);
            store.set_meta("llvm_version", corpus.engine.version);

            // 批后出队：覆盖集 ∩ 快照哈希未变。未跟踪条目按既有 note
            // 处理并从队列删除（否则 peek 永远返回它们）。
            cg::util::StringSet covered_fold;
            covered_fold.reserve(last.covered_files.size());
            for (const std::string& path : last.covered_files)
            {
                covered_fold.insert(fold_path(path));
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
                    input.tracked = false; // 未跟踪：直接出队
                    if (recheck_after_capture)
                    {
                        // 重查轮的拒收：按新 cdb 仍不在语料面
                        // （enqueue-reject 审计，detail 带重查标记
                        // 与库路径——误投当场留痕）。
                        (void)store.log_coord_event(
                            cg::db::CoordEventInput{
                                .event = cg::db::CoordEvent::EnqueueReject,
                                .actor_holder = std::format(
                                    "ccg-update:pid:{}",
                                    cg::util::platform::current_pid()),
                                .reason = "not-in-corpus",
                                .detail = recheck_reject_detail(f),
                            });
                    }
                    clear_inputs.push_back(std::move(input));
                    continue;
                }
                input.tracked = true;
                input.snapshot_hash = snap->second;
                input.covered = covered_fold.contains(fold_path(f));
                clear_inputs.push_back(std::move(input));
            }
            recheck_after_capture = false;
            // 当前哈希不再在事务外预计算：clear_covered 在自己的
            // IMMEDIATE 事务里按需重算，并在删除后复核、必要时立即重
            // 新入队，从而封住"读哈希 → DELETE"之间的编辑窗口。心跳也
            // 放在同一事务里：出队必须发生在仍持有租约的期间。
            store.clear_covered(clear_inputs, content_hash, holder, lease_ms);
            ++runs;
            return false;
        }

        auto UpdateQueueLoop::converge() -> void
        {
            // 收敛批：--drain 排空队列后，若快速批留下 dispatch_stale 标注
            // 则重跑一次完整 RTA/类型传播/dispatch（延迟收敛就是又一个 update
            // 批次： 同一声明、同一租约协议，只是这一批不解析
            // TU）。收敛中的新编辑仍
            // 在队列里留给下一个事件——这里只把已提交行带回一致。声明被偷时
            // 绝不收敛：窃取者拥有队列与本库的下一步。
            if (inv.drain && !claim_lost)
            {
                std::int64_t stale_dispatch = 0;
                try
                {
                    stale_dispatch = cg::util::parse_bounded(
                        store.meta("dispatch_stale"),
                        0);
                }
                catch (const std::exception&)
                {
                }
                if (stale_dispatch > 0)
                {
                    if (inv.verbose)
                    {
                        std::println(
                            std::cerr,
                            "ccg update: converging deferred dispatch "
                            "analysis ({} file{} stale)",
                            stale_dispatch,
                            stale_dispatch == 1 ? "" : "s");
                    }
                    cg::graph::IndexOptions conv_opt;
                    conv_opt.roots = corpus.roots;
                    conv_opt.progress = inv.verbose;
                    conv_opt.db_path = inv.db_path;
                    const cg::graph::IndexSummary conv =
                        cg::graph::converge_dispatch(store, conv_opt);
                    if (runs == 0)
                    {
                        last = conv;
                        runs = 1; // 纯收敛也是一次可报告的运行
                    }
                    else
                    {
                        last.dispatch_edges += conv.dispatch_edges;
                        last.dispatch_fallback_sites =
                            conv.dispatch_fallback_sites;
                        last.analysis_rounds += conv.analysis_rounds;
                        last.analysis_work_items += conv.analysis_work_items;
                        last.external_rta_hints = conv.external_rta_hints;
                        last.analysis_budget_exhausted =
                            last.analysis_budget_exhausted
                            || conv.analysis_budget_exhausted;
                        last.dispatch_stale_files = conv.dispatch_stale_files;
                    }
                }
            }
        }

        /**
         * @brief `ccg update` 的收尾报告：显式收尾运行审计，收集本会话的
         *        协调事件，按调用面输出 JSON 或文本摘要。
         */
        class UpdateReport
        {
        public:
            /** @brief 调用面。 */
            const Invocation& inv;
            /** @brief 会话：审计守卫、库与持有者记号都在其中。 */
            UpdateSession& session;
            /** @brief 队列循环的累计结果。 */
            const UpdateQueueLoop& loop;

            /** @brief 本会话的协调事件（JSON 数组的元素）。 */
            json::Array coord;
            /** @brief 本会话的协调事件条数。 */
            std::size_t coord_count = 0;

            UpdateReport(
                UpdateSession&         session_in,
                const UpdateQueueLoop& loop_in);

            /** @brief run-finish 审计赶在任何输出之前显式收尾。 */
            void finish_audit() const;

            /** @brief 输出摘要：JSON 带协调事件数组，否则输出文本。 */
            void emit();

        private:
            /** @brief 收集本会话的协调事件（按本进程的持有者记号过滤）。 */
            void collect_coord_events();
        };

        UpdateReport::UpdateReport(
            UpdateSession&         session_in,
            const UpdateQueueLoop& loop_in)
            : inv(session_in.inv), session(session_in), loop(loop_in)
        {
        }

        auto UpdateReport::finish_audit() const -> void
        {
            // run-finish 赶在输出之前显式收尾（带结果数据）——coordEvents
            // 数组因此能带上本会话的这对事件；被偷让位用 stolen 点名。
            session.run_audit->finish(
                loop.claim_lost ? "stolen" : "done",
                0,
                loop.runs > 0
                    ? static_cast<std::int64_t>(loop.last.covered_files.size())
                    : 0,
                std::format(
                    "{} run{}, claim_lost={}",
                    loop.runs,
                    loop.runs == 1 ? "" : "s",
                    loop.claim_lost));
        }

        auto UpdateReport::collect_coord_events() -> void
        {
            try
            {
                for (const cg::db::CoordEventRow& row :
                     session.store.coord_events_since(session.coord_since_ms))
                {
                    if (row.actor_holder != session.holder
                        && row.other_holder != session.holder)
                    {
                        continue;
                    }
                    ++coord_count;
                    json::Object e;
                    e.set("event", row.event);
                    e.set("actorHolder", row.actor_holder);
                    e.set("otherHolder", row.other_holder);
                    e.set("reason", row.reason);
                    e.set("tsMs", row.ts_ms);
                    e.set("detail", row.detail);
                    coord.add(std::move(e));
                }
            }
            catch (const std::exception&)
            {
            }
        }

        auto UpdateReport::emit() -> void
        {
            if (inv.json)
            {
                // 本会话协调事件（steal/rollback/orphan-recover，按本进程
                // 的 holder 记号过滤；enqueue-reject 的 actor 是钩子记号，
                // 属 hook status --json 的计数面）。
                collect_coord_events();
                if (loop.runs > 0)
                {
                    std::println(
                        "{}",
                        render::index_json(
                            loop.last,
                            loop.project_refresh_state.empty()
                                ? std::nullopt
                                : std::optional<
                                      std::pair<std::string, std::string>>(
                                      std::pair<std::string, std::string>{
                                          "projectRefresh",
                                          loop.project_refresh_state}),
                            std::make_optional(
                                std::make_pair(
                                    "coordEvents",
                                    std::move(coord)))));
                }
                else
                {
                    json::Object o;
                    o.set("updated", static_cast<std::int64_t>(0));
                    o.set("queued", static_cast<std::int64_t>(0));
                    if (!loop.project_refresh_state.empty())
                    {
                        o.set("projectRefresh", loop.project_refresh_state);
                    }
                    if (coord_count > 0)
                    {
                        o.set("coordEvents", std::move(coord));
                    }
                    std::println("{}", json::stringify(std::move(o)));
                }
            }
            else if (loop.runs > 0)
            {
                std::print("{}", render::index_text(loop.last, inv.db_path));
            }
            else if (!loop.project_refresh_state.empty())
            {
                // 纯联动轮（本批没有 TU 行）：结论行代替索引摘要（细节各行
                // 已在联动内部按状态打印到 stderr）。
            }
            else
            {
                std::println(
                    std::cerr,
                    "ccg update: nothing to do (queue empty)");
            }
        }

        /**
         * @brief `ccg update` 运行器。
         *
         * @internal
         * 一条连接管所有事：下方的短协调事务与引擎自己的批次事务在其上交错
         * （WAL 加武装的 busy timeout 使并发写者按序等待而非失败）。协调旋钮
         * （逐库 meta，`ccg config set`；schema 默认）：租约须超过最坏情况的
         * 单个批次（循环在批次间心跳），busy timeout 须等得过持有写锁的并发
         * 引擎批次。入队：一个短事务（INSERT .. DO NOTHING——同路径的并发
         * 入队是同一工作，PRIMARY KEY 折叠它）；busy timeout 覆盖并发引擎
         * 批次。取声明：一个短 IMMEDIATE 事务；落败不是等待——持有者把队列
         * 排空到空为止，该工作无论如何都会发生——毫秒之后、在获胜的进程里。
         * 持有者路径的语料身份来自数据库 meta（上次索引运行记录的编译数据
         * 库与项目根）；--compile-commands 只为本次运行覆盖编译数据库。无
         * 记录根（meta 记账之前的库、或内存草稿库）时从编译数据库目录（否则
         * 库自身目录）推导根。没有记录编译数据库的库与 `ccg index` 同样报错：
         * 更新无从知道语料旗标，绝不扫描兜底。引擎解析与索引尾部完全一致：
         * resolve_loaded_commands 为经典语料返回未准备引擎（只有模块路由顺路
         * 准备一个），故在此按文档化优先级（库钉 >
         * --llvm-root > $CCG_LLVM_ROOT > PATH）加载——在驱动器首次被询问
         * 之前，与 run_index_tail 相同。引擎纪律同索引尾部：开放存储的权威
         * 钉胜出，引擎身份变化强制全覆盖（世界观变化 = 无增量捷径）。折叠的
         * 被跟踪文件视图用于未跟踪种子提示（既非编译数据库主文件也非已索引
         * 文件的种子只能是尚无人包含的全新文件或笔误——点名它；这类条目在
         * 批后直接出队）。持有者循环（租约心跳循环）：每次迭代一个短
         * IMMEDIATE 事务（租约心跳 + peek 全部 pending_updates，不删除），
         * 随后在任何协调事务之外跑引擎批次；首次 peek 折入自己的文件——它们
         * 与任何人的入队方式相同，故恰有一条刷新路径。批次结束后的
         * clear_covered 是唯一出队点：覆盖集 ∩ 快照哈希未变。租约运行中途
         * 到期被偷时立即停：偷取者拥有队列，已落地的批次是幂等引擎运行。
         * 守卫在每个退栈路径释放声明（仅自己的行）。
         * 项目文件联动（实时变更队列协调）：peek 出的 .sln/.vcxproj/.props
         * 等行不走 TU 解析——经注册表反查（库 meta project_root +
         * .ccg/msbuild.json，在场才联动，天然平台中立）触发该配置的重采集：
         * 静默窗去抖（msbuild_refresh_debounce_ms）→ capture 锁探测 → 触发即
         * 出队 → 让位声明 → 派生 ccg msbuild（内部自带增量索引尾与失败保旧，
         * 空队列使它不再派生自己的收敛 drain）；失败把行重新入队，下一个事
         * 件重试。旧库永远是上一个完整好态，绝无半库。
         */
        inline auto run_update(const Invocation& inv) -> int
        {
            if (inv.db_path.empty())
            {
                throw std::runtime_error(
                    "ccg update needs a resolved database (dispatch resolves "
                    "the layout; a memory database cannot be coordinated "
                    "across processes)");
            }
            std::error_code ec;
            if (!fs::is_regular_file(fs::path{inv.db_path}, ec) || ec)
            {
                throw std::runtime_error(
                    std::format(
                        "cannot update database '{}': file not found (run "
                        "`ccg index` first; update refreshes an indexed "
                        "database)",
                        inv.db_path));
            }
            // 跨库并发时"看到一个 ccg.exe 不知道它在更新谁"的失认问题：
            // 启动即亮明目标库（stderr 不进注入信封——钩子派生路径的
            // stderr 一律经 capture_exec_timed 的临时文件，见派生点注释）。
            std::println(
                std::cerr,
                "ccg update: target database: {}",
                inv.db_path);

            UpdateSession session{inv};
            if (const std::optional<int> early = session.claim())
            {
                return *early;
            }
            if (const std::optional<int> early = session.test_injections())
            {
                return *early;
            }

            UpdateCorpus corpus{session.store, session.inv};
            corpus.load();
            corpus.sync_engine();
            corpus.rebuild_tracked();

            UpdateQueueLoop loop{session, corpus};
            loop.run();
            loop.converge();

            UpdateReport report{session, loop};
            report.finish_audit();
            report.emit();
            return 0;
        }

    } // namespace detail

} // namespace cg::cli
