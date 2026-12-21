/**
 * @module cg.cli.render.context
 *
 * @brief 邻域与上下文渲染：context 边块与方向桶（detail 域）、context/neighbors
 * 的文本与 JSON、深度前沿提示。
 */
export module cg.cli.render.context;

import std;
import cg.util;
import cg.db.schema;
import cg.db.store;
import cg.db.query.lookup;
import cg.db.query.members;
import cg.graph.traverse.model;
import cg.cli.render.base;

export namespace cg::cli::render
{
    using cg::db::EdgeRow;
    using cg::db::EdgeType;
    using cg::db::GraphStore;
    using cg::db::Stats;
    using cg::db::SymbolKind;
    using cg::db::SymbolRow;
    using cg::graph::ContextView;
    using cg::graph::ImpactResult;
    using cg::graph::NeighborsResult;
    using cg::graph::TraceResult;

    namespace json = cg::util::json;

    namespace detail
    {
        /** @brief 回调形参证据模式（存储/转交）的 JSON 名称。 */
        [[nodiscard]]
        auto callback_mode_name(int mode) -> std::string_view
        {
            if (mode == cg::db::callback_param_mode_stored)
            {
                return "stored";
            }
            if (mode == cg::db::callback_param_mode_forwarded)
            {
                return "forwarded";
            }
            return {};
        }

        /**
         * @brief 一条回调注册边对应的证据贡献条目。
         *
         * @internal 只有边的来源位含存储/转交位时才查询；按边的自然键（起点、
         *           目标、站点文件、站点行）读交付事实，证据行由同主体的事实行
         *           带出并按事实行的来源位过滤，都在存储层完成。
         */
        [[nodiscard]]
        auto callback_edge_evidence_rows(GraphStore& store, const EdgeRow& edge)
            -> std::vector<cg::db::CallbackParamEvidenceRow>
        {
            constexpr std::uint32_t behavior =
                cg::db::edge_attrs::callback_source_stored
                | cg::db::edge_attrs::callback_source_forwarded;
            if ((edge.attrs & behavior) == 0)
            {
                return {};
            }
            return store.callback_handoff_evidence(
                edge.src,
                edge.dst,
                edge.site_file,
                edge.site_line);
        }

        /** @brief 证据贡献条目的 JSON 数组（模式、站点、可选实例与贡献条目
         *         身份）。 */
        [[nodiscard]]
        auto callback_evidence_json(
            GraphStore&                                       store,
            std::span<const cg::db::CallbackParamEvidenceRow> rows)
            -> json::Array
        {
            json::Array arr;
            for (const cg::db::CallbackParamEvidenceRow& row : rows)
            {
                json::Object o;
                o.set("uid", row.owner_id);
                if (const auto owner = cg::db::get_symbol(store, row.owner_id))
                {
                    o.set("qualified_name", owner->qualified_name);
                }
                if (!row.inst_usr.empty())
                {
                    o.set("instUsr", row.inst_usr);
                }
                o.set("paramIndex", static_cast<std::int64_t>(row.param_index));
                o.set("mode", callback_mode_name(row.mode));
                o.set("file", cycle_file_path(store, row.file_id));
                o.set("line", static_cast<std::int64_t>(row.line));
                o.set("col", static_cast<std::int64_t>(row.col));
                if (!row.related_key.empty())
                {
                    o.set("relatedKey", row.related_key);
                    o.set(
                        "relatedParam",
                        static_cast<std::int64_t>(row.related_param));
                }
                if (!row.related_inst_usr.empty())
                {
                    o.set("relatedInstUsr", row.related_inst_usr);
                }
                o.set("entryId", row.entry_id);
                o.set("entryFile", cycle_file_path(store, row.entry_file_id));
                o.set("entryDigest", row.entry_digest);
                arr.add(std::move(o));
            }
            return arr;
        }

        /**
         * @brief 向边对象追加回调来源名与证据贡献条目字段。
         *
         * @internal 回调注册/交付说明与 context 边 JSON 共用这段组装，增减
         *           溯源字段时两处保持一致。
         */
        auto append_callback_provenance_json(
            json::Object&  obj,
            GraphStore&    store,
            const EdgeRow& edge) -> void
        {
            obj.set("callbackSources", callback_source_names_json(edge.attrs));
            const std::vector<cg::db::CallbackParamEvidenceRow> evidence =
                callback_edge_evidence_rows(store, edge);
            if (!evidence.empty())
            {
                obj.set(
                    "callbackEvidence",
                    callback_evidence_json(store, evidence));
            }
        }

        /** @brief 回调注册/交付说明的 JSON 数组（含证据贡献条目）。 */
        [[nodiscard]]
        auto callback_registration_json(
            GraphStore&              store,
            std::span<const EdgeRow> registrars) -> json::Array
        {
            json::Array arr;
            for (const EdgeRow& e : registrars)
            {
                json::Object o;
                o.set("uid", e.src);
                o.set("qualified_name", closure_symbol_name(store, e.src));
                o.set("file", cycle_file_path(store, e.site_file));
                o.set("line", static_cast<std::int64_t>(e.site_line));
                o.set("confidence", e.confidence);
                append_callback_provenance_json(o, store, e);
                arr.add(std::move(o));
            }
            return arr;
        }

        /**
         * @brief context 文本的一个边块：标题行 + 每边一行。
         *
         * @internal 标签槽 14 列；virtual_dispatch 标签长一格，为它显式补
         *           一个分隔符，不改默认（非派发）情况的字节。入边标签与
         *           类型名不同（edge_label 的 incoming 侧）。非纯静态模式
         *           下回调注册边与间接调用边使用独立标签，避免被读成普通
         *           调用；纯静态模式保留边类型原词以维持旧输出。
         */
        auto context_edges_block_text(
            std::string&                               out,
            GraphStore&                                store,
            cg::graph::DispatchMode                    dispatch_mode,
            std::string_view                           title,
            const std::vector<cg::graph::ContextEdge>& edges) -> void
        {
            if (edges.empty())
            {
                return;
            }
            const bool incoming = title == "incoming";
            const bool off = dispatch_mode == cg::graph::DispatchMode::Off;
            out += std::format("\n{}\n", title);
            for (const cg::graph::ContextEdge& e : edges)
            {
                std::string label;
                if (!off && e.callback_registration)
                {
                    if (callback_is_behavior_only(e.edge.attrs))
                    {
                        label = incoming ? "handed off by" : "hands off";
                    }
                    else
                    {
                        label = incoming ? "registered by" : "registers";
                    }
                }
                else if (!off && e.edge.type == cg::db::EdgeType::IndirectCalls)
                {
                    label = "indirect call";
                }
                else
                {
                    label = std::string{edge_label(e.edge.type, incoming)};
                }
                // virtual_dispatch 比 14 列的标签槽长一个字符；
                // 为它显式补一个分隔符，而不改动任何默认
                // （非派发）情况下的字节。
                if (e.edge.type == cg::db::EdgeType::VirtualDispatch)
                {
                    label += ' ';
                }
                const std::string note = off ? std::string{}
                                             : dispatch_note(
                                                   e.dispatch_source,
                                                   e.indirect_tier,
                                                   e.dispatch_status,
                                                   e.edge.confidence);
                out += std::format(
                    "  {:<14}{:<33} {}{}{}{}\n",
                    label,
                    e.other.qualified_name,
                    site_text(store, e.edge),
                    family_note(store, e.family_origin),
                    template_instances_note(e.template_instances),
                    note);
            }
        }

        /**
         * @brief context JSON 的一个方向桶：边按类型分组，每类型一个数组。
         *
         * @internal 边按类型分组到达（cg.graph 的 context 以 id 序遍历
         *           类型）；按首见顺序每类型发一个数组。
         */
        [[nodiscard]]
        auto context_edges_bucket(
            const ContextView& view,
            GraphStore&        store,
            bool               incoming) -> json::Object
        {
            json::Object                               obj;
            const std::vector<cg::graph::ContextEdge>& edges =
                incoming ? view.incoming : view.outgoing;
            std::vector<std::pair<EdgeType, json::Array>> groups;
            for (const cg::graph::ContextEdge& e : edges)
            {
                if (groups.empty() || groups.back().first != e.edge.type)
                {
                    groups.emplace_back(e.edge.type, json::Array{});
                }
                json::Object entry;
                entry.set("uid", e.other.id);
                entry.set(
                    "kind",
                    std::string_view{cg::db::name_of(e.other.kind)});
                entry.set("qualified_name", e.other.qualified_name);
                // 坐标系修正（外场反馈）：file 与 line 必须同源——line
                // 一直是站点（使用点）行号，file 也取站点文件，与文本输出
                // site_text 对齐；e.other.file
                // 是对端符号的定义文件，与使用行拼接是
                // 两套坐标混用。站点行缺失时与 site_text 一致给 "?"。
                const auto site = store.file(e.edge.site_file);
                entry.set("file", site ? site->path : std::string{"?"});
                entry.set("line", static_cast<std::int64_t>(e.edge.site_line));
                entry.set("occurrences", e.edge.occurrences);
                entry.set("confidence", e.edge.confidence);
                if (view.dispatch_mode != cg::graph::DispatchMode::Off)
                {
                    dispatch_json_fields(
                        entry,
                        e.dispatch_source,
                        e.indirect_tier,
                        e.dispatch_status,
                        e.edge.confidence);
                    if (e.callback_registration)
                    {
                        entry.set("callbackRegistration", true);
                        append_callback_provenance_json(entry, store, e.edge);
                    }
                }
                if (e.family_origin != 0)
                {
                    const auto origin =
                        cg::db::get_symbol(store, e.family_origin);
                    entry.set(
                        "familyOrigin",
                        origin ? origin->qualified_name : std::string{"?"});
                }
                if (!e.template_instances.empty())
                {
                    entry.set(
                        "templateInstances",
                        template_instances_json(e.template_instances));
                }
                groups.back().second.add(std::move(entry));
            }
            for (auto& [type, array] : groups)
            {
                obj.set(cg::db::name_of(type), std::move(array));
            }
            return obj;
        }
        /** @brief 解析单条邻域结果的调用点坐标（实例过滤优先用精确站点）。 */
        [[nodiscard]]
        auto neighbor_site_of(
            GraphStore&                     store,
            bool                            up,
            const SymbolRow&                target,
            const cg::graph::NeighborEntry& entry) -> std::optional<SiteSpot>
        {
            if (entry.inst_site_file.has_value())
            {
                return SiteSpot{
                    .file = cycle_file_path(store, *entry.inst_site_file),
                    .line = entry.inst_site_line};
            }
            const cg::db::SymId pred =
                entry.via_id != 0 ? entry.via_id : target.id;
            return up ? call_site_of(store, entry.id, pred, entry.via)
                      : call_site_of(store, pred, entry.id, entry.via);
        }
    } // namespace detail

    /**
     * @brief context 的文本视图。
     *
     * @internal 事实行汇总：旗标、模板参数、记录成员计数；参数类型随限定名
     * 括号展示（与 query/candidates 同口径），取址证据行与 callers 同款。
     */
    [[nodiscard]]
    auto context_text(
        GraphStore&                          store,
        const ContextView&                   view,
        std::span<const cg::db::TypeHintRow> addr_taken) -> std::string
    {
        const SymbolRow& s = view.symbol;
        std::string out = template_note_text(view.template_info, "callees");
        out += std::format(
            "symbol  {} {}\n",
            cg::db::name_of(s.kind),
            std::format("{}{}", s.qualified_name, params_suffix(s)));
        if (s.parent.empty())
        {
            out += std::format("        {}\n", location_of(s));
        }
        else
        {
            out += std::format(
                "        {}  parent: {}\n",
                location_of(s),
                s.parent);
        }

        std::string facts;
        if (const auto flags = flag_names(s.flags); !flags.empty())
        {
            facts += std::format("flags: {}", cg::util::join(flags, ", "));
        }
        if (s.template_params.has_value())
        {
            facts += std::format(
                "{}template {}",
                facts.empty() ? "" : "   ",
                *s.template_params);
        }
        if (s.kind == SymbolKind::Record)
        {
            std::int64_t methods = 0;
            std::int64_t fields = 0;
            for (const SymbolRow& m : cg::db::members(store, s.id))
            {
                if (m.kind == SymbolKind::Field)
                {
                    ++fields;
                }
                else if (cg::db::is_method_like(m.kind))
                {
                    ++methods;
                }
            }
            facts += std::format(
                "{}methods {}   fields {}",
                facts.empty() ? "" : "   ",
                methods,
                fields);
        }
        if (!facts.empty())
        {
            out += std::format("        {}\n", facts);
        }

        // 外部边界 RTA 标注（root set 线，context
        // 展示用）：接口跨索引边界的事实行。
        if (s.kind == SymbolKind::Record)
        {
            if (const auto boundary = external_boundary_row(store, s))
            {
                out += std::format(
                    "external boundary: {} — instances may be created "
                    "outside the index; library-internal reach: {} "
                    "types\n",
                    external_boundary_phrase(boundary->first),
                    boundary->second);
            }
        }

        if (view.dispatch_mode != cg::graph::DispatchMode::Off)
        {
            DispatchCounts counts;
            // 统计行只数 incoming（外场反馈）：outgoing 的静态关系
            // （extends/type_alias 等）不是“谁派发调用了它”的事实，混入
            // 会把 0 incoming 显示成 “1 static”。
            for (const cg::graph::ContextEdge& e : view.incoming)
            {
                counts.add(e.dispatch_status, e.indirect_tier);
            }
            // 降噪：无 inferred、无 family estimate 且无候选档披露的符号
            // 没有派发故事，不再打印统计行（全零行只刷屏）。
            if (counts.has_story())
            {
                out += dispatch_summary_text(counts);
            }
        }

        detail::context_edges_block_text(
            out,
            store,
            view.dispatch_mode,
            "incoming",
            view.incoming);
        detail::context_edges_block_text(
            out,
            store,
            view.dispatch_mode,
            "outgoing",
            view.outgoing);
        out += unresolved_calls_text(store, view.unresolved_calls);
        if (view.family.size() > 1)
        {
            out += std::format(
                "\noverride family merged ({} members; --no-merge excludes)\n",
                view.family.size());
            for (const cg::db::SymId m : view.family)
            {
                const auto row = cg::db::get_symbol(store, m);
                out += std::format(
                    "  {}{}\n",
                    row ? row->qualified_name : "?",
                    m == view.symbol.id ? "  (queried)" : "");
            }
        }
        out += address_taken_text(
            store,
            view.symbol,
            addr_taken,
            view.dispatch_mode);
        out += dispatch_stale_text(view.dispatch_stale_files);
        return out;
    }

    /**
     * @brief context 的 JSON 载荷。
     *
     * @internal incoming/outgoing 两桶各由 detail::context_edges_bucket
     *           按边类型分组产出。
     */
    [[nodiscard]]
    auto context_json(
        const ContextView&                   view,
        GraphStore&                          store,
        std::span<const cg::db::TypeHintRow> addr_taken) -> std::string
    {
        json::Object root;
        root.set("symbol", symbol_json(view.symbol));
        if (view.template_info.is_template)
        {
            root.set("template", template_info_json(view.template_info));
        }
        // 外部边界 RTA 标注（root set 线，context 展示；与文本输出口径一致）。
        if (view.symbol.kind == SymbolKind::Record)
        {
            if (const auto boundary = external_boundary_row(store, view.symbol))
            {
                json::Object o;
                o.set("kind", external_boundary_phrase(boundary->first));
                o.set(
                    "libraryInternalReach",
                    static_cast<std::int64_t>(boundary->second));
                root.set("externalBoundary", std::move(o));
            }
        }

        root.set("incoming", detail::context_edges_bucket(view, store, true));
        root.set("outgoing", detail::context_edges_bucket(view, store, false));
        if (!view.unresolved_calls.empty())
        {
            root.set(
                "unresolvedCalls",
                unresolved_calls_json(store, view.unresolved_calls));
        }
        if (view.dispatch_mode != cg::graph::DispatchMode::Off)
        {
            DispatchCounts counts;
            // 与文本口径一致：只数 incoming，无派发信号不设对象。
            for (const cg::graph::ContextEdge& e : view.incoming)
            {
                counts.add(e.dispatch_status, e.indirect_tier);
            }
            if (counts.has_story())
            {
                root.set(
                    "dispatch",
                    dispatch_summary_json(view.dispatch_mode, counts));
            }
        }
        if (view.family.size() > 1)
        {
            json::Array fam;
            for (const cg::db::SymId m : view.family)
            {
                if (const auto row = cg::db::get_symbol(store, m))
                {
                    json::Object o;
                    o.set("uid", row->id);
                    o.set("qualified_name", row->qualified_name);
                    o.set("queried", row->id == view.symbol.id);
                    fam.add(std::move(o));
                }
            }
            root.set("family", std::move(fam));
        }
        if (!addr_taken.empty())
        {
            root.set("addressTaken", address_taken_json(store, addr_taken));
        }
        dispatch_stale_json(root, view.dispatch_stale_files);
        return json::stringify(std::move(root));
    }

    /** @brief callers/callees 的文本表格（按深度分节；调用点坐标口径）。 */
    [[nodiscard]]
    auto neighbors_text(
        bool                                 up,
        const SymbolRow&                     target,
        const NeighborsResult&               result,
        GraphStore&                          store,
        std::optional<int>                   top,
        std::span<const cg::db::TypeHintRow> addr_taken) -> std::string
    {
        std::string out = template_note_text(
            result.template_info,
            up ? "callers" : "callees");
        out += std::format(
            "{}  ({}, {})\n",
            std::format("{}{}", target.qualified_name, params_suffix(target)),
            cg::db::name_of(target.kind),
            location_of(target));
        if (result.family.size() > 1)
        {
            out += std::format(
                "override family merged: {} members (--no-merge excludes)\n",
                result.family.size());
        }
        const bool dispatch_visible =
            result.dispatch_mode != cg::graph::DispatchMode::Off;
        if (dispatch_visible && !result.entries.empty())
        {
            DispatchCounts counts;
            for (const auto& entry : result.entries)
            {
                counts.add(entry.dispatch_status, entry.indirect_tier);
            }
            out += dispatch_summary_text(counts);
        }
        int               depth = 0;
        const std::size_t total = result.entries.size();
        std::size_t       shown = 0;
        for (const auto& entry : result.entries)
        {
            if (top.has_value() && shown >= static_cast<std::size_t>(*top))
            {
                break;
            }
            ++shown;
            if (entry.depth != depth)
            {
                depth = entry.depth;
                out += std::format("  depth {}\n", depth);
            }
            const auto        row = cg::db::get_symbol(store, entry.id);
            const std::string name = row ? row->qualified_name : "?";
            // 双行号口径（实测）：主坐标=对端符号定义
            // 行（与 query/impact/trace 一致），调用点移入 calls: 段（同文件
            // 省文件名）；边行缺失时只有定义坐标（诚实降级，不冒充调用点）。
            std::string where;
            if (const auto site =
                    detail::neighbor_site_of(store, up, target, entry))
            {
                const std::string def_where =
                    row ? location_of(*row) : std::string{"?"};
                if (row && site->file == row->file)
                {
                    where = std::format("{}  calls:{}", def_where, site->line);
                }
                else
                {
                    where = std::format(
                        "{}  calls:{}:{}",
                        def_where,
                        site->file,
                        site->line);
                }
            }
            else
            {
                where = row ? location_of(*row) : "?";
            }
            if (entry.occurrences > 1)
            {
                where += std::format(" x{}", entry.occurrences);
            }
            out += std::format("    {:<32} {}", name, where);
            if (entry.depth > 1)
            {
                const auto via = cg::db::get_symbol(store, entry.via_id);
                out +=
                    std::format("   (via {})", via ? via->qualified_name : "?");
            }
            out += family_note(store, entry.family_origin);
            out += template_instances_note(entry.template_instances);
            if (dispatch_visible)
            {
                out += dispatch_note(
                    entry.dispatch_source,
                    entry.indirect_tier,
                    entry.dispatch_status,
                    entry.dispatch_confidence);
            }
            out += '\n';
        }
        if (top.has_value() && shown < total)
        {
            out += std::format(
                "    ... and {} more (raise --top to list them)\n",
                total - shown);
        }
        // truncated = 结果被截断（列出 < 找到）：--top 截断处实算为 yes；
        // 深度前沿信号移至 deeper 注记（三要素定义见 deeper_note）。
        out += std::format(
            "{} {} total (truncated: {})\n",
            total,
            up ? "callers" : "callees",
            yes_no(top.has_value() && shown < total));
        out += deeper_note(result.truncated);
        if (!up)
        {
            out += unresolved_calls_text(store, result.unresolved_calls);
        }
        out +=
            address_taken_text(store, target, addr_taken, result.dispatch_mode);
        out += dispatch_stale_text(result.dispatch_stale_files);
        return out;
    }

    /** @brief callers/callees 的 JSON 载荷。 */
    [[nodiscard]]
    auto neighbors_json(
        bool                                 up,
        const SymbolRow&                     target,
        int                                  depth,
        const NeighborsResult&               result,
        GraphStore&                          store,
        std::optional<int>                   top,
        std::span<const cg::db::TypeHintRow> addr_taken,
        const CallersBlindSpots*             blind = nullptr,
        std::span<const cg::db::EdgeRow>     callback_registrars = {})
        -> std::string
    {
        json::Object root;
        root.set("target", symbol_json(target));
        if (result.template_info.is_template)
        {
            root.set("template", template_info_json(result.template_info));
        }
        root.set("depth", static_cast<std::int64_t>(depth));
        root.set("direction", up ? "up" : "down");
        root.set("total", static_cast<std::int64_t>(result.entries.size()));
        if (blind != nullptr)
        {
            // 零调用者置信标注：三种假零路径逐项实查（外场反馈要求的载荷完备性）。
            json::Object reason;
            reason.set(
                "pointer_calls_invisible",
                blind->pointer_calls_invisible);
            reason.set(
                "sibling_dispatch_possible",
                blind->sibling_dispatch_possible);
            reason.set("member_address_taken", blind->member_address_taken);
            root.set("no_callers_reason", std::move(reason));
            if (!callback_registrars.empty())
            {
                root.set(
                    "callbackRegistrars",
                    detail::callback_registration_json(
                        store,
                        callback_registrars));
            }
        }
        if (top.has_value())
        {
            root.set("top", static_cast<std::int64_t>(*top));
        }
        const std::size_t total = result.entries.size();
        std::size_t       shown = 0;
        json::Array       entries;
        for (const auto& e : result.entries)
        {
            if (top.has_value() && shown >= static_cast<std::size_t>(*top))
            {
                break;
            }
            ++shown;
            const auto   row = cg::db::get_symbol(store, e.id);
            json::Object o;
            // file/line = 调用点坐标（与 context_json 同口径）；
            // 边行缺失时回退对端符号的定义坐标。
            const auto site = detail::neighbor_site_of(store, up, target, e);
            if (row)
            {
                o.set("uid", row->id);
                o.set("kind", std::string_view{cg::db::name_of(row->kind)});
                o.set("qualified_name", row->qualified_name);
            }
            else
            {
                o.set("uid", e.id);
            }
            if (site.has_value())
            {
                o.set("file", site->file);
                o.set("line", static_cast<std::int64_t>(site->line));
            }
            else if (row)
            {
                o.set("file", row->file);
                o.set("line", static_cast<std::int64_t>(row->line));
            }
            // 对端符号定义坐标（双行号补齐：line 保持调用点=向后兼容，
            // def_line/def_file 与 query/impact 的符号坐标同口径）。
            if (row && site.has_value())
            {
                o.set("def_file", row->file);
                o.set("def_line", static_cast<std::int64_t>(row->line));
            }
            // col/parent 取对端符号定义行（对齐 impact byDepth 的符号对象；
            // 上面的 file/line 仍是调用点坐标，两套口径并存是刻意的）。
            if (row)
            {
                o.set("col", static_cast<std::int64_t>(row->col));
                if (row->parent.empty())
                {
                    o.set_null("parent");
                }
                else
                {
                    o.set("parent", row->parent);
                }
            }
            o.set("depth", static_cast<std::int64_t>(e.depth));
            if (const auto via = cg::db::get_symbol(store, e.via_id);
                via && e.depth > 1)
            {
                o.set("via", via->qualified_name);
            }
            else
            {
                o.set_null("via");
            }
            if (e.family_origin != 0)
            {
                const auto origin = cg::db::get_symbol(store, e.family_origin);
                o.set(
                    "familyOrigin",
                    origin ? origin->qualified_name : std::string{"?"});
            }
            if (!e.template_instances.empty())
            {
                o.set(
                    "templateInstances",
                    template_instances_json(e.template_instances));
            }
            o.set("occurrences", e.occurrences);
            if (result.dispatch_mode != cg::graph::DispatchMode::Off)
            {
                dispatch_json_fields(
                    o,
                    e.dispatch_source,
                    e.indirect_tier,
                    e.dispatch_status,
                    e.dispatch_confidence);
                if (e.dispatch_status == DispatchStatus::Inferred)
                {
                    o.set("viaType", dispatch_source_name(e.dispatch_source));
                    o.set("confidence", e.dispatch_confidence);
                }
            }
            entries.add(std::move(o));
        }
        // truncated = 结果被截断（列出 < 找到），--top 截断处实算；前沿信
        // 号由 deeperEdgesExist 独立承载（deeper_note 三要素注释）。
        root.set("truncated", top.has_value() && shown < total);
        root.set("deeperEdgesExist", result.truncated);
        root.set("entries", std::move(entries));
        if (!up && !result.unresolved_calls.empty())
        {
            root.set(
                "unresolvedCalls",
                unresolved_calls_json(store, result.unresolved_calls));
        }
        if (result.dispatch_mode != cg::graph::DispatchMode::Off)
        {
            DispatchCounts counts;
            for (const auto& e : result.entries)
            {
                counts.add(e.dispatch_status, e.indirect_tier);
            }
            root.set(
                "dispatch",
                dispatch_summary_json(result.dispatch_mode, counts));
        }
        if (result.family.size() > 1)
        {
            json::Array fam;
            for (const cg::db::SymId m : result.family)
            {
                if (const auto row = cg::db::get_symbol(store, m))
                {
                    fam.add(row->qualified_name);
                }
            }
            root.set("family", std::move(fam));
        }
        if (!addr_taken.empty())
        {
            root.set("addressTaken", address_taken_json(store, addr_taken));
        }
        dispatch_stale_json(root, result.dispatch_stale_files);
        return json::stringify(std::move(root));
    }
} // namespace cg::cli::render
