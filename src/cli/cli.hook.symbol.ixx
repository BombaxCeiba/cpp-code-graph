/**
 * @module cg.cli.hook.symbol
 *
 * @brief 钩子家族的符号查询：进程内查询会话、按名查询、
 *        标识符候选与可调用种类谓词。
 */
export module cg.cli.hook.symbol;

import std;
import cg.util;
import cg.db.schema;
import cg.db.store;
import cg.db.query.lookup;
import cg.cli.hook.text;
import cg.cli.hook.childproc;
import cg.cli.hook.edit;

export namespace cg::cli
{
    namespace detail
    {
        /** @brief 库里的一个符号（注入所需的字段）。 */
        struct FileSymbol
        {
            std::int64_t uid = 0;
            std::int64_t line = 0;
            std::int64_t col = 0;
            std::string  kind;
            std::string  name;
            std::string  qualified_name;
            std::string  file;
            std::string  parent;
        };

        /**
         * @brief PostToolUse 的进程内只读查询会话（进程内直连的混合形态）。
         *
         * @internal
         * 照 pretooluse 处理器的现成模式（只读开库 + 直接调 db 查询函数，毫秒
         * 级）取代逐查询派生 ccg 子进程：一次开库、一次语句表预编译，本次
         * 处理器的全部查询共用。增量 update 派生不在其内——写锁隔离 + 超时
         * 撒手（后台跑完不丢活）的语义保持子进程形态。alive=false 表示打开
         * 失败或某次查询抛出（忙/损坏）：之后所有查询按旧“子进程超时”的同一
         * 语义让位（调用方保留已收集的候选、停止派生），注入文案与旧超时路
         * 径逐字一致。
         */
        struct HookQueryDb
        {
            std::unique_ptr<cg::db::GraphStore> store;
            bool                                alive = false;
        };

        /** @brief 打开查询会话；打不开（忙/损坏/缺库）就带着 alive=false 返回。
         */
        [[nodiscard]]
        auto open_hook_query_db(const std::string& db_path) -> HookQueryDb
        {
            HookQueryDb out;
            try
            {
                out.store = std::make_unique<cg::db::GraphStore>(
                    db_path,
                    HOOK_QUERY_BUSY_MS);
                out.alive = true;
            }
            catch (const std::exception&)
            {
            }
            return out;
        }

        /**
         * @brief 完整符号行 -> 注入所需的轻量形状。
         *
         * @internal 字段集与旧 `ccg query --json`
         * 解析路径（parse_symbol_matches）
         * 完全一致，逐字节等价的注入输出由同一形状保证。
         */
        [[nodiscard]]
        auto file_symbol_of(const cg::db::SymbolRow& row) -> FileSymbol
        {
            FileSymbol s;
            s.uid = row.id;
            s.line = row.line;
            s.col = row.col;
            s.kind = std::string{cg::db::name_of(row.kind)};
            s.name = row.name;
            s.qualified_name = row.qualified_name;
            s.file = row.file;
            s.parent = row.parent;
            return s;
        }

        /** @brief 一次按名查询的结果：命中符号与本次查询是否让位。 */
        struct SymbolQuery
        {
            std::vector<FileSymbol> symbols;
            bool                    yielded = false;
        };

        /**
         * @brief 进程内直连的按名查询：与 `ccg query <needle> --file <filter>
         *        --json` 同判据（分层查找、层合并、路径子串大小写敏感）。
         *
         * @internal `yielded` 标记本次查询是否让位（会话失效/查询抛出）：调用
         * 方据此停止继续派生查询，而不是把"让位"误当成"没有匹配"——与旧子进
         * 程超时同一个旗语，行为等价。
         */
        [[nodiscard]]
        auto query_symbols(
            HookQueryDb&       db,
            const std::string& needle,
            const std::string& file_filter) -> SymbolQuery
        {
            if (!db.alive)
            {
                return SymbolQuery{.symbols = {}, .yielded = true};
            }
            try
            {
                cg::db::SymbolFilter filter;
                filter.file_substring = file_filter;
                const cg::db::FindResult found =
                    cg::db::find_symbols(*db.store, needle, filter);
                SymbolQuery out;
                out.symbols.reserve(found.matches.size());
                for (const cg::db::SymbolRow& row : found.matches)
                {
                    out.symbols.push_back(file_symbol_of(row));
                }
                return out;
            }
            catch (const std::exception&)
            {
                // 让位即弃用会话：后续查询全部按超时语义跳过（同旧级联）。
                db.alive = false;
                return SymbolQuery{.symbols = {}, .yielded = true};
            }
        }

        /** @brief C++ 关键字与常见噪声词（不可能是我们要找的符号名）。 */
        [[nodiscard]]
        auto is_noise_token(std::string_view token) -> bool
        {
            static constexpr std::string_view NOISE[] = {
                "auto",     "bool",     "break",     "case",      "catch",
                "char",     "class",    "const",     "constexpr", "continue",
                "default",  "delete",   "do",        "double",    "else",
                "enum",     "explicit", "extern",    "false",     "float",
                "for",      "friend",   "if",        "inline",    "int",
                "long",     "mutable",  "namespace", "new",       "noexcept",
                "nullptr",  "operator", "override",  "private",   "protected",
                "public",   "return",   "short",     "signed",    "sizeof",
                "static",   "std",      "struct",    "switch",    "template",
                "this",     "throw",    "true",      "try",       "typedef",
                "typename", "union",    "unsigned",  "using",     "virtual",
                "void",     "volatile", "while",     "include",   "define",
            };
            return std::ranges::find(NOISE, token) != std::ranges::end(NOISE);
        }

        /** @brief 从 at 起向右跳过空白；返回停下的位置。 */
        [[nodiscard]]
        auto skip_spaces_in(std::string_view text, std::size_t at)
            -> std::size_t
        {
            while (at < text.size()
                   && std::isspace(static_cast<unsigned char>(text[at])))
            {
                ++at;
            }
            return at;
        }

        /** @brief 从 pos 起向左跳过空白；返回停下的位置。 */
        [[nodiscard]]
        auto skip_spaces_back_in(std::string_view text, std::size_t pos)
            -> std::size_t
        {
            while (pos > 0
                   && std::isspace(static_cast<unsigned char>(text[pos - 1])))
            {
                --pos;
            }
            return pos;
        }

        /** @brief pos 左侧紧邻的标识符（跳过中间空白）；无则空。 */
        [[nodiscard]]
        auto identifier_ending_at(std::string_view text, std::size_t pos)
            -> std::string
        {
            pos = skip_spaces_back_in(text, pos);
            const std::size_t end = pos;
            while (pos > 0 && is_ident_char(text[pos - 1]))
            {
                --pos;
            }
            return pos < end ? std::string{text.substr(pos, end - pos)}
                             : std::string{};
        }

        /** @brief pos 右侧紧邻的标识符（跳过中间空白）；无则空。 */
        [[nodiscard]]
        auto identifier_starting_at(std::string_view text, std::size_t pos)
            -> std::string
        {
            pos = skip_spaces_in(text, pos);
            const std::size_t from = pos;
            while (pos < text.size() && is_ident_char(text[pos]))
            {
                ++pos;
            }
            return from < pos ? std::string{text.substr(from, pos - from)}
                              : std::string{};
        }

        /**
         * @brief 把 `operator` 与其后的符号拼成可查询的完整名字。
         *
         * @internal `operator` 单独出现时被噪音表过滤，`!=` 又不是标识符，
         * 于是 `bool operator!=(...)` 一行产不出任何候选 token。重载运算符
         * 在库里的名字就是 `operator!=`/`operator()`/`operator[]`，按完整
         * 拼写查询即可直接命中。`pos` 指向 `operator` 之后的第一个字符。
         */
        [[nodiscard]]
        auto operator_token_at(std::string_view line, std::size_t pos)
            -> std::string
        {
            if (pos >= line.size())
            {
                return {};
            }
            pos = skip_spaces_in(line, pos);
            if (pos >= line.size())
            {
                return {};
            }
            if (line[pos] == '(')
            {
                const std::size_t close = skip_spaces_in(line, pos + 1);
                return close < line.size() && line[close] == ')'
                           ? "operator()"
                           : std::string{};
            }
            if (line[pos] == '[')
            {
                const std::size_t close = skip_spaces_in(line, pos + 1);
                return close < line.size() && line[close] == ']'
                           ? "operator[]"
                           : std::string{};
            }
            static constexpr std::string_view SYMBOLS = "=!<>+-*/%^&|~,";
            std::size_t                       end = pos;
            while (end < line.size()
                   && SYMBOLS.find(line[end]) != std::string_view::npos
                   && end - pos < 3)
            {
                ++end;
            }
            if (end > pos)
            {
                return "operator" + std::string{line.substr(pos, end - pos)};
            }
            const unsigned char c = static_cast<unsigned char>(line[pos]);
            if (std::isalpha(c) || c == '_')
            {
                std::size_t name_end = pos;
                while (
                    name_end < line.size()
                    && (std::isalnum(static_cast<unsigned char>(line[name_end]))
                        || line[name_end] == '_'))
                {
                    ++name_end;
                }
                // 转换运算符（`operator bool`）；查询不到时无害。
                return std::format(
                    "operator {}",
                    line.substr(pos, name_end - pos));
            }
            return {};
        }

        /** @brief 收集一行里的标识符 token（去重、过滤关键字）。 */
        void collect_tokens(
            std::string_view          line,
            std::vector<std::string>& out)
        {
            std::size_t i = 0;
            while (i < line.size())
            {
                const unsigned char c = static_cast<unsigned char>(line[i]);
                if (std::isalpha(c) || c == '_')
                {
                    const std::size_t begin = i;
                    while (i < line.size())
                    {
                        const unsigned char d =
                            static_cast<unsigned char>(line[i]);
                        if (!std::isalnum(d) && d != '_')
                        {
                            break;
                        }
                        ++i;
                    }
                    const std::string_view token =
                        line.substr(begin, i - begin);
                    if (token == "operator")
                    {
                        const std::string composed = operator_token_at(line, i);
                        const bool        seen = std::ranges::any_of(
                            out,
                            [&](const std::string& known)
                            { return known == composed; });
                        if (!composed.empty() && !seen)
                        {
                            out.emplace_back(composed);
                        }
                        continue;
                    }
                    const bool seen = std::ranges::any_of(
                        out,
                        [&](const std::string& known)
                        { return std::string_view{known} == token; });
                    if (token.size() >= 2 && !is_noise_token(token) && !seen)
                    {
                        out.emplace_back(token);
                    }
                }
                else
                {
                    ++i;
                }
            }
        }

        /** @brief 形如 ALL_CAPS(...) 的宏调用行（其符号来自展开，不在字面上）。
         */
        [[nodiscard]]
        auto looks_like_macro_call(std::string_view text) -> bool
        {
            std::size_t i = 0;
            while (i < text.size()
                   && (std::isalnum(static_cast<unsigned char>(text[i]))
                       || text[i] == '_'))
            {
                ++i;
            }
            if (i == 0 || i >= text.size() || text[i] != '(')
            {
                return false;
            }
            const std::string_view name = text.substr(0, i);
            bool                   saw_letter = false;
            for (const char c : name)
            {
                if (std::isalpha(static_cast<unsigned char>(c)))
                {
                    saw_letter = true;
                    if (std::islower(static_cast<unsigned char>(c)))
                    {
                        return false;
                    }
                }
            }
            return saw_letter;
        }

        /**
         * @brief 取 `using <name> = ...` 声明出的别名（不是别名声明则返回空）。
         *
         * @internal 别名行本身就是“编辑点之后最近的声明行”。单字符别名
         * （`using R = ...`）会被候选 token 的“长度 >= 2”规则丢弃，随后整文件
         * 回退又只按 `_`/`::` 枚举，名字都不含这两者的别名永远不可见；纯注释
         * 编辑因此会滑到后面的变量。这里按声明位置无条件保留别名名。
         */
        [[nodiscard]]
        auto using_alias_name(std::string_view line) -> std::string
        {
            std::string_view text = line;
            while (!text.empty()
                   && std::isspace(static_cast<unsigned char>(text.front())))
            {
                text.remove_prefix(1);
            }
            if (!text.starts_with("using "))
            {
                return {};
            }
            text.remove_prefix(6);
            while (!text.empty()
                   && std::isspace(static_cast<unsigned char>(text.front())))
            {
                text.remove_prefix(1);
            }
            std::size_t end = 0;
            while (end < text.size()
                   && (std::isalnum(static_cast<unsigned char>(text[end]))
                       || text[end] == '_'))
            {
                ++end;
            }
            if (end == 0)
            {
                return {};
            }
            std::size_t after = end;
            while (after < text.size()
                   && std::isspace(static_cast<unsigned char>(text[after])))
            {
                ++after;
            }
            // `using namespace x;` / `using std::foo;` 不是别名声明。
            if (after >= text.size() || text[after] != '=')
            {
                return {};
            }
            return std::string{text.substr(0, end)};
        }

        /** @brief 非空且非噪音的名字去重加入 preferred。 */
        void add_preferred_name(
            std::vector<std::string>& preferred,
            std::string               name)
        {
            if (name.empty() || is_noise_token(name))
            {
                return;
            }
            cg::util::push_unique(preferred, std::move(name));
        }

        /**
         * @brief 把一行里的“声明名”token 提到本行候选的最前面。
         *
         * @internal `SampleImpl::update_cache()` 的声明名在最后一个
         * `::` 之后，字段的声明名在 `=` 之前，函数名在 `(` 之前。查询预算
         * 有限（见 locate 的 tried 上限），按词序硬扫会让外层类名先耗尽预算；
         * 先把这三个位置的名字排到前面，普通标识符保持原相对顺序。
         */
        void prioritize_declaration_tokens(
            std::string_view          line,
            std::vector<std::string>& tokens,
            std::size_t               begin)
        {
            std::vector<std::string> preferred;
            if (const std::size_t scope = line.rfind("::");
                scope != std::string_view::npos)
            {
                add_preferred_name(
                    preferred,
                    identifier_starting_at(line, scope + 2));
            }
            if (const std::size_t paren = line.find('(');
                paren != std::string_view::npos)
            {
                add_preferred_name(
                    preferred,
                    identifier_ending_at(line, paren));
            }
            for (std::size_t at = line.find('='); at != std::string_view::npos;
                 at = line.find('=', at + 1))
            {
                const char prev = at > 0 ? line[at - 1] : '\0';
                const char next = at + 1 < line.size() ? line[at + 1] : '\0';
                if (next == '=' || prev == '=' || prev == '!' || prev == '<'
                    || prev == '>')
                {
                    continue;
                }
                add_preferred_name(preferred, identifier_ending_at(line, at));
                break;
            }
            std::size_t insert_at = begin;
            for (const std::string& want : preferred)
            {
                if (insert_at >= tokens.size())
                {
                    break;
                }
                const auto it = std::find(
                    tokens.begin() + static_cast<std::ptrdiff_t>(insert_at),
                    tokens.end(),
                    want);
                if (it == tokens.end())
                {
                    continue;
                }
                if (it
                    != tokens.begin() + static_cast<std::ptrdiff_t>(insert_at))
                {
                    std::rotate(
                        tokens.begin() + static_cast<std::ptrdiff_t>(insert_at),
                        it,
                        it + 1);
                }
                ++insert_at;
            }
        }

        /** @brief 行首空白剥除（isspace 口径）；返回剥除后的视图。 */
        [[nodiscard]]
        auto lstrip_spaces(std::string_view text) -> std::string_view
        {
            while (!text.empty()
                   && std::isspace(static_cast<unsigned char>(text.front())))
            {
                text.remove_prefix(1);
            }
            return text;
        }

        /**
         * @brief 去掉行首空白后，判断是否为单行注释、块注释起始行、星号行或预处理行。
         *
         * 行级扫描的仓内单点（候选 token、声明定位、落点附近的六处内联判定
         * 收编于此）；带额外前缀的调用方（如 "}" 起始行）自行补一个
         * starts_with 判定。
         */
        [[nodiscard]]
        auto is_comment_or_pp_line(std::string_view line) -> bool
        {
            const std::string_view text = lstrip_spaces(line);
            return text.starts_with("//") || text.starts_with("/*")
                   || text.starts_with("*") || text.starts_with("#");
        }

        /**
         * @brief 编辑落点附近最可能标识被编辑符号的 token。
         *
         * @internal 纯注释编辑时跳过注释/空行，从随后几行声明里取标识符
         * （`// 注释` 正下方那行就是目标声明）；语义编辑从落点行及其相邻行
         * 取。token 查询是索引命中的，比枚举整文件符号快一个数量级。遇到
         * `ALL_CAPS(...)` 宏调用则放弃——宏生成的符号名不在字面上，靠 token
         * 只会命中展开体里的字段，交给整文件回退按行判断。
         */
        [[nodiscard]]
        auto candidate_tokens(std::string_view file_text, const EditSpan& span)
            -> std::vector<std::string>
        {
            if (!span.have_line)
            {
                return {};
            }
            const auto lines = split_lines(file_text);
            if (lines.empty())
            {
                return {};
            }
            std::size_t begin = std::min(span.line - 1, lines.size() - 1);
            if (!span.comment_only && begin > 0)
            {
                --begin;
            }
            const std::size_t        end = std::min(lines.size(), begin + 18);
            std::vector<std::string> tokens;
            for (std::size_t i = begin; i < end && tokens.size() < 32; ++i)
            {
                const std::string_view text = lstrip_spaces(lines[i]);
                if (text.empty() || is_comment_or_pp_line(text))
                {
                    continue;
                }
                if (looks_like_macro_call(text))
                {
                    if (tokens.empty())
                    {
                        // gtest 风格宏（TEST/TEST_F）：库内符号名是宏参数的
                        // 拼接（Suite_Name_Test），参数本身在字面上出现，
                        // 按标识符收集即可被 LIKE 查询命中。旧行为在这里
                        // 直接放弃，导致整文件枚举成为唯一路径。
                        const std::size_t open = text.find('(');
                        if (open != std::string_view::npos
                            && open + 1 < text.size())
                        {
                            collect_tokens(text.substr(open + 1), tokens);
                        }
                        if (tokens.empty())
                        {
                            return {};
                        }
                    }
                    break;
                }
                // 最近的声明行若是 `using `<name>` = ...`，别名名优先于该行其它
                // token（且不受长度过滤），否则单字符别名会整行被跳过。
                const std::size_t line_begin = tokens.size();
                if (const std::string alias = using_alias_name(text);
                    !alias.empty())
                {
                    cg::util::push_unique(tokens, alias);
                }
                collect_tokens(text, tokens);
                prioritize_declaration_tokens(text, tokens, line_begin);
            }
            return tokens;
        }

        /**
         * @brief 同线候选的“声明标题”优先级（宏展开会在一行上叠多层结构）。
         *
         * @internal 集合经 db 层 kind 谓词族组合（原集合逐点保持）：档 1 =
         * 可调用 ∪ 类型别名，档 0 是类型标签（record/enum 无谓词承载，保持
         * 显式比较）。
         */
        [[nodiscard]]
        auto kind_rank(std::string_view kind) -> int
        {
            if (kind == "record" || kind == "enum")
            {
                return 0;
            }
            if (cg::db::is_callable(kind) || kind == "type_alias")
            {
                return 1;
            }
            if (kind == "enum_constant")
            {
                return 2;
            }
            if (kind == "variable")
            {
                return 3;
            }
            return 4;
        }

        /**
         * @brief 两个候选谁更值得报：行距优先；同距按“外层声明 > 字段”与
         *        最短限定名（宏展开的同一行会同时产出 tag、成员结构与字段）。
         */
        [[nodiscard]]
        auto better_candidate(
            const FileSymbol& a,
            std::size_t       a_dist,
            const FileSymbol& b,
            std::size_t       b_dist) -> bool
        {
            if (a_dist != b_dist)
            {
                return a_dist < b_dist;
            }
            const int rank_a = kind_rank(a.kind);
            const int rank_b = kind_rank(b.kind);
            if (rank_a != rank_b)
            {
                return rank_a < rank_b;
            }
            if (a.qualified_name.size() != b.qualified_name.size())
            {
                return a.qualified_name.size() < b.qualified_name.size();
            }
            if (a.col != b.col)
            {
                return a.col < b.col;
            }
            return a.qualified_name < b.qualified_name;
        }

        /**
         * @brief 锚行是否以 gtest 测试宏开始（TEST/TEST_F/TEST_P/TYPED_TEST
         * 等）。
         *
         * @internal 宏展开会在同一行合成 constructor/TestBody/destructor/
         * test_info_ 等符号；它们不是用户可读的“同线声明”，且主符号名
         * （`Suite_Name_Test`）不会字面出现在 `TEST(Suite, Name)` 里。
         */
        [[nodiscard]]
        auto is_test_macro_line(std::string_view line) -> bool
        {
            std::string_view text = line;
            while (!text.empty()
                   && std::isspace(static_cast<unsigned char>(text.front())))
            {
                text.remove_prefix(1);
            }
            std::size_t end = 0;
            while (end < text.size()
                   && (std::isalnum(static_cast<unsigned char>(text[end]))
                       || text[end] == '_'))
            {
                ++end;
            }
            const std::string_view word = text.substr(0, end);
            if (word != "TEST" && word != "TEST_F" && word != "TEST_P"
                && word != "TYPED_TEST" && word != "TYPED_TEST_P")
            {
                return false;
            }
            while (end < text.size()
                   && std::isspace(static_cast<unsigned char>(text[end])))
            {
                ++end;
            }
            return end < text.size() && text[end] == '(';
        }

        /**
         * @brief 可调用符号的 kind（用于区分声明与调用）。
         *
         * @internal 已收编至 db 层 kind 谓词族（cg::db::is_callable，kind 身份
         * 的单一判定点）；本名是钩子的既有调用面与镜像测试靶点，转发保持
         * 调用点不动。
         */
        [[nodiscard]]
        auto is_callable_kind(std::string_view kind) -> bool
        {
            return cg::db::is_callable(kind);
        }

        /**
         * @brief
         * 该种类是否计入"可调用"（function/method/constructor/destructor）。
         *
         * @internal 已收编至 db 层 kind 谓词族（cg::db::is_callable）——两版口径
         * 从此同源，不再靠注释互锚；本名保持既有调用面与镜像测试靶点不动。
         * 析构函数有显式调用形态（`p->~T()`）且声明行与调用行同样需要区分，
         * 两版都收。
         */
        [[nodiscard]]
        auto is_callable_kind(cg::db::SymbolKind kind) -> bool
        {
            return cg::db::is_callable(kind);
        }
    } // namespace detail
} // namespace cg::cli
