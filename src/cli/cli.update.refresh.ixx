/**
 * @module cg.cli.update.refresh
 *
 * @brief `ccg update` 的项目文件行重采集联动管线：注册表反查、静默窗去抖、
 *        哈希门、采集互斥锁探测与派生采集。
 */
export module cg.cli.update.refresh;

import std;
import cg.util;
import cg.db.schema;
import cg.db.store;
import cg.msbuild.pipeline.registry;
import cg.msbuild.eval;
import cg.cli.parse.model;

export namespace cg::cli
{

    namespace detail
    {
        namespace fs = std::filesystem;

        // Clang64 23.1.8 在下面的函数体内首次实例化这个格式串时，
        // 会在 libc++ 的 basic_format_string::__handles_ 中崩溃。
        // 在命名空间作用域检查实际使用的格式串，无需启动时预热。
        inline constexpr std::format_string<std::size_t, const char*>
            refresh_unchanged_message =
                "ccg update: project refresh skipped - "
                "evaluation inputs unchanged since the last capture "
                "({} file{} watched)";

        /**
         * @brief 项目文件行重采集联动的参数面。
         *
         * @internal run_update 传给重采集管线各段的公共参数。content_hash
         * 复用宿主的哈希回调（与 TU 批的出队判定同一单点）：以模板参数
         * 收宿主的无状态 lambda，经引用传入，不做类型擦除；claim_lost 是
         * 引用出参——静默窗内声明被偷时置位，宿主的 peek 循环据此停轮，
         * 把队列交给偷取者。
         */
        template <typename Hash>
        struct ProjectRefreshArgs
        {
            cg::db::GraphStore& store;
            const Invocation&   inv;
            const std::string&  holder;
            std::int64_t        lease_ms;
            std::int64_t        refresh_debounce_ms;
            bool&               claim_lost;

            /** @brief 出队判定与哈希回调共用的内容哈希单点。 */
            const Hash& content_hash;
        };

        /**
         * @brief 无条件出队一组队列行（tracked=false 通道）。
         *
         * @internal 服务两类行：成功采集后的项目行（信号已被一次完整重
         * 采集消费）与联动无处可去的行（留着只会让 peek 永远返回它们）。
         * 与 TU 批的覆盖判定无关——那些行走 clear_covered 的快照复核
         * 通道。
         */
        template <typename Hash>
        auto dequeue_untracked(
            const ProjectRefreshArgs<Hash>& args,
            const std::vector<std::string>& which) -> void
        {
            std::vector<cg::db::PendingClearInput> clear;
            clear.reserve(which.size());
            for (const std::string& f : which)
            {
                clear.push_back(
                    cg::db::PendingClearInput{
                        .path = f,
                        .snapshot_hash = {},
                        .tracked = false});
            }
            args.store.clear_covered(
                clear,
                args.content_hash,
                args.holder,
                args.lease_ms);
        }

        /**
         * @brief 失败镜像重入队：把派生前已出队的项目行原样放回队列。
         *
         * @internal 保住"下一次事件重试"的联动语义——行在派生前删除
         * （见 spawn_capture_and_settle 的事务次序），失败路径把它们送
         * 回来。入队失败（库锁死等超时）时行已不可恢复地离开队列：如实
         * 告警，用户下一次保存该文件即自愈。
         */
        template <typename Hash>
        auto requeue_project_lines(
            const ProjectRefreshArgs<Hash>& args,
            const std::vector<std::string>& lines) -> void
        {
            try
            {
                args.store.enqueue_pending(lines);
            }
            catch (const std::exception&)
            {
                std::println(
                    std::cerr,
                    "ccg update: could not re-queue the project line{} after "
                    "the failed refresh",
                    lines.size() == 1 ? "" : "s");
            }
        }

        /**
         * @brief 把 peek 出的项目文件行映射到应重采集的配置目标。
         *
         * @internal 逐行调用 project_refresh_target_for（联动判定的唯一
         * 收口）：命中的行合并进一次重采集（同一配置），未命中的行（根
         * 外属性文件等）由调用方按未跟踪出队。目标取首个命中——多行命中
         * 同一配置目录时一次采集覆盖全部。
         *
         * @param registry 已加载的注册表。
         * @param project_root 项目根（正斜杠、规范化）。
         * @param inv 调用面（配置名参与注册表条目匹配）。
         * @param lines peek 出的项目文件行。
         * @param matched 命中的行（出参，按输入序）。
         * @param unmatched 未命中的行（出参，按输入序）。
         *
         * @return 命中时给出目标配置；全部未命中时为 nullopt。
         */
        [[nodiscard]]
        auto match_refresh_lines(
            const cg::msbuild::Registry&    registry,
            const std::string&              project_root,
            const Invocation&               inv,
            const std::vector<std::string>& lines,
            std::vector<std::string>&       matched,
            std::vector<std::string>&       unmatched)
            -> std::optional<cg::msbuild::ProjectRefreshTarget>
        {
            std::optional<cg::msbuild::ProjectRefreshTarget> target;
            for (const std::string& line : lines)
            {
                auto candidate = cg::msbuild::project_refresh_target_for(
                    registry,
                    project_root,
                    inv.config_name,
                    line);
                if (candidate.has_value())
                {
                    matched.push_back(line);
                    if (!target.has_value())
                    {
                        target = std::move(candidate);
                    }
                }
                else
                {
                    unmatched.push_back(line);
                }
            }
            return target;
        }

        /**
         * @brief 静默窗去抖：等队列静默或到达硬上限后再发起重采集。
         *
         * @internal 期间的新行入队会重置窗口（IDE 连发保存在窗口内合并
         * 进同一次采集），租约照常心跳；30 秒硬上限后照发（宁可多采集，
         * 绝不丢事件）。心跳 peek 发现声明被偷时置 args.claim_lost 并返
         * 回 false——队列归偷取者，调用方以 "yielded" 让外层停轮。
         *
         * @return true = 窗口已过，可继续联动；false = 声明被偷，须让位。
         */
        template <typename Hash>
        [[nodiscard]]
        auto wait_quiet_window(
            const ProjectRefreshArgs<Hash>& args,
            const std::vector<std::string>& lines) -> bool
        {
            const auto window_start = std::chrono::steady_clock::now();
            auto       quiet_since = window_start;
            std::vector<std::string> queue_face = lines;
            for (;;)
            {
                const auto now = std::chrono::steady_clock::now();
                if (now - window_start >= std::chrono::seconds{30}
                    || now - quiet_since >= std::chrono::milliseconds{
                           args.refresh_debounce_ms})
                {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{250});
                const cg::db::PendingPeek beat =
                    args.store.peek_pending(args.lease_ms, args.holder);
                if (beat.claim_lost)
                {
                    std::println(
                        std::cerr,
                        "ccg update: claim stolen during the refresh "
                        "debounce - stopping; the new holder continues");
                    args.claim_lost = true;
                    return false;
                }
                if (beat.files != queue_face)
                {
                    quiet_since = now;
                    queue_face = beat.files;
                }
            }
            return true;
        }

        /**
         * @brief 哈希门：求值输入快照与当前输入全等则本次事件可被现有
         *        语料吸收。
         *
         * @internal 与求值通道成对，插在静默窗之后、capture 锁探测之前：
         * 重采前先问"求值输入变没变"。快照由成功求值采集的尾部写回
         * （import 闭包是求值腿的免费产物）；读侧全等 = 本次事件已被现有
         * 语料覆盖——吸收行、跳过重采（IDE 保存未落实质变化是联动事件的
         * 大多数形态）。任何不等（无快照/文件哈希变/环境身份变/坏行）按
         * "变"处理，走既有采集联动。msbuild/cl 的"当前值"口径 = 下一轮
         * 采集的发现缓存会复用的注册表路径——与采集侧同一决策面，不会出
         * 现"门说变、采集却复用旧路径"的门-采集失配循环。
         *
         * @return true = 全等（调用方吸收行并跳过重采）；false = 有差异
         *         或无快照（继续既有采集联动）。
         */
        template <typename Hash>
        [[nodiscard]]
        auto refresh_snapshot_absorbs(
            const ProjectRefreshArgs<Hash>&          args,
            const cg::msbuild::Registry&             registry,
            const std::string&                       project_root,
            const cg::msbuild::ProjectRefreshTarget& target) -> bool
        {
            const auto snapshot = cg::msbuild::eval::load_refresh_snapshot(
                cg::msbuild::eval::refresh_snapshot_path(
                    project_root,
                    target.stem));
            if (!snapshot.has_value())
            {
                return false;
            }
            const auto entry = std::ranges::find(
                registry.entries,
                target.stem,
                &cg::msbuild::RegistryEntry::name);
            if (entry == registry.entries.end())
            {
                return false;
            }
            const std::string mismatch =
                cg::msbuild::eval::refresh_snapshot_unchanged(
                    *snapshot,
                    entry->msbuild,
                    entry->cl,
                    cg::msbuild::eval::vc_targets_dir_of(
                        cg::msbuild::eval::vs_root_of(entry->msbuild)));
            if (mismatch.empty())
            {
                if (args.inv.verbose)
                {
                    std::println(
                        std::cerr,
                        refresh_unchanged_message,
                        snapshot->files.size(),
                        snapshot->files.size() == 1 ? "" : "s");
                }
                return true;
            }
            if (args.inv.verbose)
            {
                std::println(
                    std::cerr,
                    "ccg update: refresh snapshot mismatch - {}",
                    mismatch);
            }
            return false;
        }

        /** @brief 派生采集的联动结论。 */
        struct CaptureSettle
        {
            /** @brief 联动结论串："busy" / "failed" / "captured"。 */
            std::string outcome;
            /** @brief 成功采集置位：语料与跟踪集需调用方重载。 */
            bool corpus_stale = false;
        };

        /**
         * @brief 派生同步采集子进程并按结局分账（出队 → 让位 → 派生）。
         *
         * @internal 事务次序（不可重排）：①触发即出队（宁可重入队也不丢
         * 事件）——项目行在派生前删除、任何失败路径原样入队回来。两个理
         * 由：采集子进程的索引尾看到非空队列会派生自己的 --drain 收敛进
         * 程（coord_drain_pending），那个进程会抢走声明并对同一行再跑一
         * 轮幂等采集——空队列让每个事件恰好一轮采集；子进程退出后不再
         * 需要重取声明（声明已让位，外层 peek 以 claim_lost 自然停轮，
         * 队列的未来归下一个事件）。出队到派生之间的进程崩溃是毫秒级残
         * 余窗口（与既有"读哈希 → DELETE"窗口同级），用户再保存一次即
         * 自愈。②让位声明——采集子进程的索引提交段按 update_claim 排队
         * 等待（Coordination::wait 默认开），持有者不放手必然互等；守卫
         * 仍然在场：析构时的二次释放按持有者匹配，删不到别人的行。③派生
         * 同步采集（同步等待、超时放手不杀）——成功与否由退出码判定，失
         * 败保旧由 msbuild 侧兜底（非 exec 类失败不写 cdb、库一行不动、
         * 退出 1），本侧只决定队列行的去留。
         *
         * @param matched 命中的项目行（在本函数内出队，失败时重入队）。
         *
         * @return 联动结论："busy"（未启动/超时让行，行已重入队）、
         *         "failed"（退出码非零，行已重入队、库保旧）、
         *         "captured"（成功，行已消费，声明已让位；corpus_stale
         *         置位，语料与跟踪集的重载由调用方执行——那是宿主的语
         *         料重载设施）。
         */
        template <typename Hash>
        [[nodiscard]]
        auto spawn_capture_and_settle(
            const ProjectRefreshArgs<Hash>&          args,
            const cg::msbuild::ProjectRefreshTarget& target,
            const std::vector<std::string>&          matched) -> CaptureSettle
        {
            dequeue_untracked(args, matched);
            args.store.release_update(args.holder);

            const fs::path ccg = cg::util::platform::executable_path();
            const std::vector<std::string> capture_args{
                "msbuild",
                target.solution,
                "--config",
                target.configuration,
                "--platform",
                target.platform,
                "-o",
                args.inv.layout_root};
            const auto refresh_start = std::chrono::steady_clock::now();
            const cg::util::platform::TimedExecResult child =
                cg::util::platform::capture_exec_timed(
                    ccg,
                    capture_args,
                    std::chrono::minutes{30});
            const auto refresh_secs =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - refresh_start)
                    .count();
            if (!child.started)
            {
                requeue_project_lines(args, matched);
                std::println(
                    std::cerr,
                    "ccg update: could not spawn the capture subprocess - the "
                    "queued project line{} stay{} for the next event",
                    matched.size() == 1 ? "" : "s",
                    matched.size() == 1 ? "s" : "");
                return {.outcome = "busy"};
            }
            if (args.inv.verbose || child.exit_code != 0)
            {
                std::println(
                    std::cerr,
                    "ccg update: project refresh (ccg msbuild {} --config {} "
                    "--platform {}) exited {} in {} ms",
                    target.solution,
                    target.configuration,
                    target.platform,
                    child.exit_code,
                    refresh_secs);
            }
            if (child.timed_out)
            {
                requeue_project_lines(args, matched);
                std::println(
                    std::cerr,
                    "ccg update: project refresh still running after 30 min "
                    "- detached; the queued line{} stay{} for the next event",
                    matched.size() == 1 ? "" : "s",
                    matched.size() == 1 ? "s" : "");
                return {.outcome = "busy"};
            }
            if (child.exit_code != 0)
            {
                requeue_project_lines(args, matched);
                std::println(
                    std::cerr,
                    "ccg update: project refresh failed (exit {}); the "
                    "database keeps the previous corpus - the queued line{} "
                    "stay{} for the next event",
                    child.exit_code,
                    matched.size() == 1 ? "" : "s",
                    matched.size() == 1 ? "s" : "");
                return {.outcome = "failed"};
            }

            // 成功：新 TU 已由子进程的索引尾增量入库。声明已让位——不再
            // 重取，外层 peek 以 claim_lost 停轮，把队列的未来（窗口内的
            // TU 编辑等）交给下一个事件/持有者。语料重载由调用方按
            // corpus_stale 执行：若下一轮 peek 恰好抢回声明，未跟踪判定
            // 必须基于新语料。
            std::println(
                std::cerr,
                "ccg update: project files re-captured - corpus refreshed "
                "({} file{}, {} ms)",
                matched.size(),
                matched.size() == 1 ? "" : "s",
                refresh_secs);
            return {.outcome = "captured", .corpus_stale = true};
        }

        /** @brief 项目联动管线的结论。 */
        struct ProjectRefreshOutcome
        {
            /** @brief 联动结论串（六值协议，见 refresh_project_files）。 */
            std::string outcome;
            /** @brief 成功采集置位：语料与跟踪集需调用方重载。 */
            bool corpus_stale = false;
        };

        /**
         * @brief 项目文件行的重采集联动管线（编排入口）。
         *
         * @internal 注册表反查（平台中立门）→ 静默窗去抖 → 哈希门（求值
         * 输入全等即吸收）→ capture 锁探测 → 触发即出队 → 让位声明 →
         * 派生 ccg msbuild（其内部自带 run_index_tail 增量索引与失败保
         * 旧）；失败把行重新入队。返回联动结论（六值逐字是协议，JSON/
         * 注入面按串分类）：
         * - "captured"：重采集完成，行已消费；声明已让位，外层 peek 以
         *   claim_lost 停轮；corpus_stale 置位，调用方据此重载语料与
         *   跟踪面；
         * - "skipped-unchanged"：哈希门吸收——快照与当前输入全等，行出
         *   队、不派生采集，声明未让；
         * - "untracked"：联动无处可去，行按未跟踪出队；
         * - "busy"：行保留待下一事件（互斥锁活/子进程未启动/超时让行）；
         * - "failed"：采集失败，行重新入队，库保旧态；
         * - "yielded"：静默窗内声明被偷，claim_lost 已置，外层停轮。
         *
         * @param lines peek 出的项目文件行。
         *
         * @return 联动结论（六值之一，见上）。
         */
        template <typename Hash>
        [[nodiscard]]
        auto refresh_project_files(
            const ProjectRefreshArgs<Hash>& args,
            const std::vector<std::string>& lines) -> ProjectRefreshOutcome
        {
            // 注册表反查的第一权威是库 meta 的 project_root（msbuild 索
            // 引运行写入 sln 所在目录）；无根/无注册表 = 联动无处可去，
            // 按未跟踪出队避免队列永久堆积（非 Windows 天然走此分支——
            // 注册表从不存在，项目文件事件不触发任何采集）。
            const auto        recorded_root = args.store.meta("project_root");
            const std::string project_root =
                recorded_root.has_value() ? cg::util::norm_path(*recorded_root)
                                          : std::string{};
            if (project_root.empty())
            {
                std::println(
                    std::cerr,
                    "ccg: note: {} project file{} seen but the database "
                    "records no project root - treated as untracked (nothing "
                    "to refresh)",
                    lines.size(),
                    lines.size() == 1 ? "" : "s");
                dequeue_untracked(args, lines);
                return {.outcome = "untracked"};
            }
            const std::string registry_path =
                project_root + "/.ccg/msbuild.json";
            const auto registry = cg::msbuild::load_registry(registry_path);
            if (!registry.has_value())
            {
                std::println(
                    std::cerr,
                    "ccg: note: {} project file{} seen but no msbuild "
                    "registry exists at {} - treated as untracked (nothing "
                    "to refresh)",
                    lines.size(),
                    lines.size() == 1 ? "" : "s",
                    registry_path);
                dequeue_untracked(args, lines);
                return {.outcome = "untracked"};
            }
            std::vector<std::string> matched;
            std::vector<std::string> unmatched;
            const auto               target = match_refresh_lines(
                *registry,
                project_root,
                args.inv,
                lines,
                matched,
                unmatched);
            if (!unmatched.empty())
            {
                std::println(
                    std::cerr,
                    "ccg: note: {} project file{} outside the registered "
                    "solution tree - treated as untracked",
                    unmatched.size(),
                    unmatched.size() == 1 ? "" : "s");
                dequeue_untracked(args, unmatched);
            }
            if (!target.has_value())
            {
                return {.outcome = "untracked"};
            }
            if (args.inv.verbose)
            {
                std::println(
                    std::cerr,
                    "ccg update: project file{} -> re-capture {} ({}|{})",
                    matched.size() == 1 ? "" : "s",
                    target->stem,
                    target->configuration,
                    target->platform);
            }
            if (!wait_quiet_window(args, lines))
            {
                return {.outcome = "yielded"};
            }
            if (refresh_snapshot_absorbs(
                    args,
                    *registry,
                    project_root,
                    *target))
            {
                dequeue_untracked(args, matched);
                return {.outcome = "skipped-unchanged"};
            }

            // capture 互斥只读探测：真锁由采集执行方（ccg msbuild）获取
            // 并持有到翻译/索引/注册表全部完成；这里只问"是否有人在跑"。
            const std::string capture_lock_path = project_root
                                                  + "/.ccg/msbuild/capture-"
                                                  + target->stem + ".lock";
            if (cg::util::platform::file_lock_held_by_live_process(
                    fs::path{capture_lock_path},
                    900'000))
            {
                std::println(
                    std::cerr,
                    "ccg update: project refresh deferred - another capture "
                    "is running for {} (lock {} is live); the queued line{} "
                    "stays for the next event",
                    target->stem,
                    capture_lock_path,
                    matched.size() == 1 ? "" : "s");
                return {.outcome = "busy"};
            }
            const CaptureSettle settled =
                spawn_capture_and_settle(args, *target, matched);
            return {
                .outcome = std::move(settled.outcome),
                .corpus_stale = settled.corpus_stale};
        }

    } // namespace detail

} // namespace cg::cli
