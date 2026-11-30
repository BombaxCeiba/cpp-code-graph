/**
 * @module cg.cli.hook.commands
 *
 * @brief `ccg hook` 的入口 `run_hook` 与安装、卸载、状态三个管理动作，
 *        加上正则查询工作进程的动作。
 *
 * @internal 安装与卸载是家族里会改用户设置文件的动作，卸载默认干跑。
 */
export module cg.cli.hook.commands;

import std;
import cg.util;
import cg.util.cstd;
import cg.db.hookjournal;
import cg.db.schema;
import cg.db.store;
import cg.cli.parse.model;
import cg.cli.parse.usage;
import cg.cli.layout;
import cg.cli.hook.lookup;
import cg.cli.hook.settings;
import cg.cli.hook.changes;
import cg.cli.hook.sessionstart;
import cg.cli.hook.pretooluse;
import cg.cli.hook.posttooluse;

export namespace cg::cli
{
    namespace detail
    {
        namespace fs = std::filesystem;
        namespace json = cg::util::json;

        /**
         * @brief 安装完成后的 PATH shim 提示行。
         *
         * @internal 背景：hook 装好只覆盖 Claude Code 场景，用户在普通终端里
         *           仍要写全路径才能调 ccg——shim 安装器就躺在同一目录，但不
         *           提示就没人发现。
         *           故障关闭：安装器随 cmake --install 落在二进制旁，但 dev
         *           构建树的 POST_BUILD 不拷贝它——不存在就闭嘴，绝不宣传
         *           死路径（与 script_path_for 的缺脚本即中止同纪律）。脚本
         *           变体跟随可执行文件后缀（.exe -> .cmd），文案与
         *           CLI 规格文档 的 Docs and PATH 小节、安装文档 同源。
         */
        void print_path_shim_tip()
        {
            const fs::path exe = cg::util::platform::executable_path();
            if (exe.empty())
            {
                return;
            }
            const std::string flavor =
                exe.extension() == ".exe" ? ".cmd" : ".sh";
            const fs::path installer =
                exe.parent_path() / ("ccg-install" + flavor);
            std::error_code ec;
            if (!fs::exists(installer, ec) || ec)
            {
                return;
            }
            std::println(
                std::cerr,
                "ccg: tip: for a bare `ccg` on PATH from any directory, run "
                "the shim installer beside this executable ({}); without it, "
                "add this directory to PATH by hand, or point CCG_BIN at the "
                "binary for the hooks",
                installer.filename().generic_string());
        }

        /** @brief `ccg hook install`：安装或刷新自有钩子条目。 */
        auto hook_install(const Invocation& inv, const fs::path& settings)
            -> int
        {
            std::vector<std::string> commands;
            for (const HookSpec& spec : HOOK_SPECS)
            {
                const fs::path  script = script_path_for(spec);
                std::error_code ec;
                if (!fs::exists(script, ec) || ec)
                {
                    throw std::runtime_error(
                        std::format(
                            "hook script not found at '{}' - expected the "
                            ".ccg directory shipped beside this executable "
                            "(the build copies publish/ there)",
                            script.generic_string()));
                }
                commands.push_back(quote_command(script));
            }

            const SettingsFile file = load_settings(settings);
            if (!file.root.has_value())
            {
                write_settings(settings, fresh_document(commands));
                std::println(
                    std::cerr,
                    "ccg: hooks installed into {}",
                    settings.generic_string());
                for (std::size_t i = 0; i < std::size(HOOK_SPECS); ++i)
                {
                    std::println(
                        std::cerr,
                        "  {} -> {}",
                        HOOK_SPECS[i].event,
                        commands[i]);
                }
                print_path_shim_tip();
                return 0;
            }
            if (file.root->type != SettingsNode::Type::Object)
            {
                throw std::runtime_error(
                    std::format(
                        "'{}' has a non-object root; refusing to rewrite it",
                        settings.generic_string()));
            }
            SettingsEditor    editor{file.text};
            const SweepResult sweep = sweep_own_entries(
                *file.root,
                editor,
                /*prune_empty=*/false);
            if (file.root->member("hooks") == nullptr)
            {
                std::string events;
                for (std::size_t i = 0; i < std::size(HOOK_SPECS); ++i)
                {
                    events += std::format(
                        "{}\"{}\": [{}]",
                        i == 0 ? "" : ",",
                        HOOK_SPECS[i].event,
                        entry_text(HOOK_SPECS[i], commands[i]));
                }
                editor.insert(
                    file.root->keys.empty() ? file.root->after_open
                                            : file.root->values.back().end,
                    std::format("\"hooks\": {{{}}}", events),
                    file.root->keys.empty());
            }
            else
            {
                for (std::size_t i = 0; i < std::size(HOOK_SPECS); ++i)
                {
                    append_entry(
                        *file.root,
                        editor,
                        HOOK_SPECS[i],
                        commands[i],
                        sweep.last_kept[i]);
                }
            }
            write_settings(settings, editor.render());
            const char* verb =
                sweep.found_commands > 0 ? "refreshed in" : "installed into";
            std::println(
                std::cerr,
                "ccg: hooks {} {}",
                verb,
                settings.generic_string());
            print_path_shim_tip();
            if (inv.json)
            {
                json::Object o;
                o.set("settings", settings.generic_string());
                o.set("refreshed", sweep.found_commands > 0);
                json::Array entries;
                for (std::size_t i = 0; i < std::size(HOOK_SPECS); ++i)
                {
                    json::Object e;
                    e.set("event", HOOK_SPECS[i].event);
                    e.set("command", commands[i]);
                    e.set("replaced", sweep.removed_per_event[i] > 0);
                    entries.add(std::move(e));
                }
                o.set("entries", std::move(entries));
                std::println("{}", json::stringify(std::move(o)));
            }
            return 0;
        }

        /** @brief `ccg hook uninstall`：干跑默认地移除自有条目并修剪空容器。 */
        auto hook_uninstall(const Invocation& inv, const fs::path& settings)
            -> int
        {
            const SettingsFile file = load_settings(settings);
            if (!file.root.has_value())
            {
                std::println(
                    std::cerr,
                    "ccg: {} does not exist; nothing to uninstall",
                    settings.generic_string());
                return 0;
            }
            if (file.root->type != SettingsNode::Type::Object)
            {
                throw std::runtime_error(
                    std::format(
                        "'{}' has a non-object root; refusing to rewrite it",
                        settings.generic_string()));
            }
            SettingsEditor    editor{file.text};
            const SweepResult sweep = sweep_own_entries(
                *file.root,
                editor,
                /*prune_empty=*/true);
            if (sweep.found_commands == 0)
            {
                std::println(
                    std::cerr,
                    "ccg: no ccg hook entries in {}",
                    settings.generic_string());
                return 0;
            }
            if (!inv.force)
            {
                std::println(
                    std::cerr,
                    "ccg: would remove {} hook command{} from {} (dry run; "
                    "rerun with --force)",
                    sweep.found_commands,
                    sweep.found_commands == 1 ? "" : "s",
                    settings.generic_string());
                return 0;
            }
            write_settings(settings, editor.render());
            std::println(
                std::cerr,
                "ccg: removed {} hook command{} from {}",
                sweep.found_commands,
                sweep.found_commands == 1 ? "" : "s",
                settings.generic_string());
            if (inv.json)
            {
                json::Object o;
                o.set("settings", settings.generic_string());
                o.set(
                    "removed",
                    static_cast<std::int64_t>(sweep.found_commands));
                std::println("{}", json::stringify(std::move(o)));
            }
            return 0;
        }

        /** @brief `ccg hook status`：报告自有条目与脚本在位情况。 */
        auto hook_status(const Invocation& inv, const fs::path& settings) -> int
        {
            std::error_code    ec;
            const bool         file_exists = fs::exists(settings, ec) && !ec;
            const SettingsFile file =
                file_exists ? load_settings(settings) : SettingsFile{};
            std::vector<std::size_t> counts(std::size(HOOK_SPECS), 0);
            std::vector<std::string> commands(std::size(HOOK_SPECS));
            if (file.root.has_value()
                && file.root->type == SettingsNode::Type::Object)
            {
                const SettingsNode* hooks = file.root->member("hooks");
                if (hooks != nullptr
                    && hooks->type == SettingsNode::Type::Object)
                {
                    for (std::size_t i = 0; i < std::size(HOOK_SPECS); ++i)
                    {
                        const SettingsNode* event =
                            hooks->member(HOOK_SPECS[i].event);
                        if (event == nullptr
                            || event->type != SettingsNode::Type::Array)
                        {
                            continue;
                        }
                        for (const SettingsNode& entry : event->elements)
                        {
                            if (entry.type != SettingsNode::Type::Object)
                            {
                                continue;
                            }
                            const SettingsNode* cmds = entry.member("hooks");
                            if (cmds == nullptr
                                || cmds->type != SettingsNode::Type::Array)
                            {
                                continue;
                            }
                            for (const SettingsNode& command : cmds->elements)
                            {
                                if (command.type != SettingsNode::Type::Object)
                                {
                                    continue;
                                }
                                const SettingsNode* command_text =
                                    command.member("command");
                                if (command_text != nullptr
                                    && command_text->type
                                           == SettingsNode::Type::String
                                    && is_our_command(
                                        command_text->text,
                                        HOOK_SPECS[i]))
                                {
                                    ++counts[i];
                                    commands[i] = command_text->text;
                                }
                            }
                        }
                    }
                }
            }
            const std::size_t installed = static_cast<std::size_t>(
                std::ranges::fold_left(counts, std::size_t{0}, std::plus{}));
            if (inv.json)
            {
                json::Object o;
                o.set("settings", settings.generic_string());
                o.set("exists", file_exists);
                json::Array entries;
                for (std::size_t i = 0; i < std::size(HOOK_SPECS); ++i)
                {
                    json::Object e;
                    e.set("event", HOOK_SPECS[i].event);
                    e.set("entries", static_cast<std::int64_t>(counts[i]));
                    if (counts[i] > 0)
                    {
                        e.set("command", commands[i]);
                    }
                    entries.add(std::move(e));
                }
                o.set("entries", std::move(entries));
                // 积压摘要（运维/e2e 断言用；不改变退出码）。无库时省略。
                // 四个计数读钩子库：钩子库文件不存在、打不开或结构不符时
                // 一律计 0，库文件路径照报。
                if (const auto choice = hook_resolved_db(inv);
                    choice.has_value())
                {
                    const std::string hook_db = layout::hook_db_for(choice->db);
                    cg::db::hookjournal::StatusCounts digest_counts;
                    if (auto journal =
                            cg::db::hookjournal::Journal::open_for_read(
                                hook_db);
                        journal.has_value())
                    {
                        const auto read = journal->status_counts(
                            cg::util::cstd::epoch_ms()
                            - cg::db::hookjournal::entry_keep_ms);
                        if (read.has_value())
                        {
                            digest_counts = *read;
                        }
                    }
                    json::Object digest;
                    digest.set("db", hook_db);
                    digest.set("pending", digest_counts.pending);
                    digest.set("claimed", digest_counts.claimed);
                    digest.set("needDrain", digest_counts.need_queue);
                    digest.set("preToolUseFlushes", digest_counts.flushes);
                    // 协调事件审计的读侧：最近 24h 各类型条数——"昨晚发生
                    // 过几次 steal/rollback"一眼可答（表缺席/读失败省略，
                    // 与 digest 其余字段的尽力而为口径一致）。
                    try
                    {
                        const std::int64_t since_ms =
                            cg::util::cstd::epoch_ms()
                            - std::chrono::duration_cast<
                                  std::chrono::milliseconds>(
                                  std::chrono::hours{24})
                                  .count();
                        cg::db::GraphStore store{choice->db, 300};
                        const auto         coord_counts =
                            store.coord_event_counts_since(since_ms);
                        if (!coord_counts.empty())
                        {
                            json::Object coord;
                            for (const auto& [name, count] : coord_counts)
                            {
                                coord.set(name, count);
                            }
                            digest.set("coordEvents", std::move(coord));
                        }
                        // 最近 run 的生命体征：最新一条 run-finish 与（若
                        // 更晚）一条悬挂 run-start（在跑或被弃——被弃者由
                        // 下一个接管者补记 abandoned 后自愈消失）。
                        const std::vector<cg::db::CoordEventRow> runs =
                            store.coord_events_since(since_ms);
                        const cg::db::CoordEventRow* last_finish = nullptr;
                        const cg::db::CoordEventRow* last_any = nullptr;
                        for (const cg::db::CoordEventRow& row : runs)
                        {
                            if (row.event != "run-start"
                                && row.event != "run-finish")
                            {
                                continue;
                            }
                            last_any = &row;
                            if (row.event == "run-finish")
                            {
                                last_finish = &row;
                            }
                        }
                        if (last_finish != nullptr)
                        {
                            json::Object lr;
                            lr.set("tsMs", last_finish->ts_ms);
                            lr.set("reason", last_finish->reason);
                            lr.set("actorPid", last_finish->actor_pid);
                            lr.set("detail", last_finish->detail);
                            digest.set("lastRun", std::move(lr));
                        }
                        if (last_any != nullptr
                            && last_any->event == "run-start")
                        {
                            json::Object running;
                            running.set("tsMs", last_any->ts_ms);
                            running.set("actorPid", last_any->actor_pid);
                            running.set("detail", last_any->detail);
                            digest.set("running", std::move(running));
                        }
                    }
                    catch (const std::exception&)
                    {
                    }
                    o.set("digest", std::move(digest));
                }
                std::println("{}", json::stringify(std::move(o)));
                return 0;
            }
            std::println(
                "settings: {}{}",
                settings.generic_string(),
                file_exists ? "" : " (missing)");
            for (std::size_t i = 0; i < std::size(HOOK_SPECS); ++i)
            {
                std::println(
                    "  {:18} {} entr{}",
                    HOOK_SPECS[i].event,
                    counts[i],
                    counts[i] == 1 ? "y" : "ies");
                if (counts[i] > 0)
                {
                    std::println("               {}", commands[i]);
                }
            }
            if (installed > 0)
            {
                const fs::path  script = script_path_for(HOOK_SPECS[0]);
                std::error_code sec;
                std::println(
                    "scripts:     {} ({})",
                    script.generic_string(),
                    fs::exists(script, sec) && !sec ? "present" : "MISSING");
            }
            return 0;
        }

        /**
         * @brief 工作进程的动作：读票、算文本、写记录或删票。协议在启动器单
         *        元里；这是内部动作，不登记进规格表、不写进使用说明。
         *
         * @internal 算文本与原地路径调的是同一个 render_regex_lookup；它抛出
         *           的任何异常由工作进程的协议当静默处理。
         */
        auto hook_lookup_worker(const Invocation& inv) -> int
        {
            const auto choice = hook_resolved_db(inv);
            if (!choice.has_value())
            {
                return 0;
            }
            const LayoutChoice& located = *choice;
            lookup::worker_run(
                located,
                inv.positional[1],
                [&](const std::string& pattern, const std::string& filter)
                { return render_regex_lookup(located, pattern, filter); });
            return 0;
        }

        /**
         * @brief 拒绝多余的操作数：解析期把 `ccg hook` 的操作数上限放到 2
         *        （工作进程动作带一个键）之后，只许一个操作数的动作由这里
         *        按原来的文案把关。
         */
        [[noreturn]]
        auto reject_extra_hook_operand(
            const Invocation& inv,
            std::string_view  usage) -> void
        {
            throw UsageError{
                std::format("unexpected argument '{}'", inv.positional.back()),
                usage};
        }

        /**
         * @brief `ccg hook <action>` 入口：作用域命令加蹦床脚本转发来的四个
         *        处理器动作，再加启动器派生的工作进程动作（键是第二个操作
         *        数）。
         *
         * @internal 四个处理器动作与三个作用域命令都只许恰好一个操作数。
         */
        auto run_hook(const Invocation& inv) -> int
        {
            const std::string& action = inv.positional.front();
            const auto         usage = usage_for(Invocation::Cmd::Hook);
            const bool         worker = action == "lookupworker";
            const bool         handler =
                worker || action == "posttooluse" || action == "sessionstart"
                || action == "userpromptsubmit" || action == "pretooluse";
            if (handler)
            {
                if (inv.hook_user || inv.hook_project || inv.force)
                {
                    throw UsageError{
                        std::format(
                            "hook {} takes no scope or force flags",
                            action),
                        usage};
                }
                if (worker)
                {
                    if (inv.positional.size() != 2)
                    {
                        throw UsageError{
                            "hook lookupworker needs exactly one key",
                            usage};
                    }
                    return hook_lookup_worker(inv);
                }
                if (inv.positional.size() != 1)
                {
                    reject_extra_hook_operand(inv, usage);
                }
                if (action == "posttooluse")
                {
                    return hook_posttooluse(inv);
                }
                if (action == "pretooluse")
                {
                    return hook_pretooluse(inv);
                }
                return action == "sessionstart" ? hook_sessionstart(inv)
                                                : hook_userpromptsubmit(inv);
            }
            if (inv.positional.size() != 1)
            {
                reject_extra_hook_operand(inv, usage);
            }
            if (action != "install" && action != "uninstall"
                && action != "status")
            {
                throw UsageError{
                    std::format(
                        "hook action must be install, uninstall, or "
                        "status (got '{}')",
                        action),
                    usage};
            }
            if (inv.hook_user == inv.hook_project)
            {
                throw UsageError{
                    std::format(
                        "hook {} needs exactly one scope: --project "
                        "(the current directory's .claude/settings."
                        "json) or --user",
                        action),
                    usage};
            }
            const fs::path settings = settings_path(inv);
            if (action == "install")
            {
                return hook_install(inv, settings);
            }
            if (action == "uninstall")
            {
                return hook_uninstall(inv, settings);
            }
            return hook_status(inv, settings);
        }
    } // namespace detail
} // namespace cg::cli
