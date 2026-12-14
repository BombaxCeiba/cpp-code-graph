/**
 * @module cg.cli.commands.runs
 *
 * @brief
 * 命令运行器域：query/context/members/neighbors/impact/trace/stats/changes/check/graph
 * 的执行体与 stdin 路径补充。
 *
 * @internal
 * 族内只导入底层共享模块 cg.cli.commands.matchers。
 */
export module cg.cli.commands.runs;

import std;
import cg.util;
import cg.db.schema;
import cg.db.store;
import cg.db.query.lookup;
import cg.db.query.members;
import cg.db.query.stats;
import cg.graph.traverse.model;
import cg.graph.traverse.queries;
import cg.graph.traverse.context;
import cg.graph.traverse.changes;
import cg.cli.parse.model;
import cg.cli.parse.usage;
import cg.cli.lookup.name;
import cg.cli.render;
import cg.cli.commands.matchers;

export namespace cg::cli
{

    namespace detail
    {

        namespace fs = std::filesystem;

        /** @brief 解析后的查询目标：主符号行与可选的模板实例筛选身份。 */
        struct ResolvedTarget
        {
            cg::db::SymbolRow symbol;
            std::string       inst_usr;
            std::string       inst_display;
        };

        /** @brief 打印模板实例未命中或歧义错误，并列出已知实例清单。 */
        void emit_instantiation_error(
            const Invocation&                            inv,
            std::string_view                             raw_name,
            const cg::db::SymbolRow&                     primary,
            std::span<const cg::db::TemplateSeenInstRow> known,
            bool                                         ambiguous)
        {
            std::string msg;
            if (ambiguous)
            {
                msg = std::format(
                    "ambiguous instantiation '{}' for template '{}': {} "
                    "matches",
                    raw_name,
                    primary.qualified_name,
                    known.size());
            }
            else if (known.empty())
            {
                msg = std::format(
                    "no instantiation matching '{}' for template '{}' "
                    "(no instantiations found in this index)",
                    raw_name,
                    primary.qualified_name);
            }
            else
            {
                msg = std::format(
                    "no instantiation matching '{}' for template '{}'",
                    raw_name,
                    primary.qualified_name);
            }
            if (inv.json)
            {
                json::Object o;
                o.set("error", msg);
                o.set("partial", false);
                json::Array arr;
                for (const cg::db::TemplateSeenInstRow& inst : known)
                {
                    arr.add(inst.inst_display);
                }
                o.set("knownInstantiations", std::move(arr));
                std::println("{}", json::stringify(std::move(o)));
                return;
            }
            std::println(std::cerr, "ccg: error: {}", msg);
            if (!known.empty())
            {
                std::println(
                    std::cerr,
                    "known instantiations ({}):",
                    known.size());
                for (const cg::db::TemplateSeenInstRow& inst : known)
                {
                    std::println(std::cerr, "  {}", inst.inst_display);
                }
            }
        }

        /**
         * @brief 从第一层查找结果中筛选与目标名精确一致的符号子集。
         *
         * @param found 查找结果。
         * @param query 用于精确比对的目标名（匹配裸名、限定名或唯一键）。
         * @return 第一层命中的精确子集；非第一层或无精确匹配时返回空表。
         */
        [[nodiscard]]
        auto exact_tier1_matches(
            const cg::db::FindResult& found,
            std::string_view          query) -> std::vector<cg::db::SymbolRow>
        {
            std::vector<cg::db::SymbolRow> exact;
            if (found.tier != 1)
            {
                return exact;
            }
            for (const cg::db::SymbolRow& m : found.matches)
            {
                if (m.name == query || m.qualified_name == query
                    || m.unique_key == query)
                {
                    exact.push_back(m);
                }
            }
            return exact;
        }

        /**
         * @brief 解析支持 `名字<实参>` 写法的查询目标（供
         * callers/callees/context 共用）。
         *
         * 无深度为零的尖括号实参时退回 `resolve_unique_target`；携带模板实参
         * 时先查库内是否存在精确同名的偏特化符号，否则剥离尖括号定位主模板，
         * 再按记号规范化比对全项目已知实例，失配或歧义时列出已知实例清单。
         */
        [[nodiscard]]
        auto resolve_target_with_template(
            cg::db::GraphStore& store,
            const Invocation&   inv,
            std::string_view    raw_name) -> std::optional<ResolvedTarget>
        {
            const auto spec = split_template_query(raw_name);
            if (!spec.has_value() || !spec->has_args)
            {
                const auto target = resolve_unique_target(store, inv, raw_name);
                if (!target.has_value())
                {
                    return std::nullopt;
                }
                return ResolvedTarget{
                    .symbol = *target,
                    .inst_usr = {},
                    .inst_display = {}};
            }

            const cg::db::SymbolFilter filter = to_filter(inv);
            const cg::db::FindResult   raw_found =
                cg::db::find_symbols(store, raw_name, filter, false);
            if (raw_found.tier == 1)
            {
                const std::vector<cg::db::SymbolRow> exact =
                    exact_tier1_matches(raw_found, raw_name);
                if (exact.size() == 1)
                {
                    return ResolvedTarget{
                        .symbol = exact.front(),
                        .inst_usr = {},
                        .inst_display = {}};
                }
                if (exact.size() > 1)
                {
                    emit_ambiguous(inv, raw_name, exact);
                    return std::nullopt;
                }
            }
            else if (raw_found.tier == 2)
            {
                if (raw_found.matches.size() == 1)
                {
                    return ResolvedTarget{
                        .symbol = raw_found.matches.front(),
                        .inst_usr = {},
                        .inst_display = {}};
                }
                if (raw_found.matches.size() > 1)
                {
                    emit_ambiguous(inv, raw_name, raw_found.matches);
                    return std::nullopt;
                }
            }

            const cg::db::FindResult base_found =
                cg::db::find_symbols(store, spec->base_name, filter, false);
            if (base_found.tier == 0)
            {
                std::vector<std::string> suggestions;
                if (!inv.kind.has_value() && !inv.file_substring.has_value())
                {
                    suggestions = suggest_similar(store, spec->base_name, 5);
                }
                emit_not_found(inv, raw_name, suggestions);
                return std::nullopt;
            }

            std::vector<cg::db::SymbolRow> primaries =
                exact_tier1_matches(base_found, spec->base_name);
            if (primaries.empty())
            {
                primaries = base_found.matches;
            }

            std::vector<ResolvedTarget>              hits;
            std::vector<cg::db::TemplateSeenInstRow> single_seen;
            for (const cg::db::SymbolRow& primary : primaries)
            {
                std::vector<cg::db::TemplateSeenInstRow> seen =
                    store.template_seen_instances_of(primary.id);
                for (const cg::db::TemplateSeenInstRow& inst : seen)
                {
                    if (match_template_instance(*spec, inst.inst_display))
                    {
                        hits.push_back(
                            ResolvedTarget{
                                .symbol = primary,
                                .inst_usr = inst.inst_usr,
                                .inst_display = inst.inst_display});
                    }
                }
                if (primaries.size() == 1)
                {
                    single_seen = std::move(seen);
                }
            }
            if (hits.size() == 1)
            {
                return hits.front();
            }
            if (hits.size() > 1)
            {
                std::vector<cg::db::TemplateSeenInstRow> matched;
                matched.reserve(hits.size());
                for (const ResolvedTarget& h : hits)
                {
                    matched.push_back(
                        cg::db::TemplateSeenInstRow{
                            .src_id = h.symbol.id,
                            .inst_display = h.inst_display,
                            .inst_usr = h.inst_usr});
                }
                emit_instantiation_error(
                    inv,
                    raw_name,
                    hits.front().symbol,
                    matched,
                    true);
                return std::nullopt;
            }
            if (primaries.size() > 1)
            {
                emit_ambiguous(inv, spec->base_name, primaries);
                return std::nullopt;
            }
            const cg::db::SymbolRow& primary = primaries.front();
            if (single_seen.empty()
                && !cg::graph::is_callable_template(store, primary.id))
            {
                emit_not_found(inv, raw_name, {});
                return std::nullopt;
            }
            emit_instantiation_error(
                inv,
                raw_name,
                primary,
                single_seen,
                false);
            return std::nullopt;
        }

        /** @brief `ccg query` 运行器：按名查符号。 */
        auto run_query(cg::db::GraphStore& store, const Invocation& inv) -> int
        {
            const std::string& name = inv.positional.front();
            if (inv.implements)
            {
                // --implements：positional 当接口/基类，列 extends 派生树
                // （BFS 防环，深度列标注层级；与虚函数 override 家族无关）。
                const auto target = resolve_unique_target(store, inv, name);
                if (!target.has_value())
                {
                    return 1;
                }
                std::vector<render::ImplementRow>          rows;
                std::vector<cg::db::SymId>                 visited{target->id};
                std::vector<std::pair<cg::db::SymId, int>> pending{
                    {target->id, 1}};
                while (!pending.empty())
                {
                    const auto [id, depth] = pending.front();
                    pending.erase(pending.begin());
                    for (const cg::db::EdgeRow& e : cg::db::deriving(store, id))
                    {
                        if (std::ranges::find(visited, e.src) != visited.end())
                        {
                            continue;
                        }
                        visited.push_back(e.src);
                        if (const auto row = cg::db::get_symbol(store, e.src))
                        {
                            rows.push_back({*row, depth});
                        }
                        pending.emplace_back(e.src, depth + 1);
                    }
                }
                if (inv.json)
                {
                    std::println("{}", render::implements_json(*target, rows));
                }
                else
                {
                    std::print("{}", render::implements_text(*target, rows));
                }
                return 0;
            }
            const cg::db::FindResult found =
                cg::db::find_symbols(store, name, to_filter(inv));
            if (found.tier == 0)
            {
                std::vector<std::string> suggestions;
                if (!inv.kind.has_value() && !inv.file_substring.has_value())
                {
                    suggestions = suggest_similar(store, name, 5);
                }
                emit_not_found(inv, name, suggestions);
                return 1;
            }
            if (inv.json)
            {
                std::println(
                    "{}",
                    render::query_json(name, found.tier, found.matches));
            }
            else
            {
                std::print(
                    "{}",
                    render::query_text(name, found.tier, found.matches));
            }
            return 0;
        }

        /** @brief `ccg context` 运行器：360 度符号视图。 */
        auto run_context(cg::db::GraphStore& store, const Invocation& inv)
            -> int
        {
            const auto resolved = resolve_target_with_template(
                store,
                inv,
                inv.positional.front());
            if (!resolved.has_value())
            {
                return 1;
            }
            const cg::db::SymbolRow& target = resolved->symbol;
            cg::graph::ContextView   view = cg::graph::context(
                store,
                target.id,
                /*merge_family=*/!inv.no_merge,
                inv.dispatch_mode,
                resolved->inst_usr);
            // --exclude-glob：结果端剔除（对端符号定义路径命中的边；库不动）。
            if (!inv.exclude_globs.empty())
            {
                const auto drop = [&](const cg::graph::ContextEdge& e)
                { return path_excluded(inv.exclude_globs, e.other.file); };
                std::erase_if(view.incoming, drop);
                std::erase_if(view.outgoing, drop);
            }
            // 取址证据（消费簇 1 契约）：与 callers 同款盲区标注——经函数/成员
            // 指针的调用 incoming 天然看不见，有证据行时点破。
            const std::vector<cg::db::TypeHintRow> addr =
                address_taken_sites(store, target, view.family);
            if (inv.json)
            {
                std::println("{}", render::context_json(view, store, addr));
            }
            else
            {
                std::print("{}", render::context_text(store, view, addr));
            }
            return 0;
        }

        /**
         * @brief `ccg members` 运行器：记录成员清单（外场反馈要求成员面
         *        不用回头读头文件）。
         *
         * @internal 非 record 目标是可行动错误（点破 kind，附 --kind 习惯）；
         * record 无成员是合法答案（空清单、退出 0）。--kind/--file 沿用符号
         * 命令的过滤语义（to_filter 同判据）。
         */
        auto run_members(cg::db::GraphStore& store, const Invocation& inv)
            -> int
        {
            const auto target =
                resolve_unique_target(store, inv, inv.positional.front());
            if (!target.has_value())
            {
                return 1;
            }
            if (target->kind != cg::db::SymbolKind::Record)
            {
                emit_error(
                    inv,
                    std::format(
                        "{} is a {}, not a record; members lists a "
                        "record's methods and fields (resolve the "
                        "record with --kind record)",
                        target->qualified_name,
                        cg::db::name_of(target->kind)));
                return 1;
            }
            const cg::db::SymbolFilter     filter = to_filter(inv);
            std::vector<cg::db::MemberRow> rows;
            for (cg::db::MemberRow& m :
                 cg::db::members_with_origin(store, target->id))
            {
                if (filter.kind.has_value() && m.symbol.kind != *filter.kind)
                {
                    continue;
                }
                if (filter.file_substring.has_value()
                    && m.symbol.file.find(*filter.file_substring)
                           == std::string::npos)
                {
                    continue;
                }
                rows.push_back(std::move(m));
            }
            if (inv.json)
            {
                std::println("{}", render::members_json(*target, rows));
            }
            else
            {
                std::print("{}", render::members_text(*target, rows));
            }
            return 0;
        }

        /** @brief `ccg callers` / `ccg callees` 运行器。 */
        auto run_neighbors(cg::db::GraphStore& store, const Invocation& inv)
            -> int
        {
            const bool up = inv.cmd == Invocation::Cmd::Callers;
            const auto resolved = resolve_target_with_template(
                store,
                inv,
                inv.positional.front());
            if (!resolved.has_value())
            {
                return 1;
            }
            const cg::db::SymbolRow&   target = resolved->symbol;
            cg::graph::NeighborsResult result =
                up ? cg::graph::callers(
                         store,
                         target.id,
                         inv.depth,
                         /*merge_family=*/!inv.no_merge,
                         inv.dispatch_mode,
                         resolved->inst_usr)
                   : cg::graph::callees(
                         store,
                         target.id,
                         inv.depth,
                         /*merge_family=*/!inv.no_merge,
                         inv.dispatch_mode,
                         resolved->inst_usr);
            // --exclude-glob：结果端剔除（定义路径命中的条目；索引与库不动）。
            if (!inv.exclude_globs.empty())
            {
                std::erase_if(
                    result.entries,
                    [&](const cg::graph::NeighborEntry& e)
                    {
                        const auto row = cg::db::get_symbol(store, e.id);
                        return row
                               && path_excluded(inv.exclude_globs, row->file);
                    });
            }
            // 取址证据（消费簇 1 契约）：callers 侧的调用盲区标注。
            std::vector<cg::db::TypeHintRow> addr;
            if (up)
            {
                addr = address_taken_sites(store, target, result.family);
            }
            if (!up && result.entries.empty() && result.unresolved_calls.empty()
                && !result.template_info.is_template)
            {
                emit_error(inv, "no callees found");
                return 1;
            }
            if (up && result.entries.empty())
            {
                // 零调用者是有效答案而非错误：文本走 stdout 正常结果形态
                // （无 "ccg: error:" 前缀），--json 输出完整正常载荷而非
                // error 对象；退出码维持 1，以免破坏按码判错的既有脚本。
                // 提示保留三类假零路径；间接调用只有解析不出的仍不可见，
                // 目标有回调注册边时追加注册说明。
                const bool off =
                    inv.dispatch_mode == cg::graph::DispatchMode::Off;
                // 置信标注（三种假零路径逐项实查）：解析不出的间接调用是
                // 机制性盲区恒真；sibling 仅虚目标且派发视图在用时可能；
                // 取址站点直接查库。
                const render::CallersBlindSpots blind{
                    .pointer_calls_invisible = true,
                    .sibling_dispatch_possible =
                        (target.flags & cg::db::sym_flags::is_virtual) != 0
                        && !off,
                    .member_address_taken = !addr.empty()};
                std::vector<cg::db::EdgeRow> callback_regs;
                if (!off)
                {
                    callback_regs = detail::callback_registrar_sites(
                        store,
                        target,
                        result.family);
                }
                if (inv.json)
                {
                    std::println(
                        "{}",
                        render::neighbors_json(
                            true,
                            target,
                            inv.depth,
                            result,
                            store,
                            inv.top,
                            addr,
                            &blind,
                            callback_regs));
                }
                else
                {
                    const std::string tpl_note = render::template_note_text(
                        result.template_info,
                        "callers");
                    std::print(
                        "{}{}",
                        tpl_note,
                        render::callers_zero_text(
                            store,
                            target,
                            blind,
                            addr,
                            callback_regs,
                            inv.dispatch_mode));
                }
                return 1;
            }
            if (inv.json)
            {
                std::println(
                    "{}",
                    render::neighbors_json(
                        up,
                        target,
                        inv.depth,
                        result,
                        store,
                        inv.top,
                        addr));
            }
            else
            {
                std::print(
                    "{}",
                    render::neighbors_text(
                        up,
                        target,
                        result,
                        store,
                        inv.top,
                        addr));
            }
            return 0;
        }

        /** @brief `ccg impact` 运行器：影响面。 */
        auto run_impact(cg::db::GraphStore& store, const Invocation& inv) -> int
        {
            const auto target =
                resolve_unique_target(store, inv, inv.positional.front());
            if (!target.has_value())
            {
                return 1;
            }
            cg::graph::ImpactResult result = cg::graph::impact(
                store,
                target->id,
                inv.direction,
                inv.depth,
                /*merge_family=*/!inv.no_merge,
                inv.dispatch_mode);
            // --exclude-glob：结果端剔除（定义路径命中的条目）；impacted/
            // direct/transitive/candidate 随过滤重算（计数与列表同口径），
            // fan_in/risk_score/risk 保持全量值——影响面的保守上界，过滤只
            // 治信噪比。
            if (!inv.exclude_globs.empty())
            {
                for (cg::graph::ImpactLevel& level : result.by_depth)
                {
                    std::erase_if(
                        level.ids,
                        [&](cg::db::SymId id)
                        {
                            const auto row = cg::db::get_symbol(store, id);
                            return row
                                   && path_excluded(
                                       inv.exclude_globs,
                                       row->file);
                        });
                }
                std::erase_if(
                    result.by_depth,
                    [](const cg::graph::ImpactLevel& l)
                    { return l.ids.empty(); });
                std::int64_t impacted = 0;
                std::int64_t direct = 0;
                std::int64_t candidate = 0;
                for (const cg::graph::ImpactLevel& level : result.by_depth)
                {
                    for (const cg::db::SymId id : level.ids)
                    {
                        const auto tier = result.indirect_tier.find(id);
                        if (tier != result.indirect_tier.end()
                            && tier->second
                                   == cg::graph::IndirectTier::Candidate)
                        {
                            ++candidate;
                            continue;
                        }
                        ++impacted;
                        if (level.depth == 1)
                        {
                            ++direct;
                        }
                    }
                }
                result.impacted = impacted;
                result.direct = direct;
                result.transitive = impacted - direct;
                result.candidate = candidate;
            }
            // 取址证据（消费簇 1 契约）：只对 up（谁依赖它）有意义——down 是
            // 它依赖别人，不受成员指针调用盲区影响。
            std::vector<cg::db::TypeHintRow> addr;
            if (inv.direction == cg::graph::Direction::Up)
            {
                addr = address_taken_sites(store, *target, result.family);
            }
            if (inv.json)
            {
                std::println(
                    "{}",
                    render::impact_json(
                        *target,
                        inv.direction,
                        inv.depth,
                        result,
                        store,
                        inv.top,
                        addr));
            }
            else
            {
                std::print(
                    "{}",
                    render::impact_text(
                        *target,
                        inv.direction,
                        result,
                        store,
                        inv.top,
                        addr));
            }
            return 0;
        }

        /**
         * @brief `ccg trace` 运行器：两符号间最短调用路径。
         *
         * @internal 不可达是未找到结果：文本模式把退出 1 错误报在 stderr
         * （JSON 模式的错误一律走 stdout，调用方只解析一条流）；JSON 在
         * stdout 保留文档化的 {found:false} 载荷。
         */
        auto run_trace(cg::db::GraphStore& store, const Invocation& inv) -> int
        {
            const auto from =
                resolve_unique_target(store, inv, inv.positional[0]);
            if (!from.has_value())
            {
                return 1;
            }
            const auto to =
                resolve_unique_target(store, inv, inv.positional[1]);
            if (!to.has_value())
            {
                return 1;
            }
            const cg::graph::TraceResult result = cg::graph::trace(
                store,
                from->id,
                to->id,
                10,
                inv.dispatch_mode);
            if (!result.found && !inv.json)
            {
                std::println(
                    std::cerr,
                    "no path from {} to {} within 10 hops",
                    from->qualified_name,
                    to->qualified_name);
                return 1;
            }
            if (inv.json)
            {
                std::println(
                    "{}",
                    render::trace_json(*from, *to, result, store));
            }
            else
            {
                std::print("{}", render::trace_text(*from, *to, result, store));
            }
            return result.found ? 0 : 1;
        }

        /** @brief `ccg stats` 运行器：库摘要。 */
        auto run_stats(cg::db::GraphStore& store, const Invocation& inv) -> int
        {
            render::StatsInputs in;
            in.db_path = inv.db_path;
            if (inv.db_path != ":memory:")
            {
                std::error_code ec;
                if (const auto size = fs::file_size(fs::path{inv.db_path}, ec);
                    !ec)
                {
                    in.db_bytes = static_cast<std::int64_t>(size);
                }
                if (const auto size =
                        fs::file_size(fs::path{inv.db_path + "-wal"}, ec);
                    !ec)
                {
                    in.wal_bytes = static_cast<std::int64_t>(size);
                }
            }
            if (const auto root = store.meta("project_root"))
            {
                in.root = *root;
            }
            in.dispatch_stale_files =
                cg::util::parse_bounded(store.meta("dispatch_stale"), 0);
            // 槽侧快照的最近一次运行观测（meta analysis_snap_*）。
            if (const auto v = store.meta("analysis_snap_state"))
            {
                in.snap_state = *v;
            }
            if (const auto v = store.meta("analysis_snap_restore_us"))
            {
                in.snap_restore_us = std::atoll(v->c_str());
            }
            if (const auto v = store.meta("analysis_snap_dirty_files"))
            {
                in.snap_dirty_files = std::atoll(v->c_str());
            }
            if (const auto v = store.meta("analysis_snap_rebuilt_slots"))
            {
                in.snap_rebuilt_slots = std::atoll(v->c_str());
            }
            if (const auto v = store.meta("analysis_snap_bytes"))
            {
                in.snap_bytes = std::atoll(v->c_str());
            }
            in.st = cg::db::stats(store);
            // failed 点名（外场反馈要求）：files 行带着 parse_status
            // 与路径，一次扫描即得清单；stats 本身就是全库摘要命令，O(files)
            // 于此可接受。
            for (const cg::db::FileRow& f : cg::db::all_files(store))
            {
                if (f.status == cg::util::ParseStatus::Failed)
                {
                    in.failed_files.push_back(f.path);
                }
            }
            if (inv.json)
            {
                std::println("{}", render::stats_json(in));
            }
            else
            {
                std::print("{}", render::stats_text(in));
            }
            return 0;
        }

        /**
         * @brief 修剪一条喂入行并剥掉整段引号拼写（"a b.hpp" -> a b.hpp）；
         *        空结果由调用方跳过。
         */
        void clean_list_line(std::string& line)
        {
            line = cg::util::trim(line);
            if (line.empty())
            {
                return;
            }
            if (line.size() >= 2 && line.front() == '"' && line.back() == '"')
            {
                line = line.substr(1, line.size() - 2);
            }
        }

        /** @brief 从 stdin 逐行收路径：清洗后非空行进入清单。 */
        auto append_stdin_paths(std::vector<std::string>& raw) -> void
        {
            std::string line;
            while (std::getline(std::cin, line))
            {
                clean_list_line(line);
                if (!line.empty())
                {
                    raw.push_back(line);
                }
            }
        }

        /**
         * @brief `ccg changes` 运行器：变更文件的上游影响面。
         *
         * @internal
         * 输入模式：位置参数路径、--from-file 清单、stdin
         * （'-' 操作数、--from-file -、或无操作数而 stdin 已接管道——
         * `git diff --name-only | ccg changes`）。ccg 自身绝不运行任何版本
         * 控制工具。读已排空的 stdin 是空操作，故 stdin 读取器无需只读一次
         * 守卫。规范化与索引器完全一致（绝对化 + 词典序规范化 + norm_path），
         * 按规范化形去重、保留首个喂入拼写供报告。随后对库解析、映射到文件
         * 定义的全部符号、沿上游走查。
         */
        auto run_changes(cg::db::GraphStore& store, const Invocation& inv)
            -> int
        {
            std::vector<std::string> raw;
            for (const std::string& p : inv.positional)
            {
                if (p == "-")
                {
                    append_stdin_paths(raw);
                }
                else
                {
                    raw.push_back(p);
                }
            }
            if (!inv.from_file.empty())
            {
                if (inv.from_file == "-")
                {
                    append_stdin_paths(raw);
                }
                else
                {
                    std::ifstream in{fs::path{inv.from_file}};
                    if (!in)
                    {
                        throw std::runtime_error(
                            std::format(
                                "cannot read --from-file '{}'",
                                inv.from_file));
                    }
                    std::string line;
                    while (std::getline(in, line))
                    {
                        clean_list_line(line);
                        if (!line.empty())
                        {
                            raw.push_back(line);
                        }
                    }
                }
            }
            if (raw.empty())
            {
                if (cg::util::platform::stdin_is_piped())
                {
                    append_stdin_paths(raw);
                }
                else
                {
                    throw UsageError{
                        "no changed files given (pass file arguments, --from-file F, "
                        "or pipe a path list on stdin)",
                        usage_for(Invocation::Cmd::Changes)};
                }
            }

            std::vector<std::pair<std::string, std::string>>
                                deduped; // (喂入, 规范)
            cg::util::StringSet seen;
            for (const std::string& p : raw)
            {
                std::error_code ec;
                fs::path        abs = fs::absolute(fs::path{p}, ec);
                if (ec)
                {
                    abs = fs::path{p};
                }
                const std::string norm = cg::util::norm_path(
                    abs.lexically_normal().generic_string());
                if (seen.insert(norm).second)
                {
                    deduped.emplace_back(p, norm);
                }
            }

            render::ChangesInputs in;
            in.depth = inv.depth;
            std::vector<cg::db::SymId> seeds;
            for (const auto& [input, norm] : deduped)
            {
                ChangedFile f;
                f.input = input;
                if (const auto row = resolve_input_path(store, norm))
                {
                    f.known = true;
                    f.path = row->path;
                    std::error_code ec;
                    f.deleted = !fs::exists(fs::path{row->path}, ec) || ec;
                    const std::vector<cg::db::SymbolRow> syms =
                        cg::db::symbols_of_file(store, row->id);
                    f.symbols = static_cast<std::int64_t>(syms.size());
                    for (const cg::db::SymbolRow& s : syms)
                    {
                        seeds.push_back(s.id);
                    }
                }
                in.files.push_back(std::move(f));
            }
            in.result =
                cg::graph::changes(store, seeds, inv.depth, inv.dispatch_mode);

            const bool nothing_found =
                in.files.empty() || in.result.consumers.empty();
            if (inv.json)
            {
                std::println("{}", render::changes_json(in, store));
            }
            else
            {
                std::print("{}", render::changes_text(in, store));
                if (nothing_found)
                {
                    std::println(
                        std::cerr,
                        "ccg: nothing found (no known files or "
                        "no consumers)");
                }
            }
            return nothing_found ? 1 : 0;
        }

        /**
         * @brief `ccg check --cycles` 运行器：包含图环检测。
         *
         * @internal 发现环时用独立退出码 3（CI 门禁用；0 = 无环）。
         */
        auto run_check(cg::db::GraphStore& store, const Invocation& inv) -> int
        {
            if (!inv.cycles)
            {
                throw UsageError{
                    "check needs a mode; the only one today is --cycles",
                    usage_for(Invocation::Cmd::Check)};
            }
            const cg::graph::CyclesResult res = cg::graph::include_cycles(
                store,
                static_cast<std::size_t>(inv.list_cap));
            if (inv.json)
            {
                std::println("{}", render::cycles_json(res, store));
            }
            else
            {
                std::print("{}", render::cycles_text(res, store));
            }
            return res.groups_total > 0 ? 3 : 0;
        }

        /**
         * @brief `ccg graph` 运行器：调用图导出（dot / JSON）。
         *
         * @internal 两模式共用 --output 落盘路径；stdout 是机器可读载荷的默认
         * 目的地，写文件时一行注记走 stderr（stdout 保持纯净）。--json 与
         * --format json 等价（与查询族 --json 口径一致）；入口符号解析沿用
         * 层级解析与歧义候选报告（resolve_unique_target）。导出是忠实快照：
         * 无被调用者的入口仍产出单节点图、退出 0（与查询命令的"未找到"不同）。
         */
        auto run_graph(cg::db::GraphStore& store, const Invocation& inv) -> int
        {
            const bool  as_json = inv.json || inv.graph_format == "json";
            std::string payload;
            if (inv.graph_modules)
            {
                const cg::graph::ModuleGraph modules = cg::graph::module_graph(
                    store,
                    inv.file_substring.has_value()
                        ? std::string_view{*inv.file_substring}
                        : std::string_view{},
                    inv.min_weight);
                payload =
                    as_json
                        ? render::graph_modules_json(modules, inv.min_weight)
                        : render::graph_modules_dot(modules);
            }
            else
            {
                const auto target =
                    resolve_unique_target(store, inv, inv.graph_symbol);
                if (!target.has_value())
                {
                    return 1;
                }
                const cg::graph::CallClosure closure =
                    cg::graph::call_closure(store, target->id, inv.depth);
                payload = as_json ? render::graph_symbol_json(
                                        *target,
                                        inv.depth,
                                        closure,
                                        store)
                                  : render::graph_symbol_dot(
                                        *target,
                                        inv.depth,
                                        closure,
                                        store);
            }

            if (!payload.empty() && payload.back() != '\n')
            {
                payload += '\n'; // dot 自带尾换行；JSON 对齐查询族的行纪律
            }
            if (inv.output_file.empty())
            {
                std::print("{}", payload);
                return 0;
            }
            std::error_code ec;
            const fs::path  out_path{inv.output_file};
            if (!out_path.parent_path().empty())
            {
                fs::create_directories(out_path.parent_path(), ec);
            }
            std::ofstream out{out_path, std::ios::binary};
            if (!out)
            {
                throw std::runtime_error(
                    std::format("cannot write --output '{}'", inv.output_file));
            }
            out << payload;
            out.close();
            if (out.fail())
            {
                throw std::runtime_error(
                    std::format("cannot write --output '{}'", inv.output_file));
            }
            std::println(
                std::cerr,
                "ccg: wrote {} ({} bytes)",
                inv.output_file,
                payload.size());
            return 0;
        }

    } // namespace detail
} // namespace cg::cli
