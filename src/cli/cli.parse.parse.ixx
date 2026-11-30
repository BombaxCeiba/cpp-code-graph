/**
 * @module cg.cli.parse.parse
 *
 * @brief argv 解析主链 parse_args：命令分派、旗标循环与取值、错误装配。
 *
 * @internal 主链按流程段拆成三个拥有数据的类，名字都在 cg::cli::detail：认
 *           命令的首段 CommandHead 留在本单元；旗标循环段 FlagLoop 在
 *           cg.cli.parse.parse.flags；旗标循环之后的校验段 ParsedArgsCheck
 *           在 cg.cli.parse.parse.checks。parse_args 只负责编排与交接。
 */
export module cg.cli.parse.parse;

import std;
import cg.cli.parse.model;
import cg.cli.parse.usage;
import cg.cli.parse.opts;
import cg.cli.parse.parse.flags;
import cg.cli.parse.parse.checks;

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

namespace cg::cli::detail
{
    /**
     * @brief 解析的首段：认出首个记号是哪个命令，建立待填写的调用请求。
     *
     * @internal `--version`、`help <命令>`、`--help` 不带后续旗标，首段直接
     *           给出完整结果；其余命令记下命令枚举，交给旗标循环段。
     */
    class CommandHead
    {
    public:
        std::span<const std::string>   args;
        Invocation                     inv;
        std::optional<Invocation::Cmd> cmd;

        /**
         * @brief 空参数与未知命令抛用法错误；`--version` 与帮助形式填好
         *        命令位，其余命令记下命令枚举。
         *
         * @return 首段已给出完整结果（不必再走旗标循环）时为真。
         */
        [[nodiscard]]
        auto resolve() -> bool;
    };

    auto CommandHead::resolve() -> bool
    {
        if (args.empty())
        {
            throw UsageError{"missing command", top_usage()};
        }

        inv.output_dir = default_output_dir();

        const std::string& first = args.front();
        if (first == "--version")
        {
            inv.cmd = Invocation::Cmd::Version;
            return true;
        }
        if (first == "help")
        {
            inv.cmd = Invocation::Cmd::Help;
            if (args.size() > 2)
            {
                throw UsageError{
                    "help takes at most one command name",
                    top_usage()};
            }
            if (args.size() == 2)
            {
                if (!command_of(args[1]).has_value())
                {
                    throw UsageError{
                        std::format("unknown command '{}'", args[1]),
                        top_usage()};
                }
                inv.positional.push_back(args[1]);
            }
            return true;
        }
        if (first == "--help" || first == "-h")
        {
            if (args.size() > 1)
            {
                throw UsageError{"--help takes no arguments", top_usage()};
            }
            inv.cmd = Invocation::Cmd::Help;
            return true;
        }
        cmd = command_of(first);
        if (!cmd.has_value())
        {
            if (first.starts_with('-'))
            {
                throw UsageError{
                    "unknown option '" + first
                        + "' (a command must come first)",
                    top_usage()};
            }
            throw UsageError{
                std::format("unknown command '{}'", first),
                top_usage()};
        }
        inv.cmd = *cmd;
        return false;
    }
} // namespace cg::cli::detail

export namespace cg::cli
{

    /**
     * @brief 解析不含 argv[0] 的 argv；任何契约违例抛 UsageError。
     *
     * @internal
     * 操作数边界：trace 恰两个符号（先查——trace 也接受符号）、index 零或
     * 多个根（零 = 档案复跑，运行期无档案时再报可行动错误）、query 类恰一
     * 个、changes 零或多个文件（零 = 管道时读 stdin）、stats 与 check 无。
     * "--opt=value" 拆分使两种拼写统一生效。数字选项（--max、--jobs）同样
     * 数字累加 + 超上限提前钳制（荒谬数字串饱和而非溢出）。操作数计数逐命
     * 令校验。ccg check 需要其模式旗标，在解析期校验使用法错误胜过后续任何
     * 运行时错误（如库缺失）。ccg update 无文件又无 --drain 时无可刷新、无
     * 队列可收敛——解析期拒绝并给出 drain 提示。ccg index 的 --config 永不
     * 可省、-o 只许文件夹（文件路径解析期响亮报错）。
     * ccg graph 双模式互斥（--symbol 与 --modules 恰其一），--depth 只属
     * 入口展开（默认 2：调研实证深度 3 的入口图过大）、--min-weight 只属
     * 模块聚合，错配在解析期拒绝。
     * ccg msbuild 组合规则：--list 是纯注册表读；--all
     * 扇出到每个声明配对；两者都拒绝会点名或引导单次构建的选项；操作数仅
     * --list 可选（此时以 cwd 为注册表根）。逐命令深度默认：impact 与
     * changes 默认比直接邻域走得更远（两者默认深度 3；callers/callees
     * 直接邻域为 1）。
     */
    [[nodiscard]]
    auto parse_args(std::span<const std::string> args) -> Invocation
    {
        detail::CommandHead head;
        head.args = args;
        if (head.resolve())
        {
            return std::move(head.inv);
        }

        detail::FlagLoop loop;
        loop.args = args;
        loop.inv = std::move(head.inv);
        loop.cmd = head.cmd;
        if (loop.run())
        {
            return std::move(loop.inv);
        }

        detail::ParsedArgsCheck check;
        check.inv = std::move(loop.inv);
        check.cmd = loop.cmd;
        check.usage = loop.usage;
        check.min_operands = loop.min_operands;
        check.max_operands = loop.max_operands;
        check.depth_seen = loop.depth_seen;
        check.saw_no_dispatch = loop.saw_no_dispatch;
        check.saw_dispatch_fallback = loop.saw_dispatch_fallback;
        return check.finish();
    }
} // namespace cg::cli
