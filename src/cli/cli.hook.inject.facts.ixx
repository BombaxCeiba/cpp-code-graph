/**
 * @module cg.cli.hook.inject.facts
 *
 * @brief 钩子家族的注入事实：查找模式识别、候选清单、同名与调用者事实的收集、
 *        shell 查找请求的归一化。
 */
export module cg.cli.hook.inject.facts;

import std;
import cg.util;
import cg.util.shellscan;
import cg.db.schema;
import cg.db.store;
import cg.db.query.lookup;
import cg.db.query.dumpkeys;
import cg.cli.hook.text;
import cg.cli.hook.childproc;
import cg.cli.hook.inject;
import cg.cli.hook.brief;
import cg.cli.hook.symbol;

export namespace cg::cli
{
    namespace detail
    {
        namespace json = cg::util::json;
        namespace shellscan = cg::util::shellscan;

        /** @brief 查找模式首尾剥除口径的空白（空格/制表/换行/回车）。 */
        [[nodiscard]]
        auto is_pattern_space(char c) -> bool
        {
            return c == ' ' || c == '\t' || c == '\n' || c == '\r';
        }

        /**
         * @brief 整段是否为纯标识符（字母/下划线起头，余为字母数字或
         *        下划线）。
         */
        [[nodiscard]]
        auto is_identifier(std::string_view seg) -> bool
        {
            if (seg.empty()
                || !(
                    std::isalpha(static_cast<unsigned char>(seg[0]))
                    || seg[0] == '_'))
            {
                return false;
            }
            return std::ranges::all_of(
                seg.substr(1),
                [](char c)
                {
                    return std::isalnum(static_cast<unsigned char>(c))
                           || c == '_';
                });
        }

        /**
         * @brief 把 Grep 的正则意图剥回标识符链（A::b 形态），剥不动则放弃。
         *
         * @internal 只认"整体就是一个标识符链"的模式：两端可带锚点/词边界装饰
         * （^ $ \b \B 以及 (?<!\w)/(?!\w) 与字面 [A-Za-z0-9_] 形态）与调用形
         * 尾巴（\(\) / \( —— 定调动作的常见写法，剥掉后按链解析）；其余
         * （交替、通配、点号、成员访问 x->f）一律视为非符号查询静默跳过
         * ——PreToolUse 注入只做零噪音的精确补充，不做猜测。
         */
        [[nodiscard]]
        auto grep_pattern_identifier(std::string_view pattern) -> std::string
        {
            std::string s{pattern};
            while (!s.empty() && is_pattern_space(s.front()))
            {
                s.erase(s.begin());
            }
            while (!s.empty() && is_pattern_space(s.back()))
            {
                s.pop_back();
            }
            constexpr std::string_view heads[] =
                {"^", "\\b", "\\B", "(?<!\\w)", "(?<![A-Za-z0-9_])"};
            constexpr std::string_view tails[] =
                {"$", "\\b", "\\B", "(?!\\w)", "(?![A-Za-z0-9_])"};
            bool changed = true;
            while (changed)
            {
                changed = false;
                for (const std::string_view h : heads)
                {
                    if (s.starts_with(h))
                    {
                        s.erase(0, h.size());
                        changed = true;
                    }
                }
                for (const std::string_view t : tails)
                {
                    if (s.ends_with(t))
                    {
                        s.erase(s.size() - t.size());
                        changed = true;
                    }
                }
            }
            // 调用形尾巴：\(\)、\)、\(、) 依次剥掉（锚点剥离之后），让
            // "SampleError::what\(" 这类定调写法落到链解析。开头/中段的
            // 括号不剥——那是复杂正则，整条放弃。
            while (!s.empty())
            {
                if (s.ends_with("\\(\\)"))
                {
                    s.erase(s.size() - 4);
                }
                else if (s.ends_with("\\(") || s.ends_with("\\)"))
                {
                    s.erase(s.size() - 2);
                }
                else if (s.ends_with("(") || s.ends_with(")"))
                {
                    s.pop_back();
                }
                else
                {
                    break;
                }
            }
            std::size_t start = 0;
            bool        ok = !s.empty();
            while (ok)
            {
                const std::size_t      at = s.find("::", start);
                const std::string_view seg =
                    at == std::string::npos
                        ? std::string_view{s}.substr(start)
                        : std::string_view{s}.substr(start, at - start);
                if (!is_identifier(seg))
                {
                    ok = false;
                    break;
                }
                if (at == std::string::npos)
                {
                    break;
                }
                start = at + 2;
            }
            return ok ? s : std::string{};
        }

        /**
         * @brief 把查找模式按顶层交替符拆成分支列表（括号深度 0 的裸 |）。
         *
         * 转义形态 \| 在正则语义里是字面竖线不是交替，不拆；分支内的括号
         * （分组）中的 | 属于该分支自身，不产生新分支。无顶层 | 的输入返回
         * 仅含原文的单元素列表（精确链快路径由此保持与现行逐字节等价）。
         * 出现空分支、括号不平衡（含未闭合分组）、分支总数超过上限，或输
         * 入本身为空串/纯空白时返回空列表——整体视为非符号查找或病态形
         * 态，与多意图拒（宁漏勿猜）同口径静默；空输入的拒同时封死"多
         * pattern 借空串绕过空分支拒"的通路。
         */
        [[nodiscard]]
        auto split_top_alternation(std::string_view pattern)
            -> std::vector<std::string>
        {
            bool all_blank = true;
            for (const char c : pattern)
            {
                if (!is_ascii_space(c))
                {
                    all_blank = false;
                    break;
                }
            }
            if (all_blank)
            {
                return {};
            }
            std::vector<std::string> branches;
            std::size_t              depth = 0;
            std::size_t              start = 0;
            bool                     escaped = false;
            for (std::size_t i = 0; i < pattern.size(); ++i)
            {
                const char c = pattern[i];
                if (escaped)
                {
                    escaped = false;
                    continue;
                }
                if (c == '\\')
                {
                    // 连续两个反斜杠是转义的反斜杠，其后字符未转义。
                    escaped = true;
                    continue;
                }
                if (c == '(')
                {
                    ++depth;
                    continue;
                }
                if (c == ')')
                {
                    if (depth == 0)
                    {
                        return {};
                    }
                    --depth;
                    continue;
                }
                if (c == '|' && depth == 0)
                {
                    branches.emplace_back(pattern.substr(start, i - start));
                    start = i + 1;
                }
            }
            if (depth != 0)
            {
                return {};
            }
            branches.emplace_back(pattern.substr(start));
            for (const std::string& b : branches)
            {
                bool only_blank = true;
                for (const char c : b)
                {
                    if (!is_ascii_space(c))
                    {
                        only_blank = false;
                        break;
                    }
                }
                if (only_blank)
                {
                    return {};
                }
            }
            if (branches.size() > PTU_ALTERNATION_MAX_BRANCHES)
            {
                return {};
            }
            return branches;
        }

        /**
         * @brief 受限正则路径的形态护栏：长度与纯装饰的机械判定。
         *
         * 只放行长度不超过 PTU_REGEX_PATTERN_MAX、含实质内容（剥锚点与空
         * 白后非空）的模式。量词形态不在这里拒绝：引擎按步数上限保护，
         * 带量词的分组、惰性与占有量词都交给引擎判定。方言外的形态由
         * 引擎编译失败兜住（调用点按不命中处理，任何异常形态整体静默）。
         */
        [[nodiscard]]
        auto regex_pattern_allowed(std::string_view pattern) -> bool
        {
            if (pattern.size() > PTU_REGEX_PATTERN_MAX)
            {
                return false;
            }
            // 纯装饰拒：剥锚点与空白后无实质内容（空正则、^$、^^^ 类），
            // 不为其白付一次开库与全表扫描。
            bool has_content = false;
            for (std::size_t i = 0; i < pattern.size() && !has_content; ++i)
            {
                const char c = pattern[i];
                if (is_ascii_space(c) || c == '^' || c == '$')
                {
                    continue;
                }
                if (c == '\\' && i + 1 < pattern.size()
                    && (pattern[i + 1] == 'b' || pattern[i + 1] == 'B'))
                {
                    ++i; // \b / \B 锚点一并剥掉
                    continue;
                }
                has_content = true;
            }
            return has_content;
        }

        /** @brief 汇合层判定树的分支分类结果。 */
        struct LookupBranchIntent
        {
            /// 噪声过滤后存活的标识符链（去重保序；单元素即现行单链快路径）。
            std::vector<std::string> alive;
            /// 非噪声分支的原始文本（保序；正则路径 pattern 与显示串的重拼源，
            /// 噪声分支剔除——正则路径绝不让噪声词复活匹配）。
            std::vector<std::string> non_noise_raw;
            /// 全部分支都是噪声词时为真（不给正则路径机会）。
            bool noise_only = true;
        };

        /**
         * @brief 汇合层的查找意图分类：逐 pattern 顶层交替拆分、去重保序、
         *        标识符判定与噪声过滤。
         *
         * 四臂汇合后统一走本函数（Grep/Search 恒单 pattern，Bash/
         * PowerShell 可带多 pattern）。返回 nullopt 表示整体静默（空输入、
         * 病态拆分形态、分支超限）；否则 alive 为空时进入正则路径判定（仅
         * 当非纯噪声且开关开启），alive 单元素走现行单链出口（字节零变化），
         * 多元素走多词并查。分支去重键：标识符链形态取其 ident，其余取原
         * 始文本（`pi|pi` 与 `rg -e pi -e pi` 都收敛为单分支）。
         */
        [[nodiscard]]
        auto classify_lookup_patterns(const std::vector<std::string>& patterns)
            -> std::optional<LookupBranchIntent>
        {
            if (patterns.empty()
                || std::ranges::all_of(
                    patterns,
                    [](const std::string& p) { return all_spaces(p); }))
            {
                return std::nullopt;
            }
            std::vector<std::string> branches;
            std::vector<std::string> keys;
            for (const std::string& p : patterns)
            {
                const std::vector<std::string> parts = split_top_alternation(p);
                if (parts.empty())
                {
                    return std::nullopt;
                }
                for (const std::string& part : parts)
                {
                    std::string key = grep_pattern_identifier(part);
                    if (key.empty())
                    {
                        key = part;
                    }
                    if (std::ranges::find(keys, key) != keys.end())
                    {
                        continue;
                    }
                    keys.push_back(std::move(key));
                    branches.push_back(part);
                }
            }
            if (branches.size() > PTU_ALTERNATION_MAX_BRANCHES)
            {
                return std::nullopt;
            }
            LookupBranchIntent intent;
            for (const std::string& b : branches)
            {
                const std::string ident = grep_pattern_identifier(b);
                if (ident.empty())
                {
                    intent.non_noise_raw.push_back(b);
                    intent.noise_only = false;
                    continue;
                }
                if (is_noise_token(ident))
                {
                    continue;
                }
                intent.alive.push_back(ident);
                intent.non_noise_raw.push_back(b);
                intent.noise_only = false;
            }
            return intent;
        }

        /** @brief 一个符号的 calls 边 occ 之和（清单的 refs 口径——只算
         *         直接调用，不含 virtual_dispatch）。 */
        [[nodiscard]]
        auto call_occ_of(cg::db::GraphStore& store, const cg::db::SymId id)
            -> std::int64_t
        {
            using cg::db::EdgeType;
            const std::vector<EdgeType> call_types{EdgeType::Calls};
            std::int64_t                occ = 0;
            for (const cg::db::EdgeAggRow& row :
                 cg::db::edges_to(store, id, call_types))
            {
                occ += row.occurrences_sum;
            }
            return occ;
        }

        /**
         * @brief 多命中形态的事实收集：候选清单（清单口径排序）。
         *
         * @internal 条目取可调用同名者（清单的 N 即可调用计数：what 13/check
         * 128）；并列 refs 按展示路径、行号升序稳定排序。全非可调用的同名集
         * （如两个同名 record）退回全集——类型同样是合法搜索目标，以 0 refs
         * 如实列出。收集受截止探针约束，超时返回 nullopt（调用方静默）。
         */
        [[nodiscard]]
        auto collect_candidate_list(
            cg::db::GraphStore&                 store,
            const std::string&                  name,
            const std::vector<PreToolUseBrief>& briefs)
            -> std::optional<CandidateListFacts>
        {
            const bool any_callable = std::ranges::any_of(
                briefs,
                [](const PreToolUseBrief& b)
                { return is_callable_kind(b.kind); });
            std::vector<InjectionListEntry> entries;
            for (const PreToolUseBrief& b : briefs)
            {
                if (any_callable && !is_callable_kind(b.kind))
                {
                    continue;
                }
                InjectionListEntry e;
                e.qualified = qualified_of(b);
                e.kind = std::string{cg::db::name_of(b.kind)};
                e.refs =
                    is_callable_kind(b.kind) ? call_occ_of(store, b.id) : 0;
                e.rel_file = display_path(b.file);
                e.line = b.line;
                entries.push_back(std::move(e));
                if (hook_deadline_reached(PTU_QUERY_MARGIN))
                {
                    return std::nullopt;
                }
            }
            std::ranges::stable_sort(
                entries,
                [](const InjectionListEntry& a, const InjectionListEntry& b)
                {
                    if (a.refs != b.refs)
                    {
                        return a.refs > b.refs;
                    }
                    if (a.rel_file != b.rel_file)
                    {
                        return a.rel_file < b.rel_file;
                    }
                    return a.line < b.line;
                });
            CandidateListFacts f;
            f.name = name;
            f.entries = std::move(entries);
            return f;
        }

        /** @brief 一个调用站点（展示相对路径、行号与该站出现次数）。 */
        struct CallerSite
        {
            std::string  rel_file;
            int          line = 0;
            std::int64_t occ = 0;
        };

        /** @brief 同一调用者的原始边聚合（站点先截前 12 个，再按 occ 降序）。
         */
        struct CallerAgg
        {
            cg::db::SymId           id = 0;
            std::int64_t            occ = 0;
            std::vector<CallerSite> sites;
        };

        /** @brief 取 id 对应的聚合项；没有则追加一项并返回它。 */
        auto caller_agg_of(std::vector<CallerAgg>& agg, cg::db::SymId id)
            -> CallerAgg&
        {
            for (CallerAgg& a : agg)
            {
                if (a.id == id)
                {
                    return a;
                }
            }
            agg.push_back(CallerAgg{id, 0, {}});
            return agg.back();
        }

        /**
         * @brief 收集目标的渲染事实（只读查库；处处受截止探针约束）。
         *
         * @param roots 生成物根推导结果（同名排序"手写在前"的主判定）。
         * @return 事实齐全返回之；无同名集/超预算返回 nullopt（调用方静默）。
         */
        [[nodiscard]]
        auto collect_injection_facts(
            cg::db::GraphStore&    store,
            const PreToolUseBrief& target,
            const GeneratedRoots&  roots) -> std::optional<InjectionFacts>
        {
            InjectionFacts f;
            f.name = target.name;
            f.kind = std::string{cg::db::name_of(target.kind)};
            f.qualified = qualified_of(target);
            f.parent = std::string{key_parent_chain(target.unique_key)};
            f.rel_file = display_path(target.file);
            f.line = target.line;

            // 目标本体的列号与参数表要整行符号记录。
            const auto self_row = cg::db::get_symbol(store, target.id);
            if (!self_row.has_value())
            {
                return std::nullopt;
            }
            f.col = self_row->col;
            if (self_row->param_types.has_value())
            {
                try
                {
                    const json::Document doc =
                        json::Document::parse(*self_row->param_types);
                    const auto arr = doc.root();
                    if (arr.is_array())
                    {
                        for (std::size_t i = 0; i < arr.size(); ++i)
                        {
                            if (const auto v = arr.at(i);
                                v.has_value() && v->is_string())
                            {
                                if (const auto s = v->as_string();
                                    s.has_value())
                                {
                                    f.params.emplace_back(*s);
                                }
                            }
                        }
                    }
                }
                catch (const std::exception&)
                {
                    f.params.clear(); // 残缺参数表按 void 呈现
                }
            }

            // 同名集合：可调用计数（不截断）+ 他者展示行（手写在前、路径序、
            // 截前 6）。briefs 按声明在前的收集序传入即可。批量轻量投影
            // 一次拉齐七个字段（不做限定名），不再逐符号全套物化。
            const std::vector<cg::db::SymId> same_ids =
                cg::db::symbol_ids_by_name(store, target.name);
            if (same_ids.empty())
            {
                return std::nullopt;
            }
            std::vector<PreToolUseBrief> others;
            for (const cg::db::SymbolBrief& brief :
                 cg::db::symbol_briefs(store, same_ids))
            {
                if (brief.id == target.id)
                {
                    continue;
                }
                PreToolUseBrief b;
                b.id = brief.id;
                b.kind = brief.kind;
                b.unique_key = brief.unique_key;
                b.name = brief.name;
                b.file = brief.file;
                b.line = brief.line;
                if (is_callable_kind(b.kind))
                {
                    ++f.same_name_callable;
                }
                others.push_back(std::move(b));
            }
            if (hook_deadline_reached(PTU_QUERY_MARGIN))
            {
                return std::nullopt;
            }
            std::ranges::stable_sort(
                others,
                [&roots](const PreToolUseBrief& a, const PreToolUseBrief& b)
                {
                    const int a_gen = is_generated(a.file, roots) ? 1 : 0;
                    const int b_gen = is_generated(b.file, roots) ? 1 : 0;
                    if (a_gen != b_gen)
                    {
                        return a_gen < b_gen;
                    }
                    return display_path(a.file) < display_path(b.file);
                });
            const std::size_t keep = std::min<std::size_t>(others.size(), 6);
            for (std::size_t i = 0; i < keep; ++i)
            {
                f.same_name_others.push_back(
                    {qualified_of(others[i]),
                     display_path(others[i].file),
                     others[i].line});
            }

            // 调用者：calls + virtual_dispatch 原始边按 edge_id 升序聚合（并列
            // occ 的次序与"先见到者先列"的口径一致），站点按 occ 降序取首。
            std::vector<CallerAgg> agg;
            for (const cg::db::EdgeRow& e :
                 cg::db::caller_edge_rows(store, target.id))
            {
                CallerAgg& a = caller_agg_of(agg, e.src);
                a.occ += e.occurrences;
                if (a.sites.size() < 12)
                {
                    const auto fr = store.file(e.site_file);
                    a.sites.push_back(
                        CallerSite{
                            display_path(fr ? fr->path : "?"),
                            e.site_line,
                            e.occurrences});
                }
            }
            std::ranges::stable_sort(
                agg,
                [](const CallerAgg& a, const CallerAgg& b)
                { return a.occ > b.occ; });
            f.callers_total = agg.size();
            const std::size_t top_callers =
                std::min<std::size_t>(agg.size(), 3);
            for (std::size_t i = 0; i < top_callers; ++i)
            {
                CallerAgg& a = agg[i];
                std::ranges::stable_sort(
                    a.sites,
                    [](const CallerSite& x, const CallerSite& y)
                    { return x.occ > y.occ; });
                const auto row = cg::db::get_symbol(store, a.id);
                if (!row.has_value())
                {
                    continue;
                }
                PreToolUseBrief caller;
                caller.id = row->id;
                caller.kind = row->kind;
                caller.unique_key = row->unique_key;
                caller.name = row->name;
                f.callers.push_back(
                    {qualified_of(caller),
                     a.sites.empty() ? std::string{"?"}
                                     : a.sites.front().rel_file,
                     a.sites.empty() ? 0 : a.sites.front().line,
                     a.occ});
            }

            // 派发档：该符号名下的虚调用点与逐点候选（按 target 键最高置信）。
            const std::vector<cg::db::CallSiteRow> sites =
                cg::db::virtual_sites_of_method(store, target.id);
            if (!sites.empty())
            {
                f.dispatch.present = true;
                f.dispatch.sites = static_cast<int>(sites.size());
                struct CandAgg
                {
                    std::string target_key;
                    std::string confidence;
                    std::string reason;
                    int         rank = 1;
                };
                std::vector<CandAgg> cands;
                for (const cg::db::CallSiteRow& site : sites)
                {
                    if (site.resolved)
                    {
                        ++f.dispatch.resolved;
                    }
                    try
                    {
                        const json::Document doc =
                            json::Document::parse(site.candidates);
                        const auto arr = doc.root();
                        if (!arr.is_array())
                        {
                            continue;
                        }
                        for (std::size_t i = 0; i < arr.size(); ++i)
                        {
                            const auto entry = arr.at(i);
                            if (!entry.has_value() || !entry->is_object())
                            {
                                continue;
                            }
                            CandAgg c;
                            if (const auto t = entry->get("target");
                                t.has_value() && t->is_string())
                            {
                                c.target_key = std::string{*t->as_string()};
                            }
                            if (c.target_key.empty())
                            {
                                continue;
                            }
                            if (const auto cf = entry->get("confidence");
                                cf.has_value() && cf->is_string())
                            {
                                c.confidence = std::string{*cf->as_string()};
                            }
                            else
                            {
                                c.confidence = "low";
                            }
                            if (const auto rs = entry->get("reason");
                                rs.has_value() && rs->is_string())
                            {
                                c.reason = std::string{*rs->as_string()};
                            }
                            c.rank = confidence_rank(c.confidence);
                            const auto it = std::ranges::find_if(
                                cands,
                                [&](const CandAgg& x)
                                { return x.target_key == c.target_key; });
                            if (it == cands.end())
                            {
                                cands.push_back(std::move(c));
                            }
                            else if (c.rank > it->rank)
                            {
                                // 同一目标只保留最高置信的一份。
                                *it = std::move(c);
                            }
                        }
                    }
                    catch (const std::exception&)
                    {
                    }
                }
                std::ranges::stable_sort(
                    cands,
                    [](const CandAgg& a, const CandAgg& b)
                    { return a.rank > b.rank; });
                for (const CandAgg& c : cands)
                {
                    InjectionCandidate               out;
                    std::optional<cg::db::SymbolRow> sym;
                    if (const auto id =
                            cg::db::symbol_id_by_key(store, c.target_key);
                        id.has_value())
                    {
                        sym = cg::db::get_symbol(store, *id);
                    }
                    if (sym.has_value())
                    {
                        out.display_source = std::format(
                            "{}::{}",
                            key_parent_chain(sym->unique_key),
                            sym->name);
                        if (key_parent_chain(sym->unique_key).empty())
                        {
                            out.display_source = sym->name;
                        }
                        out.loc = std::format(
                            "{}:{}",
                            display_path(sym->file),
                            sym->line);
                    }
                    else
                    {
                        out.display_source = c.target_key;
                        out.loc = "?";
                    }
                    out.confidence = c.confidence;
                    out.reason = c.reason;
                    out.rank = c.rank;
                    f.dispatch.candidates.push_back(std::move(out));
                }
            }
            return f;
        }

        /**
         * @brief 归一化后的查找意图：pattern 原样 + 路径过滤串（可空）。
         *
         * 多 pattern 形态（rg -e a -e b、Select-String -Pattern a,b）把其
         * 余 pattern 放进 extra_patterns——多 pattern 与顶层交替同属"多词
         * 并查"（OR 语义同构），由汇合判定层按交替分支同款护栏合并处理；
         * fixed 字面形态永不产生 extra_patterns（见 normalize_shell_lookup）。
         */
        struct ShellLookup
        {
            std::string
                pattern; ///< 首 pattern（单 pattern 形态即唯一 pattern）
            std::vector<std::string>
                        extra_patterns; ///< 其余 pattern（空 = 单 pattern）
            std::string path_filter;
        };

        /**
         * @brief 结构化查找请求的归一化闸门（shell 查找形态的汇合点）。
         *
         * 多个查找单元（rg foo; rg bar）、多路径、通配路径仍是多意图或范
         * 围不明的形态，一律静默放弃（宁漏勿猜）。多 pattern（-e a -e b、
         * -Pattern a,b）是 OR 语义的"多词并查"，与顶层交替同构：非 fixed
         * 形态 2..8 个 pattern 转发进 extra_patterns（合计分支上限与交替
         * 同口径），fixed 形态绝不拆（多 pattern 直接拒）。引擎显式否决单
         * 意图（single=false 的单 pattern 请求——各提取层对多 pattern 均按
         * 数量派生 single，该形态只能来自引擎 JSON 直写）仍拒，作为引擎
         * 语义漂移的防线。fixed 字面串（rg -F / -SimpleMatch）必须本身就
         * 是裸标识符链——剥装饰为恒等——才转发；含元字符/竖线的字面（如
         * -F 'check()'、-F 'a|b'）在找非符号文本，同样放弃。AfterCd 的
         * cwd 提示收窄路径过滤：拼接只会让过滤更准或筛空静默，两个方向
         * 都安全（错误方向永远是漏注入而非错注入）。
         */
        [[nodiscard]]
        auto normalize_shell_lookup(
            const shellscan::ShellExtractOutcome& outcome)
            -> std::optional<ShellLookup>
        {
            if (!outcome.skip_all.empty() || outcome.requests.size() != 1)
            {
                return std::nullopt;
            }
            const shellscan::ShellRequest& request = outcome.requests.front();
            if (request.patterns.empty())
            {
                return std::nullopt;
            }
            if (!request.single && request.patterns.size() == 1)
            {
                return std::nullopt;
            }
            if (request.fixed && request.patterns.size() > 1)
            {
                return std::nullopt;
            }
            if (!request.fixed
                && request.patterns.size() > PTU_ALTERNATION_MAX_BRANCHES)
            {
                return std::nullopt;
            }
            const std::string& pattern = request.patterns.front();
            if (request.fixed && grep_pattern_identifier(pattern) != pattern)
            {
                return std::nullopt;
            }
            if (request.paths.size() > 1)
            {
                return std::nullopt;
            }
            std::string path_filter;
            if (request.paths.size() == 1)
            {
                const std::string& only = request.paths.front();
                if (only.find_first_of("*?[") != std::string::npos)
                {
                    return std::nullopt;
                }
                path_filter = only;
            }
            if (request.path_kind == shellscan::PathKind::AfterCd
                && !request.cwd_hint.empty())
            {
                if (path_filter.empty())
                {
                    path_filter = request.cwd_hint;
                }
                else if (
                    !path_filter.starts_with("/")
                    && path_filter.find(':') == std::string::npos)
                {
                    path_filter = request.cwd_hint + "/" + path_filter;
                }
                // 绝对路径过滤串与 cd 提示无关，保持原样。
            }
            ShellLookup lookup;
            lookup.pattern = pattern;
            lookup.extra_patterns.assign(
                request.patterns.begin() + 1,
                request.patterns.end());
            lookup.path_filter = std::move(path_filter);
            return lookup;
        }
    } // namespace detail
} // namespace cg::cli
