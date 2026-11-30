/**
 * @module cg.cli.parse.parse.checks
 *
 * @brief argv 解析的校验段：旗标循环之后校验操作数个数与逐命令的组合规则，
 *        补上深度的默认值。
 *
 * @internal 只有 argv 解析主链用到本单元；类名放在 cg::cli::detail，
 *           不随 cg.cli.parse 对外再导出。
 */
export module cg.cli.parse.parse.checks;

import std;
import cg.cli.parse.model;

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
} // namespace

export namespace cg::cli::detail
{
    /**
     * @brief 解析的末段：旗标循环之后校验填好的调用请求，补上深度的默认值。
     *
     * @internal 调用方先把旗标循环的产物填进来（调用请求、命令、用法文本、
     *           操作数上下界与三个记位），再调用 finish()。
     */
    class ParsedArgsCheck
    {
    public:
        Invocation                     inv;
        std::optional<Invocation::Cmd> cmd;
        std::string_view               usage;
        std::size_t                    min_operands = 0;
        std::size_t                    max_operands = 0;
        bool                           depth_seen = false;
        bool                           saw_no_dispatch = false;
        bool                           saw_dispatch_fallback = false;

        /**
         * @brief 校验操作数个数与逐命令的组合规则，最后补上深度的默认值。
         *
         * @return 校验通过的调用请求。
         */
        [[nodiscard]]
        auto finish() -> Invocation;
    };

    auto ParsedArgsCheck::finish() -> Invocation
    {
        if (inv.positional.size() < min_operands)
        {
            throw UsageError{
                *cmd == Invocation::Cmd::Trace
                    ? std::string{"trace needs two symbol names"}
                    : (*cmd == Invocation::Cmd::Index
                           ? std::string{"missing project root directory"}
                           : (*cmd == Invocation::Cmd::Config
                                  ? std::string{"config needs an action: get, "
                                                "set, or unset"}
                                  : (*cmd == Invocation::Cmd::Hook
                                         ? std::
                                               string{"hook needs an action: install, "
                                                      "uninstall, or status"}
                                         : std::
                                               string{"missing symbol name"}))),
                usage};
        }
        if (inv.positional.size() > max_operands)
        {
            throw UsageError{
                std::format("unexpected argument '{}'", inv.positional.back()),
                usage};
        }

        if (*cmd == Invocation::Cmd::Check && !inv.cycles)
        {
            throw UsageError{
                "check needs a mode; the only one today is --cycles",
                usage};
        }

        if (*cmd == Invocation::Cmd::Update && inv.positional.empty()
            && !inv.drain)
        {
            throw UsageError{
                "update needs file arguments or --drain (a bare queue drain is "
                "`ccg update --drain`)",
                usage};
        }

        if (*cmd == Invocation::Cmd::Index && !inv.config_explicit)
        {
            throw UsageError{
                "index requires --config <name> (it names the configuration "
                "directory <folder>/<name>/ that holds ccg.db, the BMI cache "
                "and the recorded profile; never omitted)",
                usage};
        }

        if (*cmd == Invocation::Cmd::Msbuild)
        {
            if (inv.msbuild_list)
            {
                if (inv.msbuild_all || inv.msbuild_export_only
                    || inv.msbuild_record || inv.msbuild_full_build
                    || inv.msbuild_allow_failure || !inv.msbuild_config.empty()
                    || !inv.msbuild_platform.empty()
                    || !inv.msbuild_args.empty() || !inv.cl_path.empty()
                    || !inv.msbuild_path.empty() || inv.force || inv.db_explicit
                    || !inv.compile_db.empty())
                {
                    throw UsageError{
                        "--list only prints the registry; build "
                        "options do not apply to it",
                        usage};
                }
            }
            else
            {
                if (inv.positional.empty())
                {
                    throw UsageError{
                        "msbuild needs a solution file (.sln) "
                        "(or --list)",
                        usage};
                }
                if (inv.msbuild_record && inv.msbuild_full_build)
                {
                    throw UsageError{
                        "--record (wrapped-build capture) and --full-build "
                        "(real compilation) are different capture channels; "
                        "the default with neither flag is project "
                        "evaluation",
                        usage};
                }
                if (inv.msbuild_allow_failure && !inv.msbuild_record
                    && !inv.msbuild_full_build)
                {
                    throw UsageError{
                        "--allow-failure tolerates a non-zero MSBuild exit "
                        "code; the default evaluation channel runs no "
                        "MSBuild build (combine it with --record or "
                        "--full-build)",
                        usage};
                }
                if (inv.msbuild_all
                    && (!inv.msbuild_config.empty()
                        || !inv.msbuild_platform.empty()))
                {
                    throw UsageError{
                        "--all builds every declared "
                        "Configuration|Platform; --config/--platform "
                        "select exactly one",
                        usage};
                }
                if (inv.msbuild_all && !inv.compile_db.empty())
                {
                    throw UsageError{
                        "--all writes one compile_commands.json per "
                        "configuration; --compile-commands cannot "
                        "name them all",
                        usage};
                }
            }
        }

        if (*cmd == Invocation::Cmd::Graph)
        {
            const bool symbol_mode = !inv.graph_symbol.empty();
            if (symbol_mode == inv.graph_modules)
            {
                throw UsageError{
                    "graph needs exactly one mode: --symbol <sym> or --modules",
                    usage};
            }
            if (!symbol_mode && depth_seen)
            {
                throw UsageError{
                    "--depth expands an entry symbol; it does not "
                    "apply to --modules",
                    usage};
            }
            if (symbol_mode && inv.min_weight != 1)
            {
                throw UsageError{
                    "--min-weight filters module aggregate edges; "
                    "it does not apply to --symbol",
                    usage};
            }
            if (!depth_seen)
            {
                inv.depth = 2;
            }
        }

        if ((*cmd == Invocation::Cmd::Impact
             || *cmd == Invocation::Cmd::Changes)
            && !depth_seen)
        {
            inv.depth = 3;
        }
        if (saw_no_dispatch && saw_dispatch_fallback)
        {
            throw UsageError{
                "--no-dispatch (pure static view) and --dispatch-fallback "
                "(precise + 0.0 markers) are mutually exclusive",
                usage};
        }
        return std::move(inv);
    }
} // namespace cg::cli::detail
