module;
#include "../src/analysis/symbits.kernels.h"

export module cg.test.analysis;

// 动态派发分析（schema v11）：类型线索采集、函数内传播、
// 全局不动点、三个具名 demo 夹具，以及两次全新
// 索引之间字节级一致的确定性。

import std;
import cg.util;
import cg.util.platform;
import cg.clang;
import cg.extract;
import cg.db;
import cg.graph;
import cg.analysis;
import cg.test.harness;

namespace
{

    using R = cg::test::Result;
    namespace db = cg::db;

    constexpr std::string_view fixture_root = CCG_DISPATCH_FIXTURE_DIR;

    [[nodiscard]]
    auto fixture(std::string_view name) -> std::string
    {
        return cg::util::norm_path(
            std::string{fixture_root} + "/" + std::string{name});
    }

    /** @brief 按给定项目根目录运行内存全量索引（夹具与内联语料共用）。 */
    [[nodiscard]]
    auto index_root(cg::db::GraphStore& store, const std::string& root)
        -> cg::graph::IndexSummary
    {
        cg::graph::IndexOptions opt;
        opt.roots = {root};
        opt.force = true;
        opt.progress = false;
        opt.compile_db_path = root + "/compile_commands.json";
        cg::graph::Indexer indexer{store, std::move(opt)};
        return indexer.run(
            cg::clang::load(root + "/compile_commands.json", {}));
    }

    [[nodiscard]]
    auto index_fixture(cg::db::GraphStore& store, std::string_view name)
        -> cg::graph::IndexSummary
    {
        return index_root(store, fixture(name));
    }

    /** @brief 在临时目录写入单文件内联源码与编译数据库并运行内存全量索引。 */
    [[nodiscard]]
    auto index_inline_cpp(
        cg::db::GraphStore& store,
        std::string_view    scratch_name,
        std::string_view    main_cpp) -> cg::graph::IndexSummary
    {
        const cg::test::ScratchDir scratch{std::filesystem::absolute(
            std::filesystem::temp_directory_path() / scratch_name)};
        const std::string          root =
            cg::util::norm_path(scratch.base.generic_string());
        scratch.put(scratch.base / "main.cpp", main_cpp);
        const std::string main_path =
            cg::util::norm_path((scratch.base / "main.cpp").generic_string());
        scratch.put(
            scratch.base / "compile_commands.json",
            std::format(
                "[{{\"directory\":\"{}\",\"file\":\"{}\","
                "\"command\":\"clang++ -std=c++23 -c {}\"}}]",
                root,
                main_path,
                main_path));
        return index_root(store, root);
    }

    struct DEdge
    {
        cg::db::SymId src = 0;
        cg::db::SymId dst = 0;
        double        confidence = 0.0;
        std::uint32_t attrs = 0;
        int           line = 0;
        std::string   src_name;
        std::string   dst_name;
    };

    [[nodiscard]]
    auto dispatch_edges(cg::db::GraphStore& store) -> std::vector<DEdge>
    {
        std::vector<DEdge> out;
        for (const cg::db::EdgeRow& e : cg::db::all_edges(store))
        {
            if (e.type != cg::db::EdgeType::VirtualDispatch)
            {
                continue;
            }
            const auto src = cg::db::get_symbol(store, e.src);
            const auto dst = cg::db::get_symbol(store, e.dst);
            out.push_back(
                {.src = e.src,
                 .dst = e.dst,
                 .confidence = e.confidence,
                 .attrs = e.attrs,
                 .line = e.site_line,
                 .src_name = src ? src->qualified_name : "?",
                 .dst_name = dst ? dst->qualified_name : "?"});
        }
        return out;
    }

    [[nodiscard]]
    auto find_edge(
        const std::vector<DEdge>& edges,
        std::string_view          src,
        std::string_view          dst) -> const DEdge*
    {
        for (const DEdge& e : edges)
        {
            if (e.src_name == src && e.dst_name == dst)
            {
                return &e;
            }
        }
        return nullptr;
    }

    /**
     * @brief 观察站的结构判据助手：caller 全部派发推断边的置信上限。
     *
     * @internal 与 reason 字面匹配互补的负形总闸——任何分支（既有或
     *           未来新增）在观察站上产出 High(1.0) 直连边都会被抓，
     *           reason 换路径迁移不再穿透断言。
     */
    [[nodiscard]]
    auto top_inferred_confidence(
        const std::vector<DEdge>& edges,
        std::string_view          src) -> double
    {
        double top = 0.0;
        for (const DEdge& e : edges)
        {
            if (e.src_name == src && e.confidence > top)
            {
                top = e.confidence;
            }
        }
        return top;
    }

    [[nodiscard]]
    auto hint_has(
        cg::db::GraphStore& store,
        int                 source,
        std::string_view    needle) -> bool
    {
        for (const cg::db::TypeHintRow& row : store.all_type_hints())
        {
            if (row.source == source
                && store.type_set_text(row.type_ids).find(needle)
                       != std::string::npos)
            {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]]
    auto site_of(
        cg::db::GraphStore& store,
        std::string_view    caller,
        std::string_view    callee,
        int                 line) -> std::optional<cg::db::CallSiteRow>
    {
        for (const cg::db::CallSiteRow& row : store.all_call_sites())
        {
            const auto c = cg::db::get_symbol(store, row.caller_id);
            if (c && c->qualified_name == caller && row.callee_name == callee
                && row.line == line)
            {
                return row;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]]
    auto site_named(
        cg::db::GraphStore& store,
        std::string_view    caller,
        std::string_view    callee) -> std::optional<cg::db::CallSiteRow>
    {
        for (const cg::db::CallSiteRow& row : store.all_call_sites())
        {
            const auto c = cg::db::get_symbol(store, row.caller_id);
            if (c && c->qualified_name == caller && row.callee_name == callee)
            {
                return row;
            }
        }
        return std::nullopt;
    }

    /**
     * @brief 指定调用点存在且其实参目标文本含 needle。
     *
     * @internal 目标键为弱引用文本的 JSON 数组，按子串检查；缺目标断言
     *           由 site_arg_target_lacks 承担，调用点不存在两者都返回假。
     */
    [[nodiscard]]
    auto site_arg_target_has(
        cg::db::GraphStore& store,
        std::string_view    caller,
        std::string_view    callee,
        std::string_view    needle) -> bool
    {
        const auto site = site_named(store, caller, callee);
        return site.has_value()
               && std::string_view{site->arg_targets}.find(needle)
                      != std::string_view::npos;
    }

    /**
     * @brief 指定调用点存在且其实参目标文本不含 needle。
     */
    [[nodiscard]]
    auto site_arg_target_lacks(
        cg::db::GraphStore& store,
        std::string_view    caller,
        std::string_view    callee,
        std::string_view    needle) -> bool
    {
        const auto site = site_named(store, caller, callee);
        return site.has_value()
               && std::string_view{site->arg_targets}.find(needle)
                      == std::string_view::npos;
    }

    // --------------------------------------------------------- 采集层线索 ----

    void l0_direct_new(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "l0");
        const std::vector<DEdge> edges = dispatch_edges(store);
        const DEdge*             e = find_edge(edges, "probes", "Impl::f");
        cg::test::check(r, e != nullptr, "direct new reaches Impl::f");
        if (e != nullptr)
        {
            cg::test::check(
                r,
                e->confidence == 1.0,
                "direct new is high confidence (1.0)");
            cg::test::check(
                r,
                (e->attrs & cg::db::edge_attrs::dispatch_inferred) != 0,
                "inferred dispatch attrs");
            cg::test::check(
                r,
                (e->attrs & cg::db::edge_attrs::dispatch_fallback) == 0,
                "not a fallback edge");
        }
        cg::test::check(
            r,
            hint_has(
                store,
                static_cast<int>(cg::analysis::HintSource::DirectNew),
                "Impl"),
            "direct_new type hint records Impl");
    }

    void l0_cast_down(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "l0");
        const std::vector<DEdge> edges = dispatch_edges(store);
        bool                     medium = false;
        for (const DEdge& e : edges)
        {
            if (e.src_name == "probes" && e.dst_name == "Impl::f"
                && e.confidence == 0.7)
            {
                medium = true;
            }
        }
        cg::test::check(
            r,
            medium,
            "static_cast<Impl*> clue yields a medium (0.7) edge");
        cg::test::check(
            r,
            hint_has(
                store,
                static_cast<int>(cg::analysis::HintSource::CastDown),
                "Impl"),
            "cast_down hint records the cast target");
        bool low_downcast = false;
        for (const cg::db::TypeHintRow& row : store.all_type_hints())
        {
            if (row.source
                    == static_cast<int>(cg::analysis::HintSource::CastDown)
                && row.var_name == "d" && row.confidence == 2)
            {
                low_downcast = true;
            }
        }
        cg::test::check(
            r,
            low_downcast,
            "provable downcast target starts as a low candidate");
    }

    void l0_other_sources(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "l0");
        cg::test::check(
            r,
            hint_has(
                store,
                static_cast<int>(cg::analysis::HintSource::MakeUnique),
                "Impl"),
            "make_unique<T> clue records T");
        cg::test::check(
            r,
            hint_has(
                store,
                static_cast<int>(cg::analysis::HintSource::DirectAggregate),
                "Obj"),
            "aggregate initialization clue records Obj");
        cg::test::check(
            r,
            hint_has(
                store,
                static_cast<int>(cg::analysis::HintSource::AddressOfObject),
                "Obj"),
            "&object clue records the object type");
    }

    // --------------------------------------------------------- 函数内流
    // --------

    void l1_alias(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "l1");
        const std::vector<DEdge> dw_edges = dispatch_edges(store);
        const DEdge* e = find_edge(dw_edges, "local_alias", "Impl::f");
        cg::test::check(r, e != nullptr, "alias propagates to Impl::f");
        cg::test::check(
            r,
            e != nullptr && e->confidence == 0.7,
            "single local alias is medium (0.7)");
    }

    void l1_conditional(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "l1");
        const std::vector<DEdge> edges = dispatch_edges(store);
        const DEdge*             a = find_edge(edges, "conditional", "Impl::f");
        const DEdge* b = find_edge(edges, "conditional", "Other::f");
        cg::test::check(
            r,
            a != nullptr && b != nullptr,
            "conditional yields both dynamic candidates");
        cg::test::check(
            r,
            a != nullptr && a->confidence == 0.4 && b != nullptr
                && b->confidence == 0.4,
            "multiple candidates are low confidence (0.4)");
        // 按 caller+callee 定位该函数体内唯一的 a->f() 调用点，不与夹具
        // 绝对行号耦合（conditional 内的调用点随夹具内容增删会移位）。
        const auto site = site_named(store, "conditional", "f");
        cg::test::check(
            r,
            site.has_value()
                && site->candidates.find("conditional_merge")
                       != std::string::npos,
            "conditional multi-type slot reports conditional_merge");
    }

    void l1_return_flow(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "l1");
        const std::vector<DEdge> dw_edges = dispatch_edges(store);
        const DEdge* e = find_edge(dw_edges, "from_return", "Impl::f");
        cg::test::check(r, e != nullptr, "return-slot flow reaches Impl::f");
        cg::test::check(
            r,
            e != nullptr && e->confidence == 0.7,
            "return flow is medium (0.7)");
    }

    // ------------------------------------------------------------ 全局流
    // --------

    void l2_param_flow(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "l2");
        const std::vector<DEdge> dw_edges = dispatch_edges(store);
        const DEdge*             e = find_edge(dw_edges, "take1", "Impl1::f");
        cg::test::check(r, e != nullptr, "L2 argument -> parameter flow");
        cg::test::check(
            r,
            e != nullptr && e->confidence == 0.7,
            "single caller parameter flow is medium (0.7)");
    }

    void l2_return_flow(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "l2");
        const std::vector<DEdge> dw_edges = dispatch_edges(store);
        const DEdge*             e = find_edge(dw_edges, "main", "Impl1::f");
        cg::test::check(
            r,
            e != nullptr,
            "L2 cross-TU return flow reaches Impl1::f");
        cg::test::check(
            r,
            e != nullptr && e->confidence == 0.7,
            "cross-TU return flow is medium (0.7)");
    }

    void l2_multi_caller(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "l2");
        const std::vector<DEdge> edges = dispatch_edges(store);
        const DEdge*             a = find_edge(edges, "take2", "Impl1::f");
        const DEdge*             b = find_edge(edges, "take2", "Impl2::f");
        cg::test::check(
            r,
            a != nullptr && b != nullptr,
            "two callers with different dynamic types keep both");
        cg::test::check(
            r,
            a != nullptr && b != nullptr && a->confidence == 0.4
                && b->confidence == 0.4,
            "multiple dynamic types are low confidence (0.4)");
        // 调用点本身必须公布它的候选集。
        const auto site = site_of(store, "take2", "f", 7);
        cg::test::check(
            r,
            site.has_value() && site->resolved,
            "take2 call site is resolved");
        cg::test::check(
            r,
            site.has_value()
                && site->candidates.find("|Impl1|f|") != std::string::npos
                && site->candidates.find("|Impl2|f|") != std::string::npos,
            "call_sites.candidates keeps both targets");
    }

    [[nodiscard]]
    auto site_for(
        cg::db::GraphStore& store,
        std::string_view    caller,
        std::string_view    callee,
        bool                want_virtual) -> std::optional<cg::db::CallSiteRow>
    {
        for (const cg::db::CallSiteRow& row : store.all_call_sites())
        {
            const auto c = cg::db::get_symbol(store, row.caller_id);
            if (c && c->qualified_name == caller && row.callee_name == callee
                && row.is_virtual == want_virtual)
            {
                return row;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]]
    auto symbol_id(cg::db::GraphStore& store, std::string_view qualified)
        -> cg::db::SymId
    {
        const auto found = cg::db::find_symbols(store, qualified, {});
        return found.matches.empty() ? 0 : found.matches.front().id;
    }

    /**
     * @brief 派发结果里按站点 id 找解析站点；找不到给空指针。
     *
     * @internal 站点 id 是 call_sites 的主键，派发结果里同 id 至多一条，
     *           按首个命中返回。
     */
    [[nodiscard]]
    auto resolved_site_of(
        const cg::analysis::DispatchResult& dispatch,
        std::int64_t site_id) -> const cg::analysis::ResolvedCallSite*
    {
        for (const cg::analysis::ResolvedCallSite& s : dispatch.sites)
        {
            if (s.site_id == site_id)
            {
                return &s;
            }
        }
        return nullptr;
    }

    /** @brief 动态证据必须只来自对象创建/转型/取地址，绝不来自静态容器元素。 */
    void container_element_is_not_dynamic(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "rangefor");
        const std::vector<DEdge> edges = dispatch_edges(store);
        bool                     inferred = false;
        const DEdge*             marker = nullptr;
        for (const DEdge& e : edges)
        {
            if (e.confidence > 0.0)
            {
                inferred = true;
            }
            if (e.src_name == "main" && e.dst_name == "Base::f")
            {
                marker = &e;
            }
        }
        cg::test::check(
            r,
            !inferred,
            "range-for element static type never becomes inferred evidence");
        cg::test::check(
            r,
            marker != nullptr && marker->confidence == 0.0
                && (marker->attrs & cg::db::edge_attrs::dispatch_fallback) != 0
                && (marker->attrs & cg::db::edge_attrs::dispatch_inferred) == 0,
            "range-for yields one family-level fallback marker");
        const auto site = site_for(store, "main", "f", true);
        cg::test::check(
            r,
            site.has_value()
                && site->candidates.find("|D1|f|") != std::string::npos
                && site->candidates.find("|D2|f|") != std::string::npos,
            "range-for candidate set keeps both implementations");
    }

    /** @brief `set(make())` 的实参经 #ret 槽传播，不把声明返回类型当证据。 */
    void call_argument_return_slot(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "callarg");
        const std::vector<DEdge> edges = dispatch_edges(store);
        const DEdge*             e = find_edge(edges, "set", "Impl::f");
        cg::test::check(
            r,
            e != nullptr,
            "set(make()) resolves through the callee return slot");
        cg::test::check(
            r,
            e != nullptr && e->confidence == 0.7,
            "return-slot argument flow is medium (0.7)");
        for (const DEdge& candidate : edges)
        {
            cg::test::check(
                r,
                !(candidate.src_name == "set" && candidate.dst_name == "I::f"
                  && candidate.confidence > 0.0),
                "declaration return type I* is never a medium dynamic target");
        }
    }

    /** @brief 变量实参传播（schema v11 的 call_sites.arg_vars）。 */
    void argument_variable_flow(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "vararg");
        const std::vector<DEdge> dw_edges = dispatch_edges(store);
        const DEdge*             e = find_edge(dw_edges, "set", "Impl::f");
        cg::test::check(
            r,
            e != nullptr,
            "set(p) propagates p's dynamic type across TUs");
        cg::test::check(
            r,
            e != nullptr && e->confidence == 0.7,
            "variable argument flow is medium (0.7)");
    }

    /** @brief 跨 TU 返回值 -> 局部变量 -> 实参 -> 形参 的完整链。 */
    void return_value_via_parameter(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "retflow2");
        const std::vector<DEdge> dw_edges = dispatch_edges(store);
        const DEdge*             e = find_edge(dw_edges, "set", "Impl::f");
        cg::test::check(
            r,
            e != nullptr,
            "make() -> q -> set(q) crosses TUs to Impl::f");
        cg::test::check(
            r,
            e != nullptr && e->confidence == 0.7,
            "cross-TU return/variable flow is medium (0.7)");
    }

    /** @brief 每个动态类型独立求最近覆盖：混合 override 不丢基类候选。 */
    void mixed_override_nearest(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "mixedoverride");
        const std::vector<DEdge> edges = dispatch_edges(store);
        const DEdge*             d1 = find_edge(edges, "use", "D1::f");
        const DEdge*             base = find_edge(edges, "use", "Base::f");
        cg::test::check(
            r,
            d1 != nullptr,
            "overriding dynamic type reaches D1::f");
        cg::test::check(
            r,
            base != nullptr,
            "non-overriding dynamic type reaches Base::f (no lost candidate)");
        cg::test::check(
            r,
            d1 != nullptr && base != nullptr && d1->confidence == 0.4
                && base->confidence == 0.4,
            "both mixed-override candidates are low confidence (0.4)");
    }

    /** @brief 函数指针/成员指针调用必须留行并给出可读 fallback 原因。 */
    void indirect_call_is_reported(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "fptr");
        std::optional<cg::db::CallSiteRow> indirect;
        for (const cg::db::CallSiteRow& row : store.all_call_sites())
        {
            const auto c = cg::db::get_symbol(store, row.caller_id);
            if (c && c->qualified_name == "g" && row.indirect)
            {
                indirect = row;
            }
        }
        cg::test::check(
            r,
            indirect.has_value(),
            "member-pointer call leaves a call_sites row");
        cg::test::check(
            r,
            indirect.has_value() && !indirect->resolved
                && !indirect->callee_resolved
                && indirect->fallback_reason == "indirect_call",
            "indirect call reports reason=indirect_call");
        for (const DEdge& e : dispatch_edges(store))
        {
            cg::test::check(
                r,
                e.src_name != "g",
                "indirect call never fabricates a dispatch target");
        }
    }

    /** @brief 智能指针接收者剥掉 operator-> 后绑定到 make_unique 线索。 */
    void smart_pointer_receiver(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "smart");
        const std::vector<DEdge> dw_edges = dispatch_edges(store);
        const DEdge*             e = find_edge(dw_edges, "main", "Impl::f");
        cg::test::check(
            r,
            e != nullptr,
            "unique_ptr receiver resolves to Impl::f");
        cg::test::check(
            r,
            e != nullptr && e->confidence == 0.7,
            "make_unique evidence is medium (0.7)");
    }

    /** @brief 字段赋值：this->field 由记录所有者槽解析。 */
    void field_assignment_flow(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "field");
        const std::vector<DEdge> dw_edges = dispatch_edges(store);
        const DEdge*             e = find_edge(dw_edges, "S::run", "Impl::f");
        cg::test::check(
            r,
            e != nullptr,
            "field assignment in bind() reaches run()'s call site");
        cg::test::check(
            r,
            e != nullptr && e->confidence == 0.7,
            "field flow is medium (0.7)");
        const auto site = site_for(store, "S::run", "f", true);
        cg::test::check(
            r,
            site.has_value() && site->receiver_is_this
                && site->receiver_name == "p",
            "implicit this->field receiver is reported as the field");
    }

    /**
     * @brief 函数体字段工厂赋值：标准库智能指针成员在成员函数体内被
     *        make_unique 赋值（标准库壳不满足指针式壳直属 T* 字段判据），
     *        模板实参 pointee 证据进字段槽，另一成员函数的虚站点决议。
     */
    void field_factory_assignment(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "field-factory");
        const std::vector<DEdge> dw_edges = dispatch_edges(store);
        const DEdge*             e = find_edge(dw_edges, "S::run", "Impl::f");
        cg::test::check(
            r,
            e != nullptr,
            "setup()'s make_unique field write reaches run()'s site");
        cg::test::check(
            r,
            e != nullptr && e->confidence == 0.7,
            "factory field flow is medium (0.7)");
        const DEdge* mp = find_edge(dw_edges, "Multi::run", "Impl::f");
        const DEdge* mq = find_edge(dw_edges, "Multi::run", "Impl2::f");
        cg::test::check(
            r,
            mp != nullptr && mq != nullptr && mp->confidence == 0.7
                && mq->confidence == 0.7,
            "two factory-assigned fields keep separate slot evidence");
        const auto ambi = site_for(store, "Ambi::run", "f", true);
        bool       ambi_dual_low = false;
        if (ambi.has_value())
        {
            // 多候选族口径：两条 low 档候选并列（make_unique_multiple），
            // 决议不得单选升 medium。
            const std::string& text = ambi->candidates;
            std::size_t        hits = 0;
            for (std::size_t pos = 0;
                 (pos = text.find("make_unique_multiple", pos))
                 != std::string::npos;
                 pos += 21)
            {
                ++hits;
            }
            ambi_dual_low = hits == 2 && ambi->confidence >= 2;
        }
        cg::test::check(
            r,
            ambi_dual_low,
            "dual factory assignment merges to two low candidates, "
            "never a medium single pick");
        const auto null_site = site_for(store, "Null::run", "f", true);
        cg::test::check(
            r,
            null_site.has_value() && !null_site->resolved
                && (null_site->receiver_types.empty()
                    || null_site->receiver_types == "[]"),
            "non-factory RHS (nullptr) yields no fabricated evidence");
        const DEdge* local = find_edge(dw_edges, "local_late", "Impl::f");
        cg::test::check(
            r,
            local != nullptr && local->confidence == 0.7,
            "late-declared local unique_ptr assignment is covered too");
        const DEdge* shared = find_edge(dw_edges, "Shared::run", "Impl::f");
        cg::test::check(
            r,
            shared != nullptr && shared->confidence == 0.7,
            "make_shared field factory assignment is covered equally");
    }

    /** @brief 巨型覆盖族：fallback 每站点一条边，候选集封顶且显式标记。 */
    void fallback_is_family_level(R& r)
    {
        db::GraphStore                store{":memory:"};
        const cg::graph::IndexSummary sum = index_fixture(store, "wide");
        const std::vector<DEdge>      edges = dispatch_edges(store);
        cg::test::check(
            r,
            edges.size() == 1,
            "one fallback marker edge for one unresolved site");
        if (!edges.empty())
        {
            cg::test::check(
                r,
                edges.front().confidence == 0.0
                    && (edges.front().attrs
                        & cg::db::edge_attrs::dispatch_fallback)
                           != 0,
                "fallback marker is 0.0 with dispatch_fallback");
        }
        const auto  site = site_for(store, "use", "f", true);
        std::size_t candidate_count = 0;
        if (site.has_value())
        {
            const std::string& text = site->candidates;
            for (std::size_t pos = 0;
                 (pos = text.find("\"target\"", pos)) != std::string::npos;
                 pos += 8)
            {
                ++candidate_count;
            }
        }
        cg::test::check(
            r,
            site.has_value() && !site->resolved,
            "wide family site stays unresolved");
        cg::test::check(
            r,
            candidate_count > 1 && candidate_count <= 64,
            "candidate set keeps a bounded multiplicity (<= 64)");
        cg::test::check(
            r,
            site.has_value()
                && site->fallback_reason.find("candidates_truncated")
                       != std::string::npos,
            "candidate truncation is explicit in fallback_reason");
        cg::test::check(
            r,
            sum.analysis_rounds >= 1,
            "fixed-point rounds are observable");
        const auto rounds_meta = store.meta("analysis_rounds");
        const auto work_meta = store.meta("analysis_work_items");
        cg::test::check(
            r,
            rounds_meta.has_value() && std::stoll(*rounds_meta) >= 1
                && work_meta.has_value(),
            "fixed-point counters are persisted for ccg stats");
    }

    /** @brief call_sites.resolved 是 dispatch 解析；callee_resolved 单独上报。
     */
    void call_site_resolution_split(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "callarg");
        const auto virtual_site = site_for(store, "set", "f", true);
        cg::test::check(
            r,
            virtual_site.has_value() && virtual_site->resolved
                && virtual_site->callee_resolved,
            "resolved virtual site reports both resolutions");
        const auto plain = site_for(store, "main", "set", false);
        cg::test::check(
            r,
            plain.has_value() && !plain->resolved && plain->callee_resolved
                && plain->fallback_reason == "not_virtual",
            "non-virtual call has callee_resolved=1, dispatch resolved=0");
    }

    [[nodiscard]]
    auto neighbor_by_name(
        const cg::graph::NeighborsResult& result,
        std::string_view                  name,
        cg::db::GraphStore& st) -> const cg::graph::NeighborEntry*;

    /** @brief --dispatch 走查把同目标的 CALLS 与 dispatch 合并，不丢信息。 */
    void traverse_merges_dispatch(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "rangefor");
        const cg::db::SymId main_id = symbol_id(store, "main");
        cg::test::check(r, main_id != 0, "main symbol present");
        const cg::graph::NeighborsResult plain = cg::graph::callees(
            store,
            main_id,
            1,
            true,
            cg::graph::DispatchMode::Off);
        const cg::graph::NeighborsResult dispatched = cg::graph::callees(
            store,
            main_id,
            1,
            true,
            cg::graph::DispatchMode::Additive);
        const auto* plain_entry = neighbor_by_name(plain, "Base::f", store);
        const auto* merged = neighbor_by_name(dispatched, "Base::f", store);
        cg::test::check(
            r,
            plain_entry != nullptr && !plain_entry->has_dispatch,
            "default walk keeps dispatch out");
        cg::test::check(
            r,
            merged != nullptr && merged->has_dispatch
                && merged->dispatch_confidence == 0.0
                && (merged->dispatch_attrs
                    & cg::db::edge_attrs::dispatch_fallback)
                       != 0,
            "--dispatch merge keeps confidence/fallback on the CALLS destination");
        const cg::graph::ContextView view = cg::graph::context(
            store,
            main_id,
            false,
            cg::graph::DispatchMode::Additive);
        bool context_dispatch = false;
        for (const auto& edge : view.outgoing)
        {
            if (edge.edge.type == cg::db::EdgeType::VirtualDispatch
                && edge.other.qualified_name == "Base::f"
                && (edge.edge.attrs & cg::db::edge_attrs::dispatch_fallback)
                       != 0)
            {
                context_dispatch = true;
            }
        }
        cg::test::check(
            r,
            context_dispatch,
            "context --dispatch exposes fallback attrs");
    }

    /** 邻居结果里限定名精确命中的入口（未命中给空）。 */
    [[nodiscard]]
    auto neighbor_by_name(
        const cg::graph::NeighborsResult& result,
        std::string_view                  name,
        cg::db::GraphStore&               st) -> const cg::graph::NeighborEntry*
    {
        for (const auto& entry : result.entries)
        {
            const auto row = cg::db::get_symbol(st, entry.id);
            if (row && row->qualified_name == name)
            {
                return &entry;
            }
        }
        return nullptr;
    }

    /** 邻居结果里符号号命中的入口（未命中给空）。 */
    [[nodiscard]]
    auto neighbor_by_id(
        const cg::graph::NeighborsResult& result,
        cg::db::SymId                     id) -> const cg::graph::NeighborEntry*
    {
        for (const auto& entry : result.entries)
        {
            if (entry.id == id)
            {
                return &entry;
            }
        }
        return nullptr;
    }

    /**
     * @brief 默认精确模式：0.4 双实现候选可见、兄弟目标不互拉、
     *        基类仍保留全部 override 调用者，Off 回到纯静态视图。
     */
    void precise_dispatch_default(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "demo3");
        const cg::db::SymId base = symbol_id(store, "Base::f");
        const cg::db::SymId d1 = symbol_id(store, "D1::f");
        const cg::db::SymId d2 = symbol_id(store, "D2::f");
        cg::test::check(
            r,
            base != 0 && d1 != 0 && d2 != 0,
            "demo3 symbols present");
        const cg::db::SymId use = symbol_id(store, "use");
        cg::test::check(r, use != 0, "use symbol present");

        // 具体实现 D1 / D2：唯一调用者 use 的 0.4 候选低于 0.7 证据阈值，
        // 默认按整个 override 家族估算，不冒充具体动态目标。
        for (const cg::db::SymId impl : {d1, d2})
        {
            const cg::graph::NeighborsResult precise =
                cg::graph::callers(store, impl, 1);
            const auto* e = neighbor_by_id(precise, use);
            cg::test::check(
                r,
                e != nullptr
                    && e->dispatch_status
                           == cg::graph::DispatchStatus::FamilyEstimate
                    && !e->has_dispatch,
                "0.4 weak inference stays a family estimate");
            const cg::graph::NeighborsResult off = cg::graph::callers(
                store,
                impl,
                1,
                true,
                cg::graph::DispatchMode::Off);
            // Off 是家族合并的保守上界：use 仍会经 Base 的静态调用出现，
            // 但没有派发证据，状态必须是 none。
            const auto* off_entry = neighbor_by_id(off, use);
            cg::test::check(
                r,
                off_entry != nullptr
                    && off_entry->dispatch_status
                           == cg::graph::DispatchStatus::None
                    && !off_entry->has_dispatch,
                "Off keeps the family upper bound without dispatch evidence");
        }

        // 基类：0.4 弱推断不替换静态调用关系；use 仍是调用者，但
        // 不携带派发证据（不是 inferred）。
        const cg::graph::NeighborsResult base_callers =
            cg::graph::callers(store, base, 1);
        const auto* base_entry = neighbor_by_id(base_callers, use);
        cg::test::check(
            r,
            base_entry != nullptr
                && base_entry->dispatch_status
                       == cg::graph::DispatchStatus::None
                && !base_entry->has_dispatch,
            "base query keeps the static caller without a 0.4 inferred target");

        // trace：main -> use 是静态 calls，use -> D1 只有 0.4 弱推断；
        // 低于 0.7 阈值，默认不参与寻路。
        const cg::db::SymId          main_id = symbol_id(store, "main");
        const cg::graph::TraceResult precise_trace =
            cg::graph::trace(store, main_id, d1, 10);
        cg::test::check(
            r,
            !precise_trace.found,
            "trace does not follow a 0.4 weak-inference hop");
        bool saw_dispatch_hop = false;
        for (const cg::graph::TraceHop& hop : precise_trace.hops)
        {
            if (hop.via == cg::db::EdgeType::VirtualDispatch)
            {
                saw_dispatch_hop = true;
            }
        }
        cg::test::check(r, !saw_dispatch_hop, "trace has no 0.4 dispatch hop");
        const cg::graph::TraceResult off_trace = cg::graph::trace(
            store,
            main_id,
            d1,
            10,
            cg::graph::DispatchMode::Off);
        cg::test::check(r, !off_trace.found, "Off trace has no dispatch paths");
    }

    /** @brief changes 默认把正面派发调用者算作消费者，Off 不包含。 */
    void changes_include_dispatch_callers(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "demo2");
        const cg::db::SymId impl = symbol_id(store, "Impl::f");
        const cg::db::SymId set = symbol_id(store, "set");
        cg::test::check(r, impl != 0 && set != 0, "demo2 symbols present");
        const std::array<cg::db::SymId, 1> seeds{impl};
        const cg::graph::ChangesResult     precise =
            cg::graph::changes(store, seeds, 2);
        bool saw_set = false;
        for (const cg::graph::ChangesEntry& e : precise.consumers)
        {
            if (e.id == set
                && e.dispatch_status == cg::graph::DispatchStatus::Inferred)
            {
                saw_set = true;
            }
        }
        cg::test::check(
            r,
            saw_set,
            "changes lists the cross-TU dispatch caller");
        const cg::graph::ChangesResult off =
            cg::graph::changes(store, seeds, 2, cg::graph::DispatchMode::Off);
        bool off_set = false;
        bool off_set_inferred = false;
        for (const cg::graph::ChangesEntry& e : off.consumers)
        {
            if (e.id == set)
            {
                off_set = true;
                off_set_inferred =
                    e.dispatch_status == cg::graph::DispatchStatus::Inferred;
            }
        }
        // Off 仍可经 override 家族在更深的静态路径上看到 set，但绝不带
        // dispatch 证据；精确模式把它提升到深度 1 的 inferred。
        cg::test::check(
            r,
            off_set,
            "Off changes still reaches set via the override family");
        cg::test::check(
            r,
            !off_set_inferred,
            "Off changes never reports a dispatch-inferred caller");
        bool precise_shallow = false;
        for (const cg::graph::ChangesEntry& e : precise.consumers)
        {
            if (e.id == set && e.depth == 1
                && e.dispatch_status == cg::graph::DispatchStatus::Inferred)
            {
                precise_shallow = true;
            }
        }
        cg::test::check(
            r,
            precise_shallow,
            "precise changes finds the dispatch caller at depth 1");
    }

    /** demo3 三符号两深邻居走查的规范化转储。 */
    [[nodiscard]]
    auto demo3_walk_dump(cg::db::GraphStore& store) -> std::string
    {
        std::string out;
        for (const cg::db::SymId id :
             {symbol_id(store, "Base::f"),
              symbol_id(store, "D1::f"),
              symbol_id(store, "D2::f")})
        {
            const cg::graph::NeighborsResult res =
                cg::graph::callers(store, id, 2);
            for (const auto& e : res.entries)
            {
                out += std::format(
                    "{}|{}|{}|{}|{:.2f}|{}\n",
                    id,
                    e.id,
                    e.depth,
                    static_cast<int>(e.dispatch_status),
                    e.dispatch_confidence,
                    e.family_origin);
            }
        }
        return out;
    }

    /** @brief 同一语料两次默认查询逐字段一致（状态与置信度确定）。 */
    void precise_dispatch_deterministic(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "demo3");
        cg::test::check(
            r,
            demo3_walk_dump(store) == demo3_walk_dump(store),
            "two precise walks are byte-identical");
    }

    /** @brief 普通函数指针三种形态都必须留间接调用行，绝不静默。 */
    void function_pointer_variants(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "fptr_variants");
        std::map<std::string, cg::db::CallSiteRow> indirect;
        for (const cg::db::CallSiteRow& row : store.all_call_sites())
        {
            if (!row.indirect)
            {
                continue;
            }
            const auto c = cg::db::get_symbol(store, row.caller_id);
            if (c)
            {
                indirect.emplace(c->qualified_name, row);
            }
        }
        const auto local = indirect.find("main");
        const auto param = indirect.find("use_param");
        const auto member = indirect.find("S::run");
        cg::test::check(
            r,
            local != indirect.end(),
            "local function-pointer call leaves a call_sites row");
        cg::test::check(
            r,
            param != indirect.end(),
            "function-pointer parameter call leaves a row");
        cg::test::check(
            r,
            member != indirect.end(),
            "field function-pointer call leaves a row");
        for (const auto& [name, row] : indirect)
        {
            (void)name;
            cg::test::check(
                r,
                row.fallback_reason == "indirect_call" && !row.resolved
                    && !row.callee_resolved,
                "each function-pointer site reports indirect_call");
        }
        cg::test::check(
            r,
            dispatch_edges(store).empty(),
            "function-pointer calls never fabricate dispatch edges");
    }

    /** 指定调用者的全部调用点行。 */
    [[nodiscard]]
    auto call_site_rows_of(cg::db::GraphStore& store, std::string_view caller)
        -> std::vector<cg::db::CallSiteRow>
    {
        std::vector<cg::db::CallSiteRow> out;
        for (const cg::db::CallSiteRow& row : store.all_call_sites())
        {
            const auto c = cg::db::get_symbol(store, row.caller_id);
            if (c && c->qualified_name == caller)
            {
                out.push_back(row);
            }
        }
        return out;
    }

    /**
     * @brief 调用点是界外平台接口的形态：被调声明在界外且没有解析成库内
     *        符号。
     */
    [[nodiscard]]
    auto site_is_unresolved_external(const cg::db::CallSiteRow& row) -> bool
    {
        return row.callee_external && !row.callee_id.has_value()
               && !row.callee_resolved;
    }

    /** @brief 调用点是项目内函数的形态：被调声明在界内且解析成了库内符号。 */
    [[nodiscard]]
    auto site_is_resolved_in_project(const cg::db::CallSiteRow& row) -> bool
    {
        return !row.callee_external && row.callee_id.has_value()
               && row.callee_resolved;
    }

    /**
     * @brief 调用点是界内声明但没有解析成库内符号的形态：名单里的名字在项目
     *        内只有前置声明时既不是平台接口，也不被按名字认到别的同名函数。
     */
    [[nodiscard]]
    auto site_is_unresolved_in_project(const cg::db::CallSiteRow& row) -> bool
    {
        return !row.callee_external && !row.callee_id.has_value()
               && !row.callee_resolved;
    }

    /**
     * @brief 被调用表达式本身是调用（容器下标 / 嵌套调用）时必须留间接行。
     *
     * @internal 对抗类：`a[0]()`、`v[0]()`（operator[]）与 `get()()` 的外层
     * 调用都调用内层表达式的结果，绝不能沿用内层被调用者，也不能静默。
     * 真正的运算符调用（`make_vec()[0]`）不受影响。
     */
    void nested_callee_indirect(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "fptr_container");
        for (const std::string_view caller :
             {"use_array", "use_vector", "use_nested"})
        {
            std::size_t indirect = 0;
            for (const cg::db::CallSiteRow& row :
                 call_site_rows_of(store, caller))
            {
                if (!row.indirect)
                {
                    continue;
                }
                ++indirect;
                cg::test::check(
                    r,
                    row.fallback_reason == "indirect_call" && !row.resolved
                        && !row.callee_resolved,
                    "nested callee reports reason=indirect_call");
            }
            cg::test::check(
                r,
                indirect == 1,
                "nested callee leaves exactly one indirect row");
        }
        bool direct_get = false;
        for (const cg::db::CallSiteRow& row :
             call_site_rows_of(store, "use_nested"))
        {
            if (!row.indirect && row.callee_name == "get")
            {
                direct_get = true;
            }
        }
        cg::test::check(
            r,
            direct_get,
            "inner get() keeps its own direct call_sites row");
        for (const cg::db::CallSiteRow& row :
             call_site_rows_of(store, "use_operator"))
        {
            cg::test::check(
                r,
                !row.indirect,
                "genuine operator call is not an indirect call");
        }
        cg::test::check(
            r,
            dispatch_edges(store).empty(),
            "nested callee never fabricates dispatch edges");
        for (const cg::db::EdgeRow& e : cg::db::all_edges(store))
        {
            if (e.type != cg::db::EdgeType::Calls)
            {
                continue;
            }
            const auto src = cg::db::get_symbol(store, e.src);
            const auto dst = cg::db::get_symbol(store, e.dst);
            if (!src
                || (src->qualified_name != "use_array"
                    && src->qualified_name != "use_vector"
                    && src->qualified_name != "use_nested"))
            {
                continue;
            }
            cg::test::check(
                r,
                !(dst && dst->qualified_name == "g"),
                "nested callee never fabricates a call edge to g");
        }
    }

    /** @brief static_cast 包裹的指针调用/变量不得把转型目标当动态证据。 */
    void cast_wrapped_evidence(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "cast_wrap");
        const std::vector<DEdge> edges = dispatch_edges(store);
        for (const std::string_view caller : {"set_arg", "set_var", "use_init"})
        {
            const DEdge* e = find_edge(edges, caller, "Impl::f");
            cg::test::check(
                r,
                e != nullptr,
                "cast-wrapped value reaches Impl::f");
            cg::test::check(
                r,
                e != nullptr && e->confidence == 0.7,
                "cast-wrapped evidence is medium (0.7)");
        }
        for (const DEdge& e : edges)
        {
            cg::test::check(
                r,
                !(e.dst_name == "I::f" && e.confidence > 0.0),
                "cast target type is never positive dynamic evidence");
        }
    }

    /** @brief C 风格转换保留操作数证据、绝不采纳转换目标（SWIG 生成代码形态）。
     */
    void cstyle_cast_evidence(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "cstyle_cast");
        const std::vector<DEdge> edges = dispatch_edges(store);
        const DEdge* e = find_edge(edges, "use_new_assign", "Impl::f");
        cg::test::check(
            r,
            e != nullptr,
            "C-style cast keeps the operand new-Impl evidence");
        cg::test::check(
            r,
            e != nullptr && e->confidence == 0.7,
            "cast-wrapped operand evidence is medium (0.7)");
        for (const DEdge& edge : edges)
        {
            cg::test::check(
                r,
                !(edge.dst_name == "I::f" && edge.confidence > 0.0),
                "C-style cast target is never positive dynamic evidence");
        }
    }

    /**
     * @brief 转型声称证据：接收者指针来源未知时，
     *        reinterpret_cast / static_cast / C 样式转型的目标类型直接接
     *        受为接收者槽证据（接口声称展开成实现族并集）；槽有更强证据
     *        （直连 new / 入参扇投）时声称弃用。
     */
    void cast_claim_target_evidence(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "cast_target");
        const std::vector<DEdge> edges = dispatch_edges(store);
        // 三种转型各一个锚点：唯一实现族经声称展开收敛 0.7。
        for (const std::string_view caller :
             {"reinterpret_claim", "static_claim", "cstyle_claim"})
        {
            const DEdge* e =
                find_edge(edges, caller, "SwigDirector_IFace::emit");
            cg::test::check(
                r,
                e != nullptr,
                "cast claim reaches the director implementation");
            cg::test::check(
                r,
                e != nullptr && e->confidence == 0.7,
                "cast claim converges to the director implementation (0.7)");
            const auto site = site_named(store, caller, "emit");
            cg::test::check(
                r,
                site.has_value() && site->resolved,
                "cast claim site is resolved");
            cg::test::check(
                r,
                site.has_value()
                    && site->candidates.find("cast_target")
                           != std::string::npos,
                "candidate reason discloses the cast claim origin");
        }
        // 采集层：声称行独立落库（source=CastTarget，不与别名行混流）。
        cg::test::check(
            r,
            hint_has(
                store,
                static_cast<int>(cg::analysis::HintSource::CastTarget),
                "IFace"),
            "cast_target hint row records the claimed interface");
        // 槽空才填（直连 new 在场）：声称不把 1.0 直连稀释成 0.7。
        const DEdge* direct =
            find_edge(edges, "direct_new_wins", "SwigDirector_IFace::emit");
        cg::test::check(
            r,
            direct != nullptr && direct->confidence == 1.0,
            "direct new evidence is never diluted by a cast claim");
        // 槽空才填（入参扇投在场）：单候选 0.7，声称不得并出第二实现。
        const DEdge* fanin = find_edge(edges, "fanin_guard", "PortA::open");
        cg::test::check(
            r,
            fanin != nullptr && fanin->confidence == 0.7,
            "param fan-in evidence keeps its single converged target (0.7)");
        bool fanin_polluted = false;
        for (const DEdge& e : edges)
        {
            if (e.src_name == "fanin_guard" && e.dst_name == "PortB::open")
            {
                fanin_polluted = true;
            }
        }
        cg::test::check(
            r,
            !fanin_polluted,
            "cast claim never overrides param fan-in with extra candidates");
        // 多声称并集：诚实披露双候选 0.4，绝不伪装唯一。
        const DEdge* claim_a = find_edge(edges, "two_claims", "PortA::open");
        const DEdge* claim_b = find_edge(edges, "two_claims", "PortB::open");
        cg::test::check(
            r,
            claim_a != nullptr && claim_a->confidence == 0.4
                && claim_b != nullptr && claim_b->confidence == 0.4,
            "two divergent claims disclose both candidates at low (0.4)");
    }

    /** @brief 依赖接收者的成员调用不建具名 calls 边（幻觉边修正）。 */
    void dependent_member_calls(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "depcall");
        bool phantom_kept = false; // 具体接收者的同名调用不受守卫影响
        bool helper_kept = false;  // 模板类隐式 this 调用保留（守卫不误杀）
        bool run_kept = false;     // 具体接收者调模板类方法保留
        for (const cg::db::CallSiteRow& row : store.all_call_sites())
        {
            const auto        caller = cg::db::get_symbol(store, row.caller_id);
            const std::string caller_name =
                caller ? caller->qualified_name : "?";
            if (row.callee_name == "error_code")
            {
                // 同名成员在 TU 内可见（幻觉条件）：依赖接收者的模板 body
                // 不得产出具名行；唯一合法行是 main 里的具体接收者调用。
                cg::test::check(
                    r,
                    caller_name == "main",
                    "dependent-receiver error_code never leaves a named site");
            }
            if (row.callee_name == "go"
                && caller_name.find("run") != std::string::npos)
            {
                cg::test::check(
                    r,
                    false,
                    "dependent receiver t.go() leaves no call site");
            }
            if (caller_name == "main" && row.callee_name == "error_code")
            {
                phantom_kept = true;
            }
            if (row.callee_name == "helper")
            {
                helper_kept = true;
            }
            if (caller_name == "use_all" && row.callee_name == "run")
            {
                run_kept = true;
            }
        }
        cg::test::check(
            r,
            phantom_kept,
            "concrete-receiver Phantom::error_code call is kept");
        cg::test::check(
            r,
            helper_kept,
            "implicit-this helper() inside the class template is "
            "kept (guard must not overfire)");
        cg::test::check(
            r,
            run_kept,
            "concrete-receiver w.run(c) keeps its call site");
        cg::test::check(
            r,
            site_named(store, "use_all", "go").has_value(),
            "concrete-receiver c.go() keeps its call site");
    }

    /** @brief 字段流三形态：显式 this、字段=调用、obj.field 接收者。 */
    void field_flow_forms(R& r)
    {
        {
            db::GraphStore store{":memory:"};
            (void)index_fixture(store, "this_assign");
            const std::vector<DEdge> dw_edges = dispatch_edges(store);
            const DEdge* e = find_edge(dw_edges, "S::run", "Impl::f");
            cg::test::check(
                r,
                e != nullptr && e->confidence == 0.7,
                "explicit this->p = new Impl reaches run()");
        }
        {
            db::GraphStore store{":memory:"};
            (void)index_fixture(store, "field_call");
            const std::vector<DEdge> dw_edges = dispatch_edges(store);
            const DEdge* e = find_edge(dw_edges, "S::run", "Impl::f");
            cg::test::check(
                r,
                e != nullptr && e->confidence == 0.7,
                "p = make() records a return-slot field flow");
        }
        {
            db::GraphStore store{":memory:"};
            (void)index_fixture(store, "obj_field");
            const std::vector<DEdge> edges = dispatch_edges(store);
            const DEdge* run = find_edge(edges, "S::run", "Impl::f");
            const DEdge* direct = find_edge(edges, "main", "Impl::f");
            cg::test::check(
                r,
                run != nullptr && run->confidence == 0.7,
                "obj.field assignment reaches run()'s site");
            cg::test::check(
                r,
                direct != nullptr && direct->confidence == 0.7,
                "s.p->f() resolves the field slot by object record");
            const auto site = site_named(store, "main", "f");
            cg::test::check(
                r,
                site.has_value() && !site->receiver_is_this
                    && site->receiver_name == "p"
                    && !site->receiver_owner_key.empty(),
                "explicit object field receiver carries its owner record");
        }
    }

    /** @brief q = p; 参与函数内别名传播。 */
    void local_reassignment_alias(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "realias");
        const std::vector<DEdge> dw_edges = dispatch_edges(store);
        const DEdge*             e = find_edge(dw_edges, "main", "Impl::f");
        cg::test::check(r, e != nullptr, "q = p alias reaches Impl::f");
        cg::test::check(
            r,
            e != nullptr && e->confidence == 0.7,
            "local reassignment alias is medium (0.7)");
    }

    /** @brief 显式接口类型的 unique_ptr/shared_ptr 初始化保留实现证据。 */
    void interface_smart_pointers(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "smart_interface");
        const std::vector<DEdge> edges = dispatch_edges(store);
        for (const std::string_view caller :
             {"use_unique", "use_shared", "use_new"})
        {
            const DEdge* e = find_edge(edges, caller, "Impl::f");
            cg::test::check(
                r,
                e != nullptr,
                "interface smart pointer resolves to Impl::f");
            cg::test::check(
                r,
                e != nullptr && e->confidence >= 0.7,
                "smart pointer evidence is at least medium");
        }
        for (const DEdge& e : edges)
        {
            cg::test::check(
                r,
                e.dst_name != "I::f" || e.confidence == 0.0,
                "interface type is never dynamic evidence");
        }
    }

    /** @brief std::move/std::forward 实参按恒等包装传播。 */
    void identity_wrapper_arguments(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "move_arg");
        const std::vector<DEdge> edges = dispatch_edges(store);
        const DEdge* moved = find_edge(edges, "take_move", "Impl::f");
        const DEdge* forwarded = find_edge(edges, "take_forward", "Impl::f");
        cg::test::check(
            r,
            moved != nullptr && moved->confidence == 0.7,
            "std::move argument propagates the variable slot");
        cg::test::check(
            r,
            forwarded != nullptr && forwarded->confidence == 0.7,
            "std::forward argument propagates the variable slot");
        const auto site = site_named(store, "main", "take_move");
        cg::test::check(
            r,
            site.has_value()
                && site->arg_vars.find("\"p\"") != std::string::npos,
            "std::move is stripped to its first argument variable");
    }

    /** @brief 比较运算不是赋值：不得产生假的 LocalCopy 别名。 */
    void comparison_is_not_assignment(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "compare_guard");
        const std::vector<DEdge> edges = dispatch_edges(store);
        const DEdge*             impl = find_edge(edges, "main", "Impl::f");
        bool                     other = false;
        for (const DEdge& e : edges)
        {
            if (e.src_name == "main" && e.dst_name == "Other::f")
            {
                other = true;
            }
        }
        cg::test::check(
            r,
            impl != nullptr && impl->confidence >= 0.7,
            "p keeps its own dynamic type");
        cg::test::check(r, !other, "p == q comparison never aliases q into p");
    }

    /** @brief 多类型槽的 fallback 原因按来源具体化。 */
    void multiple_reason_specificity(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "reason_multi");
        const auto field = site_named(store, "S::run", "f");
        const auto ret = site_named(store, "use_return", "f");
        cg::test::check(
            r,
            field.has_value()
                && field->candidates.find("field_flow_multiple")
                       != std::string::npos,
            "field multi-write slot reports field_flow_multiple");
        cg::test::check(
            r,
            ret.has_value()
                && ret->candidates.find("return_flow_multiple")
                       != std::string::npos,
            "return multi-type slot reports return_flow_multiple");
    }

    /** @brief 虚被调用者本身未解析时用 no_callee_symbol，不与无动态证据混同。
     */
    void unresolved_virtual_callee_reason(R& r)
    {
        db::GraphStore       store{":memory:"};
        const cg::db::FileId file = store.upsert_file("e:/synthetic/ghost.cpp");
        const cg::db::SymId  caller = store.upsert_symbol(
            {.unique_key = "function||caller|e:/synthetic/ghost.cpp",
             .kind = cg::db::SymbolKind::Function,
             .name = "caller",
             .ns = "",
             .sig_hash = std::nullopt,
             .file_id = file,
             .line = 1,
             .col = 1});
        store.upsert_call_site(
            {.caller_id = caller,
             .callee_key = std::string_view{},
             .callee_name = "ghost",
             .is_virtual = true,
             .file_id = file,
             .line = 2,
             .col = 3});
        const cg::analysis::StubTypeOracle   oracle;
        const cg::analysis::PropagationState state =
            cg::analysis::run(store, oracle);
        const cg::analysis::DispatchResult dispatch =
            cg::analysis::resolve(store, state);
        bool found = false;
        for (const cg::analysis::ResolvedCallSite& site : dispatch.sites)
        {
            if (!site.callee_resolved && !site.resolved
                && site.fallback_reason == "no_callee_symbol")
            {
                found = true;
            }
        }
        cg::test::check(
            r,
            found,
            "unresolved virtual callee reports no_callee_symbol");
    }

    /**
     * @brief upsert_call_site 对 indirect 站点回查承诺的固化用例。
     *
     * @internal 回查 WHERE 含 indirect 第七条件（与唯一键七列一致）；漏绑
     *           该参数时参数零初始化为 0，indirect=1 的行（函数指针调用）
     *           回查失配返回 0——"重复 upsert 返回既有 id"的承诺对这类行
     *           被打破。本例同时覆盖首插与撞键两步：两步都必须回查到同一
     *           个 siteId。
     */
    void upsert_call_site_indirect_requery(R& r)
    {
        db::GraphStore       store{":memory:"};
        const cg::db::FileId file = store.upsert_file("e:/synthetic/fptr.cpp");
        const cg::db::SymId  caller = store.upsert_symbol(
            {.unique_key = "function||caller|e:/synthetic/fptr.cpp",
             .kind = cg::db::SymbolKind::Function,
             .name = "caller",
             .ns = "",
             .sig_hash = std::nullopt,
             .file_id = file,
             .line = 1,
             .col = 1});
        const cg::db::CallSiteWrite site{
            .caller_id = caller,
            .callee_name = "fp",
            .is_virtual = false,
            .indirect = true,
            .file_id = file,
            .line = 2,
            .col = 3};
        const std::int64_t first = store.upsert_call_site(site);
        cg::test::check(
            r,
            first > 0,
            "an inserted indirect site re-queries its own id");
        const std::int64_t again = store.upsert_call_site(site);
        cg::test::check(
            r,
            again == first,
            "a duplicate indirect upsert re-queries the same id");
    }

    // ----------------------------------- 派发词汇表 -------------------------

    /**
     * @brief 静态决议（static_unique_override）：final/具体类 + 家族唯一
     *        非纯实现给 1.0 且站点 resolved；多实现守卫必须拒绝决议。
     * @internal 验收时建议固化的用例。攻击函数不接收 &obj 实参：
     *           取址证据会把站点翻到动态路径（0.7），掩盖静态分支。
     */
    void static_unique_override_resolution(R& r)
    {
        db::GraphStore store{":memory:"};
        const auto     sum = index_fixture(store, "staticfinal");
        cg::test::check(r, sum.failed == 0, "staticfinal indexes cleanly");
        const std::vector<DEdge> edges = dispatch_edges(store);
        // 形态 1：pure 接口 + 叶类唯一覆盖 -> 1.0 决议。
        const DEdge* pure = find_edge(edges, "probe_pure_single", "LeafA2b::h");
        cg::test::check(
            r,
            pure != nullptr && pure->confidence == 1.0,
            "leaf + unique override resolves to 1.0");
        const auto pure_site = site_for(store, "probe_pure_single", "h", true);
        cg::test::check(
            r,
            pure_site.has_value() && pure_site->resolved
                && pure_site->candidates.find("static_unique_override")
                       != std::string::npos
                && pure_site->candidates.find("\"confidence\":\"high\"")
                       != std::string::npos,
            "resolved site carries reason=static_unique_override at high");
        // 形态 2：唯一非纯实现是被继承的基类方法（目标 = method 自身）。
        const DEdge* self_impl =
            find_edge(edges, "probe_self_impl", "BaseA2::g");
        cg::test::check(
            r,
            self_impl != nullptr && self_impl->confidence == 1.0,
            "inherited unique implementation resolves the method itself (1.0)");
        const auto self_site = site_for(store, "probe_self_impl", "g", true);
        cg::test::check(
            r,
            self_site.has_value() && self_site->resolved
                && self_site->candidates.find("static_unique_override")
                       != std::string::npos,
            "method-self form also reports static_unique_override");
        // 守卫（件一语义更新）：叶子记录 + 多实现家族不再一律拒绝——
        // 接收者静态类型是叶子（extends 无后代）时动态类型只能是它自身，
        // nearest-override 唯一收敛即静态可证（1.0，reason=
        // static_final_unique）。旧的"多实现守卫必须拒绝"只对非叶子接收
        // 者成立（见形态 4）。
        const DEdge* multi = find_edge(edges, "probe_final_multi", "Final3::f");
        cg::test::check(
            r,
            multi != nullptr && multi->confidence == 1.0,
            "leaf receiver with multi-impl family resolves at 1.0");
        const auto multi_site = site_for(store, "probe_final_multi", "f", true);
        cg::test::check(
            r,
            multi_site.has_value() && multi_site->resolved
                && multi_site->candidates.find("static_final_unique")
                       != std::string::npos,
            "leaf receiver carries reason=static_final_unique");
        // 形态 4（新守卫）：非叶子接收者 + 多实现家族——无任何 final
        // 证据，静态决议（旧守卫与新路径）都必须拒绝，只留 0.0 家族
        // 标记边（DTA 收窄的 0.4 展示候选不发边）。
        const DEdge* mid = find_edge(edges, "probe_mid_multi", "MidA1::f");
        cg::test::check(
            r,
            mid == nullptr || mid->confidence == 0.0,
            "non-leaf receiver with multi-impl family never gets a 1.0 edge");
        const auto mid_site = site_for(store, "probe_mid_multi", "f", true);
        cg::test::check(
            r,
            mid_site.has_value() && !mid_site->resolved,
            "non-leaf receiver stays unresolved (unique-impl guard intact)");
    }

    /**
     * @brief 方法级 final 静态直连（static_final_method）：开放类（类级
     *        证据缺失）+ 被调方法自带 final 语法位时最近覆盖唯一即直连
     *        1.0；只 override 不 final、声明/定义分离、多根不猜三守卫
     *        全部各就各位。
     *
     * @internal 验收用例。类级 all_final 与方法级接力两级
     *           证据的直连目标恒同——夹具用"开放类 + 图内后代 + 直接纯
     *           虚面"隔离出纯方法级证据面（类级语法位为 0、图内无后代
     *           近似也失效、第一优先 sealed 口径被纯虚面挡住）。攻击函
     *           数不接收 &obj 实参、用裸空指针，防取址证据把站点翻到动
     *           态路径掩盖静态分支。形态 8 的多根并集用接收者改写（增量
     *           stale-merge 形态）后重跑派发，仿 static_types_union 用例。
     */
    void static_final_method_resolution(R& r)
    {
        db::GraphStore store{":memory:"};
        const auto     sum = index_fixture(store, "staticfinal");
        cg::test::check(r, sum.failed == 0, "staticfinal indexes cleanly");
        const std::vector<DEdge> edges = dispatch_edges(store);
        // 形态 5 具名接收者：开放类 + 方法 final + 图内后代 → 直连 1.0，
        // reason 为 static_final_method。
        const DEdge* named =
            find_edge(edges, "probe_final_method_named", "OpenProbe::release");
        cg::test::check(
            r,
            named != nullptr && named->confidence == 1.0,
            "open class + final method resolves to 1.0");
        const auto named_site =
            site_for(store, "probe_final_method_named", "release", true);
        cg::test::check(
            r,
            named_site.has_value() && named_site->resolved
                && named_site->candidates.find("static_final_method")
                       != std::string::npos
                && named_site->candidates.find("\"confidence\":\"high\"")
                       != std::string::npos,
            "named receiver carries reason=static_final_method at high");
        // 形态 5 隐式 this：同判定，来源按第一优先惯例区分命名。
        const DEdge* self =
            find_edge(edges, "OpenProbe::query", "OpenProbe::add_ref");
        cg::test::check(
            r,
            self != nullptr && self->confidence == 1.0,
            "implicit-this final-method call resolves to 1.0");
        const auto self_site =
            site_for(store, "OpenProbe::query", "add_ref", true);
        cg::test::check(
            r,
            self_site.has_value() && self_site->resolved
                && self_site->candidates.find("implicit_this_final_method")
                       != std::string::npos,
            "implicit-this source is named implicit_this_final_method");
        // 形态 6 守卫：只 override 不 final——两级 final 判定都不得触发。
        const auto guard_site =
            site_for(store, "probe_final_method_guard", "release", true);
        cg::test::check(
            r,
            guard_site.has_value() && !guard_site->resolved
                && guard_site->candidates.find("static_final_method")
                       == std::string::npos
                && guard_site->candidates.find("static_final_unique")
                       == std::string::npos,
            "override-only method is never final-resolved");
        // 形态 7：声明/定义分离的 final 位随定义游标保留，直连照发。
        const DEdge* split =
            find_edge(edges, "probe_final_method_split", "SplitHost::add_ref");
        cg::test::check(
            r,
            split != nullptr && split->confidence == 1.0,
            "out-of-line final definition keeps the final bit");
        const auto split_site =
            site_for(store, "probe_final_method_split", "add_ref", true);
        cg::test::check(
            r,
            split_site.has_value() && split_site->resolved
                && split_site->candidates.find("static_final_method")
                       != std::string::npos,
            "split declaration/definition resolves via static_final_method");
        // 形态 8：双根各自最近覆盖不同 final 方法 → 并集两成员不猜（接
        // 收者静态面改写为双根并集——union 接收者/多路径初始化形态，
        // 重跑派发断言）。
        const cg::db::SymId ra = symbol_id(store, "RootAProbe");
        const cg::db::SymId rb = symbol_id(store, "RootBProbe");
        auto union_row = site_for(store, "probe_final_method_union", "m", true);
        const auto ra_row = cg::db::get_symbol(store, ra);
        const auto rb_row = cg::db::get_symbol(store, rb);
        cg::test::check(
            r,
            union_row.has_value() && ra_row.has_value() && rb_row.has_value(),
            "form-8 roots and site present");
        if (union_row.has_value() && ra_row.has_value() && rb_row.has_value())
        {
            union_row->receiver_static = cg::analysis::json_string_array(
                std::vector<std::string>{
                    ra_row->unique_key,
                    rb_row->unique_key});
            store.exec(
                std::format(
                    "UPDATE call_sites SET receiver_static='{}' "
                    "WHERE site_id={}",
                    union_row->receiver_static,
                    union_row->id));
            const cg::analysis::StubTypeOracle   oracle;
            const cg::analysis::PropagationState state =
                cg::analysis::run(store, oracle);
            const cg::analysis::DispatchResult dispatch =
                cg::analysis::resolve(store, state);
            const cg::analysis::ResolvedCallSite* union_site =
                resolved_site_of(dispatch, union_row->id);
            cg::test::check(
                r,
                union_site != nullptr,
                "re-run resolves the rewritten union site");
            bool has_ra = false;
            bool has_rb = false;
            bool any_final_reason = false;
            if (union_site != nullptr)
            {
                for (const cg::analysis::DispatchCandidate& c :
                     union_site->candidates)
                {
                    if (c.target_key.find("|RootAProbe|m|")
                        != std::string::npos)
                    {
                        has_ra = true;
                    }
                    if (c.target_key.find("|RootBProbe|m|")
                        != std::string::npos)
                    {
                        has_rb = true;
                    }
                    any_final_reason =
                        any_final_reason
                        || c.reason.find("final") != std::string::npos;
                }
            }
            cg::test::check(
                r,
                union_site != nullptr && !union_site->resolved
                    && !any_final_reason,
                "two diverging final methods never guess one target");
            cg::test::check(
                r,
                has_ra && has_rb,
                "union keeps both final members as display-only");
        }
    }

    /**
     * @brief DTA 静态收窄（static_narrowed）：接口静态类型不决议，候选 =
     *        家族∩子树、置信 0.4 只进 call_sites 不发边；子树外实现与
     *        method 自身都被排除。
     */
    void static_narrowed_candidates(R& r)
    {
        db::GraphStore store{":memory:"};
        const auto     sum = index_fixture(store, "staticnarrow");
        cg::test::check(r, sum.failed == 0, "staticnarrow indexes cleanly");
        const std::vector<DEdge> edges = dispatch_edges(store);
        const auto iface = site_for(store, "probe_iface", "f", true);
        cg::test::check(
            r,
            iface.has_value() && !iface->resolved
                && iface->fallback_reason
                       == "no_dynamic_type_evidence;static_narrowed",
            "interface static type reports static_narrowed (exact reason)");
        cg::test::check(
            r,
            iface.has_value()
                && iface->candidates.find("|MidB|f|") != std::string::npos
                && iface->candidates.find("|XB|f|") != std::string::npos
                && iface->candidates.find("|XJ|f|") == std::string::npos,
            "candidates = family cap subtree (sibling implementation stays out)");
        cg::test::check(
            r,
            iface.has_value()
                && iface->candidates.find("\"confidence\":\"low\"")
                       != std::string::npos,
            "narrowed candidates are display-only low (0.4)");
        // 0.4 候选不进 edges：站点只保留一条 0.0 家族标记边。
        const DEdge* marker = find_edge(edges, "probe_iface", "IB::f");
        cg::test::check(
            r,
            marker != nullptr && marker->confidence == 0.0
                && (marker->attrs & cg::db::edge_attrs::dispatch_fallback) != 0,
            "narrowing keeps the single 0.0 family marker edge");
        for (const DEdge& e : edges)
        {
            cg::test::check(
                r,
                !(e.src_name == "probe_iface" && e.confidence > 0.0),
                "0.4 narrowed candidates never become dispatch edges");
        }
        // 中间类静态类型：method 自身（MidB::f）被排除，候选恰 XB::f。
        const auto mid = site_for(store, "probe_mid", "f", true);
        cg::test::check(
            r,
            mid.has_value()
                && mid->candidates.find("|XB|f|") != std::string::npos
                && mid->candidates.find("|MidB|f|") == std::string::npos
                && mid->fallback_reason
                       == "no_dynamic_type_evidence;static_narrowed",
            "mid-type narrowing excludes the method itself");
        // 兄弟接口对照：JB 子树内只有 XJ::f，MidB/XB 不混入。
        const auto sibling = site_for(store, "probe_sibling", "f", true);
        cg::test::check(
            r,
            sibling.has_value()
                && sibling->candidates.find("|XJ|f|") != std::string::npos
                && sibling->candidates.find("|MidB|f|") == std::string::npos,
            "sibling subtree keeps only its own implementation");
    }

    /**
     * @brief 多静态类型并集：dispatch 必须对全部静态根取子树并集，
     *        不能只看 front()（评审修正的回归钉）。
     *
     * @internal 把 probe_union 站点的 receiver_static（装载判证列）改写
     *           成两个叶类——union 接收者/多路径初始化的静态面形态，直接
     *           固化该输入形态后重跑 run()+resolve() 检查 DispatchResult。
     */
    void static_types_union(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "staticunion");
        const cg::db::SymId l1 = symbol_id(store, "L1");
        const cg::db::SymId l2 = symbol_id(store, "L2");
        cg::test::check(r, l1 != 0 && l2 != 0, "staticunion leaves present");
        auto row = site_for(store, "probe_union", "f", true);
        cg::test::check(r, row.has_value(), "probe_union site present");
        const auto l1_row = cg::db::get_symbol(store, l1);
        const auto l2_row = cg::db::get_symbol(store, l2);
        cg::test::check(
            r,
            l1_row.has_value() && l2_row.has_value(),
            "both leaf record keys resolve");
        if (!row.has_value() || !l1_row.has_value() || !l2_row.has_value())
        {
            return;
        }
        row->receiver_static = cg::analysis::json_string_array(
            std::vector<std::string>{l1_row->unique_key, l2_row->unique_key});
        store.exec(
            std::format(
                "UPDATE call_sites SET receiver_static='{}' "
                "WHERE site_id={}",
                row->receiver_static,
                row->id));
        const cg::analysis::StubTypeOracle   oracle;
        const cg::analysis::PropagationState state =
            cg::analysis::run(store, oracle);
        const cg::analysis::DispatchResult dispatch =
            cg::analysis::resolve(store, state);
        const cg::analysis::ResolvedCallSite* site =
            resolved_site_of(dispatch, row->id);
        cg::test::check(
            r,
            site != nullptr,
            "re-run resolves the rewritten site");
        bool has_l1 = false;
        bool has_l2 = false;
        bool all_low = true;
        if (site != nullptr)
        {
            for (const cg::analysis::DispatchCandidate& c : site->candidates)
            {
                if (c.target_key.find("|L1|f|") != std::string::npos)
                {
                    has_l1 = true;
                }
                if (c.target_key.find("|L2|f|") != std::string::npos)
                {
                    has_l2 = true;
                }
                all_low =
                    all_low && c.confidence == cg::analysis::Confidence::Low;
            }
        }
        cg::test::check(
            r,
            has_l1 && has_l2,
            "multi static types union covers BOTH subtrees");
        cg::test::check(r, all_low, "union candidates stay display-only low");
        cg::test::check(
            r,
            site != nullptr
                && site->fallback_reason
                       == "no_dynamic_type_evidence;static_narrowed",
            "union narrowing reports static_narrowed");
    }

    /** @brief 子树溢出守卫：>256 节点的静态子树回退全家族并显式标
     *         subtree_overflow（附 candidates_truncated），绝不静默丢目标。 */
    void subtree_overflow_fallback(R& r)
    {
        db::GraphStore store{":memory:"};
        const auto     sum = index_fixture(store, "subtreeof");
        cg::test::check(r, sum.failed == 0, "subtreeof indexes cleanly");
        const std::vector<DEdge> edges = dispatch_edges(store);
        const auto site = site_for(store, "probe_overflow", "f", true);
        cg::test::check(
            r,
            site.has_value()
                && site->fallback_reason
                       == "no_dynamic_type_evidence;subtree_overflow;"
                          "candidates_truncated",
            "oversized subtree is explicit in fallback_reason");
        cg::test::check(
            r,
            site.has_value() && !site->resolved,
            "overflow site stays unresolved");
        std::size_t candidate_count = 0;
        if (site.has_value())
        {
            const std::string& text = site->candidates;
            for (std::size_t pos = 0;
                 (pos = text.find("\"target\"", pos)) != std::string::npos;
                 pos += 8)
            {
                ++candidate_count;
            }
        }
        cg::test::check(
            r,
            candidate_count == 64,
            "overflow falls back to the capped whole family (64)");
        cg::test::check(
            r,
            edges.size() == 1 && edges.front().confidence == 0.0
                && (edges.front().attrs & cg::db::edge_attrs::dispatch_fallback)
                       != 0,
            "overflow keeps exactly one 0.0 family marker edge");
    }

    /**
     * @brief nearest 收敛不降级（_nearest_converged）：单动态类型保持
     *        >=0.7 且 reason 带后缀；两类型同收敛 0.4 升 0.7（基底保留）；
     *        分歧对照保持 0.4 且绝不声称收敛。
     */
    void nearest_converged_upgrade(R& r)
    {
        db::GraphStore store{":memory:"};
        const auto     sum = index_fixture(store, "converge");
        cg::test::check(r, sum.failed == 0, "converge indexes cleanly");
        const std::vector<DEdge> edges = dispatch_edges(store);
        const DEdge* single = find_edge(edges, "probe_single", "NB::w");
        cg::test::check(
            r,
            single != nullptr && single->confidence >= 0.7,
            "single dynamic type keeps >= 0.7 through convergence");
        const auto single_site = site_for(store, "probe_single", "w", true);
        cg::test::check(
            r,
            single_site.has_value()
                && single_site->candidates.find("direct_new_nearest_converged")
                       != std::string::npos,
            "converged candidate reason carries the _nearest_converged suffix");
        const DEdge* conv = find_edge(edges, "probe_converge", "NB::w");
        cg::test::check(
            r,
            conv != nullptr && conv->confidence == 0.7,
            "converging multi-type site upgrades 0.4 -> 0.7");
        const auto conv_site = site_for(store, "probe_converge", "w", true);
        cg::test::check(
            r,
            conv_site.has_value()
                && conv_site->candidates.find(
                       "conditional_merge_nearest_converged")
                       != std::string::npos,
            "upgraded reason keeps its base (conditional_merge) plus suffix");
        const DEdge* d1 = find_edge(edges, "probe_diverge", "S1::v");
        const DEdge* d2 = find_edge(edges, "probe_diverge", "S2::v");
        cg::test::check(
            r,
            d1 != nullptr && d2 != nullptr && d1->confidence == 0.4
                && d2->confidence == 0.4,
            "diverging overrides stay 0.4");
        const auto div_site = site_for(store, "probe_diverge", "v", true);
        cg::test::check(
            r,
            div_site.has_value()
                && div_site->candidates.find("_nearest_converged")
                       == std::string::npos,
            "diverging site never claims convergence");
    }

    /**
     * @brief 槽类型集截断回归：40 个动态类型经全局实参流进接收者形参槽，
     *        被 MAX_TYPES=32
     *        截断后边恰 32 条、resolved 站点的 fallback_reason 如实追加
     *        slot_type_truncated 且无前导分号。
     */
    void slot_type_truncated_regression(R& r)
    {
        db::GraphStore store{":memory:"};
        const auto     sum = index_fixture(store, "truncated");
        cg::test::check(r, sum.failed == 0, "truncated indexes cleanly");
        const std::vector<DEdge> edges = dispatch_edges(store);
        cg::test::check(
            r,
            edges.size() == 32,
            "the receiver slot keeps exactly 32 types");
        cg::test::check(
            r,
            find_edge(edges, "run", "D00::step") != nullptr
                && find_edge(edges, "run", "D31::step") != nullptr
                && find_edge(edges, "run", "D32::step") == nullptr
                && find_edge(edges, "run", "D39::step") == nullptr,
            "truncation keeps the first 32 sorted types (D00..D31)");
        const auto site = site_for(store, "run", "step", true);
        cg::test::check(
            r,
            site.has_value() && site->resolved
                && site->fallback_reason == "slot_type_truncated",
            "resolved site appends slot_type_truncated without a stray ';'");
    }

    // --------------------------------- 出参包装判据 / 取址方法判据
    // ------------

    // 结构性判据（collect_detail::is_outparam_wrapper_class /
    // is_addressof_method）尚未接入 collect 主路径；这些测试
    // 直接在夹具光标上评测它们以钉死其正确性。

    namespace criteria_detail
    {

        /** @brief TU 内全部同名 ClassTemplate（含前向声明与定义、含 std）。 */
        [[nodiscard]]
        auto class_templates_named(
            const cg::clang::Tu& tu,
            std::string_view     name) -> std::vector<CXCursor>
        {
            std::vector<CXCursor>                out;
            std::function<void(const CXCursor&)> walk = [&](const CXCursor& c)
            {
                const CXCursorKind k = cg::clang::kind(c);
                if (k == CXCursor_ClassTemplate
                    && cg::clang::spelling(c) == name)
                {
                    out.push_back(c);
                }
                if (k == CXCursor_Namespace || k == CXCursor_ClassTemplate
                    || k == CXCursor_StructDecl || k == CXCursor_ClassDecl
                    || k == CXCursor_LinkageSpec)
                {
                    cg::clang::children(
                        c,
                        [&](const CXCursor& ch)
                        {
                            walk(ch);
                            return true;
                        });
                }
            };
            cg::clang::children(
                tu.cursor(),
                [&](const CXCursor& c)
                {
                    walk(c);
                    return true;
                });
            return out;
        }

        /** @brief TU 内全部同名非模板记录（StructDecl/ClassDecl）。 */
        [[nodiscard]]
        auto records_named(const cg::clang::Tu& tu, std::string_view name)
            -> std::vector<CXCursor>
        {
            std::vector<CXCursor> out;
            cg::clang::children(
                tu.cursor(),
                [&](const CXCursor& c)
                {
                    if ((cg::clang::kind(c) == CXCursor_StructDecl
                         || cg::clang::kind(c) == CXCursor_ClassDecl)
                        && cg::clang::spelling(c) == name)
                    {
                        out.push_back(c);
                    }
                    return true;
                });
            return out;
        }

        /** @brief 记录/类模板直属成员里第一个同名方法/构造（未找到为空游标）。
         */
        [[nodiscard]]
        auto member_of(const CXCursor& cls, std::string_view name) -> CXCursor
        {
            CXCursor found{};
            cg::clang::children(
                cls,
                [&](const CXCursor& c)
                {
                    const CXCursorKind k = cg::clang::kind(c);
                    if ((k == CXCursor_CXXMethod
                         || k == CXCursor_FunctionTemplate
                         || k == CXCursor_Constructor)
                        && cg::clang::spelling(c) == name)
                    {
                        found = c;
                    }
                    return false; // 只扫直属成员，不下钻方法体
                });
            return found;
        }

    } // namespace criteria_detail

    /** 断言名字恰有一个类模板并取它（空结果给空游标）。 */
    [[nodiscard]]
    auto sole_class_template(
        R&                   r,
        const cg::clang::Tu& tu,
        std::string_view     name) -> CXCursor
    {
        const std::vector<CXCursor> found =
            criteria_detail::class_templates_named(tu, name);
        cg::test::check(
            r,
            found.size() == 1,
            std::string{name} + " has exactly one template");
        return found.empty() ? CXCursor{} : found.front();
    }

    /** @brief 出参包装判据：正例命中带槽位映射，对抗形态与 libc++ 全拒。 */
    void outparam_wrapper_criterion(R& r)
    {
        const cg::clang::Index    index;
        const cg::clang::ParsedTu parsed = cg::clang::parse(
            index,
            fixture("heur/heur.cpp"),
            cg::clang::fallback_argv());
        cg::test::check(
            r,
            parsed.tu.valid() && parsed.errors.empty(),
            "heuristics fixture parses clean");
        using cg::analysis::collect_detail::Walker;

        const auto hit = Walker::is_outparam_wrapper_class(
            sole_class_template(r, parsed.tu, "HeurOutParam"));
        cg::test::check(
            r,
            hit.has_value(),
            "AcmeOutPtr-shaped wrapper hits the structural criterion");
        if (hit)
        {
            cg::test::check(
                r,
                hit->template_index == 0 && hit->ctor_param_pos == 0
                    && hit->field == "pp_out_" && hit->writeback == "Set",
                "hit reports the slot mapping (index/pos/field/method)");
        }
        const auto writer = Walker::is_outparam_wrapper_class(
            sole_class_template(r, parsed.tu, "HeurSlotWriter"));
        cg::test::check(
            r,
            writer.has_value() && writer->field == "slot_"
                && writer->writeback == "Assign",
            "minimal slot writer hits with field and write-back");

        // 对抗形态：构造绑定、字段与回写各守卫逐一拦截，binds>1 整体
        // no-op，全部宁漏勿误。
        for (const char* miss :
             {"HeurNoField",
              "HeurStaticSet",
              "HeurPtrHolder",
              "HeurMatrix",
              "HeurListPush",
              "HeurMemberTmplCtor",
              "HeurIndexedSlot",
              "HeurBindMethod",
              "HeurCompareNotAssign",
              "HeurTwoBind",
              "HeurSwapFields"})
        {
            const std::vector<CXCursor> found =
                criteria_detail::class_templates_named(parsed.tu, miss);
            cg::test::check(
                r,
                !found.empty(),
                std::string{miss} + " template is present");
            for (const CXCursor& c : found)
            {
                cg::test::check(
                    r,
                    !Walker::is_outparam_wrapper_class(c).has_value(),
                    std::string{miss}
                        + " is rejected (prefer miss over false hit)");
            }
        }
        // libc++ 智能指针不命中（判据零名字参与，靠结构排除）。
        for (const char* smart : {"unique_ptr", "shared_ptr", "weak_ptr"})
        {
            const std::vector<CXCursor> found =
                criteria_detail::class_templates_named(parsed.tu, smart);
            cg::test::check(
                r,
                !found.empty(),
                std::string{"std::"} + smart + " template is visible");
            for (const CXCursor& c : found)
            {
                cg::test::check(
                    r,
                    !Walker::is_outparam_wrapper_class(c).has_value(),
                    std::string{"std::"} + smart + " never hits the criterion");
            }
        }
    }

    /** 取址方法判据的单点判定（类模板名 + 方法名）。 */
    [[nodiscard]]
    auto addressof_verdict(
        R&                   r,
        const cg::clang::Tu& tu,
        std::string_view     cls,
        std::string_view     method)
    {
        return cg::analysis::collect_detail::Walker::is_addressof_method(
            criteria_detail::member_of(
                sole_class_template(r, tu, cls),
                method));
    }

    /** 断言取址方法判据落在 tie 档。 */
    void expect_addressof_tie(
        R&                   r,
        const cg::clang::Tu& tu,
        const char*          cls,
        const char*          m)
    {
        const auto v = addressof_verdict(r, tu, cls, m);
        cg::test::check(
            r,
            v.has_value()
                && v->chain
                       == cg::analysis::collect_detail::AddressofChain::Tie,
            std::string{cls} + "::" + m
                + " passes C1-C4 and ties on the arrow slot");
    }

    /** 断言取址方法判据落在拒档。 */
    void expect_addressof_reject(
        R&                   r,
        const cg::clang::Tu& tu,
        const char*          cls,
        const char*          m)
    {
        const auto v = addressof_verdict(r, tu, cls, m);
        cg::test::check(
            r,
            v.has_value()
                && v->chain
                       == cg::analysis::collect_detail::AddressofChain::Reject,
            std::string{cls} + "::" + m
                + " is rejected by the member-chain compare");
    }

    /** 断言取址方法判据落在存疑降级档。 */
    void expect_addressof_degrade(
        R&                   r,
        const cg::clang::Tu& tu,
        const char*          cls,
        const char*          m)
    {
        const auto v = addressof_verdict(r, tu, cls, m);
        cg::test::check(
            r,
            v.has_value()
                && v->chain
                       == cg::analysis::collect_detail::AddressofChain::
                           Uncertain,
            std::string{cls} + "::" + m
                + " degrades to uncertain (never a tie)");
    }

    /** 断言取址方法判据四条件不合取（无判定）。 */
    void expect_addressof_inactive(
        R&                   r,
        const cg::clang::Tu& tu,
        const char*          cls,
        const char*          m)
    {
        const auto v = addressof_verdict(r, tu, cls, m);
        cg::test::check(
            r,
            !v.has_value(),
            std::string{cls} + "::" + m + " fails C1-C4");
    }

    /** @brief 取址方法判据：四条件合取 + 成员链比对三态。 */
    void addressof_method_criterion(R& r)
    {
        const cg::clang::Index    index;
        const cg::clang::ParsedTu parsed = cg::clang::parse(
            index,
            fixture("heur/heur.cpp"),
            cg::clang::fallback_argv());
        cg::test::check(
            r,
            parsed.tu.valid() && parsed.errors.empty(),
            "heuristics fixture parses clean");

        // 真取址形态（SamplePtr::Put）：同槽 tie，typedef 返回同槽也 tie。
        expect_addressof_tie(r, parsed.tu, "SlotPtr", "put");
        expect_addressof_tie(r, parsed.tu, "Cache", "slot");
        expect_addressof_tie(r, parsed.tu, "Cache", "alias_slot");
        // 成员链比对拒：指向别处的可解析异槽。
        // 内部数组 spare_ 对箭头槽 cur_
        expect_addressof_reject(r, parsed.tu, "Cache", "spare");
        // 同声明异实例：链基段 a_ 对 b_
        expect_addressof_reject(r, parsed.tu, "TwoSlot", "put");
        // 静态成员槽 &g_（VarDecl 对 FieldDecl）
        expect_addressof_reject(r, parsed.tu, "StaticSlot", "put");
        // 成员链比对降级：解析失败（漏收方向，安全）。
        // 伪 tie 守卫：两侧 InvalidFile 不判 tie
        expect_addressof_degrade(r, parsed.tu, "SameChain", "put");
        // 经指针间接（s_->cur_ 的隐式解引用）
        expect_addressof_degrade(r, parsed.tu, "PtrIndirect", "put");
        // 数组下标槽
        expect_addressof_degrade(r, parsed.tu, "ArrSlot", "put");
        // 无体
        expect_addressof_degrade(r, parsed.tu, "NoBody", "put");
        // 多 return 无单一链
        expect_addressof_degrade(r, parsed.tu, "MultiRet", "put");
        // 转发调用（b_.grab()）
        expect_addressof_degrade(r, parsed.tu, "ForwardPut", "put");
        // 四条件各拒收面。
        // 成员模板重编号撞拼写
        expect_addressof_inactive(r, parsed.tu, "Q", "probe_out");
        // const 箭头拼写不等
        expect_addressof_inactive(r, parsed.tu, "ConstArrow", "put");
        // void** inner 非 TP
        expect_addressof_inactive(r, parsed.tu, "VoidPut", "put_void");
        // 单指针返回（Get 形态）
        expect_addressof_inactive(r, parsed.tu, "HeurOutParam", "Put");
        // 非模板指针式类（无 type-parameter 标记）。
        const std::vector<CXCursor> conc =
            criteria_detail::records_named(parsed.tu, "ConcPtr");
        cg::test::check(r, conc.size() == 1, "ConcPtr record is present");
        for (const CXCursor& c : conc)
        {
            cg::test::check(
                r,
                !cg::analysis::collect_detail::Walker::is_addressof_method(
                     criteria_detail::member_of(c, "put"))
                     .has_value(),
                "non-template pointer-style class fails C2");
        }
        // libc++ 智能指针的 operator->
        // 不是取址方法（单指针结果，双层指针条件挡）。
        bool saw_smart_arrow = false;
        for (const char* smart : {"unique_ptr", "shared_ptr", "weak_ptr"})
        {
            for (const CXCursor& c :
                 criteria_detail::class_templates_named(parsed.tu, smart))
            {
                const CXCursor arrow =
                    criteria_detail::member_of(c, "operator->");
                if (cg::clang::is_null(arrow))
                {
                    continue;
                }
                saw_smart_arrow = true;
                cg::test::check(
                    r,
                    !cg::analysis::collect_detail::Walker::is_addressof_method(
                         arrow)
                         .has_value(),
                    std::string{"std::"} + smart
                        + "::operator-> is not an address-of method");
            }
        }
        cg::test::check(
            r,
            saw_smart_arrow,
            "at least one std smart-pointer operator-> was inspected");
    }

    // ------------------------------------------------------------ demo 演示
    // -----

    void demo_single_implementation(R& r)
    {
        db::GraphStore store{":memory:"};
        const auto     sum = index_fixture(store, "demo1");
        cg::test::check(r, sum.failed == 0, "demo1 indexes cleanly");
        const std::vector<DEdge> edges = dispatch_edges(store);
        cg::test::check(
            r,
            edges.size() == 1,
            "demo1 has exactly one dispatch edge");
        const DEdge* e = find_edge(edges, "main", "Impl::f");
        cg::test::check(
            r,
            e != nullptr && e->confidence == 1.0,
            "demo1 resolves I* p = new Impl to Impl::f (1.0)");
        // CALLS 语义保持原样：main -> I::f 这条边仍然存在。
        bool calls_base = false;
        for (const cg::db::EdgeRow& edge : cg::db::all_edges(store))
        {
            if (edge.type != cg::db::EdgeType::Calls)
            {
                continue;
            }
            const auto src = cg::db::get_symbol(store, edge.src);
            const auto dst = cg::db::get_symbol(store, edge.dst);
            if (src && dst && src->qualified_name == "main"
                && dst->qualified_name == "I::f")
            {
                calls_base = true;
            }
        }
        cg::test::check(
            r,
            calls_base,
            "CALLS main -> I::f is unchanged by dispatch");
    }

    void demo_cross_tu_setter(R& r)
    {
        db::GraphStore store{":memory:"};
        const auto     sum = index_fixture(store, "demo2");
        cg::test::check(r, sum.failed == 0, "demo2 indexes cleanly");
        const std::vector<DEdge> dw_edges = dispatch_edges(store);
        const DEdge*             e = find_edge(dw_edges, "set", "Impl::f");
        cg::test::check(
            r,
            e != nullptr,
            "cross-TU setter resolves p->f to Impl::f");
        cg::test::check(
            r,
            e != nullptr && e->confidence == 0.7,
            "cross-TU setter is medium (0.7)");
    }

    void demo_two_implementations(R& r)
    {
        db::GraphStore store{":memory:"};
        const auto     sum = index_fixture(store, "demo3");
        cg::test::check(r, sum.failed == 0, "demo3 indexes cleanly");
        const std::vector<DEdge> edges = dispatch_edges(store);
        const DEdge*             a = find_edge(edges, "use", "D1::f");
        const DEdge*             b = find_edge(edges, "use", "D2::f");
        cg::test::check(
            r,
            a != nullptr && b != nullptr,
            "two reachable implementations yield two edges");
        cg::test::check(
            r,
            a != nullptr && b != nullptr && a->confidence == 0.4
                && b->confidence == 0.4,
            "dual implementation candidates are low (0.4)");
        cg::test::check(
            r,
            a != nullptr && b != nullptr && a->line == b->line,
            "both edges share the call site line");
        // 按 caller+callee 定位 use 体内唯一的 b->f() 调用点，行号实参
        // 会随夹具增删漂移，这里不与绝对行号耦合。
        const auto site = site_named(store, "use", "f");
        cg::test::check(
            r,
            site.has_value() && site->resolved
                && site->candidates.find("|D1|f|") != std::string::npos
                && site->candidates.find("|D2|f|") != std::string::npos,
            "the site reports both candidates (no single-target lie)");
    }

    // --------------------------------------------- 地址取用证据 --------------

    /**
     * @brief 取址证据回归钉：&Class::method / &free_fn 落 #addr 行，消费侧
     *        address_taken_hints 按 unique_key 精确文本命中。
     *
     * 契约：source = 6（HintSource::AddressOfObject 的
     * 整数值）、related_key = 被取址符号的 unique_key 文本、var_name =
     * "#addr" 保留槽名（propagate 按槽名跳过）；&obj 对象取址行
     * related_key 恒空，天然不与 #addr 行混淆。
     */
    /** 库内限定名的首匹配 unique_key（无匹配给空）。 */
    [[nodiscard]]
    auto unique_key_of(cg::db::GraphStore& store, std::string_view qualified)
        -> std::string
    {
        const auto found = cg::db::find_symbols(store, qualified, {});
        return found.matches.empty() ? std::string{}
                                     : found.matches.front().unique_key;
    }

    void addr_taken_evidence(R& r)
    {
        db::GraphStore store{":memory:"};
        (void)index_fixture(store, "addr_taken");

        const std::string method_key =
            unique_key_of(store, "Handler::on_event");
        const std::string fn_key = unique_key_of(store, "free_step");
        cg::test::check(
            r,
            !method_key.empty(),
            "fixture yields the Handler::on_event symbol");
        cg::test::check(
            r,
            !fn_key.empty(),
            "fixture yields the free_step symbol");

        // 生产侧：#addr 行恰两行（方法取址 + 自由函数取址），related_key
        // 逐字等于符号表 unique_key；&obj 形态绝不产生 #addr 行。
        const cg::db::SymId owner = symbol_id(store, "register_all");
        std::size_t         slot_rows = 0;
        bool                method_row = false;
        bool                fn_row = false;
        bool                obj_row_empty_key = false;
        for (const cg::db::TypeHintRow& row : store.all_type_hints())
        {
            if (row.source
                != static_cast<int>(cg::analysis::HintSource::AddressOfObject))
            {
                continue;
            }
            if (row.var_name == "#addr")
            {
                ++slot_rows;
                if (row.related_key == method_key)
                {
                    method_row = row.owner_id == owner;
                }
                if (row.related_key == fn_key)
                {
                    fn_row = row.owner_id == owner;
                }
            }
            else if (row.related_key.empty())
            {
                obj_row_empty_key = true; // &h / &ph 对象取址行（老形态）
            }
        }
        cg::test::check(
            r,
            slot_rows == 2,
            "exactly two #addr rows (method + free function)");
        cg::test::check(
            r,
            method_row,
            "&Handler::on_event pins the method's unique_key text "
            "with the taking function as owner");
        cg::test::check(
            r,
            fn_row,
            "&free_step pins the function's unique_key text");
        cg::test::check(
            r,
            obj_row_empty_key,
            "&obj rows keep an empty related_key (never #addr)");

        // 消费侧：db::address_taken_hints 按 unique_key 精确文本命中 #addr 行。
        const std::vector<std::string_view> keys{method_key};
        const auto consumed = cg::db::address_taken_hints(store, keys);
        bool       consumed_method = false;
        for (const cg::db::TypeHintRow& row : consumed)
        {
            consumed_method =
                consumed_method
                || (row.var_name == "#addr" && row.related_key == method_key);
        }
        cg::test::check(
            r,
            consumed_method,
            "address_taken_hints returns the #addr row by "
            "unique_key");
    }

    // ------------------------------------------------------- 确定性
    // -----------

    [[nodiscard]]
    auto analysis_dump(cg::db::GraphStore& store) -> std::string
    {
        std::string out;
        for (const std::string& row : cg::db::dump_edges(store))
        {
            out += row;
            out += '\n';
        }
        for (const cg::db::TypeHintRow& h : store.all_type_hints())
        {
            out += std::format(
                "hint|{}|{}|{}|{}|{}|{}|{}\n",
                h.id,
                h.owner_id,
                h.var_name,
                h.line,
                h.col,
                h.source,
                store.type_set_text(h.type_ids));
        }
        for (const cg::db::CallSiteRow& s : store.all_call_sites())
        {
            out += std::format(
                "site|{}|{}|{}|{}|{}|{}|{}|{}\n",
                s.id,
                s.caller_id,
                s.line,
                s.col,
                s.is_virtual,
                s.resolved,
                s.confidence,
                s.candidates);
        }
        return out;
    }

    void fixed_point_determinism(R& r)
    {
        db::GraphStore a{":memory:"};
        db::GraphStore b{":memory:"};
        (void)index_fixture(a, "demo2");
        (void)index_fixture(b, "demo2");
        cg::test::check(
            r,
            analysis_dump(a) == analysis_dump(b),
            "two fresh runs are byte-identical (hints/sites/edges)");
    }

    // ------------------------------------------------- RTA + elem ------------

    /** @brief 接口名 -> 其 "`#external`" 行（无行为 nullopt）。 */
    [[nodiscard]]
    auto external_row_of(cg::db::GraphStore& store, std::string_view iface)
        -> std::optional<cg::db::TypeHintRow>
    {
        for (const cg::db::TypeHintRow& row : store.all_type_hints())
        {
            if (row.source
                    != static_cast<int>(cg::analysis::HintSource::External)
                || row.var_name != "#external")
            {
                continue;
            }
            const auto sym = cg::db::get_symbol(store, row.owner_id);
            if (sym && sym->name == iface)
            {
                return row;
            }
        }
        return std::nullopt;
    }

    /**
     * @brief 外部边界 RTA（root set 线）：四类边界的 `#external` 行与 R(I)
     *        内容、候选排序/收缩 + external_rta_narrowed 标注、hit==1 只展示
     *        不发边、hit==0 索引外标注保全家族、非边界接口零污染
     *        （可达性绝不抬升站点置信——全库零推断边）。
     */
    /** 接口的 #external 行失败原因（无行给空）。 */
    [[nodiscard]]
    auto external_reason_of(cg::db::GraphStore& store, std::string_view iface)
        -> std::string
    {
        const auto row = external_row_of(store, iface);
        return row.has_value() ? row->fallback_reason : std::string{};
    }

    void external_rta_boundaries(R& r)
    {
        db::GraphStore store{":memory:"};
        const auto     sum = index_fixture(store, "externalrta");
        cg::test::check(r, sum.failed == 0, "externalrta indexes cleanly");
        cg::test::check(
            r,
            sum.external_rta_hints == 3,
            "external scan writes exactly three #external rows");

        cg::test::check(
            r,
            external_reason_of(store, "IExt") == "dlopen_boundary",
            "loader-chain interface marked dlopen_boundary");
        cg::test::check(
            r,
            external_reason_of(store, "IPlain") == "director",
            "director interface without instantiations still marked");
        cg::test::check(
            r,
            external_reason_of(store, "IDir") == "director",
            "SwigDirector_* base interface marked director");
        cg::test::check(
            r,
            external_reason_of(store, "IReg").empty(),
            "register* heuristic removed: no boundary row");
        cg::test::check(
            r,
            external_reason_of(store, "INoSig").empty(),
            "unsigned loader cast emits no row (chain broken)");
        cg::test::check(
            r,
            external_reason_of(store, "INeg").empty(),
            "non-boundary interface gets no #external row");

        const auto anchored = external_row_of(store, "IExt");
        cg::test::check(
            r,
            anchored.has_value()
                && (anchored->related_var.starts_with("dlopen@main.cpp:")
                    || anchored->related_var.starts_with(
                        "GetProcAddress@main.cpp:")),
            "dlopen row carries the loader call-site anchor");

        // R(I) = 后代闭包 ∩ I_all：命中实例化的实现、排除未实例化实现。
        const auto reach = external_row_of(store, "IExt");
        cg::test::check(
            r,
            reach.has_value()
                && store.type_set_text(reach->type_ids).find("|ExtImpl|")
                       != std::string::npos
                && store.type_set_text(reach->type_ids).find("|ExtOther|")
                       == std::string::npos,
            "R(I) keeps the instantiated implementation and drops the rest");
        const auto plain = external_row_of(store, "IPlain");
        cg::test::check(
            r,
            plain.has_value() && plain->type_ids.empty(),
            "no library instantiation yields an empty reach set");

        // hit==1：候选收缩到唯一命中 + external_rta_narrowed 标注，
        // 仍不 resolved、绝无推断边（0.0 家族标记边保留）。
        const auto site = site_for(store, "probe_export", "use", true);
        cg::test::check(
            r,
            site.has_value() && !site->resolved
                && site->fallback_reason
                       == "no_dynamic_type_evidence;static_narrowed;external_rta_narrowed",
            "hit==1 site carries the exact narrowed reason chain");
        cg::test::check(
            r,
            site.has_value()
                && site->candidates.find("|ExtImpl|use|") != std::string::npos
                && site->candidates.find("|ExtOther|use|") == std::string::npos
                && site->candidates.find("\"confidence\":\"low\"")
                       != std::string::npos,
            "hit==1 candidates collapse to the single reachable implementation");
        const std::vector<DEdge> edges = dispatch_edges(store);
        const DEdge* marker = find_edge(edges, "probe_export", "IExt::use");
        cg::test::check(
            r,
            marker != nullptr && marker->confidence == 0.0
                && (marker->attrs & cg::db::edge_attrs::dispatch_fallback) != 0,
            "hit==1 keeps the single 0.0 family marker edge");
        for (const DEdge& e : edges)
        {
            cg::test::check(
                r,
                !(e.src_name == "probe_export" && e.confidence > 0.0),
                "reachability never becomes an inferred edge (C3)");
        }

        // hit==0：无库内实例化实例——保全家族并标注实现可能索引外。
        const auto plain_site = site_for(store, "probe_plain", "q", true);
        cg::test::check(
            r,
            plain_site.has_value()
                && plain_site->fallback_reason
                       == "no_dynamic_type_evidence;static_narrowed;"
                          "external_no_instantiation",
            "hit==0 site reports implementation-may-be-outside-index");
        cg::test::check(
            r,
            plain_site.has_value()
                && plain_site->candidates.find("|PlainImpl|q|")
                       != std::string::npos,
            "hit==0 keeps the whole family as candidates");

        // director/dlopen 边界的站点同享收缩语义。
        const auto dir_site = site_for(store, "probe_director", "step", true);
        cg::test::check(
            r,
            dir_site.has_value()
                && dir_site->fallback_reason.find("external_rta_narrowed")
                       != std::string::npos
                && dir_site->candidates.find("|DirImpl|step|")
                       != std::string::npos,
            "director interface site narrows to the library implementation");
        const auto plug_site = site_for(store, "probe_export", "use", true);
        cg::test::check(
            r,
            plug_site.has_value()
                && plug_site->fallback_reason.find("external_rta_narrowed")
                       != std::string::npos
                && plug_site->candidates.find("|ExtImpl|use|")
                       != std::string::npos,
            "dlopen-boundary interface site narrows likewise");

        // 非边界接口对照：无 external_* 词、候选为普通静态收窄。
        const auto neg_site = site_for(store, "probe_neg", "neg", true);
        cg::test::check(
            r,
            neg_site.has_value()
                && neg_site->fallback_reason.find("external")
                       == std::string::npos,
            "non-boundary interface site stays free of external markers");

        // 总闸：可达性绝不能制造推断边。计数收窄到三个边界接口消费
        // 方（宿主抽象直连使无边界行的单实现负例接口（INeg/INoSig）
        // 合法直连 High，全库计数不再恒零；边界接口自身家族均多实现，
        // 直连与守卫都不触发）。
        std::int64_t inferred = 0;
        for (const DEdge& e : edges)
        {
            if ((e.src_name == "probe_export" || e.src_name == "probe_plain"
                 || e.src_name == "probe_director")
                && e.confidence > 0.0)
            {
                ++inferred;
            }
        }
        cg::test::check(
            r,
            inferred == 0,
            "boundary-interface sites keep zero inferred edges (C3)");
        // 宿主抽象直连的正例落点：无边界行的单实现接口由纯虚位 +
        // 全库唯一非纯 override 直连（与 RTA 可达性无关的证据面）。
        const DEdge* neg_direct = find_edge(edges, "probe_neg", "NegImpl::neg");
        cg::test::check(
            r,
            neg_direct != nullptr && neg_direct->confidence == 1.0,
            "a non-boundary single-impl interface resolves at 1.0");
        const auto neg_direct_site = site_for(store, "probe_neg", "neg", true);
        cg::test::check(
            r,
            neg_direct_site.has_value() && neg_direct_site->resolved
                && neg_direct_site->candidates.find("family_unique_override")
                       != std::string::npos,
            "the abstract-host direct link carries family_unique_override");
    }

    /**
     * @brief dlopen 零激活修复：加载系 API 原型声明在索引界外
     *        （系统头形态，../externalout-api/ext_api.h）时，调用点仍落
     *        call_sites（dlopen 配对的唯一输入源），锚点照常发行 `#external`
     *        行；站点 callee 永不按名解析（无假 calls 边）。此前界外声明被
     *        collect 的 under_roots 守卫整点丢弃——真实语料（Win32 系统头）
     *        全库 API 站点为 0，夹具把声明写在 TU 内掩盖了缺口。
     */
    void external_outside_api(R& r)
    {
        db::GraphStore store{":memory:"};
        const auto     sum = index_fixture(store, "externalout");
        cg::test::check(r, sum.failed == 0, "externalout indexes cleanly");

        // 站点落库：界外 dlopen 调用点存在、名字如实、绝不解析成符号。
        const auto site = site_for(store, "run_out", "dlopen", false);
        cg::test::check(
            r,
            site.has_value(),
            "out-of-index dlopen site lands in call_sites");
        cg::test::check(
            r,
            site.has_value() && !site->resolved,
            "out-of-index API site never resolves to a library symbol");
        const auto proc = site_for(store, "run_out", "GetProcAddress", false);
        cg::test::check(
            r,
            proc.has_value(),
            "out-of-index GetProcAddress site lands in call_sites");

        // 配对照常发行：IExtOut 标 dlopen_boundary，锚点指向本文件调用点。
        const auto row = external_row_of(store, "IExtOut");
        cg::test::check(
            r,
            row.has_value() && row->fallback_reason == "dlopen_boundary",
            "out-of-index loader chain still claims the boundary");
        cg::test::check(
            r,
            row.has_value()
                && (row->related_var.starts_with("dlopen@main.cpp:")
                    || row->related_var.starts_with(
                        "GetProcAddress@main.cpp:")),
            "anchor still names the loader call site in the indexed TU");

        // 边界铁律：界外站点绝不产生 calls 边（全库零推断边）。
        const std::vector<DEdge> edges = dispatch_edges(store);
        std::int64_t             inferred = 0;
        for (const DEdge& e : edges)
        {
            if (e.confidence > 0.0)
            {
                ++inferred;
            }
        }
        cg::test::check(
            r,
            inferred == 0,
            "out-of-index API sites add zero inferred edges");
    }

    /**
     * @brief 容器元素槽：声明期 Declared 元素行（静态面）、写集递归
     *        保级（new 直接 High → 0.7）、多写入并集 Low（0.4×2）、拷贝
     *        构造/拷贝赋值/assign 区间拷贝三条局部拷贝流、字段容器跨方法
     *        并集、智能指针壳元素剥壳（operator-> 单一判据）、数组负例。
     */
    void container_elem_flow(R& r)
    {
        db::GraphStore store{":memory:"};
        const auto     sum = index_fixture(store, "containerelem");
        cg::test::check(r, sum.failed == 0, "containerelem indexes cleanly");

        bool elem_declared = false;
        bool elem_link = false;
        bool elem_copy_flow = false;
        for (const cg::db::TypeHintRow& row : store.all_type_hints())
        {
            if (row.var_name == "#elem:sinks"
                && row.source
                       == static_cast<int>(cg::analysis::HintSource::Declared)
                && store.type_set_text(row.type_ids).find("|Sink|")
                       != std::string::npos)
            {
                elem_declared = true;
            }
            if (row.source
                    == static_cast<int>(
                        cg::analysis::HintSource::ContainerElemFlow)
                && row.var_name == "s" && row.related_var == "#elem:sinks")
            {
                elem_link = true;
            }
            if (row.source
                    == static_cast<int>(
                        cg::analysis::HintSource::ContainerElemFlow)
                && row.var_name == "#elem:dst"
                && row.related_var.find("#elem:src") != std::string::npos)
            {
                elem_copy_flow = true;
            }
        }
        cg::test::check(
            r,
            elem_declared,
            "declaration-time #elem row is Declared and static-only");
        cg::test::check(
            r,
            elem_link,
            "range-for link row points at the container elem slot");
        cg::test::check(
            r,
            elem_copy_flow,
            "copy-construct emits an elem-slot copy flow");

        const std::vector<DEdge> edges = dispatch_edges(store);
        const DEdge* single = find_edge(edges, "probe_loop", "FileSink::flow");
        cg::test::check(
            r,
            single != nullptr && single->confidence == 0.7,
            "write-then-range-for reaches 0.7 through the elem slot");
        const DEdge* copy = find_edge(edges, "probe_copy", "MemSink::flow");
        cg::test::check(
            r,
            copy != nullptr && copy->confidence == 0.7,
            "copy-constructed container keeps the source evidence");
        const DEdge* assign_copy =
            find_edge(edges, "probe_copy_assign", "FileSink::flow");
        cg::test::check(
            r,
            assign_copy != nullptr && assign_copy->confidence == 0.7,
            "copy-assigned container keeps the source evidence");

        const DEdge* multi_a =
            find_edge(edges, "probe_multi", "FileSink::flow");
        const DEdge* multi_b = find_edge(edges, "probe_multi", "MemSink::flow");
        cg::test::check(
            r,
            multi_a != nullptr && multi_b != nullptr
                && multi_a->confidence == 0.4 && multi_b->confidence == 0.4,
            "two writes merge into an honest low union (0.4 x2)");

        // 字段容器：fill/drain_field 两处写入并集 → Low；快照 assign 拷贝流
        // 继承同一并集。
        const DEdge* field_a =
            find_edge(edges, "SinkHost::drain_field", "FileSink::flow");
        const DEdge* field_b =
            find_edge(edges, "SinkHost::drain_field", "MemSink::flow");
        cg::test::check(
            r,
            field_a != nullptr && field_b != nullptr
                && field_a->confidence == 0.4 && field_b->confidence == 0.4,
            "field container merges writes across methods (0.4 union)");
        const DEdge* snap_a =
            find_edge(edges, "SinkHost::drain_snapshot", "FileSink::flow");
        const DEdge* snap_b =
            find_edge(edges, "SinkHost::drain_snapshot", "MemSink::flow");
        cg::test::check(
            r,
            snap_a != nullptr && snap_b != nullptr && snap_a->confidence == 0.4
                && snap_b->confidence == 0.4,
            "assign(begin, end) snapshot inherits the field elem slot");

        // 智能指针壳元素：剥壳后 push_back 的 new 直达元素槽。
        const DEdge* shell = find_edge(edges, "probe_shell", "FileSink::flow");
        cg::test::check(
            r,
            shell != nullptr && shell->confidence == 0.7,
            "smart-pointer element peels to the pointee evidence");

        // 数组负例：不是 std 容器，无元素槽、无链接行，站点保持诚实回退
        // （接口静态类型多实现 → 静态收窄附加词，与
        // analysis.dispatch.static_narrowed 的 reason 口径一致）。
        const auto arr_site = site_for(store, "probe_array", "flow", true);
        cg::test::check(
            r,
            arr_site.has_value() && !arr_site->resolved
                && arr_site->fallback_reason
                       == "no_dynamic_type_evidence;static_narrowed",
            "plain-array range-for keeps its honest fallback (exact reason)");
        for (const DEdge& e : edges)
        {
            cg::test::check(
                r,
                !(e.src_name == "probe_array" && e.confidence > 0.0),
                "plain-array range-for never gets an inferred edge");
        }
    }

} // namespace

const cg::test::Registrar reg_l0_direct{
    "analysis.l0.direct_new",
    &l0_direct_new};
const cg::test::Registrar reg_l0_cast{"analysis.l0.cast_down", &l0_cast_down};
const cg::test::Registrar reg_l0_other{
    "analysis.l0.other_sources",
    &l0_other_sources};
const cg::test::Registrar reg_l1_alias{"analysis.l1.alias", &l1_alias};
const cg::test::Registrar reg_l1_cond{
    "analysis.l1.conditional",
    &l1_conditional};
const cg::test::Registrar reg_l1_ret{
    "analysis.l1.return_flow",
    &l1_return_flow};
const cg::test::Registrar reg_l2_param{
    "analysis.l2.param_flow",
    &l2_param_flow};
const cg::test::Registrar reg_l2_ret{
    "analysis.l2.return_flow",
    &l2_return_flow};
const cg::test::Registrar reg_l2_multi{
    "analysis.l2.multi_caller",
    &l2_multi_caller};
const cg::test::Registrar reg_rangefor{
    "analysis.container_element_not_dynamic",
    &container_element_is_not_dynamic};
const cg::test::Registrar reg_callarg{
    "analysis.l2.call_argument_return_slot",
    &call_argument_return_slot};
const cg::test::Registrar reg_vararg{
    "analysis.l2.argument_variable_flow",
    &argument_variable_flow};
const cg::test::Registrar reg_retvar{
    "analysis.l2.return_via_parameter",
    &return_value_via_parameter};
const cg::test::Registrar reg_mixed{
    "analysis.dispatch.mixed_override_nearest",
    &mixed_override_nearest};
const cg::test::Registrar reg_indirect{
    "analysis.dispatch.indirect_call",
    &indirect_call_is_reported};
const cg::test::Registrar reg_smart{
    "analysis.dispatch.smart_pointer",
    &smart_pointer_receiver};
const cg::test::Registrar reg_field{
    "analysis.l1.field_assignment",
    &field_assignment_flow};
const cg::test::Registrar reg_field_factory{
    "analysis.l1.field_factory_assignment",
    &field_factory_assignment};
const cg::test::Registrar reg_budget{
    "analysis.dispatch.family_level_fallback",
    &fallback_is_family_level};
const cg::test::Registrar reg_resolution{
    "analysis.call_sites.resolution_split",
    &call_site_resolution_split};
const cg::test::Registrar reg_traverse{
    "analysis.traverse.dispatch_merge",
    &traverse_merges_dispatch};
const cg::test::Registrar reg_precise{
    "analysis.traverse.precise_default",
    &precise_dispatch_default};
const cg::test::Registrar reg_changes_dispatch{
    "analysis.changes.dispatch_callers",
    &changes_include_dispatch_callers};
const cg::test::Registrar reg_precise_det{
    "analysis.traverse.precise_deterministic",
    &precise_dispatch_deterministic};
const cg::test::Registrar reg_demo1{
    "analysis.demo.single_implementation",
    &demo_single_implementation};
const cg::test::Registrar reg_demo2{
    "analysis.demo.cross_tu_setter",
    &demo_cross_tu_setter};
const cg::test::Registrar reg_demo3{
    "analysis.demo.two_implementations",
    &demo_two_implementations};
const cg::test::Registrar reg_det{
    "analysis.determinism",
    &fixed_point_determinism};
const cg::test::Registrar reg_fptr_variants{
    "analysis.indirect.function_pointer_variants",
    &function_pointer_variants};
const cg::test::Registrar reg_nested_callee{
    "analysis.indirect.nested_callee",
    &nested_callee_indirect};
const cg::test::Registrar reg_cast_wrap{
    "analysis.cast.wrapped_evidence",
    &cast_wrapped_evidence};
const cg::test::Registrar reg_cstyle_cast{
    "analysis.cast.cstyle_operand_evidence",
    &cstyle_cast_evidence};
const cg::test::Registrar reg_cast_claim_target{
    "analysis.cast.claim_target_evidence",
    &cast_claim_target_evidence};
const cg::test::Registrar reg_depcall{
    "analysis.calls.dependent_receiver",
    &dependent_member_calls};
const cg::test::Registrar reg_field_forms{
    "analysis.field.flow_forms",
    &field_flow_forms};
const cg::test::Registrar reg_realias{
    "analysis.l1.reassignment_alias",
    &local_reassignment_alias};
const cg::test::Registrar reg_smart_interface{
    "analysis.smart.interface_types",
    &interface_smart_pointers};
const cg::test::Registrar reg_identity_args{
    "analysis.l2.identity_wrappers",
    &identity_wrapper_arguments};
const cg::test::Registrar reg_compare_guard{
    "analysis.l1.comparison_not_assignment",
    &comparison_is_not_assignment};
const cg::test::Registrar reg_multi_reason{
    "analysis.dispatch.multiple_reason",
    &multiple_reason_specificity};
const cg::test::Registrar reg_no_callee{
    "analysis.dispatch.no_callee_symbol",
    &unresolved_virtual_callee_reason};
const cg::test::Registrar reg_indirect_requery{
    "analysis.db.upsert_call_site_indirect_requery",
    &upsert_call_site_indirect_requery};
const cg::test::Registrar reg_outparam_criterion{
    "analysis.criteria.outparam_wrapper",
    &outparam_wrapper_criterion};
const cg::test::Registrar reg_addressof_criterion{
    "analysis.criteria.addressof_method",
    &addressof_method_criterion};
const cg::test::Registrar reg_static_unique{
    "analysis.dispatch.static_unique_override",
    &static_unique_override_resolution};
const cg::test::Registrar reg_static_final_method{
    "analysis.dispatch.static_final_method",
    &static_final_method_resolution};
const cg::test::Registrar reg_static_narrowed{
    "analysis.dispatch.static_narrowed",
    &static_narrowed_candidates};
const cg::test::Registrar reg_static_union{
    "analysis.dispatch.static_types_union",
    &static_types_union};
const cg::test::Registrar reg_subtree_overflow{
    "analysis.dispatch.subtree_overflow",
    &subtree_overflow_fallback};
const cg::test::Registrar reg_nearest_converged{
    "analysis.dispatch.nearest_converged",
    &nearest_converged_upgrade};
const cg::test::Registrar reg_slot_truncated{
    "analysis.dispatch.slot_type_truncated",
    &slot_type_truncated_regression};
const cg::test::Registrar reg_addr_taken{
    "analysis.addr_taken.evidence",
    &addr_taken_evidence};
const cg::test::Registrar reg_external_rta{
    "analysis.external.rta",
    &external_rta_boundaries};
const cg::test::Registrar reg_external_outside{
    "analysis.external.outside_api",
    &external_outside_api};
const cg::test::Registrar reg_container_elem{
    "analysis.container.elem_flow",
    &container_elem_flow};

// ------------------------------------------------ 槽位基础设施 (v13) ------

/** 转发包装登记表里是否有（包装键子串, getter 名, 实参位）行。 */
[[nodiscard]]
auto registry_has(
    const std::vector<cg::db::PassthroughWrapperRow>& rows,
    std::string_view                                  wrapper,
    std::string_view                                  getter,
    int                                               arg) -> bool
{
    for (const auto& w : rows)
    {
        if (w.wrapper_key.find(wrapper) != std::string::npos
            && w.getter_name == getter && w.arg_index == arg)
        {
            return true;
        }
    }
    return false;
}

/** 转发包装登记表里是否完全没有该包装键的行。 */
[[nodiscard]]
auto registry_absent(
    const std::vector<cg::db::PassthroughWrapperRow>& rows,
    std::string_view                                  wrapper) -> bool
{
    for (const auto& w : rows)
    {
        if (w.wrapper_key.find(wrapper) != std::string::npos)
        {
            return false;
        }
    }
    return true;
}

void passthrough_registry(R& r)
{
    db::GraphStore store{":memory:"};
    (void)index_fixture(store, "passthrough");
    const std::vector<cg::db::PassthroughWrapperRow> rows =
        store.all_passthrough_wrappers();

    cg::test::check(
        r,
        registry_has(rows, "WrapAtomic", "load", 0),
        "value-form getter (atomic::load shape)");
    cg::test::check(
        r,
        registry_has(rows, "WrapOpt", "value", 0),
        "value-form getter (optional::value shape)");
    cg::test::check(
        r,
        registry_has(rows, "WrapPtr", "get", 0),
        "pointer-form getter (shared_ptr::get shape)");
    cg::test::check(
        r,
        registry_has(rows, "WrapDeref", "operator->", 0),
        "operator-> getter (SamplePtr shape)");
    cg::test::check(
        r,
        registry_has(rows, "WrapDeref", "get", 0),
        "dual getter registers both entries");
    cg::test::check(
        r,
        registry_has(rows, "WrapTwo", "pick", 1),
        "second own parameter indexed");
    cg::test::check(
        r,
        registry_absent(rows, "NotTemplate"),
        "non-template rejected");
    cg::test::check(
        r,
        registry_absent(rows, "NoGetter"),
        "non-parameter return rejected");
    cg::test::check(
        r,
        registry_absent(rows, "WithArgs"),
        "parameterized getter rejected");
}

void slot_target_cap_bounds(R& r)
{
    std::vector<std::string> v;
    for (int i = 0; i < static_cast<int>(cg::analysis::SLOT_TARGET_CAP); ++i)
    {
        v.push_back("function|ns|f" + std::to_string(i) + "|a.cc");
    }
    cg::test::check(
        r,
        !cg::analysis::slot_target_cap_truncate(v),
        "at-cap set does not truncate");
    // 重复元素先去重：56 份同键仍是一行，不触发截断。
    std::vector<std::string> dup(
        cg::analysis::SLOT_TARGET_CAP,
        "method|ns|C::m|a.cc");
    cg::test::check(
        r,
        !cg::analysis::slot_target_cap_truncate(dup),
        "duplicates dedup before cap check");
    cg::test::check(r, dup.size() == 1, "dedup collapses identical keys");
    v.push_back("function|ns|zz|a.cc");
    cg::test::check(
        r,
        cg::analysis::slot_target_cap_truncate(v),
        "over-cap set truncates");
    cg::test::check(
        r,
        v.size() == cg::analysis::SLOT_TARGET_CAP,
        "capped at 56");
    const bool has_tail =
        std::find(v.begin(), v.end(), "function|ns|zz|a.cc") == v.end();
    cg::test::check(r, has_tail, "sorted truncation drops the last key");
    const auto again = cg::analysis::slot_target_cap_truncate(v);
    cg::test::check(
        r,
        !again && v.size() == cg::analysis::SLOT_TARGET_CAP,
        "truncate is idempotent");
}

/** 按稳定编号在槽行集合里找一行（找不到给空）。 */
[[nodiscard]]
auto slot_row_of(
    const std::vector<cg::db::AnalysisSlotRow>& rows,
    const cg::db::SlotId& id) -> const cg::db::AnalysisSlotRow*
{
    for (const cg::db::AnalysisSlotRow& row : rows)
    {
        if (row.id == id)
        {
            return &row;
        }
    }
    return nullptr;
}

/** 槽终态行按编号写进去，反查出来的文本与写入前相同；别名源与返回源
 *  指向的槽能按编号查到。 */
void slot_numbered_roundtrip(R& r)
{
    db::GraphStore store{":memory:"};
    // 混合命名空间目标集（record|/function|/method| 完整 unique_key）：
    // 落库读回的文本形态逐字节一致——"能流能存"的验收面（语义解析另
    // 测）。库里存的是类型编号数组的字节块，读回的文本形态由编号反查
    // 字符串表拼出。
    const std::vector<std::string> mixed = {
        "function|ns|handler|a.cc",
        "method|ns|C::run|a.cc",
        "record|ns|Impl|a.h"};
    const std::string           json = cg::analysis::json_string_array(mixed);
    std::vector<cg::db::TypeId> ids;
    for (const std::string& key : mixed)
    {
        ids.push_back(store.type_id_of(key));
    }
    const cg::db::TypeSetBytes bytes = cg::db::encode_type_set(ids);
    cg::test::check(
        r,
        !bytes.empty() && bytes.size() == mixed.size() * 4,
        "type keys encode to a 4-byte-per-key blob");
    const cg::db::SlotId probe{
        store.intern("function|ns|probe|a.cc"),
        store.intern("slot1")};
    const cg::db::SlotId alias{
        store.intern("function|ns|src|a.cc"),
        store.intern("a")};
    const cg::db::SlotId ret{
        store.intern("function|ns|make|a.cc"),
        store.intern("#ret")};
    store.upsert_analysis_slot(
        {.id = probe,
         .type_ids = ids,
         .confidence = 2,
         .source = 7,
         .reason = "r1_probe",
         .truncated = false,
         .ver = 1,
         .alias_src = alias,
         .ret_src = ret});
    // 别名源与返回源槽自己也各有一行。
    store.upsert_analysis_slot(
        {.id = alias,
         .type_ids = {},
         .confidence = 3,
         .source = 0,
         .reason = "",
         .truncated = false,
         .ver = 1,
         .alias_src = {},
         .ret_src = {}});
    store.upsert_analysis_slot(
        {.id = ret,
         .type_ids = {},
         .confidence = 3,
         .source = 0,
         .reason = "",
         .truncated = false,
         .ver = 1,
         .alias_src = {},
         .ret_src = {}});
    const std::vector<cg::db::AnalysisSlotRow> rows =
        store.all_analysis_slots();
    cg::test::check(r, rows.size() == 3, "three slot rows round-trip");
    const cg::db::AnalysisSlotRow* probe_row = slot_row_of(rows, probe);
    cg::test::check(
        r,
        probe_row != nullptr
            && store.str_of(probe_row->id.owner) == "function|ns|probe|a.cc"
            && store.str_of(probe_row->id.var) == "slot1",
        "the numbered key reads back as the original texts");
    cg::test::check(
        r,
        probe_row != nullptr
            && store.type_set_text(probe_row->type_ids) == json,
        "mixed-namespace type_set byte-identical");
    cg::test::check(
        r,
        probe_row != nullptr
            && store.type_set_text(probe_row->type_ids)
                       .find("function|ns|handler|a.cc")
                   != std::string::npos,
        "function key survives storage");
    cg::test::check(
        r,
        probe_row != nullptr
            && cg::db::encode_type_set(probe_row->type_ids) == bytes,
        "stored blob comes back byte-identical");
    cg::test::check(
        r,
        probe_row != nullptr
            && slot_row_of(rows, probe_row->alias_src) != nullptr
            && slot_row_of(rows, probe_row->ret_src) != nullptr,
        "alias and return sources resolve to stored slot rows");
    store.erase_analysis_slot(alias);
    cg::test::check(
        r,
        store.all_analysis_slots().size() == 2,
        "a slot row is erased by its stable id");
}

const cg::test::Registrar reg_passthrough_registry{
    "analysis.slot.passthrough_registry",
    &passthrough_registry};

// ------------------------------------------------ 透传壳闸 ----------------

/** 断言 (caller, dst) 推断边在场且置信度恰等（返回边指针）。 */
const DEdge* expect_conf_edge(
    R&                        r,
    const std::vector<DEdge>& edges,
    std::string_view          caller,
    std::string_view          dst,
    double                    want,
    std::string_view          label)
{
    const DEdge* e = find_edge(edges, caller, dst);
    cg::test::check(r, e != nullptr, "edge exists");
    cg::test::check(r, e != nullptr && e->confidence == want, label);
    return e;
}

/** 断言推断边在场且置信度恰等（在场与置信共用同一标签）。 */
void expect_conf_edge_labeled(
    R&                        r,
    const std::vector<DEdge>& edges,
    std::string_view          caller,
    std::string_view          dst,
    double                    want,
    std::string_view          label)
{
    const DEdge* e = find_edge(edges, caller, dst);
    cg::test::check(r, e != nullptr, label);
    cg::test::check(r, e != nullptr && e->confidence == want, label);
}

/** @brief 断链 1-4 六形态：透传壳闸消费接线后的推断边。 */
void passthrough_gate_consumption(R& r)
{
    db::GraphStore store{":memory:"};
    (void)index_fixture(store, "ptgate");
    const std::vector<DEdge> edges = dispatch_edges(store);
    // 壳字段站点（use()）的边归属方法而非驱动函数：caller 是 use。
    expect_conf_edge(
        r,
        edges,
        "HolderCtor::use",
        "ImplA::virt",
        0.7,
        "ctor-init penetration is medium (0.7)");
    expect_conf_edge(
        r,
        edges,
        "assign_penetration",
        "ImplA::virt",
        0.7,
        "operator=(T*) store penetration is medium (0.7)");
    expect_conf_edge(
        r,
        edges,
        "HolderMove::use",
        "ImplB::virt",
        0.7,
        "shell move transport is medium (0.7)");
    expect_conf_edge(
        r,
        edges,
        "getter_chain_receiver",
        "ImplA::virt",
        1.0,
        "chained getter receiver keeps DirectNew grade (1.0)");
    expect_conf_edge(
        r,
        edges,
        "getter_value_slot",
        "ImplA::virt",
        0.7,
        "getter value slot alias is medium (0.7)");
    expect_conf_edge(
        r,
        edges,
        "plain_getter_chain",
        "ImplB::virt",
        0.7,
        "plain-class getter body chase is medium (0.7)");
}

/** @brief 负例一：字段槽并集多实现不发唯一边（宁漏勿猜）。 */
void passthrough_gate_negative_multi(R& r)
{
    db::GraphStore store{":memory:"};
    (void)index_fixture(store, "ptgate");
    const std::vector<DEdge> edges = dispatch_edges(store);
    const DEdge* a = find_edge(edges, "HolderMulti::use", "ImplA::virt");
    const DEdge* b = find_edge(edges, "HolderMulti::use", "ImplB::virt");
    cg::test::check(
        r,
        a != nullptr && b != nullptr,
        "union slot keeps both candidates");
    cg::test::check(
        r,
        a != nullptr && b != nullptr && a->confidence == 0.4
            && b->confidence == 0.4,
        "multi pointee stays low (0.4), never a unique edge");
    for (const DEdge& e : edges)
    {
        if (e.src_name == "HolderMulti::use")
        {
            cg::test::check(
                r,
                e.confidence <= 0.4,
                "no medium/high edge escapes the ambiguous pool");
        }
    }
}

/** @brief 负例二：无证据的壳站点只发家族级 0.0 标记边。 */
void passthrough_gate_negative_empty(R& r)
{
    db::GraphStore store{":memory:"};
    (void)index_fixture(store, "ptgate");
    const std::vector<DEdge> edges = dispatch_edges(store);
    bool                     saw_inferred = false;
    for (const DEdge& e : edges)
    {
        if (e.src_name != "negative_empty_site")
        {
            continue;
        }
        if ((e.attrs & cg::db::edge_attrs::dispatch_inferred) != 0)
        {
            saw_inferred = true;
        }
        cg::test::check(
            r,
            e.confidence == 0.0,
            "evidence-less shell site emits only 0.0");
    }
    cg::test::check(
        r,
        !saw_inferred,
        "no inferred dispatch edge without pointee evidence");
    const auto site = site_named(store, "negative_empty_site", "virt");
    cg::test::check(
        r,
        site.has_value() && !site->resolved
            && site->fallback_reason == "no_dynamic_type_evidence",
        "empty shell site reports no_dynamic_type_evidence");
}

/** @brief 采集面：壳字段写侧穿透的 FieldFlow 行与 getter 值槽别名。 */
void passthrough_gate_collect_rows(R& r)
{
    db::GraphStore store{":memory:"};
    (void)index_fixture(store, "ptgate");
    bool ctor_alias = false;
    bool getter_value_alias = false;
    bool put_value_alias = false;
    for (const cg::db::TypeHintRow& row : store.all_type_hints())
    {
        if (row.source == static_cast<int>(cg::analysis::HintSource::FieldFlow)
            && row.fallback_reason == "ctor_init_flow"
            && row.related_var.starts_with("@fnv|"))
        {
            ctor_alias = true;
        }
        if (row.source == static_cast<int>(cg::analysis::HintSource::ReturnFlow)
            && row.fallback_reason == "getter_pointee"
            && !row.related_var.empty())
        {
            getter_value_alias = true;
            // 取址形态（T** 返回的 Put 族）不得按透传值消费。
            if (row.var_name == "pp")
            {
                put_value_alias = true;
            }
        }
    }
    cg::test::check(
        r,
        ctor_alias,
        "ctor init emits FieldFlow row with @fnv alias");
    cg::test::check(
        r,
        getter_value_alias,
        "getter value slot emits receiver alias row");
    cg::test::check(
        r,
        !put_value_alias,
        "address-form getter (T**) never aliases as passthrough");
}

const cg::test::Registrar reg_ptw_gate_consumption{
    "analysis.slot.passthrough_gate_consumption",
    &passthrough_gate_consumption};
const cg::test::Registrar reg_ptw_gate_negative_multi{
    "analysis.slot.passthrough_gate_negative_multi",
    &passthrough_gate_negative_multi};
const cg::test::Registrar reg_ptw_gate_negative_empty{
    "analysis.slot.passthrough_gate_negative_empty",
    &passthrough_gate_negative_empty};
const cg::test::Registrar reg_ptw_gate_collect_rows{
    "analysis.slot.passthrough_gate_collect_rows",
    &passthrough_gate_collect_rows};

// --------------------------------------------- 模板继承 --------------------

namespace
{
    constexpr cg::db::EdgeType k_test_ext[] = {cg::db::EdgeType::Extends};
    constexpr cg::db::EdgeType k_test_spec[] = {cg::db::EdgeType::Specializes};
    constexpr cg::db::EdgeType k_test_cb[] = {cg::db::EdgeType::CallbackReg};
} // namespace

/** @internal 全库符号行做成的 SymId -> unique_key 映射（边收集共用）。 */
[[nodiscard]]
auto symbol_keys(cg::db::GraphStore& store)
    -> std::unordered_map<cg::db::SymId, std::string>
{
    std::unordered_map<cg::db::SymId, std::string> out;
    for (const cg::db::IndexRow& row : cg::db::all_symbol_index_rows(store))
    {
        out.emplace(row.id, row.unique_key);
    }
    return out;
}

/** @internal extends 边 (src 名 -> dst key 文本, attrs) 收集帮手。 */
[[nodiscard]]
auto extends_pairs(cg::db::GraphStore& store)
    -> std::vector<std::tuple<std::string, std::string, std::uint32_t>>
{
    std::vector<std::tuple<std::string, std::string, std::uint32_t>> out;
    const auto key_of = symbol_keys(store);
    for (const auto& [id, key] : key_of)
    {
        for (const cg::db::EdgeAggRow& e :
             cg::db::edges_from(store, id, k_test_ext))
        {
            const auto it = key_of.find(e.other);
            if (it != key_of.end())
            {
                out.emplace_back(key, it->second, e.attrs);
            }
        }
    }
    std::ranges::sort(out);
    return out;
}

/** @internal 一条收集到的 indirect_calls 边（src/dst 均为 unique_key）。 */
struct IEdge
{
    std::string   src;
    std::string   dst;
    std::uint32_t attrs = 0;
};

/** @internal indirect_calls 边 (src key, dst key, attrs) 收集帮手。 */
[[nodiscard]]
auto indirect_edges(cg::db::GraphStore& store) -> std::vector<IEdge>
{
    constexpr cg::db::EdgeType k_indirect[] = {cg::db::EdgeType::IndirectCalls};
    const auto                 key_of = symbol_keys(store);
    std::vector<IEdge>         out;
    for (const auto& [id, key] : key_of)
    {
        for (const cg::db::EdgeAggRow& e :
             cg::db::edges_from(store, id, k_indirect))
        {
            const auto it = key_of.find(e.other);
            if (it != key_of.end())
            {
                out.push_back({key, it->second, e.attrs});
            }
        }
    }
    return out;
}

/** @internal 按 src/dst 子串与属性位在收集结果中查一条 indirect 边。 */
[[nodiscard]]
auto has_indirect_edge(
    const std::vector<IEdge>& edges,
    std::string_view          from,
    std::string_view          to,
    std::uint32_t             attrs_mask) -> bool
{
    for (const IEdge& e : edges)
    {
        if (e.src.find(from) != std::string::npos
            && e.dst.find(to) != std::string::npos
            && (e.attrs & attrs_mask) != 0)
        {
            return true;
        }
    }
    return false;
}

/** extends 对里是否有（源子串, 目标子串）都命中的边。 */
[[nodiscard]]
auto extends_has_edge(
    const std::vector<std::tuple<std::string, std::string, std::uint32_t>>&
                     pairs,
    std::string_view src,
    std::string_view dst_frag) -> bool
{
    for (const auto& [s, d, a] : pairs)
    {
        if (s.find(src) != std::string::npos
            && d.find(dst_frag) != std::string::npos)
        {
            return true;
        }
    }
    return false;
}

/** 精确解析唯一符号号（非唯一或缺失给 0；短路档不并低层）。 */
[[nodiscard]]
auto exact_symbol_id(cg::db::GraphStore& store, std::string_view q)
    -> cg::db::SymId
{
    const db::FindResult fr = db::find_symbols(
        store,
        q,
        db::SymbolFilter{},
        /*merge_lower_tiers=*/false);
    return fr.matches.size() == 1 ? fr.matches.front().id : cg::db::SymId{0};
}

/** 名字集合里是否有含给定子串的元素。 */
[[nodiscard]]
auto name_set_contains(
    const std::set<std::string>& names,
    std::string_view             frag) -> bool
{
    for (const std::string& t : names)
    {
        if (t.find(frag) != std::string::npos)
        {
            return true;
        }
    }
    return false;
}

/** 层级摘要与三族层级边计数的读出结果。 */
struct HierarchyDigest
{
    std::optional<std::string> digest;
    std::int64_t               extends_n = 0;
    std::int64_t               overrides_n = 0;
    std::int64_t               specializes_n = 0;
};

/** 读层级摘要与三族层级边计数。 */
[[nodiscard]]
auto digest_and_edge_counts(db::GraphStore& store) -> HierarchyDigest
{
    HierarchyDigest snap;
    snap.digest = store.meta("analysis_hierarchy_digest");
    const db::Stats st = db::stats(store);
    snap.extends_n =
        st.edges_by_type[static_cast<std::size_t>(db::EdgeType::Extends)];
    snap.overrides_n =
        st.edges_by_type[static_cast<std::size_t>(db::EdgeType::Overrides)];
    snap.specializes_n =
        st.edges_by_type[static_cast<std::size_t>(db::EdgeType::Specializes)];
    return snap;
}

void tmpl_inherit_edges(R& r)
{
    db::GraphStore store{":memory:"};
    (void)index_fixture(store, "tmpl_inherit");
    const auto pairs = extends_pairs(store);

    // 三形态：extends 直指实例（不再折叠回主模板）。
    cg::test::check(
        r,
        extends_has_edge(pairs, "|Derived", "Base<Derived>"),
        "CRTP extends points at specialization");
    cg::test::check(
        r,
        extends_has_edge(pairs, "|UsesSpec", "Multi<int>"),
        "explicit specialization base");
    cg::test::check(
        r,
        extends_has_edge(pairs, "|User", "traits<"),
        "partial specialization instance base");
    // dependent 基类：指主模板本尊 + is_template_base 位（0x08）。
    bool dependent_ok = false;
    for (const auto& [s, d, a] : pairs)
    {
        if (s.find("|Host") != std::string::npos
            && d.find("|Base|") != std::string::npos && (a & 0x08) != 0)
        {
            dependent_ok = true;
        }
    }
    cg::test::check(
        r,
        dependent_ok,
        "dependent base -> primary + is_template_base");
    // 非模板基红线：Plain 继承不受影响。
    cg::test::check(
        r,
        extends_has_edge(pairs, "|P2", "|Plain|"),
        "non-template base unchanged");
    // 实例符号登记：隐式实例（使用点）与显式全特化（声明处）都在。
    bool has_crtp_sym = false;
    bool has_full_spec_sym = false;
    for (const cg::db::IndexRow& row : cg::db::all_symbol_index_rows(store))
    {
        if (row.unique_key.find("Base<Derived>") != std::string::npos)
        {
            has_crtp_sym = true;
        }
        if (row.unique_key.find("Multi<int>") != std::string::npos)
        {
            has_full_spec_sym = true;
        }
    }
    cg::test::check(r, has_crtp_sym, "implicit instance symbol registered");
    cg::test::check(
        r,
        has_full_spec_sym,
        "explicit full specialization symbol registered");
    // 显式全特化发 specializes 指本尊。
    bool spec_edge = false;
    {
        const auto key_of = symbol_keys(store);
        for (const auto& [id, key] : key_of)
        {
            if (key.find("Multi<int>") == std::string::npos)
            {
                continue;
            }
            for (const cg::db::EdgeAggRow& e :
                 cg::db::edges_from(store, id, k_test_spec))
            {
                const auto it = key_of.find(e.other);
                if (it != key_of.end()
                    && it->second.find("|Multi|") != std::string::npos)
                {
                    spec_edge = true;
                }
            }
        }
    }
    cg::test::check(
        r,
        spec_edge,
        "explicit specialization -> specializes primary");
}

const cg::test::Registrar reg_tmpl_inherit{
    "analysis.tmpl.inherit_edges",
    &tmpl_inherit_edges};

// --------------------------------------- 特化摘要翻转（增量升级判据） -----
// hierarchy_digest 必须覆盖 Specializes：净特化边变化且 extends/overrides
// 边集不变的增量批，摘要仍须翻转（否则 dispatch 全站点升级不触发，库内
// 保留按旧折算结构算出的过期派发边）。先红后绿：digest 类型清单缺
// Specializes 时两次摘要相同，本套件红。
void spec_digest_flip(R& r)
{
    const cg::test::ScratchDir scratch{
        std::filesystem::path{"ccg-analysis-scratch"} / "spec-digest-flip"};
    const std::filesystem::path tree = scratch.base / "tree";
    std::filesystem::create_directories(tree);
    std::error_code ec;
    std::filesystem::copy_file(
        std::filesystem::path{fixture("spec-digest-flip")} / "main.cpp",
        tree / "main.cpp",
        ec);
    cg::test::check(r, !ec, "spec-digest-flip corpus seeded");
    {
        std::ofstream cdb{tree / "compile_commands.json"};
        cdb << "[\n  {\n    \"directory\": \".\",\n    \"file\": "
               "\"main.cpp\",\n    \"command\": \"c++ -std=c++23 -I . -I "
               "X:/ccg-fake/toolchain/include/c++/v1 -I "
               "X:/ccg-fake/toolchain/include -c main.cpp -o main.o\"\n  "
               "}\n]\n";
    }

    const std::filesystem::path db_file = scratch.base / "spec.db";
    HierarchyDigest             snap_full;
    {
        db::GraphStore          store{db_file.string()};
        cg::graph::IndexOptions opt;
        opt.roots = {cg::util::norm_path(tree.generic_string())};
        opt.progress = false;
        opt.compile_db_path = (tree / "compile_commands.json").string();
        opt.db_path = db_file.string();
        cg::graph::Indexer            indexer{store, std::move(opt)};
        const cg::graph::IndexSummary first = indexer.run(
            cg::clang::load((tree / "compile_commands.json").string(), {}));
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "spec-digest-flip baseline indexes full and clean");
        snap_full = digest_and_edge_counts(store);
        cg::test::check(
            r,
            snap_full.digest.has_value() && snap_full.specializes_n > 0,
            std::format(
                "baseline digest present and specialization edge emitted "
                "(specializes {})",
                snap_full.specializes_n));
    }

    // 编辑：追加一个显式全特化（Box<char> 无基类——extends/overrides 边
    // 集不变，净增 specializes 边）。
    {
        std::ofstream edit{tree / "main.cpp", std::ios::app};
        edit << "\n// digest-flip edit: new explicit specialization; "
                "extends/overrides stay untouched.\ntemplate <>\nstruct "
                "Box<char>\n{\n    int describe() const { return 3; }\n};\n"
                "namespace {\nint use_char_box()\n{\n    Box<char> box;\n   "
                " return box.describe();\n}\n}  // namespace\n";
    }

    HierarchyDigest snap_inc;
    {
        db::GraphStore          store{db_file.string()};
        cg::graph::IndexOptions opt;
        opt.roots = {cg::util::norm_path(tree.generic_string())};
        opt.progress = false;
        opt.compile_db_path = (tree / "compile_commands.json").string();
        opt.db_path = db_file.string();
        opt.seed_files = {cg::util::norm_path((tree / "main.cpp").string())};
        cg::graph::Indexer            indexer{store, std::move(opt)};
        const cg::graph::IndexSummary second = indexer.run(
            cg::clang::load((tree / "compile_commands.json").string(), {}));
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0,
            std::format(
                "spec-digest-flip edit batch runs incremental and clean "
                "(mode {}, failed {})",
                second.mode,
                second.failed));
        snap_inc = digest_and_edge_counts(store);
    }

    // 语料形态自证：extends/overrides 边集逐数不变、特化边净增。
    cg::test::check(
        r,
        snap_inc.extends_n == snap_full.extends_n
            && snap_inc.overrides_n == snap_full.overrides_n,
        std::format(
            "edit keeps extends/overrides counts ({}/{} -> {}/{})",
            snap_full.extends_n,
            snap_full.overrides_n,
            snap_inc.extends_n,
            snap_inc.overrides_n));
    cg::test::check(
        r,
        snap_inc.specializes_n > snap_full.specializes_n,
        std::format(
            "edit adds a net specialization edge ({} -> {})",
            snap_full.specializes_n,
            snap_inc.specializes_n));
    // 红绿核心：特化净变且 extends/overrides 不变时摘要必须翻转。
    cg::test::check(
        r,
        snap_full.digest.has_value() && snap_inc.digest.has_value()
            && *snap_full.digest != *snap_inc.digest,
        "hierarchy digest flips on net specialization change");
}

const cg::test::Registrar reg_spec_digest_flip{
    "analysis.dispatch.spec_digest_flip",
    &spec_digest_flip};

// --------------------------------------------- 回调契约 --------------------

void callback_reg_edges(R& r)
{
    db::GraphStore store{":memory:"};
    (void)index_fixture(store, "callback_reg");
    const auto key_of = symbol_keys(store);
    // 收集全部 callback_reg 边的 (target 名) 集合。
    std::set<std::string> targets;
    for (const auto& [id, key] : key_of)
    {
        for (const cg::db::EdgeAggRow& e :
             cg::db::edges_from(store, id, k_test_cb))
        {
            const auto it = key_of.find(e.other);
            if (it != key_of.end())
            {
                targets.insert(it->second);
            }
        }
    }
    cg::test::check(
        r,
        name_set_contains(targets, "|begin_fn"),
        "_beginthread slot 1 addr-of target");
    cg::test::check(
        r,
        name_set_contains(targets, "|thread_fn"),
        "_beginthreadex/CreateThread slot 3 implicit target");
    cg::test::check(
        r,
        name_set_contains(targets, "|cmp"),
        "qsort slot 4 target");
    cg::test::check(
        r,
        name_set_contains(targets, "|enum_fn"),
        "EnumWindows slot 1");
    cg::test::check(
        r,
        name_set_contains(targets, "|hook_fn"),
        "SetWindowsHookExW slot 2");
    cg::test::check(
        r,
        name_set_contains(targets, "|hook_a_fn"),
        "SetWindowsHookExA slot 2");
    cg::test::check(
        r,
        name_set_contains(targets, "|unhandled_fn"),
        "SetUnhandledExceptionFilter slot 1");
    cg::test::check(
        r,
        !name_set_contains(targets, "|unused_cb"),
        "non-list API gets no contract edge");
    cg::test::check(
        r,
        targets.size() == 7,
        "seven distinct callback targets (thread_fn deduped by upsert)");

    constexpr std::pair<std::string_view, int> k_new_callback_apis[] = {
        {"SetWindowsHookExA", 2},
        {"SetUnhandledExceptionFilter", 1},
        {"AddVectoredExceptionHandler", 2},
        {"AddVectoredContinueHandler", 2},
        {"EnumThreadWindows", 2},
        {"CreateRemoteThreadEx", 4},
        {"SetTimerQueueTimer", 2},
        {"SetTimer", 4},
        {"bsearch_s", 5},
        {"at_quick_exit", 1},
    };
    bool new_slots_ok = std::size(cg::analysis::CALLBACK_PARAM_APIS) == 30;
    for (const auto& [name, slot] : k_new_callback_apis)
    {
        new_slots_ok =
            new_slots_ok && cg::analysis::callback_param_slot(name) == slot;
    }
    cg::test::check(
        r,
        new_slots_ok,
        "platform callback list has 30 entries with expected new slots");

    const std::vector<cg::db::EdgeRow> rows =
        cg::db::edges_of_type(store, cg::db::EdgeType::CallbackReg);
    bool platform_sources_ok = !rows.empty();
    for (const cg::db::EdgeRow& e : rows)
    {
        platform_sources_ok =
            platform_sources_ok
            && e.attrs == cg::db::edge_attrs::callback_source_platform
            && e.confidence == 0.7 && e.occurrences == 1;
    }
    cg::test::check(
        r,
        platform_sources_ok,
        "platform callback edges carry platform source bit and occurrences 1");

    // 平台接口 = 名字在名单里且被调声明在项目根之外：这个夹具的接口声明在
    // 根之外的 sys 目录里，每个命中名单的调用点 callee_external 为 1、被调不
    // 解析成库内符号；名单外的界外调用（NotInList）不落调用点。
    bool external_ok = true;
    int  listed_sites = 0;
    for (const cg::db::CallSiteRow& row : cg::db::all_call_sites(store))
    {
        if (row.callee_name == "NotInList")
        {
            external_ok = false;
            continue;
        }
        ++listed_sites;
        external_ok = external_ok && site_is_unresolved_external(row);
    }
    cg::test::check(
        r,
        external_ok && listed_sites == 8,
        "listed API sites are declared outside the roots, carry "
        "callee_external 1 and stay unresolved");
}

const cg::test::Registrar reg_callback_reg{
    "analysis.callback.reg_edges",
    &callback_reg_edges};

/** @brief 回调注册边观测行（端点为符号唯一键文本）。 */
struct CallbackEdgeView
{
    std::string    src_key;
    std::string    dst_key;
    std::uint32_t  attrs = 0;
    double         confidence = 0.0;
    std::int64_t   occurrences = 0;
    int            line = 0;
    cg::db::FileId file = 0;
};

/** @brief 读出全部 callback_reg 边并映射端点键。 */
[[nodiscard]]
auto callback_edge_views(cg::db::GraphStore& store)
    -> std::vector<CallbackEdgeView>
{
    const auto                    key_of = symbol_keys(store);
    std::vector<CallbackEdgeView> out;
    for (const cg::db::EdgeRow& e :
         cg::db::edges_of_type(store, cg::db::EdgeType::CallbackReg))
    {
        const auto src = key_of.find(e.src);
        const auto dst = key_of.find(e.dst);
        out.push_back(
            {.src_key = src != key_of.end() ? src->second : std::string{},
             .dst_key = dst != key_of.end() ? dst->second : std::string{},
             .attrs = e.attrs,
             .confidence = e.confidence,
             .occurrences = e.occurrences,
             .line = e.site_line,
             .file = e.site_file});
    }
    return out;
}

/** @brief 指定调用者的 call_sites 行里是否存在给定形参序号的站点。 */
[[nodiscard]]
auto caller_has_param_site(
    cg::db::GraphStore& store,
    std::string_view    caller_name,
    int                 ordinal) -> bool
{
    for (const cg::db::CallSiteRow& row : call_site_rows_of(store, caller_name))
    {
        if (row.callee_param == ordinal)
        {
            return true;
        }
    }
    return false;
}

/** @brief 指定调用者是否还有任一算作形参调用的站点。 */
[[nodiscard]]
auto caller_has_any_param_site(
    cg::db::GraphStore& store,
    std::string_view    caller_name) -> bool
{
    for (const cg::db::CallSiteRow& row : call_site_rows_of(store, caller_name))
    {
        if (row.callee_param >= 0)
        {
            return true;
        }
    }
    return false;
}

/**
 * @brief 两条回调观测记录逐字段相等（重新索引前后两组边互为排列的相等
 *        谓词）。
 */
[[nodiscard]]
auto same_callback_edge(
    const CallbackEdgeView& lhs,
    const CallbackEdgeView& rhs) -> bool
{
    return lhs.src_key == rhs.src_key && lhs.dst_key == rhs.dst_key
           && lhs.attrs == rhs.attrs && lhs.confidence == rhs.confidence
           && lhs.occurrences == rhs.occurrences && lhs.line == rhs.line
           && lhs.file == rhs.file;
}

void callback_called_registration(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "callback_called");
    cg::test::check(r, sum.failed == 0, "callback_called indexes cleanly");

    const std::uint32_t called = db::edge_attrs::callback_source_called;
    const std::vector<CallbackEdgeView> edges = callback_edge_views(store);

    int  positive_count = 0;
    int  positive_lambdas = 0;
    bool has_target_cb = false;
    bool has_target_fn_ptr = false;
    bool positive_attrs_ok = true;
    for (const CallbackEdgeView& e : edges)
    {
        if (e.src_key.find("|positive_caller|") == std::string::npos)
        {
            continue;
        }
        ++positive_count;
        if (e.dst_key.find("|target_cb|") != std::string::npos)
        {
            has_target_cb = true;
        }
        if (e.dst_key.find("|target_fn_ptr|") != std::string::npos)
        {
            has_target_fn_ptr = true;
        }
        if (e.dst_key.find("operator()@L") != std::string::npos)
        {
            ++positive_lambdas;
        }
        positive_attrs_ok = positive_attrs_ok && e.attrs == called
                            && e.confidence == 0.7 && e.occurrences == 1;
    }
    cg::test::check(
        r,
        positive_count == 4 && has_target_cb && has_target_fn_ptr
            && positive_lambdas == 2 && positive_attrs_ok,
        "called-parameter registration emits one edge per lambda and "
        "function target with the called source bit");

    bool negative_edges_clean = true;
    for (const CallbackEdgeView& e : edges)
    {
        for (const std::string_view negative :
             {"|address_only_caller|",
              "|null_caller|",
              "|not_listed_caller|",
              "|root_outside_caller|",
              "|use_mat_caller|",
              "|compare_caller|",
              "|decltype_caller|",
              "|noexcept_caller|",
              "|typeid_caller|"})
        {
            if (e.src_key.find(negative) != std::string::npos)
            {
                negative_edges_clean = false;
            }
        }
    }
    cg::test::check(
        r,
        negative_edges_clean,
        "address-only, cv::Mat-like, out-of-root, non-list, null-argument, "
        "operator, decltype, noexcept and typeid negatives emit no callback "
        "edges");

    int  mixed_count = 0;
    bool mixed_ok = false;
    for (const CallbackEdgeView& e : edges)
    {
        if (e.src_key.find("|mixed_install|") != std::string::npos
            && e.dst_key.find("|shared_cb|") != std::string::npos)
        {
            ++mixed_count;
            // 名单里的 EnumWindows 在本夹具里是项目内的前置声明（函数体不在
            // 项目里）：不是平台接口，这一行只剩 InvokeCmp 带来的被调用位。
            // 平台位与被调用位落在同一条边上的形态由
            // analysis.callback.platform_shadow_semantics 覆盖。
            mixed_ok = e.attrs == called && e.confidence == 0.7
                       && e.occurrences == 1 && e.line > 0;
        }
    }
    cg::test::check(
        r,
        mixed_count == 1 && mixed_ok && edges.size() == 5,
        "a listed name declared inside the project adds no platform bit; the "
        "called source alone stays on the shared edge key with occurrences 1");

    cg::test::check(
        r,
        caller_has_param_site(store, "InvokeParam", 0)
            && caller_has_param_site(store, "InvokeStdFn", 0),
        "real parameter calls on function pointer and std::function params "
        "are collected");
    cg::test::check(
        r,
        !caller_has_any_param_site(store, "UseMat")
            && !caller_has_any_param_site(store, "AddressOnly")
            && !caller_has_any_param_site(store, "CompareOnly")
            && !caller_has_any_param_site(store, "DecltypeOnly")
            && !caller_has_any_param_site(store, "NoexceptOnly")
            && !caller_has_any_param_site(store, "TypeidOnly"),
        "concrete operator(), address-only, dependent operator, decltype, "
        "noexcept and typeid contexts are excluded from parameter-call "
        "sites");

    const auto second = index_fixture(store, "callback_called");
    const std::vector<CallbackEdgeView> again = callback_edge_views(store);

    const bool reindex_same =
        second.failed == 0
        && std::ranges::is_permutation(edges, again, same_callback_edge)
        && std::ranges::all_of(
            again,
            [](const CallbackEdgeView& e) { return e.occurrences == 1; });
    cg::test::check(
        r,
        reindex_same,
        "re-indexing replaces callback edges without growing occurrences");
}

const cg::test::Registrar reg_callback_called{
    "analysis.callback.called_registration",
    &callback_called_registration};

/** @brief 回调观测记录的起点唯一键是否含指定片段。 */
[[nodiscard]]
auto callback_edge_from(const CallbackEdgeView& e, std::string_view caller)
    -> bool
{
    return e.src_key.find(std::format("|{}|", caller)) != std::string::npos;
}

/**
 * @brief 名字在平台名单里的接口按被调声明在不在项目根之外分成两种处理：
 *        项目内声明并定义的同名函数解析成库内符号、回调边只带被调用位；
 *        界外声明的接口不解析、回调边带平台位。
 *
 * @internal 夹具 callback_platform_shadow 的接口声明在项目根之外（sys 目录，
 *           模拟系统头），项目内另有定义了函数体的 fake::EnumWindows。逐调用
 *           者核对调用点的 callee_external、被调解析结果与回调边的来源位；
 *           同一行上一个平台接口调用与一个项目内同名函数调用交付同一个目标
 *           时两个来源位按位或；名单外的界外调用不落调用点、不出边；交付
 *           事实只来自行为来源。重新索引后边逐条相同。
 */
void callback_platform_shadow_semantics(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "callback_platform_shadow/src");
    cg::test::check(
        r,
        sum.failed == 0,
        "callback_platform_shadow indexes cleanly");

    const std::uint32_t called = db::edge_attrs::callback_source_called;
    const std::uint32_t platform = db::edge_attrs::callback_source_platform;

    const std::vector<cg::db::CallSiteRow> lambda_sites =
        call_site_rows_of(store, "install_lambda");
    bool in_project_ok = lambda_sites.size() == 1;
    if (in_project_ok)
    {
        const cg::db::CallSiteRow& row = lambda_sites.front();
        in_project_ok = site_is_resolved_in_project(row);
        if (in_project_ok)
        {
            const auto callee = cg::db::get_symbol(store, *row.callee_id);
            in_project_ok =
                callee && callee->name == "EnumWindows" && callee->ns == "fake";
        }
    }
    cg::test::check(
        r,
        in_project_ok,
        "the in-project same-name function is resolved as the callee and its "
        "site has callee_external 0");

    bool outside_ok = true;
    for (const std::string_view caller :
         {"install_platform", "install_outside"})
    {
        const std::vector<cg::db::CallSiteRow> rows =
            call_site_rows_of(store, caller);
        outside_ok = outside_ok && rows.size() == 1;
        if (rows.size() == 1)
        {
            outside_ok =
                outside_ok && site_is_unresolved_external(rows.front());
        }
    }
    const std::vector<cg::db::CallSiteRow> mixed_sites =
        call_site_rows_of(store, "mixed_install");
    bool mixed_sites_ok = mixed_sites.size() == 2;
    for (const cg::db::CallSiteRow& row : mixed_sites)
    {
        const bool external = row.callee_name == "SetUnhandledExceptionFilter";
        mixed_sites_ok = mixed_sites_ok
                         && (external ? site_is_unresolved_external(row)
                                      : site_is_resolved_in_project(row));
    }
    cg::test::check(
        r,
        outside_ok && mixed_sites_ok
            && call_site_rows_of(store, "not_listed_caller").empty(),
        "listed APIs declared outside the roots keep callee_external 1 and "
        "stay unresolved while the unlisted external call leaves no site");

    const std::vector<CallbackEdgeView> edges = callback_edge_views(store);
    int                                 lambda_edges = 0;
    int                                 platform_edges = 0;
    int                                 mixed_edges = 0;
    bool                                edges_ok = true;
    for (const CallbackEdgeView& e : edges)
    {
        edges_ok = edges_ok && e.confidence == 0.7 && e.occurrences == 1
                   && !callback_edge_from(e, "not_listed_caller");
        if (callback_edge_from(e, "install_lambda"))
        {
            ++lambda_edges;
            edges_ok = edges_ok && e.attrs == called
                       && e.dst_key.find("operator()@L") != std::string::npos;
        }
        else if (
            callback_edge_from(e, "install_platform")
            || callback_edge_from(e, "install_outside"))
        {
            ++platform_edges;
            edges_ok = edges_ok && e.attrs == platform;
        }
        else if (callback_edge_from(e, "mixed_install"))
        {
            ++mixed_edges;
            edges_ok = edges_ok && e.attrs == (platform | called)
                       && e.dst_key.find("|on_crash|") != std::string::npos;
        }
    }
    cg::test::check(
        r,
        edges_ok && lambda_edges == 1 && platform_edges == 2 && mixed_edges == 1
            && edges.size() == 4,
        "the in-project same-name function emits a called-only edge, the "
        "outside declarations emit platform-only edges and the mixed line ORs "
        "both bits on one edge");

    bool facts_ok = true;
    int  facts_from_mixed = 0;
    int  facts_from_lambda = 0;
    for (const db::CallbackHandoffRow& fact :
         store.all_callback_handoff_sites())
    {
        const auto src = cg::db::get_symbol(store, fact.src_id);
        if (!src)
        {
            facts_ok = false;
            continue;
        }
        facts_ok = facts_ok && fact.source_bits == called;
        facts_from_mixed += src->qualified_name == "mixed_install" ? 1 : 0;
        facts_from_lambda += src->qualified_name == "install_lambda" ? 1 : 0;
    }
    cg::test::check(
        r,
        facts_ok && facts_from_mixed == 1 && facts_from_lambda == 1,
        "handoff facts come from the behavior sources only, never from the "
        "platform-only sites");

    const auto second = index_fixture(store, "callback_platform_shadow/src");
    const std::vector<CallbackEdgeView> again = callback_edge_views(store);
    cg::test::check(
        r,
        second.failed == 0
            && std::ranges::is_permutation(edges, again, same_callback_edge),
        "re-indexing the shadow fixture reproduces the same callback edges");
}

const cg::test::Registrar reg_callback_platform_shadow{
    "analysis.callback.platform_shadow_semantics",
    &callback_platform_shadow_semantics};

/**
 * @brief 名单里的名字在项目内只有前置声明时：声明在界内，不是平台接口；也
 *        不被按名字认到项目内另一个同名函数，哪怕那个函数与前置声明在同一个
 *        命名空间里。调用点不解析成库内符号，不出回调边，不出交付事实。项目
 *        内定义了函数体的同名函数照常精确解析。
 *
 * @internal 夹具 callback_self_declared 在翻译单元内前置声明 EnumWindows 与
 *           SetUnhandledExceptionFilter，项目内另有定义了函数体的
 *           fake::EnumWindows，以及全局命名空间里签名不同的 EnumWindows。
 *           界内的名单名字只认精确档：按命名空间尾解析的那一档不看签名，会
 *           把前置声明的调用点认成全局命名空间里那个同名函数。逐调用者核对
 *           调用点的解析结果、回调边的起点与交付事实的起点；有定义的两个同
 *           名函数各出一条只带被调用位的边。
 */
void callback_self_declared_semantics(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "callback_self_declared");
    cg::test::check(
        r,
        sum.failed == 0,
        "callback_self_declared indexes cleanly");

    // 有定义的同名函数：fake::EnumWindows 与前置声明命名空间不同，全局的
    // EnumWindows 与前置声明命名空间相同、签名不同。
    constexpr std::pair<std::string_view, std::string_view> defined[] = {
        {"install_lambda", "fake"},
        {"install_same_ns", ""},
    };
    bool defined_ok = true;
    for (const auto& [caller, ns] : defined)
    {
        const std::vector<cg::db::CallSiteRow> rows =
            call_site_rows_of(store, caller);
        defined_ok = defined_ok && rows.size() == 1;
        if (!defined_ok)
        {
            continue;
        }
        const cg::db::CallSiteRow& row = rows.front();
        defined_ok = site_is_resolved_in_project(row);
        if (defined_ok)
        {
            const auto callee = cg::db::get_symbol(store, *row.callee_id);
            defined_ok =
                callee && callee->name == "EnumWindows" && callee->ns == ns;
        }
    }
    cg::test::check(
        r,
        defined_ok,
        "both in-project same-name functions with a body are resolved as the "
        "callee by the exact tier, the one sharing the forward declaration's "
        "namespace included");

    bool declared_only_ok = true;
    for (const std::string_view caller :
         {"install_platform", "install_outside"})
    {
        const std::vector<cg::db::CallSiteRow> rows =
            call_site_rows_of(store, caller);
        declared_only_ok = declared_only_ok && rows.size() == 1;
        if (rows.size() == 1)
        {
            declared_only_ok =
                declared_only_ok && site_is_unresolved_in_project(rows.front());
        }
    }
    cg::test::check(
        r,
        declared_only_ok,
        "a listed name that is only forward-declared inside the project "
        "stays unresolved instead of being taken for a same-name function, "
        "even one in the same namespace");

    const std::uint32_t called = db::edge_attrs::callback_source_called;
    const std::vector<CallbackEdgeView> edges = callback_edge_views(store);
    int                                 lambda_edges = 0;
    int                                 same_ns_edges = 0;
    int                                 declared_edges = 0;
    bool                                edges_ok = true;
    for (const CallbackEdgeView& e : edges)
    {
        const bool from_lambda = callback_edge_from(e, "install_lambda");
        const bool from_same_ns = callback_edge_from(e, "install_same_ns");
        const bool from_declared = callback_edge_from(e, "install_platform")
                                   || callback_edge_from(e, "install_outside");
        lambda_edges += from_lambda ? 1 : 0;
        same_ns_edges += from_same_ns ? 1 : 0;
        declared_edges += from_declared ? 1 : 0;
        edges_ok = edges_ok && e.confidence == 0.7 && e.occurrences == 1;
        if (from_lambda || from_same_ns)
        {
            edges_ok = edges_ok && e.attrs == called
                       && e.dst_key.find("operator()@L") != std::string::npos;
        }
    }
    cg::test::check(
        r,
        edges_ok && lambda_edges == 1 && same_ns_edges == 1
            && declared_edges == 0 && edges.size() == 2,
        "each in-project same-name function with a body emits one called-only "
        "edge; the forward-declared listed names emit neither a platform edge "
        "nor an edge attributed to either same-name function");

    int  facts = 0;
    int  facts_from_lambda = 0;
    int  facts_from_same_ns = 0;
    bool facts_ok = true;
    for (const db::CallbackHandoffRow& fact :
         store.all_callback_handoff_sites())
    {
        ++facts;
        const auto src = cg::db::get_symbol(store, fact.src_id);
        facts_ok = facts_ok && fact.source_bits == called;
        if (!src)
        {
            facts_ok = false;
            continue;
        }
        facts_from_lambda += src->qualified_name == "install_lambda" ? 1 : 0;
        facts_from_same_ns += src->qualified_name == "install_same_ns" ? 1 : 0;
    }
    cg::test::check(
        r,
        facts_ok && facts == 2 && facts_from_lambda == 1
            && facts_from_same_ns == 1,
        "handoff facts come only from the call sites of the two in-project "
        "definitions, never on behalf of the forward-declared listed names");
}

const cg::test::Registrar reg_callback_self_declared{
    "analysis.callback.self_declared_listed_api",
    &callback_self_declared_semantics};

void callback_reg_ext_targets(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "callback_reg_ext");
    cg::test::check(r, sum.failed == 0, "callback_reg_ext indexes cleanly");

    cg::test::check(
        r,
        site_arg_target_has(
            store,
            "CallLambdaToStdFn",
            "ByValue",
            "operator()@L")
            && site_arg_target_has(
                store,
                "CallLambdaToStdFn",
                "ByValue",
                "|p0"),
        "lambda to std::function by value records its target key");
    cg::test::check(
        r,
        site_arg_target_has(
            store,
            "CallLambdaToStdFn",
            "ByConstRef",
            "operator()@L"),
        "lambda to std::function const ref records its target key");
    cg::test::check(
        r,
        site_arg_target_has(
            store,
            "CallLambdaToStdFn",
            "ByValueStd",
            "operator()@L"),
        "lambda to direct std::function by value records its target key");
    cg::test::check(
        r,
        site_arg_target_has(
            store,
            "CallLambdaToStdFn",
            "ByConstRefStd",
            "operator()@L"),
        "lambda to direct std::function const ref records its target key");

    cg::test::check(
        r,
        site_arg_target_has(store, "CallAddrToStdFn", "ByValue", "FreeTarget"),
        "addr-of function to std::function by value records its target key");
    cg::test::check(
        r,
        site_arg_target_has(
            store,
            "CallAddrToStdFn",
            "ByConstRef",
            "FreeTarget"),
        "addr-of function to std::function const ref records its target key");

    cg::test::check(
        r,
        site_arg_target_has(store, "CallBareToStdFn", "ByValue", "FreeTarget"),
        "bare function to std::function by value records its target key");
    cg::test::check(
        r,
        site_arg_target_has(
            store,
            "CallBareToStdFn",
            "ByConstRef",
            "FreeTarget"),
        "bare function to std::function const ref records its target key");

    cg::test::check(
        r,
        site_arg_target_has(
            store,
            "CallLambdaToFnPtr",
            "FnPtr",
            "operator()@L"),
        "lambda to function pointer parameter records its target key");
    cg::test::check(
        r,
        site_arg_target_has(store, "CallAddrToFnPtr", "FnPtr", "FreeTarget"),
        "addr-of function to function pointer parameter keeps its target key");
    cg::test::check(
        r,
        site_arg_target_has(store, "CallBareToFnPtr", "FnPtr", "FreeTarget"),
        "bare function to function pointer parameter keeps its target key");

    cg::test::check(
        r,
        site_arg_target_has(
            store,
            "CallMoveToStdFn",
            "ByValue",
            "operator()@L"),
        "moved lambda to std::function records its target key");
    cg::test::check(
        r,
        site_arg_target_has(
            store,
            "CallMoveToStdFn",
            "ByConstRef",
            "FreeTarget"),
        "moved function to std::function records its target key");

    cg::test::check(
        r,
        site_arg_target_lacks(store, "CallExplicitToStdFn", "ByValue", "||"),
        "explicit construction form keeps an empty target");
    cg::test::check(
        r,
        site_arg_target_lacks(
            store,
            "CallExplicitBraceToStdFn",
            "ByValue",
            "||"),
        "explicit brace construction form keeps an empty target");
    cg::test::check(
        r,
        site_arg_target_lacks(store, "CallImmediateLambda", "TakeInt", "||"),
        "immediately invoked lambda result is not a function target");
    cg::test::check(
        r,
        site_arg_target_lacks(store, "CallMemberOperator", "TakeInt", "||"),
        "overloaded member operator expression is not a function target");
    cg::test::check(
        r,
        site_arg_target_lacks(store, "CallFreeOperator", "TakeInt", "||"),
        "overloaded free operator expression is not a function target");
    cg::test::check(
        r,
        site_arg_target_lacks(
            store,
            "CallExplicitOperatorPlus",
            "TakeInt",
            "||"),
        "explicit operator+ call is not a function target");
    cg::test::check(
        r,
        site_arg_target_lacks(
            store,
            "CallExplicitOperatorCall",
            "TakeInt",
            "||"),
        "explicit operator() call is not a function target");
    cg::test::check(
        r,
        site_arg_target_lacks(store, "CallNullToFnPtr", "FnPtr", "||"),
        "null function pointer argument keeps an empty target");
    cg::test::check(
        r,
        site_arg_target_lacks(store, "CallExternalTarget", "ByVoid", "||"),
        "out-of-root function target keeps an empty arg target");

    cg::test::check(
        r,
        site_arg_target_lacks(store, "CallWrapperInt", "TakeWrapper", "||"),
        "wrapper constructed from int is not a function target");
    cg::test::check(
        r,
        site_arg_target_lacks(
            store,
            "CallWrapperExplicit",
            "TakeWrapper",
            "||"),
        "explicit wrapper construction is not drilled");
    cg::test::check(
        r,
        site_arg_target_lacks(
            store,
            "CallWrapperImplicit",
            "TakeWrapper",
            "||"),
        "project wrapper implicit construction is not drilled");
    cg::test::check(
        r,
        site_arg_target_lacks(
            store,
            "CallTplWrapperExplicit",
            "TakeTplWrapper",
            "||"),
        "explicit template-wrapper construction is not drilled");
    cg::test::check(
        r,
        site_arg_target_lacks(
            store,
            "CallTplWrapperImplicit",
            "TakeTplWrapper",
            "||"),
        "project template-wrapper implicit construction is not drilled");
    cg::test::check(
        r,
        site_arg_target_lacks(store, "CallPlain", "TakePlain", "||"),
        "plain aggregate construction keeps an empty target");
}

const cg::test::Registrar reg_callback_reg_ext_targets{
    "analysis.callback.reg_ext_targets",
    &callback_reg_ext_targets};

/** @brief 回调形参行为证据观测行（属主键与站点路径已展开）。 */
struct ParamEvidenceView
{
    std::string owner_key;
    std::string inst_usr;
    int         param_index = 0;
    int         mode = 0;
    std::string file;
    int         line = 0;
    int         col = 0;
    std::string related_key;
    int         related_param = -1;
    std::string related_inst_usr;
    std::string entry_file;
    std::string entry_digest;
};

/** @brief 读出全部回调形参行为证据并展开属主键与文件路径。 */
[[nodiscard]]
auto param_evidence_views(db::GraphStore& store)
    -> std::vector<ParamEvidenceView>
{
    std::map<db::FileId, std::string> file_path;
    for (const db::FileRow& f : db::all_files(store))
    {
        file_path.emplace(f.id, f.path);
    }
    std::vector<ParamEvidenceView> out;
    for (const db::CallbackParamEvidenceRow& row :
         store.all_callback_param_evidence())
    {
        const auto owner = db::get_symbol(store, row.owner_id);
        const auto file = file_path.find(row.file_id);
        const auto entry_file = file_path.find(row.entry_file_id);
        out.push_back(
            {.owner_key = owner ? owner->unique_key : std::string{},
             .inst_usr = row.inst_usr,
             .param_index = row.param_index,
             .mode = row.mode,
             .file = file != file_path.end() ? file->second : std::string{},
             .line = row.line,
             .col = row.col,
             .related_key = row.related_key,
             .related_param = row.related_param,
             .related_inst_usr = row.related_inst_usr,
             .entry_file = entry_file != file_path.end() ? entry_file->second
                                                         : std::string{},
             .entry_digest = row.entry_digest});
    }
    return out;
}

/** @brief 证据观测集里是否存在指定属主、形参位与种类的行。 */
[[nodiscard]]
auto has_param_evidence(
    const std::vector<ParamEvidenceView>& views,
    std::string_view                      owner_needle,
    int                                   param_index,
    int                                   mode) -> bool
{
    for (const ParamEvidenceView& v : views)
    {
        if (v.owner_key.find(owner_needle) != std::string::npos
            && v.param_index == param_index && v.mode == mode)
        {
            return true;
        }
    }
    return false;
}

/** @brief 证据观测集里是否存在带解析目标与目标形参位的转交行；要求目标实例
 *         为空时只匹配合适的目标实例为空串的行。 */
[[nodiscard]]
auto has_forward_evidence(
    const std::vector<ParamEvidenceView>& views,
    std::string_view                      owner_needle,
    int                                   param_index,
    std::string_view                      related_needle,
    int                                   related_param,
    bool require_empty_target_instance = false) -> bool
{
    for (const ParamEvidenceView& v : views)
    {
        if (v.owner_key.find(owner_needle) != std::string::npos
            && v.param_index == param_index
            && v.mode == db::callback_param_mode_forwarded
            && v.related_key.find(related_needle) != std::string::npos
            && v.related_param == related_param
            && (!require_empty_target_instance || v.related_inst_usr.empty()))
        {
            return true;
        }
    }
    return false;
}

/** @brief 证据观测集里是否存在目标未解析的转交行（空目标键与负一形参位）。 */
[[nodiscard]]
auto has_unresolved_forward(
    const std::vector<ParamEvidenceView>& views,
    std::string_view                      owner_needle,
    int                                   param_index) -> bool
{
    for (const ParamEvidenceView& v : views)
    {
        if (v.owner_key.find(owner_needle) != std::string::npos
            && v.param_index == param_index
            && v.mode == db::callback_param_mode_forwarded
            && v.related_key.empty() && v.related_param == -1)
        {
            return true;
        }
    }
    return false;
}

/** @brief 证据观测集里是否存在指定属主的任一行（任意形参位与种类）。 */
[[nodiscard]]
auto has_any_evidence_for(
    const std::vector<ParamEvidenceView>& views,
    std::string_view                      owner_needle) -> bool
{
    for (const ParamEvidenceView& v : views)
    {
        if (v.owner_key.find(owner_needle) != std::string::npos)
        {
            return true;
        }
    }
    return false;
}

/** @brief 指向指定属主、形参位与种类的全部证据观测行。 */
[[nodiscard]]
auto evidence_rows_for(
    const std::vector<ParamEvidenceView>& views,
    std::string_view                      owner_needle,
    int                                   param_index,
    int mode) -> std::vector<const ParamEvidenceView*>
{
    std::vector<const ParamEvidenceView*> out;
    for (const ParamEvidenceView& v : views)
    {
        if (v.owner_key.find(owner_needle) != std::string::npos
            && v.param_index == param_index && v.mode == mode)
        {
            out.push_back(&v);
        }
    }
    return out;
}

/** @brief 指向指定属主、形参位与种类且带来源实例编号的证据观测行。 */
[[nodiscard]]
auto instance_evidence_rows_for(
    const std::vector<ParamEvidenceView>& views,
    std::string_view                      owner_needle,
    int                                   param_index,
    int mode) -> std::vector<const ParamEvidenceView*>
{
    std::vector<const ParamEvidenceView*> out;
    for (const ParamEvidenceView* v :
         evidence_rows_for(views, owner_needle, param_index, mode))
    {
        if (!v->inst_usr.empty())
        {
            out.push_back(v);
        }
    }
    return out;
}

/** @brief 满足起点/终点片段与来源位的回调边条数（attrs 精确相等）。 */
[[nodiscard]]
auto count_callback_edges(
    const std::vector<CallbackEdgeView>& edges,
    std::string_view                     src_needle,
    std::string_view                     dst_needle,
    std::uint32_t                        attrs) -> int
{
    int count = 0;
    for (const CallbackEdgeView& e : edges)
    {
        if (e.src_key.find(src_needle) != std::string::npos
            && e.dst_key.find(dst_needle) != std::string::npos
            && e.attrs == attrs)
        {
            ++count;
        }
    }
    return count;
}

/** @brief 指定起点片段是否有任意回调边。 */
[[nodiscard]]
auto has_callback_edge_from(
    const std::vector<CallbackEdgeView>& edges,
    std::string_view                     src_needle) -> bool
{
    for (const CallbackEdgeView& e : edges)
    {
        if (e.src_key.find(src_needle) != std::string::npos)
        {
            return true;
        }
    }
    return false;
}

/** @brief 证据观测集的多重签名（用于两次索引结果逐行对账）。 */
[[nodiscard]]
auto param_evidence_signatures(const std::vector<ParamEvidenceView>& views)
    -> std::vector<std::string>
{
    std::vector<std::string> out;
    out.reserve(views.size());
    for (const ParamEvidenceView& v : views)
    {
        out.push_back(
            std::format(
                "{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}",
                v.owner_key,
                v.inst_usr,
                v.param_index,
                v.mode,
                v.file,
                v.line,
                v.col,
                v.related_key,
                v.related_param,
                v.related_inst_usr,
                v.entry_digest));
    }
    std::ranges::sort(out);
    return out;
}

void callback_param_evidence_collection(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "callback_evidence");
    cg::test::check(
        r,
        sum.failed == 0,
        "callback_evidence fixture indexes cleanly");
    const int stored = db::callback_param_mode_stored;
    const int forwarded = db::callback_param_mode_forwarded;
    const std::vector<ParamEvidenceView> views = param_evidence_views(store);
    cg::test::check(
        r,
        !views.empty(),
        "callback parameter evidence rows are stored");

    cg::test::check(
        r,
        has_param_evidence(views, "|store_assign|", 0, stored)
            && has_param_evidence(views, "|store_copy|", 0, stored),
        "assignment to a function-wrapper field records stored evidence");
    cg::test::check(
        r,
        has_param_evidence(views, "|InitStore|", 0, stored)
            && has_param_evidence(views, "|Holder|", 0, stored),
        "constructor initializer list records stored evidence");
    cg::test::check(
        r,
        has_param_evidence(views, "|store_index|", 1, stored)
            && has_param_evidence(views, "|store_push|", 0, stored)
            && has_param_evidence(views, "|store_assign_fill|", 1, stored),
        "container index assignment, push_back and assign record stored "
        "evidence at the callable parameter's slot");
    cg::test::check(
        r,
        has_param_evidence(views, "|store_param_push|", 1, stored)
            && has_param_evidence(views, "|store_param_index|", 2, stored),
        "container writes through container parameters record stored "
        "evidence");
    cg::test::check(
        r,
        !has_param_evidence(views, "|store_param_push|", 0, stored)
            && !has_param_evidence(views, "|store_param_index|", 0, stored)
            && !has_param_evidence(views, "|store_param_index|", 1, stored),
        "non-callable container parameters produce no stored evidence");
    cg::test::check(
        r,
        has_param_evidence(views, "|enqueue|", 1, stored),
        "nested container element write records stored evidence");
    cg::test::check(
        r,
        has_param_evidence(views, "|store_global|", 0, stored)
            && has_param_evidence(views, "|store_member_local|", 0, stored)
            && has_param_evidence(views, "|store_fp|", 0, stored),
        "global slot, local structure field and function-pointer field "
        "assignments record stored evidence");
    cg::test::check(
        r,
        has_param_evidence(views, "|store_aggregate_cb|", 0, stored)
            && has_param_evidence(views, "|store_aggregate_fp|", 0, stored)
            && has_param_evidence(views, "|store_notify_brace|", 0, stored),
        "aggregate initialization and braced assignment record stored "
        "evidence for callable parameters");
    cg::test::check(
        r,
        !has_param_evidence(views, "|store_aggregate_cb|", 1, stored)
            && !has_param_evidence(views, "|store_aggregate_fp|", 1, stored)
            && !has_param_evidence(views, "|store_notify_brace|", 1, stored),
        "context pointer parameters adjacent to callbacks emit no evidence");
    cg::test::check(
        r,
        has_param_evidence(views, "|store_capture_queue|", 0, stored)
            && has_param_evidence(views, "|store_thread|", 0, stored),
        "lambda capture handed to a queue or thread records stored "
        "evidence");

    cg::test::check(
        r,
        has_forward_evidence(views, "|forward_known|", 0, "|sink_known|", 0)
            && has_forward_evidence(views, "|forward_ctor|", 0, "|Holder|", 0),
        "forwarding a parameter to a resolved callee or constructor records "
        "its target key and formal parameter index");
    cg::test::check(
        r,
        has_unresolved_forward(views, "|forward_unknown|", 0),
        "forwarding to an unresolved target leaves an empty target key and "
        "minus one parameter index");
    cg::test::check(
        r,
        has_forward_evidence(
            views,
            "|template_forward_known|",
            0,
            "|sink_known|",
            0),
        "template instance body forwarding records evidence under the "
        "primary template key");
    cg::test::check(
        r,
        has_forward_evidence(views, "|forward_plain|", 0, "|sink_known|", 0),
        "plain parameter forwarding resolves to the callee and parameter "
        "index");
    cg::test::check(
        r,
        !has_any_evidence_for(views, "|template_forward_unknown|"),
        "template type parameter forwarded to an unresolved target emits no "
        "evidence");
    cg::test::check(
        r,
        !has_any_evidence_for(views, "|pass_tag_by_val|")
            && !has_any_evidence_for(views, "|pass_tag_by_move|"),
        "concrete tag parameters handed by value or move into a call keep no "
        "implicit copy or move constructor evidence rows");
    cg::test::check(
        r,
        has_forward_evidence(views, "|post_dep|", 1, "|DepHandler|reg|", 0)
            && !has_unresolved_forward(views, "|post_dep|", 1),
        "free function template with a dependent receiver records the "
        "resolved target only from the instance body");
    cg::test::check(
        r,
        has_forward_evidence(
            views,
            "|forward_to_spec|",
            0,
            "|spec_target_fn|",
            1,
            true),
        "forwarding to a defined explicit specialization resolves the "
        "specialization's own key and parameter index without a target "
        "instance id");
    const std::vector<const ParamEvidenceView*> spec_undef_rows =
        evidence_rows_for(views, "|forward_to_spec_undef|", 0, forwarded);
    cg::test::check(
        r,
        spec_undef_rows.size() == 1 && spec_undef_rows[0]->related_key.empty()
            && spec_undef_rows[0]->related_param == -1
            && spec_undef_rows[0]->related_inst_usr.empty()
            && !has_forward_evidence(
                views,
                "|forward_to_spec_undef|",
                0,
                "|spec_undef_target|",
                1)
            && has_unresolved_forward(views, "|forward_to_spec_undef|", 0),
        "forwarding to a definition-less explicit specialization leaves one "
        "unresolved row with empty target identity instead of folding to the "
        "primary template");
    cg::test::check(
        r,
        has_param_evidence(views, "|OnExitBrace|", 0, stored)
            && has_param_evidence(views, "|CtorTemplateGuard|", 0, stored)
            && has_param_evidence(views, "|make_apply|", 0, stored),
        "dependent forward calls in template constructors and aggregate "
        "initialization record stored evidence");
    cg::test::check(
        r,
        has_unresolved_forward(views, "|TemplateCtorForward|", 0)
            && has_unresolved_forward(views, "|TemplateMethodForward|", 0)
            && has_unresolved_forward(views, "|CtorTemplateForward|", 0),
        "class template constructors and member functions forwarding "
        "explicit callable parameters to unresolved targets keep empty "
        "target keys");
    cg::test::check(
        r,
        !has_any_evidence_for(views, "|unevaluated_only|"),
        "decltype contexts emit no stored or forwarded evidence");

    cg::test::check(
        r,
        !has_any_evidence_for(views, "|store_int|")
            && !has_any_evidence_for(views, "|store_local_only|")
            && !has_any_evidence_for(views, "|address_only|")
            && !has_any_evidence_for(views, "|pass_int|"),
        "non-callable parameters, local variables, address-only uses and "
        "plain scalar calls emit no evidence");
    cg::test::check(
        r,
        !has_any_evidence_for(views, "|assign_container_param|")
            && !has_any_evidence_for(views, "|forward_container_param|")
            && !has_any_evidence_for(views, "|sink_container|"),
        "container parameters whose element type is callable emit no "
        "evidence when stored into a field or forwarded");

    bool modes_and_defaults_ok = true;
    bool entry_trace_ok = true;
    for (const ParamEvidenceView& v : views)
    {
        if (v.mode != stored && v.mode != forwarded)
        {
            modes_and_defaults_ok = false;
        }
        if (v.mode == stored
            && (!v.related_key.empty() || v.related_param != -1
                || !v.related_inst_usr.empty()))
        {
            modes_and_defaults_ok = false;
        }
        if (v.entry_digest.empty() || v.entry_file.empty()
            || v.entry_file.find("callback_evidence") == std::string::npos
            || v.line <= 0 || v.col < 0 || v.file.empty())
        {
            entry_trace_ok = false;
        }
    }
    cg::test::check(
        r,
        modes_and_defaults_ok,
        "evidence modes stay in the closed enum and stored rows keep empty "
        "related defaults");
    cg::test::check(
        r,
        entry_trace_ok,
        "every evidence row carries site coordinates and traces back to its "
        "contributing entry main file and digest");

    const std::vector<std::string> before = param_evidence_signatures(views);
    const auto again = index_fixture(store, "callback_evidence");
    const std::vector<ParamEvidenceView> views_again =
        param_evidence_views(store);
    cg::test::check(
        r,
        again.failed == 0 && param_evidence_signatures(views_again) == before,
        "re-indexing replaces per-entry evidence without duplicating rows");
}

const cg::test::Registrar reg_callback_param_evidence_collection{
    "analysis.callback.param_evidence_collection",
    &callback_param_evidence_collection};

/**
 * @brief 模板实例证据按实例归属：同一模板双实例并存、模板转交模板时按
 *        目标实例匹配，以及边发射按调用点实际实例取模式。
 */
void callback_param_evidence_instance_attribution(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "callback_evidence");
    cg::test::check(
        r,
        sum.failed == 0,
        "callback_evidence fixture indexes cleanly for instance attribution");
    const int           forwarded = db::callback_param_mode_forwarded;
    const std::uint32_t forwarded_source =
        db::edge_attrs::callback_source_forwarded;
    const std::vector<ParamEvidenceView> views = param_evidence_views(store);

    const std::vector<const ParamEvidenceView*> overload_rows =
        evidence_rows_for(views, "|dispatch_overload|", 1, forwarded);
    bool overload_rows_ok = overload_rows.size() == 2;
    if (overload_rows_ok)
    {
        const ParamEvidenceView& a = *overload_rows[0];
        const ParamEvidenceView& b = *overload_rows[1];
        overload_rows_ok =
            !a.inst_usr.empty() && !b.inst_usr.empty()
            && a.inst_usr != b.inst_usr
            && a.related_key.find("|impl_overload|") != std::string::npos
            && b.related_key.find("|impl_overload|") != std::string::npos
            && a.related_key != b.related_key && a.related_param == 1
            && b.related_param == 1 && a.related_inst_usr.empty()
            && b.related_inst_usr.empty();
    }
    cg::test::check(
        r,
        overload_rows_ok,
        "both template instantiations keep their own forwarding evidence row "
        "with distinct instance and overload target keys");

    const std::vector<CallbackEdgeView> edges = callback_edge_views(store);
    cg::test::check(
        r,
        count_callback_edges(
            edges,
            "|instantiate_overload_a|",
            "operator()@L",
            forwarded_source)
                == 1
            && !has_callback_edge_from(edges, "|instantiate_overload_b|")
            && count_callback_edges(
                   edges,
                   "|instantiate_overload_same_line|",
                   "operator()@L",
                   forwarded_source)
                   == 1,
        "the TagA instantiation call site emits one forwarded callback edge "
        "while the TagB instantiation emits none and the same-line TagA call "
        "site emits one");

    const ParamEvidenceView* tag_a_row = nullptr;
    const ParamEvidenceView* tag_b_row = nullptr;
    for (const ParamEvidenceView* row : overload_rows)
    {
        if (row->inst_usr.find("TagA") != std::string::npos)
        {
            tag_a_row = row;
        }
        else
        {
            tag_b_row = row;
        }
    }

    // 同一行两个调用、不同实例：只有 TagA 事实行，TagB 零行；边一条；溯源按边的
    // 自然键只返回 TagA 证据。
    const std::vector<db::EdgeRow> reg_edges =
        db::edges_of_type(store, db::EdgeType::CallbackReg);
    const db::EdgeRow* same_line_edge = nullptr;
    for (const db::EdgeRow& edge : reg_edges)
    {
        const auto src = db::get_symbol(store, edge.src);
        if (src.has_value()
            && src->qualified_name == "instantiate_overload_same_line")
        {
            same_line_edge = &edge;
        }
    }
    int                                 same_line_edge_count = 0;
    std::vector<db::CallbackHandoffRow> same_line_facts;
    if (same_line_edge != nullptr)
    {
        for (const db::EdgeRow& edge : reg_edges)
        {
            same_line_edge_count += edge.src == same_line_edge->src ? 1 : 0;
        }
        for (const db::CallbackHandoffRow& fact :
             store.all_callback_handoff_sites())
        {
            if (fact.src_id == same_line_edge->src)
            {
                same_line_facts.push_back(fact);
            }
        }
    }
    // TagA 调用是同一行里列号最小的那个 dispatch_overload 调用点。
    int tag_a_col = -1;
    for (const db::CallSiteRow& site :
         call_site_rows_of(store, "instantiate_overload_same_line"))
    {
        if (site.callee_name == "dispatch_overload"
            && (tag_a_col < 0 || site.col < tag_a_col))
        {
            tag_a_col = site.col;
        }
    }
    bool facts_ok = same_line_edge != nullptr && same_line_facts.size() == 1
                    && tag_a_row != nullptr && tag_b_row != nullptr;
    if (facts_ok)
    {
        const db::CallbackHandoffRow& fact = same_line_facts.front();
        facts_ok = fact.inst_usr == tag_a_row->inst_usr
                   && fact.inst_usr != tag_b_row->inst_usr
                   && fact.dst_id == same_line_edge->dst
                   && fact.site_file_id == same_line_edge->site_file
                   && fact.site_line == same_line_edge->site_line
                   && fact.site_col == tag_a_col && fact.param_index == 1
                   && fact.source_bits == forwarded_source
                   && same_line_edge_count == 1
                   && same_line_edge->attrs == forwarded_source;
    }
    cg::test::check(
        r,
        facts_ok,
        "of two same-line call sites only the TagA instantiation leaves a "
        "handoff fact row (at its own call site column) and one edge");
    std::vector<db::CallbackParamEvidenceRow> same_line_rows;
    if (same_line_edge != nullptr)
    {
        same_line_rows = store.callback_handoff_evidence(
            same_line_edge->src,
            same_line_edge->dst,
            same_line_edge->site_file,
            same_line_edge->site_line);
    }
    cg::test::check(
        r,
        same_line_rows.size() == 1 && tag_a_row != nullptr
            && tag_b_row != nullptr
            && same_line_rows.front().inst_usr == tag_a_row->inst_usr
            && same_line_rows.front().related_key == tag_a_row->related_key
            && same_line_rows.front().inst_usr != tag_b_row->inst_usr,
        "provenance by the edge's natural key shows only the evidence of the "
        "call site's instantiation");

    const std::vector<const ParamEvidenceView*> outer_rows =
        instance_evidence_rows_for(
            views,
            "|outer_template_relay|",
            1,
            forwarded);
    bool outer_rows_ok = outer_rows.size() == 2;
    if (outer_rows_ok)
    {
        const ParamEvidenceView& a = *outer_rows[0];
        const ParamEvidenceView& b = *outer_rows[1];
        outer_rows_ok =
            a.inst_usr != b.inst_usr
            && a.related_key.find("|inner_template_relay|") != std::string::npos
            && b.related_key.find("|inner_template_relay|") != std::string::npos
            && a.related_param == 1 && b.related_param == 1
            && !a.related_inst_usr.empty() && !b.related_inst_usr.empty()
            && a.related_inst_usr != b.related_inst_usr;
    }
    cg::test::check(
        r,
        outer_rows_ok,
        "outer template instances record distinct target instance ids when "
        "forwarding to another template's matching instance");

    const std::vector<const ParamEvidenceView*> inner_rows =
        instance_evidence_rows_for(
            views,
            "|inner_template_relay|",
            1,
            forwarded);
    bool inner_rows_ok = inner_rows.size() == 2;
    if (inner_rows_ok)
    {
        const ParamEvidenceView& a = *inner_rows[0];
        const ParamEvidenceView& b = *inner_rows[1];
        inner_rows_ok =
            a.inst_usr != b.inst_usr
            && a.related_key.find("|relay_target|") != std::string::npos
            && b.related_key.find("|relay_target|") != std::string::npos
            && a.related_key != b.related_key && a.related_param == 1
            && b.related_param == 1 && a.related_inst_usr.empty()
            && b.related_inst_usr.empty();
    }
    cg::test::check(
        r,
        inner_rows_ok,
        "inner template instance rows keep their own forwarding targets and "
        "empty target instance ids for non-template overloads");

    cg::test::check(
        r,
        !has_callback_edge_from(edges, "|instantiate_outer_relay_a|")
            && count_callback_edges(
                   edges,
                   "|instantiate_outer_relay_b|",
                   "operator()@L",
                   forwarded_source)
                   == 1,
        "forwarding closure matches the inner template instance by target "
        "instance id and emits an edge only for the calling TagB "
        "instantiation");
}

const cg::test::Registrar reg_callback_param_evidence_instance_attribution{
    "analysis.callback.param_evidence_instance_attribution",
    &callback_param_evidence_instance_attribution};

/**
 * @brief 回调交付事实的多重签名（两次索引结果逐行对账）：端点与接收方为符号
 *        唯一键文本，站点文件为编号，整体升序。
 */
[[nodiscard]]
auto handoff_fact_signatures(cg::db::GraphStore& store)
    -> std::vector<std::string>
{
    const auto               key_of = symbol_keys(store);
    std::vector<std::string> out;
    for (const cg::db::CallbackHandoffRow& row :
         store.all_callback_handoff_sites())
    {
        out.push_back(
            std::format(
                "{}|{}|{}|{}:{}:{}|p{}|{}|{}",
                key_of.at(row.src_id),
                key_of.at(row.dst_id),
                key_of.at(row.callee_id),
                row.site_file_id,
                row.site_line,
                row.site_col,
                row.param_index,
                row.inst_usr,
                row.source_bits));
    }
    std::ranges::sort(out);
    return out;
}

/** @brief 按回调注册边自然键折叠的来源位表：键为（起点、目标、文件、行）。 */
using FoldedCallbackBits = std::map<
    std::tuple<cg::db::SymId, cg::db::SymId, cg::db::FileId, int>,
    std::uint32_t>;

/** @brief 交付事实按边自然键分组、来源位按位或。 */
[[nodiscard]]
auto fold_handoff_bits(const std::vector<cg::db::CallbackHandoffRow>& facts)
    -> FoldedCallbackBits
{
    FoldedCallbackBits out;
    for (const cg::db::CallbackHandoffRow& fact : facts)
    {
        out[{fact.src_id, fact.dst_id, fact.site_file_id, fact.site_line}] |=
            fact.source_bits;
    }
    return out;
}

/** @brief 行为来源的回调边集合（来源位去掉平台位）。 */
[[nodiscard]]
auto behavior_callback_edge_bits(cg::db::GraphStore& store)
    -> FoldedCallbackBits
{
    FoldedCallbackBits      out;
    constexpr std::uint32_t behavior =
        cg::db::edge_attrs::callback_source_called
        | cg::db::edge_attrs::callback_source_stored
        | cg::db::edge_attrs::callback_source_forwarded;
    for (const cg::db::EdgeRow& edge :
         cg::db::edges_of_type(store, cg::db::EdgeType::CallbackReg))
    {
        if ((edge.attrs & behavior) != 0)
        {
            out[{edge.src, edge.dst, edge.site_file, edge.site_line}] =
                edge.attrs & behavior;
        }
    }
    return out;
}

/**
 * @brief 行为来源的回调注册边是交付事实的行粒度投影。
 *
 * @internal 对 callback_evidence 与 callback_closure 两个夹具：事实表按（起点、
 *           目标、文件、行）分组、来源位按位或之后，与去掉平台位的回调边集合逐
 *           键相等；每个事实行都带行为来源位、不带平台位，并能按（调用者、站点
 *           坐标、接收方）回到一行调用点；重新索引后事实表逐行相同。纯平台来源
 *           的夹具 callback_reg 上回调边只带平台位、事实表为空。
 */
void callback_handoff_projects_to_edges(R& r)
{
    constexpr std::uint32_t platform =
        cg::db::edge_attrs::callback_source_platform;
    for (const std::string_view fixture_name :
         {"callback_evidence", "callback_closure"})
    {
        db::GraphStore store{":memory:"};
        const auto     sum = index_fixture(store, fixture_name);
        cg::test::check(
            r,
            sum.failed == 0,
            std::format("{} fixture indexes cleanly", fixture_name));
        const std::vector<db::CallbackHandoffRow> facts =
            store.all_callback_handoff_sites();
        cg::test::check(
            r,
            !facts.empty(),
            std::format(
                "{} fixture stores callback handoff facts",
                fixture_name));
        cg::test::check(
            r,
            fold_handoff_bits(facts) == behavior_callback_edge_bits(store),
            std::format(
                "{}: behavior callback_reg edges are exactly the handoff "
                "facts folded by natural key with ORed source bits",
                fixture_name));
        std::set<
            std::tuple<cg::db::SymId, cg::db::FileId, int, int, cg::db::SymId>>
            sites;
        for (const cg::db::CallSiteRow& row : store.all_call_sites())
        {
            if (row.callee_id.has_value())
            {
                sites.emplace(
                    row.caller_id,
                    row.file_id,
                    row.line,
                    row.col,
                    *row.callee_id);
            }
        }
        bool facts_ok = true;
        for (const db::CallbackHandoffRow& fact : facts)
        {
            facts_ok = facts_ok && fact.source_bits != 0
                       && (fact.source_bits & platform) == 0
                       && (fact.source_bits
                           & ~cg::db::edge_attrs::callback_source_mask)
                              == 0
                       && sites.contains(
                           {fact.src_id,
                            fact.site_file_id,
                            fact.site_line,
                            fact.site_col,
                            fact.callee_id});
        }
        cg::test::check(
            r,
            facts_ok,
            std::format(
                "{}: every handoff fact carries behavior bits only and maps "
                "back to one call site by caller, coordinates and callee",
                fixture_name));
        const std::vector<std::string> before = handoff_fact_signatures(store);
        const auto again = index_fixture(store, fixture_name);
        cg::test::check(
            r,
            again.failed == 0 && handoff_fact_signatures(store) == before,
            std::format(
                "{}: re-indexing rewrites the handoff facts without residual "
                "rows",
                fixture_name));
    }
    // 纯平台来源的夹具：回调边只带平台位，事实表为空（平台来源的事实本来
    // 就在调用点表的被调名、被调是否声明在界外与实参目标里，不另存）。
    {
        db::GraphStore store{":memory:"};
        const auto     sum = index_fixture(store, "callback_reg");
        cg::test::check(
            r,
            sum.failed == 0,
            "callback_reg fixture indexes cleanly");
        const std::vector<CallbackEdgeView> edges = callback_edge_views(store);
        bool                                platform_only = !edges.empty();
        for (const CallbackEdgeView& edge : edges)
        {
            platform_only = platform_only && edge.attrs == platform;
        }
        cg::test::check(
            r,
            platform_only,
            "callback_reg fixture emits callback_reg edges with the "
            "platform bit only");
        cg::test::check(
            r,
            store.all_callback_handoff_sites().empty(),
            "platform-only callback_reg edges write no handoff facts");
    }
}

const cg::test::Registrar reg_callback_handoff_projection{
    "analysis.callback.handoff_projects_to_edges",
    &callback_handoff_projects_to_edges};

/** @brief 槽终态观测行（属主键、变量名与类型集文本）。 */
struct SlotTypeView
{
    std::string owner_key;
    std::string var_name;
    std::string type_text;
};

/** @brief 读出全部槽终态并展开属主与变量名文本。 */
[[nodiscard]]
auto analysis_slot_views(db::GraphStore& store) -> std::vector<SlotTypeView>
{
    std::vector<SlotTypeView> out;
    for (const db::AnalysisSlotRow& row : store.all_analysis_slots())
    {
        out.push_back(
            {.owner_key = store.str_of(row.id.owner),
             .var_name = store.str_of(row.id.var),
             .type_text = store.type_set_text(row.type_ids)});
    }
    return out;
}

/** @brief 文本里函数/方法目标键的出现次数。 */
[[nodiscard]]
auto count_function_targets(std::string_view text) -> std::size_t
{
    std::size_t count = 0;
    for (std::size_t pos = 0;
         (pos = text.find("function||", pos)) != std::string_view::npos;
         pos += 10)
    {
        ++count;
    }
    for (std::size_t pos = 0;
         (pos = text.find("method|", pos)) != std::string_view::npos;
         pos += 7)
    {
        ++count;
    }
    return count;
}

/** @brief 指定属主片段与变量名的槽类型集文本；未找到为空串。 */
[[nodiscard]]
auto slot_type_text(
    const std::vector<SlotTypeView>& views,
    std::string_view                 owner_needle,
    std::string_view                 var_name) -> std::string
{
    for (const SlotTypeView& v : views)
    {
        if (v.owner_key.find(owner_needle) != std::string::npos
            && v.var_name == var_name)
        {
            return v.type_text;
        }
    }
    return {};
}

/** @brief 指定槽是否含恰好 count 个函数/方法目标键。 */
[[nodiscard]]
auto slot_has_function_count(
    const std::vector<SlotTypeView>& views,
    std::string_view                 owner_needle,
    std::string_view                 var_name,
    std::size_t                      count) -> bool
{
    const std::string text = slot_type_text(views, owner_needle, var_name);
    return !text.empty() && count_function_targets(text) == count;
}

/** @brief 指定调用点某实参位的变量锚点族（裸名/字段/全局/容器）。 */
[[nodiscard]]
auto caller_arg_var(
    cg::db::GraphStore& store,
    std::string_view    caller,
    std::string_view    callee,
    std::size_t         ordinal) -> std::string
{
    const auto site = site_named(store, caller, callee);
    if (!site.has_value())
    {
        return {};
    }
    const std::vector<std::string> vars =
        cg::analysis::parse_string_array(site->arg_vars);
    if (ordinal >= vars.size())
    {
        return {};
    }
    return vars[ordinal];
}

/** @brief 回调目标键中转：槽终态与调用点锚点可读目标。 */
void callback_relay_delivery(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "callback_relay");
    cg::test::check(r, sum.failed == 0, "callback_relay indexes cleanly");
    const std::vector<SlotTypeView> views = analysis_slot_views(store);

    cg::test::check(
        r,
        slot_has_function_count(views, "|sink_plain|", "cb", 1)
            && slot_has_function_count(views, "|local_relay|", "a", 1)
            && slot_has_function_count(views, "|local_relay|", "b", 1)
            && slot_has_function_count(views, "|local_relay|", "c", 1)
            && slot_has_function_count(views, "|local_relay|", "d", 1)
            && slot_has_function_count(views, "|local_relay|", "e", 1)
            && slot_has_function_count(views, "|local_relay|", "f", 1)
            && slot_type_text(views, "|local_relay|", "c")
                   == slot_type_text(views, "|local_relay|", "d")
            && slot_type_text(views, "|local_relay|", "e")
                   == slot_type_text(views, "|local_relay|", "f"),
        "direct, initialized, reassigned, moved and copied local callback "
        "slots receive the lambda target");

    cg::test::check(
        r,
        slot_has_function_count(views, "|closure_var_relay|", "init_taken", 1)
            && slot_has_function_count(
                views,
                "|closure_var_relay|",
                "copy_taken",
                1)
            && slot_has_function_count(
                views,
                "|closure_var_relay|",
                "move_taken",
                1)
            && slot_has_function_count(
                views,
                "|ClosureContainerStore|",
                "#elem:items_",
                1)
            && slot_has_function_count(
                views,
                "|g_closure_vec|",
                "#elem:g_closure_vec",
                1),
        "lambda closure variables carried through initialization, copy, "
        "move, field containers and global containers keep their target in "
        "the receiving slots");

    cg::test::check(
        r,
        slot_has_function_count(views, "|FieldRelay|", "cb_", 4)
            && slot_has_function_count(views, "|CtorLambdaRelay|", "cb_", 1)
            && slot_has_function_count(views, "|FpFieldRelay|", "fn_", 1)
            && slot_type_text(views, "|FpFieldRelay|", "fn_").find("fp_target")
                   != std::string::npos,
        "constructor initializer lists, field assignments and function "
        "pointer fields receive lambda and function targets");

    cg::test::check(
        r,
        slot_has_function_count(views, "|ContainerRelay|", "#elem:vec_", 2)
            && slot_has_function_count(
                views,
                "|ContainerRelay|",
                "#elem:routes_",
                2)
            && slot_has_function_count(
                views,
                "|ContainerRelay|",
                "#elem:assigned_",
                1)
            && slot_has_function_count(
                views,
                "|AliasContainer|",
                "#elem:items_",
                1)
            && slot_has_function_count(
                views,
                "|put_container_param|",
                "#elem:out",
                1)
            && !slot_type_text(views, "|sink_elem|", "cb").empty(),
        "container element slots receive lambda targets from lambda writes, "
        "parameter writes, fill writes and container parameters");

    cg::test::check(
        r,
        slot_has_function_count(views, "|g_relay_cb|", "g_relay_cb", 2)
            && slot_has_function_count(
                views,
                "|g_relay_map|",
                "#elem:g_relay_map",
                1)
            && slot_has_function_count(
                views,
                "|g_relay_vec|",
                "#elem:g_relay_vec",
                4)
            && slot_has_function_count(
                views,
                "|g_relay_copy|",
                "#elem:g_relay_copy",
                1)
            && slot_has_function_count(views, "|run_global_range|", "item", 4)
            && slot_has_function_count(views, "|relay_param|", "cb", 1)
            && slot_has_function_count(views, "|plain_relay|", "cb", 1)
            && slot_has_function_count(views, "|register_relay|", "cb", 1)
            && slot_has_function_count(views, "|tpl_relay|", "f", 1),
        "global slots, parameter pass-through and template wrapper parameter "
        "slots receive the lambda target");

    cg::test::check(
        r,
        slot_has_function_count(views, "|make_lambda|", "#ret", 1)
            && slot_has_function_count(views, "|make_from_local|", "#ret", 1)
            && !slot_type_text(views, "|make_from_param|", "#ret").empty()
            && slot_has_function_count(views, "|use_factory|", "f", 1)
            && slot_has_function_count(views, "|use_factory|", "h", 1)
            && !slot_type_text(views, "|sink_factory|", "cb").empty(),
        "factory return slots and factory-result consumers receive lambda "
        "targets");

    const std::vector<ParamEvidenceView> evs = param_evidence_views(store);
    cg::test::check(
        r,
        has_forward_evidence(evs, "|tpl_relay|", 0, "|register_relay|", 0),
        "template wrapper forwards its parameter target to the inner "
        "registration call");

    cg::test::check(
        r,
        caller_arg_var(store, "ContainerRelay::use_vec", "sink_elem", 0)
                    .find("#elem:vec_")
                != std::string::npos
            && caller_arg_var(store, "ContainerRelay::use_map", "sink_elem", 0)
                       .find("#elem:routes_")
                   != std::string::npos
            && caller_arg_var(store, "FieldRelay::use", "sink_field", 0)
                       .find("cb_")
                   != std::string::npos
            && caller_arg_var(store, "use_global", "sink_global", 0)
                       .find("@gvar|")
                   != std::string::npos
            && caller_arg_var(store, "use_global_map", "sink_global", 0)
                       .find("#elem:g_relay_map")
                   != std::string::npos
            && caller_arg_var(store, "use_global_vec", "sink_elem", 0)
                       .find("#elem:g_relay_vec")
                   != std::string::npos,
        "call argument anchors expose container element, field and global "
        "slots to the connection stage");

    int  local_relay_sites = 0;
    bool local_vars_ok = true;
    for (const cg::db::CallSiteRow& row :
         call_site_rows_of(store, "local_relay"))
    {
        if (row.callee_name != "sink_known")
        {
            continue;
        }
        ++local_relay_sites;
        const std::vector<std::string> vars =
            cg::analysis::parse_string_array(row.arg_vars);
        if (vars.empty() || vars[0].empty())
        {
            local_vars_ok = false;
            continue;
        }
        local_vars_ok = local_vars_ok
                        && (vars[0] == "a" || vars[0] == "b" || vars[0] == "d"
                            || vars[0] == "f");
    }
    cg::test::check(
        r,
        local_relay_sites == 4 && local_vars_ok,
        "local callback variable arguments keep their slot anchor");

    bool factory_arg_call_key = false;
    if (const auto site =
            site_named(store, "use_factory_direct", "sink_factory");
        site.has_value())
    {
        const std::vector<std::string> keys =
            cg::analysis::parse_string_array(site->arg_call_keys);
        factory_arg_call_key =
            keys.size() == 1
            && keys[0].find("make_lambda") != std::string::npos;
    }
    cg::test::check(
        r,
        factory_arg_call_key,
        "factory-result argument exposes its return-slot key to the "
        "connection stage");
}

const cg::test::Registrar reg_callback_relay_delivery{
    "analysis.callback.relay_delivery",
    &callback_relay_delivery};

/** @brief 满足起点/终点片段且来源位含全部指定位的回调边条数。 */
[[nodiscard]]
auto count_callback_edges_with_bits(
    const std::vector<CallbackEdgeView>& edges,
    std::string_view                     src_needle,
    std::string_view                     dst_needle,
    std::uint32_t                        bits) -> int
{
    int count = 0;
    for (const CallbackEdgeView& e : edges)
    {
        if (e.src_key.find(src_needle) != std::string::npos
            && e.dst_key.find(dst_needle) != std::string::npos
            && (e.attrs & bits) == bits)
        {
            ++count;
        }
    }
    return count;
}

/**
 * @brief 存储/转交证据接入回调连接、转发闭包与来源位合并。
 *
 * @internal 夹具覆盖字段、容器、构造初始化列表、全局槽、函数指针加上下文、
 *           lambda 捕获交给线程或队列、形参/字段/容器/全局/返回槽中转与
 *           链式转发，以及取址不存储不转交、泛型无行为转发、非函数实参、
 *           根外目标、空回调和无行为接收方等负例。
 */
void callback_closure_connection(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "callback_closure");
    cg::test::check(
        r,
        sum.failed == 0,
        "callback_closure fixture indexes cleanly");

    const std::uint32_t called = db::edge_attrs::callback_source_called;
    const std::uint32_t stored = db::edge_attrs::callback_source_stored;
    const std::uint32_t forwarded = db::edge_attrs::callback_source_forwarded;
    const std::vector<CallbackEdgeView> edges = callback_edge_views(store);
    cg::test::check(
        r,
        !edges.empty(),
        "callback closure emits callback_reg edges");
    bool semantics_ok = true;
    for (const CallbackEdgeView& e : edges)
    {
        semantics_ok =
            semantics_ok && e.confidence == 0.7 && e.occurrences == 1
            && e.attrs != 0
            && (e.attrs & ~db::edge_attrs::callback_source_mask) == 0;
    }
    cg::test::check(
        r,
        semantics_ok,
        "closure edges carry only source bits, confidence 0.7 and "
        "occurrences 1");

    const std::string lambda_needle = "operator()@L";
    cg::test::check(
        r,
        count_callback_edges(edges, "|call_field_store|", "|target_fn|", stored)
                == 1
            && count_callback_edges(
                   edges,
                   "|call_field_store|",
                   lambda_needle,
                   stored)
                   == 1
            && count_callback_edges(
                   edges,
                   "|call_init_store|",
                   lambda_needle,
                   stored)
                   == 1
            && count_callback_edges(
                   edges,
                   "|call_container_store|",
                   lambda_needle,
                   stored)
                   == 1
            && count_callback_edges(
                   edges,
                   "|call_container_store|",
                   "|target_fn|",
                   stored)
                   == 1,
        "field, constructor-initializer-list and container storage connect "
        "their call arguments with the stored bit");

    cg::test::check(
        r,
        count_callback_edges(
            edges,
            "|call_store_global|",
            lambda_needle,
            stored)
                == 1
            && count_callback_edges(
                   edges,
                   "|call_store_fp_ctx|",
                   "|take_int|",
                   stored)
                   == 1
            && count_callback_edges_with_bits(
                   edges,
                   "|call_capture_queue|",
                   lambda_needle,
                   stored)
                   >= 1
            && count_callback_edges_with_bits(
                   edges,
                   "|call_store_thread|",
                   lambda_needle,
                   stored)
                   >= 1,
        "global slot, function pointer with context, and lambda captures "
        "handed to a queue or thread connect with the stored bit");

    cg::test::check(
        r,
        count_callback_edges(edges, "|use_router|", "|target_fn|", forwarded)
                == 1
            && count_callback_edges(
                   edges,
                   "|use_router|",
                   lambda_needle,
                   forwarded)
                   == 1
            && count_callback_edges(
                   edges,
                   "|Router|post|",
                   "|target_fn|",
                   stored)
                   == 1
            && count_callback_edges(
                   edges,
                   "|Router|post|",
                   lambda_needle,
                   stored)
                   == 1,
        "Router::post forwards its callback parameter to Router::register_route "
        "and both the outer post call sites and the inner register_route call "
        "site connect through the closure");

    cg::test::check(
        r,
        count_callback_edges(
            edges,
            "|call_invoke_and_store|",
            lambda_needle,
            called | stored)
                == 1
            && count_callback_edges(
                   edges,
                   "|call_multi_modes_shared|",
                   lambda_needle,
                   called | stored)
                   == 1
            && count_callback_edges(
                   edges,
                   "|call_multi_modes_distinct|",
                   lambda_needle,
                   called)
                   == 1
            && count_callback_edges(
                   edges,
                   "|call_multi_modes_distinct|",
                   "|target_fn|",
                   stored)
                   == 1,
        "a site with multiple parameter modes ORs source bits on one edge and "
        "multiple parameters at one site keep distinct targets");

    cg::test::check(
        r,
        count_callback_edges(edges, "|call_field_relay|", lambda_needle, stored)
                == 1
            && count_callback_edges(
                   edges,
                   "|FieldRelay|install|",
                   lambda_needle,
                   called)
                   == 1
            && count_callback_edges(
                   edges,
                   "|call_container_relay|",
                   lambda_needle,
                   stored)
                   == 1
            && count_callback_edges(
                   edges,
                   "|ContainerRelay|install|",
                   lambda_needle,
                   called)
                   == 1
            && count_callback_edges(
                   edges,
                   "|use_global_slot|",
                   lambda_needle,
                   called)
                   == 1,
        "field, container element and global slot arguments resolve to their "
        "stored callback targets at the connection stage");

    cg::test::check(
        r,
        count_callback_edges(
            edges,
            "|call_relay_param|",
            lambda_needle,
            forwarded)
                == 1
            && count_callback_edges(
                   edges,
                   "|relay_param|",
                   lambda_needle,
                   called)
                   == 1
            && count_callback_edges(
                   edges,
                   "|use_factory_arg|",
                   lambda_needle,
                   called)
                   == 1
            && count_callback_edges(
                   edges,
                   "|use_factory_local|",
                   lambda_needle,
                   called)
                   == 1
            && count_callback_edges(
                   edges,
                   "|call_template_relay|",
                   lambda_needle,
                   forwarded)
                   == 1
            && count_callback_edges(
                   edges,
                   "|call_fp_invoke|",
                   "|take_int|",
                   called)
                   == 1,
        "parameter pass-through, factory return values, template wrapper "
        "forwarding and function pointer parameters connect");

    const std::array<std::string_view, 8> negative_sources = {
        "|call_address_only|",
        "|call_generic_forward|",
        "|call_relay_to_noop|",
        "|call_null_cb|",
        "|call_out_of_root|",
        "|call_non_function|",
        "|address_only|",
        "|relay_to_noop|"};
    bool negatives_clean = true;
    for (const std::string_view src : negative_sources)
    {
        negatives_clean =
            negatives_clean && !has_callback_edge_from(edges, src);
    }
    cg::test::check(
        r,
        negatives_clean,
        "address-only, generic non-behavior forwarding, forwarding to a "
        "receiver without behavior, null callback, out-of-root target and "
        "non-function arguments emit no callback edges");

    const std::vector<SlotTypeView> slots = analysis_slot_views(store);
    cg::test::check(
        r,
        slot_has_function_count(
            slots,
            "|copy_global_elem_source|",
            "#elem:local",
            1)
            && slot_has_function_count(
                slots,
                "|copy_global_elem_source|",
                "item",
                1)
            && slot_has_function_count(
                slots,
                "|move_global_elem_source|",
                "#elem:local",
                1)
            && slot_has_function_count(
                slots,
                "|move_global_elem_source|",
                "item",
                1),
        "container copy and move initialization inherit the source element "
        "slot and hand the target to the range loop variable");

    const auto second = index_fixture(store, "callback_closure");
    const std::vector<CallbackEdgeView> again = callback_edge_views(store);

    const bool reindex_same =
        second.failed == 0
        && std::ranges::is_permutation(edges, again, same_callback_edge)
        && std::ranges::all_of(
            again,
            [](const CallbackEdgeView& e) { return e.occurrences == 1; });
    cg::test::check(
        r,
        reindex_same,
        "re-indexing replaces closure callback edges without duplicates or "
        "growing occurrences");
}

const cg::test::Registrar reg_callback_closure_connection{
    "analysis.callback.closure_connection",
    &callback_closure_connection};

// --------------------------------------------- 间接调用 --------------------

void indirect_instance_flow(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "indirect3");
    cg::test::check(r, sum.failed == 0, "indirect3 indexes cleanly");
    const std::vector<IEdge> edges = indirect_edges(store);
    // 实例桥：use_algo 的 &cb 经界外 algo 实例体的 f(1) 调用点连边。
    // use_algo_multi 给同 host+param 第二目标 -> 该组全部降 candidate。
    cg::test::check(
        r,
        has_indirect_edge(
            edges,
            "|use_algo",
            "|cb",
            cg::db::edge_attrs::indirect_candidate),
        "instance bridge connects use_algo -> cb (candidate: "
        "shared instance has a second target)");
    cg::test::check(
        r,
        has_indirect_edge(
            edges,
            "|use_algo_multi",
            "|cb2",
            cg::db::edge_attrs::indirect_candidate),
        "second caller bridged too");
    // param 1 桥（algo2 的 f(a)）。
    cg::test::check(
        r,
        has_indirect_edge(
            edges,
            "|use_algo2",
            "|cb",
            cg::db::edge_attrs::indirect_exact),
        "algo2 param-1 bridge connects (unique target)");
    // lambda 桥：实参 lambda 登记为符号并成为边目标。
    cg::test::check(
        r,
        has_indirect_edge(
            edges,
            "|use_lambda",
            "operator()@L",
            cg::db::edge_attrs::indirect_exact),
        "lambda argument becomes a bridged target (unique)");
    // 形态 1：局部变量槽（唯一目标 -> exact）。
    cg::test::check(
        r,
        has_indirect_edge(
            edges,
            "|local_var_call",
            "|target_fn",
            cg::db::edge_attrs::indirect_exact),
        "local var slot resolves exactly");
    // 形态 2：形参直配（runner 的 fp() <- call_runner 的 &target_fn）。
    cg::test::check(
        r,
        has_indirect_edge(
            edges,
            "|runner",
            "|target_fn",
            cg::db::edge_attrs::indirect_exact),
        "param passthrough resolves exactly");
    // 形态 4：字段槽（Task::exec）。
    cg::test::check(
        r,
        has_indirect_edge(
            edges,
            "|fire",
            "|target_fn2",
            cg::db::edge_attrs::indirect_exact),
        "field slot (__execute form) resolves exactly");
    // 反例：via_var 的 q 是界外实例（不可连目标），无硬连边。
    bool via_var_edge = false;
    for (const IEdge& e : edges)
    {
        if (e.src.find("|via_var") != std::string::npos)
        {
            via_var_edge = true;
        }
    }
    cg::test::check(
        r,
        !via_var_edge,
        "out-of-roots instance via variable stays unconnected");
}

// --------------------------------------------- 界外字段槽 -----------------

void external_field_slot_flow(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "indirect4");
    cg::test::check(r, sum.failed == 0, "indirect4 indexes cleanly");
    const std::vector<IEdge> edges = indirect_edges(store);
    // 界外字段槽端到端：def（界外构造模板体内 execute_ = 就地 lambda）
    // 与 use（界外 run 循环内 task->execute_(tid)）都发生在界外实例
    // 体内——消费 join 走 "fld#<FieldDecl USR>" 占位。边的 src 按
    // 已验收的链头语义（"沿转发链回溯到链头直传 caller"）=
    // 发起整个链的入口函数（main），不是界外 use 宿主。
    cg::test::check(
        r,
        has_indirect_edge(
            edges,
            "main",
            "operator()@L",
            cg::db::edge_attrs::indirect_exact),
        "external field slot bridges main -> in-place lambda");
    // 反例：def 侧宿主（r8_make_op 实例）不是调用点——其自身无
    // indirect 出边（边在 use 侧）。
    bool make_op_src = false;
    for (const IEdge& e : edges)
    {
        if (e.src.find("r8_make_op") != std::string::npos)
        {
            make_op_src = true;
        }
    }
    cg::test::check(
        r,
        !make_op_src,
        "def-side host emits no edge (edge lives on use side)");
}

const cg::test::Registrar reg_indirect_instance_flow{
    "analysis.indirect.instance_flow",
    &indirect_instance_flow};

// 界外字段槽的"CLI 零落"=双重根因——(a) 实例化体里 lambda→
// 函数指针隐式转换被显式化（转换 CallExpr 三层包裹，探针实证），
// function_target_key 剥不到（def 零产生）；(b) def 修复后消费侧
// heads 可空 → edges.site_file=0 触发 FK（整事务回滚）。修复=转换
// 层宽度受限下探 + 界外 lambda 符号挂靠 TU 主文件（flags 0x200）+
// 边站点三级 fallback（用户行→invoke→目标符号文件）。
const cg::test::Registrar reg_external_field_slot{
    "analysis.external.field_slot",
    &external_field_slot_flow};

const cg::test::Registrar reg_slot_target_cap{
    "analysis.slot.target_cap",
    &slot_target_cap_bounds};
const cg::test::Registrar reg_slot_numbered_roundtrip{
    "analysis.slot.numbered_roundtrip",
    &slot_numbered_roundtrip};

// NOLINTNEXTLINE(clang-diagnostic-main-attached-to-named-module) 用 module-unit
// main 是有意为之：项目每个源文件都是具名模块单元；普通 TU
// 的 main 会破坏这项全模块政策
export int main() { return cg::test::run_all(); }

// ------------------------------------------ 重载归属裁决 ------------------

// 同名"非模板+模板"并存（IsFailed 形态）：模板体内的依赖调用按真实实例
// 归属精确目标（1.0），不按名字猜测。仅以 Ret 实例化时落到非模板版；同时
// 以 Ret 与 int 实例化时，两个精确目标各自以 1.0 连边。
void overload_arg_dep_resolution(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "overload");
    cg::test::check(r, sum.failed == 0, "overload indexes cleanly");
    const db::FindResult found =
        db::find_symbols(store, "IsFailed", db::SymbolFilter{});
    cg::test::check(
        r,
        found.matches.size() == 2,
        "both IsFailed overloads are symbols");
    std::optional<cg::db::SymId> plain, tmpl;
    for (const db::SymbolRow& m : found.matches)
    {
        if ((m.flags & db::sym_flags::is_template) != 0)
        {
            tmpl = m.id;
        }
        else
        {
            plain = m.id;
        }
    }
    cg::test::check(
        r,
        plain.has_value() && tmpl.has_value(),
        "one plain + one template overload");
    const cg::db::SymId host_t = exact_symbol_id(store, "host_t");
    const cg::db::SymId host_c = exact_symbol_id(store, "host_c");
    cg::test::check(r, host_t != 0 && host_c != 0, "both hosts are symbols");
    if (host_t && host_c && plain && tmpl)
    {
        bool t_to_tmpl = false, t_to_plain_exact = false;
        for (const db::EdgeRow& e :
             db::edges_of(store, host_t, true, db::EdgeType::Calls))
        {
            if (e.dst == *tmpl)
            {
                t_to_tmpl = true;
            }
            if (e.dst == *plain && e.confidence == 1.0)
            {
                t_to_plain_exact = true;
            }
        }
        // overload 夹具只以 Ret 实参实例化 host_t(r)：按 C++ 重载决议，真实调用
        // 落在非模板 IsFailed(const Ret&)；按实例认目标后以把握 1.0 精确命中。
        cg::test::check(
            r,
            t_to_plain_exact,
            "host_t(Ret) resolves to the non-template overload at 1.0");
        cg::test::check(
            r,
            !t_to_tmpl,
            "host_t(Ret) does not falsely link to the template overload");
        bool c_to_plain = false;
        for (const db::EdgeRow& e :
             db::edges_of(store, host_c, true, db::EdgeType::Calls))
        {
            if (e.dst == *plain && e.confidence == 1.0)
            {
                c_to_plain = true;
            }
        }
        cg::test::check(
            r,
            c_to_plain,
            "concrete-arg call still resolves to the plain overload at 1.0");
    }

    // 同时以 Ret 与 int 两个实参实例化时，host_t 应以 1.0
    // 同时连到非模板与模板版。
    {
        db::GraphStore both_store{":memory:"};
        const auto     bsum = index_inline_cpp(
            both_store,
            "ccg-analysis-overload-both",
            "struct Ret { int code = 0; };\n"
            "inline bool IsFailed(const Ret& r) { return r.code != 0; }\n"
            "template <class T>\n"
            "inline bool IsFailed(const T& t) { (void)t; return false; }\n"
            "template <class T>\n"
            "int host_t(T x) { return IsFailed(x) ? 1 : 0; }\n"
            "int main() { Ret r; return host_t(r) + host_t(42); }\n");
        cg::test::check(
            r,
            bsum.failed == 0,
            "dual-instantiated overload fixture indexes cleanly");
        std::optional<cg::db::SymId> bplain, btmpl;
        for (const db::SymbolRow& m :
             db::find_symbols(both_store, "IsFailed", db::SymbolFilter{})
                 .matches)
        {
            if ((m.flags & db::sym_flags::is_template) != 0)
            {
                btmpl = m.id;
            }
            else
            {
                bplain = m.id;
            }
        }
        const cg::db::SymId bhost = exact_symbol_id(both_store, "host_t");
        bool                hit_plain = false;
        bool                hit_tmpl = false;
        if (bhost != 0 && bplain && btmpl)
        {
            for (const db::EdgeRow& e :
                 db::edges_of(both_store, bhost, true, db::EdgeType::Calls))
            {
                if (e.dst == *bplain && e.confidence == 1.0)
                {
                    hit_plain = true;
                }
                if (e.dst == *btmpl && e.confidence == 1.0)
                {
                    hit_tmpl = true;
                }
            }
        }
        cg::test::check(
            r,
            hit_plain && hit_tmpl,
            "host_t instantiated with Ret and int hits both overloads at 1.0");
    }
}

/**
 * @brief 模板实例中的虚调用：不发静态 calls 边，同点合并多个实例的静态
 *        接收者类型并交给派发分析产出 virtual_dispatch 边；且模板体内普通的
 *        非依赖虚调用即使使用点出现在主模板定义之前也保留完整接收者信息。
 */
void template_virtual_dispatch_no_static_call(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_inline_cpp(
        store,
        "ccg-analysis-tpl-virt",
        "struct Shape {\n"
        "    virtual ~Shape() = default;\n"
        "    virtual int area() const { return 0; }\n"
        "};\n"
        "struct Circle : Shape {\n"
        "    int area() const override { return 3; }\n"
        "};\n"
        "struct Square : Shape {\n"
        "    int area() const override { return 4; }\n"
        "};\n"
        "template <class T>\n"
        "int run_virt(const T& s) { return s.area(); }\n"
        "int driver() {\n"
        "    Circle c; Square sq;\n"
        "    return run_virt(c) + run_virt(sq);\n"
        "}\n");
    cg::test::check(
        r,
        sum.failed == 0,
        "template virtual dispatch fixture indexes cleanly");

    const cg::db::SymId rv = exact_symbol_id(store, "run_virt");
    cg::test::check(r, rv != 0, "run_virt template symbol present");
    if (rv == 0)
    {
        return;
    }
    cg::test::check(
        r,
        db::edges_of(store, rv, true, db::EdgeType::Calls).empty(),
        "virtual call inside template emits no static calls edge");

    bool has_circle_site = false;
    bool has_square_site = false;
    for (const db::CallSiteRow& cs : db::all_call_sites(store))
    {
        if (cs.caller_id != rv || !cs.is_virtual || cs.callee_name != "area")
        {
            continue;
        }
        if (cs.callee_parent == "Circle"
            && cs.receiver_static.find("|Circle|") != std::string::npos)
        {
            has_circle_site = true;
        }
        if (cs.callee_parent == "Square"
            && cs.receiver_static.find("|Square|") != std::string::npos)
        {
            has_square_site = true;
        }
    }
    cg::test::check(
        r,
        has_circle_site && has_square_site,
        "multi-instantiation virtual call site creates per-callee rows for "
        "Circle::area and Square::area with their static receiver types");

    const std::vector<DEdge> vds = dispatch_edges(store);
    cg::test::check(
        r,
        find_edge(vds, "run_virt", "Circle::area") != nullptr
            && find_edge(vds, "run_virt", "Square::area") != nullptr,
        "dispatch analysis produces virtual_dispatch edges to both Circle::area "
        "and Square::area");

    // 模板前置声明且使用点在定义之前：主模板内的普通非依赖虚调用 p->area()
    // 必须保留主走查采集的 receiver_name="p" 与 receiver_is_this=false。
    db::GraphStore fwd_store{":memory:"};
    const auto     fsum = index_inline_cpp(
        fwd_store,
        "ccg-analysis-tpl-virt-fwd",
        "struct Shape {\n"
        "    virtual ~Shape() = default;\n"
        "    virtual int area() const { return 0; }\n"
        "    virtual int tag() const { return 1; }\n"
        "};\n"
        "struct Circle : Shape {\n"
        "    int area() const override { return 3; }\n"
        "    int tag() const override { return 30; }\n"
        "};\n"
        "template <class T>\n"
        "int run_mixed(const T& s, Shape* p);\n"
        "int caller() {\n"
        "    Circle c; Circle c2;\n"
        "    return run_mixed(c, &c2);\n"
        "}\n"
        "template <class T>\n"
        "int run_mixed(const T& s, Shape* p) {\n"
        "    return s.area() + p->tag();\n"
        "}\n");
    cg::test::check(
        r,
        fsum.failed == 0,
        "forward-declared mixed template virtual fixture indexes cleanly");
    const auto non_dep = site_named(fwd_store, "run_mixed", "tag");
    cg::test::check(
        r,
        non_dep.has_value() && non_dep->is_virtual
            && non_dep->receiver_name == "p" && !non_dep->receiver_is_this,
        "non-dependent virtual call in template preserves receiver_name and "
        "receiver_is_this=false even when instantiated before definition");

    // 模板实例体里的虚运算符调用必须与抽取层保持一致被忽略：既不写进
    // call_sites，也不产出 virtual_dispatch 边。
    db::GraphStore op_store{":memory:"};
    const auto     osum = index_inline_cpp(
        op_store,
        "ccg-analysis-tpl-virt-op",
        "struct EqBase {\n"
        "    virtual ~EqBase() = default;\n"
        "    virtual bool operator==(const EqBase&) const { return false; }\n"
        "};\n"
        "struct EqImpl : EqBase {\n"
        "    bool operator==(const EqBase&) const override { return true; }\n"
        "};\n"
        "template <class T>\n"
        "bool same_val(const T& a, const T& b) { return a == b; }\n"
        "bool check_eq() {\n"
        "    EqImpl x; EqImpl y;\n"
        "    return same_val(x, y);\n"
        "}\n");
    cg::test::check(
        r,
        osum.failed == 0,
        "template virtual operator fixture indexes cleanly");
    cg::test::check(
        r,
        !site_named(op_store, "same_val", "operator==").has_value(),
        "virtual operator call inside template instance does not enter "
        "call_sites");
    const std::vector<DEdge> op_vds = dispatch_edges(op_store);
    cg::test::check(
        r,
        find_edge(op_vds, "same_val", "EqImpl::operator==") == nullptr
            && find_edge(op_vds, "same_val", "EqBase::operator==") == nullptr,
        "virtual operator call inside template instance produces no "
        "virtual_dispatch edge");
}

/**
 * @brief 抽取层与分析层共用同一份严格两阶段广度优先模板实例走查器：
 *        覆盖全局变量初始化、形参默认实参（未触发实例化）、类成员默认初始化器
 *        与多层嵌套调用；两层在默认预算与受限预算下看到的实例集合、次序与截断
 *        点必须逐项相同，且无定义的仅声明实例不得只进 template_inst_calls。
 */
void template_inst_walk_shared_bfs_consistency(R& r)
{
    namespace cc = cg::clang;
    namespace ex = cg::extract;
    const cg::test::ScratchDir  scratch{std::filesystem::absolute(
        std::filesystem::temp_directory_path() / "ccg-analysis-shared-bfs")};
    const std::filesystem::path src = scratch.base / "main.cpp";
    scratch.put(
        src,
        "inline int pick(int x) { return x + 1; }\n"
        "inline int pick(double x) { return static_cast<int>(x); }\n"
        "inline int sink(int x) { return x; }\n"
        "struct Shape { virtual ~Shape() = default; virtual int area() const { "
        "return 0; } };\n"
        "struct Circle : Shape { int area() const override { return 3; } };\n"
        "struct Square : Shape { int area() const override { return 4; } };\n"
        "template <class T> int measure(const T& s) { return s.area(); }\n"
        "template <class T> int choose(T v) { return pick(v); }\n"
        "template <int N> int leaf(int x) { return sink(x + N); }\n"
        "template <int N> int top(int x) { return leaf<N>(x); }\n"
        "template <class T> int wrap_plain(T v) { return pick(v); }\n"
        "int g_init = measure(Circle{});\n"
        "int g_plain = choose(1);\n"
        "int with_default(int v = measure(Square{})) { return wrap_plain(v); }\n"
        "int driver() { return top<1>(1) + top<2>(2) + top<3>(3); }\n");

    const std::string root = cg::util::norm_path(scratch.base.generic_string());
    const std::string main_path = cg::util::norm_path(src.generic_string());
    const cc::Index   index;
    const cc::ParsedTu parsed = cc::parse(index, main_path, {"-std=c++23"});
    cg::test::check(
        r,
        parsed.errors.empty(),
        "shared BFS consistency fixture parses cleanly");

    const ex::ExtractOptions           ex_opt{.roots = {root}, .spellings = {}};
    const cg::analysis::CollectOptions an_opt{.roots = {root}, .spellings = {}};

    // 1. 默认预算：两层看到的实例 USR 序列（集合与次序）逐项相等，包含全局变量
    // 初始化中的 measure<Circle> 与 choose<int>，且未实例化的 measure<Square>
    // 既不进 inst_seen 也不进 inst_call_sites。
    {
        cg::util::PathCaseCache ex_cases;
        cg::util::PathCaseCache an_cases;
        const ex::TuExtract     ex_out = ex::extract(parsed, ex_opt, ex_cases);
        const cg::analysis::TuAnalysis an_out =
            cg::analysis::collect(parsed, an_opt, an_cases);
        std::vector<std::string> ex_usrs;
        ex_usrs.reserve(ex_out.inst_seen.size());
        for (const ex::InstSeenRec& s : ex_out.inst_seen)
        {
            ex_usrs.push_back(s.inst_usr);
        }
        cg::test::check(
            r,
            ex_usrs == an_out.inst_seen_usrs
                && ex_out.inst_bodies_truncated == an_out.inst_bodies_truncated
                && ex_out.inst_bodies_truncated == 0,
            std::format(
                "default budget: extract and analysis observe identical "
                "instance set and order (ex={}, an={})",
                ex_usrs.size(),
                an_out.inst_seen_usrs.size()));
        bool has_measure_circle = false;
        bool has_measure_square = false;
        bool has_choose_int = false;
        for (const ex::InstSeenRec& s : ex_out.inst_seen)
        {
            if (s.inst_display == "measure<Circle>")
            {
                has_measure_circle = true;
            }
            if (s.inst_display == "measure<Square>")
            {
                has_measure_square = true;
            }
            if (s.inst_display == "choose<int>")
            {
                has_choose_int = true;
            }
        }
        bool call_sites_has_square = false;
        for (const ex::InstCallSiteRec& cs : ex_out.inst_call_sites)
        {
            if (cs.inst_display == "measure<Square>")
            {
                call_sites_has_square = true;
            }
        }
        cg::test::check(
            r,
            has_measure_circle && has_choose_int && !has_measure_square
                && !call_sites_has_square,
            "global-init instantiations captured by both layers and "
            "uninstantiated default-arg measure<Square> omitted from both "
            "inst_seen and inst_call_sites");
    }

    // 2. 预算 = 2：两层按严格广度优先在同一点截断，序列、截断数与第 0 层前 2 个
    // 走查实例严格一致。
    {
        const cg::test::EnvScope budget_env{"CCG_TEST_INST_BODY_BUDGET"};
        budget_env.set("2");
        cg::util::PathCaseCache ex_cases;
        cg::util::PathCaseCache an_cases;
        const ex::TuExtract     ex_out = ex::extract(parsed, ex_opt, ex_cases);
        const cg::analysis::TuAnalysis an_out =
            cg::analysis::collect(parsed, an_opt, an_cases);
        budget_env.restore();

        std::vector<std::string> ex_usrs;
        std::vector<std::string> walked;
        for (const ex::InstSeenRec& s : ex_out.inst_seen)
        {
            ex_usrs.push_back(s.inst_usr);
            if (!s.truncated)
            {
                walked.push_back(s.inst_display);
            }
        }
        cg::test::check(
            r,
            ex_usrs == an_out.inst_seen_usrs
                && ex_out.inst_bodies_truncated == an_out.inst_bodies_truncated
                && ex_out.inst_bodies_truncated > 0,
            std::format(
                "budget=2: extract and analysis share exact instance order and "
                "truncation count (ex_trunc={}, an_trunc={})",
                ex_out.inst_bodies_truncated,
                an_out.inst_bodies_truncated));
        cg::test::check(
            r,
            walked
                == std::vector<std::string>{"measure<Circle>", "choose<int>"},
            "budget=2 walks depth-0 global-init seeds first in strict BFS "
            "order: "
                + cg::util::join(walked, ", "));
    }

    // 3. 完整建库验证：全局变量初始化里的 measure<Circle> 既产出见到实例行，
    //    也经分析层产出指向 Circle::area 的派发边，choose<int> 产出精确调用边。
    {
        scratch.put(
            scratch.base / "compile_commands.json",
            std::format(
                "[{{\"directory\":\"{}\",\"file\":\"{}\","
                "\"command\":\"clang++ -std=c++23 -c {}\"}}]",
                root,
                main_path,
                main_path));
        db::GraphStore           store{":memory:"};
        const auto               sum = index_root(store, root);
        const cg::db::SymId      measure_id = exact_symbol_id(store, "measure");
        const cg::db::SymId      choose_id = exact_symbol_id(store, "choose");
        const std::vector<DEdge> vds = dispatch_edges(store);
        cg::test::check(
            r,
            sum.failed == 0 && measure_id != 0 && choose_id != 0
                && store.template_seen_instances_of(measure_id).size() == 1
                && find_edge(vds, "measure", "Circle::area") != nullptr
                && !db::edges_of(store, choose_id, true, db::EdgeType::Calls)
                        .empty()
                && store.count_unresolved_calls() == 0,
            "full index: global-init measure<Circle> yields seen row and "
            "dispatch edge, choose<int> yields exact call edge, no "
            "unresolved calls");
    }
}

/**
 * @brief 辅助：在主模板已见实例清单里按展示名查实例唯一编号。
 */
[[nodiscard]]
auto find_seen_inst_usr(
    db::GraphStore&  store,
    cg::db::SymId    src_id,
    std::string_view display) -> std::string
{
    for (const db::TemplateSeenInstRow& row :
         store.template_seen_instances_of(src_id))
    {
        if (row.inst_display == display)
        {
            return row.inst_usr;
        }
    }
    return {};
}

/**
 * @brief 辅助：把 callees 查询结果的邻接目标整理为限定名集合。
 */
[[nodiscard]]
auto callee_qualified_names(
    db::GraphStore&                   store,
    const cg::graph::NeighborsResult& res) -> std::set<std::string>
{
    std::set<std::string> out;
    for (const cg::graph::NeighborEntry& e : res.entries)
    {
        if (const auto row = store.symbol_row(e.id); row.has_value())
        {
            out.insert(
                row->parent.empty()
                    ? row->name
                    : std::format("{}::{}", row->parent, row->name));
        }
    }
    return out;
}

/**
 * @brief 无共同继承关系的多个类共用同一模板虚调用点时，按目标虚方法各自
 *        独立落行进入各自覆写家族的派发分析；主模板 callees 与单实例
 *        callees 均返回各自家族的真实虚派发目标，不丢边。
 */
void template_virtual_unrelated_families(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_inline_cpp(
        store,
        "ccg-analysis-tpl-virt-unrelated",
        "struct Cat {\n"
        "    virtual ~Cat() = default;\n"
        "    virtual int speak() const { return 1; }\n"
        "};\n"
        "struct Dog {\n"
        "    virtual ~Dog() = default;\n"
        "    virtual int speak() const { return 2; }\n"
        "};\n"
        "struct Puppy : Dog {\n"
        "    int speak() const override { return 3; }\n"
        "};\n"
        "template <class T>\n"
        "int talk(const T& pet) { return pet.speak(); }\n"
        "int driver() {\n"
        "    Cat c;\n"
        "    Dog d;\n"
        "    Puppy p;\n"
        "    const Dog& pd = p;\n"
        "    return talk(c) + talk(d) + talk(pd);\n"
        "}\n");
    cg::test::check(
        r,
        sum.failed == 0,
        "unrelated families template virtual fixture indexes cleanly");
    const cg::db::SymId talk_id = exact_symbol_id(store, "talk");
    cg::test::check(r, talk_id != 0, "talk template symbol present");
    if (talk_id == 0)
    {
        return;
    }
    int  virt_rows = 0;
    bool has_cat_row = false;
    bool has_dog_row = false;
    for (const db::CallSiteRow& cs : db::all_call_sites(store))
    {
        if (cs.caller_id != talk_id || !cs.is_virtual)
        {
            continue;
        }
        ++virt_rows;
        if (cs.callee_parent == "Cat" && !cs.callee_key.empty())
        {
            has_cat_row = true;
        }
        if (cs.callee_parent == "Dog" && !cs.callee_key.empty())
        {
            has_dog_row = true;
        }
    }
    cg::test::check(
        r,
        virt_rows == 2 && has_cat_row && has_dog_row,
        std::format(
            "unrelated families split into two distinct virtual call_site "
            "rows (rows={}, cat={}, dog={})",
            virt_rows,
            has_cat_row,
            has_dog_row));

    const std::vector<DEdge> vds = dispatch_edges(store);
    cg::test::check(
        r,
        find_edge(vds, "talk", "Cat::speak") != nullptr
            && find_edge(vds, "talk", "Dog::speak") != nullptr
            && find_edge(vds, "talk", "Puppy::speak") != nullptr,
        "dispatch produces edges to Cat::speak, Dog::speak, and "
        "Puppy::speak");

    const std::set<std::string> all_callees =
        callee_qualified_names(store, cg::graph::callees(store, talk_id));
    cg::test::check(
        r,
        all_callees.contains("Cat::speak") && all_callees.contains("Dog::speak")
            && all_callees.contains("Puppy::speak"),
        "callees(talk) returns Cat::speak, Dog::speak, and Puppy::speak");

    const std::string dog_usr = find_seen_inst_usr(store, talk_id, "talk<Dog>");
    cg::test::check(r, !dog_usr.empty(), "talk<Dog> seen instance found");
    if (!dog_usr.empty())
    {
        const std::set<std::string> dog_callees = callee_qualified_names(
            store,
            cg::graph::callees(
                store,
                talk_id,
                1,
                true,
                cg::graph::DispatchMode::Precise,
                dog_usr));
        cg::test::check(
            r,
            dog_callees.contains("Dog::speak")
                && dog_callees.contains("Puppy::speak")
                && !dog_callees.contains("Cat::speak"),
            "callees(\"talk<Dog>\") returns Dog::speak and Puppy::speak "
            "without Cat::speak");
    }
}

/**
 * @brief 模板虚调用点在全局变量初始化与函数体调用共存、以及嵌套模板调用
 *        与直接调用共存时，不完整的动态形参流不得遮蔽其他实例的静态接收
 *        者分支，两个实例的虚派发边与单实例 callees 均不得丢失。
 */
void template_virtual_global_init_and_nested_coexist(R& r)
{
    // 1. 全局变量初始化 + 普通函数体调用并存。
    {
        db::GraphStore store{":memory:"};
        const auto     sum = index_inline_cpp(
            store,
            "ccg-analysis-tpl-virt-global-coexist",
            "struct Base {\n"
            "    virtual ~Base() = default;\n"
            "    virtual int run() const { return 0; }\n"
            "};\n"
            "struct ImplA : Base {\n"
            "    int run() const override { return 1; }\n"
            "};\n"
            "struct ImplB : Base {\n"
            "    int run() const override { return 2; }\n"
            "};\n"
            "template <class T>\n"
            "int call_virt(const T& x) { return x.run(); }\n"
            "int g_a = call_virt(ImplA{});\n"
            "int driver() {\n"
            "    ImplB b;\n"
            "    return call_virt(b);\n"
            "}\n");
        cg::test::check(
            r,
            sum.failed == 0,
            "global-init + body coexist fixture indexes cleanly");
        const cg::db::SymId cv = exact_symbol_id(store, "call_virt");
        cg::test::check(r, cv != 0, "call_virt symbol present");
        if (cv != 0)
        {
            const std::vector<DEdge> vds = dispatch_edges(store);
            cg::test::check(
                r,
                find_edge(vds, "call_virt", "ImplA::run") != nullptr
                    && find_edge(vds, "call_virt", "ImplB::run") != nullptr,
                "global-init + body coexist emits dispatch edges to both "
                "ImplA::run and ImplB::run");
            const std::string usr_a =
                find_seen_inst_usr(store, cv, "call_virt<ImplA>");
            const std::string usr_b =
                find_seen_inst_usr(store, cv, "call_virt<ImplB>");
            const std::set<std::string> all_c =
                callee_qualified_names(store, cg::graph::callees(store, cv));
            const std::set<std::string> a_c = callee_qualified_names(
                store,
                cg::graph::callees(
                    store,
                    cv,
                    1,
                    true,
                    cg::graph::DispatchMode::Precise,
                    usr_a));
            const std::set<std::string> b_c = callee_qualified_names(
                store,
                cg::graph::callees(
                    store,
                    cv,
                    1,
                    true,
                    cg::graph::DispatchMode::Precise,
                    usr_b));
            cg::test::check(
                r,
                !usr_a.empty() && !usr_b.empty() && all_c.contains("ImplA::run")
                    && all_c.contains("ImplB::run")
                    && a_c.contains("ImplA::run") && !a_c.contains("ImplB::run")
                    && b_c.contains("ImplB::run")
                    && !b_c.contains("ImplA::run"),
                "global-init + body coexist: callees on primary and each "
                "single instance return exact targets");
        }
    }

    // 2. 嵌套模板调用 + 直接调用并存。
    {
        db::GraphStore store{":memory:"};
        const auto     sum = index_inline_cpp(
            store,
            "ccg-analysis-tpl-virt-nested-coexist",
            "struct Base {\n"
            "    virtual ~Base() = default;\n"
            "    virtual int run() const { return 0; }\n"
            "};\n"
            "struct ImplA : Base {\n"
            "    int run() const override { return 1; }\n"
            "};\n"
            "struct ImplB : Base {\n"
            "    int run() const override { return 2; }\n"
            "};\n"
            "template <class T>\n"
            "int call_virt(const T& x) { return x.run(); }\n"
            "template <class T>\n"
            "int outer(const T& x) { return call_virt(x); }\n"
            "int driver() {\n"
            "    ImplA a;\n"
            "    ImplB b;\n"
            "    return outer(a) + call_virt(b);\n"
            "}\n");
        cg::test::check(
            r,
            sum.failed == 0,
            "nested template + direct coexist fixture indexes cleanly");
        const cg::db::SymId cv = exact_symbol_id(store, "call_virt");
        cg::test::check(r, cv != 0, "nested coexist call_virt present");
        if (cv != 0)
        {
            const std::vector<DEdge> vds = dispatch_edges(store);
            cg::test::check(
                r,
                find_edge(vds, "call_virt", "ImplA::run") != nullptr
                    && find_edge(vds, "call_virt", "ImplB::run") != nullptr,
                "nested template + direct coexist emits dispatch edges to "
                "both ImplA::run and ImplB::run");
            const std::string usr_a =
                find_seen_inst_usr(store, cv, "call_virt<ImplA>");
            const std::string usr_b =
                find_seen_inst_usr(store, cv, "call_virt<ImplB>");
            const std::set<std::string> a_c = callee_qualified_names(
                store,
                cg::graph::callees(
                    store,
                    cv,
                    1,
                    true,
                    cg::graph::DispatchMode::Precise,
                    usr_a));
            const std::set<std::string> b_c = callee_qualified_names(
                store,
                cg::graph::callees(
                    store,
                    cv,
                    1,
                    true,
                    cg::graph::DispatchMode::Precise,
                    usr_b));
            cg::test::check(
                r,
                !usr_a.empty() && !usr_b.empty() && a_c.contains("ImplA::run")
                    && !a_c.contains("ImplB::run") && b_c.contains("ImplB::run")
                    && !b_c.contains("ImplA::run"),
                "nested template + direct coexist: single-instance callees "
                "return exact targets without dropping ImplA::run");
        }
    }

    // 3. 同目标虚方法（Base::run）被两个未覆写中间子类共用：一个经嵌套
    //    模板传入、一个经直接调用传入，两个分支的候选均不被吞掉。
    {
        db::GraphStore store{":memory:"};
        const auto     sum = index_inline_cpp(
            store,
            "ccg-analysis-tpl-virt-same-method-coexist",
            "struct Base {\n"
            "    virtual ~Base() = default;\n"
            "    virtual int run() const = 0;\n"
            "};\n"
            "struct MidA : Base {};\n"
            "struct LeafA : MidA {\n"
            "    int run() const override { return 1; }\n"
            "};\n"
            "struct MidB : Base {};\n"
            "struct LeafB : MidB {\n"
            "    int run() const override { return 2; }\n"
            "};\n"
            "template <class T>\n"
            "int call_virt(const T& x) { return x.run(); }\n"
            "template <class T>\n"
            "int outer(const T& x) { return call_virt(x); }\n"
            "int driver() {\n"
            "    LeafA la; LeafB lb;\n"
            "    const MidA& ma = la; const MidB& mb = lb;\n"
            "    return outer(ma) + call_virt(mb);\n"
            "}\n");
        cg::test::check(
            r,
            sum.failed == 0,
            "same-method nested + direct coexist fixture indexes cleanly");
        const auto site = site_named(store, "call_virt", "run");
        cg::test::check(
            r,
            site.has_value()
                && site->candidates.find("|LeafA|run|") != std::string::npos
                && site->candidates.find("|LeafB|run|") != std::string::npos,
            "same-method coexist preserves both LeafA::run and LeafB::run "
            "candidates without shadowing");
    }
}

const cg::test::Registrar reg_overload_arg_dep{
    "analysis.overload.arg_dep",
    &overload_arg_dep_resolution};
const cg::test::Registrar reg_tpl_virtual_dispatch{
    "analysis.template_virtual_dispatch_no_static_call",
    &template_virtual_dispatch_no_static_call};
const cg::test::Registrar reg_tpl_shared_bfs_consistency{
    "analysis.template_inst_walk_shared_bfs_consistency",
    &template_inst_walk_shared_bfs_consistency};
const cg::test::Registrar reg_tpl_virtual_unrelated_families{
    "analysis.template_virtual_unrelated_families",
    &template_virtual_unrelated_families};
const cg::test::Registrar reg_tpl_virtual_global_nested_coexist{
    "analysis.template_virtual_global_init_and_nested_coexist",
    &template_virtual_global_init_and_nested_coexist};

// ------------------------------------------------------------ 件 1-4 -------

/**
 * @brief 件一：接收者缺位（裸 this）回退调用方所属记录 + 叶子记录的
 *        nearest-override 静态决议；模板记录调用方必须拒收。
 */
void implicit_this_resolution(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "dispatch-evidence");
    cg::test::check(r, sum.failed == 0, "dispatch-evidence indexes cleanly");
    const std::vector<DEdge> edges = dispatch_edges(store);
    // 正例：QueryInterface 尾部裸 AddRef()——无接收者表达式，静态根
    // 回退到 DirectorLeaf（叶子），家族多实现经 nearest 收敛到自身
    // 覆盖，1.0 + reason=implicit_this_unique。
    const DEdge* qi = find_edge(
        edges,
        "DirectorLeaf::QueryInterface",
        "DirectorLeaf::AddRef");
    cg::test::check(
        r,
        qi != nullptr && qi->confidence == 1.0,
        "bare-this AddRef resolves at 1.0 via caller record");
    const auto qi_site =
        site_named(store, "DirectorLeaf::QueryInterface", "AddRef");
    cg::test::check(
        r,
        qi_site.has_value() && qi_site->resolved
            && qi_site->candidates.find("implicit_this_unique")
                   != std::string::npos,
        "bare-this site carries reason=implicit_this_unique");
    // 负例：模板记录（TplCaller）成员函数内的裸 this——实例化间的动态
    // 类型互异，回退必须拒收（只允许 0.0 家族标记边）。
    const DEdge* tpl = find_edge(edges, "TplCaller::call", "TplDerived::virt");
    cg::test::check(
        r,
        tpl == nullptr || tpl->confidence == 0.0,
        "template-record implicit this never yields an "
        "inferred edge");
}

/** @brief 件三：透明转发范式（零名字白名单）识别自定义转发助手。 */
void transparent_forwarder(R& r)
{
    db::GraphStore store{":memory:"};
    (void)index_fixture(store, "dispatch-evidence");
    const std::vector<DEdge> edges = dispatch_edges(store);
    // 自定义右值转发器 pipe(p) 与 std::move(p) 同款：实参槽直通。虚
    // 站点在 take_pipe 体内（边归属方法而非驱动函数，与透传壳字段
    // 站点同款归属口径）。
    const DEdge* piped = find_edge(edges, "take_pipe", "FwdImpl::f");
    cg::test::check(
        r,
        piped != nullptr && piped->confidence == 0.7,
        "custom rvalue forwarder transports the argument slot "
        "(0.7)");
    // 左值转发器 hand_off(x)：调用点的实参变量被剥出。
    const auto hand = site_named(store, "lvalue_forwarder_probe", "hand_off");
    cg::test::check(
        r,
        hand.has_value() && hand->arg_vars.find("\"x\"") != std::string::npos,
        "custom lvalue forwarder strips to its argument variable");
    // 负例：按值返回的转换函数不是转发器——嵌套实参的调用表达式形态
    // 必须保留（外层站点的实参槽不得被提取成内层变量名）。
    const auto val =
        site_named(store, "value_cast_negative", "consume_by_value");
    cg::test::check(
        r,
        val.has_value() && val->arg_vars.find("\"v\"") == std::string::npos,
        "value-returning cast is refused (no argument slot)");
}

/** @brief 件二：同一出参槽的多写回源并集（首个写点不再吞掉后续源）。 */
void writeback_union(R& r)
{
    db::GraphStore store{":memory:"};
    (void)index_fixture(store, "dispatch-evidence");
    const std::vector<DEdge> edges = dispatch_edges(store);
    // fill_two_writes 有两个 *pp = ... 写点（a / b）：出参槽的行级多源
    // 并集必须同时保留 OutA 与 OutB；消费站点是多类型站点，按"置信度
    // 取低者"纪律降档发两条 0.4 边（宁降档不吞值，绝不伪装唯一）。
    const DEdge* a = find_edge(edges, "consume_two_writes", "OutA::g");
    const DEdge* b = find_edge(edges, "consume_two_writes", "OutB::g");
    cg::test::check(
        r,
        a != nullptr && a->confidence == 0.4,
        "first write-back source stays in the union (0.4)");
    cg::test::check(
        r,
        b != nullptr && b->confidence == 0.4,
        "second write-back source joins the union (0.4)");
}

/** @brief 虚族并集写回：直连槽无行的虚装填以 override 族同位槽并集回传。 */
void virtual_family_writeback(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "virtual-family-writeback");
    cg::test::check(
        r,
        sum.failed == 0,
        "virtual-family-writeback indexes cleanly");
    const std::vector<DEdge> edges = dispatch_edges(store);
    // 手写多实现族：filler->Fill(&r) 的被调解析到 IVFiller::Fill 声明
    // （无函数体无写回行），族内 AppleFiller/BananaFiller 的同位槽各带
    // 实现类——r->Name() 站点拿 [Apple, Banana] 并集，may 超集按 0.4
    // 档发两条候选边（不伪装唯一）。
    const DEdge* apple = find_edge(edges, "consume_two_impls", "Apple::Name");
    const DEdge* banana = find_edge(edges, "consume_two_impls", "Banana::Name");
    cg::test::check(
        r,
        apple != nullptr && apple->confidence == 0.4,
        "virtual family union yields the Apple candidate (0.4)");
    cg::test::check(
        r,
        banana != nullptr && banana->confidence == 0.4,
        "virtual family union yields the Banana candidate (0.4)");
    // 披露来源：族并集边的 reason 标注 out_param_family（多类型站点的
    // 槽 reason 经 multiple_reason 展平）。
    const auto two = site_named(store, "consume_two_impls", "Name");
    cg::test::check(
        r,
        two.has_value()
            && two->candidates.find("out_param_family") != std::string::npos,
        "family write-back is disclosed via reason=out_param_family");
    // 生成代码同机制：stub 体内 impl->Fill(&out) 直转真实实现并就近消
    // 费——与手写同一查询视野救活，不按生成代码降级。
    const DEdge* stub_apple =
        find_edge(edges, "stub_consume_and_use", "Apple::Name");
    const DEdge* stub_banana =
        find_edge(edges, "stub_consume_and_use", "Banana::Name");
    cg::test::check(
        r,
        stub_apple != nullptr && stub_apple->confidence == 0.4,
        "stub passthrough reaches the Apple candidate (0.4)");
    cg::test::check(
        r,
        stub_banana != nullptr && stub_banana->confidence == 0.4,
        "stub passthrough reaches the Banana candidate (0.4)");
    // 单实现族：并集唯一实现类，决议端 nearest 唯一收敛升 0.7（族边本
    // 身不提档，档位来自既有收敛护栏）。
    const DEdge* single =
        find_edge(edges, "consume_single_impl", "Apple::Name");
    cg::test::check(
        r,
        single != nullptr && single->confidence == 0.7,
        "single-implementation family converges to one target (0.7)");
    // 负例一：族内全部成员都无写回行（证据不足不连）——站点不决议、
    // 不发任何派发边（静态侧子树收窄的展示候选不构成派发证据，是既有
    // 保守披露），绝不连出错误目标。
    const auto none = site_named(store, "consume_no_write", "Name");
    cg::test::check(
        r,
        none.has_value() && !none->resolved,
        "no write-back rows in the family means no resolution");
    cg::test::check(
        r,
        find_edge(edges, "consume_no_write", "Apple::Name") == nullptr
            && find_edge(edges, "consume_no_write", "Banana::Name") == nullptr,
        "no write-back rows in the family means no dispatch edge");
    // 负例二：跨族隔离——具体类直连装填只回传本函数写回类型，其它
    // 家族的实现类不得混入候选。
    const DEdge* red = find_edge(edges, "consume_unrelated", "RedColor::Hue");
    const auto   unrelated = site_named(store, "consume_unrelated", "Hue");
    cg::test::check(
        r,
        red != nullptr,
        "direct write-back keeps resolving unrelated families");
    cg::test::check(
        r,
        unrelated.has_value()
            && unrelated->candidates.find("Apple") == std::string::npos
            && unrelated->candidates.find("Banana") == std::string::npos,
        "other families never leak into direct write-back candidates");
    // 静态面裁剪：QI 快速路径形态——出参静态类型是具体类时，族并集
    // [Apple, Banana] 被静态声明面（Apple 及其后代）裁到 [Apple]，静
    // 态可证的唯一性不被巨族 may 集稀释（Banana 不进候选）。
    const auto clipped = site_named(store, "consume_static_clip", "Name");
    cg::test::check(
        r,
        clipped.has_value() && clipped->resolved
            && clipped->candidates.find("Banana") == std::string::npos,
        "concrete out-param clips the family union to its static face");
    // 壳槽静态面裁剪：装填实参经 TPtr<Apple>::Put()（取址槽形态定位壳
    // 变量槽），壳槽静态面 = 主模板键 + pointee 实参键（Apple）——主模
    // 板键不是语义类型面（跳过、由实参键立界），族并集 [Apple, Banana]
    // 被裁到 [Apple]，壳槽不再是 may 并集的无界扩散口（唯一收敛 0.7，
    // Banana 不进候选也不发边）。
    const DEdge* shell = find_edge(edges, "consume_shell_clip", "Apple::Name");
    cg::test::check(
        r,
        shell != nullptr && shell->confidence == 0.7,
        "shell slot clips the family union via its pointee face (0.7)");
    cg::test::check(
        r,
        find_edge(edges, "consume_shell_clip", "Banana::Name") == nullptr,
        "out-of-face type never leaks into the shell slot");
    const auto shell_site = site_named(store, "consume_shell_clip", "Name");
    cg::test::check(
        r,
        shell_site.has_value() && shell_site->resolved
            && shell_site->candidates.find("Banana") == std::string::npos,
        "shell slot stays unique after the semantic-face clip");
    // 多级继承链：链根与中间层均为纯虚声明（族内一层邻居无写回行），
    // 完整双向闭包必须跨过中间层到达叶子实现的写回行——闭包退化成
    // "自身 + 直接邻居"一层时链根站点拿不到任何证据（漏救），此处
    // 必须发两条 0.4 候选边。
    const DEdge* chain_apple =
        find_edge(edges, "consume_chain_root", "Apple::Name");
    const DEdge* chain_banana =
        find_edge(edges, "consume_chain_root", "Banana::Name");
    cg::test::check(
        r,
        chain_apple != nullptr && chain_apple->confidence == 0.4,
        "multi-level chain closure reaches the leaf write-back (Apple)");
    cg::test::check(
        r,
        chain_banana != nullptr && chain_banana->confidence == 0.4,
        "multi-level chain closure reaches the leaf write-back (Banana)");
    // 链中间层消费（一层即达叶子）：完整闭包不得回退一层可达形态。
    const DEdge* mid_apple =
        find_edge(edges, "consume_chain_mid", "Apple::Name");
    const DEdge* mid_banana =
        find_edge(edges, "consume_chain_mid", "Banana::Name");
    cg::test::check(
        r,
        mid_apple != nullptr && mid_apple->confidence == 0.4,
        "mid-level entry keeps its direct candidates after the fix");
    cg::test::check(
        r,
        mid_banana != nullptr && mid_banana->confidence == 0.4,
        "mid-level entry keeps its direct candidates after the fix");
    // CRTP 模板特化基形态：实现类 KiwiImpl 经特化行 TFruitBase<KiwiImpl>
    // 继承接口（extends 边挂在主模板行上、特化行无 extends 出边）——
    // 后代闭包只走 extends 边时 allowed 面不含真实现。混合批 [ProxyFruit
    // （直连继承）, KiwiImpl（特化路径）] 是部分盲区形态：批内有面内类
    // 型时"全批面外整体不裁"的守卫不触发，闭包必须把特化行经
    // specializes 反向折算为结构派生，KiwiImpl 才不被裁掉饿死。
    const DEdge* kiwi =
        find_edge(edges, "consume_crtp_shell", "KiwiImpl::Kind");
    cg::test::check(
        r,
        kiwi != nullptr && kiwi->confidence == 0.4,
        "CRTP specialization-base implementation stays in the family "
        "face (0.4)");
    const DEdge* proxy =
        find_edge(edges, "consume_crtp_shell", "ProxyFruit::Kind");
    cg::test::check(
        r,
        proxy != nullptr && proxy->confidence == 0.4,
        "direct-extender sibling keeps its candidate (0.4)");
    const auto crtp = site_named(store, "consume_crtp_shell", "Kind");
    cg::test::check(
        r,
        crtp.has_value() && crtp->resolved,
        "CRTP shell slot stays resolved with both implementations");
}

/** @brief 虚族扇投入参：直连槽不存在的虚调用以 override 族同位槽收实参批。 */
void virtual_family_param_fanout(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "virtual-family-param-fanout");
    cg::test::check(
        r,
        sum.failed == 0,
        "virtual-family-param-fanout indexes cleanly");
    const std::vector<DEdge> edges = dispatch_edges(store);
    // StringImpl 代理穿透形态：proxy_keep 经接口指针调用（被调解析到
    // IStore::Keep 声明，无体无槽），payload 的动态并集 [PayloadA,
    // PayloadB] 扇投进族内每个有体 Keep 的 #p0 槽——两个实现体内的
    // p->Name() 站点各得双候选，may 超集按 0.4 档发候选边（不伪装唯一）。
    const DEdge* a_pa = find_edge(edges, "StoreA::Keep", "PayloadA::Name");
    const DEdge* a_pb = find_edge(edges, "StoreA::Keep", "PayloadB::Name");
    const DEdge* b_pa = find_edge(edges, "StoreB::Keep", "PayloadA::Name");
    const DEdge* b_pb = find_edge(edges, "StoreB::Keep", "PayloadB::Name");
    cg::test::check(
        r,
        a_pa != nullptr && a_pa->confidence == 0.4,
        "param fan-out yields the StoreA/PayloadA candidate (0.4)");
    cg::test::check(
        r,
        a_pb != nullptr && a_pb->confidence == 0.4,
        "param fan-out yields the StoreA/PayloadB candidate (0.4)");
    cg::test::check(
        r,
        b_pa != nullptr && b_pa->confidence == 0.4,
        "param fan-out yields the StoreB/PayloadA candidate (0.4)");
    cg::test::check(
        r,
        b_pb != nullptr && b_pb->confidence == 0.4,
        "param fan-out yields the StoreB/PayloadB candidate (0.4)");
    // 披露来源：被扇投槽的 reason 记名 param_flow_family（族并集救活
    // 面与直连流在披露层可区分）。
    const auto fed = site_named(store, "StoreA::Keep", "Name");
    cg::test::check(
        r,
        fed.has_value()
            && fed->candidates.find("param_flow_family") != std::string::npos,
        "param fan-out is disclosed via reason=param_flow_family");
    // 负例一：具体类接收者直连不扇投——NegaA 只进 NegaStoreA 的 #p0
    // （单候选唯一收敛 0.7），兄弟实现 NegaStoreB 体内站点不得拿到
    // NegaA 证据（已唯一解析站点走精确通道，不被 may 并集污染）。
    const DEdge* direct = find_edge(edges, "NegaStoreA::Keep", "NegaA::Tag");
    cg::test::check(
        r,
        direct != nullptr && direct->confidence == 0.7,
        "concrete receiver keeps the direct precise channel (0.7)");
    // 兄弟站点的证据面照旧不收扇投（静态决议启用前无任何 NegaA::Tag 边）：其
    // 无动态证据站点按宿主抽象直连（Nega::Tag 纯虚 × 全库唯一非纯
    // override），High 直连与扇投污染是两个不相干的面——污染守恒由
    // 下方 reason 断言钉住（无 param_flow_family 披露）。
    const DEdge* sibling = find_edge(edges, "NegaStoreB::Keep", "NegaA::Tag");
    cg::test::check(
        r,
        sibling != nullptr && sibling->confidence == 1.0,
        "the sibling site resolves via the abstract-host link (1.0)");
    const auto sibling_site = site_named(store, "NegaStoreB::Keep", "Tag");
    cg::test::check(
        r,
        sibling_site.has_value() && sibling_site->resolved
            && sibling_site->candidates.find("param_flow_family")
                   == std::string::npos
            && sibling_site->candidates.find("family_unique_override")
                   != std::string::npos,
        "the sibling site is abstract-host resolved, never fan-out fed");
    // 负例二：族内无体成员（声明无定义）无槽不投——DeclStoreA 体内
    // 没有任何站点证据，也不影响有体兄弟 DeclStoreB 照收扇投（单次
    // 调用单候选，唯一收敛 0.7）。
    cg::test::check(
        r,
        find_edge(edges, "DeclStoreA::Keep", "PayloadA::Name") == nullptr
            && find_edge(edges, "DeclStoreA::Keep", "PayloadB::Name")
                   == nullptr,
        "bodyless family member receives no fan-out");
    const DEdge* decl = find_edge(edges, "DeclStoreB::Keep", "PayloadA::Name");
    cg::test::check(
        r,
        decl != nullptr && decl->confidence == 0.7,
        "bodied sibling still receives the fan-out (0.7)");
    // 负例三：跨族隔离——不相关接口的实现类不得混入 Keep 族的候选。
    const auto isolated = site_named(store, "StoreA::Keep", "Name");
    cg::test::check(
        r,
        isolated.has_value()
            && isolated->candidates.find("RedColor") == std::string::npos,
        "unrelated families never leak into fan-out candidates");
    // 多级继承链：链根与中间层均为纯虚声明（族内一层邻居无体无槽），
    // 完整双向闭包必须跨过中间层到达叶子实现的形参槽——闭包退化成
    // "自身 + 直接邻居"一层时链根站点拿不到任何证据（漏救）。
    const DEdge* chain_pa =
        find_edge(edges, "ChainStoreA::Keep", "PayloadA::Name");
    const DEdge* chain_pb =
        find_edge(edges, "ChainStoreB::Keep", "PayloadB::Name");
    cg::test::check(
        r,
        chain_pa != nullptr && chain_pa->confidence == 0.4,
        "multi-level chain closure reaches the leaf param slot (A)");
    cg::test::check(
        r,
        chain_pb != nullptr && chain_pb->confidence == 0.4,
        "multi-level chain closure reaches the leaf param slot (B)");
}

/** @brief 件四：壳 move 字段贯穿（std::move 包壳变量 → 字段槽）；非
 *        字段 LHS 不得写字段槽。 */
void shell_move_field(R& r)
{
    db::GraphStore store{":memory:"};
    (void)index_fixture(store, "dispatch-evidence");
    const std::vector<DEdge> edges = dispatch_edges(store);
    // h.f_ = std::move(s)：壳变量的 pointee 集搬进字段槽，字段站点
    // （HolderMoveField::use 的 f_->f()）获得动态证据。
    const DEdge* moved = find_edge(edges, "HolderMoveField::use", "FwdImpl::f");
    cg::test::check(
        r,
        moved != nullptr && moved->confidence == 0.7,
        "shell-move field transport reaches the field site "
        "(0.7)");
    // 负例：局部变量 LHS（b = std::move(a)）不是字段贯穿——字段槽的
    // FieldFlow 行必须只有写侧穿透那一条（非字段 LHS 一条都不加）。
    std::size_t field_flow_rows = 0;
    for (const cg::db::TypeHintRow& row : store.all_type_hints())
    {
        if (row.source == static_cast<int>(cg::analysis::HintSource::FieldFlow)
            && row.var_name == "f_")
        {
            ++field_flow_rows;
        }
    }
    cg::test::check(
        r,
        field_flow_rows == 1,
        "non-field LHS adds no FieldFlow row");
}

const cg::test::Registrar reg_implicit_this{
    "analysis.implicit_this",
    &implicit_this_resolution};
const cg::test::Registrar reg_transparent_forwarder{
    "analysis.transparent_forwarder",
    &transparent_forwarder};
const cg::test::Registrar reg_writeback_union{
    "analysis.writeback_union",
    &writeback_union};
const cg::test::Registrar reg_virtual_family_writeback{
    "analysis.virtual_family_writeback",
    &virtual_family_writeback};
const cg::test::Registrar reg_virtual_family_param_fanout{
    "analysis.virtual_family_param_fanout",
    &virtual_family_param_fanout};

/**
 * @brief COM 根层巨族（AddRef/Release/QueryInterface）的接收者可达过
 *        滤：动态类型集被污染时多候选里接收者静态类型后代闭包之外的
 *        实现是运行时不可能目标，整族披露形态下被剔除。
 * @internal 负例一：接口静态根（闭包=全体实现）判据空转不改任何候选；
 *           负例二：全部候选不可达（闭包剔空）回退全候选——可达判据
 *           自身可能有 extends 缺边盲区，宁保持披露；单候选/已收敛唯
 *           一站点不启用过滤（收敛护栏已工作，不添乱）。CRTP 模板特
 *           化基形态：可达闭包把特化行经 specializes 反向折算为结构
 *           派生，特化路径真实现不被当闭包外误砍（部分盲区：全滤空
 *           回退只救全剔空形态）。
 */
void root_family_receiver_scope(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "recv-scope");
    cg::test::check(r, sum.failed == 0, "recv-scope indexes cleanly");
    const std::vector<DEdge> edges = dispatch_edges(store);
    // 污染形态：IPic* 接收者槽的动态集混入闭包外实现（C 风格转型保留
    // 操作数证据）——Release 多候选里 ToneA::Release 对 IPic* 接收者是
    // 运行时不可能目标，可达过滤剔除（边与候选双面）；PicA 同在闭包
    // 内保留，may 档 0.4 不伪装唯一。
    const DEdge* pic = find_edge(edges, "polluted_release", "PicA::Release");
    cg::test::check(
        r,
        pic != nullptr && pic->confidence == 0.4,
        "reachable candidate survives the receiver-scope clip (0.4)");
    cg::test::check(
        r,
        find_edge(edges, "polluted_release", "ToneA::Release") == nullptr,
        "out-of-scope implementation never gets an edge");
    const auto polluted = site_named(store, "polluted_release", "Release");
    cg::test::check(
        r,
        polluted.has_value() && polluted->resolved
            && polluted->candidates.find("ToneA") == std::string::npos
            && polluted->candidates.find("receiver_scope_narrowed")
                   != std::string::npos,
        "the clip is disclosed via reason=receiver_scope_narrowed");
    // 负例一：根协议静态根（闭包 = 全体实现）——判据空转，全部候选
    // 原样保留、披露后缀不出现（判据无贡献时不改写披露面）。
    const DEdge* root_pic = find_edge(edges, "root_release", "PicA::Release");
    const DEdge* root_tone = find_edge(edges, "root_release", "ToneA::Release");
    cg::test::check(
        r,
        root_pic != nullptr && root_pic->confidence == 0.4
            && root_tone != nullptr && root_tone->confidence == 0.4,
        "root-protocol receiver keeps its full-family disclosure");
    const auto rooted = site_named(store, "root_release", "Release");
    cg::test::check(
        r,
        rooted.has_value()
            && rooted->candidates.find("receiver_scope_narrowed")
                   == std::string::npos,
        "no-op scope check adds no disclosure suffix");
    // 负例二：全部候选不可达（IPic* 静态根收到两个 Tone 实现）——剔空
    // 回退全候选，两条候选边原样保留（宁保持披露）。
    cg::test::check(
        r,
        find_edge(edges, "orphan_release", "ToneA::Release") != nullptr
            && find_edge(edges, "orphan_release", "ToneB::Release") != nullptr,
        "fully-out-of-scope candidates fall back to the full set");
    // 单候选形态：唯一实现收敛 0.7（nearest_converged 既有路径），过
    // 滤不启用、档位与 reason 原样。
    const DEdge* single = find_edge(edges, "single_release", "PicA::Release");
    cg::test::check(
        r,
        single != nullptr && single->confidence == 0.7,
        "converged single candidate keeps its 0.7 channel untouched");
    // CRTP 模板特化基形态：GearImpl 经特化行 TGearBase<GearImpl> 继承
    // IGear（extends 边挂在主模板行上）——可达闭包折算特化行后真实现
    // 留在界内；部分盲区形态（动态集 = 界内直连实现 DirectGear + 界外
    // ToneA + 特化路径 GearImpl）下全滤空回退救不了被误砍的 GearImpl，
    // 只有 specializes 反向折算能保住它；界外 ToneA 照常被剔。
    const DEdge* gear = find_edge(edges, "crtp_release", "GearImpl::Release");
    cg::test::check(
        r,
        gear != nullptr && gear->confidence == 0.4,
        "specialization-base implementation stays reachable (0.4)");
    const DEdge* direct_gear =
        find_edge(edges, "crtp_release", "DirectGear::Release");
    cg::test::check(
        r,
        direct_gear != nullptr && direct_gear->confidence == 0.4,
        "direct extender keeps its narrowed candidate (0.4)");
    cg::test::check(
        r,
        find_edge(edges, "crtp_release", "ToneA::Release") == nullptr,
        "out-of-scope implementation is still narrowed away");
    const auto crtp = site_named(store, "crtp_release", "Release");
    cg::test::check(
        r,
        crtp.has_value() && crtp->resolved
            && crtp->candidates.find("receiver_scope_narrowed")
                   != std::string::npos
            && crtp->candidates.find("ToneA") == std::string::npos,
        "CRTP receiver scope keeps the real implementation in scope");
}

const cg::test::Registrar reg_root_family_receiver_scope{
    "analysis.root_family_receiver_scope",
    &root_family_receiver_scope};

/**
 * @brief receiver_static 列的分离语义：parse 首写接收者的纯声明静态
 *        类型，dispatch 写回只扩 receiver_types（静态∪动态披露并集），
 *        静态判证列在整轮提交后保持纯净。
 * @internal 一列双载是温启动批边数膨胀的根因。整轮 index（parse 首写
 *           + dispatch 写回）之后静态列必须仍只含声明面：写回若把
 *           并集覆写进静态列，Polluted 站点的动态类型（PicA/ToneA 形参
 *           槽污染面）就会在场，本例红；parse 漏写静态列，IPic 缺席，
 *           同红。root_release 对照站（静态根 IRoot）同理两列分离。
 */
void receiver_static_column_purity(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "recv-scope");
    cg::test::check(r, sum.failed == 0, "recv-scope indexes cleanly");
    const auto polluted = site_named(store, "polluted_release", "Release");
    cg::test::check(r, polluted.has_value(), "polluted_release site present");
    if (polluted.has_value())
    {
        cg::test::check(
            r,
            polluted->receiver_static.find("|IPic|") != std::string::npos
                && polluted->receiver_static.find("PicA") == std::string::npos
                && polluted->receiver_static.find("ToneA") == std::string::npos,
            "receiver_static keeps the declared-only face after the "
            "dispatch write-back");
        cg::test::check(
            r,
            polluted->receiver_types.find("|IPic|") != std::string::npos
                && polluted->receiver_types.find("|PicA|") != std::string::npos
                && polluted->receiver_types.find("|ToneA|")
                       != std::string::npos,
            "receiver_types carries the static-union-dynamic disclosure");
    }
    const auto rooted = site_named(store, "root_release", "Release");
    cg::test::check(
        r,
        rooted.has_value()
            && rooted->receiver_static.find("|IRoot|") != std::string::npos
            && rooted->receiver_static.find("|PicA|") == std::string::npos,
        "root-protocol site keeps its static column declared-only");
}

const cg::test::Registrar reg_receiver_static_purity{
    "analysis.receiver_static_column_purity",
    &receiver_static_column_purity};

/**
 * @brief 派发装载的静态判证面读 receiver_static 列：披露列
 *        receiver_types 被篡改成罩住全族的宽并集后重跑，接收者可达
 *        收窄行为必须纹丝不动。
 * @internal 篡改模拟温启动库上轮写回的更宽并集（修复前披露列被装载
 *           反读当静态面：闭包罩住全部候选，scoped==candidates，收窄
 *           分支不触发，ToneA 假边整族披露）。静态列保持 [IPic] 时
 *           ToneA 必须仍被剔出候选。
 */
void dispatch_static_face_reads_static_column(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "recv-scope");
    cg::test::check(r, sum.failed == 0, "recv-scope indexes cleanly");
    const auto polluted = site_named(store, "polluted_release", "Release");
    cg::test::check(r, polluted.has_value(), "polluted_release site present");
    if (!polluted.has_value())
    {
        return;
    }
    // 全族宽并集（IRoot 生态全体实现 + 接口），拼进披露列——闭包罩住
    // Release 族的全部候选（PicA/PicB/ToneA/ToneB）。
    std::vector<std::string> family;
    for (const std::string_view name :
         {"IRoot", "IPic", "PicA", "PicB", "ITone", "ToneA", "ToneB"})
    {
        const cg::db::SymId id = symbol_id(store, name);
        const auto          row = cg::db::get_symbol(store, id);
        if (row.has_value())
        {
            family.push_back(row->unique_key);
        }
    }
    cg::test::check(
        r,
        family.size() == 7,
        "the whole IRoot family resolves to keys");
    store.exec(
        std::format(
            "UPDATE call_sites SET receiver_types='{}' WHERE site_id={}",
            cg::analysis::json_string_array(family),
            polluted->id));
    const cg::analysis::StubTypeOracle   oracle;
    const cg::analysis::PropagationState state =
        cg::analysis::run(store, oracle);
    const cg::analysis::DispatchResult dispatch =
        cg::analysis::resolve(store, state);
    const cg::analysis::ResolvedCallSite* site =
        resolved_site_of(dispatch, polluted->id);
    bool has_tone = false;
    bool narrowed = false;
    if (site != nullptr)
    {
        for (const cg::analysis::DispatchCandidate& c : site->candidates)
        {
            has_tone =
                has_tone || c.target_key.find("|ToneA|") != std::string::npos;
            narrowed = narrowed
                       || c.reason.find("receiver_scope_narrowed")
                              != std::string::npos;
        }
    }
    cg::test::check(
        r,
        site != nullptr && site->resolved && !has_tone && narrowed,
        "the static face stays clean no matter how wide the disclosure "
        "column is");
}

const cg::test::Registrar reg_static_face_source{
    "analysis.dispatch_static_face_reads_static_column",
    &dispatch_static_face_reads_static_column};
const cg::test::Registrar reg_shell_move_field{
    "analysis.shell_move_field",
    &shell_move_field};

// ------------------------------------------------- 派发侧接收面小件 --

/**
 * @brief 壳剥 pointee 实参：接收者声明类型是透传壳类
 *        模板实例时，壳的 pointee 实参记录 key 追加进静态类型——叶子
 *        实参经家族唯一覆盖唯一决议；界外壳（标准库）自身 key 为空、
 *        实参界内时由实参独自承载静态面。
 * @internal 负例一：壳实参接口有多实现——补根后走既有降档路径不猜
 *           （收窄候选不发推断边）。负例二：非类型形参前置的壳（own
 *           形参下标域拒绝，定位不到可剥的实参位）不得追加。
 */
void recvshell_pointee_resolution(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "recvshell");
    cg::test::check(r, sum.failed == 0, "recvshell indexes cleanly");
    const std::vector<DEdge> edges = dispatch_edges(store);
    // 正例：界内壳 + 叶子实参 → 静态类型同时携带壳与实参两键，家族
    // 唯一非纯覆盖唯一决议（1.0）。
    const DEdge* leaf = find_edge(edges, "shell_leaf", "Leaf::f");
    cg::test::check(
        r,
        leaf != nullptr && leaf->confidence == 1.0,
        "own shell with leaf pointee resolves at 1.0");
    const auto leaf_site = site_named(store, "shell_leaf", "f");
    cg::test::check(
        r,
        leaf_site.has_value()
            && leaf_site->receiver_types.find("OwnShell") != std::string::npos
            && leaf_site->receiver_types.find("Leaf") != std::string::npos,
        "shell site carries both shell and pointee keys");
    // 形态：界外壳（标准库）——壳 key 界外为空；本 libclang 对界外主模
    // 板的 pattern/定义游标均不暴露成员，透传判据无从取数（漏收方向），
    // 站点由工厂返回槽的动态证据决议（既有机制，不依赖剥壳）。
    const DEdge* std_leaf = find_edge(edges, "std_shell_leaf", "Leaf::f");
    cg::test::check(
        r,
        std_leaf != nullptr && std_leaf->confidence >= 0.7,
        "std shell leaf pointee resolves via factory evidence");
    const auto std_param = site_named(store, "std_shell_param", "f");
    cg::test::check(
        r,
        std_param.has_value() && !std_param->resolved
            && std_param->receiver_types.find("Leaf") == std::string::npos,
        "std shell param is never unwrapped (external pattern invisible)");
    // 形态：字段壳（隐式 this 字段接收者）同款剥壳决议。
    const DEdge* held = find_edge(edges, "Holder::use", "Leaf::f");
    cg::test::check(
        r,
        held != nullptr && held->confidence == 1.0,
        "shell field receiver resolves at 1.0");
    // 形态：壳 + 构造动态证据（new Impl2a 直证据）——剥壳键在场（静
    // 态面三键），决议由既有动态路径给出 1.0。
    const DEdge* multi = find_edge(edges, "shell_multi", "Impl2a::g");
    cg::test::check(
        r,
        multi != nullptr && multi->confidence == 1.0,
        "shell with construction evidence resolves at 1.0");
    const auto multi_site = site_named(store, "shell_multi", "g");
    cg::test::check(
        r,
        multi_site.has_value()
            && multi_site->receiver_types.find("IAbst2") != std::string::npos,
        "unwrapped interface key joins the shell site static face");
    // 负例：壳形参无构造/工厂证据——壳自身键作动态证据与家族无交集，
    // 剥壳键在场仍降档不猜：无推断边、站点不 resolved。
    const DEdge* multi_param =
        find_edge(edges, "shell_multi_param", "Impl2a::g");
    cg::test::check(
        r,
        multi_param == nullptr || multi_param->confidence == 0.0,
        "multi-impl shell param never yields an inferred edge");
    const auto mp_site = site_named(store, "shell_multi_param", "g");
    cg::test::check(
        r,
        mp_site.has_value() && !mp_site->resolved
            && mp_site->receiver_types.find("IAbst2") != std::string::npos,
        "multi-impl shell param stays unresolved with the unwrapped key");
    // 负例：非类型形参前置的壳——own 形参下标域拒绝，剥壳必须跳过
    // （静态面不得混入实参键）。
    const auto mixed_site = site_named(store, "shell_mixed", "g");
    cg::test::check(
        r,
        mixed_site.has_value()
            && mixed_site->receiver_types.find("IAbst2") == std::string::npos,
        "non-type-param-first shell is never unwrapped");
}

/**
 * @brief 接收者声明面回退：有名接收者但站点静态类型
 *        空——同定位域的声明行在库时用其声明面类型补静态根，叶子声明
 *        经家族唯一覆盖唯一决议（reason=receiver_declared_unique）。
 * @internal 站点静态面缺口用库行清空模拟（界外/宏产物形态的采集缺
 *           口在夹具内无法自然复现，type_hints 声明行即库内事实）。
 *           负例：多实现接口声明（局部与形参两域）补根后仍降档收窄
 *           不猜（不 resolved）。
 */
void receiver_declared_root(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "recvshell");
    cg::test::check(r, sum.failed == 0, "recvshell indexes cleanly");
    const std::optional<cg::db::CallSiteRow> leaf_site =
        site_named(store, "declared_leaf_host", "f");
    const std::optional<cg::db::CallSiteRow> multi_site =
        site_named(store, "declared_multi_host", "g");
    const std::optional<cg::db::CallSiteRow> param_site =
        site_named(store, "declared_param_host", "g");
    cg::test::check(
        r,
        leaf_site.has_value() && multi_site.has_value()
            && param_site.has_value(),
        "declared-root hosts produce their call sites");
    if (!leaf_site.has_value() || !multi_site.has_value()
        || !param_site.has_value())
    {
        return;
    }
    // 模拟采集面静态缺口：清空三个宿主站点的 receiver_static（装载判证
    // 列），声明行（type_hints 的 Declared 行）保持原样。
    store.exec(
        std::format(
            "UPDATE call_sites SET receiver_static='[]' WHERE site_id IN "
            "({},{},{})",
            leaf_site->id,
            multi_site->id,
            param_site->id));
    const cg::analysis::StubTypeOracle   oracle;
    const cg::analysis::PropagationState state =
        cg::analysis::run(store, oracle);
    const cg::analysis::DispatchResult dispatch =
        cg::analysis::resolve(store, state);
    // 正例：叶子声明（Declared 行静态面=[Leaf]）补根 → 家族唯一覆盖
    // 唯一决议，reason 区分声明面来源。
    const cg::analysis::ResolvedCallSite* leaf =
        resolved_site_of(dispatch, leaf_site->id);
    cg::test::check(
        r,
        leaf != nullptr && leaf->resolved && leaf->candidates.size() == 1
            && leaf->candidates.front().reason == "receiver_declared_unique",
        "declared leaf root resolves uniquely via receiver_declared_"
        "unique");
    // 负例：多实现接口声明补根后仍降档不猜（不 resolved，不发推断边）。
    const cg::analysis::ResolvedCallSite* multi =
        resolved_site_of(dispatch, multi_site->id);
    cg::test::check(
        r,
        multi != nullptr && !multi->resolved,
        "multi-impl declared root stays unresolved (no "
        "guessing)");
    // 负例（形参域）：形参声明行同样带静态面（Declared 行 type_set 非
    // 空）且定位域落在调用方函数域——补根照常发生，但接口多实现降档
    // 收窄不猜（不 resolved，fallback 仍是动态证据缺失档）。
    const cg::analysis::ResolvedCallSite* param =
        resolved_site_of(dispatch, param_site->id);
    cg::test::check(
        r,
        param != nullptr && !param->resolved
            && param->fallback_reason.find("no_dynamic_type_evidence")
                   != std::string::npos,
        "parameter declaration carries no static face to "
        "backfill");
}

const cg::test::Registrar reg_recvshell_pointee{
    "analysis.recvshell.pointee",
    &recvshell_pointee_resolution};
const cg::test::Registrar reg_receiver_declared_root{
    "analysis.recvshell.declared_root",
    &receiver_declared_root};

/**
 * @brief PropagatedHint 的逐字段相等谓词。
 *
 * @internal warm 预装载与快照往返两个等价测试共用；结构新增字段时
 *           须同步此清单，漏改只会静默弱化等价校验。
 */
[[nodiscard]]
auto propagated_hint_equal(
    const cg::analysis::PropagatedHint& x,
    const cg::analysis::PropagatedHint& y) -> bool
{
    return x.owner_key == y.owner_key && x.var_name == y.var_name
           && x.types == y.types && x.static_types == y.static_types
           && x.confidence == y.confidence && x.source == y.source
           && x.reason == y.reason && x.truncated_here == y.truncated_here
           && x.alias_src == y.alias_src && x.ret_src == y.ret_src
           && x.from_warm == y.from_warm;
}

/**
 * @brief 跨提交驻留的 warm 预装载路径与全表读路径等价。
 *
 * @internal 同一库同一脏集跑两次增量 run：第一次全表装载
 *           （warm_preloaded 为空，IncrementalPlan.warm 填充），把装载
 *           到的 warm 行集当作驻留传入第二次（模拟提交段驻留命中——
 *           驻留与库行恒等的前提由其同步协议背书，此处固化该前提验
 *           证传播侧双路径等价）。两次的传播终态必须逐项相等。
 */
void warm_preloaded_equivalence(R& r)
{
    db::GraphStore                store{":memory:"};
    const cg::graph::IndexSummary sum =
        index_fixture(store, "dispatch-evidence");
    cg::test::check(r, sum.failed == 0, "dispatch-evidence indexes cleanly");
    // 脏集 = 库里任一文件（行脏种子触发闭包重算与 warm 回填混合）。
    const std::vector<cg::db::FileRow>  files = cg::db::all_files(store);
    const std::optional<cg::db::FileId> dirty_fid =
        files.empty() ? std::optional<cg::db::FileId>{}
                      : std::optional<cg::db::FileId>{files.front().id};
    cg::test::check(r, dirty_fid.has_value(), "fixture has a tracked file");
    if (!dirty_fid.has_value())
    {
        return;
    }
    std::unordered_set<cg::db::FileId> dirty{*dirty_fid};
    const cg::analysis::StubTypeOracle oracle;
    // 第一次：全表读路径。
    cg::analysis::IncrementalPlan plan_a;
    plan_a.active = true;
    plan_a.dirty_files = &dirty;
    const cg::analysis::PropagationState state_a =
        cg::analysis::run(store, oracle, nullptr, &plan_a);
    cg::test::check(
        r,
        plan_a.warm_loaded == &plan_a.warm,
        "table-scan run exposes its own warm map");
    cg::test::check(
        r,
        state_a.incremental && !plan_a.degraded,
        "table-scan incremental run converges");
    // 第二次：同一输入，warm 以预装载（驻留形态）提供。
    cg::analysis::IncrementalPlan plan_b;
    plan_b.active = true;
    plan_b.dirty_files = &dirty;
    plan_b.warm_preloaded = plan_a.warm_loaded;
    const cg::analysis::PropagationState state_b =
        cg::analysis::run(store, oracle, nullptr, &plan_b);
    cg::test::check(
        r,
        plan_b.warm_loaded == plan_a.warm_loaded,
        "preloaded run adopts the residency view");
    cg::test::check(
        r,
        state_b.incremental && !plan_b.degraded,
        "preloaded incremental run converges");
    // 终态逐项相等（hints 全字段、观测计数、增量标记）。
    bool hints_equal = state_a.hints.size() == state_b.hints.size()
                       && state_a.sites.size() == state_b.sites.size()
                       && state_a.rounds == state_b.rounds
                       && state_a.work_items == state_b.work_items;
    if (hints_equal)
    {
        for (std::size_t i = 0; i < state_a.hints.size(); ++i)
        {
            const cg::analysis::PropagatedHint& x = state_a.hints[i];
            const cg::analysis::PropagatedHint& y = state_b.hints[i];
            if (!propagated_hint_equal(x, y))
            {
                hints_equal = false;
                break;
            }
        }
    }
    cg::test::check(
        r,
        hints_equal,
        "preloaded warm path matches the table-scan path");
}

const cg::test::Registrar reg_warm_preloaded_equivalence{
    "analysis.warm_preloaded_equivalence",
    &warm_preloaded_equivalence};

/**
 * @brief 槽侧快照的往返等价：全表装载路径装配快照落盘，恢复路径（无
 *        脏批与指纹脏批两形态）与全表路径的传播终态逐项相等。
 *
 * @internal 三段：基准全量增量（装配 dump）→ 无脏恢复（零脏集，全快
 *           照，槽序与装载序一致，含轮数全等）→ 指纹脏批恢复（改一条
 *           指纹触发该文件槽整槽重建；行内容未变故终态仍逐项相等，
 *           但槽序=保留序+重建序，轮数不断言）。负例（seq 失配/坏头
 *           弃快照走全表）在快照格式往返 case 内覆盖。
 */
/** 传播态槽内提示按 (owner_key, var_name) 排序的指针视图。 */
[[nodiscard]]
auto hints_sorted_by_key(const cg::analysis::PropagationState& s)
    -> std::vector<const cg::analysis::PropagatedHint*>
{
    std::vector<const cg::analysis::PropagatedHint*> v;
    v.reserve(s.hints.size());
    for (const cg::analysis::PropagatedHint& h : s.hints)
    {
        v.push_back(&h);
    }
    std::ranges::sort(
        v,
        [](const cg::analysis::PropagatedHint* x,
           const cg::analysis::PropagatedHint* y)
        {
            return std::tie(x->owner_key, x->var_name)
                   < std::tie(y->owner_key, y->var_name);
        });
    return v;
}

/** 槽 (owner 子串, 槽名) 的类型集是否含实现类。 */
[[nodiscard]]
auto slot_has_impl_type(
    cg::db::GraphStore& store,
    std::string_view    domain,
    std::string_view    var) -> bool
{
    for (const cg::db::AnalysisSlotRow& row : store.all_analysis_slots())
    {
        if (store.str_of(row.id.owner).find(domain) != std::string::npos
            && store.str_of(row.id.var) == var)
        {
            return store.type_set_text(row.type_ids).find("ImplFoo")
                   != std::string::npos;
        }
    }
    return false;
}

/** 类型提示行 owner 符号的限定名（解析不出给空）。 */
[[nodiscard]]
auto hint_owner_name(cg::db::GraphStore& store, const cg::db::TypeHintRow& row)
    -> std::string
{
    const auto s = cg::db::get_symbol(store, row.owner_id);
    return s ? s->qualified_name : std::string{};
}

/** 按模式生成对齐字组（0=全 0、1=全 1、2=伪随机稠密、3=稀疏位）。 */
[[nodiscard]]
auto make_bit_words(std::mt19937_64& rng, std::size_t n, unsigned kind)
    -> cg::analysis::propagate_detail::AlignedWords
{
    cg::analysis::propagate_detail::AlignedWords v(n, 0);
    for (std::size_t i = 0; i < n; ++i)
    {
        if (kind == 1)
        {
            v[i] = ~0ULL;
        }
        else if (kind == 2)
        {
            v[i] = rng();
        }
        else if (kind == 3)
        {
            v[i] = (1ULL << (rng() % 64)) | (1ULL << (rng() % 64));
        }
    }
    return v;
}

/** 传播态里 (owner 子串, 槽名) 命中的首条提示（未命中给空）。 */
[[nodiscard]]
auto propagated_hint_of(
    const cg::analysis::PropagationState& s,
    std::string_view                      fn,
    std::string_view var) -> const cg::analysis::PropagatedHint*
{
    for (const cg::analysis::PropagatedHint& h : s.hints)
    {
        if (h.owner_key.find(fn) != std::string::npos && h.var_name == var)
        {
            return &h;
        }
    }
    return nullptr;
}

/** 两传播态按键序逐项相等（集合语义；脏批恢复路径用）。 */
[[nodiscard]]
auto hints_equal_by_key(
    const cg::analysis::PropagationState& a,
    const cg::analysis::PropagationState& b) -> bool
{
    if (a.hints.size() != b.hints.size() || a.sites.size() != b.sites.size())
    {
        return false;
    }
    const auto va = hints_sorted_by_key(a);
    const auto vb = hints_sorted_by_key(b);
    for (std::size_t i = 0; i < va.size(); ++i)
    {
        if (!propagated_hint_equal(*va[i], *vb[i]))
        {
            return false;
        }
    }
    return true;
}

/** 两传播态逐槽相等（失败携带首差异说明；同槽序路径用）。 */
[[nodiscard]]
auto hints_equal_in_order(
    const cg::analysis::PropagationState& a,
    const cg::analysis::PropagationState& b) -> std::expected<void, std::string>
{
    if (a.hints.size() != b.hints.size() || a.sites.size() != b.sites.size())
    {
        return std::unexpected(
            std::format(
                "counts hints {} vs {} sites {} vs {}",
                a.hints.size(),
                b.hints.size(),
                a.sites.size(),
                b.sites.size()));
    }
    for (std::size_t i = 0; i < a.hints.size(); ++i)
    {
        if (!propagated_hint_equal(a.hints[i], b.hints[i]))
        {
            return std::unexpected(
                std::format(
                    "slot#{} {}::{} types{} [{}] vs [{}] "
                    "static{}conf{}src{}"
                    "reason{}trunc{}alias{}ret{}warm{}",
                    i,
                    a.hints[i].owner_key,
                    a.hints[i].var_name,
                    a.hints[i].types == b.hints[i].types ? "=" : "!",
                    a.hints[i].types.size(),
                    b.hints[i].types.size(),
                    a.hints[i].static_types == b.hints[i].static_types ? "="
                                                                       : "!",
                    a.hints[i].confidence == b.hints[i].confidence ? "=" : "!",
                    a.hints[i].source == b.hints[i].source ? "=" : "!",
                    a.hints[i].reason == b.hints[i].reason ? "=" : "!",
                    a.hints[i].truncated_here == b.hints[i].truncated_here
                        ? "="
                        : "!",
                    a.hints[i].alias_src == b.hints[i].alias_src ? "=" : "!",
                    a.hints[i].ret_src == b.hints[i].ret_src ? "=" : "!",
                    a.hints[i].from_warm == b.hints[i].from_warm ? "=" : "!"));
        }
    }
    return {};
}

/** 符号行编号对应的唯一键（找不到给空串）。 */
[[nodiscard]]
auto symbol_key_of(
    const std::vector<cg::db::IndexRow>& symbols,
    std::int64_t                         id) -> std::string
{
    for (const cg::db::IndexRow& row : symbols)
    {
        if (row.id == id)
        {
            return row.unique_key;
        }
    }
    return {};
}

/** 一段文件字节在给定身份串下的整体哈希（与库里的记法一致）。 */
[[nodiscard]]
auto snapshot_hash_of(std::string_view bytes, std::string_view identity)
    -> std::uint64_t
{
    return cg::analysis::snap::file_hash(
        std::as_bytes(std::span{bytes}),
        identity);
}

/** @brief 写成临时文件的快照：路径、文件字节与配对的恢复请求。 */
struct SnapshotFormatFile
{
    std::filesystem::path              path;
    std::string                        bytes;
    cg::analysis::snap::RestoreRequest req;
    bool                               written = false;
};

/**
 * @brief 把一份快照序列化并写成临时文件；恢复请求带的哈希与字节数与库
 *        里的记法一致（与提交段的写法一致：指纹基线由调用方先填进
 *        dump）。序列化失败或写文件失败时 written 为假。
 */
[[nodiscard]]
auto write_snapshot_format_file(
    std::string_view                        prefix,
    const cg::analysis::snap::SnapshotData& data) -> SnapshotFormatFile
{
    namespace snap = cg::analysis::snap;
    const std::string identity = snap::program_identity(
        static_cast<std::uint32_t>(cg::analysis::analysis_slots_ver));
    SnapshotFormatFile out;
    out.bytes = snap::serialize(data, identity);
    if (out.bytes.empty())
    {
        return out;
    }
    out.path = cg::util::platform::unique_temp_path(
        std::filesystem::temp_directory_path() / std::string{prefix});
    out.written = cg::util::platform::atomic_write_file(out.path, out.bytes);
    out.req.path = out.path;
    out.req.expected_bytes = out.bytes.size();
    out.req.expected_hash = snapshot_hash_of(out.bytes, identity);
    return out;
}

/**
 * @brief 把一份合成好的快照写成文件，返回文件路径与带哈希、字节数的恢
 *        复请求。
 *
 * @internal 序列化失败时请求的字节数为零，调用方据此早退。
 */
[[nodiscard]]
auto write_snapshot_file(
    std::string_view                        prefix,
    const cg::analysis::snap::SnapshotData& dump)
    -> std::pair<std::filesystem::path, cg::analysis::snap::RestoreRequest>
{
    const SnapshotFormatFile file = write_snapshot_format_file(prefix, dump);
    return {file.path, file.req};
}

namespace
{

    /**
     * @brief 找到指定文件在库内的首条指纹记录并执行改写回调。
     */
    template <typename Fn>
    [[nodiscard]]
    auto update_first_fingerprint(
        cg::db::GraphStore& store,
        cg::db::FileId      file_id,
        Fn&&                fn) -> bool
    {
        for (const cg::db::FingerprintRow& fp : cg::db::all_fingerprints(store))
        {
            if (fp.file_id == file_id)
            {
                fn(fp);
                return true;
            }
        }
        return false;
    }

    /**
     * @brief 改写指定文件在库内首条指纹记录的命令摘要以触发快照指纹键变化。
     *
     * @param store   待改写指纹表的图数据库句柄。
     * @param file_id 要触发指纹键变化的目标文件编号。
     * @return 找到并改写成功返回真；库内无该文件指纹行返回假。
     */
    [[nodiscard]]
    auto mutate_fingerprint_digest(
        cg::db::GraphStore& store,
        cg::db::FileId      file_id) -> bool
    {
        return update_first_fingerprint(
            store,
            file_id,
            [&](const cg::db::FingerprintRow& fp)
            {
                store.erase_fingerprint(fp.file_id, fp.cmd_digest);
                cg::db::FingerprintRow mutated = fp;
                mutated.cmd_digest += "#changed";
                store.set_fingerprint(mutated);
            });
    }

    /**
     * @brief 仅递增指定文件首条指纹记录的修改时间与大小（保持键不变）。
     */
    [[nodiscard]]
    auto touch_fingerprint_meta(
        cg::db::GraphStore& store,
        cg::db::FileId      file_id) -> bool
    {
        return update_first_fingerprint(
            store,
            file_id,
            [&](const cg::db::FingerprintRow& fp)
            {
                cg::db::FingerprintRow mutated = fp;
                mutated.mtime_ns += 1;
                mutated.size += 1;
                store.set_fingerprint(mutated);
            });
    }

} // namespace

void snapshot_roundtrip_equivalence(R& r)
{
    db::GraphStore                store{":memory:"};
    const cg::graph::IndexSummary sum =
        index_fixture(store, "dispatch-evidence");
    cg::test::check(r, sum.failed == 0, "dispatch-evidence indexes cleanly");
    const std::vector<cg::db::FileRow> files = cg::db::all_files(store);
    cg::test::check(r, !files.empty(), "fixture has tracked files");
    if (files.empty())
    {
        return;
    }
    const cg::analysis::StubTypeOracle oracle;

    // 基准：全表装载 + 快照合成（模拟 dispatch_commit 的写侧语义：指纹
    // 基线 = 提交后的全表指纹，哈希与字节数按库里的记法）。
    std::unordered_set<cg::db::FileId> no_dirty;
    cg::analysis::IncrementalPlan      plan_a;
    plan_a.active = true;
    plan_a.dirty_files = &no_dirty;
    cg::analysis::snap::SnapshotData dump;
    plan_a.snap_dump = &dump;
    const cg::analysis::PropagationState state_a =
        cg::analysis::run(store, oracle, nullptr, &plan_a);
    cg::test::check(
        r,
        state_a.incremental && !plan_a.degraded,
        "baseline incremental run converges");
    dump.fingerprints = cg::db::all_fingerprints(store);
    const SnapshotFormatFile file_a =
        write_snapshot_format_file("ccg-snap-roundtrip.snap", dump);
    const auto& snap_path = file_a.path;
    const auto& req = file_a.req;
    cg::test::check(
        r,
        req.expected_bytes != 0,
        "snapshot serializes and is written");
    if (req.expected_bytes == 0)
    {
        return;
    }

    // 路径一：无脏恢复（零脏集全快照），同时让热启动这一轮合成新快照。
    cg::analysis::snap::SnapshotData dump_b;
    cg::analysis::IncrementalPlan    plan_b;
    plan_b.active = true;
    plan_b.dirty_files = &no_dirty;
    plan_b.snap_request = &req;
    plan_b.snap_dump = &dump_b;
    const cg::analysis::PropagationState state_b =
        cg::analysis::run(store, oracle, nullptr, &plan_b);
    cg::test::check(
        r,
        plan_b.snap_hit,
        "clean restore hits (miss=" + plan_b.snap_miss_reason + ")");
    cg::test::check(
        r,
        plan_b.warm_from_snap,
        "restored warm comes from the snapshot records");
    cg::test::check(
        r,
        state_b.incremental && !plan_b.degraded,
        "clean restored run converges");
    const std::expected<void, std::string> equal_b =
        hints_equal_in_order(state_a, state_b);
    cg::test::check(
        r,
        equal_b.has_value(),
        "clean restored run matches the table-scan path"
            + (equal_b ? std::string{} : " | " + equal_b.error()));
    cg::test::check(
        r,
        state_a.rounds == state_b.rounds,
        std::format(
            "rounds: table={} restored={}",
            state_a.rounds,
            state_b.rounds));
    cg::test::check(
        r,
        state_a.work_items == state_b.work_items,
        std::format(
            "work: table={} restored={}",
            state_a.work_items,
            state_b.work_items));
    // 热启动这一轮合成的新快照：再恢复一轮，与热启动那一轮逐槽同序；
    // 合成后的区段没有死区（每个整数都被某条记录的初始集或终态集引用）。
    dump_b.fingerprints = cg::db::all_fingerprints(store);
    const SnapshotFormatFile file_b =
        write_snapshot_format_file("ccg-snap-roundtrip-2.snap", dump_b);
    const auto& snap_path_b = file_b.path;
    const auto& req_b = file_b.req;
    cg::test::check(
        r,
        req_b.expected_bytes != 0,
        "the warm round composes a new snapshot");
    cg::test::check(
        r,
        file_b.bytes == file_a.bytes,
        "the clean warm round writes the same snapshot bytes "
        "as the table-scan round");
    {
        std::vector<char> referenced(dump_b.arena.size(), 0);
        for (const cg::analysis::snap::SlotRec& rec : dump_b.slots)
        {
            std::fill_n(referenced.begin() + rec.init_off, rec.init_len, 1);
            std::fill_n(referenced.begin() + rec.warm_off, rec.warm_len, 1);
        }
        cg::test::check(
            r,
            std::ranges::all_of(referenced, [](char c) { return c != 0; }),
            "the composed arena has no dead segment");
    }
    if (req_b.expected_bytes != 0)
    {
        cg::analysis::IncrementalPlan plan_bb;
        plan_bb.active = true;
        plan_bb.dirty_files = &no_dirty;
        plan_bb.snap_request = &req_b;
        const cg::analysis::PropagationState state_bb =
            cg::analysis::run(store, oracle, nullptr, &plan_bb);
        cg::test::check(
            r,
            plan_bb.snap_hit && !plan_bb.degraded,
            "the second-round restore hits and converges");
        cg::test::check(
            r,
            hints_equal_in_order(state_b, state_bb).has_value(),
            "two warm rounds equal the cold round slot by slot");
        std::error_code ec2;
        std::filesystem::remove(snap_path_b, ec2);
    }

    // 路径二前先验：只改指纹的 mtime_ns 与 size（键不变）→ 快照命中、报的
    // 脏文件为零、重建的槽为零。
    const cg::db::FileId touched = files.front().id;
    cg::test::check(
        r,
        touch_fingerprint_meta(store, touched),
        "mutated mtime_ns and size on one fingerprint row");
    {
        cg::analysis::IncrementalPlan plan_touch;
        plan_touch.active = true;
        plan_touch.dirty_files = &no_dirty;
        plan_touch.snap_request = &req;
        const cg::analysis::PropagationState state_touch =
            cg::analysis::run(store, oracle, nullptr, &plan_touch);
        cg::test::check(
            r,
            plan_touch.snap_hit && plan_touch.snap_dirty_files == 0
                && plan_touch.snap_rebuilt_slots == 0 && state_touch.incremental
                && !plan_touch.degraded,
            "mutating mtime_ns and size alone yields zero dirty files and zero "
            "rebuilt slots");
    }

    // 路径二：指纹键脏批（改一条指纹的 cmd_digest → 该文件槽整槽重建；
    // 行内容未变，终态仍与基准逐项相等）。
    cg::test::check(
        r,
        mutate_fingerprint_digest(store, touched),
        "changed cmd_digest on one fingerprint row");
    cg::analysis::snap::SnapshotData dump_c;
    cg::analysis::IncrementalPlan    plan_c;
    plan_c.active = true;
    plan_c.dirty_files = &no_dirty;
    plan_c.snap_request = &req;
    plan_c.snap_dump = &dump_c;
    const cg::analysis::PropagationState state_c =
        cg::analysis::run(store, oracle, nullptr, &plan_c);
    cg::test::check(r, plan_c.snap_hit, "delta restore hits");
    cg::test::check(
        r,
        plan_c.snap_dirty_files == 1,
        "fingerprint delta yields exactly one dirty file");
    cg::test::check(
        r,
        plan_c.snap_rebuilt_slots > 0,
        "dirty file slots are rebuilt from SQL");
    cg::test::check(
        r,
        state_c.incremental && !plan_c.degraded,
        "delta restored run converges");
    cg::test::check(
        r,
        hints_equal_by_key(state_a, state_c),
        "delta restored run matches the table-scan path");
    // 带改动的热启动这一轮也写一份快照：记录按线索表的读出次序排，不带
    // 着内存里"保留槽在前、重建槽在后"的次序，所以与冷启动写出的逐字节
    // 相同；读回来之后，槽的次序与冷启动逐槽相同。
    dump_c.fingerprints = cg::db::all_fingerprints(store);
    dump.fingerprints = cg::db::all_fingerprints(store);
    const SnapshotFormatFile file_c =
        write_snapshot_format_file("ccg-snap-roundtrip-3.snap", dump_c);
    const SnapshotFormatFile file_a_now =
        write_snapshot_format_file("ccg-snap-roundtrip-a.snap", dump);
    cg::test::check(
        r,
        file_c.written && file_a_now.written,
        "the dirty warm round composes a new snapshot");
    cg::test::check(
        r,
        file_c.bytes == file_a_now.bytes,
        "the dirty warm round writes the same snapshot bytes "
        "as the table-scan round");
    if (file_c.written)
    {
        cg::analysis::IncrementalPlan plan_f;
        plan_f.active = true;
        plan_f.dirty_files = &no_dirty;
        plan_f.snap_request = &file_c.req;
        const cg::analysis::PropagationState state_f =
            cg::analysis::run(store, oracle, nullptr, &plan_f);
        cg::test::check(
            r,
            plan_f.snap_hit && !plan_f.degraded,
            "the snapshot written after a dirty round restores and converges");
        cg::test::check(
            r,
            hints_equal_in_order(state_a, state_f).has_value(),
            "a restore of that snapshot is slot-ordered like the cold round");
    }
    std::error_code ec_c;
    std::filesystem::remove(file_c.path, ec_c);
    std::filesystem::remove(file_a_now.path, ec_c);

    // 负例一：哈希失配（库里记的哈希对不上文件）→ 弃快照走全表，行为
    // 零分叉（终态仍与基准相等）。
    cg::analysis::snap::RestoreRequest stale_req = req;
    stale_req.expected_hash ^= 1;
    cg::analysis::IncrementalPlan plan_d;
    plan_d.active = true;
    plan_d.dirty_files = &no_dirty;
    plan_d.snap_request = &stale_req;
    const cg::analysis::PropagationState state_d =
        cg::analysis::run(store, oracle, nullptr, &plan_d);
    cg::test::check(
        r,
        !plan_d.snap_hit && plan_d.snap_miss_reason == "hash",
        "a hash mismatch rejects the snapshot");
    cg::test::check(
        r,
        hints_equal_in_order(state_a, state_d).has_value(),
        "rejected snapshot falls back to the table-scan path");

    // 负例二：快照文件被删（快照只是加速器，随时可丢）→ 开文件失败，走
    // 全表，终态仍与基准相等。
    std::error_code ec;
    std::filesystem::remove(snap_path, ec);
    cg::analysis::IncrementalPlan plan_e;
    plan_e.active = true;
    plan_e.dirty_files = &no_dirty;
    plan_e.snap_request = &req;
    const cg::analysis::PropagationState state_e =
        cg::analysis::run(store, oracle, nullptr, &plan_e);
    cg::test::check(
        r,
        !plan_e.snap_hit && plan_e.snap_miss_reason == "open",
        "a deleted snapshot is reported as an open miss");
    cg::test::check(
        r,
        hints_equal_by_key(state_a, state_e),
        "a deleted snapshot leaves the result unchanged");
}

const cg::test::Registrar reg_snapshot_roundtrip{
    "analysis.snapshot_roundtrip_equivalence",
    &snapshot_roundtrip_equivalence};

/**
 * @brief 快照路径的重建脏文件集必须并入调用方的脏文件集。
 *
 * @internal 复现缺口：某文件的线索行被重写而指纹没变（被连累重新解析的
 *           文件就是这种形态——改了模块接口单元，导入方跟着重解析，主
 *           文件没动）。做法：基准轮写出快照后，直接在库里删掉线索行最
 *           多的那个文件的全部线索行，指纹不动。只把这个文件放进调用
 *           方的脏文件集去恢复：只看指纹差时该文件的槽沿用快照旧初始
 *           态、被删行对应的槽仍在终态里；并入后该文件的槽全部剔除重
 *           建、消失的槽不再出现。对照组：调用方脏文件集为空时指纹差
 *           报不出这个文件，旧行为原样复现（零重建、槽仍在）。
 */
void snapshot_dirty_set_rebuild(R& r)
{
    db::GraphStore                store{":memory:"};
    const cg::graph::IndexSummary sum =
        index_fixture(store, "dispatch-evidence");
    cg::test::check(r, sum.failed == 0, "dispatch-evidence indexes cleanly");

    // 基准：全表装载并写出快照（与回环用例同一套写侧语义）。
    std::unordered_set<cg::db::FileId> no_dirty;
    cg::analysis::IncrementalPlan      plan_a;
    plan_a.active = true;
    plan_a.dirty_files = &no_dirty;
    cg::analysis::snap::SnapshotData dump;
    plan_a.snap_dump = &dump;
    const cg::analysis::StubTypeOracle   oracle;
    const cg::analysis::PropagationState state_a =
        cg::analysis::run(store, oracle, nullptr, &plan_a);
    cg::test::check(
        r,
        state_a.incremental && !plan_a.degraded,
        "baseline incremental run converges");
    dump.fingerprints = cg::db::all_fingerprints(store);
    const auto [snap_path, req] =
        write_snapshot_file("ccg-snap-dirty.snap", dump);
    cg::test::check(
        r,
        req.expected_bytes != 0,
        "snapshot serializes and is written");
    if (req.expected_bytes == 0)
    {
        return;
    }

    // 挑线索行最多的文件，记下它的（属主键，变量名）对，然后删光它的行。
    const std::vector<cg::db::IndexRow> symbols =
        cg::db::all_symbol_index_rows(store);
    const std::vector<cg::db::TypeHintRow> hints_before =
        store.load_type_hints_analysis();
    std::unordered_map<cg::db::FileId, std::size_t> rows_of_file;
    for (const cg::db::TypeHintRow& row : hints_before)
    {
        ++rows_of_file[row.file_id];
    }
    const cg::db::FileId victim =
        std::max_element(
            rows_of_file.begin(),
            rows_of_file.end(),
            [](const auto& a, const auto& b) { return a.second < b.second; })
            ->first;
    const std::size_t victim_rows = rows_of_file[victim];
    std::vector<std::pair<std::string, std::string>> victim_pairs;
    for (const cg::db::TypeHintRow& row : hints_before)
    {
        if (row.file_id == victim)
        {
            victim_pairs.emplace_back(
                symbol_key_of(symbols, row.owner_id),
                row.var_name);
        }
    }
    cg::test::check(r, victim_rows > 0, "victim file has hint rows");
    store.exec(std::format("DELETE FROM type_hints WHERE file_id={}", victim));
    // 消失的槽对：删行前在该文件、删行后全库都没有。
    const std::vector<cg::db::TypeHintRow> hints_after =
        store.load_type_hints_analysis();
    std::vector<std::pair<std::string, std::string>> vanished;
    for (const auto& [owner, var] : victim_pairs)
    {
        bool still_there = false;
        for (const cg::db::TypeHintRow& row : hints_after)
        {
            if (row.var_name == var
                && symbol_key_of(symbols, row.owner_id) == owner)
            {
                still_there = true;
                break;
            }
        }
        if (!still_there)
        {
            vanished.emplace_back(owner, var);
        }
    }
    cg::test::check(r, !vanished.empty(), "victim file owned slots vanish");

    // 对照组：调用方脏文件集为空，指纹没变——只看指纹差复现旧行为。
    cg::analysis::IncrementalPlan plan_ctl;
    plan_ctl.active = true;
    plan_ctl.dirty_files = &no_dirty;
    plan_ctl.snap_request = &req;
    const cg::analysis::PropagationState state_ctl =
        cg::analysis::run(store, oracle, nullptr, &plan_ctl);
    cg::test::check(r, plan_ctl.snap_hit, "control restore hits");
    cg::test::check(
        r,
        plan_ctl.snap_dirty_files == 0 && plan_ctl.snap_rebuilt_slots == 0,
        "control: fingerprint delta alone rebuilds nothing");
    cg::test::check(
        r,
        propagated_hint_of(
            state_ctl,
            vanished.front().first,
            vanished.front().second)
            != nullptr,
        "control: the vanished slot survives a fingerprint-only restore");

    // 修复组：该文件在调用方脏文件集里。
    std::unordered_set<cg::db::FileId> dirty{victim};
    cg::analysis::IncrementalPlan      plan_fix;
    plan_fix.active = true;
    plan_fix.dirty_files = &dirty;
    plan_fix.snap_request = &req;
    const cg::analysis::PropagationState state_fix =
        cg::analysis::run(store, oracle, nullptr, &plan_fix);
    cg::test::check(r, plan_fix.snap_hit, "dirty-set restore hits");
    cg::test::check(
        r,
        plan_fix.snap_dirty_files == 0,
        "fingerprint delta stays at zero (observability unchanged)");
    cg::test::check(
        r,
        plan_fix.snap_rebuilt_slots > 0,
        "caller dirty set drops the file's snapshot slots for rebuild");
    for (const auto& [owner, var] : vanished)
    {
        cg::test::check(
            r,
            propagated_hint_of(state_fix, owner, var) == nullptr,
            "rebuilt run drops the vanished slot " + var);
    }
    // 该文件仍然存在的槽与基准轮逐项相等（行没变，终态不变）。
    for (const cg::db::TypeHintRow& row : store.load_type_hints_analysis())
    {
        if (row.file_id != victim)
        {
            continue;
        }
        const std::string owner = symbol_key_of(symbols, row.owner_id);
        const cg::analysis::PropagatedHint* a =
            propagated_hint_of(state_a, owner, row.var_name);
        const cg::analysis::PropagatedHint* b =
            propagated_hint_of(state_fix, owner, row.var_name);
        cg::test::check(
            r,
            a != nullptr && b != nullptr && propagated_hint_equal(*a, *b),
            "surviving slot unchanged: " + row.var_name);
    }
    std::error_code ec;
    std::filesystem::remove(snap_path, ec);
}

const cg::test::Registrar reg_snapshot_dirty_set{
    "analysis.snapshot_dirty_set_rebuild",
    &snapshot_dirty_set_rebuild};

/**
 * @brief 跨 TU 声称链的增量等价：干净 TU 里的转型声称槽被脏上游卷入
 *        增量闭包复位重算后，声称证据不丢。
 *
 * @internal 双 TU 语料（cast_claim_chain）：声称槽在 main.cpp（全程干
 *           净），返回源与全局对象在 b.cpp。基准轮全表装载并装配快照；
 *           脏批改 b.cpp 指纹（模拟上游 TU 编辑）后恢复——增量闭包沿
 *           #ret→raw→p（别名链）与 #ret→q（返回链）把干净文件的声称槽
 *           卷入复位重算，终态必须与全量表读路径逐项相等（缺陷形态：
 *           声称填充是 finalize 的单向注入而非传播边，行流跳过保留槽后
 *           缓冲无注入源，槽整槽丢失回退空）。from_warm 断言钉住"槽确实
 *           进了闭包重算"——闭包没卷入时该面会退化为 warm 直通（测试空
 *           转）。
 */
void cast_claim_incremental_equivalence(R& r)
{
    db::GraphStore                store{":memory:"};
    const cg::graph::IndexSummary sum =
        index_fixture(store, "cast_claim_chain");
    cg::test::check(r, sum.failed == 0, "cast_claim_chain indexes cleanly");
    if (sum.failed != 0)
    {
        return;
    }
    // 双 TU 文件定位：main.cpp（声称槽所在，全程干净）与 b.cpp（上游）。
    std::optional<cg::db::FileId> clean_tu;
    std::optional<cg::db::FileId> upstream_tu;
    for (const cg::db::FileRow& f : cg::db::all_files(store))
    {
        if (f.path.ends_with("main.cpp"))
        {
            clean_tu = f.id;
        }
        else if (f.path.ends_with("b.cpp"))
        {
            upstream_tu = f.id;
        }
    }
    cg::test::check(
        r,
        clean_tu.has_value() && upstream_tu.has_value(),
        "fixture exposes both translation units");
    if (!clean_tu.has_value() || !upstream_tu.has_value())
    {
        return;
    }
    // 基准：全表装载增量 + 快照装配（模拟 dispatch_commit 写侧）。
    std::unordered_set<cg::db::FileId> no_dirty;
    cg::analysis::IncrementalPlan      plan_a;
    plan_a.active = true;
    plan_a.dirty_files = &no_dirty;
    cg::analysis::snap::SnapshotData dump;
    plan_a.snap_dump = &dump;
    const cg::analysis::StubTypeOracle   oracle;
    const cg::analysis::PropagationState state_a =
        cg::analysis::run(store, oracle, nullptr, &plan_a);
    cg::test::check(
        r,
        state_a.incremental && !plan_a.degraded,
        "baseline incremental run converges");
    dump.fingerprints = cg::db::all_fingerprints(store);
    const auto [snap_path, req] =
        write_snapshot_file("ccg-snap-claim-chain.snap", dump);
    cg::test::check(
        r,
        req.expected_bytes != 0,
        "claim-chain snapshot serializes and lands");
    if (req.expected_bytes == 0)
    {
        return;
    }
    // 脏批：上游 TU 指纹命令摘要变更（模拟 b.cpp 编辑——行内容未变，闭包
    // 卷入面与真实编辑一致：种子是"行/owner 在脏文件的槽"，与行内容无关）。
    cg::test::check(
        r,
        mutate_fingerprint_digest(store, *upstream_tu),
        "upstream fingerprint row cmd_digest changed");
    std::unordered_set<cg::db::FileId> upstream_dirty{*upstream_tu};
    cg::analysis::IncrementalPlan      plan_b;
    plan_b.active = true;
    plan_b.dirty_files = &upstream_dirty;
    plan_b.snap_request = &req;
    const cg::analysis::PropagationState state_b =
        cg::analysis::run(store, oracle, nullptr, &plan_b);
    cg::test::check(
        r,
        plan_b.snap_hit && plan_b.snap_dirty_files == 1,
        "upstream-delta restore hits with exactly one dirty file");
    cg::test::check(
        r,
        state_b.incremental && !plan_b.degraded,
        "claim-chain incremental run converges (degraded="
            + plan_b.degrade_reason + ")");
    // 两个声称槽（别名链 p / 返回链 q）：闭包重算后声称面逐项保持。
    for (const auto& [fn, var] :
         {std::pair<std::string_view, std::string_view>{
              "consume_claim_via_alias",
              "p"},
          {"consume_claim_via_ret", "q"}})
    {
        const cg::analysis::PropagatedHint* base =
            propagated_hint_of(state_a, fn, var);
        const cg::analysis::PropagatedHint* delta =
            propagated_hint_of(state_b, fn, var);
        cg::test::check(
            r,
            base != nullptr && delta != nullptr,
            std::string{fn} + " claim slot present in both runs");
        if (base == nullptr || delta == nullptr)
        {
            continue;
        }
        cg::test::check(
            r,
            !base->types.empty()
                && base->source == cg::analysis::HintSource::CastTarget,
            std::string{fn} + " baseline slot carries the claim face");
        cg::test::check(
            r,
            !delta->from_warm,
            std::string{fn}
                + " slot is closure-recomputed (not a warm passthrough)");
        cg::test::check(
            r,
            delta->types == base->types
                && delta->source == cg::analysis::HintSource::CastTarget
                && delta->reason == base->reason,
            std::string{fn}
                + " claim face survives the incremental closure round");
    }
    std::error_code ec;
    std::filesystem::remove(snap_path, ec);
}

const cg::test::Registrar reg_cast_claim_incremental{
    "analysis.cast.claim_incremental_equivalence",
    &cast_claim_incremental_equivalence};

/** @brief 格式层用例共用的样例快照：一条槽记录与它的区段、文本、指纹基线。 */
[[nodiscard]]
auto snapshot_format_sample() -> cg::analysis::snap::SnapshotData
{
    namespace snap = cg::analysis::snap;
    snap::SnapshotData data;
    // 区段的元素是字符串表编号：不连续、不从 1 起才是要钉的形态。
    data.arena = {0, 10, 20, 10, 30, 20, 30};
    data.text = "param_flow@fld|C|fparam_flow_multiple";
    data.statics = {7};
    data.files = {3, 5};
    snap::SlotRec slot;
    slot.owner_id = 40;
    slot.var_id = 43;
    slot.init_off = 1;
    slot.init_len = 2;
    slot.init_conf = 1;
    slot.init_src = 8;
    slot.reason_off = 0;
    slot.reason_len = 10;
    slot.relvar_off = 10;
    slot.relvar_len = 8;
    slot.relkey_off = 0;
    slot.relkey_len = 0;
    slot.param_index = -1;
    slot.init_flags =
        snap::init_flags::has_outparam_flow | snap::init_flags::derived_seed;
    slot.statics_off = 0;
    slot.statics_len = 1;
    slot.files_off = 0;
    slot.files_len = 2;
    slot.warm_off = 5;
    slot.warm_len = 2;
    slot.warm_conf = 2;
    slot.warm_src = 9;
    slot.wreason_off = 18;
    slot.wreason_len = 19;
    slot.warm_flags = 0;
    slot.reserved = 0;
    slot.alias_owner = 41;
    slot.alias_var = 42;
    slot.ret_owner = 0;
    slot.ret_var = 0;
    data.slots = {slot};
    data.row_alias = {{.slot = 0, .rel_off = 10, .rel_len = 8}};
    data.fingerprints = {
        {.file_id = 3, .mtime_ns = 11, .size = 5, .cmd_digest = "d1"},
        {.file_id = 5, .mtime_ns = 22, .size = 6, .cmd_digest = ""}};
    return data;
}

/**
 * @brief 用指定字节模式覆写当前栈帧，防止优化消除栈上写入。
 *
 * @internal 经 volatile 字节逐位填满再异或读出，两个编译器下都保留栈上
 *           字节模式；供快照序列化栈污染一致性用例调用。
 */
[[nodiscard]]
auto scribble_stack_frame(std::uint8_t fill) -> std::uint8_t
{
    volatile std::uint8_t buf[2048];
    for (std::size_t i = 0; i < sizeof(buf); ++i)
    {
        buf[i] = fill;
    }
    std::uint8_t acc = 0;
    for (std::size_t i = 0; i < sizeof(buf); i += 64)
    {
        acc = static_cast<std::uint8_t>(acc ^ buf[i]);
    }
    return acc;
}

/**
 * @brief 在指定栈污染字节模式下调用快照序列化。
 *
 * @internal 先经 volatile 函数指针执行栈帧覆写（阻止内联并让紧随其后的
 *           同深度调用复用这片栈空间），再经 volatile 函数指针调用
 *           serialize。
 */
[[nodiscard]]
auto serialize_with_stack_fill(
    const cg::analysis::snap::SnapshotData& data,
    std::string_view                        identity,
    std::uint8_t                            fill) -> std::string
{
    using ScribbleFn = std::uint8_t (*)(std::uint8_t);
    using SerializeFn = std::string (*)(
        const cg::analysis::snap::SnapshotData&,
        std::string_view);
    const volatile ScribbleFn   scribble = &scribble_stack_frame;
    const volatile SerializeFn  run_serialize = &cg::analysis::snap::serialize;
    const volatile std::uint8_t guard = scribble(fill);
    (void)guard;
    return run_serialize(data, identity);
}

/**
 * @brief 快照格式层的往返与写侧自检：第四版格式的记录原样映射，两种不同
 *        栈污染下写出的快照字节完全相同，写侧对不合法的数据拒绝序列化。
 *
 * @internal 身份串与哈希按库里记的写法造：哈希 = 带种子 xxh3（种子取自
 *           当前程序身份串），字节数 = 文件长度。
 */
void snapshot_format_roundtrip(R& r)
{
    namespace snap = cg::analysis::snap;
    const snap::SnapshotData data = snapshot_format_sample();
    const snap::SlotRec      slot = data.slots.front();
    const SnapshotFormatFile file =
        write_snapshot_format_file("ccg-snap-format.snap", data);
    cg::test::check(r, !file.bytes.empty(), "format case serializes");
    if (file.bytes.empty())
    {
        return;
    }
    cg::test::check(r, file.written, "format case file written");
    if (!file.written)
    {
        return;
    }

    std::string         miss;
    const std::uint32_t slots_ver =
        static_cast<std::uint32_t>(cg::analysis::analysis_slots_ver);
    // 两种不同栈污染模式（0xAA 与 0x55）下两次序列化必须逐字节相等，
    // 防止记录填充字节把栈上残留带进快照文件。
    {
        const std::string identity = snap::program_identity(slots_ver);
        const std::string bytes_aa =
            serialize_with_stack_fill(data, identity, std::uint8_t{0xAA});
        const std::string bytes_55 =
            serialize_with_stack_fill(data, identity, std::uint8_t{0x55});
        cg::test::check(
            r,
            !bytes_aa.empty() && bytes_aa == bytes_55,
            "snapshot bytes are identical under distinct stack fill patterns");
    }
    auto restored =
        snap::SnapshotImage::open(file.req, slots_ver, data.fingerprints, miss);
    cg::test::check(
        r,
        restored.has_value() && miss.empty(),
        "format case restores cleanly");
    if (restored.has_value())
    {
        bool ok = restored->slots().size() == 1
                  && std::memcmp(
                         &restored->slots().front(),
                         &slot,
                         sizeof(snap::SlotRec))
                         == 0
                  && std::ranges::equal(restored->arena(), data.arena)
                  && std::ranges::equal(restored->statics(), data.statics)
                  && std::ranges::equal(restored->files(), data.files)
                  // 指纹的命令摘要接在文本段尾。
                  && restored->text() == data.text + "d1"
                  && restored->row_alias().size() == 1
                  && restored->row_alias().front().slot == 0
                  && restored->row_alias().front().rel_off == 10
                  && restored->row_alias().front().rel_len == 8;
        ok = ok && restored->dirty_files().empty();
        cg::test::check(r, ok, "format roundtrip maps every field in place");
    }
    // 写侧自检：编号非正、源槽编号只填一半、类型编号为负、静态类型引用越
    // 界、身份串过长，都让快照不可写。
    {
        const std::string  identity = snap::program_identity(slots_ver);
        snap::SnapshotData broken = data;
        broken.slots.front().owner_id = 0;
        cg::test::check(
            r,
            snap::serialize(broken, identity).empty(),
            "a slot without a stable owner id is unwritable");
        broken = data;
        broken.slots.front().alias_owner = 0;
        cg::test::check(
            r,
            snap::serialize(broken, identity).empty(),
            "a half-filled source slot id is unwritable");
        broken = data;
        broken.arena = {-1};
        cg::test::check(
            r,
            snap::serialize(broken, identity).empty(),
            "a negative type id makes the snapshot unwritable");
        broken = data;
        broken.statics = {-1};
        cg::test::check(
            r,
            snap::serialize(broken, identity).empty(),
            "a negative static type id makes the snapshot unwritable");
        broken = data;
        broken.slots.front().statics_len = 2;
        cg::test::check(
            r,
            snap::serialize(broken, identity).empty(),
            "an out-of-range static ref makes the snapshot unwritable");
        cg::test::check(
            r,
            snap::serialize(data, std::string(snap::identity_bytes + 1, 'x'))
                .empty(),
            "an overlong identity makes the snapshot unwritable");
    }
    std::error_code ec;
    std::filesystem::remove(file.path, ec);
}

const cg::test::Registrar reg_snapshot_format{
    "analysis.snapshot_format_roundtrip",
    &snapshot_format_roundtrip};

/**
 * @brief 快照格式层的指纹键对称差与命令摘要去重：只改修改时间或大小不报
 *        脏；命令摘要变化、新增、删除一条指纹键各把对应文件报成脏；同一段
 *        命令摘要出现多次，文本段里只拼一次。
 */
void snapshot_format_fingerprints(R& r)
{
    namespace snap = cg::analysis::snap;
    const snap::SnapshotData data = snapshot_format_sample();
    const SnapshotFormatFile file =
        write_snapshot_format_file("ccg-snap-format-fp.snap", data);
    cg::test::check(r, file.written, "fingerprint case file written");
    if (!file.written)
    {
        return;
    }
    const snap::RestoreRequest& req = file.req;
    std::string                 miss;
    const std::uint32_t         slots_ver =
        static_cast<std::uint32_t>(cg::analysis::analysis_slots_ver);
    // 只改 mtime_ns 与 size（键不变）：不报脏。
    std::vector<cg::db::FingerprintRow> mutated = data.fingerprints;
    mutated[0].mtime_ns += 1;
    mutated[0].size += 1;
    auto r_touch = snap::SnapshotImage::open(req, slots_ver, mutated, miss);
    cg::test::check(
        r,
        r_touch.has_value() && r_touch->dirty_files().empty(),
        "mutating mtime_ns and size alone yields zero dirty files");
    // 指纹键对称差：改命令摘要/新增一条键/删除一条键。
    mutated[0].cmd_digest = "d1-changed";
    auto r2 = snap::SnapshotImage::open(req, slots_ver, mutated, miss);
    cg::test::check(
        r,
        r2.has_value() && r2->dirty_files().size() == 1
            && r2->dirty_files().contains(3),
        "changed fingerprint cmd_digest marks its file dirty");
    mutated.push_back(
        {.file_id = 9, .mtime_ns = 1, .size = 1, .cmd_digest = "d9"});
    auto r3 = snap::SnapshotImage::open(req, slots_ver, mutated, miss);
    cg::test::check(
        r,
        r3.has_value() && r3->dirty_files().size() == 2
            && r3->dirty_files().contains(3) && r3->dirty_files().contains(9),
        "changed+added fingerprints mark both files dirty");
    std::vector<cg::db::FingerprintRow> shrunk{data.fingerprints.back()};
    auto r4 = snap::SnapshotImage::open(req, slots_ver, shrunk, miss);
    cg::test::check(
        r,
        r4.has_value() && r4->dirty_files().size() == 1
            && r4->dirty_files().contains(3),
        "removed fingerprint marks its file dirty");
    // 指纹命令摘要的去重：同一段摘要出现多次，文本段里只拼一次。摘要用
    // 64 个字符（超出小串优化的长度，临时串落在堆上）且轮着重复出现，
    // 悬空的查重键在这里必然露馅。
    {
        snap::SnapshotData                dup = data;
        constexpr int                     distinct = 10;
        constexpr int                     rows = 120;
        std::array<std::string, distinct> digests;
        for (int k = 0; k < distinct; ++k)
        {
            digests[static_cast<std::size_t>(k)].assign(
                64,
                static_cast<char>('a' + k));
        }
        for (int k = 0; k < rows; ++k)
        {
            const std::size_t which = static_cast<std::size_t>(k % distinct);
            dup.fingerprints.push_back(
                {.file_id = 100 + k,
                 .mtime_ns = k,
                 .size = k,
                 .cmd_digest = digests[which]});
        }
        // 期望值按另一种做法算：有序集合记已见摘要，按首次出现顺序拼接。
        std::string           expected = data.text;
        std::set<std::string> seen;
        for (const cg::db::FingerprintRow& fp : dup.fingerprints)
        {
            if (!fp.cmd_digest.empty() && seen.insert(fp.cmd_digest).second)
            {
                expected += fp.cmd_digest;
            }
        }
        const snap::RestoreRequest dup_req =
            write_snapshot_file("ccg-snap-format-dup.snap", dup).second;
        auto again = snap::SnapshotImage::open(
            dup_req,
            slots_ver,
            dup.fingerprints,
            miss);
        cg::test::check(
            r,
            again.has_value() && again->text() == expected,
            "a command digest repeated across fingerprints is stored once");
    }
    std::error_code ec;
    std::filesystem::remove(file.path, ec);
}

const cg::test::Registrar reg_snapshot_format_fingerprints{
    "analysis.snapshot_format_fingerprints",
    &snapshot_format_fingerprints};

/**
 * @brief 把一份改坏的文件字节写成临时文件，拿它与好文件配对的恢复请求
 *        去打开，核对被拒的原因。
 *
 * @internal 请求里只有路径换成坏文件，哈希与字节数仍是库里的记法；写完
 *           的临时文件用完即删。
 */
void expect_snapshot_rejected(
    R&                                        r,
    std::string_view                          prefix,
    const std::string&                        bytes,
    const cg::analysis::snap::RestoreRequest& req,
    std::uint32_t                             slots_ver,
    const cg::analysis::snap::SnapshotData&   data,
    std::string_view                          reason,
    std::string_view                          label)
{
    namespace snap = cg::analysis::snap;
    const auto bad = cg::util::platform::unique_temp_path(
        std::filesystem::temp_directory_path() / std::string{prefix});
    (void)cg::util::platform::atomic_write_file(bad, bytes);
    snap::RestoreRequest ask = req;
    ask.path = bad;
    std::string miss;
    const auto  opened =
        snap::SnapshotImage::open(ask, slots_ver, data.fingerprints, miss);
    cg::test::check(r, !opened.has_value() && miss == reason, label);
    std::error_code ec;
    std::filesystem::remove(bad, ec);
}

/**
 * @brief 快照格式层的拒绝路径：改一字节（哈希失配）、截断（字节数不
 *        等）、身份串不同、库里没有哈希、坏魔数、段目录回绕，各被对应
 *        的那道检查拒绝。
 *
 * @internal 身份串不同用换一个槽行版本号来造；段目录回绕有两种形态。
 *           浅查（魔数、段目录、身份串）先于哈希，各自的拒绝必须发生在
 *           拿越界范围去读之前。
 */
void snapshot_format_rejects(R& r)
{
    namespace snap = cg::analysis::snap;
    const snap::SnapshotData data = snapshot_format_sample();
    const SnapshotFormatFile file =
        write_snapshot_format_file("ccg-snap-format-reject.snap", data);
    cg::test::check(r, file.written, "reject case file written");
    if (!file.written)
    {
        return;
    }
    const std::string&  bytes = file.bytes;
    const std::uint32_t slots_ver =
        static_cast<std::uint32_t>(cg::analysis::analysis_slots_ver);
    std::string miss;
    // 哈希失配：区段里改一个字节，库里的哈希没变。
    {
        std::string tampered = bytes;
        tampered.back() = static_cast<char>(tampered.back() ^ 0x55);
        expect_snapshot_rejected(
            r,
            "ccg-snap-tamper.snap",
            tampered,
            file.req,
            slots_ver,
            data,
            "hash",
            "a tampered byte rejects the snapshot by hash");
    }
    // 截断：字节数与库里记的不等。
    expect_snapshot_rejected(
        r,
        "ccg-snap-trunc.snap",
        bytes.substr(0, bytes.size() - 8),
        file.req,
        slots_ver,
        data,
        "size",
        "a truncated file is rejected by its size");
    // 身份串不同（槽行版本号换一个）：快速否决，不开哈希计算。
    {
        const auto other = snap::SnapshotImage::open(
            file.req,
            slots_ver + 1,
            data.fingerprints,
            miss);
        cg::test::check(
            r,
            !other.has_value() && miss == "identity",
            "a different program identity is rejected before hashing");
    }
    // 哈希键为空（库里没有）：调用方不装配请求，这里只钉"空哈希对不上"。
    expect_snapshot_rejected(
        r,
        "ccg-snap-zero-hash.snap",
        bytes,
        snap::RestoreRequest{
            .path = file.path,
            .expected_hash = 0,
            .expected_bytes = file.req.expected_bytes},
        slots_ver,
        data,
        "hash",
        "a zero hash never matches a seeded digest");
    // 坏头（翻转 magic）→ 弃。
    {
        std::string corrupt = bytes;
        corrupt[0] = 'X';
        expect_snapshot_rejected(
            r,
            "ccg-snap-corrupt.snap",
            corrupt,
            file.req,
            slots_ver,
            data,
            "magic",
            "corrupt magic rejects the snapshot");
    }
    // 坏段目录：无符号回绕绕过"和上界"检查（offset/bytes 均 64 位无符
    // 号）。目录在哈希之前核对，这道边界检查必须先于哈希把两种回绕形态
    // 拒掉（seg-dir），而不是放行后拿越界范围去读。布局常量与 open 一
    // 致：头部 80 字节、身份串 96 字节，段目录从 176 起、条目 24 字节
    // （kind/reserved 各 4 字节后是 offset、bytes），目录共 8 条，数据从
    // 368 起。
    for (int form = 0; form < 2; ++form)
    {
        std::string       corrupt = bytes;
        const std::size_t offset_field = 176 + 8;
        const std::size_t bytes_field = offset_field + 8;
        // 形态零：offset 接近 2^64，和回绕为小值；形态一：offset 取合法
        // 的数据区起点 368，bytes 巨大使和回绕为 32。
        std::uint64_t bad_offset = 0xFFFFFFFFFFFFFF00ULL;
        std::uint64_t bad_bytes = 0x100ULL;
        if (form == 1)
        {
            bad_offset = 368;
            bad_bytes = 0ULL - 368ULL + 32ULL;
        }
        std::memcpy(
            corrupt.data() + offset_field,
            &bad_offset,
            sizeof(bad_offset));
        std::memcpy(
            corrupt.data() + bytes_field,
            &bad_bytes,
            sizeof(bad_bytes));
        expect_snapshot_rejected(
            r,
            "ccg-snap-wrap.snap",
            corrupt,
            file.req,
            slots_ver,
            data,
            "seg-dir",
            "a wraparound segment entry is rejected");
    }
    std::error_code ec;
    std::filesystem::remove(file.path, ec);
}

const cg::test::Registrar reg_snapshot_format_rejects{
    "analysis.snapshot_format_rejects",
    &snapshot_format_rejects};

/** @brief 库里记着的快照键：整体哈希、字节数与最近一次的恢复状态。 */
struct SnapshotKeys
{
    std::optional<std::string> hash;
    std::optional<std::string> bytes;
    std::string                state;
};

/** @brief 另开连接读库里记着的快照键（提交之后的事实以此为准）。 */
[[nodiscard]]
auto snapshot_keys_of(const std::string& db_path) -> SnapshotKeys
{
    cg::db::GraphStore store{db_path};
    return SnapshotKeys{
        .hash = store.meta("analysis_snapshot_hash"),
        .bytes = store.meta("analysis_snap_bytes"),
        .state = store.meta("analysis_snap_state").value_or("")};
}

/**
 * @brief 提交段对快照哈希键的记账：序列化成功时哈希与字节数在同一事
 *        务里进库，序列化失败时在同一事务里清除，回滚的事务不动上一
 *        代的键；落盘在提交之后，写出的文件与库里的键成对可用；快照
 *        旁边的旧临时文件在装载时被清扫。
 *
 * @internal 被测的是提交段真正调用的两个函数与装载时的清扫。快照不可
 *           写时库里不能留下哈希键：只跳过不写等于把上一代的文件当成
 *           这一代的结果接受。
 */
void snapshot_hash_in_tx(R& r)
{
    namespace snap = cg::analysis::snap;
    namespace commit = cg::graph::detail;
    using cg::test::check;

    const cg::test::ScratchDir scratch{
        std::filesystem::path{"ccg-analysis-scratch"} / "snap-hash-tx"};
    const std::string           db_path = (scratch.base / "tx.db").string();
    const std::filesystem::path snap_file = snap::snapshot_path(db_path);
    const std::uint32_t         slots_ver =
        static_cast<std::uint32_t>(cg::analysis::analysis_slots_ver);
    const std::string identity = snap::program_identity(slots_ver);

    snap::SnapshotData good;
    snap::SlotRec      slot;
    slot.owner_id = 7;
    slot.var_id = 11;
    good.slots = {slot};
    snap::SnapshotData broken = good;
    broken.slots.front().owner_id = 0;
    snap::RestoreRequest req;
    req.path = snap_file;

    // 一、成功的一轮：哈希与字节数在事务里写进库，提交后还在；哈希等于
    // 用当前程序的身份串对序列化字节算出的值。
    std::string first_bytes;
    std::string first_hash;
    {
        cg::db::GraphStore            store{db_path};
        cg::analysis::IncrementalPlan plan;
        plan.snap_miss_reason = "open";
        cg::db::GraphStore::Tx          tx{store};
        const commit::DispatchCommitOut out =
            commit::serialize_dispatch_snapshot(store, plan, good, req, true);
        check(r, !out.snapshot_bytes.empty(), "a healthy dump serializes");
        check(
            r,
            out.snapshot_path == snap_file,
            "the output names the snapshot path");
        first_bytes = out.snapshot_bytes;
        first_hash = std::to_string(snapshot_hash_of(first_bytes, identity));
        check(
            r,
            store.meta("analysis_snapshot_hash").value_or("") == first_hash,
            "the hash key is written inside the transaction");
        check(
            r,
            store.meta("analysis_snap_bytes").value_or("")
                == std::to_string(first_bytes.size()),
            "the byte count key is written inside the transaction");
        tx.commit();
    }
    {
        const SnapshotKeys keys = snapshot_keys_of(db_path);
        check(
            r,
            keys.hash == first_hash
                && keys.bytes == std::to_string(first_bytes.size())
                && keys.state == "miss:open",
            "the keys survive the commit");
    }

    // 二、回滚的事务：失败路径在事务里已经把键清掉，回滚后上一代的键原
    // 样还在（事务没提交就崩掉等于旧值配旧文件，下一轮照常命中）。
    {
        cg::db::GraphStore            store{db_path};
        cg::analysis::IncrementalPlan plan;
        plan.snap_hit = true;
        cg::db::GraphStore::Tx          tx{store};
        const commit::DispatchCommitOut out =
            commit::serialize_dispatch_snapshot(store, plan, broken, req, true);
        const bool erased_in_tx =
            !store.meta("analysis_snapshot_hash").has_value()
            && !store.meta("analysis_snap_bytes").has_value();
        check(
            r,
            out.snapshot_bytes.empty(),
            "a broken dump does not serialize");
        check(
            r,
            erased_in_tx,
            "the keys are erased inside the failing transaction");
        check(
            r,
            store.meta("analysis_snap_state").value_or("")
                == "serialize-failed",
            "the state key reports the failure over a hit");
        tx.rollback();
    }
    {
        const SnapshotKeys keys = snapshot_keys_of(db_path);
        check(
            r,
            keys.hash == first_hash && keys.state == "miss:open",
            "a rolled-back transaction leaves the previous keys alone");
    }

    // 三、提交的失败事务：键随提交消失（盘上的旧文件从此没人认）。
    {
        cg::db::GraphStore            store{db_path};
        cg::analysis::IncrementalPlan plan;
        cg::db::GraphStore::Tx        tx{store};
        (void)
            commit::serialize_dispatch_snapshot(store, plan, broken, req, true);
        tx.commit();
    }
    {
        const SnapshotKeys keys = snapshot_keys_of(db_path);
        check(
            r,
            !keys.hash.has_value() && !keys.bytes.has_value()
                && keys.state == "serialize-failed",
            "a committed failing transaction leaves no hash key");
    }

    // 四、落盘：提交之后才写文件；写出的文件与库里的键成对，当前程序接
    // 受这一对。
    commit::DispatchCommitOut healed;
    {
        cg::db::GraphStore            store{db_path};
        cg::analysis::IncrementalPlan plan;
        cg::db::GraphStore::Tx        tx{store};
        healed =
            commit::serialize_dispatch_snapshot(store, plan, good, req, true);
        tx.commit();
        std::error_code ec;
        check(
            r,
            !std::filesystem::exists(snap_file, ec),
            "nothing is on disk before the persist step");
        commit::persist_dispatch_snapshot(store, healed);
        check(
            r,
            store.meta("analysis_snap_write_state").value_or("") == "ok",
            "the write state key reports ok");
    }
    check(
        r,
        healed.snapshot_bytes == first_bytes,
        "the same dump serializes to the same bytes");
    {
        const SnapshotKeys              keys = snapshot_keys_of(db_path);
        cg::util::platform::ReadOnlyMap map{snap_file};
        check(r, map.valid(), "the persisted file exists and maps");
        if (map.valid())
        {
            const std::span<const std::byte> expected = std::as_bytes(
                std::span<const char>{
                    healed.snapshot_bytes.data(),
                    healed.snapshot_bytes.size()});
            check(
                r,
                std::ranges::equal(map.bytes(), expected),
                "the persisted file equals the serialized bytes");
            const std::uint64_t on_disk =
                snap::file_hash(map.bytes(), identity);
            check(
                r,
                keys.hash == std::to_string(on_disk)
                    && keys.bytes == std::to_string(map.bytes().size()),
                "the stored keys describe the file on disk");
            snap::RestoreRequest from_store;
            from_store.path = snap_file;
            from_store.expected_hash = on_disk;
            from_store.expected_bytes = map.bytes().size();
            std::string miss;
            const auto  image =
                snap::SnapshotImage::open(from_store, slots_ver, {}, miss);
            check(
                r,
                image.has_value() && miss.empty() && image->slots().size() == 1
                    && image->slots().front().owner_id == 7,
                "the stored keys admit the persisted file"
                    + (miss.empty() ? std::string{} : " (miss:" + miss + ")"));
        }
    }

    // 五、没有字节可写（内存库、装配失败、序列化失败）：不落盘、不记落
    // 盘结果。
    {
        std::error_code ec;
        (void)std::filesystem::remove(snap_file, ec);
        cg::db::GraphStore        store{db_path};
        commit::DispatchCommitOut none;
        none.snapshot_path = snap_file;
        commit::persist_dispatch_snapshot(store, none);
        check(
            r,
            !std::filesystem::exists(snap_file, ec),
            "an empty output writes nothing");
        check(
            r,
            store.meta("analysis_snap_write_state").value_or("") == "ok",
            "an empty output leaves the write state alone");
    }

    // 六、落盘失败（目录不存在）：只丢加速，记 write-failed，不抛异常；
    // 库里的哈希键不动，下一轮对不上号走冷启动。
    {
        cg::db::GraphStore        store{db_path};
        commit::DispatchCommitOut out = healed;
        out.snapshot_path = scratch.base / "no-such-dir" / "x.snap";
        bool threw = false;
        try
        {
            commit::persist_dispatch_snapshot(store, out);
        }
        catch (...)
        {
            threw = true;
        }
        check(r, !threw, "a failed persist does not throw");
        check(
            r,
            store.meta("analysis_snap_write_state").value_or("")
                == "write-failed",
            "the write state key reports the failure");
        const SnapshotKeys keys = snapshot_keys_of(db_path);
        check(
            r,
            keys.hash == first_hash,
            "a failed persist leaves the hash key alone");
    }

    // 七、清扫：快照旁边上一轮崩溃留下的临时文件（修改时间早于一小
    // 时）在装载时顺手删掉；刚写的临时文件与不相干的文件不动。
    {
        namespace fs = std::filesystem;
        const std::string prefix = snap_file.string() + ".";
        const fs::path    stale = prefix + "000000000001.tmp";
        const fs::path    fresh = prefix + "000000000002.tmp";
        const fs::path    unrelated = scratch.base / "tx.db.tmp";
        const fs::path    other_snap =
            scratch.base / "other.snap.000000000003.tmp";
        scratch.put(stale, "x");
        scratch.put(fresh, "x");
        scratch.put(unrelated, "x");
        scratch.put(other_snap, "x");
        std::error_code ec;
        fs::last_write_time(
            stale,
            fs::file_time_type::clock::now() - std::chrono::hours(2),
            ec);
        snap::sweep_temp_files(snap_file);
        const bool swept = !fs::exists(stale) && fs::exists(fresh)
                           && fs::exists(unrelated) && fs::exists(other_snap);
        check(
            r,
            swept,
            "only the stale temp file beside the snapshot is swept");
    }
}

const cg::test::Registrar reg_snapshot_in_tx{
    "analysis.snapshot_hash_in_tx",
    &snapshot_hash_in_tx};

/**
 * @brief decode_method_ref 对畸形 related_key 的宽容契约。
 *
 * @internal sig_hash 段非数字（外部改写/跨版本残留/位腐）不得把异常抛
 *           出解码层：该轮分析必须整体存活（对齐 graph.build 对 meta 值
 *           atoll 的宽容先例——解析失败退化为无 sig_hash 形态）。
 */
void decode_method_ref_tolerates_malformed_sig(R& r)
{
    bool                    threw = false;
    cg::analysis::MethodRef m;
    try
    {
        m = cg::analysis::decode_method_ref("@fn|f|ns|parent|not-a-number|1");
    }
    catch (const std::exception&)
    {
        threw = true;
    }
    cg::test::check(
        r,
        !threw,
        "a malformed sig_hash never throws out of decode");
    cg::test::check(
        r,
        !m.sig_hash.has_value(),
        "a malformed sig_hash degrades to the no-hash form");
    const cg::analysis::MethodRef ok =
        cg::analysis::decode_method_ref("@fn|f|ns|parent|-42|0");
    cg::test::check(
        r,
        ok.sig_hash.has_value() && *ok.sig_hash == -42,
        "a numeric sig_hash still round-trips");
}

const cg::test::Registrar reg_decode_ref{
    "analysis.decode_method_ref_tolerant",
    &decode_method_ref_tolerates_malformed_sig};

/**
 * @brief 批量位运算三档（标量基线/AVX2/AVX-512）的同语义等价。
 *
 * @internal 三档或原语必须逐位同语义：本机可执行的每一档对同一
 *           (dst, src, count) 的输出与标量基线逐字比对（word 数组的
 *           逐元素相等即逐位相等）；长度矩阵覆盖 0、单 word、跨 word
 *           与两种向量块边界（4 word 与 8 word）的两侧；模式覆盖全 0、
 *           全 1、伪随机与稀疏位。档位门：探测未确认的档不执行（旧
 *           机器上执行向量指令会非法指令异常），因此只支持标量的机器
 *           上向量档检查合法为空、分派路径仍与标量 oracle 全量比对。
 *           另验证分派档位与探测能力快照的映射一致（探测一次定型的
 *           契约）与 SymBits::or_with 分派路径的端到端等价。缓冲统一
 *           走 propagate_detail 的对齐存储（AlignedWords，与 SymBits
 *           生产形态同型），满足向量档对齐版指令的基址 64 字节对齐
 *           契约（见 symbits.kernels.h 的 OrWordsFn 说明）。
 */
void symbits_tier_bit_equivalence(R& r)
{
    using cg::analysis::propagate_detail::BitsTier;
    namespace pd = cg::analysis::propagate_detail;

    // 档位一致性：分派档位 = 能力快照映射（CPUID/XCR0 探测 -> 档位）。
    const BitsTier                          tier = pd::bits_active_tier();
    const cg::util::platform::CpuBitOpsCaps caps =
        cg::util::platform::cpu_bitops_caps();
    const BitsTier expected = caps.avx512 ? BitsTier::Avx512
                              : caps.avx2 ? BitsTier::Avx2
                                          : BitsTier::Scalar;
    cg::test::check(
        r,
        tier == expected,
        "dispatch tier matches the probed capability caps");
    const std::string_view tier_label = pd::bits_tier_name(tier);
    cg::test::check(
        r,
        tier_label == "scalar" || tier_label == "avx2"
            || tier_label == "avx512",
        "tier name is one of the three known tiers");

    // 逐位等价矩阵：模式 kind 0=全 0、1=全 1、2=伪随机稠密、3=稀疏位。
    std::mt19937_64   rng{0x5EED5EED5EED5EEDULL};
    const std::size_t lengths[] = {0,  1,  2,  3,  4,  5,  7,   8,   9,   15,
                                   16, 31, 32, 63, 64, 65, 127, 128, 129, 137};
    bool              all_equal = true;
    bool              avx2_ran = false;
    bool              avx512_ran = false;
    for (const std::size_t n : lengths)
    {
        for (unsigned dst_kind = 0; dst_kind < 4; ++dst_kind)
        {
            for (unsigned src_kind = 0; src_kind < 4; ++src_kind)
            {
                const pd::AlignedWords dst = make_bit_words(rng, n, dst_kind);
                const pd::AlignedWords src = make_bit_words(rng, n, src_kind);
                pd::AlignedWords       out_scalar = dst;
                pd::or_words_scalar(out_scalar.data(), src.data(), n);
                if (tier >= BitsTier::Avx2)
                {
                    pd::AlignedWords out_avx2 = dst;
                    pd::or_words_avx2(out_avx2.data(), src.data(), n);
                    avx2_ran = true;
                    if (out_avx2 != out_scalar)
                    {
                        all_equal = false;
                    }
                }
                if (tier == BitsTier::Avx512)
                {
                    pd::AlignedWords out_avx512 = dst;
                    pd::or_words_avx512(out_avx512.data(), src.data(), n);
                    avx512_ran = true;
                    if (out_avx512 != out_scalar)
                    {
                        all_equal = false;
                    }
                }
                // 分派路径（SymBits::or_with）与标量 oracle 等价。
                pd::SymBits a;
                a.words = dst;
                pd::SymBits b;
                b.words = src;
                a.or_with(b);
                if (a.words != out_scalar)
                {
                    all_equal = false;
                }
            }
        }
    }
    cg::test::check(
        r,
        all_equal,
        "every executable tier matches the scalar oracle "
        "bit-for-bit");
    // 可执行事实：向量档恰在探测确认时执行（标量机器上合法为 false）。
    cg::test::check(
        r,
        avx2_ran == (tier >= BitsTier::Avx2),
        "avx2 tier ran exactly when supported");
    cg::test::check(
        r,
        avx512_ran == (tier == BitsTier::Avx512),
        "avx512 tier ran exactly when supported");
}

/**
 * @brief lambda 体内同名局部遮蔽的跨域记名闸。
 *
 * @internal 首版语义把 lambda 体语句按外层函数语境采集；同名遮蔽时
 *           编译器把引用解析到 lambda 内声明，裸名记名会把内层证据
 *           错连进外层槽。负例（ctor 初始化与 handler 流两夹具各一）：
 *           外层形参槽
 *           （shadow_host / handler_host 的 ctx）不得出现遮蔽局部的
 *           类型证据（Declared / DirectNew 行），遮蔽调用点的实参名
 *           记录为空；正例：捕获引用照常落外层域（实参名记录不回
 *           退），lambda 体内调用点仍按外层调用方归属采集（首版语
 *           义保持）。
 */
void lambda_shadow_cross_domain_gate(R& r)
{
    struct GateCase
    {
        std::string_view fixture;
        std::string_view host;
        std::string_view sink;
        std::string_view shadow_type;
    };
    for (const GateCase& cs :
         {GateCase{"ctorinit", "shadow_host", "take_dev", "LocalDev"},
          GateCase{"handlerflow", "handler_host", "use_svc", "OtherSvc"}})
    {
        db::GraphStore store{":memory:"};
        const auto     sum = index_fixture(store, cs.fixture);
        cg::test::check(
            r,
            sum.failed == 0,
            "lambda shadow fixture indexes cleanly");
        // 遮蔽负例：外层 ctx 槽不得出现遮蔽局部的任何类型证据。
        for (const cg::db::TypeHintRow& row : store.all_type_hints())
        {
            const auto owner = cg::db::get_symbol(store, row.owner_id);
            if (owner && owner->qualified_name == cs.host
                && row.var_name == "ctx")
            {
                cg::test::check(
                    r,
                    store.type_set_text(row.type_ids).find(cs.shadow_type)
                        == std::string::npos,
                    "outer ctx slot never receives shadow-local evidence");
            }
        }
        // 调用点：sink 的两个调用点都在（首版语义归属外层调用方）；
        // 捕获点实参名记 ctx（正例不回退），遮蔽点实参名为空（断链）。
        std::size_t sites = 0;
        std::size_t named = 0;
        for (const cg::db::CallSiteRow& row : store.all_call_sites())
        {
            const auto caller = cg::db::get_symbol(store, row.caller_id);
            if (!caller || caller->qualified_name != cs.host
                || row.callee_name != cs.sink)
            {
                continue;
            }
            ++sites;
            if (row.arg_vars.find("ctx") != std::string::npos)
            {
                ++named;
            }
        }
        cg::test::check(
            r,
            sites == 2,
            "both sink call sites stay collected under the "
            "outer caller");
        cg::test::check(
            r,
            named == 1,
            "capture call keeps the outer argument name");
        cg::test::check(
            r,
            sites - named == 1,
            "shadowed call records no argument name");
    }
}

const cg::test::Registrar reg_lambda_shadow_gate{
    "analysis.lambda.shadow_domain_gate",
    &lambda_shadow_cross_domain_gate};

// ------------------------------------------------ ctor-init 字段采集臂 ----

/**
 * @brief ctor 初始化列表普通字段（非壳）采集臂。
 *
 * @internal 四正例：裸指针/引用成员/const+花括号/遮蔽同名（related_var
 *           必须落在形参域 @fnv，绝不落字段槽 @fld）；ctor+函数体双写
 *           走行级多源边并集（双候选 0.4 低置信，不发唯一边）。四负例：
 *           基类/委托（TypeRef 形态天然排除）、数组/字面量 RHS（三通道
 *           全空不发）、NSDMI（不经 ctor 配对路径）、多实参值字段（整
 *           体 RHS 类型证据，不按参拆出别名）。
 */
void ctorinit_plain_field_arm(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "ctorinit");
    cg::test::check(r, sum.failed == 0, "ctor-init fixture indexes cleanly");
    // 正例：alias 行逐 (记录, 字段) 断言——related_var 带 @fnv（构造函
    // 数域）且类型通道为空（纯传播边）。
    const struct AliasCase
    {
        std::string_view owner;
        std::string_view var;
        std::string_view label;
    } alias_cases[] = {
        {"Holder", "dev_", "plain pointer field (fixture base)"},
        {"PlainHolder", "f_", "plain pointer field"},
        {"RefHolder", "r_", "reference member"},
        {"ConstBraceHolder", "c_", "const member with braces"},
        {"ShadowHolder", "image_", "shadowed name resolves to ParmDecl"},
        {"DualWriteHolder", "f_", "dual-write ctor source"},
        {"DualWriteHolder", "g_", "dual-write body source"},
        {"CtorDerived", "f_", "field after base init still pairs"},
    };
    for (const AliasCase& cs : alias_cases)
    {
        bool hit = false;
        for (const cg::db::TypeHintRow& row : store.all_type_hints())
        {
            if (row.source
                    != static_cast<int>(cg::analysis::HintSource::FieldFlow)
                || row.fallback_reason != "ctor_init_flow"
                || hint_owner_name(store, row) != cs.owner
                || row.var_name != cs.var)
            {
                continue;
            }
            hit = true;
            cg::test::check(
                r,
                row.related_var.starts_with("@fnv|"),
                "plain ctor-init alias carries the ctor function domain");
            cg::test::check(
                r,
                !row.related_var.starts_with("@fld|"),
                "shadowed-name RHS never resolves to the field "
                "slot itself");
            cg::test::check(
                r,
                row.type_ids.empty(),
                "pure alias row keeps the type channel empty");
        }
        cg::test::check(r, hit, cs.label);
    }
    // 遮蔽同名的域细节：related_var 的名字段恰是形参拼写。
    for (const cg::db::TypeHintRow& row : store.all_type_hints())
    {
        if (row.fallback_reason == "ctor_init_flow"
            && hint_owner_name(store, row) == "ShadowHolder"
            && row.var_name == "image_")
        {
            cg::test::check(
                r,
                row.related_var.size() >= 6
                    && row.related_var.substr(row.related_var.size() - 6)
                           == "image_",
                "shadowed alias names the parameter, not the field");
        }
    }
    // 负例：数组/字面量 RHS、NSDMI 不发任何 ctor_init_flow 行。
    for (const cg::db::TypeHintRow& row : store.all_type_hints())
    {
        if (row.fallback_reason != "ctor_init_flow")
        {
            continue;
        }
        const std::string owner = hint_owner_name(store, row);
        cg::test::check(
            r,
            !(owner == "OpaqueHolder"
              && (row.var_name == "arr_" || row.var_name == "n_")),
            "array/literal RHS emits nothing");
        cg::test::check(
            r,
            !(owner == "NsdmiHolder" && row.var_name == "nsd_"),
            "NSDMI never goes through the ctor pairing");
    }
    // 负例（多实参值字段）：整体 RHS 的类型证据行存在，但绝不按参拆出
    // 别名（related_var 恒空）。
    bool multi_type_row = false;
    for (const cg::db::TypeHintRow& row : store.all_type_hints())
    {
        if (row.fallback_reason == "ctor_init_flow"
            && hint_owner_name(store, row) == "MultiArgHolder"
            && row.var_name == "v_")
        {
            multi_type_row = true;
            cg::test::check(
                r,
                row.related_var.empty(),
                "multi-arg value field is never split per "
                "argument");
            cg::test::check(
                r,
                store.type_set_text(row.type_ids).find("PairVal")
                    != std::string::npos,
                "whole-RHS type evidence survives");
        }
    }
    cg::test::check(
        r,
        multi_type_row,
        "multi-arg value field emits one whole-RHS row");
    // 派发边：单源字段站点 Medium 连通；双写字段并集双候选低置信。
    const std::vector<DEdge> edges = dispatch_edges(store);
    expect_conf_edge_labeled(
        r,
        edges,
        "PlainHolder::use",
        "RealDev::poke",
        0.7,
        "plain pointer ctor-init connects at medium");
    expect_conf_edge_labeled(
        r,
        edges,
        "RefHolder::use",
        "RealDev::poke",
        0.7,
        "reference member ctor-init connects at medium");
    expect_conf_edge_labeled(
        r,
        edges,
        "ConstBraceHolder::use",
        "RealDev::poke",
        0.7,
        "const/brace ctor-init connects at medium");
    expect_conf_edge_labeled(
        r,
        edges,
        "ShadowHolder::use",
        "RealDev::poke",
        0.7,
        "shadowed-name ctor-init connects at medium");
    expect_conf_edge_labeled(
        r,
        edges,
        "DualWriteHolder::use",
        "RealDev::poke",
        0.4,
        "dual-write keeps candidate one low");
    expect_conf_edge_labeled(
        r,
        edges,
        "DualWriteHolder::use",
        "LocalDev::poke",
        0.4,
        "dual-write keeps candidate two low");
    for (const DEdge& e : edges)
    {
        if (e.src_name == "DualWriteHolder::use")
        {
            cg::test::check(
                r,
                e.confidence <= 0.4,
                "no medium/high edge escapes the dual-write union pool");
        }
    }
}

const cg::test::Registrar reg_ctorinit_plain_arm{
    "analysis.ctorinit.plain_field_arm",
    &ctorinit_plain_field_arm};

// --------------------------------------------- handler-flow 解引用穿透 ----

/**
 * @brief 解引用实参穿透记名（`*p` 剥壳，槽锚点直达操作数）。
 *
 * @internal 两正例：lambda 捕获形参解引用作直接调用实参（HandleSvc 与
 *           第二 sink SinkRef2 的 IService& 形参同链穿透，裸名归外层
 *           函数域，HandleSvc::ctx 参数槽取双 fake 并集、派发边恰两
 *           fake 实现低置信、不含接口类型；一级 record 指针的解引用在
 *           四判据下恒绑定引用/值形参，类型上不可能绑定裸指针形参，
 *           故第二 sink 用引用形参）；四负例：二级指针/非 record
 *           pointee/函数指针解引用调用不产生对象槽证据、值切片实参
 *           不记名（callee 值形参闸死，派生类型不得混入值形参槽）。
 */
void handlerflow_deref_penetration(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "handlerflow");
    cg::test::check(r, sum.failed == 0, "handler-flow fixture indexes cleanly");
    // 调用点实参名：正例记操作数名，负例维持空名。
    bool handle_named = false;
    bool sinkptr_named = false;
    bool sinkval_empty = false;
    bool sinkint_empty = false;
    bool sinkintref_empty = false;
    bool fnptr_indirect = false;
    for (const cg::db::CallSiteRow& row : store.all_call_sites())
    {
        const auto caller = cg::db::get_symbol(store, row.caller_id);
        if (!caller || caller->qualified_name != "handler_flow_host")
        {
            continue;
        }
        if (row.callee_name == "HandleSvc")
        {
            handle_named = row.arg_vars.find("\"ctx\"") != std::string::npos;
        }
        else if (row.callee_name == "SinkRef2")
        {
            sinkptr_named = row.arg_vars.find("\"ctx\"") != std::string::npos;
        }
        else if (row.callee_name == "SinkVal")
        {
            sinkval_empty = row.arg_vars.find("dp") == std::string::npos;
        }
        else if (row.callee_name == "SinkIntRef")
        {
            sinkintref_empty = row.arg_vars.find("pp") == std::string::npos;
        }
        else if (row.callee_name == "SinkInt")
        {
            sinkint_empty = row.arg_vars.find("ip") == std::string::npos;
        }
        else if (row.indirect)
        {
            fnptr_indirect = true;
        }
    }
    cg::test::check(
        r,
        handle_named,
        "deref argument into a record-reference parameter "
        "records the operand name");
    cg::test::check(
        r,
        sinkptr_named,
        "second sink on the same chain records the operand "
        "name too");
    cg::test::check(
        r,
        sinkval_empty,
        "value-slice argument records no operand name");
    cg::test::check(
        r,
        sinkintref_empty,
        "double dereference records no operand name");
    cg::test::check(
        r,
        sinkint_empty,
        "non-record pointee records no operand name");
    cg::test::check(
        r,
        fnptr_indirect,
        "function-pointer dereference call stays indirect");
    // 参数槽终态：HandleSvc::ctx 取双 fake 并集；切片闸保 SinkVal::b 恒
    // 无派生类型。
    bool handle_slot = false;
    bool sinkref2_slot = false;
    bool sinkval_slot = false;
    for (const cg::db::AnalysisSlotRow& row : store.all_analysis_slots())
    {
        // 槽行里只有编号：属主键、变量名、类型集的文本经字符串表反查。
        const std::string owner_key = store.str_of(row.id.owner);
        const std::string var_name = store.str_of(row.id.var);
        const std::string type_set = store.type_set_text(row.type_ids);
        if (owner_key.find("|HandleSvc|") != std::string::npos
            && var_name == "ctx")
        {
            handle_slot = true;
            cg::test::check(
                r,
                type_set.find("FakeSvc") != std::string::npos
                    && type_set.find("OtherSvc") != std::string::npos,
                "handler ctx slot unions both fakes");
            cg::test::check(
                r,
                type_set.find("IService") == std::string::npos,
                "interface type never enters the slot");
        }
        if (owner_key.find("|SinkRef2|") != std::string::npos
            && var_name == "s")
        {
            sinkref2_slot = true;
            cg::test::check(
                r,
                type_set.find("FakeSvc") != std::string::npos
                    && type_set.find("OtherSvc") != std::string::npos,
                "second sink slot unions both fakes");
        }
        if (owner_key.find("|SinkVal|") != std::string::npos && var_name == "b")
        {
            sinkval_slot = true;
            cg::test::check(
                r,
                type_set.find("SinkDerived") == std::string::npos,
                "value-slice gate keeps the derived type out");
        }
    }
    cg::test::check(r, handle_slot, "handler ctx slot exists");
    cg::test::check(r, sinkref2_slot, "second sink slot exists");
    cg::test::check(r, sinkval_slot, "sink value slot exists");
    // 派发边：HandleSvc 体内虚调用恰达两 fake 实现，低置信；无其它
    // 非 0 边。
    const std::vector<DEdge> edges = dispatch_edges(store);
    const DEdge* fake = find_edge(edges, "HandleSvc", "FakeSvc::call");
    const DEdge* other = find_edge(edges, "HandleSvc", "OtherSvc::call");
    cg::test::check(
        r,
        fake != nullptr && other != nullptr,
        "deref penetration reaches both fake implementations");
    cg::test::check(
        r,
        fake != nullptr && fake->confidence == 0.4 && other != nullptr
            && other->confidence == 0.4,
        "multi-candidate param flow stays low (0.4)");
    for (const DEdge& e : edges)
    {
        if (e.src_name == "HandleSvc" && e.confidence > 0.0)
        {
            cg::test::check(
                r,
                e.dst_name == "FakeSvc::call" || e.dst_name == "OtherSvc::call",
                "no non-marker edge escapes the fake pair");
        }
    }
}

const cg::test::Registrar reg_handlerflow_deref{
    "analysis.handlerflow.deref_penetration",
    &handlerflow_deref_penetration};

// --------------------------------------------- attach-shell 工厂穿透 ----

/**
 * @brief 静态方法壳工厂穿透（`类::Attach(T*) 返回壳` 形态）。
 *
 * @internal 六种消费位正例：局部初始化/链式直调/operator=
 *           存储/返回槽/ctor-init 字段写/字段
 *           operator= 写——T* 位实参的 pointee 证据穿透进壳槽并接
 *           通虚派发（单目标 ImplFoo::Virt，Medium 链 0.7）；多参恰一
 *           T* 工厂同享。负例矩阵（双 T* 位、无 T* 位、
 *           非静态方法、无 operator->、非模板壳、自由工厂、值
 *           形参、返回非壳）：判据拒绝后负例槽零实现类混入（形状闸
 *           整档不发）；libc++ 静态方法返回 own 形参标量的干扰源不触
 *           发。
 */
void attachshell_factory_penetration(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "attachshell");
    cg::test::check(r, sum.failed == 0, "attach-shell fixture indexes cleanly");
    // 穿透行形态：related_var 恰是 T* 位实参（局部/返回槽直名，字段写
    // 侧 @fnv 域别名）——判据命中的直接物证。
    bool c1_row = false;
    bool b1_row = false;
    bool c3_row = false;
    bool c4_row = false;
    bool c5_row = false;
    bool c6_row = false;
    for (const cg::db::TypeHintRow& row : store.all_type_hints())
    {
        const std::string owner = hint_owner_name(store, row);
        if (owner == "attach_shell_host" && row.var_name == "s")
        {
            c1_row = row.related_var == "raw";
        }
        if (owner == "attach_shell_host" && row.var_name == "u")
        {
            b1_row = row.related_var == "raw";
        }
        if (owner == "attach_shell_host" && row.var_name == "t")
        {
            // 写侧路径的别名自带 @fnv 域编码（shell_store_rhs 归一），
            // 名字段以 |raw 收尾。
            c3_row = row.related_var.starts_with("@fnv|")
                     && row.related_var.ends_with("|raw");
        }
        if (owner == "ret_shell" && row.var_name == "#ret")
        {
            c4_row = row.related_var == "p";
        }
        if (owner == "Holder" && row.var_name == "f_")
        {
            if (row.fallback_reason == "ctor_init_flow")
            {
                c5_row = row.related_var.starts_with("@fnv|")
                         && row.related_var.ends_with("|p");
            }
            if (row.fallback_reason == "field_flow")
            {
                c6_row = row.related_var.starts_with("@fnv|")
                         && row.related_var.ends_with("|p");
            }
        }
    }
    cg::test::check(r, c1_row, "C1 local init aliases the factory argument");
    cg::test::check(
        r,
        b1_row,
        "multi-argument factory aliases its single T* argument");
    cg::test::check(
        r,
        c3_row,
        "C3 operator= store aliases the factory argument");
    cg::test::check(r, c4_row, "C4 return slot aliases the factory argument");
    cg::test::check(
        r,
        c5_row,
        "C5 ctor-init field store carries the ctor domain");
    cg::test::check(
        r,
        c6_row,
        "C6 field operator= store carries the writer domain");
    // 链式直调站点：接收者名穿透为工厂实参名。
    bool c2_receiver = false;
    for (const cg::db::CallSiteRow& row : store.all_call_sites())
    {
        const auto caller = cg::db::get_symbol(store, row.caller_id);
        if (caller && caller->qualified_name == "attach_shell_host"
            && row.callee_name == "Virt" && row.receiver_name == "raw")
        {
            c2_receiver = true;
        }
    }
    cg::test::check(
        r,
        c2_receiver,
        "C2 chained factory receiver resolves to the argument");
    // 槽终态：正例槽拿实现类；负例槽零实现类混入。
    cg::test::check(
        r,
        slot_has_impl_type(store, "attach_shell_host", "s"),
        "C1 slot reaches the implementation");
    cg::test::check(
        r,
        slot_has_impl_type(store, "attach_shell_host", "t"),
        "C3 slot reaches the implementation");
    cg::test::check(
        r,
        slot_has_impl_type(store, "attach_shell_host", "u"),
        "B1 slot reaches the implementation");
    cg::test::check(
        r,
        slot_has_impl_type(store, "ret_shell", "#ret"),
        "C4 return slot reaches the implementation");
    cg::test::check(
        r,
        slot_has_impl_type(store, "Holder", "f_"),
        "C5/C6 field slot reaches the implementation");
    for (const std::string_view neg : {"tp", "fo", "fv", "cloned"})
    {
        cg::test::check(
            r,
            !slot_has_impl_type(store, "attach_shell_host", neg),
            "negative factory slot stays free of the "
            "implementation");
    }
    // B3 free factory：调用点本身绝不被工厂形态穿透（无实参直名行）；
    // 工厂体内的壳构造穿透 + 返回流是既有机制，不在本断言面。
    bool mb_penetrated = false;
    for (const cg::db::TypeHintRow& row : store.all_type_hints())
    {
        if (hint_owner_name(store, row) == "attach_shell_host"
            && row.var_name == "mb" && row.related_var == "raw")
        {
            mb_penetrated = true;
        }
    }
    cg::test::check(
        r,
        !mb_penetrated,
        "free factory call site never takes the penetration");
    // 派发边：六消费位汇成单目标实现；host 的全部虚边不得指向别处。
    const std::vector<DEdge> edges = dispatch_edges(store);
    const DEdge*             host_edge =
        find_edge(edges, "attach_shell_host", "ImplFoo::Virt");
    cg::test::check(
        r,
        host_edge != nullptr,
        "factory penetration connects the virtual dispatch");
    cg::test::check(
        r,
        host_edge != nullptr && host_edge->confidence == 0.7,
        "single-source factory chain stays at medium");
    cg::test::check(
        r,
        find_edge(edges, "Holder::use", "ImplFoo::Virt") != nullptr,
        "ctor-init/field store chains reach the dispatch");
    for (const DEdge& e : edges)
    {
        if (e.src_name == "attach_shell_host" && e.confidence > 0.0)
        {
            cg::test::check(
                r,
                e.dst_name == "ImplFoo::Virt",
                "no edge escapes the sole implementation");
        }
    }
}

const cg::test::Registrar reg_attachshell_factory{
    "analysis.attachshell.factory_penetration",
    &attachshell_factory_penetration};

const cg::test::Registrar reg_symbits_tier_bit_equivalence{
    "analysis.symbits_tier_bit_equivalence",
    &symbits_tier_bit_equivalence};

// --------------------------------------------- tmplFold 上行折算 ----------

/**
 * @brief CRTP 特化行 -> 主模板行的上行折算（ancestor_distances 并行
 *        extends 与 specializes 正向）。
 *
 * @internal CRTP 模板基形态（class Impl : Base<Impl>）的 extends 边挂在
 *           主模板行、特化行无 extends 出边——只走 extends 的祖先链到
 *           特化行即死，nearest_overrides 对方法宿主在主模板行的家族
 *           结构性零交集（family_ambiguous 站点中 CRTP
 * 模板主/实例链断裂带的根因）。四形态断言： 动态路径唯一默认实现（famamb ->
 * direct_new 收敛 1.0）、静 态路径 final 接收者（absent ->
 * static_final_unique，且绝不 指向家族内兄弟覆盖）、两级模板链（折算与 extends
 * 混合跳跃 三步达宿主）、跨家族隔离护栏（同名方法互不串，零误连）。
 */
void crtp_template_fold_upfold(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "crtp-template-fold");
    cg::test::check(r, sum.failed == 0, "crtp-template-fold indexes cleanly");
    const std::vector<DEdge> edges = dispatch_edges(store);

    // 形态 A：dyn=AcmeGadget 的距离表折算后含主模板行（唯一步），唯一
    // 默认实现收敛——direct_new 强证据保 1.0。
    const auto gadget = site_for(store, "probe_gadget_dynamic", "tick", true);
    cg::test::check(
        r,
        gadget.has_value() && gadget->resolved
            && gadget->candidates.find("direct_new_nearest_converged")
                   != std::string::npos,
        "default-impl-on-primary converges after the upward fold");
    const DEdge* gadget_edge = nullptr;
    for (const DEdge& e : edges)
    {
        if (e.src_name == "probe_gadget_dynamic" && e.confidence == 1.0)
        {
            gadget_edge = &e;
        }
    }
    cg::test::check(
        r,
        gadget_edge != nullptr
            && gadget_edge->dst_name.find("tick") != std::string::npos,
        "folded dynamic site carries a single 1.0 edge at the primary");

    // 形态 B：final 具体类无成员，最近覆盖只能落主模板行——折算前
    // absent 不直连，折算后 static_final_unique；唯一性护栏：绝不指向
    // 家族内兄弟覆盖 AcmePlainUser::cost。
    const auto sealed = site_for(store, "probe_sealed_static", "cost", true);
    cg::test::check(
        r,
        sealed.has_value() && sealed->resolved
            && sealed->candidates.find("static_final_unique")
                   != std::string::npos,
        "final CRTP receiver resolves via static_final_unique");
    const DEdge* sealed_edge = nullptr;
    for (const DEdge& e : edges)
    {
        if (e.src_name == "probe_sealed_static" && e.confidence == 1.0)
        {
            sealed_edge = &e;
        }
    }
    cg::test::check(
        r,
        sealed_edge != nullptr
            && sealed_edge->dst_name.find("cost") != std::string::npos
            && sealed_edge->dst_name.find("AcmePlainUser") == std::string::npos,
        "static final direct never points at the sibling override");

    // 形态 E：两级模板链连跳三步（特化行 -> 主模板 -> dependent 基类
    // 主模板行）才到 step 宿主——折算与 extends 混合链路可达。
    const auto deep = site_for(store, "probe_deep_chain", "step", true);
    cg::test::check(
        r,
        deep.has_value() && deep->resolved
            && deep->candidates.find("_nearest_converged") != std::string::npos,
        "two-level template chain reaches the primary host");
    bool deep_edge = false;
    for (const DEdge& e : edges)
    {
        if (e.src_name == "probe_deep_chain" && e.confidence == 1.0
            && e.dst_name.find("step") != std::string::npos)
        {
            deep_edge = true;
        }
    }
    cg::test::check(
        r,
        deep_edge,
        "two-level chain site carries a 1.0 edge at the primary");

    // 形态 C：跨家族隔离——同名 tag 方法、独立 CRTP 家族，AcmeBeta 的
    // 候选面绝不混入 AcmeAlpha 家族成员（零误连纪律）。
    const auto cross = site_for(store, "probe_cross_family", "tag", true);
    cg::test::check(
        r,
        cross.has_value() && cross->resolved
            && cross->candidates.find("AcmeAlpha") == std::string::npos,
        "same-name sibling family never leaks into the candidate face");
    bool no_leak = true;
    for (const DEdge& e : edges)
    {
        if (e.src_name == "probe_cross_family"
            && e.dst_name.find("AcmeAlpha") != std::string::npos)
        {
            no_leak = false;
        }
    }
    cg::test::check(
        r,
        no_leak,
        "no dispatch edge from the isolated family crosses over");
}

const cg::test::Registrar reg_crtp_template_fold_upfold{
    "analysis.dispatch.crtp_template_fold_upfold",
    &crtp_template_fold_upfold};

// ------------------------------------------------ implicitThis 臂 ----------

/**
 * @brief 隐式 this 穿透模板语境：CRTP 主模板行方法体内的裸虚调用按
 *        descendant_subtree 折算闭包决议。
 *
 * @internal 调用方所属记录带 is_template 位时不再整档跳过，进专用分
 *           支（绕过 has_descendant 纯 extends 口径的 final 判定——主
 *           模板看不见特化行后代会假阳性直连）。三变体：特化侧不覆盖
 *           时闭包内唯一非纯成员（主模板自己的共享实现）→ High(1.0)
 *           直连 reason=implicit_this_template_unique，闭包外同根接
 *           口实现绝不入候选（零误连）；特化侧覆盖 → 闭包内多命中 →
 *           Low 披露 reason=implicit_this_template_narrowed（不猜，
 *           绝不发推断边）；折算缺边守门 → 主模板只声明不定型使实例行
 *           缺 specializes 出边，唯一命中降 0.4 披露 reason 带
 *           fold_gap（缺口在案不直连）。
 */
void implicit_this_template_crtp(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "implicit-this-crtp");
    cg::test::check(r, sum.failed == 0, "implicit-this-crtp indexes cleanly");
    const std::vector<DEdge> edges = dispatch_edges(store);

    // 变体一：唯一命中直连——1.0 边落在主模板自己的 AddRef 上。
    const auto uniq =
        site_for(store, "AcmePartBase::QueryInterface", "AddRef", true);
    cg::test::check(
        r,
        uniq.has_value() && uniq->resolved
            && uniq->candidates.find("implicit_this_template_unique")
                   != std::string::npos,
        "unique fold hit direct-connects with "
        "implicit_this_template_unique");
    const DEdge* uniq_edge = nullptr;
    for (const DEdge& e : edges)
    {
        if (e.src_name == "AcmePartBase::QueryInterface" && e.confidence == 1.0)
        {
            uniq_edge = &e;
        }
    }
    cg::test::check(
        r,
        uniq_edge != nullptr
            && uniq_edge->dst_name.find("AcmePartBase::AddRef")
                   != std::string::npos,
        "unique fold hit carries a single 1.0 edge at the primary");
    // 零误连护栏：闭包外实现（AcmeForeignPart）不进候选面、不进边。
    cg::test::check(
        r,
        uniq.has_value()
            && uniq->candidates.find("AcmeForeignPart") == std::string::npos,
        "out-of-closure sibling never enters the unique-hit face");
    bool no_foreign_edge = true;
    for (const DEdge& e : edges)
    {
        if (e.src_name == "AcmePartBase::QueryInterface"
            && e.dst_name.find("AcmeForeignPart") != std::string::npos)
        {
            no_foreign_edge = false;
        }
    }
    cg::test::check(
        r,
        no_foreign_edge,
        "no dispatch edge crosses to the out-of-closure sibling");

    // 变体二：特化侧覆盖——闭包内两命中（主模板行 + 显式特化行的
    // AddRef），披露不猜。
    const auto multi =
        site_for(store, "AcmeProxyBase::QueryInterface", "AddRef", true);
    cg::test::check(
        r,
        multi.has_value() && !multi->resolved
            && multi->fallback_reason.find("implicit_this_template_narrowed")
                   != std::string::npos
            && multi->candidates.find("AcmeProxyBase<int>")
                   != std::string::npos,
        "specialization-side override stays a narrowed disclosure");
    bool multi_inferred = false;
    for (const DEdge& e : edges)
    {
        if (e.src_name == "AcmeProxyBase::QueryInterface" && e.confidence > 0.0)
        {
            multi_inferred = true;
        }
    }
    cg::test::check(
        r,
        !multi_inferred,
        "multi-hit template site never emits an inferred edge");

    // 变体三：折算缺边守门——唯一命中降 0.4 披露，绝不直连。
    const auto gated = site_for(store, "AcmeGateBase::open", "alive", true);
    cg::test::check(
        r,
        gated.has_value() && !gated->resolved
            && gated->fallback_reason.find("implicit_this_template_fold_gap")
                   != std::string::npos,
        "fold-gap in the family downgrades the unique hit to disclosure");
    bool gated_inferred = false;
    for (const DEdge& e : edges)
    {
        if (e.src_name == "AcmeGateBase::open" && e.confidence > 0.0)
        {
            gated_inferred = true;
        }
    }
    cg::test::check(
        r,
        !gated_inferred,
        "fold-gap site never emits an inferred edge");
}

const cg::test::Registrar reg_implicit_this_template{
    "analysis.dispatch.implicit_this_template",
    &implicit_this_template_crtp};

// ---------------------------------------------------- 写穿性三闸 ----------

/**
 * @brief 闸一：返回槽壳透传（`return 壳变量;` 的拷贝/move 构造形态）。
 *
 * @internal 构造穿透臂对无 T* 形参位的拷贝/move 构造此前整档 no-op，
 *           返回槽零行、消费方 return_flow 边建而值空（断链在中继第一
 *           跳）。拷贝源别名边把返回槽接到源壳变量槽（pointee 语义），
 *           上游工厂证据经函数内传播并入；花括号壳构造单元素穿透。断言面：
 *           中继返回的别名行、消费方收敛唯一实现、局部拷贝同语义、花
 *           括号构造穿透且壳类型不入槽、两实现并流保持披露 may（无唯
 *           一边）、非模板壳维持既有聚合路径。
 */
void return_shell_passthrough(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "return-shell-passthrough");
    cg::test::check(
        r,
        sum.failed == 0,
        "return-shell-passthrough indexes cleanly");
    const std::vector<DEdge> edges = dispatch_edges(store);

    // 中继工厂：#ret 上的拷贝源别名行（槽级单值边）。
    bool relay_alias = false;
    for (const cg::db::TypeHintRow& row : store.all_type_hints())
    {
        const auto owner = cg::db::get_symbol(store, row.owner_id);
        if (owner && owner->qualified_name == "RelaySession"
            && row.var_name == "#ret"
            && row.source
                   == static_cast<int>(cg::analysis::HintSource::LocalCopy)
            && row.related_var == "ctx"
            && row.fallback_reason == "shell_pointee_flow")
        {
            relay_alias = true;
        }
    }
    cg::test::check(
        r,
        relay_alias,
        "return of a shell local emits the copy-source alias row on #ret");

    // 消费方：中继链收敛到唯一实现（0.7 档以上推断边）。
    const DEdge* relay_edge = nullptr;
    for (const DEdge& e : edges)
    {
        if (e.src_name == "ConsumeRelay" && e.confidence >= 0.7)
        {
            relay_edge = &e;
        }
    }
    cg::test::check(
        r,
        relay_edge != nullptr
            && relay_edge->dst_name.find("AcmeSession") != std::string::npos,
        "relay consumer resolves through the shell copy alias");

    // 局部拷贝（拷贝初始化形态）同语义。
    bool copy_edge = false;
    for (const DEdge& e : edges)
    {
        if (e.src_name == "UseLocalCopy" && e.confidence >= 0.7
            && e.dst_name.find("AcmeSession") != std::string::npos)
        {
            copy_edge = true;
        }
    }
    cg::test::check(
        r,
        copy_edge,
        "copy-initialization of a shell carries the same alias semantics");

    // 花括号壳构造：单元素穿透（壳类型绝不如槽），保持 High 直证。
    const DEdge* brace_edge = nullptr;
    for (const DEdge& e : edges)
    {
        if (e.src_name == "ConsumeBrace" && e.confidence >= 0.9)
        {
            brace_edge = &e;
        }
    }
    cg::test::check(
        r,
        brace_edge != nullptr
            && brace_edge->dst_name.find("AcmeSession") != std::string::npos,
        "brace construction of a shell penetrates the single element");
    bool brace_shell_type = false;
    for (const cg::db::TypeHintRow& row : store.all_type_hints())
    {
        const auto owner = cg::db::get_symbol(store, row.owner_id);
        if (owner && owner->qualified_name == "ConsumeBrace"
            && row.var_name == "s"
            && row.source
                   != static_cast<int>(cg::analysis::HintSource::Declared)
            && store.type_set_text(row.type_ids).find("AcmeHandle")
                   != std::string::npos)
        {
            brace_shell_type = true;
        }
    }
    cg::test::check(
        r,
        !brace_shell_type,
        "the shell's own static type never enters the pointee slot");

    // 两实现并流：披露 may，双方候选俱在，绝不发唯一边。
    const auto amb = site_for(store, "ConsumeAmbiguous", "Id", true);
    cg::test::check(
        r,
        amb.has_value()
            && amb->candidates.find("AcmeSession") != std::string::npos
            && amb->candidates.find("AcmeAltSession") != std::string::npos,
        "two-implementation merge keeps both candidates disclosed");
    bool amb_unique = false;
    for (const DEdge& e : edges)
    {
        if (e.src_name == "ConsumeAmbiguous" && e.confidence >= 0.7)
        {
            amb_unique = true;
        }
    }
    cg::test::check(
        r,
        !amb_unique,
        "the ambiguous merge never fabricates a unique dispatch edge");

    // 非模板壳：模板判据外，既有聚合路径原样（不崩、不变更）。
    bool plain_legacy = false;
    for (const cg::db::TypeHintRow& row : store.all_type_hints())
    {
        const auto owner = cg::db::get_symbol(store, row.owner_id);
        if (owner && owner->qualified_name == "RelayPlain"
            && row.var_name == "#ret"
            && row.source
                   == static_cast<int>(
                       cg::analysis::HintSource::DirectAggregate))
        {
            plain_legacy = true;
        }
    }
    cg::test::check(
        r,
        plain_legacy,
        "non-template shells keep the legacy aggregate path");
}

const cg::test::Registrar reg_return_shell_passthrough{
    "analysis.dispatch.return_shell_passthrough",
    &return_shell_passthrough};

/**
 * @brief 闸二：出参写回补采（工具写回 f(值, 出参槽) 与出参壳取址写回
 *        `*v.Put() = e` 两形态）。
 *
 * @internal 工厂把 `*pp = 值` 委托给中转函数时，工厂自己的出参形参槽
 *           零行、调用方写回触发永不点火；出参包装壳经取址方法解引用
 *           写回时同病。签名方向闸（形参双剥恰两层且最深 pointee 是记
 *           录）+ 值配对闸（值 pointee 记录派生自或等于出参 pointee）
 *           + 值源三形态（壳工厂模板实参直取/透传接收者/一级指针源）。
 *           断言面：工具写回行落工厂出参槽、两形态消费方均收敛唯一、
 *           非派生值的配对闸拒绝（无行、消费方保持 fallback）。
 */
void out_param_write_back(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "out-param-write-back");
    cg::test::check(r, sum.failed == 0, "out-param-write-back indexes cleanly");
    const std::vector<DEdge> edges = dispatch_edges(store);

    // 工具写回行：工厂出参槽上的 out_param_tool 行（值源 = 壳工厂模板
    // 实参直取）。
    bool tool_row = false;
    for (const cg::db::TypeHintRow& row : store.all_type_hints())
    {
        const auto owner = cg::db::get_symbol(store, row.owner_id);
        if (owner && owner->qualified_name == "AcmeCreateSvc"
            && row.var_name == "pp_out"
            && row.source
                   == static_cast<int>(cg::analysis::HintSource::OutParamFlow)
            && row.fallback_reason == "out_param_tool"
            && store.type_set_text(row.type_ids).find("AcmeSvc")
                   != std::string::npos)
        {
            tool_row = true;
        }
    }
    cg::test::check(
        r,
        tool_row,
        "the delegated write lands on the factory's out-param slot");

    // 工具写回形态消费方：写回触发点火，收敛唯一实现。
    const DEdge* tool_edge = nullptr;
    for (const DEdge& e : edges)
    {
        if (e.src_name == "ConsumeTool" && e.confidence >= 0.7)
        {
            tool_edge = &e;
        }
    }
    cg::test::check(
        r,
        tool_edge != nullptr
            && tool_edge->dst_name.find("AcmeSvc") != std::string::npos,
        "tool write-back consumer resolves to the unique implementation");

    // 取址写回行：绑定出参槽上的 out_param_flow 行（related 边到
    // DirectNew 局部）。
    bool put_row = false;
    for (const cg::db::TypeHintRow& row : store.all_type_hints())
    {
        const auto owner = cg::db::get_symbol(store, row.owner_id);
        if (owner && owner->qualified_name == "AcmeCreateSvcOut"
            && row.var_name == "pp_out"
            && row.source
                   == static_cast<int>(cg::analysis::HintSource::OutParamFlow)
            && row.fallback_reason == "out_param_flow"
            && row.related_var == "impl")
        {
            put_row = true;
        }
    }
    cg::test::check(
        r,
        put_row,
        "the address-of write through the bound shell reaches the slot");

    const DEdge* put_edge = nullptr;
    for (const DEdge& e : edges)
    {
        if (e.src_name == "ConsumeOutBox" && e.confidence >= 0.7)
        {
            put_edge = &e;
        }
    }
    cg::test::check(
        r,
        put_edge != nullptr
            && put_edge->dst_name.find("AcmeSvc") != std::string::npos,
        "address-of write-back consumer resolves to the implementation");

    // 非派生值：配对闸拒绝，无补采行（槽证据层守恒）。
    bool bad_row = false;
    for (const cg::db::TypeHintRow& row : store.all_type_hints())
    {
        const auto owner = cg::db::get_symbol(store, row.owner_id);
        if (owner && owner->qualified_name == "AcmeCreateUnrelated"
            && row.var_name == "pp_out"
            && row.fallback_reason == "out_param_tool")
        {
            bad_row = true;
        }
    }
    cg::test::check(
        r,
        !bad_row,
        "a value outside the out pointee's hierarchy never locks the slot");
    // 消费方站点：拒绝配对后无任何动态证据，静态决议启用前维持 fallback 带；
    // 宿主抽象直连后按全库唯一非纯 override 直连（Work 家族唯一
    // 实现 AcmeSvc，接口纯虚——与槽证据无关的家族级证明面）。
    const auto bad = site_for(store, "ConsumeUnrelated", "Work", true);
    cg::test::check(
        r,
        bad.has_value() && bad->resolved
            && bad->candidates.find("family_unique_override")
                   != std::string::npos,
        "the rejected pairing still resolves via the library-unique override");

    // 三级指针负形（方向闸深度半边）：out-out 形态（槽收槽）即使另一位
    // 实参是派生记录值也必须被深度闸拒绝——零 out_param_tool 证据行落
    // 三级槽。
    bool deep_row = false;
    for (const cg::db::TypeHintRow& row : store.all_type_hints())
    {
        const auto owner = cg::db::get_symbol(store, row.owner_id);
        if (owner && owner->qualified_name == "AcmeCreateDeep"
            && row.fallback_reason == "out_param_tool")
        {
            deep_row = true;
        }
    }
    cg::test::check(
        r,
        !deep_row,
        "a triple-level pointer slot never receives a tool write row");
}

const cg::test::Registrar reg_out_param_write_back{
    "analysis.dispatch.out_param_write_back",
    &out_param_write_back};

/**
 * @brief 接收者在场守卫：隐式 this 回退对三类在源码里写了接收者表达式
 *        的形态绝不接管调用方所属类；真裸 this 的回退语义保持。
 *
 * @internal 出参解引用（`(*pp_out)->AddRef()`）解析到出参槽并收敛到写
 *           入的实现；链式 getter（`ref.get().AddRef()`，非虚中间环节
 *           对象子结构性不可达）置在场未解析位、站点维持披露；裸数组
 *           下标（`slots[i]->AddRef()`）无元素行时同样维持披露。三形
 *           态站点都不得出现指向调用方类自身 override 的推断边（同家
 *           族错对象直连）；对照的裸 this 调用保持 1.0 直连
 *           （reason=implicit_this_unique）。
 */
void recvfail_guard(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "recvfail-guard");
    cg::test::check(r, sum.failed == 0, "recvfail-guard indexes cleanly");
    const std::vector<DEdge> edges = dispatch_edges(store);

    // 形态一（出参解引用）：接收者名解析到出参槽，写回行类型化槽内
    // 容，动态证据收敛到写入的实现。
    const DEdge* deref = find_edge(
        edges,
        "AcmeHostWidget::ProduceJson",
        "AcmeJsonWidget::AddRef");
    cg::test::check(
        r,
        deref != nullptr && deref->confidence >= 0.7,
        "out-param dereference resolves to the stored implementation");
    const DEdge* deref_wrong = find_edge(
        edges,
        "AcmeHostWidget::ProduceJson",
        "AcmeHostWidget::AddRef");
    cg::test::check(
        r,
        deref_wrong == nullptr,
        "out-param dereference never adopts the caller's own override");
    // 结构判据（reason 无关）：观察站的推断边置信上限 0.7——任何
    // High(1.0) 直连（无论换什么 reason 路径：隐式 this 回退、宿主
    // 抽象直连、未来新增分支）都是把动态收敛站伪装成唯一目标，一律
    // 违例。字面 reason 匹配对"换路径迁移"结构性失明（真库对照实锤：守
    // 卫挡掉 implicit_this 后同一站点被 family_unique_override 重新
    // 接管仍 High）。
    const double deref_top =
        top_inferred_confidence(edges, "AcmeHostWidget::ProduceJson");
    cg::test::check(
        r,
        deref_top <= 0.7,
        "out-param dereference site never carries a high-confidence "
        "inferred edge, whatever the reason path");

    // 形态二（链式 getter）：非虚中间环节不可达，接收者双空 + 在场位
    // ——回退整档不接管，站点维持披露（无推断边、原因如实）。
    const DEdge* chain_wrong =
        find_edge(edges, "AcmeHostWidget::ChainCall", "AcmeHostWidget::AddRef");
    cg::test::check(
        r,
        chain_wrong == nullptr,
        "chained-getter site never adopts the caller's own override");
    const auto chain_site =
        site_named(store, "AcmeHostWidget::ChainCall", "AddRef");
    cg::test::check(
        r,
        chain_site.has_value() && !chain_site->resolved
            && chain_site->fallback_reason.find("no_dynamic_type_evidence")
                   != std::string::npos,
        "chained-getter site stays disclosed with the honest reason");
    cg::test::check(
        r,
        top_inferred_confidence(edges, "AcmeHostWidget::ChainCall") < 0.95,
        "chained-getter site stays free of high-confidence inferred "
        "edges, whatever the reason path");

    // 形态三（裸数组下标）：接收者是数组元素，无元素行时维持披露。
    const DEdge* sub_wrong =
        find_edge(edges, "SubscriptCall", "AcmeHostWidget::AddRef");
    cg::test::check(
        r,
        sub_wrong == nullptr,
        "subscript site never adopts the caller's own override");
    cg::test::check(
        r,
        top_inferred_confidence(edges, "SubscriptCall") < 0.95,
        "subscript site stays free of high-confidence inferred edges, "
        "whatever the reason path");

    // 对照（真裸 this）：无接收者表达式的调用保持隐式 this 直连。
    const DEdge* solo =
        find_edge(edges, "AcmeSoloHost::Run", "AcmeSoloHost::Poke");
    cg::test::check(
        r,
        solo != nullptr && solo->confidence == 1.0,
        "bare-this control keeps the direct resolution");
    const auto solo_site = site_named(store, "AcmeSoloHost::Run", "Poke");
    cg::test::check(
        r,
        solo_site.has_value() && solo_site->resolved
            && solo_site->candidates.find("implicit_this_unique")
                   != std::string::npos,
        "bare-this control still carries reason=implicit_this_unique");
}

const cg::test::Registrar reg_recvfail_guard{
    "analysis.dispatch.recvfail_guard",
    &recvfail_guard};

/**
 * @brief 闸三：iid 锁形状（QI(令牌, 出参位) 与成员模板 As 形态）——
 *        行发射熔断守恒。
 *
 * @internal iid 令牌与出参方向位/As 成员模板的判据在采集层保留，但两
 *           形态的证据行发射在真库（687 TU 全量）上触发未定位的写库
 *           段段错误（隔离实验：发射关全量成功、发射开稳定崩溃），按
 *           "拿不准的形态宁可不开闸"纪律整体熔断（见 iid_lock_call 的
 *           熔断注释）。本测试断言熔断守恒：全库零 qi 证据行、负形依
 *           旧闭合、索引零失败（判定路径仍在跑、不崩）。消费方站点在
 *           熔断下无动态证据，由静态决议接管（宿主抽象直连按
 *           家族级证明面 High 直连、final 具体类接收者走既有第一优
 *           先）——直连不消费槽证据，与证据行熔断不冲突。
 */
/** 类型提示表是否有 (owner 精确名, 槽名, 原因) 行。 */
[[nodiscard]]
auto type_hint_row_exists(
    cg::db::GraphStore& store,
    std::string_view    owner,
    std::string_view    var,
    std::string_view    reason) -> bool
{
    for (const cg::db::TypeHintRow& row : store.all_type_hints())
    {
        const auto own = cg::db::get_symbol(store, row.owner_id);
        if (own && own->qualified_name == owner && row.var_name == var
            && row.fallback_reason == reason)
        {
            return true;
        }
    }
    return false;
}

void iid_lock_write_through(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "iid-lock-write-through");
    cg::test::check(
        r,
        sum.failed == 0,
        "iid-lock-write-through indexes cleanly");
    const std::vector<DEdge> edges = dispatch_edges(store);

    // 熔断守恒：三种形态全部零证据行。
    cg::test::check(
        r,
        !type_hint_row_exists(store, "ConsumeQI", "p_backend", "qi_iid_lock"),
        "the QI out slot stays row-free under the fused emission");
    cg::test::check(
        r,
        !type_hint_row_exists(store, "ConsumeWideQI", "p_wide", "qi_iid_lock"),
        "the wide QI out slot stays row-free under the fused emission");
    cg::test::check(
        r,
        !type_hint_row_exists(store, "ConsumeAs", "backend", "qi_iid_ret"),
        "the As result slot stays row-free under the fused emission");

    // 单实现接口：熔断下零证据行（上方三条守恒断言），消费方站点不再
    // 有动态证据——宿主抽象直连按家族级证明面（Mat 纯虚 × 全库唯一
    // 非纯 override）High 直连；这与 iid 证据行熔断不冲突（直连不消费
    // 槽证据），误连面为空（全库唯一实现是唯一可能目标）。
    const auto qi = site_for(store, "ConsumeQI", "Mat", true);
    cg::test::check(
        r,
        qi.has_value() && qi->resolved
            && qi->candidates.find("family_unique_override")
                   != std::string::npos
            && qi->candidates.find("\"confidence\":\"high\"")
                   != std::string::npos,
        "the QI consumer resolves via the library-unique override at high");
    bool qi_unique = false;
    for (const DEdge& e : edges)
    {
        if (e.src_name == "ConsumeQI" && e.confidence == 1.0
            && e.dst_name.find("CpuBackend") != std::string::npos)
        {
            qi_unique = true;
        }
    }
    cg::test::check(r, qi_unique, "the direct link edge lands at exactly 1.0");

    // 双实现接口：无唯一边（熔断下同样不产唯一边）。
    bool wide_unique = false;
    for (const DEdge& e : edges)
    {
        if (e.src_name == "ConsumeWideQI" && e.confidence >= 0.7
            && e.dst_name.find("Wide") != std::string::npos)
        {
            wide_unique = true;
        }
    }
    cg::test::check(
        r,
        !wide_unique,
        "a two-implementation family never yields a unique edge");

    // As 形态消费方：结果槽无锁（无证据行），接口指针接收者按宿主
    // 抽象直连；具体类接收者的对照站（ConsumeAsConcrete）走既有第一
    // 优先 sealed 根直连。
    const auto as = site_for(store, "ConsumeAs", "Mat", true);
    cg::test::check(
        r,
        as.has_value() && as->resolved
            && as->candidates.find("family_unique_override")
                   != std::string::npos,
        "the As consumer resolves via the library-unique override");
    const auto as_conc = site_for(store, "ConsumeAsConcrete", "Mat", true);
    cg::test::check(
        r,
        as_conc.has_value() && as_conc->resolved
            && as_conc->candidates.find("static_unique_override")
                   != std::string::npos,
        "the concrete receiver resolves via the sealed static root");

    // 负形：非令牌实参与具体类模板实参闸门依旧闭合。
    cg::test::check(
        r,
        !type_hint_row_exists(
            store,
            "ConsumeNoToken",
            "p_backend",
            "qi_iid_lock"),
        "a non-token argument keeps the QI gate closed");
    cg::test::check(
        r,
        !type_hint_row_exists(
            store,
            "ConsumeAsConcrete",
            "backend",
            "qi_iid_ret"),
        "a concrete template argument keeps the As gate closed");
    const auto no_tok = site_for(store, "ConsumeNoToken", "Mat", true);
    cg::test::check(
        r,
        no_tok.has_value() && no_tok->resolved
            && no_tok->candidates.find("family_unique_override")
                   != std::string::npos,
        "the no-token consumer resolves via the library-unique override");
}

const cg::test::Registrar reg_iid_lock_write_through{
    "analysis.dispatch.iid_lock_write_through",
    &iid_lock_write_through};

/**
 * @brief 异族豁免封口：缺席细分三态（异族豁免提档 / 接口名阻断 /
 *        final 封口缺失阻断）。
 *
 * @internal 缺席细分语义：key 解析失败与家族零交集分开计数；家族零
 *           交集的缺席类型逐个对照接收者声明面排除域（extends 后代
 *           闭包并集）分类——闭包外是可证噪声（豁免出封口条件），
 *           闭包内的接口名是合法声明面的合法缺席（其正解是家族闭包
 *           展开后参与收敛，保持阻断）。四闸合取的后两闸：槽截断观
 *           测位与 final 封口（唯一目标的方法级/宿主类级 final 语法
 *           位，或家族全库唯一非纯成员旁路）。污染手段与既有夹具同
 *           款：C 风格转换保留操作数证据（界外类型灌入形参槽）、
 *           static_cast 向下转型把接口名记为合法动态候选。
 */
void unrelated_absence_final_seal_gates(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum =
        index_fixture(store, "dispatch-unrelated-absence-final-seal");
    cg::test::check(
        r,
        sum.failed == 0,
        "dispatch-unrelated-absence-final-seal indexes cleanly");
    const std::vector<DEdge> edges = dispatch_edges(store);

    // 态一：异族缺席豁免 + 类级 final 封口 -> 提档 medium（0.7）。
    const DEdge* xeno = find_edge(edges, "render", "AcmeGlyph::Render");
    cg::test::check(
        r,
        xeno != nullptr && xeno->confidence == 0.7,
        "xeno-exempt convergence promotes to medium (0.7)");
    const auto xeno_site = site_for(store, "render", "Render", true);
    cg::test::check(
        r,
        xeno_site.has_value() && xeno_site->resolved
            && xeno_site->candidates.find("nearest_converged_filtered")
                   != std::string::npos,
        "promoted site carries reason=nearest_converged_filtered");
    // 家族第二实现不得混入（final 封口封死的是槽观测外类型，不是披露
    // 候选——nearest 并集唯一由异族豁免保证）。
    cg::test::check(
        r,
        xeno_site.has_value()
            && xeno_site->candidates.find("|AcmePlainGlyph|Render|")
                   == std::string::npos,
        "the off-slot sibling implementation stays out of candidates");

    // 态四：异族豁免成立但 final 封口缺失（家族多实现、槽内目标无
    // final 位）-> 保持弱带 0.4，不伪装唯一。
    const DEdge* no_final = find_edge(edges, "size", "AcmeWidePane::Size");
    cg::test::check(
        r,
        no_final != nullptr && no_final->confidence == 0.4,
        "no-final unique convergence stays low (0.4)");
    const auto no_final_site = site_for(store, "size", "Size", true);
    cg::test::check(
        r,
        no_final_site.has_value()
            && no_final_site->candidates.find("nearest_converged_filtered")
                   == std::string::npos,
        "the unsealed target never reports nearest_converged_filtered");

    // 态二：接口名缺席（抽象中间接口是接收者声明面的后代）-> 阻断，
    // 保持 0.4（接口是合法声明面，家族闭包展开前不得豁免；家族另加
    // 第二实现使其非唯一，全库唯一旁路同样不可达，归因精确）。
    const DEdge* iface = find_edge(edges, "area", "AcmeDisc::Area");
    cg::test::check(
        r,
        iface != nullptr && iface->confidence == 0.4,
        "interface-name absence keeps the low band (0.4)");
    const auto iface_site = site_for(store, "area", "Area", true);
    cg::test::check(
        r,
        iface_site.has_value()
            && iface_site->candidates.find("nearest_converged_filtered")
                   == std::string::npos,
        "an interface-name absence is never exempted");
    cg::test::check(
        r,
        iface_site.has_value()
            && iface_site->candidates.find("|AcmeSquare|Area|")
                   == std::string::npos,
        "the off-slot sibling implementation stays out of the low band");
}

const cg::test::Registrar reg_unrelated_absence_final_seal_gates{
    "analysis.dispatch.unrelated_absence_final_seal_gates",
    &unrelated_absence_final_seal_gates};

/**
 * @brief 截断观测硬闸：槽类型集写入截断时唯一收敛不得提档；家族
 *        全库唯一非纯实现是唯一旁路。
 *
 * @internal 截断保留排序后前 32 个类型——真实现命名排字典序最前确保
 *           保留；33 原始类型（1 真实现 + 32 异族填充）触发全局实参→
 *           形参截断点。硬闸臂：全部缺席可证异族、nearest 唯一、final
 *           封口齐备，唯独槽截断观测位为真且家族非唯一——四闸合取下
 *           仍不得提档（截断槽的“唯一”可能是观测假象）。旁路臂：同
 *           形态截断但家族全库唯一——唯一守卫不依赖槽观测完整性，提
 *           档照发。
 */
void truncation_gate_unique_bypass_gates(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum =
        index_fixture(store, "dispatch-truncation-gate-unique-bypass");
    cg::test::check(
        r,
        sum.failed == 0,
        "dispatch-truncation-gate-unique-bypass indexes cleanly");
    const std::vector<DEdge> edges = dispatch_edges(store);

    // 硬闸臂：截断观测位为真 + 家族非唯一 -> 不提档。
    const DEdge* gate = find_edge(edges, "gate", "Acme00Solo::Pass");
    cg::test::check(
        r,
        gate != nullptr && gate->confidence == 0.4,
        "a truncated slot with a non-unique family stays low (0.4)");
    const auto gate_site = site_for(store, "gate", "Pass", true);
    cg::test::check(
        r,
        gate_site.has_value()
            && gate_site->fallback_reason.find("slot_type_truncated")
                   != std::string::npos,
        "the truncation observation stays disclosed");
    cg::test::check(
        r,
        gate_site.has_value()
            && gate_site->candidates.find("nearest_converged_filtered")
                   == std::string::npos,
        "a truncated slot never reports nearest_converged_filtered");

    // 旁路臂：同样截断，但 Mark 家族全库唯一非纯 -> 提档 medium。
    const DEdge* mark = find_edge(edges, "mark", "Acme00Mark::Mark");
    cg::test::check(
        r,
        mark != nullptr && mark->confidence == 0.7,
        "a library-unique family bypasses the truncation gate (0.7)");
    const auto mark_site = site_for(store, "mark", "Mark", true);
    cg::test::check(
        r,
        mark_site.has_value() && mark_site->resolved
            && mark_site->candidates.find("nearest_converged_filtered")
                   != std::string::npos,
        "the unique-family site carries nearest_converged_filtered");
}

const cg::test::Registrar reg_truncation_gate_unique_bypass_gates{
    "analysis.dispatch.truncation_gate_unique_bypass_gates",
    &truncation_gate_unique_bypass_gates};

/**
 * @brief 静态决议补齐：模板壳根清洗（壳主模板行不再以假缺席拖垮
 *        最近覆盖封口）与宿主抽象直连（方法纯虚 × 全库唯一非纯
 *        override）。
 *
 * @internal 壳清洗臂：剥 operator-> 调用的接收者静态面 = 壳主模板行 +
 *           模板实参，壳与目标家族零交集——清洗前壳根以缺席拖垮 1.5
 *           优先的封口（final 密封根明明收敛唯一仍压档），清洗后走
 *           既有 static_final_unique 直连（family 非唯一，靠 final 类
 *           级证据）。宿主抽象臂：被调方法自带纯虚语法位 ⟹ 宿主不可
 *           实例化 ⟹ 任何动态类型的最近覆盖必非纯，全库唯一非纯成员
 *           即唯一目标（对象存在性论证，纯虚位兼作数据质量闸）。
 */
void tmpl_shell_pure_host_direct(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "dispatch-tmpl-shell-pure-host");
    cg::test::check(
        r,
        sum.failed == 0,
        "dispatch-tmpl-shell-pure-host indexes cleanly");
    const std::vector<DEdge> edges = dispatch_edges(store);

    // 壳清洗臂：final 密封根直连（既有 1.5 优先，壳根不再假缺席）。
    const DEdge* box = find_edge(edges, "drive_box", "AcmeMarkImpl::AddMark");
    cg::test::check(
        r,
        box != nullptr && box->confidence == 1.0,
        "the shell-washed sealed root resolves to 1.0");
    const auto box_site = site_for(store, "drive_box", "AddMark", true);
    cg::test::check(
        r,
        box_site.has_value() && box_site->resolved
            && box_site->candidates.find("static_final_unique")
                   != std::string::npos,
        "the shell root no longer drags the final gate down");

    // 宿主抽象臂：纯虚声明 + 全库唯一 override 直连。
    const DEdge* toll = find_edge(edges, "drive_toll", "AcmeTollLane::Toll");
    cg::test::check(
        r,
        toll != nullptr && toll->confidence == 1.0,
        "pure-virtual host with a unique override resolves to 1.0");
    const auto toll_site = site_for(store, "drive_toll", "Toll", true);
    cg::test::check(
        r,
        toll_site.has_value() && toll_site->resolved
            && toll_site->candidates.find("family_unique_override")
                   != std::string::npos
            && toll_site->candidates.find("\"confidence\":\"high\"")
                   != std::string::npos,
        "the abstract-host site carries reason=family_unique_override at high");
}

const cg::test::Registrar reg_tmpl_shell_pure_host_direct{
    "analysis.dispatch.tmpl_shell_pure_host_direct",
    &tmpl_shell_pure_host_direct};

/**
 * @brief 宿主抽象直连的闭包完备性双守卫：模板中间层缺边形态
 *        （family_closure_gap）与接收者间接形态（receiver_indirect_
 *        form）。
 *
 * @internal 真库对照实锤的复刻：接口经模板中间层继承且中间层不重声明该
 *           方法时，模板实现类的 override 边结构性缺失，闭包内"全库
 *           唯一非纯实现"是观测假象。守卫臂一（有名接口接收者）：唯
 *           一非纯是直接实现，但运行时目标集横跨被隐藏的模板实现，
 *           闭包缺边守卫必须挡下直连（披露挡因）。守卫臂二（下标元
 *           素接收者）：即使闭包完备，间接形态的接收者短期排除（结
 *           构判据断言不依赖 reason）。对照臂：无中间层的真唯一实现
 *           家族保持宿主抽象直连（守卫零误伤）。
 */
void family_closure_gap_gates(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "dispatch-family-closure-gap");
    cg::test::check(
        r,
        sum.failed == 0,
        "dispatch-family-closure-gap indexes cleanly");
    const std::vector<DEdge> edges = dispatch_edges(store);

    // 守卫臂一（闭包缺边 × 有名接收者）：无 High 直连（结构判据，
    // reason 无关——换路径迁移不再穿透），挡因如实披露。
    const auto one_site = site_for(store, "describe_one", "Describe", true);
    cg::test::check(
        r,
        one_site.has_value() && !one_site->resolved
            && one_site->fallback_reason.find("family_closure_gap")
                   != std::string::npos,
        "the closure-gap site stays disclosed with the gap reason");
    cg::test::check(
        r,
        top_inferred_confidence(edges, "describe_one") < 0.95,
        "the closure-gap site never carries a high-confidence inferred "
        "edge, whatever the reason path");

    // 守卫臂二（间接接收者）：下标元素形态同样脱离 High 直连。
    cg::test::check(
        r,
        top_inferred_confidence(edges, "describe_all") < 0.95,
        "the indirect-receiver site never carries a high-confidence "
        "inferred edge, whatever the reason path");

    // 对照臂（闭包完备的真唯一家族）：宿主抽象直连保持（守卫零误伤）。
    const DEdge* stamp = find_edge(edges, "stamp_one", "AcmeStampLeaf::Stamp");
    cg::test::check(
        r,
        stamp != nullptr && stamp->confidence == 1.0,
        "a genuinely unique closed family keeps the direct link (1.0)");
    const auto stamp_site = site_for(store, "stamp_one", "Stamp", true);
    cg::test::check(
        r,
        stamp_site.has_value() && stamp_site->resolved
            && stamp_site->candidates.find("family_unique_override")
                   != std::string::npos,
        "the closed-form control still resolves via family_unique_override");

    // 间接接收者臂的挡因披露：两条守卫挡因之一如实出现（闭包缺边
    // 与间接形态同时命中时以缺边为主因）。
    const auto all_site = site_for(store, "describe_all", "Describe", true);
    cg::test::check(
        r,
        all_site.has_value() && !all_site->resolved
            && (all_site->fallback_reason.find("family_closure_gap")
                    != std::string::npos
                || all_site->fallback_reason.find("receiver_indirect_form")
                       != std::string::npos),
        "the indirect-receiver site stays disclosed with a guard reason");
}

const cg::test::Registrar reg_family_closure_gap_gates{
    "analysis.dispatch.family_closure_gap_gates",
    &family_closure_gap_gates};

/**
 * @brief 密封静态面对 may 级动态证据的静态优先（终态语义面）。
 *
 * @internal 真库对照实锤的夹具复刻边界：真库污染路径（键取出参的族并集
 *           直投接收者槽）依赖写回/裁剪/槽流的组合形态，夹具内可造
 *           的最接近形态下污染批被写回裁剪裁光（零投递）——守卫臂
 *           因此同时覆盖两条等价终态：零投递时静态侧本来直连、投递
 *           发生时静态优先守卫压回，断言统一钉在"终态 = 静态直连正
 *           确目标 + reason=static_final_unique"；守卫对真污染路径的
 *           咬合由 DAS 重索引复验背书（真站唯一可复刻环境）。对照
 *           臂：批部分面内（含声明类型）时裁剪只留面内部分，面外类型
 *           不得因在批里排在前面而漏进槽——槽内动态证据与声明面收敛
 *           到同一目标，站点走最近收敛档，绝不被静态直连替换。
 */
void static_face_priority(R& r)
{
    db::GraphStore store{":memory:"};
    const auto     sum = index_fixture(store, "dispatch-static-face-priority");
    cg::test::check(
        r,
        sum.failed == 0,
        "dispatch-static-face-priority indexes cleanly");
    const std::vector<DEdge> edges = dispatch_edges(store);

    // 守卫臂：密封静态面 × 全批面外并集——静态直连夺回（1.0）。
    const DEdge* direct =
        find_edge(edges, "disconnect_off_face", "AcmeSessionObj::Release");
    cg::test::check(
        r,
        direct != nullptr && direct->confidence == 1.0,
        "the sealed static face outranks the off-face union band (1.0)");
    const auto off_site =
        site_for(store, "disconnect_off_face", "Release", true);
    cg::test::check(
        r,
        off_site.has_value() && off_site->resolved
            && off_site->candidates.find("static_final_unique")
                   != std::string::npos,
        "the guarded site resolves via static_final_unique");
    cg::test::check(
        r,
        off_site.has_value()
            && off_site->candidates.find("out_param_family")
                   == std::string::npos,
        "the off-face union no longer feeds the resolution");

    // 对照臂：部分面内批（含声明类型）——只留面内的声明类型，槽内动态
    // 证据与声明面收敛（最近收敛档 0.7，候选原因带 out_param_family）；
    // 面外的 AcmeAltSvc 在类型集里排在声明类型前面，也不得漏进槽。
    const DEdge* conv =
        find_edge(edges, "disconnect_mix_face", "AcmeSessionObj::Release");
    cg::test::check(
        r,
        conv != nullptr && conv->confidence == 0.7,
        "the clipped in-face part converges with the declared face (0.7)");
    const auto mix_site =
        site_for(store, "disconnect_mix_face", "Release", true);
    cg::test::check(
        r,
        mix_site.has_value()
            && mix_site->candidates.find("static_final_unique")
                   == std::string::npos
            && mix_site->candidates.find("out_param_family")
                   != std::string::npos,
        "the in-face site stays on the family channel");
    cg::test::check(
        r,
        mix_site.has_value()
            && mix_site->receiver_types.find("AcmeAltSvc") == std::string::npos
            && mix_site->receiver_types.find("AcmeSessionObj")
                   != std::string::npos,
        "the off-face member never leaks into the declared-face slot");
}

const cg::test::Registrar reg_static_face_priority{
    "analysis.dispatch.static_face_priority",
    &static_face_priority};

/**
 * @brief call_sites.qualified 的限定判据行为锚点。
 *
 * @internal 夹具 qualified-ast：普通调用的限定判定走引用名范围差
 * ∪ 被调子式 NamespaceRef 子游标——宏展开错位形态（extent 两端
 * spelling 落在宏定义与调用行、跨度超 token 卫生闸上限）不再因闸
 * 拒绝而漏报，显式普通类型模板实参（产出 TypeRef 子游标但无限定
 * 符）不误报；构造调用保持 token 判据（限定符挂在外层
 * CXXFunctionalCastExpr，内层构造表达式不可达）。每形态一个独立
 * caller，断言按 (caller, callee, is_virtual) 定位。
 */
void qualified_call_ast_criterion(R& r)
{
    db::GraphStore store{":memory:"};
    (void)index_fixture(store, "qualified-ast");
    struct Want
    {
        std::string_view caller;
        std::string_view callee;
        bool             virt;
        bool             qualified;
    };
    const Want wants[] = {
        {"a_qual_member", "vstep", true, true},
        {"b_unqual_member", "vstep", true, false},
        {"c_qual_ns", "make", false, true},
        {"d_qual_global", "vfree", false, true},
        {"e_plain", "vfree", false, false},
        {"f_arg_qual", "vstep", true, false},
        {"f_arg_qual", "make", false, true},
        {"g_macro_qual", "vstep", true, true},
        {"h_tmpl_ns_arg", "vqual_t", false, true},
        {"i_tmpl_plain_arg", "vqual_t", false, false},
        {"j_ctor_qual", "T", false, true},
        {"k_ctor_plain", "PlainS", false, false},
    };
    for (const Want& w : wants)
    {
        const auto site = site_for(store, w.caller, w.callee, w.virt);
        cg::test::check(
            r,
            site.has_value() && site->qualified == w.qualified,
            std::string{w.caller} + " -> " + std::string{w.callee}
                + " qualified expected " + (w.qualified ? "1" : "0"));
    }
}

const cg::test::Registrar reg_qualified_call_ast{
    "analysis.call_site.qualified_ast_criterion",
    &qualified_call_ast_criterion};

/**
 * @brief 本轮类型表的名次：类型键的入库顺序与字典序相反时名次照样正
 *        确；按名次截断留下的是字典序最小的那几个，交回时按编号升序；
 *        空类型串名次最小、照旧占名额。
 */
void typeorder_rank(R& r)
{
    namespace typeorder = cg::analysis::typeorder;
    typeorder::TypeOrder order;
    // 编号大小与文本字典序无关：7 是字典序最小的键（大写在前），5 是
    // 最大的键。
    order.add(5, "record|zeta");
    order.add(3, "record|mu");
    order.add(9, "record|alpha");
    order.add(7, "record|Zeta");
    order.seal();
    cg::test::check(
        r,
        order.rank_of(0) == 0 && order.rank_of(7) == 1 && order.rank_of(9) == 2
            && order.rank_of(3) == 3 && order.rank_of(5) == 4,
        "ranks follow the text order, not the id order");
    // 空类型串只占一个名额：上一条断言里最大的名次是 4，说明表里恰好五
    // 个类型（登记的四个加空类型串），不需要另设访问器去数个数。
    cg::test::check(
        r,
        order.rank_of(42) == typeorder::unranked,
        "an unknown id is unranked");
    cg::test::check(
        r,
        order.text_of(5) == "record|zeta" && order.text_of(0).empty()
            && order.id_of("record|alpha") == std::optional{cg::db::TypeId{9}}
            && !order.id_of("record|nowhere").has_value() && order.has(3)
            && !order.has(42),
        "ids and texts look each other up both ways");
    const std::vector<cg::db::TypeId> all{3, 5, 7, 9};
    cg::test::check(
        r,
        typeorder::truncate_by_rank(order, all, 2)
            == std::vector<cg::db::TypeId>({7, 9}),
        "truncation keeps the two lexicographically smallest ids ascending");
    const std::vector<cg::db::TypeId> with_empty{0, 3, 5, 9};
    cg::test::check(
        r,
        typeorder::truncate_by_rank(order, with_empty, 3)
            == std::vector<cg::db::TypeId>({0, 3, 9}),
        "the empty type takes a slot first");
    const std::vector<cg::db::TypeId> small{5, 3};
    cg::test::check(
        r,
        typeorder::truncate_by_rank(order, small, 32) == small,
        "a set within the limit comes back unchanged");
    const std::vector<cg::db::TypeId> stray{3, 5, 9, 100};
    cg::test::check(
        r,
        typeorder::truncate_by_rank(order, stray, 3)
            == std::vector<cg::db::TypeId>({3, 5, 9}),
        "an unranked id is the first to be dropped");
    cg::test::check(
        r,
        order.texts_sorted(all)
            == std::vector<std::string>(
                {"record|Zeta", "record|alpha", "record|mu", "record|zeta"}),
        "the text form is sorted by text (upper case before lower case)");
}

const cg::test::Registrar reg_typeorder_rank{
    "analysis.typeorder.rank",
    &typeorder_rank};

/**
 * @brief 按名次截断对照参考算法：随机生成两百批类型集，每批都与"按文
 *        本排序取前若干个"的参考做法比集合，必须相同。
 */
void typeorder_reference(R& r)
{
    namespace typeorder = cg::analysis::typeorder;
    constexpr std::size_t universe = 90;
    constexpr std::size_t limit = 32;
    // 键宇宙：六十个字典序各不相同的键（两位序号保证字典序与序号一
    // 致）；编号是打乱的稀疏正整数，与字典序无关。
    std::vector<std::string> keys;
    for (std::size_t i = 0; i < universe; ++i)
    {
        keys.push_back(std::format("record|k{:02d}|f.h", i));
    }
    std::vector<cg::db::TypeId> ids(universe);
    for (std::size_t i = 0; i < universe; ++i)
    {
        ids[i] = static_cast<cg::db::TypeId>(7 * i + 3);
    }
    std::mt19937_64 rng{0x5EED5EED5EED5EEDULL};
    std::ranges::shuffle(ids, rng);
    typeorder::TypeOrder order;
    for (std::size_t i = 0; i < universe; ++i)
    {
        order.add(ids[i], keys[i]);
    }
    order.seal();

    std::uniform_int_distribution<std::size_t> size_pick{0, universe + 10};
    std::uniform_int_distribution<std::size_t> pick{0, universe - 1};
    std::uniform_int_distribution<int>         with_empty{0, 3};
    std::size_t                                mismatches = 0;
    std::size_t                                over_limit = 0;
    for (int batch = 0; batch < 200; ++batch)
    {
        std::vector<cg::db::TypeId> set;
        const std::size_t           n = size_pick(rng);
        for (std::size_t i = 0; i < n; ++i)
        {
            set.push_back(ids[pick(rng)]);
        }
        if (with_empty(rng) == 0)
        {
            set.push_back(cg::db::empty_type_id);
        }
        std::ranges::sort(set);
        set.erase(std::unique(set.begin(), set.end()), set.end());
        // 参考做法：取文本，按文本排序，留前 limit 个，再换成编号集合。
        std::vector<std::string> texts;
        for (const cg::db::TypeId id : set)
        {
            texts.push_back(std::string{order.text_of(id)});
        }
        std::ranges::sort(texts);
        texts.resize(std::min(texts.size(), limit));
        const std::vector<cg::db::TypeId> kept =
            typeorder::truncate_by_rank(order, set, limit);
        std::vector<std::string> kept_texts;
        for (const cg::db::TypeId id : kept)
        {
            kept_texts.push_back(std::string{order.text_of(id)});
        }
        const bool sorted = std::ranges::is_sorted(kept);
        std::ranges::sort(kept_texts);
        if (kept_texts != texts || !sorted || kept.size() != texts.size())
        {
            ++mismatches;
        }
        if (set.size() > limit)
        {
            ++over_limit;
        }
        // 文本形态：升序编号的文本排好后就是字典序。
        const std::vector<std::string> form = order.texts_sorted(set);
        std::vector<std::string>       want;
        for (const cg::db::TypeId id : set)
        {
            want.push_back(std::string{order.text_of(id)});
        }
        std::ranges::sort(want);
        if (form != want)
        {
            ++mismatches;
        }
    }
    cg::test::check(
        r,
        mismatches == 0,
        std::format(
            "truncation matches the text-sorted reference ({} mismatches)",
            mismatches));
    cg::test::check(
        r,
        over_limit > 50,
        std::format(
            "the random batches exercise truncation ({} over the limit)",
            over_limit));
}

const cg::test::Registrar reg_typeorder_reference{
    "analysis.typeorder.reference",
    &typeorder_reference};

// 已授拼写前缀的折叠比较：ASCII 字母折叠、分隔符边界、非 ASCII 字节原值。
void anchored_spelling_fold(R& r)
{
    const cg::analysis::CollectOptions opt{
        .roots = {},
        .spellings = {"c:/src", "E:/Proj"},
        .generated_root = {}};
    cg::test::check(
        r,
        cg::analysis::collect_detail::anchored_at_spelling("C:/SRC/x.cpp", opt)
            == "c:/src/x.cpp",
        "ASCII-folded prefix hit rewrites to the taught spelling");
    cg::test::check(
        r,
        cg::analysis::collect_detail::anchored_at_spelling("C:/SRCX/A.CPP", opt)
            == "C:/SRCX/A.CPP",
        "prefix ending mid-segment is not a hit");
    cg::test::check(
        r,
        cg::analysis::collect_detail::anchored_at_spelling("c:/sr", opt)
            == "c:/sr",
        "path shorter than every taught spelling is untouched");
    cg::test::check(
        r,
        cg::analysis::collect_detail::anchored_at_spelling("e:/proj/a.h", opt)
            == "E:/Proj/a.h",
        "second taught spelling hit via fold");
    const cg::analysis::CollectOptions umlaut{
        .roots = {},
        .spellings = {"c:/\xC4/src"},
        .generated_root = {}};
    cg::test::check(
        r,
        cg::analysis::collect_detail::anchored_at_spelling(
            "c:/\xC4/SRC/x.cpp",
            umlaut)
            == "c:/\xC4/src/x.cpp",
        "non-ASCII byte equal as-is counts as a hit");
    cg::test::check(
        r,
        cg::analysis::collect_detail::anchored_at_spelling(
            "c:/\xE4/SRC/x.cpp",
            umlaut)
            == "c:/\xE4/SRC/x.cpp",
        "non-ASCII bytes are compared as-is, not case-folded");
}

const cg::test::Registrar reg_spelling_fold{
    "analysis.anchored_spelling_fold",
    &anchored_spelling_fold};
