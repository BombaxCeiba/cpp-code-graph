/**
 * @module cg.cli.hook.refs
 *
 * @brief 钩子家族的引用性质：一次同名出现是读、写、调用还是声明；声明行识别；
 *        被编辑文件里的引用行。
 */
export module cg.cli.hook.refs;

import std;
import cg.util;
import cg.db.schema;
import cg.cli.hook.text;
import cg.cli.hook.childproc;
import cg.cli.hook.symbol;
import cg.cli.hook.impact;

export namespace cg::cli
{
    namespace detail
    {
        /** @brief pos 之前最后一个由标识符字符组成的 token（跳过空白）。 */
        [[nodiscard]]
        auto token_before(std::string_view line, std::size_t pos)
            -> std::string_view
        {
            std::size_t end = pos;
            while (end > 0
                   && std::isspace(static_cast<unsigned char>(line[end - 1])))
            {
                --end;
            }
            std::size_t begin = end;
            while (begin > 0
                   && (std::isalnum(static_cast<unsigned char>(line[begin - 1]))
                       || line[begin - 1] == '_'))
            {
                --begin;
            }
            return line.substr(begin, end - begin);
        }

        /** @brief 出现在名字前的这些词说明是表达式语境，不是声明。 */
        [[nodiscard]]
        auto is_call_context_keyword(std::string_view word) -> bool
        {
            static constexpr std::string_view KEYWORDS[] = {
                "return",
                "co_return",
                "throw",
                "delete",
                "case",
                "sizeof",
                "decltype",
                "new",
                "else",
                "do",
                "if",
                "while",
                "for",
                "switch",
                "co_await",
                "co_yield",
            };
            for (const std::string_view keyword : KEYWORDS)
            {
                if (word == keyword)
                {
                    return true;
                }
            }
            return false;
        }

        /**
         * @brief name 后接 `(` 时，name 前是否有声明所需的类型上下文。
         *
         * @internal 旧实现要求 name 前必须有标识符 token；`IWidgetBase** set(`
         * 的 token_before 为空，声明行因此被误判成引用，行号修正和排除都失效。
         * 这里把尾随的 `*`/`&`/`>`（模板实参）并入类型，并排除 return、赋值、
         * 成员访问等调用语境。
         */
        [[nodiscard]]
        auto callable_declaration_before(
            std::string_view line,
            std::size_t      pos,
            std::string_view kind) -> bool
        {
            std::size_t q = pos;
            while (q > 0
                   && std::isspace(static_cast<unsigned char>(line[q - 1])))
            {
                --q;
            }
            while (q > 0)
            {
                const char c = line[q - 1];
                if (c == '>' && q >= 2 && line[q - 2] == '-')
                {
                    return false; // ptr->name(：成员调用
                }
                if (c == '*' || c == '&' || c == '>')
                {
                    --q;
                }
                else if (c == ':' && q >= 2 && line[q - 2] == ':')
                {
                    // 连同限定符一起吃掉：`void Foo::bar(` 是声明，而
                    // 行首的 `std::move(` 是调用；只看 `::` 会混淆两者。
                    q -= 2;
                    while (q > 0
                           && (std::isalnum(
                                   static_cast<unsigned char>(line[q - 1]))
                               || line[q - 1] == '_'))
                    {
                        --q;
                    }
                }
                else
                {
                    break;
                }
                while (q > 0
                       && std::isspace(static_cast<unsigned char>(line[q - 1])))
                {
                    --q;
                }
            }
            const std::string_view before = token_before(line, q);
            if (is_call_context_keyword(before))
            {
                return false;
            }
            if (q > 0)
            {
                const char c = line[q - 1];
                if (c == '.' || c == '=' || c == '(' || c == ',' || c == '['
                    || c == '+' || c == '-' || c == '/' || c == '%' || c == '<'
                    || c == '!' || c == '?' || c == ';' || c == '{' || c == '}')
                {
                    return false;
                }
                return true;
            }
            // 行首的构造/析构声明：`Foo(` / `~Foo(`。
            return kind == "constructor" || kind == "destructor";
        }

        /** @brief 一次同名出现到底是读取、写入、调用、取址还是声明。 */
        enum class ReferenceNature : std::uint8_t
        {
            Read,
            Write,
            Call,
            Address,
            Other,
            Declaration,
        };

        /** @brief 一次同名出现的性质，以及它是否为 `.name`/`->name` 形态。 */
        struct ReferenceFacts
        {
            ReferenceNature nature = ReferenceNature::Other;
            bool            member_access = false;
            bool            found = false;
        };

        /**
         * @brief 成员链起点：从名字位置回跳 `.`/`->`/`::` 与接收者标识符。
         *
         * @internal `++counters_->session_calls` 的 `++` 并不紧贴名字，必须
         *           跳过 `.`/`->`/`::` 与接收者标识符后再判断。
         */
        [[nodiscard]]
        auto chain_begin_in_masked(std::string_view masked, std::size_t at)
            -> std::size_t
        {
            std::size_t chain = at;
            while (true)
            {
                while (chain > 0
                       && std::isspace(
                           static_cast<unsigned char>(masked[chain - 1])))
                {
                    --chain;
                }
                if (chain > 0 && masked[chain - 1] == '.')
                {
                    --chain;
                }
                else if (
                    chain >= 2 && masked[chain - 1] == '>'
                    && masked[chain - 2] == '-')
                {
                    chain -= 2;
                }
                else if (
                    chain >= 2 && masked[chain - 1] == ':'
                    && masked[chain - 2] == ':')
                {
                    chain -= 2;
                }
                else
                {
                    break;
                }
                while (chain > 0
                       && std::isspace(
                           static_cast<unsigned char>(masked[chain - 1])))
                {
                    --chain;
                }
                while (chain > 0 && is_ident_char(masked[chain - 1]))
                {
                    --chain;
                }
            }
            while (
                chain > 0
                && std::isspace(static_cast<unsigned char>(masked[chain - 1])))
            {
                --chain;
            }
            return chain;
        }

        /**
         * @brief 判断掩码行里 name 这次出现的性质。
         *
         * @internal 只看名字前一个字符会把 `out.found = true;` 标成“读取”、把
         * `p->ToString(...)` 标成“读取/取址”，读者会被错误标签带偏。这里按
         * 后缀区分：`=`（非 `==`）与复合赋值/自增自减是写入，`(` 是调用，
         * 成员访问链前有 `&`（或 `std::addressof`）是取址。声明必须排在写入
         * 之前判断，否则 `T field = ...;` 会被当成写字段。
         *
         * `masked` 必须是 `mask_literals` 的输出：位置与原文一致，且字面量里
         * 的假命中已被抹掉。
         */
        [[nodiscard]]
        auto reference_facts_masked(
            std::string_view masked,
            std::string_view name,
            std::string_view symbol_kind) -> ReferenceFacts
        {
            ReferenceFacts facts;
            const auto     found = identifier_position_masked(masked, name);
            if (!found.has_value())
            {
                facts.nature = ReferenceNature::Declaration;
                return facts;
            }
            facts.found = true;
            const std::size_t pos = *found;
            std::size_t       before = pos;
            while (
                before > 0
                && std::isspace(static_cast<unsigned char>(masked[before - 1])))
            {
                --before;
            }
            // `.name` / `->name` 才是成员访问；裸标识符可能是同名局部变量。
            if (before > 0 && masked[before - 1] == '.')
            {
                facts.member_access = true;
            }
            else if (
                before >= 2 && masked[before - 1] == '>'
                && masked[before - 2] == '-')
            {
                facts.member_access = true;
            }
            std::size_t after = skip_spaces_in(masked, pos + name.size());
            // `field[key] += 1` 的下标不改变语句性质：跳过配平的 `[...]` 再看
            // 真正的后缀（否则 B#5 的 map 写入会被标成“读取”）。
            if (after < masked.size() && masked[after] == '[')
            {
                int         bracket = 0;
                std::size_t scan = after;
                bool        closed = false;
                for (; scan < masked.size(); ++scan)
                {
                    if (masked[scan] == '[')
                    {
                        ++bracket;
                    }
                    else if (masked[scan] == ']')
                    {
                        if (--bracket == 0)
                        {
                            ++scan;
                            closed = true;
                            break;
                        }
                    }
                }
                if (closed)
                {
                    after = skip_spaces_in(masked, scan);
                }
            }
            const char suffix = after < masked.size() ? masked[after] : '\0';
            const char suffix2 =
                after + 1 < masked.size() ? masked[after + 1] : '\0';
            const bool assign = suffix == '=' && suffix2 != '=';
            const bool compound =
                (suffix == '+' || suffix == '-' || suffix == '*'
                 || suffix == '/' || suffix == '%' || suffix == '&'
                 || suffix == '|' || suffix == '^')
                && suffix2 == '=';
            const bool        inc_dec = (suffix == '+' && suffix2 == '+')
                                        || (suffix == '-' && suffix2 == '-');
            const bool        call = suffix == '(';
            const std::size_t chain = chain_begin_in_masked(masked, pos);
            const bool        prefix_inc_dec =
                chain >= 2
                && ((masked[chain - 1] == '+' && masked[chain - 2] == '+')
                    || (masked[chain - 1] == '-' && masked[chain - 2] == '-'));
            // 前缀为表达式语境时，后缀 `=`/`;` 不可能是声明（`x = 1;`）。
            bool expression_prefix = facts.member_access || prefix_inc_dec;
            if (before > 0)
            {
                const char c = masked[before - 1];
                if (c == '&' || c == '=' || c == '(' || c == ',' || c == '['
                    || c == '+' || c == '-' || c == '/' || c == '%' || c == '<'
                    || c == '!' || c == '?')
                {
                    expression_prefix = true;
                }
            }
            if (is_call_context_keyword(token_before(masked, pos)))
            {
                expression_prefix = true;
            }
            // 行首/语句起始处的 `x = 1;` 是赋值，不是声明；`T x = 1;`
            // 才是声明。
            const bool statement_start =
                before == 0 || masked[before - 1] == ';'
                || masked[before - 1] == '{' || masked[before - 1] == '}';
            const bool declaration_suffix = (assign || suffix == ';')
                                            && !expression_prefix
                                            && !statement_start;
            if (call)
            {
                if (is_callable_kind(symbol_kind)
                    && callable_declaration_before(masked, pos, symbol_kind))
                {
                    facts.nature = ReferenceNature::Declaration;
                }
                else
                {
                    facts.nature = ReferenceNature::Call;
                }
                return facts;
            }
            if (declaration_suffix)
            {
                facts.nature = ReferenceNature::Declaration;
                return facts;
            }
            if (assign || compound || inc_dec || prefix_inc_dec)
            {
                facts.nature = ReferenceNature::Write;
                return facts;
            }
            // 取址：`&x`，或 `&obj.x` / `std::addressof(obj.x)` 这类成员链。
            const bool ampersand = chain > 0 && masked[chain - 1] == '&'
                                   && !(chain >= 2 && masked[chain - 2] == '&');
            const std::size_t window_start = pos > 48 ? pos - 48 : 0;
            const bool        addressof =
                masked.substr(window_start, pos - window_start)
                    .find("addressof")
                != std::string_view::npos;
            if (ampersand || addressof)
            {
                facts.nature = ReferenceNature::Address;
                return facts;
            }
            facts.nature = ReferenceNature::Read;
            return facts;
        }

        /**
         * @brief 在 near 附近找 name 的声明行（编辑后盘上行号）；找不到返回 0。
         *
         * @internal 更新排队时库里的行号来自本次编辑之前：插入/删除注释会把
         * 声明行整体挪动，直接用旧行号排除会漏掉符号自身的声明。按名字出现
         * 且形似声明（字段/变量）或带返回类型后接 `(`（可调用符号）来定位，
         * 取距旧行号最近的一处。
         */
        [[nodiscard]]
        auto declaration_line_near(
            std::string_view text,
            std::string_view name,
            std::string_view kind,
            std::size_t      near,
            std::size_t      window) -> std::size_t
        {
            if (name.empty() || near == 0)
            {
                return 0;
            }
            const bool        callable = cg::db::is_callable(kind);
            const bool        type_like = cg::db::is_type_like(kind);
            const auto        lines = split_lines(text);
            const std::string masked_text = mask_literals(text);
            const auto        masked_lines = split_lines(masked_text);
            const std::size_t lo = near > window ? near - window : 1;
            const std::size_t hi = std::min(lines.size(), near + window);
            std::size_t       best = 0;
            std::size_t       best_distance = window + 1;
            // gtest 宏展开的符号名（`Suite_Case_Test`）不会字面出现在
            // `TEST(Suite, Case)` 行上；磁盘声明行只能按测试宏识别。
            const bool test_symbol_name =
                name.ends_with("_Test")
                || name.find("_Test::") != std::string_view::npos;
            std::size_t best_test_macro = 0;
            std::size_t best_test_distance = window + 1;
            for (std::size_t line_no = lo; line_no <= hi; ++line_no)
            {
                const std::string_view line = lines[line_no - 1];
                if (is_comment_or_pp_line(line))
                {
                    continue;
                }
                if (test_symbol_name && is_test_macro_line(line))
                {
                    const std::size_t distance =
                        line_no > near ? line_no - near : near - line_no;
                    if (distance < best_test_distance)
                    {
                        best_test_macro = line_no;
                        best_test_distance = distance;
                    }
                }
                const std::string_view masked_line = masked_lines[line_no - 1];
                const auto pos = identifier_position_masked(masked_line, name);
                if (!pos.has_value())
                {
                    continue;
                }
                bool declaration =
                    reference_facts_masked(masked_line, name, kind).nature
                    == ReferenceNature::Declaration;
                if (!declaration && callable)
                {
                    std::size_t after = *pos + name.size();
                    while (after < line.size()
                           && std::isspace(
                               static_cast<unsigned char>(line[after])))
                    {
                        ++after;
                    }
                    declaration =
                        after < line.size() && line[after] == '('
                        && callable_declaration_before(line, *pos, kind);
                }
                if (!declaration && type_like)
                {
                    std::size_t after = *pos + name.size();
                    while (after < line.size()
                           && std::isspace(
                               static_cast<unsigned char>(line[after])))
                    {
                        ++after;
                    }
                    // `using Str = ...` 的别名声明在名字后是 `=`；不认它会漏掉
                    // 磁盘声明行，符号自身随后被扫成“形似声明”引用。
                    declaration = after >= line.size() || line[after] == '{'
                                  || line[after] == ':' || line[after] == ';'
                                  || line[after] == '=';
                }
                if (!declaration && !callable && !type_like)
                {
                    // `enum/struct ... { ... } name = ...;` 的字段声明名在 `}`
                    // 之后；reference_facts 会把它判成“语句起始的写入”。
                    std::size_t before = *pos;
                    while (before > 0
                           && std::isspace(
                               static_cast<unsigned char>(line[before - 1])))
                    {
                        --before;
                    }
                    declaration = before > 0 && line[before - 1] == '}';
                }
                if (!declaration)
                {
                    continue;
                }
                const std::size_t distance =
                    line_no > near ? line_no - near : near - line_no;
                if (distance < best_distance)
                {
                    best = line_no;
                    best_distance = distance;
                }
            }
            return best != 0 ? best : best_test_macro;
        }

        /** @brief 同文件文本引用的一处命中：行号、性质与去缩进的源码片段。 */
        struct TextReference
        {
            std::size_t     line = 0;
            ReferenceNature nature = ReferenceNature::Other;
            std::string     snippet;
        };

        /** @brief 引用性质的展示顺序：写入/读取最具体，声明只做兜底。 */
        [[nodiscard]]
        auto reference_order(ReferenceNature nature) -> int
        {
            switch (nature)
            {
            case ReferenceNature::Write:
                return 0;
            case ReferenceNature::Read:
                return 1;
            case ReferenceNature::Call:
                return 2;
            case ReferenceNature::Address:
                return 3;
            case ReferenceNature::Other:
                return 4;
            default:
                return 5;
            }
        }

        /**
         * @brief 以命中位置为中心截取源码片段（前后各留少量上下文）。
         *
         * @internal 从行首硬裁会把行尾的命中整个切掉，读者看到的是一段不含
         * 目标名字的代码；`jobs` 的片段曾因此看起来像误报。
         */
        [[nodiscard]]
        auto clip_around(
            std::string_view line,
            std::size_t      pos,
            std::size_t      max) -> std::string
        {
            std::size_t lead = 0;
            while (lead < line.size()
                   && std::isspace(static_cast<unsigned char>(line[lead])))
            {
                ++lead;
            }
            const std::string_view trimmed = line.substr(lead);
            pos = pos >= lead ? pos - lead : 0;
            if (trimmed.size() <= max)
            {
                return std::string{trimmed};
            }
            const std::size_t before = max > 8 ? max / 4 : 0;
            std::size_t       begin = pos > before ? pos - before : 0;
            while (begin > 0 && begin < trimmed.size()
                   && cg::util::utf8_is_continuation(trimmed[begin]))
            {
                ++begin;
            }
            std::size_t end = begin + max;
            if (end >= trimmed.size())
            {
                end = trimmed.size();
            }
            else
            {
                while (end > begin
                       && cg::util::utf8_is_continuation(trimmed[end]))
                {
                    --end;
                }
            }
            std::string out;
            if (begin > 0)
            {
                out += "…";
            }
            out += std::string{trimmed.substr(begin, end - begin)};
            if (end < trimmed.size())
            {
                out += "…";
            }
            return out;
        }

        /**
         * @brief 声明区间末行（1 基）：多行 enum/record/初始化器都算声明本身。
         *
         * @internal 只排除声明起始行会把 `Kind::None;` 这样的续行当成“读取”
         * （A#2 的噪音）。按花括号/圆括号深度扫到语句结束：带函数体或聚合体
         * 的声明在配平 `}` 处结束，字段/别名在深度 0 的 `;` 处结束。
         */
        [[nodiscard]]
        auto declaration_range_end(
            const std::vector<std::string_view>& lines,
            std::size_t                          start,
            std::string_view                     symbol_kind) -> std::size_t
        {
            if (start == 0 || start > lines.size())
            {
                return start;
            }
            // 带体声明（可调用 ∪ record/enum——type_alias 不算，别名无体）：
            // 集合经 kind 谓词族组合，原集合逐点保持。
            const bool        body_like = cg::db::is_callable(symbol_kind)
                                          || symbol_kind == "record"
                                          || symbol_kind == "enum";
            int               brace = 0;
            int               paren = 0;
            bool              opened = false;
            const std::size_t limit = std::min(lines.size(), start + 63);
            for (std::size_t line_no = start; line_no <= limit; ++line_no)
            {
                const std::string masked = mask_literals(lines[line_no - 1]);
                for (const char c : masked)
                {
                    if (c == '{')
                    {
                        ++brace;
                        opened = true;
                    }
                    else if (c == '}')
                    {
                        if (brace > 0)
                        {
                            --brace;
                        }
                    }
                    else if (c == '(')
                    {
                        ++paren;
                    }
                    else if (c == ')')
                    {
                        if (paren > 0)
                        {
                            --paren;
                        }
                    }
                }
                if (body_like && opened && brace == 0)
                {
                    return line_no;
                }
                if (!body_like && brace == 0 && paren == 0
                    && masked.find(';') != std::string::npos)
                {
                    return line_no;
                }
            }
            return start;
        }

        /**
         * @brief 源文件里 name 以标识符出现的行（1 基，排除声明区间）。
         *
         * @internal 字段/变量的读取、函数取址都不产生图边；当 impact 报 0 时，
         * 同文件文本引用是最便宜、最不易误导的补充——它只陈述“名字在这里
         * 出现过”，不假装那是调用边。字面量先被 `mask_literals` 抹掉，所以
         * `R"(...)"` 这类原始字符串前缀不会再被当成同名别名；每条命中带上
         * 读取/写入/调用/取址/声明的性质，并按具体程度排序后截断。
         *
         * 字段（`kind == "field"`）开启 `member_access_only`：只有 `.name` /
         * `->name` 才算字段访问。同文件里裸 `name` 与同名局部变量、同名其它
         * 字段无法从文本区分，保留它们会把局部变量的操作误报成字段读取。
         *
         * `exclude_end` 是声明区间末行（含）；传入 0 时只排除 `exclude_line`。
         */
        [[nodiscard]]
        auto same_file_reference_lines(
            std::string_view text,
            std::string_view name,
            std::size_t      exclude_line,
            std::size_t      exclude_end,
            std::size_t      limit,
            std::string_view symbol_kind,
            bool             drop_declaration_like,
            bool             member_access_only) -> std::vector<TextReference>
        {
            std::vector<TextReference> hits;
            if (name.empty())
            {
                return {};
            }
            const auto        lines = split_lines(text);
            const std::string masked_text = mask_literals(text);
            const auto        masked_lines = split_lines(masked_text);
            const std::size_t range_end =
                exclude_end > exclude_line ? exclude_end : exclude_line;
            for (std::size_t i = 0; i < lines.size(); ++i)
            {
                const std::size_t line_no = i + 1;
                if (exclude_line != 0 && line_no >= exclude_line
                    && line_no <= range_end)
                {
                    continue;
                }
                const std::string_view trimmed = lstrip_spaces(lines[i]);
                if (is_comment_or_pp_line(trimmed))
                {
                    continue;
                }
                const ReferenceFacts facts =
                    reference_facts_masked(masked_lines[i], name, symbol_kind);
                if (!facts.found)
                {
                    continue;
                }
                // 纯注释编辑时磁盘声明行才是排除位；行号一旦漂移，符号
                // 自己的声明就会被扫成“形似声明”，对读者纯属噪音。
                if (drop_declaration_like
                    && facts.nature == ReferenceNature::Declaration)
                {
                    continue;
                }
                if (member_access_only && !facts.member_access)
                {
                    continue;
                }
                const auto pos =
                    identifier_position_masked(masked_lines[i], name);
                hits.push_back(
                    TextReference{
                        line_no,
                        facts.nature,
                        clip_around(trimmed, pos.value_or(0), 48)});
            }
            std::stable_sort(
                hits.begin(),
                hits.end(),
                [](const TextReference& a, const TextReference& b)
                {
                    return reference_order(a.nature)
                           < reference_order(b.nature);
                });
            if (hits.size() > limit)
            {
                hits.resize(limit);
            }
            return hits;
        }

        /** @brief 同文件引用命中的可读类别。 */
        [[nodiscard]]
        auto reference_nature_label(ReferenceNature nature) -> std::string_view
        {
            switch (nature)
            {
            case ReferenceNature::Write:
                return "写入";
            case ReferenceNature::Read:
                return "读取";
            case ReferenceNature::Call:
                return "调用";
            case ReferenceNature::Address:
                return "取址";
            case ReferenceNature::Declaration:
                return "形似声明";
            default:
                return "引用";
            }
        }

        /**
         * @brief 字段/变量所属类型的影响面（读取方的可用代理）。
         *
         * @internal 图不建模字段读取，但“谁在用这个类型”能覆盖大量跨文件
         * 读取场景（例如 IndexSummary::symbols 的读取者都在 cli.render）。
         */
        [[nodiscard]]
        auto parent_record_impact(
            HookQueryDb&       db,
            const FileSymbol&  symbol,
            const std::string& file_filter) -> std::optional<ImpactInfo>
        {
            if (symbol.parent.empty() || symbol.line <= 0)
            {
                return std::nullopt;
            }
            // 查询与随后的 impact 是两步：查询让位就不要再用剩余时间启动
            // impact，否则一次慢查询会把两步都推过截止。
            const SymbolQuery query =
                query_symbols(db, symbol.parent, basename_of(file_filter));
            if (query.yielded || hook_deadline_reached(HOOK_IMPACT_TIMEOUT))
            {
                return std::nullopt;
            }
            std::optional<FileSymbol> owner;
            for (const FileSymbol& s : query.symbols)
            {
                if ((s.kind != "record" && s.kind != "enum"
                     && s.kind != "type_alias")
                    || s.name != symbol.parent || s.line <= 0
                    || s.line > symbol.line)
                {
                    continue;
                }
                if (!owner.has_value() || s.line > owner->line)
                {
                    owner = s;
                }
            }
            if (!owner.has_value())
            {
                return std::nullopt;
            }
            return symbol_impact(db, *owner);
        }
    } // namespace detail
} // namespace cg::cli
