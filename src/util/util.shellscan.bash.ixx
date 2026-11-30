/**
 * @module cg.util.shellscan.bash
 *
 * @brief Bash 命令的查找意图提取：加载前预筛、tree-sitter 遍历（静态文本、命令
 *        收集、管道位置、伪 rg 语境、cd 提示、参数表）、反调 PowerShell 的桥接
 *        与提取主流程。
 */
export module cg.util.shellscan.bash;

import std;
import cg.util.treesit;
import cg.util.cshost;
import cg.util.shellscan.model;
import cg.util.shellscan.rg;
import cg.util.shellscan.powershell;

export namespace cg::util::shellscan
{

    /**
     * @brief Bash 命令的加载前触发词预筛（微秒级成本闸门）。
     *
     * 字节级大小写不敏感扫描：rg 与 sls 要求词边界（前后字节不是
     * 字母/数字/下划线/连字符），select-string 按子串命中（含连字符
     * 本身即天然边界）。预筛只挡成本不判语义——假命中最多白付一次
     * tree-sitter 解析，假漏只会安静跳过，两个方向都安全。
     */
    [[nodiscard]]
    auto bash_mentions_search(std::string_view command) -> bool;

    /**
     * @brief 从一条 Bash 命令文本提取全部 rg 查找请求。
     *
     * 内嵌的 powershell/pwsh -Command 静态串会递归进 PowerShell 引擎
     * 宿主（引擎不可用时该单元静默跳过）。输入与输出均按字节处理
     * （UTF-8 多字节序列不含 ASCII 引号/元字符字节）。
     */
    [[nodiscard]]
    auto extract_bash_queries(std::string_view command) -> ShellExtractOutcome;

} // namespace cg::util::shellscan

namespace cg::util::shellscan
{
    namespace
    {

        namespace ts = cg::util::treesit;

        /// word 级动态成分节点（展开使词义运行期才可知）。
        constexpr std::string_view WORD_DYNAMIC[] = {
            "simple_expansion",
            "command_substitution",
            "process_substitution",
            "string_expansion",
            "expansion",
            "var_assignment",
        };

        /// string 内嵌动态成分节点（比 word 级少 var_assignment）。
        constexpr std::string_view STRING_DYNAMIC[] = {
            "simple_expansion",
            "command_substitution",
            "expansion",
            "string_expansion",
            "process_substitution",
        };

        /// command 子节点里不构成参数的形态（重定向/注释/环境变量前缀）。
        constexpr std::string_view NON_ARGUMENT[] = {
            "file_redirect",
            "comment",
            "heredoc_redirect",
            "variable_assignment",
        };

        /// Bash 里可反调 PowerShell 的宿主命令名。
        constexpr std::string_view PS_BRIDGE_HOSTS[] = {
            "powershell",
            "pwsh",
            "powershell.exe",
            "pwsh.exe",
            "powershell_ise.exe",
        };

        /// 反调旗标（带静态命令串参数）。
        constexpr std::string_view PS_BRIDGE_FLAGS[] = {
            "-command",
            "-c",
            "--command"};

        /// 是否存在使谓词为真的直接子节点（门面遍历助手的短路形态，本模块
        /// 内部使用；含匿名子节点，与树结构取证口径一致）。
        template <typename Fn>
        [[nodiscard]]
        auto any_child(const ts::Node& node, Fn&& fn) -> bool
        {
            const std::uint32_t count = node.child_count();
            for (std::uint32_t i = 0; i < count; ++i)
            {
                if (fn(node.child(i)))
                {
                    return true;
                }
            }
            return false;
        }

        /// ASCII 小写化（多字节 UTF-8 序列的首字节高位为 1，不会命中 a-z）。
        [[nodiscard]]
        auto ascii_lower(std::string_view text) -> std::string
        {
            std::string out;
            out.reserve(text.size());
            for (const char c : text)
            {
                out.push_back(cshost::ascii_lower_byte(c));
            }
            return out;
        }

        /**
         * @brief 节点的静态文本值（去引号）；含动态成分时返回 nullopt。
         *
         * raw_string/string 去首尾引号；word 与
         * number 全文；拼接（concatenation/string_array）递归；其余类型视为
         * 动态。ansii_c_string 的前缀是 $' 两字符（[1:-1] 切法会残留 $，
         * 故取 [2:-1]），且不做 ANSI-C 转义解释——保留原文
         * 让下游标识符链判定自行拒绝，方向仍是宁漏勿猜。
         */
        [[nodiscard]]
        auto cooked_text(const ts::Node& node, std::string_view source)
            -> std::optional<std::string>
        {
            const std::string_view type = node.type();
            const std::string_view text = node.text(source);
            if (type == "raw_string")
            {
                if (text.size() < 2)
                {
                    return std::string{};
                }
                return std::string{text.substr(1, text.size() - 2)};
            }
            if (type == "string" || type == "ansii_c_string")
            {
                const std::size_t prefix = type == "ansii_c_string" ? 2 : 1;
                const bool        dynamic = any_child(
                    node,
                    [](const ts::Node& child)
                    { return detail::in_table(child.type(), STRING_DYNAMIC); });
                if (dynamic)
                {
                    return std::nullopt;
                }
                if (text.size() < prefix + 1)
                {
                    return std::string{};
                }
                return std::string{
                    text.substr(prefix, text.size() - prefix - 1)};
            }
            if (type == "concatenation" || type == "string_array")
            {
                std::string joined;
                const bool  dynamic = any_child(
                    node,
                    [&](const ts::Node& child)
                    {
                        if (child.type() == "comment")
                        {
                            return false;
                        }
                        const auto piece = cooked_text(child, source);
                        if (!piece.has_value())
                        {
                            return true;
                        }
                        joined += *piece;
                        return false;
                    });
                if (dynamic)
                {
                    return std::nullopt;
                }
                return joined;
            }
            if (type == "word" || type == "number")
            {
                const bool dynamic = any_child(
                    node,
                    [](const ts::Node& child)
                    { return detail::in_table(child.type(), WORD_DYNAMIC); });
                if (dynamic)
                {
                    return std::nullopt;
                }
                return std::string{text};
            }
            return std::nullopt;
        }

        /// 先序收集全部 command 节点。
        void collect_commands(
            const ts::Node&        node,
            std::vector<ts::Node>& commands)
        {
            if (node.is_null())
            {
                return;
            }
            if (node.type() == "command")
            {
                commands.push_back(node);
            }
            ts::for_each_child(
                node,
                [&](const ts::Node& child)
                { collect_commands(child, commands); });
        }

        /// 沿父链找最近的规定类型祖先（找不到返回空节点）。
        [[nodiscard]]
        auto ancestor_of_type(const ts::Node& node, std::string_view type)
            -> ts::Node
        {
            for (ts::Node p = node.parent(); !p.is_null(); p = p.parent())
            {
                if (p.type() == type)
                {
                    return p;
                }
            }
            return ts::Node{};
        }

        /// command 在管道中的位置语义（first/middle/last/only）。
        [[nodiscard]]
        auto pipeline_position(const ts::Node& cmd) -> std::string_view
        {
            ts::Node p = cmd.parent();
            while (!p.is_null() && p.type() != "pipeline" && p.type() != "list")
            {
                p = p.parent();
            }
            if (p.is_null() || p.type() != "pipeline")
            {
                return "only";
            }
            std::vector<ts::Node> siblings;
            ts::for_each_child(
                p,
                [&](const ts::Node& child)
                {
                    if (child.type() == "command")
                    {
                        siblings.push_back(child);
                    }
                });
            std::size_t index = 0;
            bool        found = false;
            for (std::size_t i = 0; i < siblings.size(); ++i)
            {
                if (siblings[i] == cmd)
                {
                    index = i;
                    found = true;
                    break;
                }
            }
            if (!found || siblings.size() == 1)
            {
                return "only";
            }
            if (index == 0)
            {
                return "first";
            }
            if (index == siblings.size() - 1)
            {
                return "last";
            }
            return "middle";
        }

        /// command 的 command_name 子节点文本（无则空视图）。
        [[nodiscard]]
        auto command_name_text(const ts::Node& cmd, std::string_view source)
            -> std::string_view
        {
            const std::uint32_t count = cmd.named_child_count();
            for (std::uint32_t i = 0; i < count; ++i)
            {
                const ts::Node child = cmd.named_child(i);
                if (child.type() == "command_name")
                {
                    return child.text(source);
                }
            }
            return {};
        }

        /// function_definition 是否定义了名为 rg 的函数（伪 rg 语境之一）。
        [[nodiscard]]
        auto function_named_rg(const ts::Node& root, std::string_view source)
            -> bool
        {
            return any_child(
                root,
                [&](const ts::Node& def)
                {
                    if (def.type() != "function_definition")
                    {
                        return false;
                    }
                    // 函数名是 field "name"，门面无 field 查询：按语法事实，
                    // 名字节点是其第一个 word 子节点。
                    const std::uint32_t n = def.named_child_count();
                    for (std::uint32_t i = 0; i < n; ++i)
                    {
                        const ts::Node child = def.named_child(i);
                        if (child.type() == "word")
                        {
                            return child.text(source) == "rg";
                        }
                    }
                    return false;
                });
        }

        /// 同串里 alias rg=... 重定义（伪 rg 语境之二）。
        [[nodiscard]]
        auto alias_shadow_rg(
            const std::vector<ts::Node>& commands,
            std::string_view             source) -> bool
        {
            for (const ts::Node& cmd : commands)
            {
                if (command_name_text(cmd, source) != "alias")
                {
                    continue;
                }
                const std::uint32_t n = cmd.named_child_count();
                for (std::uint32_t i = 0; i < n; ++i)
                {
                    const ts::Node child = cmd.named_child(i);
                    if (child.type() == "command_name")
                    {
                        continue;
                    }
                    if (detail::in_table(child.type(), NON_ARGUMENT))
                    {
                        continue;
                    }
                    const auto value = cooked_text(child, source);
                    if (value.has_value() && value->starts_with("rg="))
                    {
                        return true;
                    }
                }
            }
            return false;
        }

        /**
         * @brief rg 单元之前最近的字面 cd 目标（cwd 提示）。
         *
         * 在同一 list/program 内按序找
         * 本命令之前的命令，倒序第一个 cd 带静态目标即提示；遇到 pushd 则
         * 放弃（目录栈语义不可知）。
         */
        [[nodiscard]]
        auto cd_hint_before(const ts::Node& cmd, std::string_view source)
            -> std::optional<std::string>
        {
            ts::Node p = cmd.parent();
            while (!p.is_null() && p.type() != "list" && p.type() != "program")
            {
                p = p.parent();
            }
            if (p.is_null())
            {
                return std::nullopt;
            }
            std::vector<ts::Node> commands;
            collect_commands(p, commands);
            std::size_t index = commands.size();
            for (std::size_t i = 0; i < commands.size(); ++i)
            {
                if (commands[i] == cmd)
                {
                    index = i;
                    break;
                }
            }
            for (std::size_t back = index; back > 0; --back)
            {
                const ts::Node&        prev = commands[back - 1];
                const std::string_view name = command_name_text(prev, source);
                if (name == "pushd")
                {
                    return std::nullopt;
                }
                if (name == "cd")
                {
                    // 第一个参数（跳过 command_name 与非参数形态）。
                    const std::uint32_t n = prev.named_child_count();
                    bool                took_name = false;
                    for (std::uint32_t i = 0; i < n; ++i)
                    {
                        const ts::Node child = prev.named_child(i);
                        if (child.type() == "command_name")
                        {
                            took_name = true;
                            continue;
                        }
                        if (!took_name
                            || detail::in_table(child.type(), NON_ARGUMENT))
                        {
                            continue;
                        }
                        const auto value = cooked_text(child, source);
                        if (value.has_value())
                        {
                            return value;
                        }
                        return std::nullopt; // cd 目标动态：提示放弃
                    }
                }
            }
            return std::nullopt;
        }

        /// 命令的静态参数表（跳过 command_name 与非参数形态）；任一参数动态
        /// 时 whole_dynamic 置真。
        struct CommandArgs
        {
            std::vector<std::string> args;
            bool                     whole_dynamic = false;
        };

        [[nodiscard]]
        auto command_args(const ts::Node& cmd, std::string_view source)
            -> CommandArgs
        {
            CommandArgs         out;
            const std::uint32_t n = cmd.named_child_count();
            for (std::uint32_t i = 0; i < n; ++i)
            {
                const ts::Node child = cmd.named_child(i);
                if (child.type() == "command_name"
                    || detail::in_table(child.type(), NON_ARGUMENT))
                {
                    continue;
                }
                const auto value = cooked_text(child, source);
                if (!value.has_value())
                {
                    out.whole_dynamic = true;
                    return out;
                }
                out.args.push_back(std::move(*value));
            }
            return out;
        }

        /// Bash 命令里反调 PowerShell 的桥接提取（引擎不可用时静默空手）。
        [[nodiscard]]
        auto ps_bridge_queries(const std::vector<std::string>& args)
            -> ShellExtractOutcome
        {
            ShellExtractOutcome empty;
            for (std::size_t k = 0; k < args.size(); ++k)
            {
                const std::string flag = ascii_lower(args[k]);
                if (!detail::in_table(flag, PS_BRIDGE_FLAGS))
                {
                    continue;
                }
                if (k + 1 < args.size())
                {
                    return extract_ps_queries(args[k + 1]);
                }
            }
            return empty;
        }

    } // namespace

    /// command[at..] 的 ASCII 小写化前缀是否与 needle 全等。
    [[nodiscard]]
    auto lower_prefix_at(
        std::string_view command,
        std::size_t      at,
        std::string_view needle) -> bool
    {
        if (at + needle.size() > command.size())
        {
            return false;
        }
        for (std::size_t k = 0; k < needle.size(); ++k)
        {
            if (cshost::ascii_lower_byte(command[at + k]) != needle[k])
            {
                return false;
            }
        }
        return true;
    }

    /// command[at..at+len) 的前后都不是词成分字节（独立词判定）。
    [[nodiscard]]
    auto shell_word_bounded(
        std::string_view command,
        std::size_t      at,
        std::size_t      len) -> bool
    {
        const bool left_ok =
            at == 0 || !cshost::is_command_word_byte(command[at - 1]);
        const bool right_ok =
            at + len >= command.size()
            || !cshost::is_command_word_byte(command[at + len]);
        return left_ok && right_ok;
    }

    auto bash_mentions_search(std::string_view command) -> bool
    {
        if (command.size() < 2)
        {
            return false;
        }
        // 首字节小写化后才进三联比对，均摊每字节一次比较，微秒级走完。
        for (std::size_t i = 0; i + 2 <= command.size(); ++i)
        {
            char c = command[i];
            if (c >= 'A' && c <= 'Z')
            {
                c = static_cast<char>(c - 'A' + 'a');
            }
            if (c == 'r')
            {
                if (lower_prefix_at(command, i, "rg")
                    && shell_word_bounded(command, i, 2))
                {
                    return true;
                }
            }
            else if (c == 's')
            {
                if (lower_prefix_at(command, i, "sls")
                    && shell_word_bounded(command, i, 3))
                {
                    return true;
                }
                if (lower_prefix_at(command, i, "select-string"))
                {
                    return true;
                }
            }
        }
        return false;
    }

    auto extract_bash_queries(std::string_view command) -> ShellExtractOutcome
    {
        static const ts::Parser parser{ts::bash_language()};
        const ts::Tree          tree = parser.parse(command);
        const ts::Node          root = tree.root_node();

        ShellExtractOutcome outcome;

        if (root.is_null() || root.has_error())
        {
            // 残缺输入的树级闸门（矩阵口径：残缺引号等一切语法错误）。
            outcome.skip = "unterminated-quote";
            return outcome;
        }

        std::vector<ts::Node> commands;
        collect_commands(root, commands);

        if (function_named_rg(root, command)
            || alias_shadow_rg(commands, command))
        {
            outcome.skip_all = "alias-shadow";
            return outcome;
        }

        for (const ts::Node& cmd : commands)
        {
            // 命令替换内的 rg 意义嵌在别的命令的参数里：宁漏勿猜跳过。
            if (!ancestor_of_type(cmd, "command_substitution").is_null())
            {
                continue;
            }
            std::string_view head = command_name_text(cmd, command);
            CommandArgs      parsed = command_args(cmd, command);

            if (head == "command" || head == "env")
            {
                // 剥一层 command/env 包装：仅当紧跟的字面参数恰是 rg。
                if (!parsed.args.empty() && parsed.args.front() == "rg")
                {
                    parsed.args.erase(parsed.args.begin());
                    head = "rg";
                }
                else
                {
                    continue;
                }
            }

            if (detail::in_table(head, PS_BRIDGE_HOSTS))
            {
                ShellExtractOutcome bridged = ps_bridge_queries(parsed.args);
                outcome.requests.insert(
                    outcome.requests.end(),
                    bridged.requests.begin(),
                    bridged.requests.end());
                continue;
            }

            if (head != "rg")
            {
                continue;
            }

            if (parsed.whole_dynamic)
            {
                if (outcome.requests.empty())
                {
                    outcome.skip = "dynamic-argument";
                    return outcome;
                }
                continue;
            }

            auto parsed_rg = detail::parse_rg(parsed.args);
            if (!parsed_rg.reason.empty())
            {
                if (outcome.requests.empty())
                {
                    outcome.skip = std::string{parsed_rg.reason};
                    return outcome;
                }
                continue;
            }

            const std::string_view pos = pipeline_position(cmd);
            if (pos == "middle" || pos == "last")
            {
                parsed_rg.request.path_kind = PathKind::StdinPipe;
            }
            if (const auto hint = cd_hint_before(cmd, command);
                hint.has_value())
            {
                parsed_rg.request.path_kind = PathKind::AfterCd;
                parsed_rg.request.cwd_hint = *hint;
            }
            outcome.requests.push_back(std::move(parsed_rg.request));
        }
        return outcome;
    }

} // namespace cg::util::shellscan
