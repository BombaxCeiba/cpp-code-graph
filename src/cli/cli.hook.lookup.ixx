/**
 * @module cg.cli.hook.lookup
 *
 * @brief 搜索前钩子受限正则查询的"启动器加工进程"协议：启动器、工作进程的
 *        协议、搜索后钩子的记录分支，以及假工作进程的测试注入缝。
 *
 * @internal
 * 宽正则在大库上要跑几百毫秒到几秒，而搜索工具要等搜索前钩子退出才开始。
 * 于是搜索前钩子只在正则路径上改当启动器：把请求（模式原文、路径过滤串）
 * 作为一行写进钩子库的记录表（票），派一个工作进程去查，自己最多等一段时
 * 间；工作进程算完把要注入的文本写回同一行（记录）。按时结束就认领、注入；
 * 超时就直接返回、什么都不删，由搜索后钩子读到记录后认领、注入（补送）。
 * 认领是钩子库里一条只把状态从 1 改成 2 的更新语句，影响一行才算认领到，
 * 两个出口用的是同一条语句，所以绝不会注入两次；启动器超时什么都不删、工
 * 作进程只在票还在时写记录，所以绝不会提前消费。
 * 钩子库忙、打不开、结构版本比自己新、文件损坏时：启动器按"票写不出"处
 * 理，回原地查询；搜索后钩子的记录分支直接返回；两边都不删库。
 * 算文本与发送两件事留在钩子单元里，经回调交给这里，协议的每一步都能单独
 * 做单元测试；本单元不导入钩子单元。开关与时限都能用环境变量改，生产环
 * 境都不设；每个钩子进程里它们各读一两次，所以每次都读、不缓存。
 */
export module cg.cli.hook.lookup;

import std;
import cg.util;
import cg.util.cstd;
import cg.db.hookjournal;
import cg.cli.layout;

export namespace cg::cli::detail::lookup
{
    namespace hj = cg::db::hookjournal;
    namespace plat = cg::util::platform;
    namespace json = cg::util::json;
    namespace cstd = cg::util::cstd;
    namespace fs = std::filesystem;

    using Ms = std::chrono::milliseconds;

    // -----------------------------------------------------------------------
    // 环境变量的两条读法（钩子单元的开关函数也经这里读）
    // -----------------------------------------------------------------------

    /** @brief 读取毫秒环境变量；缺失或非法时用回退值。 */
    [[nodiscard]]
    inline auto env_millis(const char* name, Ms fallback) -> Ms
    {
        if (const auto env = cg::util::cstd::get_env(name))
        {
            const long long ms = std::atoll(env->c_str());
            if (ms >= 0)
            {
                return Ms{ms};
            }
        }
        return fallback;
    }

    /**
     * @brief 环境变量三态开关的取值："1" 为真、"0" 为假，未设置或任何其
     *        它值（含空串、垃圾值）回落调用方给的默认值。
     *
     * @internal 每次调用都读环境变量，不做缓存：本单元的开关在一个进程里
     *           只读一两次，用例又要在一个进程里翻它的取值。
     */
    [[nodiscard]]
    inline auto env_switch_enabled(const char* name, bool default_enabled)
        -> bool
    {
        const auto env = cg::util::cstd::get_env(name);
        if (env.has_value())
        {
            if (*env == "1")
            {
                return true;
            }
            if (*env == "0")
            {
                return false;
            }
        }
        return default_enabled;
    }

    // -----------------------------------------------------------------------
    // 开关与时限（生产环境都不设这些变量）
    // -----------------------------------------------------------------------

    /** @brief 回到单进程的关闭开关（环境变量 CCG_PRETOOLUSE_LOOKUP_WORKER）：
     *        "0" 完全回到单进程，未设置或其它值都开着。 */
    [[nodiscard]]
    inline auto worker_enabled() -> bool
    {
        return env_switch_enabled("CCG_PRETOOLUSE_LOOKUP_WORKER", true);
    }

    /** @brief 启动器等工作进程的上限（环境变量 CCG_HOOK_LOOKUP_WAIT_MS）。 */
    [[nodiscard]]
    inline auto launch_wait() -> Ms
    {
        return env_millis("CCG_HOOK_LOOKUP_WAIT_MS", Ms{300});
    }

    /** @brief 搜索后钩子等待上限的封顶（环境变量
     *        CCG_HOOK_LOOKUP_POST_WAIT_MS）。 */
    [[nodiscard]]
    inline auto post_wait_cap() -> Ms
    {
        return env_millis("CCG_HOOK_LOOKUP_POST_WAIT_MS", Ms{1500});
    }

    /** @brief 工作进程的总预算（环境变量 CCG_HOOK_LOOKUP_WORKER_BUDGET_MS）：
     *        经两个预算变量交给工作进程，它的放弃线是总预算减查询余量。 */
    [[nodiscard]]
    inline auto worker_budget() -> Ms
    {
        return env_millis("CCG_HOOK_LOOKUP_WORKER_BUDGET_MS", Ms{5000});
    }

    /** @brief 轮询间隔（环境变量 CCG_HOOK_LOOKUP_POLL_MS），至少 1 毫秒。 */
    [[nodiscard]]
    inline auto poll_interval() -> Ms
    {
        return std::max(env_millis("CCG_HOOK_LOOKUP_POLL_MS", Ms{5}), Ms{1});
    }

    /** @brief 等工作进程时在它自己的放弃线之外多给的余量：进程从创建到
     *        退出还有一段固定开销。 */
    inline constexpr Ms WORKER_GRACE{200};

    /** @brief 把工具调用编号截成记录表的键。 */
    [[nodiscard]]
    inline auto key_of(std::string_view tool_use_id) -> std::string_view
    {
        return tool_use_id.substr(0, hj::lookup_key_max);
    }

    // -----------------------------------------------------------------------
    // 结局与分支
    // -----------------------------------------------------------------------

    /** @brief 启动器的三个结局。 */
    enum class LaunchOutcome
    {
        done,     ///< 已经发送，或认领输给了别人、什么都不动
        fallback, ///< 没走成启动器：调用方回原地查询
        piggyback ///< 票已处理、结果晚到或没有：调用方走静默出口
    };

    /** @brief 搜索后钩子要不要走记录分支。 */
    enum class RecordBranch
    {
        none,    ///< 不是搜索类工具：照常走编辑流程
        success, ///< 搜索类工具跑完（事件 PostToolUse）
        failure  ///< 搜索类工具失败（事件 PostToolUseFailure）
    };

    /** @brief 四种搜索工具：它们跑完之后搜索后钩子要去看记录。表内拼写
     *        只写 Claude Code 的正字法，比较经 ASCII 大小写折叠——MiniMax
     *        Code 等宿主用小写原生名发同族工具，分发结果不受拼写差异影响。 */
    inline constexpr std::string_view search_tools[] =
        {"Grep", "Bash", "PowerShell", "Search"};

    /** @brief 工具名是不是四种搜索工具之一（ASCII 大小写不敏感）。 */
    [[nodiscard]]
    inline auto is_search_tool(std::string_view tool) -> bool
    {
        return std::ranges::any_of(
            search_tools,
            [&](std::string_view known)
            { return cg::util::ascii_iequals(tool, known); });
    }

    /** @brief 读负载根对象的一个字符串成员；缺失或不是字符串带回空。 */
    [[nodiscard]]
    inline auto string_member(const json::ValueView& root, std::string_view key)
        -> std::string_view
    {
        const auto value = root.get(key);
        if (!value.has_value() || !value->is_string())
        {
            return {};
        }
        return *value->as_string();
    }

    /**
     * @brief 按事件名与工具名判分支：工具是四种搜索工具之一时，事件
     *        PostToolUseFailure 是失败、PostToolUse 是成功，其余都不是。
     */
    [[nodiscard]]
    inline auto record_branch_of(const json::ValueView& root) -> RecordBranch
    {
        if (!is_search_tool(string_member(root, "tool_name")))
        {
            return RecordBranch::none;
        }
        const std::string_view event = string_member(root, "hook_event_name");
        if (event == "PostToolUseFailure")
        {
            return RecordBranch::failure;
        }
        return event == "PostToolUse" ? RecordBranch::success
                                      : RecordBranch::none;
    }

    /** @brief 信封里写的事件名：宿主按事件名校验信封，所以用负载里的那一
     *        个拼写（只认这两个）。 */
    [[nodiscard]]
    constexpr auto envelope_event_of(RecordBranch branch) noexcept
        -> std::string_view
    {
        return branch == RecordBranch::failure ? "PostToolUseFailure"
                                               : "PostToolUse";
    }

    // -----------------------------------------------------------------------
    // 认领并发送（启动器与搜索后钩子共用的唯一出口）
    // -----------------------------------------------------------------------

    /**
     * @brief 认领一条就绪的记录并发送，发出之后删行（尽力而为）。
     *
     * @internal
     * 认领不到（影响零行）什么都不动，带回假；钩子库出错按错误带回。发送
     * 的可调用对象形参是事件名与文本。
     */
    template <typename Emit>
    auto claim_and_emit(
        hj::Journal&     journal,
        std::string_view key,
        std::string_view event,
        Emit&            emit) -> std::expected<bool, hj::Error>
    {
        const auto text =
            journal.lookup_claim(key, hj::claimant_token(), cstd::epoch_ms());
        if (!text)
        {
            return std::unexpected{text.error()};
        }
        if (!text->has_value())
        {
            return false;
        }
        emit(event, **text);
        static_cast<void>(journal.lookup_delete_row(key));
        return true;
    }

    // -----------------------------------------------------------------------
    // 派生与假工作进程
    // -----------------------------------------------------------------------

    /**
     * @brief 以 args 运行本可执行文件，最多等 timeout：启动器派工作进程与
     *        钩子单元派更新子进程共用这一处。
     *
     * @internal
     * 拒收带双引号的参数（启动器的请求走票，命令行上只有动作名、键与库位
     * 置）；可执行文件位置取不到或参数带引号时结果按"没起来"带回。句柄白
     * 名单没建立起来时在标准错误上留一行提示；子进程的标准错误在它结束时
     * 转回本进程。限时等待的调用本身失败（既没退出也没超时）时结果里退出
     * 码留 -1，调用方按超时处理。
     */
    [[nodiscard]]
    inline auto run_self_timed(const std::vector<std::string>& args, Ms timeout)
        -> plat::TimedExecResult
    {
        const fs::path exe = plat::executable_path();
        if (exe.empty())
        {
            return {};
        }
        for (const std::string& arg : args)
        {
            if (arg.find('"') != std::string::npos)
            {
                return {};
            }
        }
        plat::TimedExecResult result =
            plat::capture_exec_timed(exe, args, timeout);
        if (result.started && !result.restricted_handles)
        {
            std::println(
                std::cerr,
                "ccg: note: child handle whitelist unavailable - "
                "fell back to inherited-handle mode");
        }
        if (!result.err.empty())
        {
            std::print(std::cerr, "{}", result.err);
        }
        return result;
    }

    /** @brief 假工作进程注入缝的取值（环境变量
     *        CCG_HOOK_TEST_LOOKUP_WORKER）。 */
    enum class FakeWorker
    {
        ontime, ///< 按时结束、退出码零，并经钩子库写一份记录
        late,   ///< 超时，结果里带假进程号
        crash,  ///< 按时结束、退出码三
        silent, ///< 按时结束、退出码零，并删票
        nostart ///< 没起来
    };

    /**
     * @brief 测试注入：让启动器不真的派生，改由缝回报五种结局之一。
     *
     * @internal
     * 生产路径绝不设置该变量。单元测试二进制不是 ccg，派生它只会递归跑测
     * 试，所以假工作进程直接用启动器手里那条连接写记录或删票。
     */
    [[nodiscard]]
    inline auto fake_worker_mode() -> std::optional<FakeWorker>
    {
        const auto env = cstd::get_env("CCG_HOOK_TEST_LOOKUP_WORKER");
        if (!env.has_value())
        {
            return std::nullopt;
        }
        if (*env == "ontime")
        {
            return FakeWorker::ontime;
        }
        if (*env == "late")
        {
            return FakeWorker::late;
        }
        if (*env == "crash")
        {
            return FakeWorker::crash;
        }
        if (*env == "silent")
        {
            return FakeWorker::silent;
        }
        if (*env == "nostart")
        {
            return FakeWorker::nostart;
        }
        return std::nullopt;
    }

    /** @brief 假工作进程写下的记录文本，用例据它核对发送的内容。 */
    inline constexpr std::string_view fake_worker_text =
        "[ccg] fake lookup worker text";

    /** @brief 假工作进程的进程号：一个不会是活进程的大数，搜索后钩子据
     *        此把票当作"工作进程已退出"。 */
    inline constexpr std::int64_t fake_worker_pid = 2'000'000'000;

    /** @brief 假工作进程按缝的取值动手：写记录、删票，或只回报结局。 */
    [[nodiscard]]
    inline auto run_fake_worker(
        FakeWorker       mode,
        hj::Journal&     journal,
        std::string_view key) -> plat::TimedExecResult
    {
        plat::TimedExecResult result;
        switch (mode)
        {
        case FakeWorker::ontime:
            static_cast<void>(
                journal.lookup_finish(key, fake_worker_text, cstd::epoch_ms()));
            result.started = true;
            result.exit_code = 0;
            break;
        case FakeWorker::late:
            result.started = true;
            result.timed_out = true;
            result.child_pid = fake_worker_pid;
            break;
        case FakeWorker::crash:
            result.started = true;
            result.exit_code = 3;
            break;
        case FakeWorker::silent:
            static_cast<void>(journal.lookup_discard_ticket(key));
            result.started = true;
            result.exit_code = 0;
            break;
        case FakeWorker::nostart:
            break;
        }
        return result;
    }

    // -----------------------------------------------------------------------
    // 启动器
    // -----------------------------------------------------------------------

    /**
     * @brief 启动器：写票、派生、限时等待、认领或脱离。
     *
     * @internal
     * 步骤：开关与键的核对 → 开钩子库（带建、不重建，补建表；坏库原样报
     * 错，等于票写不出）→ 写票 → 派生工作进程（外面套两个环境变量守
     * 卫，把工作进程的预算交下去）→ 票还在就补写进程号 → 按时结束且退出
     * 码零就读行、认领、发送、删行；超时什么都不删；崩溃删票；没起来删
     * 票、回原地。开库那条连接一直用到函数末尾：语句都是自动提交的，等
     * 待期间不持任何锁，不挡工作进程写记录。钩子库的任何错误都只落到三
     * 个结局之一，不抛、不打印（超时那一行诊断除外，它在标准错误上，宿
     * 主不显示）。
     * @param remaining 本进程的绝对截止余量：等待时长取它与配置的上限二者
     *                  的小者，不为正就回原地。
     * @param emit      发送的可调用对象，形参是事件名与文本。
     */
    template <typename Emit>
    auto launch(
        const LayoutChoice& choice,
        std::string_view    tool_use_id,
        std::string_view    pattern,
        std::string_view    path_filter,
        Ms                  remaining,
        Emit&&              emit) -> LaunchOutcome
    {
        if (!worker_enabled())
        {
            return LaunchOutcome::fallback;
        }
        const std::string key{key_of(tool_use_id)};
        const Ms          wait = std::min(launch_wait(), remaining);
        if (key.empty() || wait <= Ms{0})
        {
            return LaunchOutcome::fallback;
        }
        auto journal =
            hj::Journal::open_for_lookup(layout::hook_db_for(choice.db));
        if (!journal)
        {
            return LaunchOutcome::fallback;
        }
        const hj::LookupRequest request{
            .key = key,
            .pattern = pattern,
            .path_filter = path_filter};
        if (!journal->lookup_put_ticket(request, cstd::epoch_ms()))
        {
            return LaunchOutcome::fallback;
        }
        const std::vector<std::string> args{
            "hook",
            "lookupworker",
            key,
            "-o",
            choice.root,
            "--config",
            choice.config};
        plat::TimedExecResult result;
        if (const auto fake = fake_worker_mode(); fake.has_value())
        {
            result = run_fake_worker(*fake, *journal, key);
        }
        else
        {
            const cstd::ScopedEnv total_budget{
                "CCG_HOOK_TOTAL_BUDGET_MS",
                std::format("{}", worker_budget().count())};
            const cstd::ScopedEnv post_reserve{"CCG_HOOK_POST_RESERVE_MS", "0"};
            result = run_self_timed(args, wait);
        }
        if (!result.started)
        {
            static_cast<void>(journal->lookup_discard_ticket(key));
            return LaunchOutcome::fallback;
        }
        if (result.child_pid > 0)
        {
            static_cast<void>(
                journal->lookup_set_worker_pid(key, result.child_pid));
        }
        // 超时，或者派生成了却取不到退出码（平台原语的第三态）：都按超时。
        if (result.timed_out || result.exit_code < 0)
        {
            std::println(
                std::cerr,
                "ccg hook: lookup worker still running after {} ms - "
                "detached; a later hook delivers the result",
                wait.count());
            return LaunchOutcome::piggyback;
        }
        if (result.exit_code != 0)
        {
            static_cast<void>(journal->lookup_discard_ticket(key));
            return LaunchOutcome::piggyback;
        }
        const auto row = journal->lookup_read(key);
        // 读出错、工作进程静默已删票、或搜索后钩子已经送出：都走静默出口。
        if (!row || !row->has_value())
        {
            return LaunchOutcome::piggyback;
        }
        if ((*row)->kind == hj::LookupKind::ticket)
        {
            static_cast<void>(journal->lookup_discard_ticket(key));
            return LaunchOutcome::piggyback;
        }
        if ((*row)->kind == hj::LookupKind::claimed)
        {
            return LaunchOutcome::done;
        }
        const auto claimed = claim_and_emit(*journal, key, "PreToolUse", emit);
        return claimed.has_value() ? LaunchOutcome::done
                                   : LaunchOutcome::piggyback;
    }

    // -----------------------------------------------------------------------
    // 工作进程的协议
    // -----------------------------------------------------------------------

    /**
     * @brief 工作进程的协议：读票、算文本、写记录或删票。
     *
     * @internal
     * 按读写、不建打开钩子库（库不存在就什么都不做）；票不在或已不是票就
     * 退出。算文本的回调抛出的任何异常都当静默，带回空文本也当静默。不往
     * 标准输出写任何东西。工作进程的总预算与预留由启动器经环境变量交下来，
     * 回调里的截止探针据此在放弃线上放弃。
     * @param compute 算文本的可调用对象，形参是模式与路径过滤串，带回要注
     *                入的文本，空值表示静默。
     */
    template <typename Compute>
    auto worker_run(
        const LayoutChoice& choice,
        std::string_view    tool_use_id,
        Compute&&           compute) -> void
    {
        const std::string key{key_of(tool_use_id)};
        if (key.empty())
        {
            return;
        }
        auto journal =
            hj::Journal::open_for_read(layout::hook_db_for(choice.db));
        if (!journal)
        {
            return;
        }
        const auto row = journal->lookup_read(key);
        if (!row || !row->has_value() || (*row)->kind != hj::LookupKind::ticket)
        {
            return;
        }
        std::optional<std::string> text;
        try
        {
            text = compute((*row)->pattern, (*row)->path_filter);
        }
        catch (...)
        {
            text.reset();
        }
        static_cast<void>(journal->lookup_finish(
            key,
            text.has_value() ? std::string_view{*text} : std::string_view{},
            cstd::epoch_ms()));
    }

    // -----------------------------------------------------------------------
    // 搜索后钩子的记录分支
    // -----------------------------------------------------------------------

    /**
     * @brief 搜索后钩子的记录分支：读到记录就认领、注入、删行；只有票就限
     *        量轮询，到上限删票。不捎带摘要。
     *
     * @internal
     * 按读写、不建打开：库不存在、打不开、结构版本比自己新、文件损坏、表
     * 不在都直接返回，不删库。等待上限取三者最小：配置的封顶、工作进程的
     * 剩余预算加余量（过了它的放弃线它一定已经结束）、调用方的绝对截止余
     * 量；上限不为正说明工作进程早该结束了，票还在就是它没落下记录，删票
     * 返回。票里记着进程号且进程已退出：再读一次（它可能在退出前一刻刚落
     * 下记录），就绪就认领，否则删票。进程探活在事务之外（这里本来就没有
     * 事务）。晚到的注入不加"对应刚才那次搜索"的字样。
     * @param worker_giveup 工作进程从创建起算的放弃线（它的总预算减查询余
     *                      量），票的年龄从这里扣。
     * @param remaining     本进程的绝对截止余量。
     * @param emit          发送的可调用对象，形参是事件名与文本。
     */
    template <typename Emit>
    auto deliver(
        const LayoutChoice& choice,
        std::string_view    tool_use_id,
        std::string_view    event,
        Ms                  worker_giveup,
        Ms                  remaining,
        Emit&&              emit) -> void
    {
        const std::string key{key_of(tool_use_id)};
        if (key.empty())
        {
            return;
        }
        auto journal =
            hj::Journal::open_for_read(layout::hook_db_for(choice.db));
        if (!journal)
        {
            return;
        }
        auto row = journal->lookup_read(key);
        if (!row || !row->has_value())
        {
            return;
        }
        if ((*row)->kind == hj::LookupKind::ready)
        {
            static_cast<void>(claim_and_emit(*journal, key, event, emit));
            return;
        }
        if ((*row)->kind != hj::LookupKind::ticket)
        {
            return;
        }
        const Ms age{cstd::epoch_ms() - (*row)->written_ms};
        const Ms cap = std::min(
            {post_wait_cap(), worker_giveup - age + WORKER_GRACE, remaining});
        if (cap <= Ms{0})
        {
            static_cast<void>(journal->lookup_discard_ticket(key));
            return;
        }
        const auto deadline = std::chrono::steady_clock::now() + cap;
        const Ms   poll = poll_interval();
        for (;;)
        {
            if ((*row)->worker_pid > 0
                && !plat::process_alive((*row)->worker_pid))
            {
                row = journal->lookup_read(key);
                if (!row || !row->has_value())
                {
                    return;
                }
                if ((*row)->kind == hj::LookupKind::ready)
                {
                    static_cast<void>(
                        claim_and_emit(*journal, key, event, emit));
                }
                else
                {
                    static_cast<void>(journal->lookup_discard_ticket(key));
                }
                return;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
            {
                static_cast<void>(journal->lookup_discard_ticket(key));
                return;
            }
            std::this_thread::sleep_until(std::min(deadline, now + poll));
            row = journal->lookup_read(key);
            if (!row || !row->has_value())
            {
                return;
            }
            if ((*row)->kind == hj::LookupKind::ready)
            {
                static_cast<void>(claim_and_emit(*journal, key, event, emit));
                return;
            }
            if ((*row)->kind != hj::LookupKind::ticket)
            {
                return;
            }
        }
    }

} // namespace cg::cli::detail::lookup
