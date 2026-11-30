/**
 * @module cg.cli.hook.locate
 *
 * @brief 钩子家族的符号定位：被编辑的落点属于哪个符号
 *        （落点记号、向上声明提示、整文件回退）。
 */
export module cg.cli.hook.locate;

import std;
import cg.db.schema;
import cg.cli.hook.text;
import cg.cli.hook.childproc;
import cg.cli.hook.edit;
import cg.cli.hook.symbol;

export namespace cg::cli
{
    namespace detail
    {
        /** @brief 带盘上证据的落点候选：行距 + 声明核验 + 声明语法角色。 */
        struct NearCandidate
        {
            FileSymbol  symbol;
            std::size_t distance = 0;
            std::size_t disk_line = 0; // 盘上声明行；0 = 未找到（仅库内行号）
            bool        declarator =
                false; // `enum/struct ... { ... } name =` 的外层声明名
        };

        /** @brief 一行的声明判定：是否像 name 的声明与是否声明名角色。 */
        struct LineDeclaration
        {
            bool declares = false;
            bool declarator = false; ///< `}` 之后的声明名
        };

        /**
         * @brief 判定某行是否像 name 的声明，并给出声明名角色。
         *
         * @internal 同行可能同时出现内联类型的 tag 与它声明的字段
         * （`enum class Kind { ... } kind = ...`）。`Kind` 后跟 `:` 是 tag，
         * `kind` 前面是 `}`、后面是 `=` 才是这行真正声明的对象。
         */
        [[nodiscard]]
        auto line_declaration_on(
            std::string_view line,
            std::string_view name,
            std::string_view kind) -> LineDeclaration
        {
            LineDeclaration verdict;
            const auto      pos = identifier_position(line, name);
            if (!pos.has_value())
            {
                return verdict;
            }
            std::size_t after = *pos + name.size();
            while (after < line.size()
                   && std::isspace(static_cast<unsigned char>(line[after])))
            {
                ++after;
            }
            std::size_t before = *pos;
            while (
                before > 0
                && std::isspace(static_cast<unsigned char>(line[before - 1])))
            {
                --before;
            }
            verdict.declarator = before > 0 && line[before - 1] == '}';
            const char next = after < line.size() ? line[after] : '\0';
            if (cg::db::is_callable(kind))
            {
                verdict.declares = next == '(';
                return verdict;
            }
            if (cg::db::is_type_like(kind))
            {
                verdict.declares = next == '{' || next == ':' || next == ';'
                                   || next == '=' || next == '<'
                                   || next == '\0';
                return verdict;
            }
            const bool member = before > 0
                                && (line[before - 1] == '.'
                                    || (before >= 2 && line[before - 1] == '>'
                                        && line[before - 2] == '-'));
            verdict.declares =
                !member
                && (next == '=' || next == ';' || next == ',' || next == '{'
                    || next == '[' || next == '\0');
            return verdict;
        }

        /** @brief 盘上声明证据：命中的声明行（1 基；0 = 未找到）与角色。 */
        struct EvidenceSpot
        {
            std::size_t line = 0;
            bool        declarator = false;
        };

        /**
         * @brief 在盘上附近找该符号的声明行证据。
         *
         * 库内行号在“更新排队”或注释插入后会漂移；声明核验同时是选错符号
         * 的最后一道闸：名字若只是恰好出现在附近（构造函数的类名、同行的
         * 枚举 tag），行文本不会呈现声明形态。
         */
        [[nodiscard]]
        auto declaration_evidence(
            const std::vector<std::string_view>& lines,
            std::string_view                     name,
            std::string_view                     kind,
            std::size_t                          near,
            std::size_t                          back,
            std::size_t                          forward) -> EvidenceSpot
        {
            EvidenceSpot best;
            if (lines.empty() || name.empty() || near == 0)
            {
                return best;
            }
            const std::size_t lo = near > back ? near - back : 1;
            const std::size_t hi = std::min(lines.size(), near + forward);
            std::size_t best_distance = std::numeric_limits<std::size_t>::max();
            for (std::size_t line_no = lo; line_no <= hi; ++line_no)
            {
                const std::string_view text = lstrip_spaces(lines[line_no - 1]);
                if (text.empty() || is_comment_or_pp_line(text))
                {
                    continue;
                }
                const LineDeclaration verdict =
                    line_declaration_on(text, name, kind);
                if (!verdict.declares)
                {
                    continue;
                }
                const std::size_t distance =
                    line_no > near ? line_no - near : near - line_no;
                if (distance < best_distance)
                {
                    best = EvidenceSpot{line_no, verdict.declarator};
                    best_distance = distance;
                }
            }
            return best;
        }

        /** @brief 内联类型标签 kind（record/enum/enum_constant）。
         *
         * @internal 集合语义是"同行噪音标签"而非 kind 身份档，无谓词承载，
         * 保持显式比较。
         */
        [[nodiscard]]
        auto is_inline_tag_kind(std::string_view kind) -> bool
        {
            return kind == "record" || kind == "enum"
                   || kind == "enum_constant";
        }

        /**
         * @brief 值候选是否压过内联类型标签候选。
         *
         * @internal 内联类型定义（`enum class Kind { ... } kind =`）里，
         * 被声明的是 `}` 之后那个名字；tag 与枚举常量都只是同行噪音，
         * 不能靠 kind_rank 压过字段（A#2 曾被 `Kind::None` 抢走）。
         */
        [[nodiscard]]
        auto value_beats_tag(
            const NearCandidate& value,
            const NearCandidate& tag) -> bool
        {
            return value.declarator && cg::db::is_value_like(value.symbol.kind)
                   && is_inline_tag_kind(tag.symbol.kind);
        }

        /** @brief 两个近邻候选的偏好：行距 → 声明核验 → 声明角色 → 宏行标题。
         */
        [[nodiscard]]
        auto better_near_candidate(
            const NearCandidate& a,
            const NearCandidate& b) -> bool
        {
            if (a.distance != b.distance)
            {
                return a.distance < b.distance;
            }
            if ((a.disk_line != 0) != (b.disk_line != 0))
            {
                return a.disk_line != 0;
            }
            if (value_beats_tag(a, b))
            {
                return true;
            }
            if (value_beats_tag(b, a))
            {
                return false;
            }
            const int rank_a = kind_rank(a.symbol.kind);
            const int rank_b = kind_rank(b.symbol.kind);
            if (rank_a != rank_b)
            {
                return rank_a < rank_b;
            }
            if (a.symbol.qualified_name.size()
                != b.symbol.qualified_name.size())
            {
                return a.symbol.qualified_name.size()
                       < b.symbol.qualified_name.size();
            }
            if (a.symbol.col != b.symbol.col)
            {
                return a.symbol.col < b.symbol.col;
            }
            return a.symbol.qualified_name < b.symbol.qualified_name;
        }

        /** @brief 收集同文件窗口内的候选，并附上盘上声明证据。 */
        [[nodiscard]]
        auto near_candidates(
            const std::vector<FileSymbol>&       matches,
            const std::string&                   want_file,
            const EditSpan&                      span,
            std::size_t                          window,
            const std::vector<std::string_view>& lines)
            -> std::vector<NearCandidate>
        {
            std::vector<NearCandidate> out;
            if (!span.have_line)
            {
                return out;
            }
            const std::string  want = path_compare_key(want_file);
            const std::int64_t anchor = static_cast<std::int64_t>(span.line);
            for (const FileSymbol& s : matches)
            {
                if (path_compare_key(s.file) != want || s.line <= 0)
                {
                    continue;
                }
                const std::size_t distance =
                    s.line >= anchor
                        ? static_cast<std::size_t>(s.line - anchor)
                        : static_cast<std::size_t>(anchor - s.line);
                if (span.comment_only)
                {
                    if (s.line < anchor || distance > window)
                    {
                        continue;
                    }
                }
                else if (distance > window)
                {
                    continue;
                }
                NearCandidate candidate;
                candidate.symbol = s;
                candidate.distance = distance;
                const std::string_view name =
                    s.name.empty() ? std::string_view{s.qualified_name}
                                   : std::string_view{s.name};
                const EvidenceSpot spot = declaration_evidence(
                    lines,
                    name,
                    s.kind,
                    static_cast<std::size_t>(s.line),
                    /*back=*/2,
                    /*forward=*/6);
                candidate.disk_line = spot.line;
                candidate.declarator = spot.declarator;
                out.push_back(std::move(candidate));
            }
            return out;
        }

        /** @brief 从候选里取最优（含盘上声明核验）。 */
        [[nodiscard]]
        auto pick_best_near(
            const std::vector<FileSymbol>&       matches,
            const std::string&                   want_file,
            const EditSpan&                      span,
            std::size_t                          window,
            const std::vector<std::string_view>& lines)
            -> std::optional<NearCandidate>
        {
            std::vector<NearCandidate> candidates =
                near_candidates(matches, want_file, span, window, lines);
            if (candidates.empty())
            {
                return std::nullopt;
            }
            return *std::min_element(
                candidates.begin(),
                candidates.end(),
                better_near_candidate);
        }

        /** @brief 向上扫描到的声明候选：token 与其所在行。 */
        struct TokenHint
        {
            std::string token;
            std::size_t line = 0;
        };

        /** @brief 行首缩进（空格/制表符个数）。 */
        [[nodiscard]]
        auto indentation_of(std::string_view line) -> std::size_t
        {
            std::size_t i = 0;
            while (i < line.size() && (line[i] == ' ' || line[i] == '\t'))
            {
                ++i;
            }
            return i;
        }

        /**
         * @brief 从编辑点向上找最近的声明行，给出 (token, 行) 提示。
         *
         * @internal 语义编辑常落在函数体内部，此时落点行的 token 是局部变量/
         * 被调函数，不是被编辑符号。向上找到最近的函数/记录/命名空间声明行
         * 再按 token 查库，命中要求符号行紧贴该声明行（±4 行，容纳多行签名）。
         * 缩进门控：函数体内语句的缩进不小于落点行，跳过它们直到缩进变浅的
         * 声明行，避免在函数体里空转。
         */
        [[nodiscard]]
        auto upward_declaration_hints(
            std::string_view file_text,
            std::size_t      anchor) -> std::vector<TokenHint>
        {
            const auto lines = split_lines(file_text);
            if (anchor == 0 || anchor > lines.size())
            {
                return {};
            }
            const std::size_t anchor_indent = indentation_of(lines[anchor - 1]);
            std::vector<TokenHint> hints;
            std::size_t            candidates = 0;
            for (std::size_t idx = anchor - 1; idx > 0 && candidates < 12;
                 --idx)
            {
                std::string_view text = lines[idx - 1];
                if (anchor_indent > 0
                    && indentation_of(lines[idx - 1]) >= anchor_indent)
                {
                    continue;
                }
                text = lstrip_spaces(text);
                if (text.empty() || is_comment_or_pp_line(text)
                    || text.starts_with("}"))
                {
                    continue;
                }
                const bool control =
                    text.starts_with("if ") || text.starts_with("if(")
                    || text.starts_with("for ") || text.starts_with("for(")
                    || text.starts_with("while ") || text.starts_with("while(")
                    || text.starts_with("switch ")
                    || text.starts_with("switch(") || text.starts_with("catch ")
                    || text.starts_with("catch(") || text.starts_with("return ")
                    || text.starts_with("else ");
                const bool declish =
                    text.starts_with("class ") || text.starts_with("struct ")
                    || text.starts_with("enum ") || text.starts_with("union ")
                    || text.starts_with("namespace ")
                    || text.starts_with("template")
                    || (!control && text.find('(') != std::string_view::npos);
                if (!declish)
                {
                    continue;
                }
                ++candidates;
                std::vector<std::string> tokens;
                collect_tokens(text, tokens);
                for (std::string& token : tokens)
                {
                    hints.push_back({std::move(token), idx});
                }
            }
            return hints;
        }

        /** @brief 在整文件符号集里按行号取“编辑点之前最近的”声明。 */
        [[nodiscard]]
        auto pick_preceding_symbol(
            std::vector<FileSymbol> matches,
            const std::string&      want_file,
            std::size_t             anchor,
            bool containers_only) -> std::optional<FileSymbol>
        {
            const std::string         want = path_compare_key(want_file);
            std::optional<FileSymbol> best;
            for (FileSymbol& s : matches)
            {
                if (path_compare_key(s.file) != want || s.line <= 0
                    || s.line > static_cast<std::int64_t>(anchor))
                {
                    continue;
                }
                if (containers_only)
                {
                    const bool container = cg::db::is_callable(s.kind)
                                           || cg::db::is_type_like(s.kind);
                    if (!container)
                    {
                        continue;
                    }
                }
                if (!best.has_value() || s.line > best->line
                    || (s.line == best->line
                        && better_candidate(s, 0, *best, 0)))
                {
                    best = std::move(s);
                }
            }
            return best;
        }

        /** @brief 在整文件符号集里按行号取“编辑点之后最近的”声明。 */
        [[nodiscard]]
        auto pick_following_symbol(
            std::vector<FileSymbol> matches,
            const std::string&      want_file,
            std::size_t             anchor) -> std::optional<FileSymbol>
        {
            const std::string         want = path_compare_key(want_file);
            std::optional<FileSymbol> best;
            for (FileSymbol& s : matches)
            {
                if (path_compare_key(s.file) != want || s.line <= 0
                    || s.line < static_cast<std::int64_t>(anchor))
                {
                    continue;
                }
                if (!best.has_value() || s.line < best->line
                    || (s.line == best->line
                        && better_candidate(s, 0, *best, 0)))
                {
                    best = std::move(s);
                }
            }
            return best;
        }

        /** @brief 与选中符号同文件同行的其它声明（宏展开会一行叠多个）。 */
        [[nodiscard]]
        auto same_line_symbols(
            const FileSymbol&              chosen,
            const std::vector<FileSymbol>& source) -> std::vector<FileSymbol>
        {
            std::vector<FileSymbol> out;
            const std::string       chosen_file = path_compare_key(chosen.file);
            for (const FileSymbol& s : source)
            {
                if (s.uid != chosen.uid && s.line == chosen.line
                    && path_compare_key(s.file) == chosen_file)
                {
                    out.push_back(s);
                }
            }
            std::ranges::sort(
                out,
                [](const FileSymbol& a, const FileSymbol& b)
                {
                    const int rank_a = kind_rank(a.kind);
                    const int rank_b = kind_rank(b.kind);
                    return rank_a != rank_b
                               ? rank_a < rank_b
                               : a.qualified_name < b.qualified_name;
                });
            return out;
        }

        /**
         * @brief 宏展开行（sqlpp 表宏、gtest TEST）叠出的多个符号里，唯一
         *        以标识符出现在该行文本中的候选——优先于 kind_rank 的
         *        “外层 record”。
         */
        [[nodiscard]]
        auto textual_candidate_in(
            const std::optional<FileSymbol>& chosen,
            const std::vector<FileSymbol>&   same_line,
            std::string_view line_text) -> std::optional<FileSymbol>
        {
            if (!chosen.has_value() || line_text.empty())
            {
                return std::nullopt;
            }
            std::vector<FileSymbol> candidates;
            candidates.push_back(*chosen);
            for (const FileSymbol& s : same_line)
            {
                if (s.uid != chosen->uid && s.line == chosen->line)
                {
                    candidates.push_back(s);
                }
            }
            std::optional<FileSymbol> textual;
            std::size_t               hits = 0;
            for (const FileSymbol& s : candidates)
            {
                const std::string_view name =
                    s.name.empty() ? std::string_view{s.qualified_name}
                                   : s.name;
                if (line_has_identifier(line_text, name))
                {
                    ++hits;
                    if (!textual.has_value())
                    {
                        textual = s;
                    }
                }
            }
            if (hits != 1 || !textual.has_value())
            {
                return std::nullopt;
            }
            return textual;
        }

        /**
         * @brief 定位收尾：盘上声明行核验、字面候选优先与同线噪音清除。
         *
         * @internal 盘上核验到的声明行比库内行号可信：更新排队时库内行号
         *           是编辑前的，注释插入还会把声明整体下推。主符号名已在
         *           行文本中坐实时，同线符号多是宏展开噪音（_sqlpp_name_tag、
         *           构造/析构、成员结构等），不再展示；gtest 宏生成的主符号
         *           名不会字面出现，另按宏行/`_Test` 后缀判定。
         */
        auto finalize_located_symbol(
            std::optional<FileSymbol>            found,
            std::size_t                          disk_line,
            std::size_t                          span_line,
            const std::vector<std::string_view>& lines,
            std::vector<FileSymbol>& out_same) -> std::optional<FileSymbol>
        {
            if (!found.has_value())
            {
                return found;
            }
            const std::size_t line_no =
                disk_line != 0
                    ? disk_line
                    : (found->line > 0 ? static_cast<std::size_t>(found->line)
                                       : span_line);
            const std::string_view text = line_no > 0 && line_no <= lines.size()
                                              ? lines[line_no - 1]
                                              : std::string_view{};
            if (const auto textual =
                    textual_candidate_in(found, out_same, text))
            {
                std::erase_if(
                    out_same,
                    [&](const FileSymbol& s) { return s.uid == textual->uid; });
                found = *textual;
            }
            const std::string_view chosen_name =
                found->name.empty() ? std::string_view{found->qualified_name}
                                    : found->name;
            const bool synthetic_test_symbol =
                chosen_name.ends_with("_Test")
                && !line_has_identifier(text, chosen_name);
            if (line_has_identifier(text, chosen_name)
                || is_test_macro_line(text) || synthetic_test_symbol)
            {
                out_same.clear();
            }
            return found;
        }

        /** @brief 整文件回退路径的收尾：同线声明回填后走定位收尾。 */
        auto finish_located_symbol(
            std::optional<FileSymbol>            chosen,
            std::size_t                          disk_line,
            std::size_t                          span_line,
            const std::vector<FileSymbol>&       all,
            const std::vector<std::string_view>& lines,
            std::vector<FileSymbol>& out_same) -> std::optional<FileSymbol>
        {
            if (chosen.has_value())
            {
                out_same = same_line_symbols(*chosen, all);
            }
            return finalize_located_symbol(
                std::move(chosen),
                disk_line,
                span_line,
                lines,
                out_same);
        }

        /**
         * @brief 定位被编辑符号：落点 token → 向上声明提示 → 枚举整文件。
         *
         * `same_line`（可空）回填同文件同行的其它声明：宏展开（gtest TEST、
         * sqlpp 表宏）会在同一行产出 record/method/field 多层符号，仅报一个
         * 会漏掉采样/阅读真正关心的另一个。
         */
        [[nodiscard]]
        auto locate_edited_symbol(
            HookQueryDb&             db,
            const std::string&       file_path,
            const EditInfo&          info,
            std::vector<FileSymbol>* same_line) -> std::optional<FileSymbol>
        {
            const std::string file_base = basename_of(file_path);
            if (file_base.empty())
            {
                return std::nullopt;
            }
            if (!info.span.have_line)
            {
                return std::nullopt;
            }
            std::vector<FileSymbol>  no_same_line;
            std::vector<FileSymbol>& out_same =
                same_line != nullptr ? *same_line : no_same_line;
            out_same.clear();
            const std::optional<std::string> file_text =
                read_text_file(file_path);
            const std::vector<std::string_view> lines =
                file_text.has_value() ? split_lines(*file_text)
                                      : std::vector<std::string_view>{};
            // 语义编辑若从 doc 注释开始（例如整体替换一个带注释的函数），
            // 落点行本身没有代码 token，函数签名在注释块之后。把匹配锚点
            // 前移到注释块后的第一行代码，否则窗口内一个候选都没有，最终
            // 会退回“前一个符号”。
            EditSpan match_span = info.span;
            if (file_text.has_value())
            {
                if (!info.comment_only && match_span.have_line)
                {
                    std::size_t at =
                        match_span.line > 0 ? match_span.line - 1 : 0;
                    std::size_t advanced = at;
                    while (advanced < lines.size() && advanced - at < 16)
                    {
                        const std::string_view probe =
                            lstrip_spaces(lines[advanced]);
                        if (!probe.empty() && !is_comment_or_pp_line(probe))
                        {
                            break;
                        }
                        ++advanced;
                    }
                    if (advanced != at && advanced < lines.size())
                    {
                        match_span.line = advanced + 1;
                    }
                }
                // 纯注释编辑的目标声明就在注释之后：窗口收到 6 行；语义编辑
                // 仍取落点附近 ±3。24 行的旧窗口会让 20 行外的重载构造函数
                // （B#1）压过落点行上的真正声明。
                const std::size_t window = info.comment_only ? 6 : 3;
                std::size_t       tried = 0;
                // 不在第一个命中 token 处返回：同一行可能同时产出类名与成员名
                // （`SampleImpl::update_cache`），也可能同时产出内联
                // 枚举 tag 与字段（`Kind ... kind =`）。把所有 token 的候选汇总
                // 后按“行距 + 盘上声明核验 + 声明角色”全局选优。
                std::vector<NearCandidate> candidates;
                std::vector<FileSymbol>    pool;
                for (const std::string& token :
                     candidate_tokens(*file_text, match_span))
                {
                    if (++tried > 16)
                    {
                        break;
                    }
                    // 绝对截止前的余量不足时不再派生查询子进程：保留已收集的
                    // 候选，让调用方先把注入发出去（宿主 10 秒硬超时优先）。
                    if (hook_deadline_reached(HOOK_QUERY_TIMEOUT))
                    {
                        break;
                    }
                    const SymbolQuery query =
                        query_symbols(db, token, file_base);
                    for (const FileSymbol& s : query.symbols)
                    {
                        const bool seen = std::ranges::any_of(
                            pool,
                            [&](const FileSymbol& known)
                            { return known.uid == s.uid; });
                        if (!seen)
                        {
                            pool.push_back(s);
                        }
                    }
                    for (NearCandidate& c : near_candidates(
                             query.symbols,
                             file_path,
                             match_span,
                             window,
                             lines))
                    {
                        candidates.push_back(std::move(c));
                    }
                    if (query.yielded)
                    {
                        // 一次查询已用满上限：继续派生只会把 hook 推过宿主
                        // 截止，保留已收集的候选立即收手。
                        break;
                    }
                    // 落点行上已有盘上核验的声明：更远的 token 不可能在
                    // better_near_candidate 的距离排序上赢过它，停止派生查询。
                    if (std::ranges::any_of(
                            candidates,
                            [](const NearCandidate& c)
                            { return c.distance == 0 && c.disk_line != 0; }))
                    {
                        break;
                    }
                }
                if (!candidates.empty())
                {
                    const NearCandidate& best = *std::min_element(
                        candidates.begin(),
                        candidates.end(),
                        better_near_candidate);
                    out_same = same_line_symbols(best.symbol, pool);
                    return finalize_located_symbol(
                        best.symbol,
                        best.disk_line,
                        info.span.line,
                        lines,
                        out_same);
                }
                // 语义编辑落在函数体内：向上找签名行，命中须紧贴该行。
                if (!info.comment_only)
                {
                    tried = 0;
                    for (const TokenHint& hint :
                         upward_declaration_hints(*file_text, match_span.line))
                    {
                        if (++tried > 8)
                        {
                            break;
                        }
                        if (hook_deadline_reached(HOOK_QUERY_TIMEOUT))
                        {
                            break;
                        }
                        const SymbolQuery hint_query =
                            query_symbols(db, hint.token, file_base);
                        if (hint_query.yielded)
                        {
                            break;
                        }
                        for (const FileSymbol& s : hint_query.symbols)
                        {
                            if (path_compare_key(s.file)
                                    != path_compare_key(file_path)
                                || s.line <= 0)
                            {
                                continue;
                            }
                            const std::size_t distance =
                                s.line >= static_cast<std::int64_t>(hint.line)
                                    ? static_cast<std::size_t>(
                                          s.line
                                          - static_cast<std::int64_t>(
                                              hint.line))
                                    : static_cast<std::size_t>(
                                          static_cast<std::int64_t>(hint.line)
                                          - s.line);
                            if (distance <= 4)
                            {
                                out_same =
                                    same_line_symbols(s, hint_query.symbols);
                                const std::string_view name =
                                    s.name.empty()
                                        ? std::string_view{s.qualified_name}
                                        : std::string_view{s.name};
                                const std::size_t disk_line =
                                    declaration_evidence(
                                        lines,
                                        name,
                                        s.kind,
                                        static_cast<std::size_t>(s.line),
                                        /*back=*/2,
                                        /*forward=*/6)
                                        .line;
                                return finalize_located_symbol(
                                    s,
                                    disk_line,
                                    info.span.line,
                                    lines,
                                    out_same);
                            }
                        }
                    }
                }
            }
            // 最后回退：整文件符号集（昂贵，仅当前两条快路径都没命中）。
            // 空串参数在 Windows 命令行上会被丢弃，故用 `_`（SQL LIKE 的单字符
            // 通配，C++ 侧再按字面 "::" 复核）当“全部符号”针；全限定名含 `::`
            // 的符号也在其中。两轮合并——只查 `_` 会漏掉名字与限定名都不含
            // 下划线的全局符号。
            // 整文件枚举最昂贵（大库上一次可达数秒）：余量不足时不再启动。
            std::vector<FileSymbol> all;
            if (!hook_deadline_reached(HOOK_QUERY_TIMEOUT))
            {
                SymbolQuery all_query = query_symbols(db, "_", file_base);
                const bool  all_yielded = all_query.yielded;
                all = std::move(all_query.symbols);
                if (!all_yielded && !hook_deadline_reached(HOOK_QUERY_TIMEOUT))
                {
                    SymbolQuery more_query = query_symbols(db, "::", file_base);
                    for (FileSymbol& s : more_query.symbols)
                    {
                        const bool seen = std::ranges::any_of(
                            all,
                            [&](const FileSymbol& known)
                            { return known.uid == s.uid; });
                        if (!seen)
                        {
                            all.push_back(std::move(s));
                        }
                    }
                }
            }
            if (auto near = pick_best_near(
                    all,
                    file_path,
                    match_span,
                    info.comment_only ? 12 : 6,
                    lines);
                near.has_value())
            {
                return finish_located_symbol(
                    near->symbol,
                    near->disk_line,
                    info.span.line,
                    all,
                    lines,
                    out_same);
            }
            if (info.comment_only)
            {
                if (auto next =
                        pick_following_symbol(all, file_path, match_span.line);
                    next.has_value())
                {
                    return finish_located_symbol(
                        std::move(next),
                        0,
                        info.span.line,
                        all,
                        lines,
                        out_same);
                }
                return finish_located_symbol(
                    pick_preceding_symbol(
                        all,
                        file_path,
                        match_span.line,
                        /*containers_only=*/false),
                    0,
                    info.span.line,
                    all,
                    lines,
                    out_same);
            }
            if (auto container = pick_preceding_symbol(
                    all,
                    file_path,
                    match_span.line,
                    /*containers_only=*/true);
                container.has_value())
            {
                return finish_located_symbol(
                    std::move(container),
                    0,
                    info.span.line,
                    all,
                    lines,
                    out_same);
            }
            return finish_located_symbol(
                pick_preceding_symbol(
                    all,
                    file_path,
                    match_span.line,
                    /*containers_only=*/false),
                0,
                info.span.line,
                all,
                lines,
                out_same);
        }
    } // namespace detail
} // namespace cg::cli
