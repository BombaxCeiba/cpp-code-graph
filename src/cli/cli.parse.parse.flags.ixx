/**
 * @module cg.cli.parse.parse.flags
 *
 * @brief argv 解析的旗标循环段：按命令定下允许集与操作数上下界，逐记号分给
 *        操作数或旗标，取值后填进调用请求。
 *
 * @internal 只有 argv 解析主链用到本单元；类名放在 cg::cli::detail，
 *           不随 cg.cli.parse 对外再导出。
 */
export module cg.cli.parse.parse.flags;

import std;
import cg.util;
import cg.graph.traverse.model;
import cg.cli.parse.model;
import cg.cli.parse.usage;
import cg.cli.parse.opts;

namespace
{
    /**
     * @brief 让 std::format 一族在本单元的第一次实例化落在这段常量的初始化上。
     *
     * @internal clang 23.1.5 配 libc++ 时，有的单元去掉这段常量，前端就在实例化
     *           std::format 一族的格式串检查模板（basic_format_string 的构造函
     *           数与 __handles_）时访问违例，带上就通过。哪些单元会触发没有
     *           查出规律，只能逐个单元试编来定；拿不准时先照同样的写法带上，
     *           把第一次实例化固定成一次最简单的直接使用。升级 clang 之后可以
     *           去掉试编，不崩就删。
     */
    [[maybe_unused]]
    inline const std::string FORMAT_WARMUP_TEXT =
        std::format("{} {} {} {} {}", "a", std::string("b"), 1, 2.5, 'c');

    /**
     * @brief 记号名是否属于 `ccg config` 认可的选项。config 的值操作数可以以
     *        '-' 开头，要靠这份名单把它和旗标分开。
     */
    [[nodiscard]]
    auto config_known_option(std::string_view name) -> bool
    {
        constexpr std::string_view known[] =
            {"-o", "--config", "--json", "-v", "--verbose", "-h", "--help"};
        for (const std::string_view k : known)
        {
            if (name == k)
            {
                return true;
            }
        }
        return false;
    }
} // namespace

export namespace cg::cli::detail
{
    /**
     * @brief 解析的中段：旗标循环。产出填好旗标的调用请求，另记下三个跨段的
     *        记位：是否见过 --depth、--no-dispatch、--dispatch-fallback。
     *
     * @internal 以 '-' 开头的记号才算旗标（`ccg config` 的值操作数例外）。
     *           各旗标族的成员函数只认本族的名字，对不上时返回假。
     */
    class FlagLoop
    {
    public:
        std::span<const std::string>   args;
        Invocation                     inv;
        std::optional<Invocation::Cmd> cmd;
        AllowedOpts                    allowed;
        std::string_view               usage;
        std::size_t                    min_operands = 0;
        std::size_t                    max_operands = 0;
        bool                           dash_value_is_operand = false;
        bool                           depth_seen = false;
        bool                           saw_no_dispatch = false;
        bool                           saw_dispatch_fallback = false;
        // 当前记号：在 args 里的下标、去掉等号后的旗标名、等号后的内联值。
        std::size_t i = 0;
        std::string name;
        std::string inline_value;
        bool        has_inline = false;

        /**
         * @brief 定下本命令的允许集、用法文本与操作数上下界，再逐记号走循环。
         *
         * @return 循环里遇到 `-h`/`--help`（调用请求已改成帮助形式）时为真。
         */
        [[nodiscard]]
        auto run() -> bool;

        /**
         * @brief 取旗标的值：内联形式（`--旗标=值`）取等号后的部分，否则吃掉
         *        下一个记号；后面没有记号时抛用法错误。
         */
        [[nodiscard]]
        auto take_value() -> std::string;

        /** @brief 本命令不接受该选项：抛出点名选项与命令的用法错误。 */
        void reject_for_command() const;

        /**
         * @brief 产出文件夹与开关型旗标：-o、--json、-v/--verbose、--force、
         *        --full、--dry-run、--paranoid、--user、--project。
         *
         * @return 名字属于本族（已取值、已填或已抛用法错误）时为真。
         */
        [[nodiscard]]
        auto parse_switch_option() -> bool;

        /**
         * @brief 符号查询旗标：--depth、--kind、--file、--top、--exclude-glob、
         *        --direction、--no-merge、--implements，以及两个派发证据旗标。
         *
         * @return 名字属于本族（已取值、已填或已抛用法错误）时为真。
         */
        [[nodiscard]]
        auto parse_query_option() -> bool;

        /**
         * @brief 变更与环检查旗标：--from-file、--cycles、--max。
         *
         * @return 名字属于本族（已取值、已填或已抛用法错误）时为真。
         */
        [[nodiscard]]
        auto parse_changes_option() -> bool;

        /**
         * @brief 索引一族命令的旗标：--compile-commands、--llvm-root、
         *        --clang-compile-flags、--drain、--jobs、--wait、--no-wait。
         *
         * @return 名字属于本族（已取值、已填或已抛用法错误）时为真。
         *
         * @internal --drain 只属于 update；--wait 与 --no-wait 属于 index 与
         *           msbuild。
         */
        [[nodiscard]]
        auto parse_index_option() -> bool;

        /**
         * @brief 配置名旗标：--config（布局配置名，msbuild 下是构建配置）与
         *        --platform。
         *
         * @return 名字属于本族（已取值、已填或已抛用法错误）时为真。
         */
        [[nodiscard]]
        auto parse_config_option() -> bool;

        /**
         * @brief MSBuild 专属旗标：--all、--export-only、--list、--record、
         *        --full-build、--allow-failure、--msbuild-args、--cl、
         *        --msbuild。
         *
         * @return 名字属于本族（已取值、已填或已抛用法错误）时为真。
         */
        [[nodiscard]]
        auto parse_msbuild_option() -> bool;

        /**
         * @brief 图导出旗标：--symbol、--modules、--format、--output、
         *        --min-weight。
         *
         * @return 名字属于本族（已取值、已填或已抛用法错误）时为真。
         */
        [[nodiscard]]
        auto parse_graph_option() -> bool;
    };

    auto FlagLoop::run() -> bool
    {
        allowed = allowed_for(*cmd);
        usage = usage_for(*cmd);

        const bool wants_symbol = *cmd == Invocation::Cmd::Query
                                  || *cmd == Invocation::Cmd::Context
                                  || *cmd == Invocation::Cmd::Members
                                  || *cmd == Invocation::Cmd::Callers
                                  || *cmd == Invocation::Cmd::Callees
                                  || *cmd == Invocation::Cmd::Impact
                                  || *cmd == Invocation::Cmd::Trace;

        min_operands = *cmd == Invocation::Cmd::Trace ? 2
                       : (wants_symbol || *cmd == Invocation::Cmd::Config
                          || *cmd == Invocation::Cmd::Hook)
                           ? 1
                           : 0; // index 根可缺（档案复跑）
        // hook 的操作数是 <动作> [键]：处理器动作只带动作名，启动器派生的工
        // 作进程动作另带一个工具调用编号当键；只许一个操作数的动作由钩子入
        // 口自己把关。
        max_operands =
            (*cmd == Invocation::Cmd::Index || *cmd == Invocation::Cmd::Changes
             || *cmd == Invocation::Cmd::Update)
                ? 1000
                : (*cmd == Invocation::Cmd::Msbuild
                       ? 1
                       : (*cmd == Invocation::Cmd::Config
                              ? 3
                              : (*cmd == Invocation::Cmd::Hook
                                     ? 2
                                     : min_operands)));

        // `ccg config` 的值操作数可以以 '-' 开头（clang-compile-flags 的
        // 旗标文本，如 "-DFOO -isystem `<dir>`"，从真实 shell 引号喂入仍是
        // 一个 '-' 前缀 token）。config 的选项面极小（-o/--config/--json/
        // -v/-h），不在其列的 '-' 前缀 token 按操作数对待——否则该键的
        // 值永远到不了运行器。
        dash_value_is_operand = *cmd == Invocation::Cmd::Config;
        for (i = 1; i < args.size(); ++i)
        {
            const std::string& token = args[i];
            if (!token.starts_with('-') || token == "-")
            {
                inv.positional.push_back(token);
                continue;
            }
            if (dash_value_is_operand)
            {
                const std::size_t      eq = token.find('=');
                const std::string_view probe =
                    std::string_view{token}.substr(0, eq);
                if (!config_known_option(
                        eq == std::string::npos ? std::string_view{token}
                                                : probe))
                {
                    inv.positional.push_back(token);
                    continue;
                }
            }

            // 逐记号重置：名字先取整串，带等号时再拆出名字与内联值。
            name = token;
            inline_value.clear();
            has_inline = false;
            if (const std::size_t eq = token.find('='); eq != std::string::npos)
            {
                name = token.substr(0, eq);
                inline_value = token.substr(eq + 1);
                has_inline = true;
            }

            if (name == "-h" || name == "--help")
            {
                inv.cmd = Invocation::Cmd::Help;
                inv.positional.clear();
                inv.positional.emplace_back(name_of(*cmd));
                return true;
            }
            // 各族旗标依次认领，都不认就是未知选项。
            if (!parse_switch_option() && !parse_query_option()
                && !parse_changes_option() && !parse_index_option()
                && !parse_config_option() && !parse_msbuild_option()
                && !parse_graph_option())
            {
                throw UsageError{
                    std::format("unknown option '{}'", name),
                    usage};
            }
        }
        return false;
    }

    auto FlagLoop::take_value() -> std::string
    {
        if (has_inline)
        {
            return inline_value;
        }
        if (i + 1 >= args.size())
        {
            throw UsageError{
                std::format("option '{}' needs a value", name),
                usage};
        }
        return args[++i];
    }

    void FlagLoop::reject_for_command() const
    {
        throw UsageError{
            std::format(
                "option '{}' is not valid for command '{}'",
                name,
                name_of(inv.cmd)),
            usage};
    }

    auto FlagLoop::parse_switch_option() -> bool
    {
        if (name == "-o")
        {
            const std::string v = take_value();
            // -o 只许产出文件夹；文件路径响亮报错。
            std::error_code             fec;
            const std::filesystem::path probe{v};
            if (v.ends_with(".db") || v == ":memory:"
                || (std::filesystem::is_regular_file(probe, fec) && !fec))
            {
                throw UsageError{
                    "-o takes the output FOLDER (default ./.ccg): "
                    "configurations live inside it as <config>/ccg.db - you "
                    "passed the file path '"
                        + v
                        + "'; use `-o <folder> --config <name>` (query side: "
                          "`-o <folder>` auto-selects the single configuration)",
                    usage};
            }
            inv.output_dir = v;
            inv.db_explicit = true;
        }
        else if (name == "--json")
        {
            inv.json = true;
        }
        else if (name == "-v" || name == "--verbose")
        {
            inv.verbose = true;
        }
        else if (name == "--force")
        {
            if (!allowed.force)
            {
                reject_for_command();
            }
            inv.force = true;
        }
        else if (name == "--full")
        {
            if (!allowed.full)
            {
                reject_for_command();
            }
            inv.full = true;
        }
        else if (name == "--dry-run")
        {
            if (!allowed.dry_run)
            {
                reject_for_command();
            }
            inv.dry_run = true;
        }
        else if (name == "--paranoid")
        {
            if (!allowed.paranoid)
            {
                reject_for_command();
            }
            inv.paranoid = true;
        }
        else if (name == "--user")
        {
            if (!allowed.hook_scope)
            {
                reject_for_command();
            }
            inv.hook_user = true;
        }
        else if (name == "--project")
        {
            if (!allowed.hook_scope)
            {
                reject_for_command();
            }
            inv.hook_project = true;
        }
        else
        {
            return false;
        }
        return true;
    }

    auto FlagLoop::parse_query_option() -> bool
    {
        if (name == "--depth")
        {
            if (!allowed.depth)
            {
                reject_for_command();
            }
            const auto d = parse_depth(take_value());
            const bool graph_unlimited =
                *cmd == Invocation::Cmd::Graph && d.has_value() && *d == 0;
            if (!d.has_value() || (*d == 0 && !graph_unlimited))
            {
                throw UsageError{
                    *cmd == Invocation::Cmd::Graph
                        ? "--depth must be 0 (unlimited) or an integer "
                          "between 1 and 10"
                        : "--depth must be an integer between 1 and 10",
                    usage};
            }
            inv.depth = *d;
            depth_seen = true;
        }
        else if (name == "--kind")
        {
            if (!allowed.kind)
            {
                reject_for_command();
            }
            const std::string v = take_value();
            const auto        k = parse_kind(v);
            if (!k.has_value())
            {
                throw UsageError{
                    "unknown kind '" + v
                        + "' (record function method constructor "
                          "destructor field variable enum "
                          "enum_constant type_alias)",
                    usage};
            }
            inv.kind = k;
        }
        else if (name == "--file")
        {
            if (!allowed.file)
            {
                reject_for_command();
            }
            inv.file_substring = take_value();
        }
        else if (name == "--top")
        {
            if (!allowed.top)
            {
                reject_for_command();
            }
            const std::string v = take_value();
            if (v.empty()
                || !std::ranges::all_of(
                    v,
                    [](char c) { return c >= '0' && c <= '9'; }))
            {
                throw UsageError{
                    "--top must be an integer between 1 and "
                    "100000",
                    usage};
            }
            unsigned long long value = 0;
            for (const char c : v)
            {
                value = value * 10 + static_cast<unsigned long long>(c - '0');
                if (value > 100000ull)
                {
                    break;
                }
            }
            if (value < 1 || value > 100000)
            {
                throw UsageError{
                    "--top must be an integer between 1 and "
                    "100000",
                    usage};
            }
            inv.top = static_cast<int>(value);
        }
        else if (name == "--exclude-glob")
        {
            if (!allowed.exclude_glob)
            {
                reject_for_command();
            }
            const std::string v = take_value();
            if (v.empty())
            {
                throw UsageError{
                    "--exclude-glob needs a glob pattern "
                    "(e.g. build/** or _deps/*; '**' crosses "
                    "'/', '*' stays within one segment)",
                    usage};
            }
            inv.exclude_globs.push_back(v);
        }
        else if (name == "--direction")
        {
            if (!allowed.direction)
            {
                reject_for_command();
            }
            const std::string v = take_value();
            if (v == "up")
            {
                inv.direction = cg::graph::Direction::Up;
            }
            else if (v == "down")
            {
                inv.direction = cg::graph::Direction::Down;
            }
            else
            {
                throw UsageError{"--direction must be up or down", usage};
            }
        }
        else if (name == "--no-merge")
        {
            if (!allowed.no_merge)
            {
                reject_for_command();
            }
            inv.no_merge = true;
        }
        else if (name == "--implements")
        {
            if (!allowed.implements)
            {
                reject_for_command();
            }
            inv.implements = true;
        }
        else if (name == "--no-dispatch")
        {
            if (!allowed.dispatch)
            {
                reject_for_command();
            }
            saw_no_dispatch = true;
            inv.dispatch_mode = cg::graph::DispatchMode::Off;
        }
        else if (name == "--dispatch-fallback")
        {
            if (!allowed.dispatch)
            {
                reject_for_command();
            }
            saw_dispatch_fallback = true;
            inv.dispatch_mode = cg::graph::DispatchMode::Fallback;
        }
        else
        {
            return false;
        }
        return true;
    }

    auto FlagLoop::parse_changes_option() -> bool
    {
        if (name == "--from-file")
        {
            if (!allowed.from_file)
            {
                reject_for_command();
            }
            const std::string v = take_value();
            if (v.empty())
            {
                throw UsageError{
                    "--from-file needs a path ('-' reads stdin)",
                    usage};
            }
            inv.from_file = v;
        }
        else if (name == "--cycles")
        {
            if (!allowed.cycles)
            {
                reject_for_command();
            }
            inv.cycles = true;
        }
        else if (name == "--max")
        {
            if (!allowed.max)
            {
                reject_for_command();
            }
            const std::string v = take_value();
            if (v.empty()
                || !std::ranges::all_of(
                    v,
                    [](char c) { return c >= '0' && c <= '9'; }))
            {
                throw UsageError{
                    "--max must be an integer between 1 and 1000",
                    usage};
            }
            unsigned long long value = 0;
            for (const char c : v)
            {
                value = value * 10 + static_cast<unsigned long long>(c - '0');
                if (value > 1000ull)
                {
                    break;
                }
            }
            if (value < 1 || value > 1000)
            {
                throw UsageError{
                    "--max must be an integer between 1 and 1000",
                    usage};
            }
            inv.list_cap = static_cast<int>(value);
        }
        else
        {
            return false;
        }
        return true;
    }

    auto FlagLoop::parse_index_option() -> bool
    {
        if (name == "--compile-commands")
        {
            if (!allowed.compile_commands)
            {
                reject_for_command();
            }
            inv.compile_db = take_value();
        }
        else if (name == "--llvm-root")
        {
            if (!allowed.llvm_root)
            {
                reject_for_command();
            }
            // 仅转换这个来自窄 argv 的路径。档案中的 llvm_root 已是 UTF-8。
            inv.llvm_root = cg::util::platform::native_to_utf8(take_value());
        }
        else if (name == "--clang-compile-flags")
        {
            if (!allowed.clang_compile_flags)
            {
                reject_for_command();
            }
            const std::string              v = take_value();
            const std::vector<std::string> tokens =
                cg::util::tokenize_command(v);
            if (tokens.empty())
            {
                throw UsageError{
                    "--clang-compile-flags needs flags (e.g. "
                    "\"-DFOO -isystem <vendor>/include\"; repeatable, "
                    "later occurrences override earlier ones)",
                    usage};
            }
            inv.clang_compile_flags.insert(
                inv.clang_compile_flags.end(),
                tokens.begin(),
                tokens.end());
        }
        else if (name == "--drain")
        {
            if (!allowed.drain)
            {
                reject_for_command();
            }
            inv.drain = true;
        }
        else if (name == "--jobs")
        {
            if (!allowed.jobs)
            {
                reject_for_command();
            }
            const std::string v = take_value();
            if (v.empty()
                || !std::ranges::all_of(
                    v,
                    [](char c) { return c >= '0' && c <= '9'; }))
            {
                throw UsageError{
                    "--jobs must be an integer between 1 and 64",
                    usage};
            }
            unsigned long long value = 0;
            for (const char c : v)
            {
                value = value * 10 + static_cast<unsigned long long>(c - '0');
                if (value > 64ull)
                {
                    break;
                }
            }
            if (value < 1 || value > 64)
            {
                throw UsageError{
                    "--jobs must be an integer between 1 and 64",
                    usage};
            }
            inv.jobs = static_cast<int>(value);
        }
        else if (name == "--wait")
        {
            if (!allowed.wait)
            {
                reject_for_command();
            }
            // 排队等待默认开：--wait 本身不动默认上界，收紧上界走
            // --wait=`<ms>` 内联形式（空格形式会与 index 的根目录操作数
            // 歧义，故不支持）。
            if (inv.no_wait)
            {
                throw UsageError{
                    "--wait and --no-wait are mutually "
                    "exclusive (the run either queues behind a "
                    "live update session or fails fast)",
                    usage};
            }
            if (has_inline)
            {
                if (inline_value.empty()
                    || !std::ranges::all_of(
                        inline_value,
                        [](char c) { return c >= '0' && c <= '9'; }))
                {
                    throw UsageError{
                        "--wait=<ms> must be milliseconds (e.g. --wait=5000)",
                        usage};
                }
                unsigned long long value = 0;
                for (const char c : inline_value)
                {
                    value =
                        value * 10 + static_cast<unsigned long long>(c - '0');
                    if (value > 86'400'000ull)
                    { // 24 h：荒谬上界即钳制
                        break;
                    }
                }
                if (value < 1 || value > 86'400'000ull)
                {
                    throw UsageError{
                        "--wait=<ms> must be between 1 ms and 24 h",
                        usage};
                }
                inv.wait_limit_ms = static_cast<std::int64_t>(value);
                inv.wait_cap_seen = true;
            }
        }
        else if (name == "--no-wait")
        {
            if (!allowed.wait)
            {
                reject_for_command();
            }
            if (inv.wait_cap_seen)
            {
                throw UsageError{
                    "--wait and --no-wait are mutually "
                    "exclusive (the run either queues behind a "
                    "live update session or fails fast)",
                    usage};
            }
            inv.no_wait = true;
        }
        else
        {
            return false;
        }
        return true;
    }

    auto FlagLoop::parse_config_option() -> bool
    {
        if (name == "--config")
        {
            const std::string v = take_value();
            if (!valid_config_token(v))
            {
                throw UsageError{
                    "--config must be a path-safe name (no whitespace or "
                    "'/\\:*?\"<>|' - it becomes a configuration DIRECTORY "
                    "name under the -o folder)",
                    usage};
            }
            if (allowed.config)
            {
                // 布局配置名：index 必给，查询侧可选。
                inv.config_name = v;
                inv.config_explicit = true;
            }
            else if (allowed.msbuild_config)
            {
                inv.msbuild_config = v;
            }
            else
            {
                reject_for_command();
            }
        }
        else if (name == "--platform")
        {
            if (!allowed.msbuild_platform)
            {
                reject_for_command();
            }
            const std::string v = take_value();
            if (!valid_config_token(v))
            {
                throw UsageError{
                    "--platform must be a path-safe name (no whitespace or "
                    "'/\\:*?\"<>|' - it becomes part of the db file name)",
                    usage};
            }
            inv.msbuild_platform = v;
        }
        else
        {
            return false;
        }
        return true;
    }

    auto FlagLoop::parse_msbuild_option() -> bool
    {
        if (name == "--all")
        {
            if (!allowed.msbuild_all)
            {
                reject_for_command();
            }
            inv.msbuild_all = true;
        }
        else if (name == "--export-only")
        {
            if (!allowed.msbuild_export_only)
            {
                reject_for_command();
            }
            inv.msbuild_export_only = true;
        }
        else if (name == "--list")
        {
            if (!allowed.msbuild_list)
            {
                reject_for_command();
            }
            inv.msbuild_list = true;
        }
        else if (name == "--record")
        {
            if (!allowed.msbuild_record)
            {
                reject_for_command();
            }
            inv.msbuild_record = true;
        }
        else if (name == "--full-build")
        {
            if (!allowed.msbuild_full_build)
            {
                reject_for_command();
            }
            inv.msbuild_full_build = true;
        }
        else if (name == "--allow-failure")
        {
            if (!allowed.msbuild_allow_failure)
            {
                reject_for_command();
            }
            inv.msbuild_allow_failure = true;
        }
        else if (name == "--msbuild-args")
        {
            if (!allowed.msbuild_args)
            {
                reject_for_command();
            }
            const std::string v = take_value();
            if (v.empty())
            {
                throw UsageError{"--msbuild-args needs a value", usage};
            }
            inv.msbuild_args = v;
        }
        else if (name == "--cl")
        {
            if (!allowed.msbuild_cl)
            {
                reject_for_command();
            }
            const std::string v = take_value();
            if (v.empty())
            {
                throw UsageError{"--cl needs a path", usage};
            }
            inv.cl_path = v;
        }
        else if (name == "--msbuild")
        {
            if (!allowed.msbuild_exe)
            {
                reject_for_command();
            }
            const std::string v = take_value();
            if (v.empty())
            {
                throw UsageError{"--msbuild needs a path", usage};
            }
            inv.msbuild_path = v;
        }
        else
        {
            return false;
        }
        return true;
    }

    auto FlagLoop::parse_graph_option() -> bool
    {
        if (name == "--symbol")
        {
            if (!allowed.graph_symbol)
            {
                reject_for_command();
            }
            const std::string v = take_value();
            if (v.empty())
            {
                throw UsageError{"--symbol needs a symbol name", usage};
            }
            inv.graph_symbol = v;
        }
        else if (name == "--modules")
        {
            if (!allowed.graph_modules)
            {
                reject_for_command();
            }
            inv.graph_modules = true;
        }
        else if (name == "--format")
        {
            if (!allowed.graph_format)
            {
                reject_for_command();
            }
            const std::string v = take_value();
            if (v != "dot" && v != "json")
            {
                throw UsageError{"--format must be dot or json", usage};
            }
            inv.graph_format = v;
        }
        else if (name == "--output")
        {
            if (!allowed.graph_output)
            {
                reject_for_command();
            }
            const std::string v = take_value();
            if (v.empty())
            {
                throw UsageError{"--output needs a path", usage};
            }
            inv.output_file = v;
        }
        else if (name == "--min-weight")
        {
            if (!allowed.min_weight)
            {
                reject_for_command();
            }
            const std::string v = take_value();
            if (v.empty()
                || !std::ranges::all_of(
                    v,
                    [](char c) { return c >= '0' && c <= '9'; }))
            {
                throw UsageError{
                    "--min-weight must be an integer between 1 "
                    "and 100000",
                    usage};
            }
            unsigned long long value = 0;
            for (const char c : v)
            {
                value = value * 10 + static_cast<unsigned long long>(c - '0');
                if (value > 100000ull)
                {
                    break;
                }
            }
            if (value < 1 || value > 100000)
            {
                throw UsageError{
                    "--min-weight must be an integer between 1 "
                    "and 100000",
                    usage};
            }
            inv.min_weight = static_cast<int>(value);
        }
        else
        {
            return false;
        }
        return true;
    }
} // namespace cg::cli::detail
