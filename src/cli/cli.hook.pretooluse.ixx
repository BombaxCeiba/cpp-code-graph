/**
 * @module cg.cli.hook.pretooluse
 *
 * @brief 钩子家族的搜索前处理器 `ccg hook pretooluse` 与三种查询路径
 *        （原地查询、多词查询、正则查询）。
 */
export module cg.cli.hook.pretooluse;

import std;
import cg.util;
import cg.util.cstd;
import cg.util.regex;
import cg.util.shellscan;
import cg.db.hookjournal;
import cg.db.schema;
import cg.db.store;
import cg.db.query.lookup;
import cg.cli.lookup.name;
import cg.cli.parse.model;
import cg.cli.render.disclose;
import cg.cli.scan.names;
import cg.cli.layout;
import cg.cli.hook.lookup;
import cg.cli.hook.text;
import cg.cli.hook.childproc;
import cg.cli.hook.inject;
import cg.cli.hook.edit;
import cg.cli.hook.brief;
import cg.cli.hook.symbol;
import cg.cli.hook.digest;
import cg.cli.hook.changes;
import cg.cli.hook.inject.facts;

export namespace cg::cli
{
    namespace detail
    {
        namespace json = cg::util::json;
        namespace shellscan = cg::util::shellscan;

        /**
         * @brief PreToolUse 静默出口的机会式捎带：借一次本来零输出的调用
         *        把编辑积压的 digest 投递出去。
         *
         * 无人值守会话里 digest 的投递时机原本只有三处（下一次
         * PostToolUse / UserPromptSubmit / SessionStart），agent 做完末轮
         * 编辑转纯查询或总结后，末批积压永不投递——而查询与读文件恰是
         * 那之后最高频的事件，本函数把它们变成第四个投递点。复用
         * PostToolUse 同款 hook_digest_flush(Opportunistic)：钩子库文件
         * 不存在 / 别人正在认领 / 活租约 / 队列未收敛 / 无积压全部零成本
         * 静默，绝不派生子进程（drain 是 Poll 模式的行为）、绝不等待。
         * 投递之后往钩子库记一次投递（观测计数；钩子库不可写时静默放弃）。
         *
         * @param choice 已定位的库（调用方解析过的出口直接复用，零重复
         *               解析）；无库可用的出口不调本函数。
         * @return 恒 0（调用方原样返回）。
         */
        auto pretooluse_opportunistic_flush(const LayoutChoice& choice) -> int
        {
            try
            {
                // 截止探针：本事件离宿主硬超时不足一次 flush 的计算预算
                // （2.5s）时放弃捎带，积压留给下一个时机——绝不为了投递
                // 把一次查询调用推过 10s 硬超时。
                if (hook_deadline_reached(DIGEST_PTU_DEADLINE))
                {
                    return 0;
                }
                const std::optional<std::string> digest = hook_digest_flush(
                    choice,
                    FlushMode::Opportunistic,
                    DIGEST_PTU_BUDGET);
                if (digest.has_value())
                {
                    // 静默出口本无注入，digest 独占信封；发送后清理与
                    // PostToolUse 同序（先认领、后发送、再删除）。
                    emit_hook_context("PreToolUse", *digest);
                    digest_flush_done(choice);
                    (void)cg::db::hookjournal::record_delivery(
                        layout::hook_db_for(choice.db),
                        "pretooluse",
                        cg::util::cstd::epoch_ms());
                }
            }
            catch (const std::exception&)
            {
            }
            return 0;
        }

        /**
         * @brief inv 版捎带入口：静默出口发生在库定位之前时自行解析库。
         *
         * @internal 与 choice 版的分工：run_pretooluse_symbol_query 内的
         *           出口已持有 choice，走 choice 版零重复解析；处理器顶层
         *           的早退出口（工具载荷解析失败、意图弃权等）走本版。
         *           无库 = 无从投递，静默返回。
         */
        auto pretooluse_opportunistic_flush(const Invocation& inv) -> int
        {
            try
            {
                const auto choice = hook_resolved_db(inv);
                if (!choice.has_value())
                {
                    return 0;
                }
                return pretooluse_opportunistic_flush(*choice);
            }
            catch (const std::exception&)
            {
                return 0;
            }
        }

        /**
         * @brief 按标识符链装载同名候选（限定链优先精确匹配，筛空退全集）。
         *
         * @internal 自查询接口层抽出的纯搬移：限定链（A::b 形态）先按
         *           unique_key 父链段精确过滤，筛空退回裸名全集（链猜错
         *           时的宁漏整集兜底）；多词并查与正则路径复用同一装载口
         *           径，保证四臂同名集合逐字节同源。链的分隔位置取尖括号
         *           之外最后一个双冒号：正则路径装进来的是符号名表里的裸
         *           名，模板实例名的双冒号在模板实参里，整个名字才是裸名。
         */
        /** @brief 按裸名拉同名候选的轻量投影（七字段、不做限定名）。 */
        [[nodiscard]]
        auto briefs_by_name(cg::db::GraphStore& store, const std::string& name)
            -> std::vector<PreToolUseBrief>
        {
            std::vector<PreToolUseBrief> out;
            for (const cg::db::SymbolBrief& brief : cg::db::symbol_briefs(
                     store,
                     cg::db::symbol_ids_by_name(store, name)))
            {
                if (brief.name != name)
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
                out.push_back(std::move(b));
            }
            return out;
        }

        [[nodiscard]]
        auto load_briefs_for_ident(
            cg::db::GraphStore& store,
            const std::string&  ident) -> std::vector<PreToolUseBrief>
        {
            const std::size_t sep = chain_separator_of(ident);
            const std::string name =
                sep == std::string::npos ? ident : ident.substr(sep + 2);
            const std::string chain =
                sep == std::string::npos ? std::string{} : ident.substr(0, sep);
            // 链过滤在内存副本上做；筛空退回用全集重试，不回数据库重查。
            const std::vector<PreToolUseBrief> all =
                briefs_by_name(store, name);
            std::vector<PreToolUseBrief> briefs = all;
            if (!chain.empty())
            {
                std::erase_if(
                    briefs,
                    [&](const PreToolUseBrief& b)
                    { return key_parent_chain(b.unique_key) != chain; });
                if (briefs.empty())
                {
                    briefs = all;
                }
            }
            return briefs;
        }

        /**
         * @brief 路径预筛：锚定匹配（等于/前缀/后缀），大小写与分隔符不
         *        敏感。
         *
         * @internal 自查询接口层抽出的纯搬移：带路径过滤时（Grep 的 path
         *           输入或 shell 请求的路径提示/cd 归一）先按定义位置收窄
         *           候选——多命中可能塌缩成唯一（转五行）；筛空由调用方
         *           静默（用户显式收窄了范围，范围外的事实不属于这次查
         *           询）。库内路径是绝对形态：相对过滤串与展示相对路径比
         *           （cwd 在工程内时即工作区相对路径），绝对过滤串与原始
         *           路径比。匹配锚定（等于 / 以"过滤串/"开头 / 以"/过滤
         *           串"结尾），大小写与分隔符不敏感——纯子串会把
         *           core/…/include/core/… 误判进 include/core 过滤。空过滤串
         *           是无操作（全库口径）。
         */
        auto apply_path_prefilter(
            std::vector<PreToolUseBrief>& briefs,
            const std::string&            path_filter) -> void
        {
            if (path_filter.empty())
            {
                return;
            }
            const std::string f = norm_path_filter(path_filter);
            const bool        abs_filter =
                f.find(':') != std::string::npos || f.starts_with("/");
            std::erase_if(
                briefs,
                [&](const PreToolUseBrief& b)
                {
                    const std::string cmp = norm_path_filter(
                        abs_filter ? b.file : display_path(b.file));
                    return !(
                        cmp == f || cmp.starts_with(f + "/")
                        || cmp.ends_with("/" + f));
                });
        }

        /**
         * @brief 查询接口层：标识符链进、注入出（四工具共享的主体）。
         *
         * @internal 原是 Grep 专用处理器 7395 行起的整段主体，抽函数为纯
         *           搬移：库定位到注入渲染零行为差异，唯一变化是路径过滤
         *           串从直接读 tool_input.path 改为参数传入（Grep 臂传入的
         *           值与原取值相同；shell 臂传入归一化后的请求路径或 cd
         *           提示）。意图判定（grep_pattern_identifier + 噪声过滤）
         *           在调用方完成。静默出口（截止/零命中/事实收集失败）经
         *           pretooluse_opportunistic_flush 捎带积压 digest；注入
         *           命中的出口保持纯注入。
         */
        auto run_pretooluse_symbol_query(
            const Invocation&  inv,
            const std::string& ident,
            const std::string& path_filter) -> int
        {
            const auto choice = hook_resolved_db(inv);
            if (!choice.has_value())
            {
                return 0;
            }
            if (hook_deadline_reached(PTU_QUERY_MARGIN))
            {
                // 静默出口捎带：截止探针触发时 flush 自身的入口探针
                // （DIGEST_PTU_DEADLINE 余量）会直接放弃，不追加成本。
                return pretooluse_opportunistic_flush(*choice);
            }
            // 只读开库：短 busy 超时让"撞上写者"直接走静默路径。
            cg::db::GraphStore store{choice->db, 300};
            // 同名候选装载 + 路径预筛（抽出的共享辅助，纯搬移）。
            std::vector<PreToolUseBrief> briefs =
                load_briefs_for_ident(store, ident);
            apply_path_prefilter(briefs, path_filter);
            // 选择器定调：剥装饰后的 pattern 在符号表上唯一命中才注入
            // 五行；多命中（裸名撞同名、重载族）信息不足，注入候选清单；
            // 零命中静默。
            if (briefs.empty() || hook_deadline_reached(PTU_QUERY_MARGIN))
            {
                return pretooluse_opportunistic_flush(*choice);
            }
            if (briefs.size() == 1)
            {
                const GeneratedRoots roots =
                    collect_generated_roots(choice->config_dir);
                const auto facts =
                    collect_injection_facts(store, briefs.front(), roots);
                if (!facts.has_value())
                {
                    return pretooluse_opportunistic_flush(*choice);
                }
                emit_hook_context("PreToolUse", render_injection_v71(*facts));
                return 0;
            }
            const std::size_t tail_sep = ident.rfind("::");
            const std::string bare_name = tail_sep == std::string::npos
                                              ? ident
                                              : ident.substr(tail_sep + 2);
            const auto list = collect_candidate_list(store, bare_name, briefs);
            if (!list.has_value())
            {
                return pretooluse_opportunistic_flush(*choice);
            }
            emit_hook_context("PreToolUse", render_candidate_list(*list));
            return 0;
        }

        /**
         * @brief 多词并查（交替分支 / 多 pattern / 正则多名共用）：逐分支
         *        装载、去重合并，按命中形态分流到既有或新渲染出口，算出要
         *        注入的文本，不发送。
         *
         * 单有效分支（其余分支零命中或噪声丢弃）退化为现行单链出口——
         * 信封与该分支单独查询逐字节相同；多有效分支走多词候选清单；合
         * 计命中超上限只给计数披露行。注入出口保持纯注入（不捎带
         * digest），一切静默出口照常捎带。正则路径带来的未判定名字数不
         * 为零时，每个注入出口的末尾追加步数上限披露行。
         *
         * @param choice          已定位的库。
         * @param terms           有效分支 ident / 正则命中名（保序）。
         * @param display_pattern 首行披露用模式串（已 64B 显示截断）。
         * @param path_filter     路径过滤串（可空，锚定匹配口径同单链）。
         * @param term_unit       首行词口径措辞（"terms" / "names"）。
         * @param undetermined    正则路径因步数上限未判定的名字数；其余
         *                        路径为零，不追加披露行。
         *
         * @internal
         * 每个静默出口带回空值，由调用方决定是捎带（原地路径）还是删票（工
         * 作进程）；原地路径与工作进程调的是同一个函数。
         */
        [[nodiscard]]
        auto render_multi_lookup(
            const LayoutChoice&             choice,
            const std::vector<std::string>& terms,
            const std::string&              display_pattern,
            const std::string&              path_filter,
            std::string_view                term_unit,
            std::size_t undetermined) -> std::optional<std::string>
        {
            if (hook_deadline_reached(PTU_QUERY_MARGIN))
            {
                return std::nullopt;
            }
            cg::db::GraphStore store{choice.db, 300};
            const std::string  note = render_undetermined_note(undetermined);
            // 逐 term 装载 + 预筛 + SymId 去重（保 term 顺序、同 term 内
            // 保装载序，重复命中归首个 term）；每 term 装载后查一次截止
            // 探针（超时整体静默捎带）。
            std::vector<std::size_t> effective; // 有命中的 term 下标
            std::vector<std::vector<PreToolUseBrief>> per_term;
            std::vector<cg::db::SymId>                seen_ids;
            std::size_t                               total = 0;
            for (std::size_t t = 0; t < terms.size(); ++t)
            {
                std::vector<PreToolUseBrief> briefs =
                    load_briefs_for_ident(store, terms[t]);
                apply_path_prefilter(briefs, path_filter);
                std::erase_if(
                    briefs,
                    [&](const PreToolUseBrief& b)
                    {
                        return std::ranges::find(seen_ids, b.id)
                               != seen_ids.end();
                    });
                if (!briefs.empty())
                {
                    for (const PreToolUseBrief& b : briefs)
                    {
                        seen_ids.push_back(b.id);
                    }
                    effective.push_back(t);
                    total += briefs.size();
                }
                per_term.push_back(std::move(briefs));
                if (hook_deadline_reached(PTU_QUERY_MARGIN))
                {
                    return std::nullopt;
                }
            }
            if (total == 0)
            {
                return std::nullopt;
            }
            // 单有效 term：退化为该 term 的现行单链出口（信封字节一致）。
            // 零命中分支不计入、不披露（零命中静默哲学的自然延伸）。
            if (effective.size() == 1)
            {
                const std::size_t                   t = effective.front();
                const std::vector<PreToolUseBrief>& hit = per_term[t];
                if (hit.size() == 1)
                {
                    const GeneratedRoots roots =
                        collect_generated_roots(choice.config_dir);
                    const auto facts =
                        collect_injection_facts(store, hit.front(), roots);
                    if (!facts.has_value())
                    {
                        return std::nullopt;
                    }
                    return append_note_within_budget(
                        render_injection_v71(*facts),
                        note,
                        PTU_INJECTION_BUDGET);
                }
                const std::size_t tail_sep = chain_separator_of(terms[t]);
                const std::string bare_name =
                    tail_sep == std::string::npos
                        ? terms[t]
                        : terms[t].substr(tail_sep + 2);
                const auto list = collect_candidate_list(store, bare_name, hit);
                if (!list.has_value())
                {
                    return std::nullopt;
                }
                return append_note_within_budget(
                    render_candidate_list(*list),
                    note,
                    PTU_INJECTION_BUDGET);
            }
            // 合计超上限：不列清单，只报计数披露行（有输出即注入出口，
            // 不捎带）。
            if (total > PTU_LOOKUP_HITS_MAX)
            {
                return append_note_within_budget(
                    render_overmatch_disclosure(display_pattern, total),
                    note,
                    PTU_INJECTION_BUDGET);
            }
            // 多有效 term 且合计 ≤ 上限：多词候选清单。
            std::vector<MultiLookupEntry> entries;
            for (const std::size_t t : effective)
            {
                for (const PreToolUseBrief& b : per_term[t])
                {
                    MultiLookupEntry e;
                    e.term = terms[t];
                    e.qualified = qualified_of(b);
                    e.kind = std::string{cg::db::name_of(b.kind)};
                    e.refs =
                        is_callable_kind(b.kind) ? call_occ_of(store, b.id) : 0;
                    e.rel_file = display_path(b.file);
                    e.line = b.line;
                    entries.push_back(std::move(e));
                }
            }
            const std::string terms_note =
                std::format("{} {}", effective.size(), term_unit);
            return append_note_within_budget(
                render_multi_lookup_list(display_pattern, terms_note, entries),
                note,
                PTU_INJECTION_BUDGET);
        }

        /**
         * @brief 多词并查的原地形态：定位库、调 render_multi_lookup 算出
         *        文本，有就发送、没有就捎带。参数含义同 render_multi_lookup。
         */
        auto run_pretooluse_multi_lookup(
            const Invocation&               inv,
            const std::vector<std::string>& terms,
            const std::string&              display_pattern,
            const std::string&              path_filter,
            std::string_view                term_unit = "terms",
            std::size_t                     undetermined = 0) -> int
        {
            const auto choice = hook_resolved_db(inv);
            if (!choice.has_value())
            {
                return 0;
            }
            const auto text = render_multi_lookup(
                *choice,
                terms,
                display_pattern,
                path_filter,
                term_unit,
                undetermined);
            if (!text.has_value())
            {
                return pretooluse_opportunistic_flush(*choice);
            }
            emit_hook_context("PreToolUse", *text);
            return 0;
        }

        /**
         * @brief 受限正则路径：符号名表的两层匹配（先全匹配，零命中再
         *        部分匹配），算出要注入的文本，不发送。
         *
         * 只在零存活分支、非纯噪声、开关开启且形态过护栏时被调用。引擎
         * 构造失败（方言外的形态）即静默。两层匹配与截止探针都在符号名
         * 表扫描单元里：截止探针先于一切扫描（含名字物化查询）生效，
         * 物化按段拉取（段间探针可放弃后续段），扫描循环内每 256 名再查
         * 一次活探针；第二层只在第一层零命中、分开关开启且模式不能匹配
         * 空串时重扫一遍，超过名字长度上限的名字直接跳过。匹配调用近
         * 端有一道异常兜底，与入口处的顶层兜底成两道：任何异常都静默
         * 退出。命中名走既有查询/渲染出口：唯一名 → 现行唯一/清单分流；
         * 多名（≤上限）→ 多词清单（符号数合计超上限时仍是一行计数披
         * 露；两者与交替路径共用，四臂同语义由此保证）；超限 → 分级信
         * 封（命中总数、能原样重查的名字里字典序最小的前几名与一行收
         * 窄建议）。步数触限的名字按不命中处理，它们的数目不为零时，
         * 每个注入出口都如实披露；两层都零命中时照旧静默。
         *
         * @internal
         * 从开库那一步起到渲染为止；每个静默出口带回空值，由调用方决定是捎
         * 带（原地路径）还是删票（工作进程）。原地路径与工作进程调的是同一
         * 个函数，所以两边的文本逐字节相同；截止探针按本进程读到的预算变量
         * 工作，启动器派工作进程前已把它们换成工作进程的取值。
         */
        [[nodiscard]]
        auto render_regex_lookup(
            const LayoutChoice& choice,
            const std::string&  pattern,
            const std::string&  path_filter) -> std::optional<std::string>
        {
            if (hook_deadline_reached(PTU_QUERY_MARGIN))
            {
                return std::nullopt;
            }
            cg::db::GraphStore store{choice.db, 300};
            auto engine = cg::util::regex::Pattern::compile(pattern);
            if (!engine.has_value())
            {
                // 构造失败即静默：方言外的形态。
                return std::nullopt;
            }
            // 两层匹配：第一层全匹配是现行语义；零命中且不能匹配空串才
            // 按部分匹配重扫一遍。匹配调用近端兜底：引擎一侧抛出的任何
            // 异常都静默退出。
            std::optional<NameScan> found;
            try
            {
                found = match_symbol_names(
                    store,
                    *engine,
                    pretooluse_regex_partial_enabled(),
                    [&] { return hook_deadline_reached(PTU_QUERY_MARGIN); });
            }
            catch (const std::exception&)
            {
                return std::nullopt;
            }
            // 空值：截止探针触发。命中名为空：两层都零命中，或被空串闸
            // 拦下——即使有名字因步数上限未判定也不注入（宁漏勿拖）。
            if (!found.has_value() || found->matched.empty())
            {
                return std::nullopt;
            }
            const std::string note =
                render_undetermined_note(found->undetermined);
            // 命中名按字符串表行号升序天然去重有序。
            std::vector<std::string> matched = std::move(found->matched);
            if (matched.size() == 1)
            {
                // 唯一命中名：现行单链出口的同款装载与分流（正则命中的
                // 是裸名，无链过滤）。
                std::vector<PreToolUseBrief> briefs =
                    load_briefs_for_ident(store, matched.front());
                apply_path_prefilter(briefs, path_filter);
                if (briefs.empty() || hook_deadline_reached(PTU_QUERY_MARGIN))
                {
                    return std::nullopt;
                }
                if (briefs.size() == 1)
                {
                    const GeneratedRoots roots =
                        collect_generated_roots(choice.config_dir);
                    const auto facts =
                        collect_injection_facts(store, briefs.front(), roots);
                    if (!facts.has_value())
                    {
                        return std::nullopt;
                    }
                    return append_note_within_budget(
                        render_injection_v71(*facts),
                        note,
                        PTU_INJECTION_BUDGET);
                }
                const auto list =
                    collect_candidate_list(store, matched.front(), briefs);
                if (!list.has_value())
                {
                    return std::nullopt;
                }
                return append_note_within_budget(
                    render_candidate_list(*list),
                    note,
                    PTU_INJECTION_BUDGET);
            }
            if (matched.size() > PTU_LOOKUP_HITS_MAX)
            {
                // 能原样重查的命中名：形态过关，且不是噪声词（噪声词当
                // 模式会被入口丢弃）。
                std::vector<std::string_view> requeryable;
                for (const std::string& name : matched)
                {
                    if (requeryable_name_shape(name, PTU_REGEX_PATTERN_MAX)
                        && !is_noise_token(name))
                    {
                        requeryable.push_back(name);
                    }
                }
                return render_overmatch_envelope(
                    pattern,
                    matched.size(),
                    requeryable,
                    PTU_LOOKUP_HITS_MAX,
                    found->undetermined,
                    PTU_INJECTION_BUDGET);
            }
            return render_multi_lookup(
                choice,
                matched,
                pattern,
                path_filter,
                "names",
                found->undetermined);
        }

        /**
         * @brief 受限正则路径的原地形态：截止探针、调 render_regex_lookup 算
         *        出文本，有就发送、没有就捎带。
         *
         * 启动器没走成（拿不到工具调用编号、票写不出、工作进程没起来、剩
         * 余预算不够等一次）或开关关着时由搜索前处理器调它；库定位由调用方
         * 解析过了，这里不再解析。每个出口的最终行为与拆层之前相同：截止、
         * 编译失败、零命中、事实收集失败都捎带，命中是纯注入。匹配与渲染的
         * 说明随 render_regex_lookup。
         */
        auto run_pretooluse_regex_lookup(
            const LayoutChoice& choice,
            const std::string&  pattern,
            const std::string&  path_filter) -> int
        {
            const auto text = render_regex_lookup(choice, pattern, path_filter);
            if (!text.has_value())
            {
                return pretooluse_opportunistic_flush(choice);
            }
            emit_hook_context("PreToolUse", *text);
            return 0;
        }

        /**
         * @brief PreToolUse 处理器：六工具监听（Grep|Bash|PowerShell|Search
         *        的四查找臂 + Read/Glob 纯投递载体），查找意图命中已索引符
         *        号时注入五行事实或候选清单（additionalContext）。
         *
         * Grep 臂直读 pattern/path（原生路径零改动）；Bash/PowerShell 臂先过
         * 微秒级触发词预筛再进方言提取层（Bash 走 tree-sitter 官方语法，
         * PowerShell 走进程内真引擎——命中才付那一次毫秒级解析），产出结构
         * 化查找请求后经归一化闸门；Search 臂按候选字段直读。四方在汇合判
         * 定树处汇合：pattern 按顶层交替（及多 pattern 的 OR 语义）拆分，
         * 逐分支走标识符链判定 + 噪声过滤——存活单分支直通现行单链查询
         * （字节零变化），多分支走多词并查，零存活的非噪声形态在开关开
         * 启时走受限正则路径；查询接口层整段共享。
         *
         * 每个跳过与失败路径都静默（零输出、退出 0）——钩子绝不可拖慢或否
         * 决它观察的工具调用。标识符链与多词路径进程内只读查库，并在每个
         * 昂贵阶段前用截止探针保证毫秒级返回。受限正则路径在拿得到工具调
         * 用编号时由启动器派工作进程去查，启动器最多等一段时限：按时结束就
         * 注入，超时就静默返回、由搜索后钩子补送；没走成启动器就原地查。
         * 静默出口顺带一次机会式 digest 捎带（pretooluse_opportunistic_
         * flush）：无人值守会话里查询/读文件是编辑阶段之后最高频的事件，末
         * 批积压借此投递；Read/Glob 是纯投递载体——不付任何意图提取与查图
         * 成本，进处理器即走快速投递检查。符号注入命中的出口不捎带：1400B
         * 注入信封不与 digest 混排，积压留给下一个静默出口。
         */
        auto hook_pretooluse(const Invocation& inv) -> int
        {
            try
            {
                if (!cg::util::platform::stdin_is_piped())
                {
                    return 0;
                }
                const std::string input(
                    std::istreambuf_iterator<char>{std::cin},
                    {});
                const json::Document doc = json::Document::parse(input);
                const auto           root = doc.root();
                const auto           tool = root.get("tool_name");
                if (!tool.has_value() || !tool->is_string())
                {
                    return pretooluse_opportunistic_flush(inv);
                }
                const auto tool_name = tool->as_string();
                const auto tool_input = root.get("tool_input");
                if (!tool_input.has_value() || !tool_input->is_object())
                {
                    return pretooluse_opportunistic_flush(inv);
                }
                // 纯投递载体：Read/Glob 不做意图提取、不做符号查询，进处理
                // 器即走快速投递检查——这两个工具是无人值守阶段的最高频事
                // 件，绝不能让它们付四臂解析成本。工具名比较一律经 ASCII
                // 大小写折叠：宿主的小写原生名（MiniMax Code 的 grep/read）
                // 与 Claude Code 拼法同享分发。
                if (cg::util::ascii_iequals(*tool_name, "Read")
                    || cg::util::ascii_iequals(*tool_name, "Glob"))
                {
                    return pretooluse_opportunistic_flush(inv);
                }
                // 四工具分支：解析层各自消化方言，统一归一为 pattern 列表
                // （多 pattern 形态并带 extra_patterns）+ 路径过滤串后进共
                // 享的意图判定与查询接口层。
                std::vector<std::string> patterns;
                std::string              path_filter;
                if (cg::util::ascii_iequals(*tool_name, "Grep"))
                {
                    patterns.push_back(member_string(*tool_input, "pattern"));
                    path_filter = member_string(*tool_input, "path");
                }
                else if (
                    cg::util::ascii_iequals(*tool_name, "Bash")
                    || cg::util::ascii_iequals(*tool_name, "PowerShell"))
                {
                    const std::string command =
                        member_string(*tool_input, "command");
                    if (command.empty())
                    {
                        return pretooluse_opportunistic_flush(inv);
                    }
                    // 加载前预筛（微秒级）：绝大多数 shell 命令不是查找，先
                    // 以触发词扫描挡掉——Bash 臂不付 tree-sitter 解析成本；
                    // PowerShell 臂的预筛在提取入口内部完成，未命中不付引
                    // 擎成本，命中才付一次进程内解析（毫秒级）。
                    shellscan::ShellExtractOutcome outcome;
                    if (cg::util::ascii_iequals(*tool_name, "Bash"))
                    {
                        if (!shellscan::bash_mentions_search(command))
                        {
                            return pretooluse_opportunistic_flush(inv);
                        }
                        outcome = shellscan::extract_bash_queries(command);
                    }
                    else
                    {
                        outcome = shellscan::extract_ps_queries(command);
                    }
                    const auto lookup = normalize_shell_lookup(outcome);
                    if (!lookup.has_value())
                    {
                        return pretooluse_opportunistic_flush(inv);
                    }
                    patterns.push_back(std::move(lookup->pattern));
                    for (const std::string& extra : lookup->extra_patterns)
                    {
                        patterns.push_back(extra);
                    }
                    path_filter = std::move(lookup->path_filter);
                }
                else if (cg::util::ascii_iequals(*tool_name, "Search"))
                {
                    const auto outcome =
                        shellscan::search_tool_queries(*tool_input);
                    const auto lookup = normalize_shell_lookup(outcome);
                    if (!lookup.has_value())
                    {
                        return pretooluse_opportunistic_flush(inv);
                    }
                    patterns.push_back(std::move(lookup->pattern));
                    for (const std::string& extra : lookup->extra_patterns)
                    {
                        patterns.push_back(extra);
                    }
                    path_filter = std::move(lookup->path_filter);
                }
                else
                {
                    return pretooluse_opportunistic_flush(inv);
                }
                // 汇合判定树：逐 pattern 顶层交替拆分 + 去重保序 + 逐分支
                // 标识符判定与噪声过滤（classify_lookup_patterns）。存活
                // 单分支直通现行单链出口（快路径字节零变化）；多分支走多
                // 词并查；零存活且非纯噪声时，受限正则路径仅在开关开启且
                // 形态过护栏时进入（开关只闸正则路径，交替拆分不经开关）。
                const auto intent = classify_lookup_patterns(patterns);
                if (!intent.has_value())
                {
                    return pretooluse_opportunistic_flush(inv);
                }
                if (intent->alive.empty())
                {
                    if (intent->noise_only || !pretooluse_regex_enabled())
                    {
                        return pretooluse_opportunistic_flush(inv);
                    }
                    // 正则 pattern 一律取"非噪声分支原始文本重拼"，绝不取
                    // 用户原文整条——噪声词分支已被丢弃，原文整条会让库
                    // 里恰好叫该名的自定义符号绕过噪声护栏复活。
                    const std::string joined_pattern = cg::util::join(
                        std::span<const std::string>{
                            intent->non_noise_raw.data(),
                            intent->non_noise_raw.size()},
                        "|");
                    if (!regex_pattern_allowed(joined_pattern))
                    {
                        return pretooluse_opportunistic_flush(inv);
                    }
                    // 启动器加工进程：拿得到工具调用编号就先走它；三个结局
                    // 分别是已发送、回原地查询、静默出口捎带。没有库可用就
                    // 无从查询，静默。
                    const auto choice = hook_resolved_db(inv);
                    if (!choice.has_value())
                    {
                        return 0;
                    }
                    const std::string key = member_string(root, "tool_use_id");
                    const auto        outcome = lookup::launch(
                        *choice,
                        key,
                        joined_pattern,
                        path_filter,
                        hook_remaining_budget(),
                        emit_hook_context);
                    if (outcome == lookup::LaunchOutcome::fallback)
                    {
                        return run_pretooluse_regex_lookup(
                            *choice,
                            joined_pattern,
                            path_filter);
                    }
                    if (outcome == lookup::LaunchOutcome::piggyback)
                    {
                        return pretooluse_opportunistic_flush(*choice);
                    }
                    return 0;
                }
                if (intent->alive.size() == 1)
                {
                    return run_pretooluse_symbol_query(
                        inv,
                        intent->alive.front(),
                        path_filter);
                }
                // 多词清单首行披露与实际参与查询的模式串一致（非噪声分
                // 支拼接），显示截断保证首行有界。
                const std::string display_pattern = display_clip(
                    cg::util::join(
                        std::span<const std::string>{
                            intent->non_noise_raw.data(),
                            intent->non_noise_raw.size()},
                        "|"),
                    64);
                return run_pretooluse_multi_lookup(
                    inv,
                    intent->alive,
                    display_pattern,
                    path_filter);
            }
            catch (const std::exception&)
            {
                return 0;
            }
        }
    } // namespace detail
} // namespace cg::cli
