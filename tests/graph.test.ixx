export module cg.test.graph;

// 图构建器与遍历测试：把 sample1 迷你工程经真实 Indexer
// 索引进临时数据库，断言解析后的边
// （重写链、跨文件 tier-1 调用、重载可分性、
// 声明/定义合并），经直接 SQL 探针断言零重复行，
// id 稳定的按文件增量替换，以及遍历
// 算法（BFS 最短深度、环终止、影响面风险阶梯、
// trace 跳数链与不可达报告）。

import std;
import cg.util;
import cg.util.cstd;
import cg.clang;
import cg.extract;
import cg.db;
import cg.graph;
import cg.graph.headcache;
import cg.test.harness;

namespace
{

    using R = cg::test::Result;
    namespace db = cg::db;
    namespace fs = std::filesystem;

    constexpr std::string_view fixture_dir = CCG_SAMPLE1_DIR;
    constexpr std::string_view alias_fixture_dir = CCG_ALIAS_DIR;

    [[nodiscard]]
    auto root() -> std::string
    {
        return cg::util::norm_path(fixture_dir);
    }

    [[nodiscard]]
    auto load_commands() -> std::vector<cg::clang::CompileCommand>
    {
        return cg::clang::load(
            std::string{fixture_dir} + "/compile_commands.json",
            {});
    }

    /// 邻居结果中某符号的最短深度（不在结果内给 0）。
    [[nodiscard]]
    auto depth_in(const cg::graph::NeighborsResult& res, cg::db::SymId id)
        -> int
    {
        for (const auto& e : res.entries)
        {
            if (e.id == id)
            {
                return e.depth;
            }
        }
        return 0;
    }

    [[nodiscard]]
    auto make_indexer(cg::db::GraphStore& store, bool force)
        -> cg::graph::Indexer
    {
        cg::graph::IndexOptions opt;
        opt.roots = {root()};
        opt.force = force;
        opt.progress = false;
        opt.compile_db_path =
            std::string{fixture_dir} + "/compile_commands.json";
        return cg::graph::Indexer{store, std::move(opt)};
    }

    [[nodiscard]]
    auto read_text(const fs::path& p) -> std::string
    {
        std::ifstream      in{p, std::ios::binary};
        std::ostringstream buf;
        buf << in.rdbuf();
        return buf.str();
    }

    void write_text(const fs::path& p, const std::string& text)
    {
        std::ofstream out{p, std::ios::binary | std::ios::trunc};
        out << text;
    }

    void copy_tree(const fs::path& src, const fs::path& dst)
    {
        std::error_code ec;
        (void)fs::remove_all(dst, ec);
        // fs::copy 的 recursive 只建 dst 自身，不建缺失的父目录——
        // 父目录缺席时整棵拷贝静默失败（ec 被吞），后续 compile
        // database 载入才会以"打不开文件"炸出。先补父目录。
        (void)fs::create_directories(dst.parent_path(), ec);
        fs::copy(src, dst, fs::copy_options::recursive, ec);
    }

    /**
     * @brief JSON 字符串字面量引用（反斜杠与双引号转义后加引号）。
     *
     * @internal 手拼 compile_commands.json 的端到端用例统一走这里——
     * 转义漏一处就生成坏库文本，不在各用例里保留逐字拷贝。
     */
    [[nodiscard]]
    auto q(std::string_view s) -> std::string
    {
        std::string out = "\"";
        for (const char c : s)
        {
            if (c == '\\' || c == '"')
            {
                out.push_back('\\');
            }
            out.push_back(c);
        }
        return out + "\"";
    }

    // 按限定名查唯一符号（找不到时以 0 + 报错信息大声失败）。
    [[nodiscard]]
    auto find_one(
        cg::db::GraphStore& store,
        std::string_view    q,
        R&                  r,
        std::string_view    what) -> cg::db::SymId
    {
        // 精确解析走短路档（与生产 resolve_unique_target 同口径）：合并档
        // 会把子串层命中并入（如 kMaxCircles 顶爆 "Circle"）。
        const db::FindResult fr = db::find_symbols(
            store,
            q,
            db::SymbolFilter{},
            /*merge_lower_tiers=*/false);
        if (fr.matches.size() == 1)
        {
            return fr.matches.front().id;
        }
        cg::test::check(
            r,
            false,
            std::format("expected exactly one match for {} ({})", what, q));
        return 0;
    }

    [[nodiscard]]
    auto name_of(cg::db::GraphStore& store, cg::db::SymId id) -> std::string
    {
        const auto row = db::get_symbol(store, id);
        return row ? row->qualified_name : std::string{"?"};
    }

    // ---------------------------------------------------------------------------

    void tier1_scan_imports_of_degraded_tus(R& r)
    {
        // 命令合成已知晓失败的 TU
        // （自构建降级）从不解析——索引器逐字报告
        // 预定类，且仍从 tier-1 扫描的 requires 落下
        // 该 TU 手写的 import（行号 0）。
        db::GraphStore                         store{":memory:"};
        std::vector<cg::clang::CompileCommand> commands = load_commands();
        cg::test::check(r, !commands.empty(), "sample commands load");
        cg::clang::CompileCommand& degraded = commands.front();
        degraded.preordained_failure =
            "std-bmi-build-failed: probe - TUs importing std degrade to tier-1";
        degraded.scan_imports = {"fake.module", "fake.module:part"};
        cg::graph::Indexer indexer = make_indexer(store, /*force=*/false);
        const cg::graph::IndexSummary sum = indexer.run(commands);
        cg::test::check(r, sum.failed == 1, "the degraded TU counts as failed");
        bool class_counted = false;
        for (const auto& [name, count] : sum.failure_classes)
        {
            if (name == "std-bmi-build-failed" && count == 1)
            {
                class_counted = true;
            }
        }
        cg::test::check(
            r,
            class_counted,
            "the named class is aggregated in the summary");
        const std::string path = cg::util::norm_path(degraded.file);
        std::map<db::FileId, std::string> path_of;
        for (const db::FileRow& fr : db::all_files(store))
        {
            path_of.emplace(fr.id, fr.path);
        }
        std::size_t scan_rows = 0;
        for (const db::ImportLink& link : db::all_imports(store))
        {
            if (path_of[link.file] == path
                && (link.module_name == "fake.module"
                    || link.module_name == "fake.module:part")
                && link.line == 0)
            {
                ++scan_rows;
            }
        }
        cg::test::check(
            r,
            scan_rows == 2,
            "both scan requires land as imports rows at line 0");
    }

    // 两类引擎故障失败类（访问阶段深度防御
    // 网的具名类）走同一预定通道：失败 TU
    // 计数、按类聚合，以及部分失败契约——
    // 出错的 TU 只赔自己；健康文件的行在本次运行中幸存，
    // 出错 TU 手写的 import 仍从 tier-1 扫描落下。
    void engine_fault_classes(R& r)
    {
        db::GraphStore                         store{":memory:"};
        std::vector<cg::clang::CompileCommand> commands = load_commands();
        cg::test::check(r, commands.size() == 3, "sample commands load");
        if (commands.size() < 3)
        {
            return;
        }
        // 在 canvas.cpp 与 main.cpp 上注入两类失败；circle.cpp
        // （健康 TU）持有 shape::Circle::area——它的幸存就是
        // 部分失败保留检查。
        std::size_t injected = 0;
        for (cg::clang::CompileCommand& c : commands)
        {
            if (c.file.ends_with("canvas.cpp"))
            {
                c.preordained_failure =
                    "engine-visit-crash: the parse engine faulted while "
                    "walking the AST (probe) - the TU is skipped and the "
                    "index run continues";
                c.scan_imports = {"probe.visit"};
                ++injected;
            }
            else if (c.file.ends_with("main.cpp"))
            {
                c.preordained_failure =
                    "engine-no-tu: the parse engine reported a completed "
                    "parse but produced no translation unit (probe)";
                c.scan_imports = {"probe.no_tu"};
                ++injected;
            }
        }
        cg::test::check(r, injected == 2, "both fault classes injected");
        if (injected != 2)
        {
            return;
        }
        cg::graph::Indexer indexer = make_indexer(store, /*force=*/false);
        const cg::graph::IndexSummary sum = indexer.run(commands);
        cg::test::check(r, sum.failed == 2, "both faulted TUs count as failed");
        bool visit_counted = false;
        bool no_tu_counted = false;
        for (const auto& [name, count] : sum.failure_classes)
        {
            if (name == "engine-visit-crash" && count == 1)
            {
                visit_counted = true;
            }
            if (name == "engine-no-tu" && count == 1)
            {
                no_tu_counted = true;
            }
        }
        cg::test::check(
            r,
            visit_counted && no_tu_counted,
            "each engine-fault class aggregates separately");
        // 部分失败保留：健康 TU 的行在运行中幸存。
        cg::test::check(
            r,
            find_one(store, "shape::Circle::area", r, "Circle::area") != 0,
            "the healthy TU's symbols are retained");
        cg::test::check(
            r,
            sum.symbols > 10,
            "the run still indexes real content");
        // tier-1 打捞：每个出错 TU 的扫描 requires 都落在行 0。
        std::size_t scan_rows = 0;
        for (const db::ImportLink& link : db::all_imports(store))
        {
            if ((link.module_name == "probe.visit"
                 || link.module_name == "probe.no_tu")
                && link.line == 0)
            {
                ++scan_rows;
            }
        }
        cg::test::check(
            r,
            scan_rows == 2,
            "both faulted TUs' scan requires land at line 0");
    }

    void index_and_resolve(R& r)
    {
        db::GraphStore     store{":memory:"};
        cg::graph::Indexer indexer = make_indexer(store, /*force=*/false);
        const cg::graph::IndexSummary sum = indexer.run(load_commands());
        cg::test::check(r, sum.tus == 3, "three TUs indexed");
        cg::test::check(
            r,
            sum.fresh == 3 && sum.stale == 0 && sum.skipped == 0,
            "first run counts everything fresh");
        cg::test::check(r, sum.failed == 0, "no failed TUs");
        // 没有解析不到的项目边：circle.hpp 里的 typedef Shape ShapeHandle
        // 的目标按声明取身份——底层类型所指的声明是 shape::Shape 的定义，
        // 直接带精确键连上，不再走按名解析。
        cg::test::check(r, sum.unresolved == 0, "no unresolved project edge");
        cg::test::check(r, sum.symbols > 30, "symbol count sane");
        cg::test::check(
            r,
            sum.edges_by_type[static_cast<int>(db::EdgeType::Calls)] >= 10,
            "call edges recorded");
        cg::test::check(
            r,
            sum.edges_by_type[static_cast<int>(db::EdgeType::Extends)] == 1,
            "exactly one extends edge (Circle -> Shape)");
        cg::test::check(
            r,
            sum.edges_by_type[static_cast<int>(db::EdgeType::Overrides)] == 3,
            "three overrides edges (area, describe, ~Circle)");
        cg::test::check(
            r,
            sum.edges_by_type[static_cast<int>(db::EdgeType::Specializes)] == 1,
            "one specializes edge (Box<T*> -> Box)");
        // 类型别名边一条：三个 TU 都包含 circle.hpp、都发射 ShapeHandle ->
        // Shape，同一条站点行由唯一约束折叠成一行（与 extends 边同理）。
        cg::test::check(
            r,
            sum.edges_by_type[static_cast<int>(db::EdgeType::TypeAlias)] == 1,
            "one type_alias edge (ShapeHandle -> Shape)");
        cg::test::check(r, sum.includes == 7, "seven include rows recorded");
        const db::Stats st = db::stats(store);
        cg::test::check(
            r,
            st.includes_angled == 1,
            "exactly one angled include (<vector>)");

        // 零重复行，在 SQL 里检查（SCHEMA 的 UNIQUE 约束）。
        cg::test::check(
            r,
            db::duplicate_symbol_keys(store) == 0,
            "no duplicate symbol unique_keys");
        cg::test::check(
            r,
            db::duplicate_edge_sites(store) == 0,
            "no duplicate edge sites");
        cg::test::check(
            r,
            db::duplicate_includes(store) == 0,
            "no duplicate include rows");

        // Overrides 解析：Circle::area -> Shape::area，置信度 1.0。
        const cg::db::SymId circle_area =
            find_one(store, "shape::Circle::area", r, "Circle::area");
        const cg::db::SymId shape_area =
            find_one(store, "shape::Shape::area", r, "Shape::area");
        if (circle_area && shape_area)
        {
            const auto overs =
                db::edges_of(store, circle_area, true, db::EdgeType::Overrides);
            cg::test::check(
                r,
                overs.size() == 1,
                "one overrides edge from Circle::area");
            if (overs.size() == 1)
            {
                cg::test::check(
                    r,
                    overs[0].dst == shape_area,
                    "overrides resolves to Shape::area");
                cg::test::check(
                    r,
                    overs[0].confidence == 1.0,
                    "overrides edge at tier-1 confidence");
            }
        }

        // 跨文件 tier-1：Canvas::total_area -> Circle::area。
        const cg::db::SymId total_area =
            find_one(store, "render::Canvas::total_area", r, "total_area");
        if (total_area && circle_area)
        {
            const auto calls =
                db::edges_of(store, total_area, true, db::EdgeType::Calls);
            bool hit = false;
            for (const db::EdgeRow& e : calls)
            {
                if (e.dst == circle_area)
                {
                    hit = true;
                    cg::test::check(
                        r,
                        e.confidence == 1.0,
                        "cross-file call resolved at tier 1");
                }
            }
            cg::test::check(
                r,
                hit,
                "Canvas::total_area -> Circle::area stored");
        }

        // 重载对经 tier-1 解析仍可区分。
        const db::FindResult scales =
            db::find_symbols(store, "scale", db::SymbolFilter{});
        cg::test::check(
            r,
            scales.tier == 1 && scales.matches.size() == 2,
            "both scale overloads found");
        if (scales.matches.size() == 2)
        {
            cg::test::check(
                r,
                scales.matches[0].sig_hash != scales.matches[1].sig_hash,
                "overloads distinguished by sig_hash");
            // int 重载在 main 里以 int 字面量被调用。
            const cg::db::SymId main_id = find_one(store, "main", r, "main");
            bool                int_call = false, double_call = false;
            for (const db::EdgeRow& e :
                 db::edges_of(store, main_id, true, db::EdgeType::Calls))
            {
                for (const db::SymbolRow& m : scales.matches)
                {
                    if (e.dst == m.id && m.param_types
                        && m.param_types->find("int") != std::string::npos)
                    {
                        int_call = true;
                    }
                    else if (
                        e.dst == m.id && m.param_types
                        && m.param_types->find("double") != std::string::npos)
                    {
                        double_call = true;
                    }
                }
            }
            cg::test::check(
                r,
                int_call && double_call,
                "main calls both overloads, each to its own node");
        }

        // 声明/定义合并：每个类外符号恰好一个节点。
        cg::test::check(
            r,
            find_one(store, "shape::Circle::describe", r, "Circle::describe")
                    != 0
                && find_one(store, "shape::pi", r, "pi") != 0,
            "out-of-line definitions merged with declarations");

        // 模板策略：只留主模板符号，get 只有一个节点。
        const db::FindResult gets =
            db::find_symbols(store, "get", db::SymbolFilter{});
        cg::test::check(
            r,
            gets.matches.size() == 2,
            "two get() nodes (Box and Box<T*> patterns)");
        bool unwrap_call_from_get = false;
        if (const cg::db::SymId unwrap =
                find_one(store, "shape::unwrap", r, "unwrap"))
        {
            for (const db::EdgeRow& e :
                 db::edges_of(store, unwrap, false, db::EdgeType::Calls))
            {
                if (name_of(store, e.src).find("Box") != std::string::npos)
                {
                    unwrap_call_from_get = true;
                }
            }
        }
        cg::test::check(
            r,
            unwrap_call_from_get,
            "Box::get -> unwrap recorded against primary template");

        // extends 边携带访问属性（public = 0 位）。
        if (const cg::db::SymId circle =
                find_one(store, "shape::Circle", r, "Circle"))
        {
            const auto bases = db::bases(store, circle);
            cg::test::check(
                r,
                bases.size() == 1 && bases[0].attrs == 0,
                "extends edge present, public access");
        }
    }

    void incremental_replacement(R& r)
    {
        db::GraphStore store{":memory:"};
        const auto     cmds = load_commands();

        const cg::graph::IndexSummary first =
            make_indexer(store, false).run(cmds);
        const cg::db::SymId area =
            find_one(store, "shape::Circle::area", r, "Circle::area");
        const auto st1 = db::stats(store);

        // 第二次运行：全部跳过，无任何变化。
        const cg::graph::IndexSummary second =
            make_indexer(store, false).run(cmds);
        cg::test::check(
            r,
            second.skipped == 3 && second.fresh == 0 && second.stale == 0,
            "second run skips all fresh files");
        cg::test::check(
            r,
            second.symbols == first.symbols && second.edges == first.edges
                && second.includes == first.includes,
            "counts stable across skip run");
        cg::test::check(
            r,
            find_one(store, "shape::Circle::area", r, "area") == area,
            "sym ids stable across skip run");

        // 强制重解析：stale 路径，按文件清除 + 重 upsert，id 稳定。
        const cg::graph::IndexSummary third =
            make_indexer(store, true).run(cmds);
        cg::test::check(
            r,
            third.stale == 3 && third.skipped == 0,
            "forced run re-parses everything");
        cg::test::check(
            r,
            third.unresolved == 0,
            "forced run resolves the typedef edge by declaration as before");
        const auto st3 = db::stats(store);
        cg::test::check(
            r,
            st3.symbols == st1.symbols && st3.edges == st1.edges
                && st3.includes == st1.includes,
            "per-file purge + re-index keeps counts stable");
        cg::test::check(
            r,
            find_one(store, "shape::Circle::area", r, "area") == area,
            "sym ids stable across forced re-index");
        cg::test::check(
            r,
            db::duplicate_symbol_keys(store) == 0
                && db::duplicate_edge_sites(store) == 0
                && db::duplicate_includes(store) == 0,
            "no duplicates after re-index");

        // 出现次数折叠：extends 点（在 circle.hpp）被三个 TU
        // 都观察到，重跑后其计数器 >= 3。
        if (const cg::db::SymId circle =
                find_one(store, "shape::Circle", r, "Circle"))
        {
            const auto bases = db::bases(store, circle);
            cg::test::check(
                r,
                bases.size() == 1 && bases[0].occurrences >= 3,
                "site occurrences counter folds re-observations");
        }
    }

    void traverse_walks(R& r)
    {
        db::GraphStore store{":memory:"};
        make_indexer(store, false).run(load_commands());

        const cg::db::SymId area =
            find_one(store, "shape::Circle::area", r, "Circle::area");
        const cg::db::SymId main_id = find_one(store, "main", r, "main");
        const cg::db::SymId pi = find_one(store, "shape::pi", r, "pi");
        if (!area || !main_id || !pi)
        {
            return;
        }

        // 深度 5 的 callers 完整展开链（main 在深度 4；
        // 深度 4 的节点本身必须被展开，以证明后面
        // 再无节点，因此 truncated 只在最后一个节点再深一层才为假）。
        const cg::graph::NeighborsResult deep =
            cg::graph::callers(store, area, 5);
        cg::test::check(r, deep.entries.size() == 4, "four transitive callers");
        cg::test::check(r, !deep.truncated, "depth 5 covers the whole chain");
        cg::test::check(
            r,
            depth_in(
                deep,
                find_one(store, "render::Canvas::total_area", r, "total_area"))
                    == 1
                && depth_in(
                       deep,
                       find_one(store, "app::area_all", r, "area_all"))
                       == 2
                && depth_in(
                       deep,
                       find_one(store, "app::render_all", r, "render_all"))
                       == 3
                && depth_in(deep, main_id) == 4,
            "shortest-depth annotation per caller");

        // 深度 2 在还有节点未展开时停下：truncated。
        const cg::graph::NeighborsResult capped =
            cg::graph::callers(store, area, 2);
        cg::test::check(
            r,
            capped.entries.size() == 2 && capped.truncated,
            "depth cap truncates and reports it");

        // 在种下的二元环上验证环终止。
        {
            const cg::db::FileId f =
                store.upsert_file("e:/synthetic/cycle.cpp");
            const cg::db::SymId fn_a = store.upsert_symbol(
                {.unique_key = "function||cycle_a|e:/synthetic/cycle.cpp",
                 .kind = db::SymbolKind::Function,
                 .name = "cycle_a",
                 .ns = "",
                 .sig_hash = std::nullopt,
                 .file_id = f,
                 .line = 1,
                 .col = 1});
            const cg::db::SymId fn_b = store.upsert_symbol(
                {.unique_key = "function||cycle_b|e:/synthetic/cycle.cpp",
                 .kind = db::SymbolKind::Function,
                 .name = "cycle_b",
                 .ns = "",
                 .sig_hash = std::nullopt,
                 .file_id = f,
                 .line = 2,
                 .col = 1});
            store.upsert_edge(
                {.src = fn_a,
                 .dst = fn_b,
                 .type = db::EdgeType::Calls,
                 .site_file = f,
                 .site_line = 5});
            store.upsert_edge(
                {.src = fn_b,
                 .dst = fn_a,
                 .type = db::EdgeType::Calls,
                 .site_file = f,
                 .site_line = 9});
            const cg::graph::NeighborsResult cyc =
                cg::graph::callers(store, fn_a, 10);
            cg::test::check(
                r,
                cyc.entries.size() == 1 && cyc.entries[0].id == fn_b,
                "cycle walk terminates, no self revisits");
        }

        // 影响面阶梯。
        const cg::graph::ImpactResult imp =
            cg::graph::impact(store, area, cg::graph::Direction::Up, 3);
        cg::test::check(
            r,
            imp.direct == 1 && imp.impacted == 3,
            "impact counts direct and transitive (depth 3)");
        cg::test::check(
            r,
            imp.risk == cg::graph::Risk::Low,
            "1 direct / 4 impacted lands at LOW");
        const cg::db::SymId unused =
            find_one(store, "shape::unused_helper", r, "unused_helper");
        if (unused)
        {
            const cg::graph::ImpactResult unknown =
                cg::graph::impact(store, unused, cg::graph::Direction::Up, 3);
            cg::test::check(
                r,
                unknown.risk == cg::graph::Risk::Unknown,
                "uncalled function reports UNKNOWN risk");
        }

        // trace：main -> pi 是 5 跳链；反方向不可达。
        const cg::graph::TraceResult path =
            cg::graph::trace(store, main_id, pi);
        cg::test::check(r, path.found, "trace finds main -> pi");
        if (path.found)
        {
            cg::test::check(
                r,
                path.chain.size() == 6,
                "trace chain has 6 nodes (5 hops)");
            cg::test::check(
                r,
                path.chain.front() == main_id && path.chain.back() == pi,
                "trace endpoints correct");
            bool ordered = true;
            for (std::size_t i = 0; i + 1 < path.chain.size(); ++i)
            {
                bool step = false;
                for (const db::EdgeRow& e : db::edges_of(
                         store,
                         path.chain[i],
                         true,
                         db::EdgeType::Calls))
                {
                    if (e.dst == path.chain[i + 1])
                    {
                        step = true;
                    }
                }
                ordered = ordered && step;
            }
            cg::test::check(r, ordered, "every trace hop is a real calls edge");
        }
        const cg::graph::TraceResult none =
            cg::graph::trace(store, pi, main_id);
        cg::test::check(
            r,
            !none.found,
            "reverse trace reports unreachable cleanly");

        // 上下文桶装配。
        const cg::graph::ContextView ctx = cg::graph::context(store, area);
        cg::test::check(r, ctx.symbol.id == area, "context anchors the symbol");
        bool in_call = false, out_override = false, out_pi = false;
        for (const auto& e : ctx.incoming)
        {
            if (e.other.qualified_name == "render::Canvas::total_area"
                && (e.edge.type == db::EdgeType::Calls
                    || e.edge.type == db::EdgeType::VirtualDispatch))
            {
                // total_area 的 c.area() 点静态解析
                // （static_unique_override，1.0）：读侧在该点把普通
                // calls 边替换成 virtual_dispatch 证据边，
                // 所以入桶的边两种形态皆可。
                in_call = true;
            }
        }
        for (const auto& e : ctx.outgoing)
        {
            if (e.edge.type == db::EdgeType::Overrides
                && e.other.qualified_name == "shape::Shape::area")
            {
                out_override = true;
            }
            if (e.edge.type == db::EdgeType::Calls
                && e.other.qualified_name == "shape::pi")
            {
                out_pi = true;
            }
        }
        cg::test::check(
            r,
            in_call && out_override && out_pi,
            "context buckets incoming calls + outgoing overrides/pi");
    }

    void file_db_persistence(R& r)
    {
        namespace fs = std::filesystem;
        const auto        path = fs::path{"ccg-graph-sample1.db"};
        const std::string p{path.string()};
        std::error_code   ec;
        fs::remove(path, ec);

        cg::graph::IndexSummary sum;
        {
            db::GraphStore          store{p};
            cg::graph::IndexOptions opt;
            opt.roots = {root()};
            opt.progress = false;
            opt.db_path = p;
            sum =
                cg::graph::Indexer{store, std::move(opt)}.run(load_commands());
        }
        cg::test::check(
            r,
            sum.db_size_bytes > 0,
            "db size reported for file dbs");
        {
            db::GraphStore store{p};
            const auto     st = db::stats(store);
            cg::test::check(
                r,
                st.symbols == sum.symbols && st.edges == sum.edges,
                "persisted db matches the index summary");
            // 跨重开的增量：全部跳过。
            cg::graph::IndexOptions opt;
            opt.roots = {root()};
            opt.progress = false;
            const cg::graph::IndexSummary again =
                cg::graph::Indexer{store, std::move(opt)}.run(load_commands());
            cg::test::check(r, again.skipped == 3, "reopen + rerun skips all");
        }

        fs::remove(path, ec);
        fs::remove(path.string() + "-wal", ec);
        fs::remove(path.string() + "-shm", ec);
    }

    // 排空追轮的汇总并进本次运行的总汇总。字段分三类：库统计取追轮的值
    // （收尾行对得上库里的现状，延迟批撤掉的派发边与滞后文件数都在
    // 内）；终态量（failed、failure_classes）取追轮的值——历史失败的条
    // 目两轮各记一次失败，累加会翻倍；工作量按轮累加。skipped 取追轮的
    // 跳过数减去调用方数出的"更早轮次解析过、这一轮跳过"的首条目数；
    // 覆盖集并成整次运行的。
    void summary_merge_round(R& r)
    {
        // 主轮：全量库原地重跑（数字取自存量观察的现场，3 秒），只重解析
        // 了索引开始前改过的 canvas.cpp，另有一条历史失败的条目按失败跳
        // 过（引擎把盘缺与历史失败跳过的条目也放进覆盖集）。
        cg::graph::IndexSummary total;
        total.tus = 687;
        total.stale = 1;
        total.skipped = 685;
        total.failed = 1;
        total.failure_classes = {{"parse-failed", 1}};
        total.symbols = 76673;
        total.edges = 291657;
        total.edges_by_type[static_cast<int>(db::EdgeType::VirtualDispatch)] =
            22783;
        total.dispatch_edges = 22783;
        total.dispatch_fallback_sites = 3;
        total.analysis_rounds = 1;
        total.elapsed_seconds = 3;
        total.pch_unusable = 2;
        total.pch_fallbacks = 3;
        total.pch_fallback_ok = 2;
        total.pch_fallback_failed = 1;
        total.external_dropped = 2;
        total.roots = {"e:/corpus"};
        total.mode = "incremental";
        total.covered_files = {"e:/corpus/bad.cpp", "e:/corpus/canvas.cpp"};
        // 追轮（延迟批）：重解析 558 条、提交后库里的派发边只剩 887、滞后
        // 946 个文件、212 秒；那条历史失败仍按失败跳过。派发边数由调用
        // 方按库统计补齐（延迟批的引擎汇总把它留在 0，见索引尾部的追轮
        // 循环）；回退站点数延迟批同样不跑，留在 0。主轮覆盖过的两个主
        // 文件追轮都又碰到了，调用方数出 0。
        cg::graph::IndexSummary round;
        round.tus = 687;
        round.stale = 558;
        round.skipped = 128;
        round.failed = 1;
        round.failure_classes = {{"parse-failed", 1}};
        round.symbols = 76673;
        round.edges = 268897;
        round.edges_by_type[static_cast<int>(db::EdgeType::VirtualDispatch)] =
            887;
        round.dispatch_edges = 887;
        round.dispatch_fallback_sites = 0;
        round.dispatch_stale_files = 946;
        round.unresolved = 33215;
        round.external_dropped = 977;
        round.analysis_rounds = 0;
        round.elapsed_seconds = 212;
        round.pch_fallbacks = 2;
        round.pch_fallback_ok = 2;
        round.pch_fallback_failed = 0;
        round.pch_notes = {"b.cpp: no usable pch"};
        round.covered_files = {
            "e:/corpus/a.cpp",
            "e:/corpus/bad.cpp",
            "e:/corpus/canvas.cpp"};
        total.merge_round(round, 0);
        cg::test::check(
            r,
            total.stale == 559 && total.skipped == 128 && total.failed == 1
                && total.fresh == 0,
            "drain round's entry counts reach the summary");
        cg::test::check(
            r,
            total.failed == 1 && total.failure_classes.size() == 1
                && total.failure_classes[0].first == "parse-failed"
                && total.failure_classes[0].second == 1,
            "failed entries are an end state taken from the drain round, "
            "not summed across rounds");
        cg::test::check(
            r,
            total.edges == 268897
                && total.edges_by_type[static_cast<int>(
                       db::EdgeType::VirtualDispatch)]
                       == 887,
            "library snapshot fields take the drain round's values");
        cg::test::check(
            r,
            total.dispatch_stale_files == 946 && total.dispatch_edges == 887
                && total.dispatch_fallback_sites == 3,
            "deferred dispatch disclosure comes from the drain round; "
            "fallback sites stay the last full resolution's");
        cg::test::check(
            r,
            total.elapsed_seconds == 215 && total.unresolved == 33215
                && total.external_dropped == 979 && total.analysis_rounds == 1,
            "work counters add across rounds");
        cg::test::check(
            r,
            total.pch_unusable == 2 && total.pch_notes.size() == 1
                && total.pch_notes[0] == "b.cpp: no usable pch"
                && total.pch_fallbacks == 5 && total.pch_fallback_ok == 4
                && total.pch_fallback_failed == 1,
            "pch_unusable keeps the larger value, notes append, and text "
            "fallbacks stay the sum of their two outcomes across rounds");
        cg::test::check(
            r,
            total.tus == 687 && total.mode == "incremental"
                && total.roots.size() == 1,
            "identity fields stay the main round's");
        cg::test::check(
            r,
            total.covered_files.size() == 3
                && total.covered_files[0] == "e:/corpus/a.cpp"
                && total.covered_files[1] == "e:/corpus/bad.cpp"
                && total.covered_files[2] == "e:/corpus/canvas.cpp",
            "covered files accumulate across rounds, sorted");

        // 第二个追轮：再解析一次 canvas.cpp，跳过 a.cpp（第一个追轮解析
        // 过、这一次没碰——调用方数出 1）与 main.cpp（从没解析过），那条
        // 历史失败换了一个失败类。
        cg::graph::IndexSummary again;
        again.tus = 687;
        again.stale = 1;
        again.skipped = 2;
        again.failed = 1;
        again.failure_classes = {{"b-class", 1}};
        again.elapsed_seconds = 1;
        again.covered_files = {
            "e:/corpus/b.hpp",
            "e:/corpus/bad.cpp",
            "e:/corpus/canvas.cpp"};
        total.merge_round(again, 1);
        cg::test::check(
            r,
            total.stale == 560 && total.skipped == 1 && total.failed == 1
                && total.failure_classes.size() == 1
                && total.failure_classes[0].first == "b-class",
            "skipped drops only the entries parsed in earlier rounds; "
            "failure classes follow the last round");
        cg::test::check(
            r,
            total.covered_files.size() == 4
                && total.covered_files[1] == "e:/corpus/b.hpp"
                && total.covered_files[3] == "e:/corpus/canvas.cpp",
            "covered files union dedups and stays sorted");
    }

    // 环境变量门控的库转储（调试辅助：CCG_DUMP=1）。
    void dump_db()
    {
        db::GraphStore store{":memory:"};
        make_indexer(store, false).run(load_commands());
        const auto st = db::stats(store);
        std::println(
            "STATS symbols={} edges={} calls={} extends={} overrides={} "
            "alias={} spec={} includes={} angled={}",
            st.symbols,
            st.edges,
            st.edges_by_type[0],
            st.edges_by_type[1],
            st.edges_by_type[2],
            st.edges_by_type[3],
            st.edges_by_type[5],
            st.includes,
            st.includes_angled);
        for (const cg::db::IndexRow& row : db::all_symbol_index_rows(store))
        {
            std::println(
                "SYM id={} kind={} name=[{}] ns=[{}] parent=[{}] sig={}",
                row.id,
                static_cast<int>(row.kind),
                row.name,
                row.ns,
                row.parent,
                row.sig_hash.has_value() ? std::to_string(*row.sig_hash)
                                         : std::string("-"));
        }
        // 全部边：迭代符号及其出边。
        for (const cg::db::IndexRow& row : db::all_symbol_index_rows(store))
        {
            for (int t = 0; t < db::edge_type_count; ++t)
            {
                for (const db::EdgeRow& e :
                     db::edges_of(store, row.id, true, db::edge_type_of(t)))
                {
                    std::println(
                        "EDGE {} -> {} type={} conf={} occ={} site_line={}",
                        name_of(store, e.src),
                        name_of(store, e.dst),
                        static_cast<int>(e.type),
                        e.confidence,
                        e.occurrences,
                        e.site_line);
                }
            }
        }
    }

    // 解析池不得改变存进库的东西：同一夹具的两次
    /// 以给定并发数索引 sample2 语料并断言零失败。
    [[nodiscard]]
    auto pooled_index_run(
        R&                                            r,
        cg::db::GraphStore&                           store,
        std::string_view                              dir,
        int                                           jobs,
        const std::vector<cg::clang::CompileCommand>& cmds)
        -> cg::graph::IndexSummary
    {
        cg::graph::IndexOptions opt;
        opt.roots = {cg::util::norm_path(dir)};
        opt.force = true;
        opt.progress = false;
        opt.jobs = jobs;
        cg::graph::Indexer            indexer{store, std::move(opt)};
        const cg::graph::IndexSummary sum = indexer.run(cmds);
        cg::test::check(
            r,
            sum.failed == 0,
            "sample2 indexes clean (no failed TUs)");
        return sum;
    }

    // 全量运行（池 4 与池 1）产出相同的 symbol/edge/
    // include 行——连 id 也相同——因为工人只做提取；
    // 存储阶段总是按 compile-db 顺序消费提取结果。
    void parallel_pool_determinism(R& r)
    {
        constexpr std::string_view sample2_dir = CCG_SAMPLE2_DIR;
        const auto                 cmds = cg::clang::load(
            std::string{sample2_dir} + "/compile_commands.json",
            {});
        cg::test::check(
            r,
            cmds.size() >= 4,
            "sample2 fixture has enough TUs to interleave workers");
        if (cmds.size() < 4)
        {
            return;
        }

        db::GraphStore a{":memory:"}, b{":memory:"}, serial{":memory:"};
        const cg::graph::IndexSummary pool_a =
            pooled_index_run(r, a, sample2_dir, 4, cmds);
        const cg::graph::IndexSummary pool_b =
            pooled_index_run(r, b, sample2_dir, 4, cmds);
        (void)pooled_index_run(r, serial, sample2_dir, 1, cmds);

        cg::test::check(
            r,
            pool_a.symbols == pool_b.symbols && pool_a.edges == pool_b.edges
                && pool_a.includes == pool_b.includes
                && pool_a.imports == pool_b.imports,
            "summary counts identical across two pooled runs");
        cg::test::check(
            r,
            db::dump_symbols(a) == db::dump_symbols(b)
                && db::dump_edges(a) == db::dump_edges(b)
                && db::dump_includes(a) == db::dump_includes(b)
                && db::dump_imports(a) == db::dump_imports(b),
            "two pooled runs produce identical rows");
        cg::test::check(
            r,
            db::dump_symbols(a) == db::dump_symbols(serial)
                && db::dump_edges(a) == db::dump_edges(serial)
                && db::dump_includes(a) == db::dump_includes(serial)
                && db::dump_imports(a) == db::dump_imports(serial),
            "pooled run identical to serial run");
    }

    // ---------------------------------------------------------------------------
    // USES 边 + record 级影响面（专用 uses 夹具）。

    [[nodiscard]]
    auto load_uses_commands() -> std::vector<cg::clang::CompileCommand>
    {
        constexpr std::string_view uses_dir = CCG_USES_DIR;
        return cg::clang::load(
            std::string{uses_dir} + "/compile_commands.json",
            {});
    }

    /// 影响面直接层是否含限定名子串命中的符号。
    [[nodiscard]]
    auto direct_layer_has(
        cg::db::GraphStore&            store,
        const cg::graph::ImpactResult& res,
        std::string_view               q) -> bool
    {
        if (res.by_depth.empty())
        {
            return false;
        }
        for (const cg::db::SymId id : res.by_depth.front().ids)
        {
            const auto row = db::get_symbol(store, id);
            if (row && row->qualified_name.find(q) != std::string::npos)
            {
                return true;
            }
        }
        return false;
    }

    /// 是否存在 from -> to 的 USES 边。
    [[nodiscard]]
    auto has_uses_edge_to(
        cg::db::GraphStore& store,
        cg::db::SymId       from,
        cg::db::SymId       to) -> bool
    {
        for (const db::EdgeRow& e :
             db::edges_of(store, from, true, db::EdgeType::Uses))
        {
            if (e.dst == to)
            {
                return true;
            }
        }
        return false;
    }

    /// 邻居结果里限定名子串命中的首条入口（无命中给空入口）。
    [[nodiscard]]
    auto find_neighbor(
        const cg::graph::NeighborsResult& res,
        std::string_view                  q,
        cg::db::GraphStore&               s) -> cg::graph::NeighborEntry
    {
        for (const auto& e : res.entries)
        {
            const auto row = db::get_symbol(s, e.id);
            if (row && row->qualified_name.find(q) != std::string::npos)
            {
                return e;
            }
        }
        return cg::graph::NeighborEntry{};
    }

    /**
     * @brief uses 夹具的索引器（roots 与 compile-db 指向专用夹具目录）。
     */
    [[nodiscard]]
    auto make_uses_indexer(cg::db::GraphStore& store) -> cg::graph::Indexer
    {
        constexpr std::string_view uses_dir = CCG_USES_DIR;
        cg::graph::IndexOptions    opt;
        opt.roots = {cg::util::norm_path(uses_dir)};
        opt.progress = false;
        opt.compile_db_path = std::string{uses_dir} + "/compile_commands.json";
        return cg::graph::Indexer{store, std::move(opt)};
    }

    void uses_record_impact(R& r)
    {
        db::GraphStore                store{":memory:"};
        const cg::graph::IndexSummary sum =
            make_uses_indexer(store).run(load_uses_commands());
        cg::test::check(
            r,
            sum.failed == 0 && sum.unresolved == 0,
            "uses fixture indexes clean");
        cg::test::check(
            r,
            sum.edges_by_type[static_cast<int>(db::EdgeType::Uses)] >= 15,
            "USES edges recorded");

        // 依赖成员指针回归（fixtures/uses/dependent_mp.hpp）：
        // 未实例化模板模式的 'void (U::*)(void)' 形参
        // 是会让某些引擎构建在类类型查询里
        // 出错的输入类。查询跑在崩溃守卫后，所以
        // 整个 TU 的访问必须幸存——本检查就是回归
        // 栅栏：能走到这里就说明索引器进程活着穿过了
        // 依赖遍历——且模式自身的符号必须在库里
        // （被守卫吞掉的故障至多赔掉模式的
        // 持有 record 边，绝不赔 TU）。
        cg::test::check(
            r,
            find_one(
                store,
                "uses::probe_mp",
                r,
                "dependent member-pointer template")
                != 0,
            "dependent member-pointer pattern survives the walk");
        cg::test::check(
            r,
            find_one(
                store,
                "uses::dep_mp_witness",
                r,
                "dependent member-pointer witness")
                != 0,
            "dependent member-pointer witness indexed");

        // record 级影响面是真的：从 Payload 向上列出引用
        // 它的字段与函数（v1 的 record 只走 extends）。
        const cg::db::SymId payload =
            find_one(store, "uses::Payload", r, "Payload");
        if (!payload)
        {
            return;
        }
        const cg::graph::ImpactResult up =
            cg::graph::impact(store, payload, cg::graph::Direction::Up, 2);
        cg::test::check(
            r,
            up.direct >= 6,
            "record up-impact has direct USES hits");
        cg::test::check(
            r,
            direct_layer_has(store, up, "Carrier::by_class")
                && direct_layer_has(store, up, "Carrier::by_template")
                && direct_layer_has(store, up, "Carrier::by_std"),
            "USES-referencing fields impacted (field owns the edge)");
        cg::test::check(
            r,
            direct_layer_has(store, up, "uses::echo")
                && direct_layer_has(store, up, "uses::echo_tpl")
                && direct_layer_has(store, up, "uses::echo_std")
                && direct_layer_has(store, up, "main"),
            "USES-referencing params/returns/locals impacted");
        // 成员指针的类类型与函数类型的模板实参
        // （回调）也引用 record：声明类型遍历
        // 不得在 CXType_MemberPointer 或函数类型处终止。
        cg::test::check(
            r,
            direct_layer_has(store, up, "Carrier::by_member_ptr")
                && direct_layer_has(store, up, "uses::probe_member")
                && direct_layer_has(store, up, "uses::make_cb")
                && direct_layer_has(store, up, "uses::run_cb")
                && direct_layer_has(store, up, "uses::slot_ref"),
            "member-pointer and callback USES surface in record impact");
        cg::test::check(
            r,
            up.risk != cg::graph::Risk::Unknown,
            "used record gets a real risk band");
        cg::test::check(
            r,
            up.fan_in >= 1
                && up.risk_score == 3 * up.direct + up.transitive + up.fan_in,
            "risk score formula holds on fixture data");

        // 无人引用的 record 仍保有 v1 形态：UNKNOWN，而非
        // 捏造的档位（没有边不等于安全）。
        if (const cg::db::SymId idle =
                find_one(store, "uses::NothingReferences", r, "idle record"))
        {
            const cg::graph::ImpactResult before =
                cg::graph::impact(store, idle, cg::graph::Direction::Up, 3);
            cg::test::check(
                r,
                before.direct == 0 && before.risk == cg::graph::Risk::Unknown,
                "unreferenced record stays UNKNOWN");
        }

        // record 的向下影响面：基类 + 被用 record（经 USES 边）。
        const cg::db::SymId carrier =
            find_one(store, "uses::Carrier", r, "Carrier");
        if (carrier)
        {
            const cg::graph::ImpactResult down = cg::graph::impact(
                store,
                carrier,
                cg::graph::Direction::Down,
                1);
            bool payload_seen = false, holder_seen = false;
            for (const auto& level : down.by_depth)
            {
                for (const cg::db::SymId id : level.ids)
                {
                    const auto row = db::get_symbol(store, id);
                    if (row && row->qualified_name == "uses::Payload")
                    {
                        payload_seen = true;
                    }
                    if (row && row->qualified_name == "uses::Holder")
                    {
                        holder_seen = true;
                    }
                }
            }
            cg::test::check(
                r,
                payload_seen && holder_seen,
                "record down-impact includes used records");
        }

        // 点位折叠：echo 的形参与返回在同一签名行
        // 引用 Payload——一条存储边 occurrences 2；局部变量各占
        // 自己（更晚的）点位。
        const cg::db::SymId echo = find_one(store, "uses::echo", r, "echo");
        if (echo && payload)
        {
            std::int64_t folded_occ = 0;
            int          folded_edges = 0;
            int          total_to_payload = 0;
            int          min_site = std::numeric_limits<int>::max();
            const std::vector<db::EdgeRow> uses_rows =
                db::edges_of(store, echo, true, db::EdgeType::Uses);
            for (const db::EdgeRow& e : uses_rows)
            {
                if (e.dst != payload)
                {
                    continue;
                }
                ++total_to_payload;
                min_site = std::min(min_site, e.site_line);
            }
            for (const db::EdgeRow& e : uses_rows)
            {
                if (e.dst == payload && e.site_line == min_site)
                {
                    ++folded_edges;
                    folded_occ = e.occurrences;
                }
            }
            cg::test::check(
                r,
                folded_edges == 1 && folded_occ == 2,
                "param+return at one line fold into one site, occ 2");
            cg::test::check(
                r,
                total_to_payload == 4,
                "echo -> Payload: signature fold + three local sites");
        }

        // v1 遍历丢掉的两个形态，在边层面断言（不只是
        // 经影响面）：成员指针形参与函数类型
        // 模板实参各自铸出一条到 record 的 USES 边。
        const cg::db::SymId probe =
            find_one(store, "uses::probe_member", r, "probe_member");
        const cg::db::SymId run_cb =
            find_one(store, "uses::run_cb", r, "run_cb");
        if (probe && payload)
        {
            cg::test::check(
                r,
                has_uses_edge_to(store, probe, payload),
                "member-pointer parameter mints a USES edge");
        }
        if (run_cb && payload)
        {
            cg::test::check(
                r,
                has_uses_edge_to(store, run_cb, payload),
                "callback function-type argument mints a USES edge");
        }
    }

    void family_merge(R& r)
    {
        db::GraphStore store{":memory:"};
        make_uses_indexer(store).run(load_uses_commands());

        const cg::db::SymId base =
            find_one(store, "uses::A::step", r, "A::step");
        const cg::db::SymId mid =
            find_one(store, "uses::B::step", r, "B::step");
        const cg::db::SymId derived =
            find_one(store, "uses::C::step", r, "C::step");
        if (!base || !mid || !derived)
        {
            return;
        }

        // 基类合并后的 callers 含两个重写的
        // 派发点调用者，并标注其来源成员。
        const cg::graph::NeighborsResult base_merged =
            cg::graph::callers(store, base, 1);
        const auto base_call_base =
            find_neighbor(base_merged, "uses::call_base", store);
        const auto base_mid =
            find_neighbor(base_merged, "uses::call_mid", store);
        const auto base_derived =
            find_neighbor(base_merged, "uses::call_derived", store);
        // 精确模式把这些调用归到已证明的派发目标，
        // 调用者因此是推断出来的（家族来源记录了该目标）。
        cg::test::check(
            r,
            base_call_base.id != 0
                && base_call_base.dispatch_status
                       == cg::graph::DispatchStatus::Inferred
                && base_call_base.dispatch_confidence == 0.7,
            "dispatch-proven caller of the base is inferred");
        cg::test::check(
            r,
            base_mid.id != 0
                && base_mid.dispatch_status
                       == cg::graph::DispatchStatus::Inferred
                && base_derived.id != 0
                && base_derived.dispatch_status
                       == cg::graph::DispatchStatus::Inferred,
            "override dispatch callers merge in as inferred");
        cg::test::check(
            r,
            base_merged.family.size() == 3,
            "family view spans A->B->C");

        // 定向 impl_set：查具体重写时排除已证明
        // 派发到祖先/兄弟的调用者，保留已证明
        // 派发到本重写的。
        const cg::graph::NeighborsResult derived_merged =
            cg::graph::callers(store, derived, 1);
        const auto derived_base =
            find_neighbor(derived_merged, "uses::call_base", store);
        const auto derived_mid =
            find_neighbor(derived_merged, "uses::call_mid", store);
        cg::test::check(
            r,
            derived_base.id == 0,
            "sibling/ancestor dispatch caller is not pulled in");
        cg::test::check(
            r,
            derived_mid.id != 0
                && derived_mid.dispatch_status
                       == cg::graph::DispatchStatus::Inferred,
            "caller proven to dispatch to this override stays");

        // --no-merge / merge_family=false 恢复单符号视图。
        const cg::graph::NeighborsResult base_solo =
            cg::graph::callers(store, base, 1, /*merge_family=*/false);
        bool solo_has_mid = false;
        for (const auto& e : base_solo.entries)
        {
            const auto row = db::get_symbol(store, e.id);
            if (row
                && (row->qualified_name.find("call_mid") != std::string::npos
                    || row->qualified_name.find("call_derived")
                           != std::string::npos))
            {
                solo_has_mid = true;
            }
        }
        cg::test::check(
            r,
            !solo_has_mid && base_solo.family.size() == 1,
            "--no-merge view has no override callers");

        // 合并影响面以整个家族作种子：直接层 = 任一成员的调用者。
        const cg::graph::ImpactResult imp =
            cg::graph::impact(store, base, cg::graph::Direction::Up, 2);
        bool sees_derived_caller = false;
        if (!imp.by_depth.empty())
        {
            for (const cg::db::SymId id : imp.by_depth.front().ids)
            {
                const auto row = db::get_symbol(store, id);
                if (row
                    && row->qualified_name.find("call_derived")
                           != std::string::npos)
                {
                    sees_derived_caller = true;
                }
            }
        }
        cg::test::check(
            r,
            sees_derived_caller,
            "merged impact counts dispatch callers as direct");

        // 上下文合并家族的边并带来源标记。
        const cg::graph::ContextView ctx = cg::graph::context(store, mid);
        bool                         marked_incoming = false;
        for (const auto& e : ctx.incoming)
        {
            if (e.family_origin != 0)
            {
                marked_incoming = true;
            }
        }
        cg::test::check(
            r,
            ctx.family.size() == 3 && marked_incoming,
            "context merges family edges with origin markers");
    }

    [[nodiscard]]
    auto twin_rows_in(
        cg::db::GraphStore& store,
        std::string_view    name,
        std::string_view    tail)
        -> std::pair<int, std::pair<cg::db::SymId, cg::db::SymId>>;

    [[nodiscard]]
    auto call_targets_of(cg::db::GraphStore& store, cg::db::SymId from)
        -> std::vector<cg::db::SymId>;

    // ---------------------------------------------------------------------------
    // 内部链接的每 TU 作用域（外场反馈）：静态与
    // 匿名命名空间孪生——同名、同签名、每 TU
    // 一个定义——必须在自己的 TU 内解析。修复前按名级联
    // 把 TU A 的调用点接到 TU B 的定义上，铸出幻影
    // 跨模块依赖边（SampleStore -> SampleScheduler
    // 伪造反向边）。共享头的外部对照必须保持全局
    // 可解析：作用域绝不越界殃及单定义身份。

    [[nodiscard]]
    auto load_ilink_commands() -> std::vector<cg::clang::CompileCommand>
    {
        constexpr std::string_view ilink_dir = CCG_ILINK_DIR;
        return cg::clang::load(
            std::string{ilink_dir} + "/compile_commands.json",
            {});
    }

    void internal_linkage_twins(R& r)
    {
        constexpr std::string_view ilink_dir = CCG_ILINK_DIR;
        db::GraphStore             store{":memory:"};
        cg::graph::IndexOptions    opt;
        opt.roots = {cg::util::norm_path(ilink_dir)};
        opt.progress = false;
        opt.compile_db_path = std::string{ilink_dir} + "/compile_commands.json";
        const cg::graph::IndexSummary sum =
            cg::graph::Indexer{store, std::move(opt)}.run(
                load_ilink_commands());
        cg::test::check(
            r,
            sum.failed == 0,
            "ilinkage fixture indexes clean (no failed TUs)");
        cg::test::check(
            r,
            sum.unresolved == 0,
            "every ilinkage edge resolves - no over-restriction");

        // 每 TU 孪生行存在：seed_value / dampen / clone_leaf 各两行，
        // 每个定义 .cpp 一行。
        const auto [seed_rows, seed_ids] =
            twin_rows_in(store, "seed_value", "a.cpp");
        const auto [damp_rows, damp_ids] =
            twin_rows_in(store, "dampen", "a.cpp");
        const auto [leaf_rows, leaf_ids] =
            twin_rows_in(store, "clone_leaf", "a.cpp");
        cg::test::check(
            r,
            seed_rows == 2 && damp_rows == 2 && leaf_rows == 2,
            "each twin has one definition row per TU");
        if (seed_rows != 2 || damp_rows != 2 || leaf_rows != 2
            || !seed_ids.first || !seed_ids.second || !damp_ids.first
            || !damp_ids.second || !leaf_ids.first || !leaf_ids.second)
        {
            return;
        }

        const cg::db::SymId a_entry = find_one(store, "a_entry", r, "a_entry");
        const cg::db::SymId b_entry = find_one(store, "b_entry", r, "b_entry");
        if (!a_entry || !b_entry)
        {
            return;
        }

        // 跨 TU 接线必须不存在：两个入口的调用都不得落在
        // 另一 TU 的孪生上，三种孪生形态（自由静态、匿名
        // 命名空间、静态模板——第三种形态来自外场反馈案例）全如此。
        const std::vector<cg::db::SymId> a_out =
            call_targets_of(store, a_entry);
        const std::vector<cg::db::SymId> b_out =
            call_targets_of(store, b_entry);
        cg::test::check(
            r,
            !std::ranges::contains(a_out, seed_ids.second)
                && !std::ranges::contains(a_out, damp_ids.second)
                && !std::ranges::contains(a_out, leaf_ids.second),
            "a_entry never wires onto b.cpp's twins (no phantom edge)");
        cg::test::check(
            r,
            !std::ranges::contains(b_out, seed_ids.first)
                && !std::ranges::contains(b_out, damp_ids.first)
                && !std::ranges::contains(b_out, leaf_ids.first),
            "b_entry never wires onto a.cpp's twins");

        // 同文件解析保持有效：每个入口解析自己 TU 的
        // 孪生（这是修复不是丢弃——旧行为把它们当
        // 歧义丢弃或跨 TU 乱接）。
        cg::test::check(
            r,
            std::ranges::contains(a_out, seed_ids.first)
                && std::ranges::contains(a_out, damp_ids.first)
                && std::ranges::contains(a_out, leaf_ids.first),
            "a_entry resolves its own TU's twins");
        cg::test::check(
            r,
            std::ranges::contains(b_out, seed_ids.second)
                && std::ranges::contains(b_out, damp_ids.second)
                && std::ranges::contains(b_out, leaf_ids.second),
            "b_entry resolves its own TU's twins");

        // 孪生内的同文件调用者：seed_value@A 调 dampen@A（静态
        // 函数调进本文件的匿名命名空间）。
        const std::vector<cg::db::SymId> seed_a_out =
            call_targets_of(store, seed_ids.first);
        cg::test::check(
            r,
            std::ranges::contains(seed_a_out, damp_ids.first),
            "static-to-anonymous-ns call within one file resolves");

        // 外部对照：共享头文件的 inline 函数保持一行且
        // 从两个 TU 都可达——每 TU 作用域不得越界。
        const auto [scale_rows, scale_ids] =
            twin_rows_in(store, "shared_scale", "shared.hpp");
        cg::test::check(
            r,
            scale_rows == 1 && scale_ids.first != 0,
            "shared-header external function is a single row");
        if (scale_rows == 1)
        {
            cg::test::check(
                r,
                std::ranges::contains(a_out, scale_ids.first)
                    && std::ranges::contains(b_out, scale_ids.first),
                "both TUs keep resolving the shared external function");
        }
    }

    /// 同名孪生行的行数与两个 TU 侧符号号（无孪生时对应位为 0）。
    [[nodiscard]]
    auto twin_rows_in(
        cg::db::GraphStore& store,
        std::string_view    name,
        std::string_view    tail)
        -> std::pair<int, std::pair<cg::db::SymId, cg::db::SymId>>
    {
        int           rows = 0;
        cg::db::SymId in_a = 0;
        cg::db::SymId in_b = 0;
        for (const cg::db::IndexRow& row : db::all_symbol_index_rows(store))
        {
            if (row.name != name)
            {
                continue;
            }
            ++rows;
            const auto full = db::get_symbol(store, row.id);
            if (full && full->file.ends_with(tail))
            {
                in_a = row.id;
            }
            else if (full)
            {
                in_b = row.id;
            }
        }
        return std::pair{rows, std::pair{in_a, in_b}};
    }

    /// from 的全部 Calls 边目标。
    [[nodiscard]]
    auto call_targets_of(cg::db::GraphStore& store, cg::db::SymId from)
        -> std::vector<cg::db::SymId>
    {
        std::vector<cg::db::SymId> dsts;
        for (const db::EdgeRow& e :
             db::edges_of(store, from, true, db::EdgeType::Calls))
        {
            dsts.push_back(e.dst);
        }
        return dsts;
    }

    /// 合成语料的函数符号行（唯一键内嵌合成文件名）。
    [[nodiscard]]
    auto put_fn_symbol(
        db::GraphStore&      store,
        const cg::db::FileId f,
        const std::string&   file_stem,
        const std::string&   name,
        int                  line) -> cg::db::SymId
    {
        return store.upsert_symbol(
            {.unique_key = std::string{"function||"} + name + "|" + file_stem,
             .kind = db::SymbolKind::Function,
             .name = name,
             .ns = "",
             .sig_hash = std::nullopt,
             .file_id = f,
             .line = line,
             .col = 1});
    }

    /// 合成语料的 Calls 边。
    void put_call_edge(
        db::GraphStore&      store,
        const cg::db::FileId f,
        cg::db::SymId        from,
        cg::db::SymId        to,
        int                  line)
    {
        store.upsert_edge(
            {.src = from,
             .dst = to,
             .type = db::EdgeType::Calls,
             .site_file = f,
             .site_line = line});
    }

    // 合成边形态上的确定性风险档位：分项
    // （direct/transitive/fan-in）与全部四档，算两遍。
    void risk_bands(R& r)
    {
        db::GraphStore       store{":memory:"};
        const cg::db::FileId f = store.upsert_file("e:/synthetic/risk.cpp");
        const std::string    stem = "e:/synthetic/risk.cpp";

        // 一个直接叶子调用者：得分 3 -> LOW。
        const cg::db::SymId low_t =
            put_fn_symbol(store, f, stem, "low_target", 1);
        put_call_edge(
            store,
            f,
            put_fn_symbol(store, f, stem, "low_leaf", 2),
            low_t,
            20);

        // 三个直接叶子调用者：得分 9 -> MEDIUM。
        const cg::db::SymId med_t =
            put_fn_symbol(store, f, stem, "med_target", 10);
        for (int i = 0; i < 3; ++i)
        {
            put_call_edge(
                store,
                f,
                put_fn_symbol(
                    store,
                    f,
                    stem,
                    "med_leaf" + std::to_string(i),
                    11 + i),
                med_t,
                30 + i);
        }

        // 枢纽形态：目标 <- 枢纽 <- 三片叶子。direct = 1（枢纽），
        // transitive = 3（深度 2 的叶子），枢纽的 fan-in = 引用
        // 它的 3 片叶子：得分 3*1 + 3 + 3 = 9——三个分项
        // 全非零。
        const cg::db::SymId hub_t =
            put_fn_symbol(store, f, stem, "hub_target", 40);
        const cg::db::SymId hub = put_fn_symbol(store, f, stem, "hub", 41);
        put_call_edge(store, f, hub, hub_t, 50);
        for (int i = 0; i < 3; ++i)
        {
            put_call_edge(
                store,
                f,
                put_fn_symbol(
                    store,
                    f,
                    stem,
                    "hub_leaf" + std::to_string(i),
                    42 + i),
                hub,
                60 + i);
        }

        // 十一个直接叶子调用者：得分 33 -> HIGH。
        const cg::db::SymId high_t =
            put_fn_symbol(store, f, stem, "high_target", 70);
        for (int i = 0; i < 11; ++i)
        {
            put_call_edge(
                store,
                f,
                put_fn_symbol(
                    store,
                    f,
                    stem,
                    "high_leaf" + std::to_string(i),
                    71 + i),
                high_t,
                80 + i);
        }

        // 四十一个直接叶子调用者：得分 123 -> CRITICAL。
        const cg::db::SymId crit_t =
            put_fn_symbol(store, f, stem, "crit_target", 100);
        for (int i = 0; i < 41; ++i)
        {
            put_call_edge(
                store,
                f,
                put_fn_symbol(
                    store,
                    f,
                    stem,
                    "crit_leaf" + std::to_string(i),
                    101 + i),
                crit_t,
                120 + i);
        }

        // 无人调用：UNKNOWN（向上方向）。
        const cg::db::SymId idle_t =
            put_fn_symbol(store, f, stem, "idle_target", 150);

        struct Shape
        {
            cg::db::SymId   id;
            std::int64_t    direct;
            std::int64_t    transitive;
            std::int64_t    fan_in;
            std::int64_t    score;
            cg::graph::Risk risk;
        };
        const std::vector<Shape> shapes = {
            {.id = low_t,
             .direct = 1,
             .transitive = 0,
             .fan_in = 0,
             .score = 3,
             .risk = cg::graph::Risk::Low},
            {.id = med_t,
             .direct = 3,
             .transitive = 0,
             .fan_in = 0,
             .score = 9,
             .risk = cg::graph::Risk::Medium},
            {.id = hub_t,
             .direct = 1,
             .transitive = 3,
             .fan_in = 3,
             .score = 9,
             .risk = cg::graph::Risk::Medium},
            {.id = high_t,
             .direct = 11,
             .transitive = 0,
             .fan_in = 0,
             .score = 33,
             .risk = cg::graph::Risk::High},
            {.id = crit_t,
             .direct = 41,
             .transitive = 0,
             .fan_in = 0,
             .score = 123,
             .risk = cg::graph::Risk::Critical},
            {.id = idle_t,
             .direct = 0,
             .transitive = 0,
             .fan_in = 0,
             .score = 0,
             .risk = cg::graph::Risk::Unknown},
        };
        for (const Shape& s : shapes)
        {
            const cg::graph::ImpactResult a =
                cg::graph::impact(store, s.id, cg::graph::Direction::Up, 3);
            const cg::graph::ImpactResult b =
                cg::graph::impact(store, s.id, cg::graph::Direction::Up, 3);
            cg::test::check(
                r,
                a.direct == s.direct && a.transitive == s.transitive
                    && a.fan_in == s.fan_in && a.risk_score == s.score,
                std::string{"score components for "} + name_of(store, s.id));
            cg::test::check(
                r,
                a.risk == s.risk && a.risk == b.risk
                    && a.risk_score == b.risk_score,
                std::string{"band deterministic for "} + name_of(store, s.id));
        }
    }

    /// 路径以后缀定位的文件行（未命中给空行）。
    [[nodiscard]]
    auto file_row_with_suffix(cg::db::GraphStore& store, std::string_view tail)
        -> db::FileRow
    {
        for (const db::FileRow& fr : db::all_files(store))
        {
            if (fr.path.ends_with(tail))
            {
                return fr;
            }
        }
        return {};
    }

    /// changes 结果里限定名子串命中的消费者（无命中给空）。
    [[nodiscard]]
    auto find_consumer(
        const cg::graph::ChangesResult& res,
        cg::db::GraphStore&             store,
        std::string_view                q) -> const cg::graph::ChangesEntry*
    {
        for (const cg::graph::ChangesEntry& e : res.consumers)
        {
            if (name_of(store, e.id).find(q) != std::string::npos)
            {
                return &e;
            }
        }
        return nullptr;
    }

    // sample1 图上的 ccg changes：文件->符号映射、经
    // calls/extends/uses 加重写家族的向上传播、种子绝不
    // 列为消费者、深度封顶截断旗标、确定性摘要。
    void changes_walk(R& r)
    {
        db::GraphStore     store{":memory:"};
        cg::graph::Indexer indexer = make_indexer(store, /*force=*/false);
        (void)indexer.run(load_commands());

        // circle.hpp 映射到它定义的每个符号（record、typedef）。
        const db::FileRow circle_h = file_row_with_suffix(store, "circle.hpp");
        cg::test::check(
            r,
            !circle_h.path.empty(),
            "circle.hpp has a files row");
        const std::vector<db::SymbolRow> syms =
            db::symbols_of_file(store, circle_h.id);
        bool has_circle = false;
        bool has_typedef = false;
        for (const db::SymbolRow& s : syms)
        {
            has_circle = has_circle || s.qualified_name == "shape::Circle";
            has_typedef =
                has_typedef || s.qualified_name == "shape::ShapeHandle";
        }
        cg::test::check(
            r,
            has_circle && has_typedef && syms.size() == 3,
            "symbols_of_file maps circle.hpp to its 3 symbols");

        std::vector<cg::db::SymId> seeds;
        seeds.reserve(syms.size());
        for (const db::SymbolRow& s : syms)
        {
            seeds.push_back(s.id);
        }
        const cg::graph::ChangesResult res =
            cg::graph::changes(store, seeds, /*max_depth=*/3);

        // USES 消费者是直接层（引用 Circle 的 Canvas 字段/形参）。
        const cg::graph::ChangesEntry* field =
            find_consumer(res, store, "render::Canvas::circles_");
        cg::test::check(
            r,
            field != nullptr && field->depth == 1,
            "uses-referencing field is a direct consumer");
        cg::test::check(
            r,
            field != nullptr && name_of(store, field->seed) == "shape::Circle",
            "entries carry the changed symbol their chain came from");
        cg::test::check(
            r,
            find_consumer(res, store, "app::area_all") != nullptr
                && find_consumer(res, store, "app::area_all")->depth == 2,
            "transitive caller reached at depth 2");
        cg::test::check(
            r,
            find_consumer(res, store, "app::render_all") != nullptr
                && find_consumer(res, store, "app::render_all")->depth == 3,
            "call chain reaches depth 3");
        cg::test::check(
            r,
            res.consumers.size() == 6 && res.direct == 4 && res.transitive == 2,
            "summary counts (6 consumers, 4 direct)");
        cg::test::check(
            r,
            res.risk == cg::graph::Risk::Medium && res.risk_score == 16,
            "summary risk band and score");
        cg::test::check(
            r,
            res.truncated,
            "depth cap stops a live frontier (truncated flag)");
        bool seed_listed = false;
        for (const cg::graph::ChangesEntry& e : res.consumers)
        {
            seed_listed =
                seed_listed
                || std::ranges::find(res.seeds, e.id) != res.seeds.end();
        }
        cg::test::check(r, !seed_listed, "seeds never appear as consumers");

        // 深度 1 只留直接层，计数随之缩小。
        const cg::graph::ChangesResult direct_only =
            cg::graph::changes(store, seeds, /*max_depth=*/1);
        cg::test::check(
            r,
            direct_only.consumers.size() == 4 && direct_only.transitive == 0,
            "--depth 1 lists direct consumers only");

        // shape.hpp 种子把重写家族作为直接消费者浮出
        // （改虚函数契约会波及其重写）。
        const db::FileRow shape_h = file_row_with_suffix(store, "shape.hpp");
        std::vector<cg::db::SymId> shape_seeds;
        for (const db::SymbolRow& s : db::symbols_of_file(store, shape_h.id))
        {
            shape_seeds.push_back(s.id);
        }
        const cg::graph::ChangesResult fam =
            cg::graph::changes(store, shape_seeds, /*max_depth=*/1);
        const cg::graph::ChangesEntry* override_hit =
            [&]() -> const cg::graph::ChangesEntry*
        {
            for (const cg::graph::ChangesEntry& e : fam.consumers)
            {
                if (name_of(store, e.id) == "shape::Circle::area")
                {
                    return &e;
                }
            }
            return nullptr;
        }();
        cg::test::check(
            r,
            override_hit != nullptr && override_hit->depth == 1,
            "override family members are direct consumers");
    }

    /// 合成包含语料的文件行（合成目录前缀 + 名字）。
    [[nodiscard]]
    auto put_syn_file(
        db::GraphStore&    store,
        const std::string& dir,
        const std::string& name) -> cg::db::FileId
    {
        return store.upsert_file(dir + name);
    }

    /// 合成包含语料的 include 行。
    void put_include_row(
        db::GraphStore&    store,
        cg::db::FileId     from,
        const std::string& target,
        int                line,
        bool               angled)
    {
        store.upsert_include(
            {.file = from, .target = target, .line = line, .angled = angled});
    }

    // 合成 includes 表上的包含图环检测（无需解析）：
    // 双文件环、自包含、菱形负例、孤立
    // 文件、未解析目标计数、上限 + 总计的诚实性。
    void include_cycles_scc(R& r)
    {
        db::GraphStore       store{":memory:"};
        const cg::db::FileId x1 =
            put_syn_file(store, "e:/synthetic/cyc/", "x1.hpp");
        const cg::db::FileId x2 =
            put_syn_file(store, "e:/synthetic/cyc/", "x2.hpp");
        const cg::db::FileId d1 =
            put_syn_file(store, "e:/synthetic/cyc/", "d1.hpp");
        const cg::db::FileId d2 =
            put_syn_file(store, "e:/synthetic/cyc/", "d2.hpp");
        const cg::db::FileId d3 =
            put_syn_file(store, "e:/synthetic/cyc/", "d3.hpp");
        // diamond bottom: linked, never an edge endpoint here
        (void)put_syn_file(store, "e:/synthetic/cyc/", "d4.hpp");
        const cg::db::FileId s1 =
            put_syn_file(store, "e:/synthetic/cyc/", "s1.hpp");
        // counted by files_scanned, links to nothing
        (void)put_syn_file(store, "e:/synthetic/cyc/", "isolated.hpp");

        // x1 <-> x2（真环），菱形 d1 -> {d2, d3} -> d4（无环），
        // s1 -> s1（自包含），x1 上一个不可解析目标。
        put_include_row(store, x1, "x2.hpp", 1, false);
        put_include_row(store, x2, "x1.hpp", 1, false);
        put_include_row(store, d1, "d2.hpp", 1, false);
        put_include_row(store, d1, "d3.hpp", 2, false);
        put_include_row(store, d2, "d4.hpp", 1, false);
        put_include_row(store, d3, "d4.hpp", 1, false);
        put_include_row(store, s1, "s1.hpp", 1, false);
        put_include_row(store, x1, "nowhere/missing.hpp", 9, false);

        const cg::graph::CyclesResult all =
            cg::graph::include_cycles(store, 10);
        cg::test::check(
            r,
            all.groups_total == 2,
            "two cyclic clusters (pair + self-include)");
        cg::test::check(
            r,
            all.files_total == 3 && all.edges_total == 3,
            "totals: 3 files, 3 edges across all groups");
        cg::test::check(r, all.files_scanned == 8, "every file row scanned");
        cg::test::check(
            r,
            all.unresolved_links == 1,
            "unresolved include target counted");
        cg::test::check(
            r,
            all.groups.size() == 2 && !all.truncated,
            "cap 10 lists both groups");
        if (all.groups.size() == 2)
        {
            // 确定性顺序：成员路径最小者先（s1 < x1）。
            const cg::graph::CycleGroup& first = all.groups.front();
            const cg::graph::CycleGroup& second = all.groups.back();
            cg::test::check(
                r,
                first.files.size() == 1 && first.files.front() == s1
                    && first.edges.size() == 1
                    && first.edges.front().first == s1
                    && first.edges.front().second == s1,
                "self-include is a one-file group with a self edge");
            cg::test::check(
                r,
                second.files.size() == 2 && second.edges.size() == 2,
                "pair cycle lists both files and both edges");
        }

        // 上限 1：总计不变，只列一个分组，truncated 旗标置位。
        const cg::graph::CyclesResult capped =
            cg::graph::include_cycles(store, 1);
        cg::test::check(
            r,
            capped.groups.size() == 1 && capped.truncated
                && capped.groups_total == 2 && capped.files_total == 3,
            "cap limits the listing, never the totals");

        // 纯菱形库：一个分组都没有。
        db::GraphStore       clean{":memory:"};
        const cg::db::FileId a =
            put_syn_file(clean, "e:/synthetic/dia/", "a.hpp");
        const cg::db::FileId b =
            put_syn_file(clean, "e:/synthetic/dia/", "b.hpp");
        const cg::db::FileId c =
            put_syn_file(clean, "e:/synthetic/dia/", "c.hpp");
        // shared diamond bottom, only a link target
        (void)put_syn_file(clean, "e:/synthetic/dia/", "d.hpp");
        put_include_row(clean, a, "b.hpp", 1, false);
        put_include_row(clean, a, "c.hpp", 2, false);
        put_include_row(clean, b, "d.hpp", 1, false);
        put_include_row(clean, c, "d.hpp", 1, false);
        const cg::graph::CyclesResult dia =
            cg::graph::include_cycles(clean, 10);
        cg::test::check(
            r,
            dia.groups_total == 0 && dia.groups.empty()
                && dia.files_scanned == 4,
            "diamond shape is not a cycle");

        // 严格解析（环检查绝不捏造边）：include
        // 搜索路径以完整拼写作路径后缀来模拟
        // ——仅当恰好一个文件携带它时接受，绝不凭裸
        // 尾段，且匹配多个文件的拼写不产出
        // 边（计为歧义）。
        db::GraphStore       sfx{":memory:"};
        const cg::db::FileId main_h =
            put_syn_file(sfx, "e:/synthetic/sfx/", "src/main.hpp");
        const cg::db::FileId real_h =
            put_syn_file(sfx, "e:/synthetic/sfx/", "inc/real.hpp");
        (void)put_syn_file(sfx, "e:/synthetic/sfx/", "vendor/spdlog/logger.h");
        const cg::db::FileId core_logger =
            put_syn_file(sfx, "e:/synthetic/sfx/", "app/core/logger.h");
        (void)put_syn_file(sfx, "e:/synthetic/sfx/", "twin/a/util.hpp");
        (void)put_syn_file(sfx, "e:/synthetic/sfx/", "twin/b/util.hpp");
        // 真双文件环，两侧都经搜索路径 include
        // （两个目标都不在包含者目录里，精确
        // 拼接落空，只有唯一的全拼写后缀解析成功）。
        put_include_row(sfx, main_h, "inc/real.hpp", 1, false);
        put_include_row(sfx, real_h, "main.hpp", 1, false);
        // 参考语料幻影形态："spdlog/logger.h" 唯一后缀匹配
        // vendored 副本，但其裸尾段 "logger.h" 在保守的
        // 每后缀规则下也会折到 app/core/logger.h——
        // strict 绝不把 core_logger 接进 main 的出边（只有
        // 下方 core_logger -> main 是真的，闭不成环）。
        put_include_row(sfx, main_h, "spdlog/logger.h", 1, true);
        put_include_row(sfx, core_logger, "main.hpp", 1, false);
        // 歧义：拼写同时匹配 twin/a/util.hpp 与 twin/b/util.hpp。
        put_include_row(sfx, real_h, "util.hpp", 1, true);
        // 未解析：拼写什么都匹配不上。
        put_include_row(sfx, real_h, "missing/gone.hpp", 1, true);

        const cg::graph::CyclesResult strict =
            cg::graph::include_cycles(sfx, 10);
        cg::test::check(
            r,
            strict.groups_total == 1 && strict.files_scanned == 6,
            "suffix-resolved cycle found, one group");
        cg::test::check(
            r,
            strict.groups.size() == 1
                && strict.groups.front().files.size() == 2,
            "cycle group is exactly the two real participants");
        if (strict.groups.size() == 1)
        {
            const cg::graph::CycleGroup& g = strict.groups.front();
            bool has_main = false, has_real = false, has_core = false;
            for (const cg::db::FileId member : g.files)
            {
                has_main = has_main || member == main_h;
                has_real = has_real || member == real_h;
                has_core = has_core || member == core_logger;
            }
            cg::test::check(
                r,
                has_main && has_real && !has_core && g.edges.size() == 2,
                "no phantom member: core logger stays out of the "
                "cycle (unique-suffix edges only)");
        }
        cg::test::check(
            r,
            strict.ambiguous_links == 1,
            "multi-match spelling counted as ambiguous, no edge");
        cg::test::check(
            r,
            strict.unresolved_links == 1,
            "unmatched spelling still counted unresolved");
    }

    // 失败指纹门控（schema v7）：一个文件带两条编译条目，
    // 一成一败。失败条目在其世界状态
    // 未变时必须跳过，绝不连累兄弟的符号，且
    // 在 argv / 模块喂入 / force 改变世界时必须重试。也钉住
    // 整文件的 parse_status 聚合（只要一条活条目 Ok 就 Ok）
    // 以及瞬态退避。
    void failure_fingerprint_gating(R& r)
    {
        db::GraphStore                         store{":memory:"};
        std::vector<cg::clang::CompileCommand> commands = load_commands();
        cg::test::check(r, commands.size() == 3, "sample commands load");
        if (commands.size() != 3)
        {
            return;
        }
        cg::clang::CompileCommand failing;
        for (const cg::clang::CompileCommand& c : commands)
        {
            if (c.file.ends_with("canvas.cpp"))
            {
                failing = c;
            }
        }
        const std::string canvas_path = failing.file;
        failing.argv.push_back("-DFAILING_ENTRY=1");
        failing.preordained_failure =
            "parse-failed: probe - deterministic entry failure";
        commands.push_back(failing);

        const cg::graph::IndexSummary first =
            make_indexer(store, /*force=*/false).run(commands);
        cg::test::check(
            r,
            first.failed == 1,
            std::format(
                "first run fails exactly one entry ({})",
                first.failed));
        cg::test::check(
            r,
            find_one(
                store,
                "render::Canvas::total_area",
                r,
                "Canvas::total_area")
                != 0,
            "the successful sibling entry produced symbols");

        // 第二次运行：失败条目的世界状态未变 -> 跳过，
        // 兄弟的符号必须幸存（厄运隔离）。
        const cg::graph::IndexSummary second =
            make_indexer(store, /*force=*/false).run(commands);
        cg::test::check(
            r,
            second.stale == 0 && second.skipped == 3 && second.failed == 1,
            std::format(
                "unchanged failed entry skips (stale {}, "
                "skipped {}, failed {})",
                second.stale,
                second.skipped,
                second.failed));
        cg::test::check(
            r,
            find_one(
                store,
                "render::Canvas::total_area",
                r,
                "Canvas::total_area")
                != 0,
            "failure skip does not doom the sibling's symbols");
        {
            const auto failures = db::all_failures(store);
            cg::test::check(
                r,
                failures.size() == 1
                    && failures[0].failure_class == "parse-failed"
                    && failures[0].attempts == 1,
                "one failure row keyed by (file, digest)");
            const auto row = store.find_file(cg::util::norm_path(canvas_path));
            cg::test::check(
                r,
                row.has_value() && row->status == cg::util::ParseStatus::Ok,
                "whole-file status stays Ok while a live entry is "
                "Ok");
        }

        // 改失败条目的 argv 即改变其摘要 -> 新的
        // 指纹行，条目因此重试。
        commands.back().argv.push_back("-DCHANGED=2");
        const cg::graph::IndexSummary third =
            make_indexer(store, /*force=*/false).run(commands);
        // 重试的失败作业会给前向闭包下种（既有
        // 契约），所以 stale 可能超过那一个改动条目；
        // 要紧的是它没有跳过。
        cg::test::check(
            r,
            third.stale >= 1 && third.failed == 1,
            std::format(
                "argv change retries the entry (stale {}, "
                "failed {})",
                third.stale,
                third.failed));
        const cg::graph::IndexSummary fourth =
            make_indexer(store, /*force=*/false).run(commands);
        cg::test::check(
            r,
            fourth.stale == 0 && fourth.failed == 1,
            "the retried entry skips again once recorded");

        // 模块喂入生成是失败身份的一部分：挂上
        // 喂入会改变 feed_digest，哪怕 argv 原封不动。
        commands.back().module_feeds.push_back(
            {.name = "probe.module",
             .pcm = cg::util::norm_path("ccg-failure-probe.pcm")});
        const cg::graph::IndexSummary fifth =
            make_indexer(store, /*force=*/false).run(commands);
        cg::test::check(
            r,
            fifth.stale >= 1 && fifth.failed == 1,
            "feed digest change retries the entry");

        // --force 总是重试；兄弟仍保住其符号。
        const cg::graph::IndexSummary forced =
            make_indexer(store, /*force=*/true).run(commands);
        cg::test::check(
            r,
            forced.failed == 1
                && find_one(
                       store,
                       "render::Canvas::total_area",
                       r,
                       "Canvas::total_area")
                       != 0,
            "forced run retries without dooming the sibling");
        cg::test::check(
            r,
            db::duplicate_symbol_keys(store) == 0
                && db::duplicate_edge_sites(store) == 0,
            "batch dedup leaves no duplicate rows");
    }

    // 失败依赖保留：失败 TU 的 includes 行随失败清空，
    // 所以后续每次尝试算出的依赖闭包都是空的。
    // 失败写入是合并而非覆盖——空快照保住既有
    // 路径（新路径出现则并集）——所以修好被包含的
    /// 以既定选项跑一轮索引（Indexer 吞选项，每轮拷贝一份）。
    [[nodiscard]]
    auto run_index_commands(
        db::GraphStore&                               store,
        const cg::graph::IndexOptions&                opt,
        const std::vector<cg::clang::CompileCommand>& cmds)
        -> cg::graph::IndexSummary
    {
        cg::graph::IndexOptions o = opt;
        return cg::graph::Indexer{store, std::move(o)}.run(cmds);
    }

    // 头文件仍会把该 TU 拉进 `reached` 并重试。两个连续的
    // 编辑 -> 重试循环钉住保留不是一次性的。
    void failure_deps_retention(R& r)
    {
        const fs::path  base = fs::path{"ccg-incr-scratch"} / "failure-deps";
        std::error_code ec;
        (void)fs::remove_all(base, ec);
        copy_tree(fs::path{std::string{fixture_dir}}, base);

        const std::string cdb = (base / "compile_commands.json").string();
        std::vector<cg::clang::CompileCommand> commands =
            cg::clang::load(cdb, {});
        cg::test::check(r, !commands.empty(), "deps-retention commands load");
        if (commands.empty())
        {
            return;
        }

        db::GraphStore          store{":memory:"};
        cg::graph::IndexOptions opt;
        opt.roots = {cg::util::norm_path(base.generic_string())};
        opt.progress = false;
        opt.compile_db_path = cdb;

        std::size_t failing_index = commands.size();
        for (std::size_t i = 0; i < commands.size(); ++i)
        {
            if (commands[i].file.ends_with("canvas.cpp"))
            {
                failing_index = i;
            }
        }
        cg::test::check(
            r,
            failing_index != commands.size(),
            "canvas entry present in the fixture");
        if (failing_index == commands.size())
        {
            return;
        }
        cg::clang::CompileCommand& failing = commands[failing_index];

        const cg::graph::IndexSummary first =
            run_index_commands(store, opt, commands);
        cg::test::check(
            r,
            first.failed == 0,
            std::format("baseline run succeeds (failed {})", first.failed));

        // 确定性地弄失败个文件。argv 旗标给失败
        // 条目自己的摘要，它还没有指纹行，因此真的
        // 会重试（同摘要条目会当新条目直接快路径）；
        // 第一次失败仍看得到基线解析
        // 记下的 includes，所以其依赖快照非空。
        failing.argv.push_back("-DFAILING_ENTRY=1");
        failing.preordained_failure = "parse-failed: deps retention probe";
        const cg::graph::IndexSummary second =
            run_index_commands(store, opt, commands);
        cg::test::check(
            r,
            second.failed == 1 && second.stale >= 1,
            std::format(
                "first failure retries (stale {}, failed {})",
                second.stale,
                second.failed));
        {
            const auto rows = db::all_failures(store);
            cg::test::check(
                r,
                rows.size() == 1 && !rows.front().deps_json.empty()
                    && rows.front().deps_json.find("canvas.hpp")
                           != std::string::npos
                    && rows.front().attempts == 1,
                "first failure records the dependency closure");
        }

        // 循环 1：改依赖的内容（单纯 touch 不得
        // 重试：主文件的 content_hash 没变）。重试的
        // 失败这次算出空闭包；合并必须保留既有
        // 闭包。
        const fs::path dep = base / "canvas.hpp";
        write_text(dep, read_text(dep) + "\n// deps-retention edit 1\n");
        const cg::graph::IndexSummary third =
            run_index_commands(store, opt, commands);
        cg::test::check(
            r,
            third.failed == 1 && third.stale >= 1,
            std::format(
                "dependency edit retries (stale {}, failed "
                "{})",
                third.stale,
                third.failed));
        {
            const auto rows = db::all_failures(store);
            cg::test::check(
                r,
                rows.size() == 1 && !rows.front().deps_json.empty()
                    && rows.front().deps_json.find("canvas.hpp")
                           != std::string::npos
                    && rows.front().attempts == 2,
                "empty closure keeps the prior deps and advances "
                "attempts");
        }

        // 循环 2：第二次内容编辑必须再次重试——保留挺得住
        // 反复失败，而非一次重试后就垮掉。
        write_text(dep, read_text(dep) + "// deps-retention edit 2\n");
        const cg::graph::IndexSummary fourth =
            run_index_commands(store, opt, commands);
        cg::test::check(
            r,
            fourth.failed == 1 && fourth.stale >= 1,
            std::format(
                "second dependency edit retries (stale {}, "
                "failed {})",
                fourth.stale,
                fourth.failed));
        {
            const auto rows = db::all_failures(store);
            cg::test::check(
                r,
                rows.size() == 1 && !rows.front().deps_json.empty()
                    && rows.front().deps_json.find("canvas.hpp")
                           != std::string::npos
                    && rows.front().attempts == 3,
                "second retry retains the closure again");
        }

        // 不再编辑：保留的闭包在写入时重新 stat 过，
        // 世界未变，条目回落到失败跳过。
        const cg::graph::IndexSummary fifth =
            run_index_commands(store, opt, commands);
        cg::test::check(
            r,
            fifth.stale == 0 && fifth.failed == 1
                && fifth.skipped
                       == static_cast<std::int64_t>(commands.size()) - 1,
            std::format(
                "retained deps re-arm the failure skip (stale {}, "
                "skipped {}, failed {})",
                fifth.stale,
                fifth.skipped,
                fifth.failed));
        (void)fs::remove_all(base, ec);
    }

    // 瞬态失败类会退避：世界状态未变就一直跳过，
    // 直到 retry_after 到期再重试。
    void failure_transient_backoff(R& r)
    {
        db::GraphStore                         store{":memory:"};
        std::vector<cg::clang::CompileCommand> commands = load_commands();
        cg::test::check(r, !commands.empty(), "sample commands load");
        if (commands.empty())
        {
            return;
        }
        cg::clang::CompileCommand& c = commands.front();
        c.preordained_failure =
            "engine-visit-crash: probe - transient engine fault";
        (void)make_indexer(store, /*force=*/false).run(commands);
        const cg::graph::IndexSummary skipped =
            make_indexer(store, /*force=*/false).run(commands);
        cg::test::check(
            r,
            skipped.stale == 0 && skipped.failed == 1,
            std::format(
                "transient failure backs off (stale {}, "
                "failed {})",
                skipped.stale,
                skipped.failed));
        {
            const auto failures = db::all_failures(store);
            cg::test::check(
                r,
                failures.size() == 1
                    && failures[0].failure_class == "engine-visit-crash"
                    && failures[0].retry_after > 0,
                "transient failure records a retry deadline");
        }
        // 模拟退避到期：下一次运行重试并改写
        // 失败行（attempts 递增）。
        store.exec("UPDATE failures SET retry_after = 0");
        const cg::graph::IndexSummary retried =
            make_indexer(store, /*force=*/false).run(commands);
        cg::test::check(
            r,
            retried.stale == 1 && retried.failed == 1,
            std::format(
                "expired backoff retries (stale {}, failed "
                "{})",
                retried.stale,
                retried.failed));
        const auto failures = db::all_failures(store);
        cg::test::check(
            r,
            failures.size() == 1 && failures[0].attempts == 2,
            "retry increments attempts");
    }

    /// 合成动态派发语料的方法符号行（键前缀 method）。
    [[nodiscard]]
    auto put_method_symbol(
        db::GraphStore&      store,
        const cg::db::FileId f,
        const std::string&   file_stem,
        const std::string&   name,
        int                  line,
        std::uint32_t        flags = 0) -> cg::db::SymId
    {
        return store.upsert_symbol(
            {.unique_key = "method||" + name + "|" + file_stem,
             .kind = db::SymbolKind::Method,
             .name = name,
             .ns = "",
             .sig_hash = std::nullopt,
             .file_id = f,
             .line = line,
             .col = 1,
             .flags = flags});
    }

    /// 合成动态派发语料的调用者函数行（键前缀 function）。
    [[nodiscard]]
    auto put_dyn_caller(
        db::GraphStore&      store,
        const cg::db::FileId f,
        const std::string&   file_stem,
        const std::string&   name,
        int                  line) -> cg::db::SymId
    {
        return store.upsert_symbol(
            {.unique_key = "function||" + name + "|" + file_stem,
             .kind = db::SymbolKind::Function,
             .name = name,
             .ns = "",
             .sig_hash = std::nullopt,
             .file_id = f,
             .line = line,
             .col = 1});
    }

    /// 邻居结果中某符号的派发状态（不在结果内给 None）。
    [[nodiscard]]
    auto dispatch_status_of(
        const cg::graph::NeighborsResult& res,
        cg::db::SymId                     id) -> cg::graph::DispatchStatus
    {
        for (const auto& e : res.entries)
        {
            if (e.id == id)
            {
                return e.dispatch_status;
            }
        }
        return cg::graph::DispatchStatus::None;
    }

    /**
     * @brief 部分证据：同一站点同时有 >=0.7 与 0.4 目标时，0.4 不得作为证据；
     *        只有 0.4 的站点必须保持 family estimate，且不产生 inferred。
     */
    void dispatch_partial_evidence(R& r)
    {
        db::GraphStore       store{":memory:"};
        const cg::db::FileId f = store.upsert_file("e:/synthetic/dyn.cpp");
        const std::string    stem = "e:/synthetic/dyn.cpp";
        const cg::db::SymId  base = put_method_symbol(
            store,
            f,
            stem,
            "If::f",
            1,
            db::sym_flags::is_pure_virtual);
        const cg::db::SymId impl_b =
            put_method_symbol(store, f, stem, "B::f", 2);
        const cg::db::SymId impl_c =
            put_method_symbol(store, f, stem, "C::f", 3);
        store.upsert_edge(
            {.src = impl_b,
             .dst = base,
             .type = db::EdgeType::Overrides,
             .site_file = f,
             .site_line = 2});
        store.upsert_edge(
            {.src = impl_c,
             .dst = base,
             .type = db::EdgeType::Overrides,
             .site_file = f,
             .site_line = 3});

        const cg::db::SymId u1 = put_dyn_caller(store, f, stem, "u1", 10);
        const cg::db::SymId u2 = put_dyn_caller(store, f, stem, "u2", 20);
        store.upsert_edge(
            {.src = u1,
             .dst = base,
             .type = db::EdgeType::Calls,
             .site_file = f,
             .site_line = 10,
             .attrs = db::edge_attrs::dispatch_virtual});
        store.upsert_edge(
            {.src = u2,
             .dst = base,
             .type = db::EdgeType::Calls,
             .site_file = f,
             .site_line = 20,
             .attrs = db::edge_attrs::dispatch_virtual});
        // u1 的站点：0.7 -> B（证据）+ 0.4 -> C（部分证据，不得算数）。
        store.upsert_edge(
            {.src = u1,
             .dst = impl_b,
             .type = db::EdgeType::VirtualDispatch,
             .site_file = f,
             .site_line = 10,
             .attrs = db::edge_attrs::dispatch_inferred,
             .confidence = 0.7});
        store.upsert_edge(
            {.src = u1,
             .dst = impl_c,
             .type = db::EdgeType::VirtualDispatch,
             .site_file = f,
             .site_line = 10,
             .attrs = db::edge_attrs::dispatch_inferred,
             .confidence = 0.4});
        // u2 的站点：只有 0.4，不构成证据。
        store.upsert_edge(
            {.src = u2,
             .dst = impl_c,
             .type = db::EdgeType::VirtualDispatch,
             .site_file = f,
             .site_line = 20,
             .attrs = db::edge_attrs::dispatch_inferred,
             .confidence = 0.4});

        // 查基类：u1 有 0.7 目标 -> inferred；u2 只有 0.4 -> 家族估算。
        const cg::graph::NeighborsResult base_res =
            cg::graph::callers(store, base, 1);
        cg::test::check(
            r,
            dispatch_status_of(base_res, u1)
                == cg::graph::DispatchStatus::Inferred,
            "0.7 target at a partially proven site is evidence");
        cg::test::check(
            r,
            dispatch_status_of(base_res, u2)
                != cg::graph::DispatchStatus::Inferred,
            "0.4-only site is never inferred");
        // 查具体实现 C：u1 的 0.7 目标指向 B（不是 C）-> 不应拉入；
        // u2 的 0.4 不构成证据 -> 至多 family estimate。
        const cg::graph::NeighborsResult c_res =
            cg::graph::callers(store, impl_c, 1);
        cg::test::check(
            r,
            dispatch_status_of(c_res, u1) == cg::graph::DispatchStatus::None,
            "caller proven to dispatch elsewhere is not pulled in");
        cg::test::check(
            r,
            dispatch_status_of(c_res, u2)
                != cg::graph::DispatchStatus::Inferred,
            "0.4 target never counts as evidence for its impl");
    }

    const cg::test::Registrar reg_partial_evidence{
        "graph.dispatch-partial-evidence",
        &dispatch_partial_evidence};

    // cl 方言宽松特化的诊断驱动改写经真索引器落库：cl 条目（MSVC 接受、
    // clang 拒绝的类外成员特化）被编译器 FixIt 内存改写救回——TU 不再
    // 失败、统计字段分账、函数特化成为定义入图；GNU 条目改写不适用
    // （方言门禁），残余同类错误由良性白名单的宽特化家族兜底索引（带
    // 注记），失败类口径同样零记录。
    void dialect_fixit_stats(R& r)
    {
        namespace cc = cg::clang;
        if (cc::driver_info().driver.empty())
        {
            cg::test::check(
                r,
                true,
                "dialect fixit stats test skipped: no driver");
            return;
        }
        const auto stamp =
            std::chrono::steady_clock::now().time_since_epoch().count();
        const cg::test::ScratchDir scratch{
            fs::temp_directory_path()
            / ("ccg-graph-fixit-" + std::to_string(stamp))};
        const fs::path&   base = scratch.base;
        const std::string root = cg::util::norm_path(base.generic_string());
        // 三处同族形状：两条变量特化（声明形 + 初始化形）+ 一条函数特化。
        const std::string_view shape =
            "template <class T> struct A { static int v; };\n"
            "template <class T> int A<T>::v = 0;\n"
            "__declspec(selectany) int A<int>::v;\n"
            "__declspec(selectany) int A<long>::v = 3;\n"
            "template <typename T> struct Box { void Seal(); };\n"
            "void Box<int>::Seal() {}\n"
            "int main() { return 0; }\n";
        scratch.put(base / "spec_cl.cpp", shape);
        scratch.put(base / "spec_gnu.cpp", shape);
        const std::string db_text =
            "[{\"directory\":" + q(root)
            + ",\"file\":" + q(root + "/spec_cl.cpp")
            + ",\"arguments\":[\"cl.exe\",\"/c\",\"/I\"," + q(root)
            + ",\"/EHsc\",\"/std:c++20\"," + q(root + "/spec_cl.cpp")
            + "]},"
              "{\"directory\":"
            + q(root) + ",\"file\":" + q(root + "/spec_gnu.cpp")
            + ",\"arguments\":[\"clang++\",\"-I\"," + q(root)
            + ",\"-std=c++20\",\"-c\"," + q(root + "/spec_gnu.cpp") + "]}]";
        scratch.put(base / "compile_commands.json", db_text);
        const std::string cdb = cg::util::norm_path(
            (base / "compile_commands.json").generic_string());
        std::vector<cc::CompileCommand> commands = cc::load(cdb, {});
        cg::test::check(r, commands.size() == 2, "dialect fixit fixture loads");
        if (commands.size() != 2)
        {
            return;
        }
        db::GraphStore          store{":memory:"};
        cg::graph::IndexOptions opt;
        opt.roots = {root};
        opt.progress = false;
        opt.compile_db_path = cdb;
        const cg::graph::IndexSummary sum =
            cg::graph::Indexer{store, std::move(opt)}.run(commands);
        cg::test::check(
            r,
            sum.failed == 0,
            "neither entry fails: the cl entry is fixed via the compiler "
            "fixit, and the GNU entry's residual lenient-specialization "
            "errors are benign-whitelisted (template-spec-introducer "
            "family) under the benign-error policy");
        cg::test::check(
            r,
            sum.dialect_fixit_tus == 1 && sum.dialect_fixit_failed_tus == 0,
            "dialect rewrite counters book exactly the fixed cl TU");
        cg::test::check(
            r,
            sum.dialect_fixit_notes.size() == 1
                && sum.dialect_fixit_notes.front().find("spec_cl.cpp")
                       != std::string::npos
                && sum.dialect_fixit_notes.front().find("3 fixit edit(s)")
                       != std::string::npos,
            "the rewritten TU carries a diagnostic note with the "
            "edit count");
        cg::test::check(
            r,
            sum.benign_errored_tus == 1 && sum.benign_error_notes.size() == 1
                && sum.benign_error_notes.front().find("spec_gnu.cpp")
                       != std::string::npos
                && sum.benign_error_notes.front().find(
                       "template-spec-introducer")
                       != std::string::npos,
            "the no-rewrite GNU TU indexes as benign with the "
            "lenient-specialization family (never booked as a fixit)");
        bool lenient_booked = false;
        for (const auto& [name, count] : sum.failure_classes)
        {
            lenient_booked =
                lenient_booked
                || name == "msvc-permissive-lenient-specialization";
        }
        cg::test::check(
            r,
            !lenient_booked,
            "no lenient-specialization failure class remains (the "
            "rewrite healed the cl TU; the GNU TU is benign-indexed "
            "with a note instead of failing)");
        // 改写前恢复机制下函数特化不成为定义（不入图）；改写后成为定义
        // 入图——行号即书写行。
        const db::FindResult seal =
            db::find_symbols(store, "Seal", db::SymbolFilter{}, false);
        bool seal_def = false;
        for (const db::SymbolRow& row : seal.matches)
        {
            if (cg::util::norm_path(row.file)
                    == cg::util::norm_path(root + "/spec_cl.cpp")
                && row.line == 6)
            {
                seal_def = true;
            }
        }
        cg::test::check(
            r,
            seal_def,
            "the member-function specialization is a graph symbol "
            "after the fixit rewrite");
    }

    const cg::test::Registrar reg_dialect_fixit{
        "graph.dialect-fixit-stats",
        &dialect_fixit_stats};

    [[nodiscard]]
    auto plain_cdb_item(const std::string& root, const std::string& file)
        -> std::string;

    [[nodiscard]]
    auto tagged_cdb_item(
        const std::string& root,
        const std::string& file,
        const std::string& tag) -> std::string;

    [[nodiscard]]
    auto flip_fn_in_graph(
        db::GraphStore&    store,
        const std::string& root,
        const std::string& rel_file) -> bool;

    [[nodiscard]]
    auto commands_with_tag(
        const std::vector<cg::clang::CompileCommand>& commands,
        std::size_t                                   idx,
        const std::string& tag) -> std::vector<cg::clang::CompileCommand>;

    // "报错但 AST 完好"的良性错误索引：悬垂引用族（引用成员绑定临时
    // 对象，无旗标可压的硬错误）单独出现时 TU 照常索引（白名单拦截
    // 失败判定）——注记与计数留痕、失败类零记录、符号照常入图；与
    // 真错误混现时（未命中白名单）照常判失败（硬边界：绝不能把真
    // 失败洗成成功）。
    void benign_error_index(R& r)
    {
        namespace cc = cg::clang;
        const auto stamp =
            std::chrono::steady_clock::now().time_since_epoch().count();
        const cg::test::ScratchDir scratch{
            fs::temp_directory_path()
            / ("ccg-graph-benign-" + std::to_string(stamp))};
        const fs::path&   base = scratch.base;
        const std::string root = cg::util::norm_path(base.generic_string());
        // 悬垂引用最小形状：构造函数初始化列表把引用成员绑到字面量
        // 临时对象（-ast-dump 实测游标树完整产出，符号可提取）。
        const std::string_view dangling = "struct A {\n"
                                          "    const int& r;\n"
                                          "    A() : r(42) {}\n"
                                          "};\n"
                                          "int main() { return 0; }\n";
        scratch.put(base / "dang_ok.cpp", dangling);
        // 混合腿：同一悬垂引用形状 + 一条清单外真错误（未声明标识符）。
        scratch.put(
            base / "dang_mixed.cpp",
            "struct B {\n"
            "    const int& r;\n"
            "    B() : r(7) {}\n"
            "};\n"
            "int main() { return no_such_symbol; }\n");
        const std::string db_text =
            "[" + plain_cdb_item(root, root + "/dang_ok.cpp") + ","
            + plain_cdb_item(root, root + "/dang_mixed.cpp") + "]";
        scratch.put(base / "compile_commands.json", db_text);
        const std::string cdb = cg::util::norm_path(
            (base / "compile_commands.json").generic_string());
        std::vector<cc::CompileCommand> commands = cc::load(cdb, {});
        cg::test::check(r, commands.size() == 2, "benign error fixture loads");
        if (commands.size() != 2)
        {
            return;
        }
        db::GraphStore          store{":memory:"};
        cg::graph::IndexOptions opt;
        opt.roots = {root};
        opt.progress = false;
        opt.compile_db_path = cdb;
        const cg::graph::IndexSummary sum =
            cg::graph::Indexer{store, std::move(opt)}.run(commands);
        cg::test::check(
            r,
            sum.failed == 1,
            "only the mixed-error TU fails (the pure dangling-reference "
            "TU is indexed despite its error diagnostics)");
        cg::test::check(
            r,
            sum.benign_errored_tus == 1,
            "the benign-error counter books exactly the indexed "
            "dangling-reference TU (never a failed one)");
        cg::test::check(
            r,
            sum.benign_error_notes.size() == 1
                && sum.benign_error_notes.front().find("dang_ok.cpp")
                       != std::string::npos
                && sum.benign_error_notes.front().find(
                       "ignored 1 benign error(s) [dangling-reference-bind]")
                       != std::string::npos
                && sum.benign_error_notes.front().find(
                       "binds to a temporary object whose lifetime")
                       != std::string::npos,
            "the benign TU carries a note with the family name and the "
            "first diagnostic spelling");
        bool parse_failed = false;
        for (const auto& [name, count] : sum.failure_classes)
        {
            parse_failed = parse_failed || name == "parse-failed";
        }
        cg::test::check(
            r,
            parse_failed,
            "the mixed-error TU still books the parse-failed class "
            "(whitelist never launders a real failure)");
        // AST 完好的直接证据：悬垂引用 TU 的符号照常入图（结构体第 1
        // 行、构造函数第 3 行，行号即书写行）。
        const db::FindResult found =
            db::find_symbols(store, "A", db::SymbolFilter{}, false);
        bool struct_a = false;
        bool ctor_a = false;
        for (const db::SymbolRow& row : found.matches)
        {
            if (cg::util::norm_path(row.file)
                != cg::util::norm_path(root + "/dang_ok.cpp"))
            {
                continue;
            }
            if (row.line == 1 && row.kind == db::SymbolKind::Record)
            {
                struct_a = true;
            }
            if (row.line == 3 && row.kind == db::SymbolKind::Constructor)
            {
                ctor_a = true;
            }
        }
        cg::test::check(
            r,
            struct_a && ctor_a,
            "the dangling-reference TU's symbols are in the graph "
            "(struct A and its constructor)");
    }

    const cg::test::Registrar reg_benign_error{
        "graph.benign-error-index",
        &benign_error_index};

    // 失败残留 -> 重试翻绿的事务完整性（外键提交失败事故的回归）：
    // 上一轮全败的文件（失败记录在手、parse_status=Failed、符号已被全败
    // 清除）在本轮重试成功时，其符号与派生线索（owner 外键指向这些符号）
    // 必须同事务落库且提交不因外键失败回滚——全败清除（all_failed purge）
    // 绝不能把本 run 成功发射载荷的文件清掉，线索/站点的 owner 解析对
    // 已删除符号必须按"丢弃该行"让位而不是撞外键。四轮翻转（成功 ->
    // 注入失败 -> 摘除注入再成功 -> 再失败）钉住宏观行为。实测大库的
    // 事故发生在波式路径，同一组翻转在关波与 CCG_WAVE_SIZE=16 两臂
    // 各跑一遍，让修复 A 的账本（fb_ledger_）与关波（jobs 统计）
    // 两个对账分支都进回归。
    void failure_recovery_rounds(R& r, bool fb)
    {
        namespace cc = cg::clang;
        const cg::test::EnvScope wave_env{"CCG_WAVE_SIZE"};
        if (fb)
        {
            wave_env.set("16");
        }
        const std::string arm = fb ? "fb" : "classic";
        const auto        stamp =
            std::chrono::steady_clock::now().time_since_epoch().count();
        const cg::test::ScratchDir scratch{
            fs::temp_directory_path()
            / ("ccg-graph-fk-recovery-" + arm + "-" + std::to_string(stamp))};
        const fs::path&   base = scratch.base;
        const std::string root = cg::util::norm_path(base.generic_string());
        // 函数 + 引用局部变量：局部变量槽让分析层产出指向该函数的
        // 类型线索（owner 外键指向函数符号行——正是翻绿场景里被
        // 误清又重发射的那类符号）。
        scratch.put(
            base / "flip.cpp",
            "struct S { int v = 1; };\n"
            "int flip(int x) {\n"
            "    const S& s = S{};\n"
            "    return x + s.v;\n"
            "}\n"
            "int main() { return flip(1); }\n");
        const std::string arm_tag = "[" + arm + "] ";
        const std::string db_text =
            "[" + tagged_cdb_item(root, root + "/flip.cpp", "-DVARIANT=1")
            + "]";
        scratch.put(base / "compile_commands.json", db_text);
        const std::string cdb = cg::util::norm_path(
            (base / "compile_commands.json").generic_string());
        std::vector<cc::CompileCommand> commands = cc::load(cdb, {});
        cg::test::check(
            r,
            commands.size() == 1,
            arm_tag + "recovery fixture loads one command");
        if (commands.size() != 1)
        {
            return;
        }
        db::GraphStore          store{":memory:"};
        cg::graph::IndexOptions opt;
        opt.roots = {root};
        opt.progress = false;
        opt.compile_db_path = cdb;
        // 轮 1：正常成功——函数符号入图。
        const cg::graph::IndexSummary first =
            run_index_commands(store, opt, commands);
        cg::test::check(r, first.failed == 0, arm_tag + "first run is clean");
        cg::test::check(
            r,
            flip_fn_in_graph(store, root, "flip.cpp"),
            arm_tag + "the flip function is in the graph after the clean run");

        // 轮 2：换 argv（新摘要必然重试）+ 注入失败——文件全败，符号
        // 被全败清除（合法语义），失败记录落库。
        std::vector<cc::CompileCommand> failing = commands;
        failing[0].argv.push_back("-DFAILING=1");
        failing[0].preordained_failure =
            "parse-failed: fk-recovery probe entry failure";
        const cg::graph::IndexSummary second =
            run_index_commands(store, opt, failing);
        cg::test::check(
            r,
            second.failed == 1,
            arm_tag + "second run fails the single entry");
        cg::test::check(
            r,
            !flip_fn_in_graph(store, root, "flip.cpp"),
            arm_tag + "the all-failed purge clears the file's symbols");

        // 轮 3：再换 argv（绕开"世界未变则跳过"）摘除注入——失败残留
        // 的文件重试翻绿：符号 + 指向它们的类型线索同事务落库，提交
        // 不得因外键失败回滚（翻绿前库内该文件零符号行、零线索行，
        // 全是新插行——fk-commit-failure-dig 案的触发形状）。
        std::vector<cc::CompileCommand> recovered = commands;
        recovered[0].argv.push_back("-DRECOVERED=1");
        const cg::graph::IndexSummary third =
            run_index_commands(store, opt, recovered);
        cg::test::check(
            r,
            third.failed == 0 && third.benign_errored_tus == 0,
            arm_tag + "third run re-indexes the recovered entry cleanly");
        cg::test::check(
            r,
            flip_fn_in_graph(store, root, "flip.cpp"),
            arm_tag + "the recovered entry's symbols survive the commit");
        cg::test::check(
            r,
            db::duplicate_symbol_keys(store) == 0
                && db::duplicate_edge_sites(store) == 0,
            arm_tag + "recovery leaves no duplicate rows");
        cg::test::check(
            r,
            store.symbol_exists(1) && !store.symbol_exists(1'000'000'000),
            arm_tag + "symbol_exists distinguishes present from absent rows");

        // 轮 4：再次全败（失败记录的 attempts 递增、符号再次清除）——
        // 翻转循环双向都稳定。
        std::vector<cc::CompileCommand> failing2 = recovered;
        failing2[0].argv.push_back("-DFAILING2=1");
        failing2[0].preordained_failure =
            "parse-failed: fk-recovery probe second failure";
        const cg::graph::IndexSummary fourth =
            run_index_commands(store, opt, failing2);
        cg::test::check(
            r,
            fourth.failed == 1 && !flip_fn_in_graph(store, root, "flip.cpp"),
            arm_tag + "a second all-failed round clears symbols again");
    }

    void failure_recovery_keeps_emitted_symbols(R& r)
    {
        failure_recovery_rounds(r, false);
        failure_recovery_rounds(r, true);
    }

    const cg::test::Registrar reg_failure_recovery{
        "graph.failure-recovery-keeps-emitted-symbols",
        &failure_recovery_keeps_emitted_symbols};

    // 实测大库事故的回归形状：failure_skip 计划（失败记录在手、世界未
    // 变）在计划段统计冻结成 all_failed_fids 之后，若被邻居文件的改写
    // 拉进解析范围并重解析成功，提交段必须以发射事实跳过对它的全败清
    // 除，否则刚发射的符号与指向它们的类型线索同事务内被删，提交以外
    // 键失败整轮回滚（或符号静默丢失）。解析范围封死于包含闭包与配置
    // 变更之后，邻居文件改写（本例摘掉同名孪生之一）拉不动它——本用例
    // 按代码次序钉住这条事故链的两端：a 保持 failure_skip、符号保持清
    // 除、失败行保留，提交不回滚，而真正的全败清除照常工作。上一条回
    // 归的四轮翻转走的是"新摘要 -> 初始解析成功 -> 计划段统计正确"的
    // 路径，对这里的对账拦截分支零区分力。同样关波/波式两臂各跑一遍。
    void neighbor_rewrite_parse_scope_closed_rounds(R& r, bool fb)
    {
        namespace cc = cg::clang;
        const cg::test::EnvScope wave_env{"CCG_WAVE_SIZE"};
        if (fb)
        {
            wave_env.set("16");
        }
        const std::string arm = fb ? "fb" : "classic";
        const std::string arm_tag = "[" + arm + "] ";
        const auto        stamp =
            std::chrono::steady_clock::now().time_since_epoch().count();
        const cg::test::ScratchDir scratch{
            fs::temp_directory_path()
            / ("ccg-graph-neighbor-rewrite-" + arm + "-"
               + std::to_string(stamp))};
        const fs::path&   base = scratch.base;
        const std::string root = cg::util::norm_path(base.generic_string());
        // a.cpp：翻绿主角（函数 + 局部变量引用，供分析层产出指向函数
        // 的类型线索——owner 外键正是事故中先被删后引用的那类符号）。
        scratch.put(
            base / "a.cpp",
            "struct S { int v = 1; };\n"
            "int flip(int x) {\n"
            "    const S& s = S{};\n"
            "    return x + s.v;\n"
            "}\n"
            "int main() { return flip(1); }\n");
        // x.cpp / y.cpp：同名 internal-linkage 孪生。轮 3 重写 y.cpp 摘
        // 掉其孪生（名字 twin 从 2 候选变 1）；解析范围封死于包含闭包
        // 与配置变更，存量文件不进陈旧闭包种子集，a 的 failure_skip 计
        // 划不得因此被拉进解析范围重解析。
        scratch.put(
            base / "x.cpp",
            "static int twin() { return 1; }\n"
            "int use_x() { return twin(); }\n");
        scratch.put(
            base / "y.cpp",
            "static int twin() { return 2; }\n"
            "int use_y() { return twin(); }\n");
        const std::string db_text =
            "[" + tagged_cdb_item(root, root + "/a.cpp", "-DA=1") + ","
            + tagged_cdb_item(root, root + "/x.cpp", "-DX=1") + ","
            + tagged_cdb_item(root, root + "/y.cpp", "-DY=1") + "]";
        scratch.put(base / "compile_commands.json", db_text);
        const std::string cdb = cg::util::norm_path(
            (base / "compile_commands.json").generic_string());
        std::vector<cc::CompileCommand> commands = cc::load(cdb, {});
        cg::test::check(
            r,
            commands.size() == 3,
            arm_tag + "neighbor-rewrite fixture loads three commands");
        if (commands.size() != 3)
        {
            return;
        }
        db::GraphStore          store{":memory:"};
        cg::graph::IndexOptions opt;
        opt.roots = {root};
        opt.progress = false;
        opt.compile_db_path = cdb;
        // 轮 1：三条目全部干净成功。
        const cg::graph::IndexSummary first =
            run_index_commands(store, opt, commands);
        cg::test::check(r, first.failed == 0, arm_tag + "first run is clean");
        cg::test::check(
            r,
            flip_fn_in_graph(store, root, "a.cpp"),
            arm_tag + "flip is in the graph after the clean run");
        // 轮 2：a 换摘要注入失败（世界其余未动）——a 全败、符号被合法
        // 清除、失败记录落库；摘要 A=2 同步获得指纹行（失败条目也写
        // 指纹），下一轮才能走 failure_skip 分支。
        std::vector<cc::CompileCommand> failing =
            commands_with_tag(commands, 0, "-DA=2");
        failing[0].preordained_failure =
            "parse-failed: neighbor-rewrite probe entry failure";
        const cg::graph::IndexSummary second =
            run_index_commands(store, opt, failing);
        cg::test::check(
            r,
            second.failed == 1,
            arm_tag + "second run fails the flip entry only");
        cg::test::check(
            r,
            !flip_fn_in_graph(store, root, "a.cpp"),
            arm_tag + "the all-failed purge clears flip's symbols");
        // 轮 3：a 以与失败记录完全相同的摘要 A=2 再次出现、注入摘除
        // （世界对 a 未变 -> failure_skip）；y.cpp 改写摘掉其孪生（y 重
        // 解析 -> doomed 含 y::twin）。解析范围=包含闭包∪配置变更，
        // 邻居文件的改写与清除无权把 a 塞进解析范围——a 保持
        // failure_skip，其符号保持清除、失败行保留，重试由摘要变化驱
        // 动。提交事务整体不得因外键回滚。
        scratch.put(base / "y.cpp", "int other() { return 3; }\n");
        std::vector<cc::CompileCommand> retried = failing;
        retried[0].preordained_failure.clear();
        bool committed = true;
        try
        {
            (void)run_index_commands(store, opt, retried);
        }
        catch (const std::exception&)
        {
            committed = false;
        }
        cg::test::check(
            r,
            committed,
            arm_tag
                + "the commit after the neighbor rewrite survives without "
                  "a foreign-key rollback");
        cg::test::check(
            r,
            !flip_fn_in_graph(store, root, "a.cpp"),
            arm_tag
                + "the neighbor rewrite does not pull the failure_skip "
                  "entry into the parse scope");
        cg::test::check(
            r,
            !db::all_failures(store).empty(),
            arm_tag + "the failure row survives until the digest changes");
        //   再换摘要注入失败——合法全败清除必须照常工作（防线不
        // 得过度保护）。
        std::vector<cc::CompileCommand> failing2 =
            commands_with_tag(commands, 0, "-DA=3");
        failing2[0].preordained_failure =
            "parse-failed: neighbor-rewrite probe second failure";
        const cg::graph::IndexSummary fourth =
            run_index_commands(store, opt, failing2);
        cg::test::check(
            r,
            fourth.failed == 1 && !flip_fn_in_graph(store, root, "a.cpp"),
            arm_tag + "a genuinely all-failed round still purges symbols");
    }

    void neighbor_rewrite_keeps_parse_scope_closed(R& r)
    {
        neighbor_rewrite_parse_scope_closed_rounds(r, false);
        neighbor_rewrite_parse_scope_closed_rounds(r, true);
    }

    const cg::test::Registrar reg_neighbor_rewrite_scope{
        "graph.neighbor-rewrite-keeps-parse-scope-closed",
        &neighbor_rewrite_keeps_parse_scope_closed};

    /** @brief 按指定编译器与标准开关拼装 compile_commands 条目 JSON 文本。 */
    [[nodiscard]]
    auto lang_cdb_item(
        const std::string&                root,
        const std::string&                file,
        std::string_view                  compiler,
        std::string_view                  std_flag,
        std::span<const std::string_view> extra_args = {}) -> std::string
    {
        std::string out = "{\"directory\":" + q(root) + ",\"file\":" + q(file)
                          + ",\"arguments\":[\"" + std::string{compiler}
                          + "\",\"-I\"," + q(root) + ",\""
                          + std::string{std_flag} + "\"";
        for (const std::string_view arg : extra_args)
        {
            out += "," + q(std::string{arg});
        }
        out += ",\"-c\"," + q(file) + "]}";
        return out;
    }

    /** @brief 基于 lang_cdb_item 拼装带额外外部头目录的多文件
     * compile_commands。 */
    [[nodiscard]]
    auto ext_inc_cdb_json(
        const std::string&                proj_root,
        const std::string&                ext_inc,
        std::span<const std::string_view> rel_files) -> std::string
    {
        const std::array<std::string_view, 2> extra{"-I", ext_inc};
        std::string                           out = "[";
        for (std::size_t i = 0; i < rel_files.size(); ++i)
        {
            if (i > 0)
            {
                out += ",";
            }
            out += lang_cdb_item(
                proj_root,
                proj_root + "/" + std::string{rel_files[i]},
                "c++",
                "-std=c++23",
                extra);
        }
        out += "]";
        return out;
    }

    /// compile_commands 条目的 JSON 文本（clang++ 直调形态，无附加旗标）。
    [[nodiscard]]
    auto plain_cdb_item(const std::string& root, const std::string& file)
        -> std::string
    {
        return lang_cdb_item(root, file, "clang++", "-std=c++20");
    }

    /// compile_commands 条目的 JSON 文本（尾部追加变体标签旗标）。
    [[nodiscard]]
    auto tagged_cdb_item(
        const std::string& root,
        const std::string& file,
        const std::string& tag) -> std::string
    {
        return "{\"directory\":" + q(root) + ",\"file\":" + q(file)
               + ",\"arguments\":[\"clang++\",\"-I\"," + q(root)
               + ",\"-std=c++20\",\"-c\"," + q(file) + ",\"" + tag + "\"]}";
    }

    /// flip 函数是否在指定文件行上（全败清除/翻绿的观测面）。
    [[nodiscard]]
    auto flip_fn_in_graph(
        db::GraphStore&    store,
        const std::string& root,
        const std::string& rel_file) -> bool
    {
        const db::FindResult found =
            db::find_symbols(store, "flip", db::SymbolFilter{}, false);
        for (const db::SymbolRow& row : found.matches)
        {
            if (cg::util::norm_path(row.file)
                    == cg::util::norm_path(root + "/" + rel_file)
                && row.kind == db::SymbolKind::Function)
            {
                return true;
            }
        }
        return false;
    }

    /// 命令表副本的第 idx 条追加一个旗标（换摘要重试的载体）。
    [[nodiscard]]
    auto commands_with_tag(
        const std::vector<cg::clang::CompileCommand>& commands,
        std::size_t                                   idx,
        const std::string& tag) -> std::vector<cg::clang::CompileCommand>
    {
        std::vector<cg::clang::CompileCommand> cmds = commands;
        cmds[idx].argv.push_back(tag);
        return cmds;
    }

    /// 拼写到良性错误家族的判定直连。
    [[nodiscard]]
    auto family_of_spelling(std::string_view spelling) -> std::string
    {
        return std::string{
            cg::graph::detail::benign_error_family_of(std::string{spelling})};
    }

    /// 合成诊断对象（不经编译的判定层输入）。
    [[nodiscard]]
    auto make_diag(
        std::string_view        spelling,
        unsigned                line,
        const std::string&      file,
        cg::clang::DiagSeverity sev) -> cg::clang::Diagnostic
    {
        namespace cc = cg::clang;
        cc::Diagnostic d;
        d.severity = sev;
        d.spelling = std::string{spelling};
        d.location.file = file;
        d.location.line = line;
        return d;
    }

    // 良性白名单扩容的判定层单测（拼写面）：逐家族的拼写命中（正例
    // 文本取自真实编译器错误形态）与清单外反例（含硬否决的重载决议
    // 失败主形态与实体级二义拼写）。诊断对象全部合成，不经编译。
    void benign_whitelist_spelling_hits(R& r)
    {
        // 正例：拼写取自各家族真实错误形态的诊断文本。
        const std::pair<std::string_view, std::string_view> hits[] = {
            {"reference member '_callback' binds to a temporary object whose "
             "lifetime is shorter than the lifetime of the member",
             "dangling-reference-bind"},
            {"cannot initialize a parameter of type 'BSTR' (aka 'wchar_t *') "
             "with an rvalue of type 'const wchar_t *'",
             "const-char-ptr-drop"},
            {"cannot initialize a parameter of type 'TxtPtr' (aka 'char *') "
             "with an lvalue of type 'const char[2]'",
             "const-char-ptr-drop"},
            {"cannot initialize a parameter of type 'TxtPtr' (aka 'char *') "
             "with an rvalue of type 'const char *'",
             "const-char-ptr-drop"},
            // 形状钉子（合成文本）：家族只认形状不认类型名——任意名
            // 字的别名（aka 展开为字符指针）与裸字符指针（无 aka）各
            // 自命中。
            {"cannot initialize a parameter of type 'MyStr' (aka 'char *') "
             "with an rvalue of type 'const char *'",
             "const-char-ptr-drop"},
            {"cannot initialize a parameter of type 'char *' with an rvalue "
             "of type 'const char *'",
             "const-char-ptr-drop"},
            {"cannot initialize a parameter of type 'wchar_t *' with an "
             "lvalue of type 'const wchar_t[4]'",
             "const-char-ptr-drop"},
            {"reinterpret_cast from rvalue to reference type 'const int64_t "
             "&' (aka 'const long long &')",
             "rvalue-reinterpret-cast"},
            {"non-const lvalue reference to type 'demo::Widget' cannot "
             "bind to a temporary of type 'demo::Widget'",
             "nonconst-lvalue-ref-bind-temp"},
            {"missing 'template' keyword prior to dependent template name "
             "'From'",
             "missing-template-keyword"},
            {"conversion from 'const LONG' (aka 'const long') to 'Value' is "
             "ambiguous",
             "expr-conversion-ambiguous"},
            {"reference to 'byte' is ambiguous", "byte-name-ambiguous"},
            {"template specialization requires 'template<>'",
             "template-spec-introducer"},
            {"'selectany' can only be applied to data items with external "
             "linkage",
             "selectany-data-item"},
            {"value of type 'winrt::Windows::UI::Notifications::"
             "ToastTemplateType' is not implicitly convertible to 'int'",
             "enum-init-implicit-convert"},
            {"no viable conversion from 'CW2A' (aka 'CW2AEX<>') to "
             "'Json::Value'",
             "no-viable-conversion"},
            {"no viable conversion from '_bstr_t' to 'CAtlString'",
             "no-viable-conversion"},
            {"no viable conversion from 'CStringT<wchar_t, StrTraitMFC_DLL<"
             "wchar_t>>' to 'const std::wstring'",
             "no-viable-conversion"},
            {"illegal character encoding in string literal",
             "illegal-encoding-literal"},
        };
        for (const auto& [spelling, family] : hits)
        {
            cg::test::check(
                r,
                family_of_spelling(spelling) == family,
                std::format("whitelist hit: '{}' -> {}", spelling, family));
        }
        // 反例：清单外拼写必须全部未命中。硬否决边界（重载决议失败的
        // for-call-to 主形态与成员形态）与实体级二义（reference to 'X'
        // is ambiguous——除 byte 特异拼写外）都在此列。
        const std::string_view misses[] = {
            "no matching function for call to 'set'",
            "no matching function for call to 'AppendAll'",
            "no matching member function for call to 'SetToolTip'",
            "no matching constructor for initialization of 'std::string'",
            "redefinition of enumerator 'A'",
            "use of undeclared identifier 'no_such_symbol'",
            "expected ';' at end of declaration list",
            "cannot initialize a parameter of type 'int' with an rvalue of "
            "type 'std::string'",
            "cannot initialize a parameter of type 'BSTR' (aka 'wchar_t *') "
            "with an rvalue of type 'int'",
            // 形状反例（合成文本）：别名 aka 展开不是字符指针（int *）
            // 时，措辞骨架与来源全同也不得命中——钉死"形状而非措辞"。
            "cannot initialize a parameter of type 'Foo' (aka 'int *') "
            "with an rvalue of type 'const char *'",
            "reference to 'S' is ambiguous",
            "use of overloaded operator '=' is ambiguous (with operand types "
            "'CRect' and 'void')",
            "member 'm' found in multiple base classes of different types",
            "source file is not valid UTF-8",
        };
        for (const std::string_view spelling : misses)
        {
            cg::test::check(
                r,
                family_of_spelling(spelling).empty(),
                std::format("whitelist miss preserved: '{}'", spelling));
        }
    }

    // 良性白名单扩容的判定层单测（批护栏面）：宽签名家族护栏（全错
    // 同形态/条数上限/一行多错/类型定义行/Fatal 伴生）与多家族混批
    // 的注记汇总。诊断对象全部合成，不经编译。
    void benign_whitelist_batch_gates(R& r)
    {
        namespace cc = cg::clang;
        const cc::DiagSeverity err = cc::DiagSeverity::Error;
        const std::string      a = "file_a.cpp";
        const std::string      b = "file_b.cpp";
        // 供"文件必须真实存在"护栏正例使用的临时目录与多行夹具。
        const auto stamp =
            std::chrono::steady_clock::now().time_since_epoch().count();
        const fs::path  base = fs::temp_directory_path()
                               / ("ccg-benign-sniff-" + std::to_string(stamp));
        std::error_code ec;
        (void)fs::remove_all(base, ec);
        fs::create_directories(base, ec);
        // 转换二义族三闸门。
        std::vector<cc::Diagnostic> six;
        for (unsigned line = 73; line <= 78; ++line)
        {
            six.push_back(make_diag(
                "conversion from 'const LONG' (aka 'const long') to "
                "'Value' is ambiguous",
                line,
                a,
                err));
        }
        cg::test::check(
            r,
            cg::graph::detail::all_errors_benign(six),
            "six conversion-ambiguity errors (same shape) are "
            "benign");
        std::vector<cc::Diagnostic> seventeen = six;
        for (unsigned line = 79; line <= 89; ++line)
        {
            seventeen.push_back(make_diag(
                "conversion from 'const LONG' (aka 'const long') to "
                "'Value' is ambiguous",
                line,
                a,
                err));
        }
        cg::test::check(
            r,
            !cg::graph::detail::all_errors_benign(seventeen),
            "17 conversion-ambiguity errors exceed the per-TU cap (16)");
        std::vector<cc::Diagnostic> solo_mix = six;
        solo_mix.push_back(make_diag(
            "reference member '_callback' binds to a temporary object "
            "whose lifetime is shorter than the lifetime of the member",
            512,
            a,
            err));
        cg::test::check(
            r,
            !cg::graph::detail::all_errors_benign(solo_mix),
            "conversion-ambiguity family requires all errors to share its "
            "spelling (solo gate rejects the mixed TU)");
        // 无可行转换族五重护栏（TU 有效由分类器前置门承担，其余四条
        // 在此验证）。定位文件必须真实存在：类型定义行护栏对读不到
        // 的文件按存疑拒绝（保守方向），正例因此用真实夹具。
        const fs::path lines = base / "lines.cpp";
        {
            std::ofstream out{lines, std::ios::binary};
            for (unsigned n = 1; n <= 120; ++n)
            {
                out << "int v" << n << " = f();\n";
            }
        }
        const std::string lines_path =
            cg::util::norm_path(lines.generic_string());
        std::vector<cc::Diagnostic> two_viable{
            make_diag(
                "no viable conversion from 'CAtlString' to 'std::wstring'",
                54,
                lines_path,
                err),
            make_diag(
                "no viable conversion from 'CAtlString' to 'std::wstring'",
                91,
                lines_path,
                err)};
        cg::test::check(
            r,
            cg::graph::detail::all_errors_benign(two_viable),
            "two point-wise no-viable-conversion errors on distinct lines "
            "are benign");
        std::vector<cc::Diagnostic> same_line{
            make_diag(
                "no viable conversion from 'CAtlString' to 'std::wstring'",
                54,
                lines_path,
                err),
            make_diag(
                "no viable conversion from 'CAtlString' to 'std::wstring'",
                54,
                lines_path,
                err)};
        cg::test::check(
            r,
            !cg::graph::detail::all_errors_benign(same_line),
            "two no-viable-conversion errors on one line read as statement "
            "collapse, not point-wise recovery");
        std::vector<cc::Diagnostic> eleven;
        for (unsigned line = 100; line < 111; ++line)
        {
            eleven.push_back(make_diag(
                "no viable conversion from 'CW2A' to 'std::string'",
                line,
                lines_path,
                err));
        }
        cg::test::check(
            r,
            !cg::graph::detail::all_errors_benign(eleven),
            "11 no-viable-conversion errors exceed the per-TU cap (10)");
        std::vector<cc::Diagnostic> with_fatal = two_viable;
        with_fatal.push_back(make_diag(
            "too many errors emitted, stopping now",
            0,
            "",
            cc::DiagSeverity::Fatal));
        cg::test::check(
            r,
            !cg::graph::detail::all_errors_benign(with_fatal),
            "a Fatal-severity companion (error storm / include abort) never "
            "qualifies as benign");
        cg::test::check(
            r,
            !cg::graph::detail::all_errors_benign({}),
            "an empty diagnostic list takes the normal success path (no "
            "benign note)");
        // 类型定义行护栏：真实临时文件（错误行行首 token 是类型定义
        // 关键字即拒；定位缺失按存疑拒）。目录 base 已在护栏段建好。
        const fs::path sniff = base / "sniff.cpp";
        {
            std::ofstream out{sniff, std::ios::binary};
            out << "int a = f();\r\n"
                << "struct S { int x; };\r\n"
                << "enum class E { A = other(); };\r\n"
                << "int b = g();\r\n";
        }
        const std::string sniff_path =
            cg::util::norm_path(sniff.generic_string());
        cg::test::check(
            r,
            cg::graph::detail::all_errors_benign({make_diag(
                "no viable conversion from 'CAtlString' to "
                "'std::wstring'",
                1,
                sniff_path,
                err)}),
            "a no-viable-conversion error on an expression line passes the "
            "type-definition-line gate");
        cg::test::check(
            r,
            !cg::graph::detail::all_errors_benign({make_diag(
                "no viable conversion from 'CAtlString' to "
                "'std::wstring'",
                2,
                sniff_path,
                err)}),
            "a no-viable-conversion error on a struct definition line is "
            "rejected (entity-level damage shape)");
        cg::test::check(
            r,
            !cg::graph::detail::all_errors_benign({make_diag(
                "no viable conversion from 'CAtlString' to "
                "'std::wstring'",
                3,
                sniff_path,
                err)}),
            "a no-viable-conversion error on an enum definition line is "
            "rejected");
        cg::test::check(
            r,
            !cg::graph::detail::all_errors_benign({make_diag(
                "no viable conversion from 'CAtlString' to "
                "'std::wstring'",
                9,
                sniff_path,
                err)}),
            "an out-of-range line is treated as unverifiable and rejected");
        cg::test::check(
            r,
            !cg::graph::detail::all_errors_benign({make_diag(
                "no viable conversion from 'CAtlString' to "
                "'std::wstring'",
                1,
                (base / "missing.cpp").generic_string(),
                err)}),
            "an unreadable location file is treated as unverifiable and "
            "rejected");
        (void)fs::remove_all(base, ec);
        // 多家族混批：全部命中白名单的窄签名家族自由组合；注记汇总
        // 按首现序去重点名每个家族。
        const std::vector<cc::Diagnostic> mixed{
            make_diag(
                "reinterpret_cast from rvalue to reference type 'const "
                "int64_t &' (aka 'const long long &')",
                6664,
                b,
                err),
            make_diag(
                "non-const lvalue reference to type 'demo::Widget' "
                "cannot bind to a temporary of type 'demo::Widget'",
                80,
                b,
                err),
            make_diag(
                "reinterpret_cast from rvalue to reference type 'const "
                "int64_t &' (aka 'const long long &')",
                6665,
                b,
                err)};
        cg::test::check(
            r,
            cg::graph::detail::all_errors_benign(mixed),
            "narrow-signature families combine freely when every error is "
            "whitelisted");
        cg::test::check(
            r,
            cg::graph::detail::benign_error_family_summary(mixed)
                == "rvalue-reinterpret-cast, nonconst-lvalue-ref-bind-temp",
            "the family summary names each family once in first-seen "
            "order");
    }

    const cg::test::Registrar reg_benign_spellings{
        "graph.benign-whitelist-spelling-hits",
        &benign_whitelist_spelling_hits};
    const cg::test::Registrar reg_benign_gates{
        "graph.benign-whitelist-batch-gates",
        &benign_whitelist_batch_gates};

    // 第二家族的端到端：右值 reinterpret_cast 与非 const 左值引用绑
    // 临时在同一 TU 混批（全部命中白名单）→ TU 照常索引，注记完整
    // 点名两个家族；既有悬垂族端到端（benign-error-index）不受影响。
    void benign_error_second_family(R& r)
    {
        namespace cc = cg::clang;
        const auto stamp =
            std::chrono::steady_clock::now().time_since_epoch().count();
        const cg::test::ScratchDir scratch{
            fs::temp_directory_path()
            / ("ccg-graph-benign2-" + std::to_string(stamp))};
        const fs::path&   base = scratch.base;
        const std::string root = cg::util::norm_path(base.generic_string());
        scratch.put(
            base / "mix_ok.cpp",
            "#include <string>\n"
            "int main()\n"
            "{\n"
            "    auto& s = std::string(\"x\");\n"
            "    (void)s;\n"
            "    const int& r = reinterpret_cast<const int&>(42);\n"
            "    (void)r;\n"
            "    return 0;\n"
            "}\n");
        const std::string db_text =
            "[" + plain_cdb_item(root, root + "/mix_ok.cpp") + "]";
        scratch.put(base / "compile_commands.json", db_text);
        const std::string cdb = cg::util::norm_path(
            (base / "compile_commands.json").generic_string());
        std::vector<cc::CompileCommand> commands = cc::load(cdb, {});
        cg::test::check(r, commands.size() == 1, "second-family fixture loads");
        if (commands.size() != 1)
        {
            return;
        }
        db::GraphStore          store{":memory:"};
        cg::graph::IndexOptions opt;
        opt.roots = {root};
        opt.progress = false;
        opt.compile_db_path = cdb;
        const cg::graph::IndexSummary sum =
            cg::graph::Indexer{store, std::move(opt)}.run(commands);
        cg::test::check(
            r,
            sum.failed == 0,
            "the mixed two-family TU (every error whitelisted) indexes "
            "successfully");
        cg::test::check(
            r,
            sum.benign_errored_tus == 1,
            "the benign counter books the mixed-family TU");
        cg::test::check(
            r,
            sum.benign_error_notes.size() == 1
                && sum.benign_error_notes.front().find(
                       "ignored 2 benign error(s) "
                       "[nonconst-lvalue-ref-bind-temp, "
                       "rvalue-reinterpret-cast]")
                       != std::string::npos
                && sum.benign_error_notes.front().find(
                       "cannot bind to a temporary")
                       != std::string::npos,
            "the note names both families in diagnostic order and quotes "
            "the first spelling");
        bool                 main_indexed = false;
        const db::FindResult found =
            db::find_symbols(store, "main", db::SymbolFilter{}, false);
        for (const db::SymbolRow& row : found.matches)
        {
            if (cg::util::norm_path(row.file)
                == cg::util::norm_path(root + "/mix_ok.cpp"))
            {
                main_indexed = true;
            }
        }
        cg::test::check(
            r,
            main_indexed,
            "the mixed-family TU's symbols are in the graph");
    }

    const cg::test::Registrar reg_benign_second_family{
        "graph.benign-error-second-family",
        &benign_error_second_family};
    const cg::test::Registrar reg_failure_fp{
        "graph.failure-fingerprint",
        &failure_fingerprint_gating};
    const cg::test::Registrar reg_failure_deps{
        "graph.failure-deps-retention",
        &failure_deps_retention};
    const cg::test::Registrar reg_failure_backoff{
        "graph.failure-backoff",
        &failure_transient_backoff};
    const cg::test::Registrar reg_index{"graph.index", &index_and_resolve};
    const cg::test::Registrar reg_tier1{
        "graph.tier1_scan_imports",
        &tier1_scan_imports_of_degraded_tus};
    const cg::test::Registrar reg_engine_faults{
        "graph.engine_fault_classes",
        &engine_fault_classes};
    const cg::test::Registrar reg_incremental{
        "graph.incremental",
        &incremental_replacement};
    const cg::test::Registrar reg_traverse{"graph.traverse", &traverse_walks};
    const cg::test::Registrar reg_persist{
        "graph.persistence",
        &file_db_persistence};
    const cg::test::Registrar reg_summary_merge{
        "graph.summary-merge-round",
        &summary_merge_round};
    const cg::test::Registrar reg_pool{
        "graph.pool-determinism",
        &parallel_pool_determinism};
    const cg::test::Registrar reg_uses_impact{
        "graph.uses-impact",
        &uses_record_impact};
    const cg::test::Registrar reg_family{"graph.family-merge", &family_merge};
    const cg::test::Registrar reg_ilink{
        "graph.internal-linkage",
        &internal_linkage_twins};
    const cg::test::Registrar reg_risk{"graph.risk-bands", &risk_bands};
    const cg::test::Registrar reg_changes{"graph.changes", &changes_walk};
    const cg::test::Registrar reg_cycles{"graph.cycles", &include_cycles_scc};

    /// 模块聚合结果是否含指定模块。
    [[nodiscard]]
    auto module_graph_has(
        const cg::graph::ModuleGraph& mg,
        const std::string&            m) -> bool
    {
        return std::ranges::find(mg.modules, m) != mg.modules.end();
    }

    // ccg graph 的数据面：调用闭包（BFS 最短深度、交叉边保留、截断诚实位）
    // 与模块级聚合（文件词干标签、同文件不出图、min-weight 过滤但计数从
    // 不被过滤截断）。
    void graph_export(R& r)
    {
        cg::test::check(
            r,
            cg::graph::module_label_of("src/cli/cli.parse.ixx") == "cli.parse"
                && cg::graph::module_label_of("a/b/util.h") == "util",
            "module label is the defining file's stem");

        db::GraphStore store{":memory:"};
        make_indexer(store, false).run(load_commands());
        const cg::db::SymId main_id = find_one(store, "main", r, "main");
        if (!main_id)
        {
            return;
        }

        const cg::graph::CallClosure c2 =
            cg::graph::call_closure(store, main_id, 2);
        std::unordered_set<cg::db::SymId> ids;
        for (const cg::graph::CallNode& n : c2.nodes)
        {
            ids.insert(n.id);
        }
        int                depth0 = 0;
        std::optional<int> render_all_depth;
        std::optional<int> area_all_depth;
        for (const cg::graph::CallNode& n : c2.nodes)
        {
            depth0 += n.depth == 0 ? 1 : 0;
            const std::string name = name_of(store, n.id);
            if (name == "app::render_all")
            {
                render_all_depth = n.depth;
            }
            if (name == "app::area_all")
            {
                area_all_depth = n.depth;
            }
        }
        cg::test::check(
            r,
            depth0 == 1,
            "closure carries exactly one depth-0 entry");
        cg::test::check(
            r,
            render_all_depth == 1 && area_all_depth == 2,
            "BFS shortest depths: render_all at 1, area_all at 2");
        cg::test::check(
            r,
            c2.truncated,
            "depth 2 caps a still-growing frontier (area_all fans onward)");
        bool ends_inside = !c2.edges.empty();
        bool entry_edge = false;
        for (const cg::graph::CallClosureEdge& e : c2.edges)
        {
            ends_inside =
                ends_inside && ids.contains(e.src) && ids.contains(e.dst);
            entry_edge = entry_edge || e.src == main_id;
        }
        cg::test::check(
            r,
            ends_inside,
            "every closure edge keeps both ends in the node set");
        cg::test::check(r, entry_edge, "the entry's out-edges are present");

        const cg::graph::CallClosure c6 =
            cg::graph::call_closure(store, main_id, 6);
        bool has_pi = false;
        for (const cg::graph::CallNode& n : c6.nodes)
        {
            has_pi = has_pi || name_of(store, n.id) == "shape::pi";
        }
        cg::test::check(
            r,
            has_pi && !c6.truncated,
            "depth 6 reaches shape::pi and the frontier rests");

        const cg::graph::CallClosure c0 =
            cg::graph::call_closure(store, main_id, 0);
        bool c0_has_pi = false;
        for (const cg::graph::CallNode& n : c0.nodes)
        {
            c0_has_pi = c0_has_pi || name_of(store, n.id) == "shape::pi";
        }
        cg::test::check(
            r,
            c0_has_pi && !c0.truncated && c0.nodes.size() >= c6.nodes.size(),
            "depth 0 = unlimited: full closure, never truncated");

        const cg::graph::ModuleGraph mg = cg::graph::module_graph(store, "", 1);
        cg::test::check(
            r,
            module_graph_has(mg, "main") && module_graph_has(mg, "canvas")
                && module_graph_has(mg, "circle")
                && module_graph_has(mg, "tmpl"),
            "module aggregation groups symbols by file stem");
        bool canvas_to_circle = false;
        bool self_loop_free = true;
        for (const cg::graph::ModuleGraphEdge& e : mg.edges)
        {
            self_loop_free = self_loop_free && e.from != e.to;
            canvas_to_circle =
                canvas_to_circle || (e.from == "canvas" && e.to == "circle");
        }
        cg::test::check(
            r,
            canvas_to_circle && self_loop_free,
            "cross-module aggregate edge exists, same-file calls stay out");
        cg::test::check(
            r,
            std::ranges::is_sorted(
                mg.edges,
                [](const cg::graph::ModuleGraphEdge& a,
                   const cg::graph::ModuleGraphEdge& b)
                { return a.from != b.from ? a.from < b.from : a.to < b.to; }),
            "module edges arrive deterministically sorted");

        const cg::graph::ModuleGraph filtered =
            cg::graph::module_graph(store, "", 100000);
        cg::test::check(
            r,
            filtered.edges.empty() && filtered.modules.empty()
                && filtered.edges_total > 0,
            "min-weight prunes edges and nodes, never the totals");

        const cg::graph::ModuleGraph scoped =
            cg::graph::module_graph(store, "circle", 1);
        cg::test::check(
            r,
            scoped.edges.empty(),
            "a single-file scope has no cross-module aggregate");
    }
    const cg::test::Registrar reg_graph_export{"graph.export", &graph_export};

    /**
     * @brief 构造 C 源文件的 compile_commands 条目文本（clang -std=c11）。
     */
    [[nodiscard]]
    auto c_cdb_item(const std::string& root_dir, const std::string& file)
        -> std::string
    {
        return lang_cdb_item(root_dir, file, "clang", "-std=c11");
    }

    /** @brief 按给定前缀与单调时钟戳构造隔离的临时工作目录。 */
    [[nodiscard]]
    auto make_temp_scratch(std::string_view prefix) -> cg::test::ScratchDir
    {
        const auto stamp =
            std::chrono::steady_clock::now().time_since_epoch().count();
        return cg::test::ScratchDir{
            fs::temp_directory_path()
            / (std::string{prefix} + std::to_string(stamp))};
    }

    /** @brief 判定边集中是否存在 src -> dst 的 1.0 精确调用边。 */
    [[nodiscard]]
    auto has_exact_call(
        const std::vector<db::EdgeRow>& edges,
        db::SymId                       src,
        db::SymId                       dst) -> bool
    {
        for (const db::EdgeRow& e : edges)
        {
            if (e.type == db::EdgeType::Calls && e.src == src && e.dst == dst
                && e.confidence == 1.0)
            {
                return true;
            }
        }
        return false;
    }

    /**
     * @brief 加载编译数据库并对临时根目录执行一次强制内存索引。
     */
    [[nodiscard]]
    auto run_memory_index(
        db::GraphStore&    store,
        const std::string& root_dir,
        const std::string& cdb_path) -> cg::graph::IndexSummary
    {
        const std::vector<cg::clang::CompileCommand> cmds =
            cg::clang::load(cdb_path, {});
        cg::graph::IndexOptions opt;
        opt.roots = {root_dir};
        opt.force = true;
        opt.progress = false;
        opt.compile_db_path = cdb_path;
        return run_index_commands(store, opt, cmds);
    }

    /**
     * @brief 头缓存分区编解码往返单元测试：带形参、模板形参、签名哈希、
     *        常量方法、区域、边、包含与卫生计数，编码再解码后逐字段相同；
     *        旧版本号载荷应被拒绝。
     */
    void headcache_partition_roundtrip(R& r)
    {
        cg::extract::HeadPartition p;
        p.file = "e:/proj/inc/header.hpp";

        cg::extract::SymbolRec fn;
        fn.kind = cg::extract::SymKind::Method;
        fn.name = "transform";
        fn.ns = "demo";
        fn.scope = "demo::Engine";
        fn.parent = "Engine";
        fn.file = "e:/proj/inc/header.hpp";
        fn.line = 42;
        fn.col = 9;
        fn.flags = cg::extract::sym_flags::is_const
                   | cg::extract::sym_flags::is_template;
        fn.sig_hash = static_cast<std::int64_t>(0x123456789ABCDEF0ULL);
        fn.param_types = {"const T &", "bool"};
        fn.template_params = {"typename T", "int N"};
        fn.const_method = true;
        fn.unique_key = cg::extract::make_unique_key(fn);
        p.symbols.push_back(fn);
        p.symbol_regions.push_back("e:/proj/inc/region_a.hpp");

        cg::extract::SymbolRec rec;
        rec.kind = cg::extract::SymKind::Record;
        rec.name = "Engine";
        rec.ns = "demo";
        rec.scope = "demo";
        rec.file = "e:/proj/inc/header.hpp";
        rec.line = 10;
        rec.col = 7;
        rec.flags = cg::extract::sym_flags::is_struct;
        rec.unique_key = cg::extract::make_unique_key(rec);
        p.symbols.push_back(rec);
        p.symbol_regions.push_back("e:/proj/inc/header.hpp");

        cg::extract::EdgeRec e1;
        e1.src_key = fn.unique_key;
        e1.dst.is_key = false;
        e1.dst.meta.name = "helper";
        e1.dst.meta.ns = "demo";
        e1.dst.meta.parent = "Engine";
        e1.dst.meta.sig_hash = static_cast<std::int64_t>(0x778899AABBCCDDEEULL);
        e1.dst.meta.const_method = true;
        e1.dst.meta.kind = cg::extract::SymKind::Method;
        e1.kind = cg::extract::EdgeKind::Calls;
        e1.site_file = "e:/proj/inc/header.hpp";
        e1.site_line = 45;
        e1.site_col = 17;
        e1.attrs = cg::extract::edge_attrs::dispatch_member;
        e1.occurrences = 3;
        p.edges.push_back(e1);

        cg::extract::UnresolvedCallRec uc;
        uc.src_key = fn.unique_key;
        uc.site_file = "e:/proj/inc/header.hpp";
        uc.site_line = 48;
        uc.site_col = 9;
        uc.callee_text = "std::string";
        uc.reason = cg::extract::UnresolvedCallReason::DependentUninstantiated;
        p.unresolved_calls.push_back(uc);

        cg::extract::InstCallEvidence ev;
        ev.src_key = fn.unique_key;
        ev.site_file = "e:/proj/inc/header.hpp";
        ev.site_line = 45;
        ev.site_col = 17;
        ev.dst_meta = e1.dst.meta;
        ev.is_virtual = false;
        ev.inst_display = "demo::Engine::work<int>";
        ev.inst_usr = "c:@S@Engine@F@work<#I>#";
        ev.callee_text = "self.helper";
        ev.unresolved_reason =
            cg::extract::UnresolvedCallReason::DependentUninstantiated;
        ev.static_receiver_key = "record|demo|Engine|e:/proj/inc/header.hpp";
        p.inst_evidence.push_back(ev);

        cg::extract::InstSeenRec seen;
        seen.primary_key = fn.unique_key;
        seen.inst_display = ev.inst_display;
        seen.inst_usr = ev.inst_usr;
        seen.truncated = true;
        p.inst_seen.push_back(seen);

        cg::extract::InstCallSiteRec cs;
        cs.caller_key = "fn:main:e:/proj/src/main.cpp:0";
        cs.primary_key = fn.unique_key;
        cs.site_file = "e:/proj/src/main.cpp";
        cs.site_line = 12;
        cs.site_col = 5;
        cs.inst_display = ev.inst_display;
        cs.inst_usr = ev.inst_usr;
        p.inst_call_sites.push_back(cs);

        cg::extract::IncludeRec inc;
        inc.file = "e:/proj/inc/header.hpp";
        inc.target = "base.hpp";
        inc.line = 2;
        inc.angled = false;
        p.includes.push_back(inc);
        p.external_dropped = 5;
        p.operator_dropped = 11;

        const std::string blob = cg::graph::headcache::detail::encode_partition(
            p,
            "e:/proj/src/main.cpp",
            "deadbeef01234567");
        const auto decoded =
            cg::graph::headcache::detail::decode_partition(blob);
        cg::test::check(
            r,
            decoded.has_value(),
            "headcache partition with params decodes cleanly");
        if (decoded.has_value())
        {
            const cg::extract::HeadPartition& got = decoded->partition;
            cg::test::check(
                r,
                decoded->main_path == "e:/proj/src/main.cpp"
                    && decoded->main_hash == "deadbeef01234567"
                    && got.file == p.file
                    && got.symbols.size() == p.symbols.size()
                    && got.symbol_regions == p.symbol_regions
                    && got.edges.size() == 1 && got.includes.size() == 1
                    && got.external_dropped == p.external_dropped
                    && got.operator_dropped == p.operator_dropped,
                "headcache top-level fields and counts roundtrip identically");
            if (got.symbols.size() == 2)
            {
                const cg::extract::SymbolRec& g0 = got.symbols[0];
                const cg::extract::SymbolRec& g1 = got.symbols[1];
                cg::test::check(
                    r,
                    g0.kind == fn.kind && g0.name == fn.name && g0.ns == fn.ns
                        && g0.scope == fn.scope && g0.parent == fn.parent
                        && g0.file == fn.file && g0.line == fn.line
                        && g0.col == fn.col && g0.flags == fn.flags
                        && g0.sig_hash == fn.sig_hash
                        && g0.param_types == fn.param_types
                        && g0.template_params == fn.template_params
                        && g0.const_method == fn.const_method
                        && g0.unique_key == fn.unique_key,
                    "headcache symbol[0] (with params, template_params, "
                    "sig_hash) roundtrips field-for-field");
                cg::test::check(
                    r,
                    g1.kind == rec.kind && g1.name == rec.name
                        && g1.flags == rec.flags && g1.sig_hash == rec.sig_hash
                        && g1.param_types.empty() && g1.template_params.empty()
                        && g1.unique_key == rec.unique_key,
                    "headcache symbol[1] roundtrips field-for-field");
            }
            if (got.edges.size() == 1)
            {
                const cg::extract::EdgeRec& ge = got.edges[0];
                cg::test::check(
                    r,
                    ge.src_key == e1.src_key && ge.dst.is_key == e1.dst.is_key
                        && ge.dst.meta.name == e1.dst.meta.name
                        && ge.dst.meta.ns == e1.dst.meta.ns
                        && ge.dst.meta.parent == e1.dst.meta.parent
                        && ge.dst.meta.sig_hash == e1.dst.meta.sig_hash
                        && ge.dst.meta.const_method == e1.dst.meta.const_method
                        && ge.dst.meta.kind == e1.dst.meta.kind
                        && ge.kind == e1.kind && ge.site_file == e1.site_file
                        && ge.site_line == e1.site_line
                        && ge.site_col == e1.site_col && ge.attrs == e1.attrs
                        && ge.occurrences == e1.occurrences,
                    "headcache edge roundtrips field-for-field");
            }
            cg::test::check(
                r,
                got.unresolved_calls.size() == 1,
                "headcache unresolved_calls count roundtrips");
            if (got.unresolved_calls.size() == 1)
            {
                const cg::extract::UnresolvedCallRec& gu =
                    got.unresolved_calls[0];
                cg::test::check(
                    r,
                    gu.src_key == uc.src_key && gu.site_file == uc.site_file
                        && gu.site_line == uc.site_line
                        && gu.site_col == uc.site_col
                        && gu.callee_text == uc.callee_text
                        && gu.reason == uc.reason,
                    "headcache unresolved_call roundtrips field-for-field");
            }
            cg::test::check(
                r,
                got.inst_evidence.size() == 1 && got.inst_seen.size() == 1
                    && got.inst_call_sites.size() == 1,
                "headcache inst_evidence, inst_seen, and inst_call_sites "
                "counts roundtrip");
            if (got.inst_evidence.size() == 1)
            {
                const cg::extract::InstCallEvidence& gev = got.inst_evidence[0];
                cg::test::check(
                    r,
                    gev.src_key == ev.src_key && gev.site_file == ev.site_file
                        && gev.site_line == ev.site_line
                        && gev.site_col == ev.site_col
                        && gev.dst_meta.name == ev.dst_meta.name
                        && gev.dst_meta.sig_hash == ev.dst_meta.sig_hash
                        && gev.is_virtual == ev.is_virtual
                        && gev.inst_display == ev.inst_display
                        && gev.inst_usr == ev.inst_usr
                        && gev.callee_text == ev.callee_text
                        && gev.unresolved_reason == ev.unresolved_reason
                        && gev.static_receiver_key == ev.static_receiver_key,
                    "headcache inst_evidence roundtrips field-for-field");
            }
            if (got.inst_seen.size() == 1)
            {
                const cg::extract::InstSeenRec& gs = got.inst_seen[0];
                cg::test::check(
                    r,
                    gs.primary_key == seen.primary_key
                        && gs.inst_display == seen.inst_display
                        && gs.inst_usr == seen.inst_usr
                        && gs.truncated == seen.truncated,
                    "headcache inst_seen roundtrips field-for-field");
            }
            if (got.inst_call_sites.size() == 1)
            {
                const cg::extract::InstCallSiteRec& gcs =
                    got.inst_call_sites[0];
                cg::test::check(
                    r,
                    gcs.caller_key == cs.caller_key
                        && gcs.primary_key == cs.primary_key
                        && gcs.site_file == cs.site_file
                        && gcs.site_line == cs.site_line
                        && gcs.site_col == cs.site_col
                        && gcs.inst_display == cs.inst_display
                        && gcs.inst_usr == cs.inst_usr,
                    "headcache inst_call_sites roundtrips field-for-field");
            }
            if (got.includes.size() == 1)
            {
                const cg::extract::IncludeRec& gi = got.includes[0];
                cg::test::check(
                    r,
                    gi.file == inc.file && gi.target == inc.target
                        && gi.line == inc.line && gi.angled == inc.angled,
                    "headcache include roundtrips field-for-field");
            }
        }

        // 上一版的格式版本号（6，别名边还是只有名字的元数据）必须被拒绝：
        // 旧分区整片作废，不会把老形态的别名边回放出来。
        std::string stale = blob;
        stale[0] = static_cast<char>(6);
        cg::test::check(
            r,
            !cg::graph::headcache::detail::decode_partition(stale).has_value(),
            "headcache rejects stale payload format version 6");
    }

    /**
     * @brief 行为级用例：混合头文件同时被 .c 与 .cpp 包含，bool 形参函数
     *        只占一行、显示拼写固定为 C++ 的 bool，两端调用边都精确落到该行，
     *        两种编译数据库顺序及关波/开波结果一致；wchar_t 与无原型函数指针
     *        仍各占两行。
     */
    void mixed_c_cxx_header_identity(R& r)
    {
        const cg::test::ScratchDir scratch =
            make_temp_scratch("ccg-mixed-sig-");
        const fs::path&   base = scratch.base;
        const std::string root_dir = cg::util::norm_path(base.generic_string());
        scratch.put(
            base / "mix.h",
            "#ifndef __cplusplus\n"
            "#include <stdbool.h>\n"
            "#endif\n"
            "#include <stddef.h>\n"
            "static inline int mix_bool(bool flag) { return flag ? 1 : 0; }\n"
            "static inline int mix_wchar(wchar_t ch) { return (int)ch; }\n"
            "static inline void mix_noproto(void (*cb)()) { (void)cb; }\n");
        scratch.put(
            base / "a.c",
            "#include \"mix.h\"\n"
            "int use_c(void) { return mix_bool(true); }\n");
        scratch.put(
            base / "b.cpp",
            "#include \"mix.h\"\n"
            "int use_cpp() { return mix_bool(true); }\n");

        const std::string c_entry = c_cdb_item(root_dir, root_dir + "/a.c");
        const std::string cpp_entry =
            plain_cdb_item(root_dir, root_dir + "/b.cpp");

        struct BoolRowBrief
        {
            std::string                 unique_key;
            std::optional<std::int64_t> sig_hash;
            std::optional<std::string>  param_types;
            std::uint32_t               flags = 0;

            [[nodiscard]]
            auto operator==(const BoolRowBrief&) const -> bool = default;
        };

        for (const bool wave : {false, true})
        {
            const cg::test::EnvScope wave_env{"CCG_WAVE_SIZE"};
            if (wave)
            {
                wave_env.set("1");
            }
            const std::string arm = wave ? "[wave] " : "[classic] ";

            BoolRowBrief observed[2];
            for (int order = 0; order < 2; ++order)
            {
                const std::string cdb_name =
                    order == 0 ? "cdb_c_first.json" : "cdb_cpp_first.json";
                const std::string db_text =
                    order == 0 ? "[" + c_entry + "," + cpp_entry + "]"
                               : "[" + cpp_entry + "," + c_entry + "]";
                scratch.put(base / cdb_name, db_text);
                const std::string cdb_path =
                    cg::util::norm_path((base / cdb_name).generic_string());
                db::GraphStore store{":memory:"};
                const auto sum = run_memory_index(store, root_dir, cdb_path);
                cg::test::check(
                    r,
                    sum.failed == 0,
                    arm + cdb_name + " indexes without failure");

                std::vector<db::FullSymbolRow> bool_rows;
                std::size_t                    wchar_count = 0;
                std::size_t                    noproto_count = 0;
                for (const db::FullSymbolRow& s : db::all_symbol_rows(store))
                {
                    if (s.name == "mix_bool")
                    {
                        bool_rows.push_back(s);
                    }
                    else if (s.name == "mix_wchar")
                    {
                        ++wchar_count;
                    }
                    else if (s.name == "mix_noproto")
                    {
                        ++noproto_count;
                    }
                }
                cg::test::check(
                    r,
                    bool_rows.size() == 1,
                    arm + cdb_name + " merges mix_bool into a single row");
                if (bool_rows.size() == 1)
                {
                    observed[order] = BoolRowBrief{
                        .unique_key = bool_rows[0].unique_key,
                        .sig_hash = bool_rows[0].sig_hash,
                        .param_types = bool_rows[0].param_types,
                        .flags = bool_rows[0].flags};
                    cg::test::check(
                        r,
                        bool_rows[0].param_types == "[\"bool\"]",
                        arm + cdb_name
                            + " keeps C++ spelling [\"bool\"] for mix_bool");

                    const db::SymId use_c_id =
                        find_one(store, "use_c", r, "use_c");
                    const db::SymId use_cpp_id =
                        find_one(store, "use_cpp", r, "use_cpp");
                    const db::SymId mix_bool_id =
                        find_one(store, "mix_bool", r, "mix_bool");
                    if (use_c_id != 0 && use_cpp_id != 0 && mix_bool_id != 0)
                    {
                        const std::vector<db::EdgeRow> edges =
                            db::all_edges(store);
                        cg::test::check(
                            r,
                            has_exact_call(edges, use_c_id, mix_bool_id)
                                && has_exact_call(
                                    edges,
                                    use_cpp_id,
                                    mix_bool_id),
                            arm + cdb_name
                                + " links both use_c and use_cpp to the "
                                  "single mix_bool row at confidence 1.0");
                    }
                }
                cg::test::check(
                    r,
                    wchar_count == 2,
                    arm + cdb_name + " keeps mix_wchar split across C and C++");
                cg::test::check(
                    r,
                    noproto_count == 2,
                    arm + cdb_name
                        + " keeps mix_noproto split across C and C++");
            }
            cg::test::check(
                r,
                observed[0] == observed[1],
                arm
                    + "both compile database orders produce identical "
                      "mix_bool symbol identity and display spelling");
        }
    }

    /**
     * @brief 行为级用例：同一头文件里的 decltype(&C::Infer) 函数模板在两个
     *        翻译单元（一个有全局重载 operator&、一个没有）下只占一行。
     */
    void decltype_dependent_space_identity(R& r)
    {
        const cg::test::ScratchDir scratch =
            make_temp_scratch("ccg-decltype-sig-");
        const fs::path&   base = scratch.base;
        const std::string root_dir = cg::util::norm_path(base.generic_string());
        scratch.put(
            base / "decl_hdr.hpp",
            "template <typename C>\n"
            "void set_infer(decltype(&C::Infer) fn) { (void)fn; }\n");
        scratch.put(base / "tu_plain.cpp", "#include \"decl_hdr.hpp\"\n");
        scratch.put(
            base / "tu_overload.cpp",
            "struct Tag {};\nint operator&(Tag);\n#include \"decl_hdr.hpp\"\n");
        scratch.put(
            base / "compile_commands.json",
            "[" + plain_cdb_item(root_dir, root_dir + "/tu_plain.cpp") + ","
                + plain_cdb_item(root_dir, root_dir + "/tu_overload.cpp")
                + "]");
        const std::string cdb_path = cg::util::norm_path(
            (base / "compile_commands.json").generic_string());

        db::GraphStore store{":memory:"};
        const auto     sum = run_memory_index(store, root_dir, cdb_path);
        cg::test::check(r, sum.failed == 0, "decltype fixture indexes cleanly");

        std::size_t infer_rows = 0;
        for (const db::FullSymbolRow& s : db::all_symbol_rows(store))
        {
            if (s.name == "set_infer")
            {
                ++infer_rows;
            }
        }
        cg::test::check(
            r,
            infer_rows == 1,
            "set_infer(decltype(&C::Infer)) collapses into a single symbol "
            "row");
    }

    /**
     * @brief 行为级用例：声明与定义形参存在顶层 const、命名空间别名与
     *        typedef 三类写法差异时，跨文件调用边全部以 1.0 精确把握连上。
     */
    void decl_def_spelling_diff_exact_call(R& r)
    {
        const cg::test::ScratchDir scratch =
            make_temp_scratch("ccg-decl-def-exact-");
        const fs::path&   base = scratch.base;
        const std::string root_dir = cg::util::norm_path(base.generic_string());
        scratch.put(
            base / "api.hpp",
            "#pragma once\n"
            "namespace RealNs { struct Item { int v; }; }\n"
            "namespace AliasNs = RealNs;\n"
            "typedef RealNs::Item Handle;\n"
            "void take_val(int v);\n"
            "void take_ns(AliasNs::Item x);\n"
            "void take_alias(Handle x);\n");
        scratch.put(
            base / "impl.cpp",
            "#include \"api.hpp\"\n"
            "void take_val(const int v) { (void)v; }\n"
            "void take_ns(RealNs::Item x) { (void)x; }\n"
            "void take_alias(RealNs::Item x) { (void)x; }\n");
        scratch.put(
            base / "caller.cpp",
            "#include \"api.hpp\"\n"
            "void call_all() {\n"
            "    RealNs::Item it{1};\n"
            "    take_val(1);\n"
            "    take_ns(it);\n"
            "    take_alias(it);\n"
            "}\n");
        scratch.put(
            base / "compile_commands.json",
            "[" + plain_cdb_item(root_dir, root_dir + "/impl.cpp") + ","
                + plain_cdb_item(root_dir, root_dir + "/caller.cpp") + "]");
        const std::string cdb_path = cg::util::norm_path(
            (base / "compile_commands.json").generic_string());

        db::GraphStore store{":memory:"};
        const auto     sum = run_memory_index(store, root_dir, cdb_path);
        cg::test::check(
            r,
            sum.failed == 0,
            "decl/def spelling difference fixture indexes cleanly");

        const db::SymId call_all_id =
            find_one(store, "call_all", r, "call_all");
        const db::SymId take_val_id =
            find_one(store, "take_val", r, "take_val");
        const db::SymId take_ns_id = find_one(store, "take_ns", r, "take_ns");
        const db::SymId take_alias_id =
            find_one(store, "take_alias", r, "take_alias");
        if (call_all_id == 0 || take_val_id == 0 || take_ns_id == 0
            || take_alias_id == 0)
        {
            return;
        }
        const std::pair<std::string_view, db::SymId> targets[] = {
            {"take_val", take_val_id},
            {"take_ns", take_ns_id},
            {"take_alias", take_alias_id}};
        const std::vector<db::EdgeRow> edges = db::all_edges(store);
        for (const auto& [callee, dst_id] : targets)
        {
            cg::test::check(
                r,
                has_exact_call(edges, call_all_id, dst_id),
                std::format(
                    "call_all -> {} resolves at exact confidence 1.0",
                    callee));
        }
    }

    /**
     * @brief 按参数类型文本子串从同名重载候选里挑出目标符号编号。
     */
    [[nodiscard]]
    auto find_overload_with_param(
        db::GraphStore&  store,
        std::string_view name,
        std::string_view param_substr) -> db::SymId
    {
        for (const db::SymbolRow& m :
             db::find_symbols(store, name, db::SymbolFilter{}).matches)
        {
            if (m.name == name && m.param_types.has_value()
                && m.param_types->find(param_substr) != std::string::npos)
            {
                return m.id;
            }
        }
        return 0;
    }

    /**
     * @brief 收集指定符号的投票条目所对应的文件名集合（用于验证记账归属）。
     */
    [[nodiscard]]
    auto voter_file_names(db::GraphStore& store, db::SymId sym)
        -> std::set<std::string>
    {
        std::unordered_map<db::FileId, std::string> name_by_id;
        for (const db::FileRow& f : db::all_files(store))
        {
            name_by_id.emplace(
                f.id,
                fs::path{f.path}.filename().generic_string());
        }
        std::set<std::string> out;
        for (const auto& [fid, digest] : store.voters_of_symbol(sym))
        {
            static_cast<void>(digest);
            if (const auto it = name_by_id.find(fid); it != name_by_id.end())
            {
                out.insert(it->second);
            }
        }
        return out;
    }

    /**
     * @brief 提取全库边表的归一化文本集合（用于跨顺序与开波/关波逐行比对）。
     */
    [[nodiscard]]
    auto normalized_edge_bag(db::GraphStore& store)
        -> std::multiset<std::string>
    {
        std::unordered_map<db::SymId, std::string>  sym_key;
        std::unordered_map<db::FileId, std::string> file_name;
        for (const db::FullSymbolRow& s : db::all_symbol_rows(store))
        {
            sym_key.emplace(s.id, s.unique_key);
        }
        for (const db::FileRow& f : db::all_files(store))
        {
            file_name.emplace(
                f.id,
                fs::path{f.path}.filename().generic_string());
        }
        std::multiset<std::string> out;
        for (const db::EdgeRow& e : db::all_edges(store))
        {
            out.insert(
                std::format(
                    "{} -> {} | {} | {}:{} | {} | {} | {}",
                    sym_key[e.src],
                    sym_key[e.dst],
                    static_cast<int>(e.type),
                    file_name[e.site_file],
                    e.site_line,
                    e.attrs,
                    e.confidence,
                    e.occurrences));
        }
        return out;
    }

    /**
     * @brief 行为级用例：有实例的模板函数体内依赖调用精确连到真正被调用的
     *        重载、把握 1.0，不再按名字猜到桶首的另一个重载。
     */
    void template_dependent_call_exact_by_instantiation(R& r)
    {
        const cg::test::ScratchDir scratch =
            make_temp_scratch("ccg-tpl-dep-exact-");
        const fs::path&   base = scratch.base;
        const std::string root_dir = cg::util::norm_path(base.generic_string());
        scratch.put(
            base / "main.cpp",
            "int pick(int x) { return x + 1; }\n"
            "int pick(double x) { return static_cast<int>(x * 2.0); }\n"
            "template <class T>\n"
            "int wrap(T v) { return pick(v); }\n"
            "int entry() { return wrap(2.5); }\n");
        const std::string cdb =
            "[" + plain_cdb_item(root_dir, root_dir + "/main.cpp") + "]";
        scratch.put(base / "compile_commands.json", cdb);
        const std::string cdb_path = cg::util::norm_path(
            (base / "compile_commands.json").generic_string());

        db::GraphStore store{":memory:"};
        const auto     sum = run_memory_index(store, root_dir, cdb_path);
        cg::test::check(
            r,
            sum.failed == 0,
            "template dependent call fixture indexes cleanly");

        const db::SymId wrap_id = find_one(store, "wrap", r, "wrap");
        const db::SymId pick_int =
            find_overload_with_param(store, "pick", "int");
        const db::SymId pick_dbl =
            find_overload_with_param(store, "pick", "double");
        cg::test::check(
            r,
            wrap_id != 0 && pick_int != 0 && pick_dbl != 0,
            "wrap and both pick overloads exist");
        if (wrap_id == 0 || pick_int == 0 || pick_dbl == 0)
        {
            return;
        }
        const std::vector<db::EdgeRow> edges =
            db::edges_of(store, wrap_id, true, db::EdgeType::Calls);
        bool to_dbl_exact = false;
        bool to_int_any = false;
        for (const db::EdgeRow& e : edges)
        {
            if (e.dst == pick_dbl && e.confidence == 1.0)
            {
                to_dbl_exact = true;
            }
            if (e.dst == pick_int)
            {
                to_int_any = true;
            }
        }
        cg::test::check(
            r,
            to_dbl_exact && !to_int_any,
            "instantiated wrap(2.5) calls pick(double) at confidence 1.0 and "
            "never guesses pick(int)");
    }

    /**
     * @brief 三种成员形态（普通类成员函数模板、类模板成员函数模板、类模板
     *        普通成员函数）与重载分流记账，以及走查预算汇总计数。
     */
    void template_inst_forms_and_overloads(R& r)
    {
        const cg::test::ScratchDir scratch =
            make_temp_scratch("ccg-tpl-forms-graph-");
        const fs::path&   base = scratch.base;
        const std::string root_dir = cg::util::norm_path(base.generic_string());
        scratch.put(
            base / "defs.hpp",
            "#pragma once\n"
            "int pick(int x);\n"
            "int pick(double x);\n"
            "struct Plain {\n"
            "    template <class T>\n"
            "    int tmpl_member(T v) { return pick(v); }\n"
            "};\n"
            "template <class U>\n"
            "struct Box {\n"
            "    int plain_member(U v) { return pick(v); }\n"
            "    template <class T>\n"
            "    int tmpl_member(T v) { return pick(v); }\n"
            "};\n");
        scratch.put(
            base / "defs.cpp",
            "#include \"defs.hpp\"\n"
            "int pick(int x) { return x + 1; }\n"
            "int pick(double x) { return static_cast<int>(x); }\n");
        scratch.put(
            base / "user.cpp",
            "#include \"defs.hpp\"\n"
            "int use_all() {\n"
            "    Plain p; Box<int> bi; Box<double> bd;\n"
            "    return p.tmpl_member(1) + p.tmpl_member(2.5)\n"
            "        + bi.plain_member(1) + bd.plain_member(2.5)\n"
            "        + bi.tmpl_member(1) + bd.tmpl_member(2.5);\n"
            "}\n");
        const std::string cdb =
            "[" + plain_cdb_item(root_dir, root_dir + "/defs.cpp") + ","
            + plain_cdb_item(root_dir, root_dir + "/user.cpp") + "]";
        scratch.put(base / "compile_commands.json", cdb);
        const std::string cdb_path = cg::util::norm_path(
            (base / "compile_commands.json").generic_string());

        db::GraphStore store{":memory:"};
        const auto     sum = run_memory_index(store, root_dir, cdb_path);
        cg::test::check(
            r,
            sum.failed == 0 && sum.inst_bodies_seen == 6
                && sum.inst_bodies_truncated == 0,
            std::format(
                "all 6 member template instances indexed cleanly "
                "(seen={}, trunc={})",
                sum.inst_bodies_seen,
                sum.inst_bodies_truncated));

        const db::SymId pick_int =
            find_overload_with_param(store, "pick", "int");
        const db::SymId pick_dbl =
            find_overload_with_param(store, "pick", "double");
        const db::SymId plain_tm =
            find_one(store, "Plain::tmpl_member", r, "Plain::tmpl_member");
        const db::SymId box_pm =
            find_one(store, "Box::plain_member", r, "Box::plain_member");
        const db::SymId box_tm =
            find_one(store, "Box::tmpl_member", r, "Box::tmpl_member");
        if (pick_int == 0 || pick_dbl == 0 || plain_tm == 0 || box_pm == 0
            || box_tm == 0)
        {
            return;
        }
        const std::vector<db::EdgeRow> all = db::all_edges(store);
        for (const db::SymId src : {plain_tm, box_pm, box_tm})
        {
            cg::test::check(
                r,
                has_exact_call(all, src, pick_int)
                    && has_exact_call(all, src, pick_dbl),
                "each template form resolves to both overloads at 1.0");
            cg::test::check(
                r,
                store.template_seen_instances_of(src).size() == 2,
                "template_seen_instances stores both instantiations");
        }
        const std::set<std::string> int_voters =
            voter_file_names(store, pick_int);
        const std::set<std::string> dbl_voters =
            voter_file_names(store, pick_dbl);
        cg::test::check(
            r,
            int_voters.contains("user.cpp") && dbl_voters.contains("user.cpp"),
            "overload targets each receive a contribution vote from user.cpp");
    }

    /**
     * @brief 跨源文件借证据与编译数据库顺序无关：本源文件无实例时不记账、
     *        借另一文件的证据连精确边；全项目无实例不猜边不记账；两种编译
     *        数据库顺序（含开波/关波）结果逐行相同。
     */
    void template_cross_tu_borrow_and_order(R& r)
    {
        const cg::test::ScratchDir scratch =
            make_temp_scratch("ccg-tpl-cross-tu-");
        const fs::path&   base = scratch.base;
        const std::string root_dir = cg::util::norm_path(base.generic_string());
        scratch.put(
            base / "api.hpp",
            "#pragma once\n"
            "int pick(int x);\n"
            "int pick(double x);\n"
            "int solo(int x);\n"
            "template <class T>\n"
            "int wrap(T v) { return pick(v); }\n"
            "template <class T>\n"
            "int unused_wrap(T v) { return solo(v); }\n");
        scratch.put(
            base / "defs.cpp",
            "#include \"api.hpp\"\n"
            "int pick(int x) { return x + 1; }\n"
            "int pick(double x) { return static_cast<int>(x); }\n"
            "int solo(int x) { return x * 3; }\n");
        scratch.put(
            base / "a.cpp",
            "#include \"api.hpp\"\n"
            "int use_a() { return wrap(1); }\n");
        scratch.put(
            base / "b.cpp",
            "#include \"api.hpp\"\n"
            "int use_b() { return wrap(2.5); }\n");
        scratch.put(
            base / "c.cpp",
            "#include \"api.hpp\"\n"
            "int use_c() { return 0; }\n");

        const std::string e_defs =
            plain_cdb_item(root_dir, root_dir + "/defs.cpp");
        const std::string e_a = plain_cdb_item(root_dir, root_dir + "/a.cpp");
        const std::string e_b = plain_cdb_item(root_dir, root_dir + "/b.cpp");
        const std::string e_c = plain_cdb_item(root_dir, root_dir + "/c.cpp");

        for (const bool wave : {false, true})
        {
            const cg::test::EnvScope wave_env{"CCG_WAVE_SIZE"};
            if (wave)
            {
                wave_env.set("2");
            }
            const std::string          arm = wave ? "[wave] " : "[classic] ";
            std::multiset<std::string> bags[2];
            for (int order = 0; order < 2; ++order)
            {
                const std::string cdb_name =
                    order == 0 ? "cdb_fwd.json" : "cdb_rev.json";
                const std::string text =
                    order == 0
                        ? "[" + e_defs + "," + e_a + "," + e_b + "," + e_c + "]"
                        : "[" + e_c + "," + e_b + "," + e_a + "," + e_defs
                              + "]";
                scratch.put(base / cdb_name, text);
                const std::string cdb_path =
                    cg::util::norm_path((base / cdb_name).generic_string());
                db::GraphStore store{":memory:"};
                const auto sum = run_memory_index(store, root_dir, cdb_path);
                cg::test::check(
                    r,
                    sum.failed == 0,
                    arm + cdb_name + " indexes cleanly");
                bags[order] = normalized_edge_bag(store);

                const db::SymId wrap_id = find_one(store, "wrap", r, "wrap");
                const db::SymId unused_id =
                    find_one(store, "unused_wrap", r, "unused_wrap");
                const db::SymId pick_int =
                    find_overload_with_param(store, "pick", "int");
                const db::SymId pick_dbl =
                    find_overload_with_param(store, "pick", "double");
                const db::SymId solo_id = find_one(store, "solo", r, "solo");
                if (wrap_id == 0 || unused_id == 0 || pick_int == 0
                    || pick_dbl == 0 || solo_id == 0)
                {
                    continue;
                }
                const std::vector<db::EdgeRow> all = db::all_edges(store);
                cg::test::check(
                    r,
                    has_exact_call(all, wrap_id, pick_int)
                        && has_exact_call(all, wrap_id, pick_dbl),
                    arm + cdb_name
                        + " borrows cross-TU evidences for both pick overloads");
                cg::test::check(
                    r,
                    db::edges_of(store, unused_id, true, db::EdgeType::Calls)
                        .empty(),
                    arm + cdb_name
                        + " uninstantiated template never guesses call edge");

                const std::set<std::string> v_int =
                    voter_file_names(store, pick_int);
                const std::set<std::string> v_dbl =
                    voter_file_names(store, pick_dbl);
                const std::set<std::string> v_solo =
                    voter_file_names(store, solo_id);
                cg::test::check(
                    r,
                    v_int == std::set<std::string>{"a.cpp", "defs.cpp"},
                    arm + cdb_name
                        + " pick(int) voted only by defs.cpp and a.cpp");
                cg::test::check(
                    r,
                    v_dbl == std::set<std::string>{"b.cpp", "defs.cpp"},
                    arm + cdb_name
                        + " pick(double) voted only by defs.cpp and b.cpp");
                cg::test::check(
                    r,
                    v_solo == std::set<std::string>{"defs.cpp"},
                    arm + cdb_name + " solo never receives guess votes");
            }
            cg::test::check(
                r,
                bags[0] == bags[1],
                arm
                    + "forward and reverse compile_commands orders match row "
                      "for row");
        }
    }

    /**
     * @brief 行为级用例（修前必红）：调用边不再按名字猜测，模板体内的未解析
     *        调用（如 ext::string(k)）以及无精确定义的普通调用不会错连到库内
     *        同名的无关符号，不增加跨翻译单元猜边票，也不污染 unresolved 计数。
     *
     * @internal 仅调用既有公开接口，确保在本次改动前的代码上可直接编译并在
     *           行为断言上失败。
     */
    void no_guess_template_call_to_unrelated_symbol(R& r)
    {
        const cg::test::ScratchDir scratch =
            make_temp_scratch("ccg-noguess-red-");
        const fs::path proj = scratch.base / "proj";
        const fs::path ext = scratch.base / "ext";
        fs::create_directories(proj);
        fs::create_directories(ext);
        const std::string proj_root =
            cg::util::norm_path(proj.generic_string());
        const std::string ext_inc = cg::util::norm_path(ext.generic_string());

        scratch.put(
            ext / "ext_string.hpp",
            "#pragma once\n"
            "namespace ext {\n"
            "struct string { explicit string(int) {} };\n"
            "}\n");
        scratch.put(
            proj / "unrelated.cpp",
            "namespace testing {\n"
            "struct FakeFilePath {\n"
            "    const char* string() const { return \"\"; }\n"
            "};\n"
            "}\n"
            "int probe_fn(int x) { return x; }\n"
            "namespace other {\n"
            "int unique_fn(int x) { return x + 1; }\n"
            "}\n");
        scratch.put(
            proj / "caller.cpp",
            "#include \"ext_string.hpp\"\n"
            "int probe_fn(double x);\n"
            "int unique_fn(double x);\n"
            "template <class T>\n"
            "int parse_accepted(T k) {\n"
            "    auto s = ext::string(k);\n"
            "    (void)s;\n"
            "    return 0;\n"
            "}\n"
            "int plain_caller() {\n"
            "    return probe_fn(1.5) + unique_fn(2.5);\n"
            "}\n");

        const std::array<std::string_view, 2> files{
            "unrelated.cpp",
            "caller.cpp"};
        scratch.put(
            proj / "compile_commands.json",
            ext_inc_cdb_json(proj_root, ext_inc, files));
        const std::string cdb_path = cg::util::norm_path(
            (proj / "compile_commands.json").generic_string());

        db::GraphStore store{":memory:"};
        const auto     sum = run_memory_index(store, proj_root, cdb_path);
        cg::test::check(r, sum.failed == 0, "noguess corpus indexes cleanly");
        cg::test::check(
            r,
            sum.unresolved == 0,
            "unlinked call sites do not inflate unresolved edges dropped");

        const db::SymId tpl_id =
            find_one(store, "parse_accepted", r, "parse_accepted");
        const db::SymId plain_id =
            find_one(store, "plain_caller", r, "plain_caller");
        const db::SymId fake_str_id = find_one(
            store,
            "testing::FakeFilePath::string",
            r,
            "FakeFilePath::string");
        const db::SymId probe_id = find_one(store, "probe_fn", r, "probe_fn");
        const db::SymId unique_id =
            find_one(store, "other::unique_fn", r, "other::unique_fn");
        if (tpl_id != 0 && plain_id != 0 && fake_str_id != 0 && probe_id != 0
            && unique_id != 0)
        {
            cg::test::check(
                r,
                db::edges_of(store, tpl_id, true, db::EdgeType::Calls).empty(),
                "template ext::string(k) does not link to FakeFilePath::string");
            cg::test::check(
                r,
                db::edges_of(store, plain_id, true, db::EdgeType::Calls)
                    .empty(),
                "mismatched calls do not fall back to 0.7 or 0.4 guess edges");
            cg::test::check(
                r,
                voter_file_names(store, fake_str_id)
                    == std::set<std::string>{"unrelated.cpp"},
                "FakeFilePath::string keeps its definition vote without guess votes");
            cg::test::check(
                r,
                voter_file_names(store, probe_id)
                    == std::set<std::string>{"unrelated.cpp"},
                "probe_fn keeps its definition vote without 0.7 guess votes");
            cg::test::check(
                r,
                voter_file_names(store, unique_id)
                    == std::set<std::string>{"unrelated.cpp"},
                "unique_fn keeps its definition vote without 0.4 guess votes");
        }
    }

    /** @brief 检查指定符号的未解析调用表记录中是否包含目标文字与原因。 */
    [[nodiscard]]
    auto has_db_unresolved_call(
        const std::vector<db::UnresolvedCallRow>& rows,
        std::string_view                          text,
        std::string_view                          reason) -> bool
    {
        for (const db::UnresolvedCallRow& row : rows)
        {
            if (row.callee_text == text && row.reason == reason)
            {
                return true;
            }
        }
        return false;
    }

    /**
     * @brief 断言别名节点恰有一条外出类型别名边，连到 `target`，把握 1.0。
     *
     * @internal 类型别名边目标形态的用例共用。别名或目标节点查不到时不再报
     *           边的断言：查找失败已由 find_one 报过。
     */
    void check_type_alias_edge_to(
        db::GraphStore&  store,
        R&               r,
        db::SymId        alias_id,
        db::SymId        target,
        std::string_view what)
    {
        if (alias_id == 0 || target == 0)
        {
            return;
        }
        const std::vector<db::EdgeRow> edges =
            db::edges_of(store, alias_id, true, db::EdgeType::TypeAlias);
        cg::test::check(
            r,
            edges.size() == 1 && edges.front().dst == target
                && edges.front().confidence == 1.0,
            std::format(
                "{} -> {} resolves exactly ({})",
                name_of(store, alias_id),
                name_of(store, target),
                what));
    }

    /**
     * @brief 未解析调用表全四类落表、不记账、汇总单列计数；目标在命名空间里
     *        的类型别名边按声明连到目标、把握 1.0，不计入丢弃数。
     */
    void unresolved_calls_recorded_and_alias_resolved(R& r)
    {
        const cg::test::ScratchDir scratch =
            make_temp_scratch("ccg-unres-table-");
        const fs::path proj = scratch.base / "proj";
        const fs::path ext = scratch.base / "ext";
        fs::create_directories(proj);
        fs::create_directories(ext);
        const std::string proj_root =
            cg::util::norm_path(proj.generic_string());
        const std::string ext_inc = cg::util::norm_path(ext.generic_string());

        scratch.put(
            ext / "ext_string.hpp",
            "#pragma once\n"
            "namespace ext {\n"
            "struct string { explicit string(int) {} };\n"
            "void bar(int);\n"
            "void bar(double);\n"
            "}\n");
        scratch.put(
            proj / "defs.cpp",
            "namespace detail {\n"
            "struct Target { int v; };\n"
            "using Handle = Target;\n"
            "}\n"
            "namespace testing {\n"
            "struct FakeFilePath { const char* string() const { return \"\"; } };\n"
            "}\n");
        scratch.put(
            proj / "sites.cpp",
            "#include \"ext_string.hpp\"\n"
            "#define CALL_M(x) ext::bar(x)\n"
            "int missing_def(int x);\n"
            "template <class T>\n"
            "int tmpl_uninst(T k) {\n"
            "    auto s = ext::string(k);\n"
            "    CALL_M(k);\n"
            "    (void)s;\n"
            "    return 0;\n"
            "}\n"
            "int lambda_and_missing() {\n"
            "    auto f = [](const auto& payload) { payload.run(); };\n"
            "    (void)f;\n"
            "    return missing_def(1);\n"
            "}\n");

        const std::array<std::string_view, 2> files{"defs.cpp", "sites.cpp"};
        scratch.put(
            proj / "compile_commands.json",
            ext_inc_cdb_json(proj_root, ext_inc, files));
        const std::string cdb_path = cg::util::norm_path(
            (proj / "compile_commands.json").generic_string());

        for (const bool wave : {false, true})
        {
            const cg::test::EnvScope wave_env{"CCG_WAVE_SIZE"};
            if (wave)
            {
                wave_env.set("1");
            }
            const std::string arm = wave ? "[wave] " : "[classic] ";
            db::GraphStore    store{":memory:"};
            const auto sum = run_memory_index(store, proj_root, cdb_path);
            // 丢弃数是 0：defs.cpp 里 detail::Handle = Target 这条类型别名边
            // 的目标按声明取身份，Target 的定义就在同一个文件里，直接带精
            // 确键连上。四个未解析调用点落表、不计入丢弃数。
            cg::test::check(
                r,
                sum.failed == 0 && sum.unresolved == 0
                    && sum.unresolved_calls == 4
                    && store.count_unresolved_calls() == 4,
                arm + "all four unresolved call categories counted separately");

            const db::SymId tpl_id =
                find_one(store, "tmpl_uninst", r, "tmpl_uninst");
            const db::SymId lam_id =
                find_one(store, "lambda_and_missing", r, "lambda_and_missing");
            const db::SymId alias_id =
                find_one(store, "detail::Handle", r, "detail::Handle");
            const db::SymId target_id =
                find_one(store, "detail::Target", r, "detail::Target");
            const db::SymId fake_id = find_one(
                store,
                "testing::FakeFilePath::string",
                r,
                "FakeFilePath::string");
            if (tpl_id != 0 && lam_id != 0 && alias_id != 0 && target_id != 0
                && fake_id != 0)
            {
                const auto tpl_rows = store.unresolved_calls_of(tpl_id);
                const auto lam_rows = store.unresolved_calls_of(lam_id);
                cg::test::check(
                    r,
                    has_db_unresolved_call(
                        tpl_rows,
                        "ext::string",
                        "dependent_uninstantiated"),
                    arm + "records ext::string as dependent_uninstantiated");
                cg::test::check(
                    r,
                    has_db_unresolved_call(
                        tpl_rows,
                        "bar",
                        "macro_or_unrecognized"),
                    arm + "records bar from CALL_M as macro_or_unrecognized");
                cg::test::check(
                    r,
                    has_db_unresolved_call(
                        lam_rows,
                        "payload.run",
                        "generic_lambda"),
                    arm + "records payload.run as generic_lambda");
                cg::test::check(
                    r,
                    has_db_unresolved_call(
                        lam_rows,
                        "missing_def",
                        "target_not_indexed"),
                    arm + "records missing_def as target_not_indexed");
                cg::test::check(
                    r,
                    db::edges_of(store, tpl_id, true, db::EdgeType::Calls)
                            .empty()
                        && db::edges_of(
                               store,
                               lam_id,
                               true,
                               db::EdgeType::Calls)
                               .empty(),
                    arm + "unresolved calls emit zero Calls edges");
                cg::test::check(
                    r,
                    voter_file_names(store, fake_id)
                        == std::set<std::string>{"defs.cpp"},
                    arm + "definition vote of unlinked symbol stays intact");
                check_type_alias_edge_to(
                    store,
                    r,
                    alias_id,
                    target_id,
                    arm
                        + "type_alias edge to a namespaced target by "
                          "declaration");
            }
        }
    }

    /**
     * @brief 同名候选并存类模板与普通结构体时，类型别名边按声明连到别名写法
     *        实际指向的那个（plain::ShapeAlias = Shape 在 plain 里，目标是
     *        plain::Shape 而不是另一个命名空间里的类模板），把握 1.0；同场景
     *        的调用边没有精确目标，仍不按名猜测。
     */
    void type_alias_takes_declared_target_not_same_name_template(R& r)
    {
        const cg::test::ScratchDir scratch =
            make_temp_scratch("ccg-alias-tpl-sole-");
        const fs::path    proj = scratch.base / "proj";
        const std::string proj_root =
            cg::util::norm_path(proj.generic_string());
        scratch.put(
            proj / "defs.cpp",
            "namespace tpl {\n"
            "template <class T>\n"
            "struct Shape { T v; };\n"
            "}\n"
            "namespace plain {\n"
            "struct Shape { int v; };\n"
            "using ShapeAlias = Shape;\n"
            "}\n"
            "namespace lib {\n"
            "int Shape(int x) { return x; }\n"
            "}\n");
        scratch.put(
            proj / "caller.cpp",
            "int Shape(int);\n"
            "int call_guess() { return Shape(1); }\n");
        scratch.put(
            proj / "compile_commands.json",
            "[" + plain_cdb_item(proj_root, proj_root + "/defs.cpp") + ","
                + plain_cdb_item(proj_root, proj_root + "/caller.cpp") + "]");
        const std::string cdb_path = cg::util::norm_path(
            (proj / "compile_commands.json").generic_string());

        db::GraphStore store{":memory:"};
        const auto     sum = run_memory_index(store, proj_root, cdb_path);
        // 丢弃数是 0：plain::ShapeAlias = Shape 的目标按声明取身份，写的是
        // 精确键，不经过按名解析；库里叫 Shape 的符号有两个与此无关。
        // caller.cpp 里对全局 ::Shape(int) 声明的调用是未解析调用点，落表
        // 不计入丢弃数。
        cg::test::check(
            r,
            sum.failed == 0 && sum.unresolved == 0,
            "alias template fixture indexes cleanly with nothing dropped");

        const db::SymId alias_id =
            find_one(store, "plain::ShapeAlias", r, "plain::ShapeAlias");
        const db::SymId tpl_id = find_one(store, "tpl::Shape", r, "tpl::Shape");
        const db::SymId plain_id =
            find_one(store, "plain::Shape", r, "plain::Shape");
        const db::SymId call_guess_id =
            find_one(store, "call_guess", r, "call_guess");
        if (alias_id == 0 || tpl_id == 0 || plain_id == 0 || call_guess_id == 0)
        {
            return;
        }
        check_type_alias_edge_to(
            store,
            r,
            alias_id,
            plain_id,
            "type_alias edge takes the declared target, not the same-name "
            "class template tpl::Shape");
        cg::test::check(
            r,
            db::edges_of(store, call_guess_id, true, db::EdgeType::Calls)
                .empty(),
            "calls edge stays unlinked instead of guessing by name");
    }

    /**
     * @brief 使用边不按裸名认目标：命名空间里的类型只有前置声明、库里没有
     *        它的定义时，返回类型与形参类型对它的提及不连到库里另一个命名
     *        空间（含全局）的同名记录，每次发射各计一条丢弃；定义在另一个
     *        主文件里的类型照常按 1.0 连上。关波与开波两种建库方式结论相同。
     */
    void uses_forward_declaration_not_taken_by_bare_name(R& r)
    {
        const cg::test::ScratchDir scratch = make_temp_scratch("ccg-uses-fwd-");
        const fs::path             proj = scratch.base / "proj";
        const std::string          proj_root =
            cg::util::norm_path(proj.generic_string());
        scratch.put(
            proj / "use_fwd.cpp",
            "namespace alpha {\n"
            "struct Node;\n"
            "}\n"
            "alpha::Node* make_node() { return nullptr; }\n"
            "void take_node(alpha::Node* n) { (void)n; }\n"
            "namespace a {\n"
            "namespace gfx {\n"
            "struct Sym;\n"
            "}\n"
            "}\n"
            "a::gfx::Sym* make_sym() { return nullptr; }\n"
            "namespace alpha {\n"
            "struct Edge;\n"
            "}\n"
            "alpha::Edge* make_edge() { return nullptr; }\n");
        scratch.put(
            proj / "use_def.cpp",
            "struct Node { int v; };\n"
            "namespace gfx {\n"
            "struct Sym { int s; };\n"
            "}\n"
            "namespace alpha {\n"
            "struct Edge { int e; };\n"
            "}\n");
        scratch.put(
            proj / "compile_commands.json",
            "[" + plain_cdb_item(proj_root, proj_root + "/use_fwd.cpp") + ","
                + plain_cdb_item(proj_root, proj_root + "/use_def.cpp") + "]");
        const std::string cdb_path = cg::util::norm_path(
            (proj / "compile_commands.json").generic_string());

        for (const bool wave : {false, true})
        {
            const cg::test::EnvScope wave_env{"CCG_WAVE_SIZE"};
            if (wave)
            {
                wave_env.set("1");
            }
            const std::string arm = wave ? "[wave] " : "[classic] ";
            db::GraphStore    store{":memory:"};
            const auto sum = run_memory_index(store, proj_root, cdb_path);
            // 丢弃数里的 3 是 use_fwd.cpp 三次解析不到的使用边发射：
            // make_node 的返回类型 alpha::Node、take_node 的形参类型
            // alpha::Node、make_sym 的返回类型 a::gfx::Sym。三个站点都在
            // 主文件里，只被这一个翻译单元各发射一次，每次失败各计一条；
            // use_def.cpp 只定义记录、不发射使用边，make_edge 那一条解析
            // 成功不计。
            cg::test::check(
                r,
                sum.failed == 0 && sum.unresolved == 3,
                std::format(
                    "{}uses fixture indexes cleanly and drops the three "
                    "unresolvable uses emissions (failed={}, unresolved={})",
                    arm,
                    sum.failed,
                    sum.unresolved));

            const db::SymId global_node_id = find_one(store, "Node", r, "Node");
            const db::SymId gfx_sym_id =
                find_one(store, "gfx::Sym", r, "gfx::Sym");
            const db::SymId alpha_edge_id =
                find_one(store, "alpha::Edge", r, "alpha::Edge");
            const db::SymId make_node_id =
                find_one(store, "make_node", r, "make_node");
            const db::SymId take_node_id =
                find_one(store, "take_node", r, "take_node");
            const db::SymId make_sym_id =
                find_one(store, "make_sym", r, "make_sym");
            const db::SymId make_edge_id =
                find_one(store, "make_edge", r, "make_edge");
            if (global_node_id == 0 || gfx_sym_id == 0 || alpha_edge_id == 0
                || make_node_id == 0 || take_node_id == 0 || make_sym_id == 0
                || make_edge_id == 0)
            {
                continue;
            }

            const auto global_node = db::get_symbol(store, global_node_id);
            const auto gfx_sym = db::get_symbol(store, gfx_sym_id);
            cg::test::check(
                r,
                global_node.has_value()
                    && global_node->kind == db::SymbolKind::Record
                    && gfx_sym.has_value()
                    && gfx_sym->kind == db::SymbolKind::Record,
                arm + "the bare-name candidates are records in the library");
            const db::FindResult fwd_node =
                db::find_symbols(store, "alpha::Node", db::SymbolFilter{});
            const db::FindResult fwd_sym =
                db::find_symbols(store, "a::gfx::Sym", db::SymbolFilter{});
            cg::test::check(
                r,
                fwd_node.matches.empty() && fwd_sym.matches.empty(),
                arm + "the forward-declared types own no symbol row");
            for (const db::SymId source_fn :
                 {make_node_id, take_node_id, make_sym_id})
            {
                cg::test::check(
                    r,
                    db::edges_of(store, source_fn, true, db::EdgeType::Uses)
                        .empty(),
                    std::format(
                        "{}{} mentions a forward-declared type without a "
                        "definition and has no uses edge",
                        arm,
                        name_of(store, source_fn)));
            }
            const std::vector<db::EdgeRow> make_edge_uses =
                db::edges_of(store, make_edge_id, true, db::EdgeType::Uses);
            cg::test::check(
                r,
                make_edge_uses.size() == 1
                    && make_edge_uses.front().dst == alpha_edge_id
                    && make_edge_uses.front().confidence == 1.0
                    && make_edge_uses.front().attrs
                           == db::edge_attrs::uses_site_return,
                arm
                    + "make_edge -> alpha::Edge uses edge resolves exactly "
                      "across main files");
        }
    }

    /**
     * @brief 类型别名边的目标按声明取身份（夹具 alias，头文件只被一个主文件
     *        包含）：看得到定义的目标按精确键连上、把握 1.0——目标在命名空间里
     *        的记录、另一个别名、枚举、指针与引用与数组包装、类模板的特化；
     *        项目内只有前置声明的目标按名延迟后精确命中（把握 1.0，定义在
     *        另一个主文件里）；目标在项目根之外的记录不进库；没有任何解析
     *        不到的边。
     */
    void type_alias_target_identity_forms(R& r)
    {
        const std::string proj = std::string{alias_fixture_dir} + "/proj";
        const std::string proj_root = cg::util::norm_path(proj);
        const std::string cdb_path =
            cg::util::norm_path(proj + "/compile_commands.json");

        db::GraphStore store{":memory:"};
        const auto     sum = run_memory_index(store, proj_root, cdb_path);
        // 九条别名边全部连上（八个看得到定义的目标带精确键，一个前置声明
        // 按名延迟后命中）；ExtAlias、Count、Holder::value_type 三个不发边
        // 的别名在提取阶段就计为目标在项目之外的丢弃，运行汇总里恰是这三
        // 次（两个翻译单元都没有别的丢弃来源），不进建库阶段的丢弃数。
        cg::test::check(
            r,
            sum.failed == 0 && sum.tus == 2 && sum.unresolved == 0
                && sum.external_dropped == 3
                && sum.edges_by_type[static_cast<int>(db::EdgeType::TypeAlias)]
                       == 9,
            std::format(
                "alias fixture: two TUs, nine type_alias edges, nothing "
                "unresolved, three drops for targets outside the project "
                "(failed={}, tus={}, unresolved={}, outside={}, alias={})",
                sum.failed,
                sum.tus,
                sum.unresolved,
                sum.external_dropped,
                sum.edges_by_type[static_cast<int>(db::EdgeType::TypeAlias)]));

        // 接着不强制再跑一遍：两个翻译单元都没过时，这次运行没有提取任何
        // 翻译单元，这个数是 0——它只数本次运行真正提取过的翻译单元；库里
        // 的九条别名边照旧。
        {
            cg::graph::IndexOptions opt;
            opt.roots = {proj_root};
            opt.progress = false;
            opt.compile_db_path = cdb_path;
            const cg::graph::IndexSummary again =
                run_index_commands(store, opt, cg::clang::load(cdb_path, {}));
            cg::test::check(
                r,
                again.mode == "incremental" && again.fresh == 0
                    && again.stale == 0 && again.external_dropped == 0
                    && again.edges_by_type[static_cast<int>(
                           db::EdgeType::TypeAlias)]
                           == 9,
                std::format(
                    "alias fixture: a run that extracts nothing reports no "
                    "drop for targets outside the project (mode={}, fresh={}, "
                    "stale={}, outside={}, alias={})",
                    again.mode,
                    again.fresh,
                    again.stale,
                    again.external_dropped,
                    again.edges_by_type[static_cast<int>(
                        db::EdgeType::TypeAlias)]));
        }

        const db::SymId rec =
            find_one(store, "af::inner::Rec", r, "af::inner::Rec");
        const db::SymId rec_alias =
            find_one(store, "af::RecAlias", r, "af::RecAlias");
        const db::SymId hue = find_one(store, "af::Hue", r, "af::Hue");
        const db::SymId box = find_one(store, "af::Box", r, "af::Box");
        const db::SymId late =
            find_one(store, "af::later::Late", r, "af::later::Late");
        cg::test::check(
            r,
            db::find_symbols(store, "ext::Ext", db::SymbolFilter{})
                .matches.empty(),
            "the record declared outside the project roots owns no symbol");

        // 每个别名恰一条外出类型别名边，连到下面点名的目标，把握 1.0。
        struct Form
        {
            std::string_view alias;
            db::SymId        target;
            std::string_view what;
        };
        const std::array<Form, 9> forms{{
            {"af::RecAlias", rec, "record in a namespace"},
            {"af::RecPtr", rec, "pointer wrapper"},
            {"af::RecRef", rec, "reference wrapper"},
            {"af::RecArr", rec, "array wrapper"},
            {"af::Elab", rec, "elaborated keyword"},
            {"af::RecAgain", rec_alias, "another alias"},
            {"af::HueAlias", hue, "enumeration"},
            {"af::IntBox", box, "class template specialization -> primary"},
            {"af::LateAlias", late, "project-internal forward declaration"},
        }};
        for (const Form& form : forms)
        {
            check_type_alias_edge_to(
                store,
                r,
                find_one(store, form.alias, r, form.alias),
                form.target,
                form.what);
        }
    }

    const cg::test::Registrar reg_alias_target_forms{
        "graph.type_alias_target_identity_forms",
        &type_alias_target_identity_forms};

    /**
     * @brief 类模板的成员当类型别名边的目标：只有源码里写出来的成员（普通
     *        类的成员、显式全特化的成员）有节点，别名连到它、把握 1.0；从
     *        模板成员实例化出来的目标（类模板实例的成员、偏特化实例的成
     *        员、成员类模板实例的成员、显式实例化定义的成员）不发边，所以
     *        没有任何解析不到的边，库里也没有带实例实参的成员节点。
     */
    void type_alias_target_template_member_forms(R& r)
    {
        const std::string proj =
            std::string{alias_fixture_dir} + "/member/proj";
        const std::string proj_root = cg::util::norm_path(proj);
        const std::string cdb_path =
            cg::util::norm_path(proj + "/compile_commands.json");

        db::GraphStore store{":memory:"};
        const auto     sum = run_memory_index(store, proj_root, cdb_path);
        // 四条别名边全部连上（目标都是写出来的成员，带精确键）；五个实例化
        // 成员目标不发边、不进任何计数。
        cg::test::check(
            r,
            sum.failed == 0 && sum.tus == 1 && sum.unresolved == 0
                && sum.edges_by_type[static_cast<int>(db::EdgeType::TypeAlias)]
                       == 4,
            std::format(
                "member-target fixture: one TU, four type_alias edges, "
                "nothing unresolved (failed={}, tus={}, unresolved={}, "
                "alias={})",
                sum.failed,
                sum.tus,
                sum.unresolved,
                sum.edges_by_type[static_cast<int>(db::EdgeType::TypeAlias)]));

        const db::SymId leaf =
            find_one(store, "am::Plain::leaf", r, "am::Plain::leaf");
        const db::SymId kind =
            find_one(store, "am::Plain::Kind", r, "am::Plain::Kind");
        const db::SymId spec_ptype = find_one(
            store,
            "am::Host<char>::ptype",
            r,
            "am::Host<char>::ptype");
        const db::SymId spec_penum = find_one(
            store,
            "am::Host<char>::Penum",
            r,
            "am::Host<char>::Penum");

        // 写出来的成员：别名恰一条外出类型别名边，连到它，把握 1.0。
        struct Linked
        {
            std::string_view alias;
            db::SymId        target;
            std::string_view what;
        };
        const std::array<Linked, 4> linked{{
            {"am::PlainLeaf", leaf, "member alias of a plain class"},
            {"am::PlainKind", kind, "member enum of a plain class"},
            {"am::ExplicitAlias",
             spec_ptype,
             "member alias of an explicit specialization"},
            {"am::ExplicitEnum",
             spec_penum,
             "member enum of an explicit specialization"},
        }};
        for (const Linked& form : linked)
        {
            check_type_alias_edge_to(
                store,
                r,
                find_one(store, form.alias, r, form.alias),
                form.target,
                form.what);
        }

        // 实例化成员目标：别名自己有节点，没有外出类型别名边；库里没有带
        // 实例实参的成员节点。
        for (const std::string_view silent :
             {"am::ImplicitAlias",
              "am::PartialAlias",
              "am::ImplicitEnum",
              "am::InstDefAlias",
              "am::NestedAlias"})
        {
            const db::SymId alias_id = find_one(store, silent, r, silent);
            if (alias_id == 0)
            {
                continue;
            }
            const std::vector<db::EdgeRow> edges =
                db::edges_of(store, alias_id, true, db::EdgeType::TypeAlias);
            cg::test::check(
                r,
                edges.empty(),
                std::format("{} has no outgoing type_alias edge", silent));
        }
        cg::test::check(
            r,
            db::find_symbols(store, "am::Host<int>::ptype", db::SymbolFilter{})
                    .matches.empty()
                && db::find_symbols(
                       store,
                       "am::Host<int*>::ptype",
                       db::SymbolFilter{})
                       .matches.empty(),
            "members of template instances own no symbols");
    }

    const cg::test::Registrar reg_alias_member_forms{
        "graph.type_alias_target_template_member_forms",
        &type_alias_target_template_member_forms};

    /**
     * @brief C 语言惯用的同名句柄（typedef struct X X;）当类型别名边的
     *        目标：别名与记录同名、同命名空间、同父类，只差类别。按名延迟
     *        的边连到另一个主文件里的定义（记录与枚举都是），把握 1.0，
     *        不连到别名自己，也不连到另一个命名空间里的同名记录；项目里
     *        只有前置声明的句柄解析不到，计入丢弃数；目标就是别名自己的
     *        重复声明没有边。全库没有起点与终点相同的类型别名边。关波与
     *        开波两种建库方式结论相同。
     */
    void type_alias_same_name_handle_never_self_loop(R& r)
    {
        const std::string proj = std::string{alias_fixture_dir} + "/idiom/proj";
        const std::string proj_root = cg::util::norm_path(proj);
        const std::string cdb_path =
            cg::util::norm_path(proj + "/compile_commands.json");

        for (const bool wave : {false, true})
        {
            const cg::test::EnvScope wave_env{"CCG_WAVE_SIZE"};
            if (wave)
            {
                wave_env.set("1");
            }
            const std::string arm = wave ? "[wave] " : "[classic] ";
            db::GraphStore    store{":memory:"};
            const auto sum = run_memory_index(store, proj_root, cdb_path);
            // 类型别名边五条：Early、Late 带精确键；Named、hid::S、
            // hid::Color 按名延迟后命中另一个主文件里的定义。丢弃数 2：
            // Never 与 hid::Gone 在项目里只有前置声明、没有定义。Again
            // 的两个声明不发边，不计丢弃。
            cg::test::check(
                r,
                sum.failed == 0 && sum.tus == 2 && sum.unresolved == 2
                    && sum.edges_by_type[static_cast<int>(
                           db::EdgeType::TypeAlias)]
                           == 5,
                std::format(
                    "{}handle fixture: two TUs, five type_alias edges, two "
                    "unresolved (failed={}, tus={}, unresolved={}, alias={})",
                    arm,
                    sum.failed,
                    sum.tus,
                    sum.unresolved,
                    sum.edges_by_type[static_cast<int>(
                        db::EdgeType::TypeAlias)]));

            const std::vector<db::EdgeRow> alias_edges =
                db::edges_of_type(store, db::EdgeType::TypeAlias);
            std::size_t self_loops = 0;
            for (const db::EdgeRow& e : alias_edges)
            {
                self_loops += e.src == e.dst ? 1 : 0;
            }
            cg::test::check(
                r,
                self_loops == 0,
                std::format(
                    "{}no type_alias edge joins a symbol to itself (got {})",
                    arm,
                    self_loops));

            // 五条边各一条，连到下面点名的目标，把握 1.0。两端的键都只比
            // 前三段（类别、作用域、名字），目标文件只比末尾的文件名。
            struct Linked
            {
                std::string_view src_key;
                std::string_view dst_key;
                std::string_view dst_file;
            };
            const std::array<Linked, 5> linked{{
                {"type_alias||Early|", "record||Early|", "handle.hpp"},
                {"type_alias||Late|", "record||Late|", "handle.hpp"},
                {"type_alias||Named|", "record||Named|", "handle_def.cpp"},
                {"type_alias|hid|S|", "record|hid|S|", "handle_def.cpp"},
                {"type_alias|hid|Color|", "enum|hid|Color|", "handle_def.cpp"},
            }};
            for (const Linked& form : linked)
            {
                std::size_t found = 0;
                bool        exact = false;
                for (const db::EdgeRow& e : alias_edges)
                {
                    const auto src = db::get_symbol(store, e.src);
                    if (!src.has_value()
                        || !src->unique_key.starts_with(form.src_key))
                    {
                        continue;
                    }
                    ++found;
                    const auto dst = db::get_symbol(store, e.dst);
                    exact = dst.has_value()
                            && dst->unique_key.starts_with(form.dst_key)
                            && dst->file.ends_with(form.dst_file)
                            && e.confidence == 1.0;
                }
                cg::test::check(
                    r,
                    found == 1 && exact,
                    std::format(
                        "{}{} -> {} defined in {} exactly",
                        arm,
                        form.src_key,
                        form.dst_key,
                        form.dst_file));
            }

            // 没有外出类型别名边的三个别名都是符号：从未定义的 Never 与
            // hid::Gone（它们的边解析不到，计入丢弃数），以及重复声明、
            // 目标就是自己的 Again。
            for (const std::string_view silent :
                 {"type_alias||Never|",
                  "type_alias|hid|Gone|",
                  "type_alias||Again|"})
            {
                std::size_t symbols = 0;
                std::size_t edges = 0;
                for (const db::IndexRow& row : db::all_symbol_index_rows(store))
                {
                    if (!row.unique_key.starts_with(silent))
                    {
                        continue;
                    }
                    ++symbols;
                    edges += db::edges_of(
                                 store,
                                 row.id,
                                 true,
                                 db::EdgeType::TypeAlias)
                                 .size();
                }
                cg::test::check(
                    r,
                    symbols == 1 && edges == 0,
                    std::format(
                        "{}{} is one symbol without an outgoing type_alias "
                        "edge (symbols={}, edges={})",
                        arm,
                        silent,
                        symbols,
                        edges));
            }

            // 另一个命名空间里的同名记录与全局句柄的延迟边无关：它没有
            // 进入的类型别名边。
            const db::SymId other_named =
                find_one(store, "other::Named", r, "other::Named");
            cg::test::check(
                r,
                other_named != 0
                    && db::edges_of(
                           store,
                           other_named,
                           false,
                           db::EdgeType::TypeAlias)
                           .empty(),
                arm
                    + "the same-named record in another namespace is not "
                      "taken by bare name");
        }
    }

    const cg::test::Registrar reg_alias_handle_idiom{
        "graph.type_alias_same_name_handle_never_self_loop",
        &type_alias_same_name_handle_never_self_loop};

    /**
     * @brief
     * 验证图查询层的模板实例过滤、调用者实例标注、预算截断计数与未解析调用。
     */
    void template_query_budget_and_inst_calls(R& r)
    {
        const cg::test::ScratchDir scratch =
            make_temp_scratch("ccg-graph-tpl-query-");
        const fs::path root = scratch.base / "src";
        scratch.put(
            root / "tmpl.hpp",
            "namespace tq {\n"
            "void shared_helper();\n"
            "void pick(int);\n"
            "void pick(double);\n"
            "void pick(char);\n"
            "template <typename T>\n"
            "void blend(T v) {\n"
            "    shared_helper();\n"
            "    pick(v);\n"
            "}\n"
            "template <typename T>\n"
            "void idle_tpl(T v) { pick(v); }\n"
            "}\n");
        scratch.put(
            root / "main.cpp",
            "#include \"tmpl.hpp\"\n"
            "namespace tq {\n"
            "void shared_helper() {}\n"
            "void pick(int) {}\n"
            "void pick(double) {}\n"
            "void pick(char) {}\n"
            "void c_int() { blend(1); }\n"
            "void c_dbl() { blend(1.5); }\n"
            "void c_chr() { blend('a'); }\n"
            "void c_mix() { blend(2); blend(2.5); }\n"
            "}\n");
        const std::string root_norm =
            cg::util::norm_path(fs::absolute(root).generic_string());
        const fs::path cdb = root / "compile_commands.json";
        scratch.put(
            cdb,
            "["
                + lang_cdb_item(
                    root_norm,
                    root_norm + "/main.cpp",
                    "c++",
                    "-std=c++23")
                + "]");

        // 预算充足：三个实例全走查，验证 callees 并集/单实例过滤与 callers
        // 实例标注。
        {
            db::GraphStore store{":memory:"};
            const auto sum = run_memory_index(store, root_norm, cdb.string());
            cg::test::check(r, sum.failed == 0, "tpl-query index succeeded");
            const db::SymId blend_id =
                find_one(store, "tq::blend", r, "tq::blend");
            const db::SymId idle_id =
                find_one(store, "tq::idle_tpl", r, "tq::idle_tpl");
            const db::SymId helper_id =
                find_one(store, "tq::shared_helper", r, "tq::shared_helper");
            const db::SymId c_int_id =
                find_one(store, "tq::c_int", r, "tq::c_int");
            const db::SymId c_dbl_id =
                find_one(store, "tq::c_dbl", r, "tq::c_dbl");
            const db::SymId c_mix_id =
                find_one(store, "tq::c_mix", r, "tq::c_mix");
            if (blend_id != 0 && idle_id != 0)
            {
                const cg::graph::NeighborsResult union_callees =
                    cg::graph::callees(store, blend_id);
                cg::test::check(
                    r,
                    union_callees.template_info.is_template
                        && union_callees.template_info.instances.size() == 3
                        && union_callees.template_info.truncated_instances == 0
                        && union_callees.entries.size() == 4,
                    "callees(blend) returns union of 3 instances plus helper");

                std::string int_usr;
                for (const db::TemplateSeenInstRow& inst :
                     union_callees.template_info.instances)
                {
                    if (inst.inst_display == "tq::blend<int>")
                    {
                        int_usr = inst.inst_usr;
                    }
                }
                cg::test::check(
                    r,
                    !int_usr.empty(),
                    "found tq::blend<int> instance USR");
                const cg::graph::NeighborsResult int_callees =
                    cg::graph::callees(
                        store,
                        blend_id,
                        1,
                        true,
                        cg::graph::DispatchMode::Precise,
                        int_usr);
                cg::test::check(
                    r,
                    int_callees.entries.size() == 2
                        && int_callees.template_info.selected_inst_display
                               == "tq::blend<int>",
                    "callees(blend<int>) returns helper plus pick(int) only");
                bool has_helper = false;
                for (const cg::graph::NeighborEntry& e : int_callees.entries)
                {
                    if (e.id == helper_id)
                    {
                        has_helper = true;
                    }
                }
                cg::test::check(
                    r,
                    has_helper,
                    "callees(blend<int>) keeps non-dependent shared_helper");

                const cg::graph::NeighborsResult all_callers =
                    cg::graph::callers(store, blend_id);
                cg::test::check(
                    r,
                    all_callers.entries.size() == 4
                        && all_callers.unresolved_calls.empty(),
                    "callers(blend) lists all 4 callers and no unresolved "
                    "calls");
                bool c_int_annotated = false;
                bool c_mix_annotated = false;
                for (const cg::graph::NeighborEntry& e : all_callers.entries)
                {
                    if (e.id == c_int_id
                        && e.template_instances
                               == std::vector<std::string>{"tq::blend<int>"})
                    {
                        c_int_annotated = true;
                    }
                    if (e.id == c_mix_id && e.template_instances.size() == 2)
                    {
                        c_mix_annotated = true;
                    }
                }
                cg::test::check(
                    r,
                    c_int_annotated && c_mix_annotated,
                    "callers(blend) annotates each caller with its "
                    "instantiation(s)");

                const cg::graph::NeighborsResult int_callers =
                    cg::graph::callers(
                        store,
                        blend_id,
                        1,
                        true,
                        cg::graph::DispatchMode::Precise,
                        int_usr);
                bool has_c_int = false;
                bool has_c_dbl = false;
                bool has_c_mix = false;
                for (const cg::graph::NeighborEntry& e : int_callers.entries)
                {
                    has_c_int = has_c_int || e.id == c_int_id;
                    has_c_dbl = has_c_dbl || e.id == c_dbl_id;
                    has_c_mix = has_c_mix || e.id == c_mix_id;
                }
                cg::test::check(
                    r,
                    int_callers.entries.size() == 2 && has_c_int && has_c_mix
                        && !has_c_dbl,
                    "callers(blend<int>) keeps only callers of blend<int>");

                const cg::graph::NeighborsResult idle_callees =
                    cg::graph::callees(store, idle_id);
                cg::test::check(
                    r,
                    idle_callees.template_info.is_template
                        && idle_callees.template_info.instances.empty()
                        && idle_callees.entries.empty()
                        && idle_callees.unresolved_calls.size() == 1,
                    "uninstantiated template reports empty instances and "
                    "unresolved call");

                const cg::graph::ContextView ctx_view =
                    cg::graph::context(store, idle_id);
                cg::test::check(
                    r,
                    ctx_view.template_info.is_template
                        && ctx_view.unresolved_calls.size() == 1,
                    "context(idle_tpl) carries template info and unresolved "
                    "calls");
            }
        }

        // 预算收紧为 1：三个实例里 2 个被预算截断，truncated_instances 必须为
        // 2。
        {
            const cg::test::EnvScope budget_env{"CCG_TEST_INST_BODY_BUDGET"};
            budget_env.set("1");
            db::GraphStore store{":memory:"};
            const auto sum = run_memory_index(store, root_norm, cdb.string());
            budget_env.restore();
            cg::test::check(
                r,
                sum.failed == 0 && sum.inst_bodies_truncated == 2,
                "budget=1 truncates 2 of 3 instantiations");
            const db::SymId blend_id =
                find_one(store, "tq::blend", r, "tq::blend (budget=1)");
            if (blend_id != 0)
            {
                const cg::graph::NeighborsResult res =
                    cg::graph::callees(store, blend_id);
                cg::test::check(
                    r,
                    res.template_info.is_template
                        && res.template_info.instances.size() == 3
                        && res.template_info.truncated_instances == 2,
                    "callees(blend) reports 3 seen and 2 budget-truncated "
                    "instantiations");
            }
        }
    }

    /**
     * @brief
     * 验证外层模板显式调用非重载内层模板的实例记录，以及兄弟派生类虚覆写在单实例
     * callees 过滤时不互串。
     */
    void template_nested_and_virtual_sibling_filter(R& r)
    {
        const cg::test::ScratchDir scratch =
            make_temp_scratch("ccg-graph-tpl-nested-virt-");
        const fs::path root = scratch.base / "src";
        scratch.put(
            root / "nv.hpp",
            "namespace nv {\n"
            "void sink(int);\n"
            "void sink(double);\n"
            "template <typename T>\n"
            "void inner(T x) { sink(x); }\n"
            "template <typename T>\n"
            "void outer(T x) { inner<T>(x); }\n"
            "struct Base { virtual void run(); };\n"
            "struct DerA : Base { void run() override; };\n"
            "struct DerB : Base { void run() override; };\n"
            "template <typename T>\n"
            "void invoke(T& x) { x.run(); }\n"
            "}\n");
        scratch.put(
            root / "main.cpp",
            "#include \"nv.hpp\"\n"
            "namespace nv {\n"
            "void sink(int) {}\n"
            "void sink(double) {}\n"
            "void Base::run() {}\n"
            "void DerA::run() {}\n"
            "void DerB::run() {}\n"
            "void drive() {\n"
            "    outer(1);\n"
            "    outer(1.5);\n"
            "    DerA a; DerB b; Base base;\n"
            "    invoke(a);\n"
            "    invoke(b);\n"
            "    invoke(base);\n"
            "}\n"
            "}\n");
        const std::string root_norm =
            cg::util::norm_path(fs::absolute(root).generic_string());
        const fs::path cdb = root / "compile_commands.json";
        scratch.put(
            cdb,
            "["
                + lang_cdb_item(
                    root_norm,
                    root_norm + "/main.cpp",
                    "c++",
                    "-std=c++23")
                + "]");

        db::GraphStore store{":memory:"};
        const auto     sum = run_memory_index(store, root_norm, cdb.string());
        cg::test::check(r, sum.failed == 0, "nv fixture indexed cleanly");

        const db::SymId inner_id = find_one(store, "nv::inner", r, "nv::inner");
        const db::SymId outer_id = find_one(store, "nv::outer", r, "nv::outer");
        const db::SymId invoke_id =
            find_one(store, "nv::invoke", r, "nv::invoke");
        const db::SymId base_run =
            find_one(store, "nv::Base::run", r, "nv::Base::run");
        const db::SymId dera_run =
            find_one(store, "nv::DerA::run", r, "nv::DerA::run");
        const db::SymId derb_run =
            find_one(store, "nv::DerB::run", r, "nv::DerB::run");
        if (inner_id == 0 || outer_id == 0 || invoke_id == 0 || base_run == 0
            || dera_run == 0 || derb_run == 0)
        {
            return;
        }

        // 嵌套非重载模板调用：outer<T> 里的 inner<T>(x) 必须被记入实例调用点。
        const cg::graph::NeighborsResult inner_callers =
            cg::graph::callers(store, inner_id);
        std::string inner_int_usr;
        for (const db::TemplateSeenInstRow& inst :
             inner_callers.template_info.instances)
        {
            if (inst.inst_display == "nv::inner<int>")
            {
                inner_int_usr = inst.inst_usr;
            }
        }
        bool outer_has_both_insts = false;
        for (const cg::graph::NeighborEntry& e : inner_callers.entries)
        {
            if (e.id == outer_id && e.template_instances.size() == 2
                && std::ranges::find(e.template_instances, "nv::inner<int>")
                       != e.template_instances.end()
                && std::ranges::find(e.template_instances, "nv::inner<double>")
                       != e.template_instances.end())
            {
                outer_has_both_insts = true;
            }
        }
        cg::test::check(
            r,
            outer_has_both_insts,
            "callers(inner) annotates outer with both inner<int> and "
            "inner<double>");
        cg::test::check(
            r,
            !inner_int_usr.empty(),
            "found nv::inner<int> instance USR");
        const cg::graph::NeighborsResult inner_int_callers = cg::graph::callers(
            store,
            inner_id,
            1,
            true,
            cg::graph::DispatchMode::Precise,
            inner_int_usr);
        cg::test::check(
            r,
            inner_int_callers.entries.size() == 1
                && inner_int_callers.entries.front().id == outer_id,
            "callers(inner<int>) keeps outer as caller");

        // 兄弟派生类虚覆写：callees(invoke<DerA>) 只放行 DerA::run，不混入
        // DerB::run；callees(invoke<Base>) 放行整棵覆写子树。
        const auto invoke_info =
            cg::graph::load_template_query_info(store, invoke_id);
        std::string dera_usr;
        std::string base_usr;
        for (const db::TemplateSeenInstRow& inst : invoke_info.instances)
        {
            if (inst.inst_display == "nv::invoke<nv::DerA>")
            {
                dera_usr = inst.inst_usr;
            }
            if (inst.inst_display == "nv::invoke<nv::Base>")
            {
                base_usr = inst.inst_usr;
            }
        }
        cg::test::check(
            r,
            !dera_usr.empty() && !base_usr.empty(),
            "found invoke<DerA> and invoke<Base> instance USRs");
        const cg::graph::NeighborsResult dera_callees = cg::graph::callees(
            store,
            invoke_id,
            1,
            true,
            cg::graph::DispatchMode::Precise,
            dera_usr);
        bool dera_has_a = false;
        bool dera_has_b = false;
        for (const cg::graph::NeighborEntry& e : dera_callees.entries)
        {
            dera_has_a = dera_has_a || e.id == dera_run;
            dera_has_b = dera_has_b || e.id == derb_run;
        }
        cg::test::check(
            r,
            dera_has_a && !dera_has_b,
            "callees(invoke<DerA>) keeps DerA::run and excludes sibling "
            "DerB::run");

        const cg::graph::NeighborsResult base_callees = cg::graph::callees(
            store,
            invoke_id,
            1,
            true,
            cg::graph::DispatchMode::Precise,
            base_usr);
        bool base_has_base = false;
        bool base_has_a = false;
        bool base_has_b = false;
        for (const cg::graph::NeighborEntry& e : base_callees.entries)
        {
            base_has_base = base_has_base || e.id == base_run;
            base_has_a = base_has_a || e.id == dera_run;
            base_has_b = base_has_b || e.id == derb_run;
        }
        cg::test::check(
            r,
            base_has_base && base_has_a && base_has_b,
            "callees(invoke<Base>) keeps full override subtree");
    }

    /** @brief 检查邻居结果里是否包含指定符号编号。 */
    [[nodiscard]]
    auto has_neighbor_id(const cg::graph::NeighborsResult& res, db::SymId id)
        -> bool
    {
        return depth_in(res, id) > 0;
    }

    /** @brief 检查上下文出边里是否包含指定目标符号编号。 */
    [[nodiscard]]
    auto has_context_outgoing_id(
        const cg::graph::ContextView& ctx,
        db::SymId                     id) -> bool
    {
        for (const cg::graph::ContextEdge& e : ctx.outgoing)
        {
            if (e.edge.dst == id)
            {
                return true;
            }
        }
        return false;
    }

    /** @brief 检查上下文入边里是否包含指定来源符号编号。 */
    [[nodiscard]]
    auto has_context_incoming_id(
        const cg::graph::ContextView& ctx,
        db::SymId                     id) -> bool
    {
        for (const cg::graph::ContextEdge& e : ctx.incoming)
        {
            if (e.edge.src == id)
            {
                return true;
            }
        }
        return false;
    }

    /**
     * @brief 按单个模板实例查调用者时，虚派发入边同样按该实例的派发站点
     *        过滤；并集查询保留全部调用者，非模板调用者不被误杀。
     */
    void template_virtual_callers_inst_filter(R& r)
    {
        const cg::test::ScratchDir scratch =
            make_temp_scratch("ccg-graph-tpl-virt-callers-");
        const fs::path proj_root = scratch.base / "proj";
        scratch.put(
            proj_root / "main.cpp",
            "namespace vf {\n"
            "template <class T>\n"
            "struct Box {\n"
            "    virtual ~Box() = default;\n"
            "    virtual int run() const { return 0; }\n"
            "};\n"
            "int call_int() {\n"
            "    Box<int> b;\n"
            "    const Box<int>& r = b;\n"
            "    return r.run();\n"
            "}\n"
            "int call_dbl() {\n"
            "    Box<double> b;\n"
            "    const Box<double>& r = b;\n"
            "    return r.run();\n"
            "}\n"
            "int plain_entry() { return call_int() + call_dbl(); }\n"
            "}\n");
        const std::string root_norm =
            cg::util::norm_path(fs::absolute(proj_root).generic_string());
        const fs::path cdb_path = proj_root / "compile_commands.json";
        scratch.put(
            cdb_path,
            "["
                + lang_cdb_item(
                    root_norm,
                    root_norm + "/main.cpp",
                    "c++",
                    "-std=c++23")
                + "]");

        db::GraphStore store{":memory:"};
        const auto sum = run_memory_index(store, root_norm, cdb_path.string());
        cg::test::check(
            r,
            sum.failed == 0,
            "class-template virtual callers fixture indexes cleanly");

        const db::SymId box_run =
            find_one(store, "vf::Box::run", r, "vf::Box::run");
        const db::SymId call_int_id =
            find_one(store, "vf::call_int", r, "vf::call_int");
        const db::SymId call_dbl_id =
            find_one(store, "vf::call_dbl", r, "vf::call_dbl");
        if (box_run == 0 || call_int_id == 0 || call_dbl_id == 0)
        {
            return;
        }
        const auto  info = cg::graph::load_template_query_info(store, box_run);
        std::string int_usr;
        std::string dbl_usr;
        for (const db::TemplateSeenInstRow& inst : info.instances)
        {
            if (inst.inst_display == "vf::Box<int>::run")
            {
                int_usr = inst.inst_usr;
            }
            if (inst.inst_display == "vf::Box<double>::run")
            {
                dbl_usr = inst.inst_usr;
            }
        }
        cg::test::check(
            r,
            !int_usr.empty() && !dbl_usr.empty(),
            "found Box<int>::run and Box<double>::run instance USRs");

        const auto union_callers = cg::graph::callers(store, box_run);
        cg::test::check(
            r,
            union_callers.entries.size() == 2
                && has_neighbor_id(union_callers, call_int_id)
                && has_neighbor_id(union_callers, call_dbl_id),
            "callers(Box::run) union includes both instance callers");

        if (!int_usr.empty())
        {
            const auto int_callers = cg::graph::callers(
                store,
                box_run,
                1,
                true,
                cg::graph::DispatchMode::Precise,
                int_usr);
            cg::test::check(
                r,
                int_callers.entries.size() == 1
                    && int_callers.entries.front().id == call_int_id,
                "callers(Box<int>::run) keeps only the Box<int> caller");
            const auto int_ctx = cg::graph::context(
                store,
                box_run,
                true,
                cg::graph::DispatchMode::Precise,
                int_usr);
            cg::test::check(
                r,
                has_context_incoming_id(int_ctx, call_int_id)
                    && !has_context_incoming_id(int_ctx, call_dbl_id),
                "context(Box<int>::run) incoming keeps only the Box<int> "
                "caller");
        }
        if (!dbl_usr.empty())
        {
            const auto dbl_callers = cg::graph::callers(
                store,
                box_run,
                1,
                true,
                cg::graph::DispatchMode::Precise,
                dbl_usr);
            cg::test::check(
                r,
                dbl_callers.entries.size() == 1
                    && dbl_callers.entries.front().id == call_dbl_id,
                "callers(Box<double>::run) keeps only the Box<double> caller");
        }
    }

    /**
     * @brief 单实例查询面向未覆写中间派生类时的虚派发目标裁剪：
     *        - 纯虚基类下 MidB 具备 LeafB 动态类型证据时，callees 与 context
     *          均只保留 LeafB::run，绝不混入无关兄弟分支 LeafA::run；
     *        - 纯虚基类下无派生实现的 MidC 实例不混入任何兄弟分支目标；
     *        - 非纯虚基类实现下未覆写中间类 Mid2B 保留继承自 Base2::go 的最
     *          终实现，同时剔除兄弟分支 Leaf2A::go。
     */
    void template_virtual_mid_unoverridden_inst_filter(R& r)
    {
        const cg::test::ScratchDir scratch =
            make_temp_scratch("ccg-graph-tpl-virt-mid-filter-");
        const fs::path proj_root = scratch.base / "proj";
        scratch.put(
            proj_root / "main.cpp",
            "namespace mf {\n"
            "struct Base {\n"
            "    virtual ~Base() = default;\n"
            "    virtual int run() const = 0;\n"
            "};\n"
            "struct MidA : Base {};\n"
            "struct LeafA : MidA { int run() const override { return 1; } };\n"
            "struct MidB : Base {};\n"
            "struct LeafB : MidB { int run() const override { return 2; } };\n"
            "struct MidC : Base {};\n"
            "template <class T>\n"
            "int call_ref(const T& x) { return x.run(); }\n"
            "int via_a() { LeafA a; return call_ref(a); }\n"
            "int via_b() { LeafB b; const MidB& mb = b; return call_ref(mb); "
            "}\n"
            "int via_c(const MidC& mc) { return call_ref(mc); }\n"
            "\n"
            "struct Base2 {\n"
            "    virtual ~Base2() = default;\n"
            "    virtual int go() const { return 10; }\n"
            "};\n"
            "struct Mid2A : Base2 {};\n"
            "struct Leaf2A : Mid2A { int go() const override { return 20; } "
            "};\n"
            "struct Mid2B : Base2 {};\n"
            "template <class T>\n"
            "int call_go(const T& x) { return x.go(); }\n"
            "int via_2a() { Leaf2A a; return call_go(a); }\n"
            "int via_2b() { Mid2B b; return call_go(b); }\n"
            "}\n");
        const std::string root_norm =
            cg::util::norm_path(fs::absolute(proj_root).generic_string());
        const fs::path cdb_path = proj_root / "compile_commands.json";
        scratch.put(
            cdb_path,
            "["
                + lang_cdb_item(
                    root_norm,
                    root_norm + "/main.cpp",
                    "c++",
                    "-std=c++23")
                + "]");

        db::GraphStore store{":memory:"};
        const auto sum = run_memory_index(store, root_norm, cdb_path.string());
        cg::test::check(
            r,
            sum.failed == 0,
            "mid-unoverridden virtual filter fixture indexes cleanly");

        const db::SymId call_ref_id =
            find_one(store, "mf::call_ref", r, "mf::call_ref");
        const db::SymId leaf_a_run =
            find_one(store, "mf::LeafA::run", r, "mf::LeafA::run");
        const db::SymId leaf_b_run =
            find_one(store, "mf::LeafB::run", r, "mf::LeafB::run");
        const db::SymId call_go_id =
            find_one(store, "mf::call_go", r, "mf::call_go");
        const db::SymId base2_go =
            find_one(store, "mf::Base2::go", r, "mf::Base2::go");
        const db::SymId leaf2a_go =
            find_one(store, "mf::Leaf2A::go", r, "mf::Leaf2A::go");
        if (call_ref_id == 0 || leaf_a_run == 0 || leaf_b_run == 0
            || call_go_id == 0 || base2_go == 0 || leaf2a_go == 0)
        {
            return;
        }

        const auto call_ref_info =
            cg::graph::load_template_query_info(store, call_ref_id);
        std::string mid_b_usr;
        std::string mid_c_usr;
        std::string leaf_a_usr;
        for (const db::TemplateSeenInstRow& inst : call_ref_info.instances)
        {
            if (inst.inst_display == "mf::call_ref<mf::MidB>")
            {
                mid_b_usr = inst.inst_usr;
            }
            if (inst.inst_display == "mf::call_ref<mf::MidC>")
            {
                mid_c_usr = inst.inst_usr;
            }
            if (inst.inst_display == "mf::call_ref<mf::LeafA>")
            {
                leaf_a_usr = inst.inst_usr;
            }
        }
        cg::test::check(
            r,
            !mid_b_usr.empty() && !mid_c_usr.empty() && !leaf_a_usr.empty(),
            "found call_ref<MidB>, call_ref<MidC> and call_ref<LeafA> USRs");

        const auto mid_b_callees = cg::graph::callees(
            store,
            call_ref_id,
            1,
            true,
            cg::graph::DispatchMode::Precise,
            mid_b_usr);
        cg::test::check(
            r,
            mid_b_callees.entries.size() == 1
                && has_neighbor_id(mid_b_callees, leaf_b_run)
                && !has_neighbor_id(mid_b_callees, leaf_a_run),
            "callees(call_ref<MidB>) keeps LeafB::run and excludes sibling "
            "LeafA::run");

        const auto mid_b_ctx = cg::graph::context(
            store,
            call_ref_id,
            true,
            cg::graph::DispatchMode::Precise,
            mid_b_usr);
        cg::test::check(
            r,
            has_context_outgoing_id(mid_b_ctx, leaf_b_run)
                && !has_context_outgoing_id(mid_b_ctx, leaf_a_run),
            "context(call_ref<MidB>) outgoing keeps LeafB::run and excludes "
            "LeafA::run");

        const auto mid_c_callees = cg::graph::callees(
            store,
            call_ref_id,
            1,
            true,
            cg::graph::DispatchMode::Precise,
            mid_c_usr);
        cg::test::check(
            r,
            mid_c_callees.entries.empty(),
            "callees(call_ref<MidC>) has no callees and excludes sibling "
            "branches");

        const auto mid_c_ctx = cg::graph::context(
            store,
            call_ref_id,
            true,
            cg::graph::DispatchMode::Precise,
            mid_c_usr);
        cg::test::check(
            r,
            !has_context_outgoing_id(mid_c_ctx, leaf_a_run)
                && !has_context_outgoing_id(mid_c_ctx, leaf_b_run),
            "context(call_ref<MidC>) outgoing excludes sibling LeafA/LeafB");

        const auto leaf_a_callees = cg::graph::callees(
            store,
            call_ref_id,
            1,
            true,
            cg::graph::DispatchMode::Precise,
            leaf_a_usr);
        cg::test::check(
            r,
            leaf_a_callees.entries.size() == 1
                && has_neighbor_id(leaf_a_callees, leaf_a_run)
                && !has_neighbor_id(leaf_a_callees, leaf_b_run),
            "callees(call_ref<LeafA>) keeps only LeafA::run");

        const auto call_go_info =
            cg::graph::load_template_query_info(store, call_go_id);
        std::string mid2b_usr;
        for (const db::TemplateSeenInstRow& inst : call_go_info.instances)
        {
            if (inst.inst_display == "mf::call_go<mf::Mid2B>")
            {
                mid2b_usr = inst.inst_usr;
            }
        }
        cg::test::check(r, !mid2b_usr.empty(), "found call_go<Mid2B> USR");
        const auto mid2b_callees = cg::graph::callees(
            store,
            call_go_id,
            1,
            true,
            cg::graph::DispatchMode::Precise,
            mid2b_usr);
        cg::test::check(
            r,
            has_neighbor_id(mid2b_callees, base2_go)
                && !has_neighbor_id(mid2b_callees, leaf2a_go),
            "callees(call_go<Mid2B>) retains inherited Base2::go and excludes "
            "sibling Leaf2A::go");
    }

    /**
     * @brief 同一行上返回类型与形参引用同一个记录时，类型使用边的属性位保持
     *        先写者的声明点类别（返回类型），不被后来观察的形参类别按位或
     *        改写；关波与开波两种建库方式落出同一行值。
     */
    void uses_attrs_first_write_in_both_wave_modes(R& r)
    {
        const cg::test::ScratchDir scratch =
            make_temp_scratch("ccg-uses-attrs-");
        const fs::path&   base = scratch.base;
        const std::string root_dir = cg::util::norm_path(base.generic_string());
        scratch.put(
            base / "api.hpp",
            "struct Foo {};\n"
            "Foo make(Foo x);\n");
        scratch.put(
            base / "main.cpp",
            "#include \"api.hpp\"\n"
            "Foo make(Foo x) { return x; }\n");
        const std::string cdb =
            "[" + plain_cdb_item(root_dir, root_dir + "/main.cpp") + "]";
        scratch.put(base / "compile_commands.json", cdb);
        const std::string cdb_path = cg::util::norm_path(
            (base / "compile_commands.json").generic_string());

        for (const bool wave : {false, true})
        {
            const cg::test::EnvScope wave_env{"CCG_WAVE_SIZE"};
            if (wave)
            {
                wave_env.set("1");
            }
            const std::string arm = wave ? "[wave] " : "[classic] ";
            db::GraphStore    store{":memory:"};
            const auto        sum = run_memory_index(store, root_dir, cdb_path);
            cg::test::check(
                r,
                sum.failed == 0,
                arm + "same-line return and param fixture indexes cleanly");
            const db::SymId make_id = find_one(store, "make", r, "make");
            const db::SymId foo_id = find_one(store, "Foo", r, "Foo");
            if (make_id == 0 || foo_id == 0)
            {
                continue;
            }
            std::vector<db::EdgeRow> to_foo;
            for (const db::EdgeRow& e :
                 db::edges_of(store, make_id, true, db::EdgeType::Uses))
            {
                if (e.dst == foo_id)
                {
                    to_foo.push_back(e);
                }
            }
            cg::test::check(
                r,
                to_foo.size() == 1
                    && to_foo.front().attrs == db::edge_attrs::uses_site_return
                    && to_foo.front().occurrences == 2,
                std::format(
                    "{}make -> Foo uses edge keeps the return-site category "
                    "with both observations folded (rows={}, attrs={}, occ={})",
                    arm,
                    to_foo.size(),
                    to_foo.empty() ? -1
                                   : static_cast<int>(to_foo.front().attrs),
                    to_foo.empty() ? -1 : to_foo.front().occurrences));
        }
    }

    /** @brief 指定调用者在调用点表里的行（任意形态）。 */
    [[nodiscard]]
    auto call_sites_of_caller(db::GraphStore& store, db::SymId caller_id)
        -> std::vector<db::CallSiteRow>
    {
        std::vector<db::CallSiteRow> out;
        for (const db::CallSiteRow& cs : db::all_call_sites(store))
        {
            if (cs.caller_id == caller_id)
            {
                out.push_back(cs);
            }
        }
        return out;
    }

    /**
     * @brief 走查预算对抽取与分析两层口径一致：被预算截断的模板实例既不产出
     *        证据，也不在分析层落下虚调用点与派发边（按“本源文件没有实例”处理）；
     *        预算够用时按目标虚方法各自落下虚调用点并带着对应实例的静态接收者
     *        类型与派发边。
     */
    void template_budget_consistent_across_layers(R& r)
    {
        const cg::test::ScratchDir scratch =
            make_temp_scratch("ccg-tpl-budget-layers-");
        const fs::path&   base = scratch.base;
        const std::string root_dir = cg::util::norm_path(base.generic_string());
        scratch.put(
            base / "tpl.hpp",
            "#pragma once\n"
            "int pick(int x);\n"
            "int pick(double x);\n"
            "int plain_helper();\n"
            "struct Shape { virtual int area() const; };\n"
            "struct Circle : Shape { int area() const override; };\n"
            "struct Square : Shape { int area() const override; };\n"
            "template <class T>\n"
            "int wrap(T v) { return plain_helper() + pick(v); }\n"
            "template <class T>\n"
            "int virt(const T& s) { return s.area(); }\n");
        scratch.put(
            base / "defs.cpp",
            "#include \"tpl.hpp\"\n"
            "int pick(int x) { return x + 1; }\n"
            "int pick(double x) { return static_cast<int>(x); }\n"
            "int plain_helper() { return 7; }\n"
            "int Shape::area() const { return 0; }\n"
            "int Circle::area() const { return 3; }\n"
            "int Square::area() const { return 4; }\n");
        scratch.put(
            base / "a.cpp",
            "#include \"tpl.hpp\"\n"
            "int use_a() { Circle c; return wrap(1) + virt(c); }\n");
        scratch.put(
            base / "b.cpp",
            "#include \"tpl.hpp\"\n"
            "int use_b() { Square s; return wrap(2.5) + virt(s); }\n");
        const std::string cdb =
            "[" + plain_cdb_item(root_dir, root_dir + "/defs.cpp") + ","
            + plain_cdb_item(root_dir, root_dir + "/a.cpp") + ","
            + plain_cdb_item(root_dir, root_dir + "/b.cpp") + "]";
        scratch.put(base / "compile_commands.json", cdb);
        const std::string cdb_path = cg::util::norm_path(
            (base / "compile_commands.json").generic_string());

        // 预算 1：每个翻译单元都先在源码顺序上见到 wrap 的实例，随后见到的
        // virt 实例被截断——两个层都不走它的函数体。
        {
            const cg::test::EnvScope budget_env{"CCG_TEST_INST_BODY_BUDGET"};
            budget_env.set("1");
            db::GraphStore store{":memory:"};
            const auto     sum = run_memory_index(store, root_dir, cdb_path);
            cg::test::check(
                r,
                sum.failed == 0 && sum.inst_bodies_seen == 4
                    && sum.inst_bodies_truncated == 2,
                std::format(
                    "budget 1 walks one wrap instance per TU and truncates "
                    "virt (seen={}, trunc={})",
                    sum.inst_bodies_seen,
                    sum.inst_bodies_truncated));
            const db::SymId virt_id = find_one(store, "virt", r, "virt");
            if (virt_id == 0)
            {
                return;
            }
            const std::vector<db::TemplateSeenInstRow> seen =
                store.template_seen_instances_of(virt_id);
            bool all_truncated = seen.size() == 2;
            for (const db::TemplateSeenInstRow& inst : seen)
            {
                all_truncated = all_truncated && inst.truncated;
            }
            cg::test::check(
                r,
                all_truncated,
                "budget 1 marks both virt instantiations truncated");
            cg::test::check(
                r,
                call_sites_of_caller(store, virt_id).empty(),
                "truncated instantiations leave no call site row behind");
            cg::test::check(
                r,
                db::count_edges_of_type(store, db::EdgeType::VirtualDispatch)
                    == 0,
                "truncated instantiations produce no dispatch edges");
            cg::test::check(
                r,
                store.count_unresolved_calls() == 1,
                "the dependent virtual call site falls back to an "
                "unresolved call row");
        }

        // 预算够用：按目标虚方法分别落行，带着两个实例的静态接收者类型，
        // 派发边照常。
        {
            db::GraphStore store{":memory:"};
            const auto     sum = run_memory_index(store, root_dir, cdb_path);
            cg::test::check(
                r,
                sum.failed == 0 && sum.inst_bodies_truncated == 0,
                "default budget walks every instantiation");
            const db::SymId virt_id = find_one(store, "virt", r, "virt");
            if (virt_id == 0)
            {
                return;
            }
            const std::vector<db::CallSiteRow> sites =
                call_sites_of_caller(store, virt_id);
            bool has_circle = false;
            bool has_square = false;
            for (const db::CallSiteRow& cs : sites)
            {
                if (!cs.is_virtual)
                {
                    continue;
                }
                if (cs.callee_parent == "Circle"
                    && cs.receiver_static.find("Circle") != std::string::npos)
                {
                    has_circle = true;
                }
                if (cs.callee_parent == "Square"
                    && cs.receiver_static.find("Square") != std::string::npos)
                {
                    has_square = true;
                }
            }
            cg::test::check(
                r,
                sites.size() == 2 && has_circle && has_square
                    && db::count_edges_of_type(
                           store,
                           db::EdgeType::VirtualDispatch)
                           > 0,
                "default budget keeps per-callee virtual sites for Circle and "
                "Square with static receiver types and dispatch edges");
        }
    }

    /**
     * @brief 已实例化且走过函数体的模板体内指向项目外目标的依赖调用，未解析
     *        原因须标为 target_not_indexed；从未实例化或全部实例被预算截断时
     *        才标为 dependent_uninstantiated。
     */
    void template_instantiated_external_target_not_indexed(R& r)
    {
        const cg::test::ScratchDir scratch =
            make_temp_scratch("ccg-tpl-ext-unres-");
        const fs::path proj = scratch.base / "proj";
        const fs::path ext = scratch.base / "ext";
        fs::create_directories(proj);
        fs::create_directories(ext);
        const std::string proj_root =
            cg::util::norm_path(proj.generic_string());
        const std::string ext_inc = cg::util::norm_path(ext.generic_string());

        scratch.put(
            ext / "ext_str.hpp",
            "#pragma once\n"
            "namespace ext {\n"
            "struct string { explicit string(int) {} };\n"
            "}\n");
        scratch.put(
            proj / "parse.hpp",
            "#pragma once\n"
            "#include \"ext_str.hpp\"\n"
            "template <class T>\n"
            "int parse_accepted(const T& k) {\n"
            "    auto s = ext::string(k);\n"
            "    (void)s;\n"
            "    return 0;\n"
            "}\n"
            "template <class T>\n"
            "int never_inst(const T& k) {\n"
            "    auto s = ext::string(k);\n"
            "    (void)s;\n"
            "    return 0;\n"
            "}\n");
        scratch.put(
            proj / "a.cpp",
            "#include \"parse.hpp\"\n"
            "int use_it() { return parse_accepted(42); }\n");

        const std::array<std::string_view, 1> files{"a.cpp"};
        scratch.put(
            proj / "compile_commands.json",
            ext_inc_cdb_json(proj_root, ext_inc, files));
        const std::string cdb_path = cg::util::norm_path(
            (proj / "compile_commands.json").generic_string());

        // 默认预算：parse_accepted<int> 走过函数体，ext::string 归类为
        // target_not_indexed；never_inst 无实例，保持
        // dependent_uninstantiated。
        {
            db::GraphStore store{":memory:"};
            const auto     sum = run_memory_index(store, proj_root, cdb_path);
            cg::test::check(
                r,
                sum.failed == 0 && sum.unresolved == 0,
                "instantiated external-target fixture indexes cleanly");
            const db::SymId parsed_id =
                find_one(store, "parse_accepted", r, "parse_accepted");
            const db::SymId never_id =
                find_one(store, "never_inst", r, "never_inst");
            if (parsed_id != 0 && never_id != 0)
            {
                cg::test::check(
                    r,
                    has_db_unresolved_call(
                        store.unresolved_calls_of(parsed_id),
                        "ext::string",
                        "target_not_indexed"),
                    "walked template instantiation marks external dependent "
                    "call as target_not_indexed");
                cg::test::check(
                    r,
                    has_db_unresolved_call(
                        store.unresolved_calls_of(never_id),
                        "ext::string",
                        "dependent_uninstantiated"),
                    "uninstantiated template keeps dependent_uninstantiated");
            }
        }

        // 预算 = 0：parse_accepted<int> 被截断（没有 truncated = 0 实例），
        // 仍归类为 dependent_uninstantiated。
        {
            const cg::test::EnvScope budget_env{"CCG_TEST_INST_BODY_BUDGET"};
            budget_env.set("0");
            db::GraphStore store{":memory:"};
            const auto     sum = run_memory_index(store, proj_root, cdb_path);
            budget_env.restore();
            const db::SymId parsed_id =
                find_one(store, "parse_accepted", r, "parse_accepted(b=0)");
            cg::test::check(
                r,
                sum.failed == 0 && parsed_id != 0
                    && has_db_unresolved_call(
                        store.unresolved_calls_of(parsed_id),
                        "ext::string",
                        "dependent_uninstantiated"),
                "budget-truncated template with no walked instance keeps "
                "dependent_uninstantiated");
        }
    }

    /**
     * @brief 模板体内的限定虚调用（函数模板里的 x.Base::speak() 与类模板
     *        继承自类型形参后的 T::speak()）按静态直调记录证据并发射精确
     *        calls 边，不落入虚派发早退桶导致调用边与未解析记录双双丢失。
     */
    void template_qualified_virtual_call_static_edge(R& r)
    {
        const cg::test::ScratchDir scratch =
            make_temp_scratch("ccg-graph-tpl-qual-virt-");
        const fs::path proj_root = scratch.base / "proj";
        scratch.put(
            proj_root / "main.cpp",
            "namespace qv {\n"
            "struct Base {\n"
            "    virtual ~Base() = default;\n"
            "    virtual int speak() const { return 1; }\n"
            "};\n"
            "struct Derived : Base {\n"
            "    int speak() const override { return 2; }\n"
            "};\n"
            "struct Plain : Base {};\n"
            "template <class T>\n"
            "int call_qual(const T& x) {\n"
            "    return x.Base::speak();\n"
            "}\n"
            "template <class T>\n"
            "struct Wrapper : T {\n"
            "    int call_t_qual() const { return T::speak(); }\n"
            "    int call_this_base() const { return this->Base::speak(); }\n"
            "};\n"
            "int drive() {\n"
            "    Derived d;\n"
            "    Wrapper<Derived> wd;\n"
            "    Wrapper<Plain> wp;\n"
            "    return call_qual(d) + wd.call_t_qual() + wp.call_t_qual()\n"
            "           + wd.call_this_base();\n"
            "}\n"
            "}\n");
        const std::string root_norm =
            cg::util::norm_path(fs::absolute(proj_root).generic_string());
        const fs::path cdb_path = proj_root / "compile_commands.json";
        scratch.put(
            cdb_path,
            "["
                + lang_cdb_item(
                    root_norm,
                    root_norm + "/main.cpp",
                    "c++",
                    "-std=c++23")
                + "]");

        db::GraphStore store{":memory:"};
        const auto sum = run_memory_index(store, root_norm, cdb_path.string());
        cg::test::check(
            r,
            sum.failed == 0,
            "qualified virtual template fixture indexes cleanly");

        const db::SymId base_speak =
            find_one(store, "qv::Base::speak", r, "qv::Base::speak");
        const db::SymId derived_speak =
            find_one(store, "qv::Derived::speak", r, "qv::Derived::speak");
        const db::SymId call_qual_id =
            find_one(store, "qv::call_qual", r, "qv::call_qual");
        const db::SymId call_t_qual_id = find_one(
            store,
            "qv::Wrapper::call_t_qual",
            r,
            "qv::Wrapper::call_t_qual");
        const db::SymId call_this_base_id = find_one(
            store,
            "qv::Wrapper::call_this_base",
            r,
            "qv::Wrapper::call_this_base");
        if (base_speak == 0 || derived_speak == 0 || call_qual_id == 0
            || call_t_qual_id == 0 || call_this_base_id == 0)
        {
            return;
        }

        const auto edges = db::all_edges(store);
        cg::test::check(
            r,
            has_exact_call(edges, call_qual_id, base_speak),
            "call_qual(x.Base::speak()) emits exact static calls edge to "
            "Base::speak");
        cg::test::check(
            r,
            has_exact_call(edges, call_t_qual_id, derived_speak)
                && has_exact_call(edges, call_t_qual_id, base_speak),
            "Wrapper::call_t_qual(T::speak()) emits exact static calls edges "
            "to Derived::speak and Base::speak");
        cg::test::check(
            r,
            has_exact_call(edges, call_this_base_id, base_speak),
            "control Wrapper::call_this_base emits exact static calls edge");
        cg::test::check(
            r,
            store.unresolved_calls_of(call_qual_id).empty()
                && store.unresolved_calls_of(call_t_qual_id).empty(),
            "qualified virtual template calls leave no unresolved_calls rows");
        cg::test::check(
            r,
            call_sites_of_caller(store, call_qual_id).empty()
                && call_sites_of_caller(store, call_t_qual_id).empty(),
            "qualified virtual template calls do not emit fallback "
            "qualified_call rows in call_sites");

        const auto cq_callees = cg::graph::callees(
            store,
            call_qual_id,
            1,
            true,
            cg::graph::DispatchMode::Precise);
        cg::test::check(
            r,
            cq_callees.entries.size() == 1
                && has_neighbor_id(cq_callees, base_speak),
            "callees(call_qual) returns Base::speak");

        const auto wt_callees = cg::graph::callees(
            store,
            call_t_qual_id,
            1,
            true,
            cg::graph::DispatchMode::Precise);
        cg::test::check(
            r,
            wt_callees.entries.size() == 2
                && has_neighbor_id(wt_callees, derived_speak)
                && has_neighbor_id(wt_callees, base_speak),
            "callees(Wrapper::call_t_qual) union returns Derived::speak and "
            "Base::speak");

        const auto wt_info =
            cg::graph::load_template_query_info(store, call_t_qual_id);
        std::string wd_usr;
        std::string wp_usr;
        for (const db::TemplateSeenInstRow& inst : wt_info.instances)
        {
            if (inst.inst_display.find("Derived") != std::string::npos)
            {
                wd_usr = inst.inst_usr;
            }
            if (inst.inst_display.find("Plain") != std::string::npos)
            {
                wp_usr = inst.inst_usr;
            }
        }
        cg::test::check(
            r,
            !wd_usr.empty() && !wp_usr.empty(),
            "found Wrapper<Derived> and Wrapper<Plain> call_t_qual USRs");
        if (!wd_usr.empty() && !wp_usr.empty())
        {
            const auto wd_callees = cg::graph::callees(
                store,
                call_t_qual_id,
                1,
                true,
                cg::graph::DispatchMode::Precise,
                wd_usr);
            cg::test::check(
                r,
                wd_callees.entries.size() == 1
                    && has_neighbor_id(wd_callees, derived_speak),
                "single-instance Wrapper<Derived>::call_t_qual returns only "
                "Derived::speak");
            const auto wp_callees = cg::graph::callees(
                store,
                call_t_qual_id,
                1,
                true,
                cg::graph::DispatchMode::Precise,
                wp_usr);
            cg::test::check(
                r,
                wp_callees.entries.size() == 1
                    && has_neighbor_id(wp_callees, base_speak),
                "single-instance Wrapper<Plain>::call_t_qual returns only "
                "Base::speak");
        }
    }

    /**
     * @brief 单实例 callees 与 context 的静态接收者继承裁剪须同时沿 Extends
     *        与 Specializes 复合遍历：覆盖向下穿过类模板中间基类（MidT<int>
     *        -> LeafInt）与向上穿过奇异递归模板基类（Impl -> Mixin<Impl> ->
     *        Mixin -> CBase）两种方向。
     */
    void template_virtual_inst_filter_class_template_and_crtp(R& r)
    {
        const cg::test::ScratchDir scratch =
            make_temp_scratch("ccg-graph-tpl-virt-spec-");
        const fs::path proj_root = scratch.base / "proj";
        scratch.put(
            proj_root / "main.cpp",
            "namespace ct {\n"
            "struct Base {\n"
            "    virtual ~Base() = default;\n"
            "    virtual int speak() const = 0;\n"
            "};\n"
            "template <class U>\n"
            "struct MidT : Base {};\n"
            "struct LeafInt : MidT<int> {\n"
            "    int speak() const override { return 11; }\n"
            "};\n"
            "struct OtherSib : Base {\n"
            "    int speak() const override { return 22; }\n"
            "};\n"
            "template <class T>\n"
            "int call_rec(const T& x) { return x.speak(); }\n"
            "int drive_mid() {\n"
            "    LeafInt leaf;\n"
            "    const MidT<int>& mid_ref = leaf;\n"
            "    OtherSib sib;\n"
            "    return call_rec(mid_ref) + call_rec(sib);\n"
            "}\n"
            "\n"
            "struct CBase {\n"
            "    virtual ~CBase() = default;\n"
            "    virtual int ping() const { return 1; }\n"
            "};\n"
            "template <class U>\n"
            "struct Mixin : CBase {};\n"
            "struct Impl : Mixin<Impl> {};\n"
            "struct Other : CBase {\n"
            "    int ping() const override { return 2; }\n"
            "};\n"
            "template <class T>\n"
            "int invoke(const T& x) { return x.ping(); }\n"
            "int drive_crtp() {\n"
            "    Impl impl;\n"
            "    Other other;\n"
            "    return invoke(impl) + invoke(other);\n"
            "}\n"
            "}\n");
        const std::string root_norm =
            cg::util::norm_path(fs::absolute(proj_root).generic_string());
        const fs::path cdb_path = proj_root / "compile_commands.json";
        scratch.put(
            cdb_path,
            "["
                + lang_cdb_item(
                    root_norm,
                    root_norm + "/main.cpp",
                    "c++",
                    "-std=c++23")
                + "]");

        db::GraphStore store{":memory:"};
        const auto sum = run_memory_index(store, root_norm, cdb_path.string());
        cg::test::check(
            r,
            sum.failed == 0,
            "class-template and CRTP virtual filter fixture indexes cleanly");

        const db::SymId call_rec_id =
            find_one(store, "ct::call_rec", r, "ct::call_rec");
        const db::SymId leaf_speak =
            find_one(store, "ct::LeafInt::speak", r, "ct::LeafInt::speak");
        const db::SymId other_sib_speak =
            find_one(store, "ct::OtherSib::speak", r, "ct::OtherSib::speak");
        const db::SymId invoke_id =
            find_one(store, "ct::invoke", r, "ct::invoke");
        const db::SymId cbase_ping =
            find_one(store, "ct::CBase::ping", r, "ct::CBase::ping");
        const db::SymId other_ping =
            find_one(store, "ct::Other::ping", r, "ct::Other::ping");
        if (call_rec_id == 0 || leaf_speak == 0 || other_sib_speak == 0
            || invoke_id == 0 || cbase_ping == 0 || other_ping == 0)
        {
            return;
        }

        const auto rec_union = cg::graph::callees(
            store,
            call_rec_id,
            1,
            true,
            cg::graph::DispatchMode::Precise);
        cg::test::check(
            r,
            has_neighbor_id(rec_union, leaf_speak)
                && has_neighbor_id(rec_union, other_sib_speak),
            "union callees(call_rec) includes both LeafInt::speak and "
            "OtherSib::speak");

        const auto rec_info =
            cg::graph::load_template_query_info(store, call_rec_id);
        std::string mid_int_usr;
        for (const db::TemplateSeenInstRow& inst : rec_info.instances)
        {
            if (inst.inst_display.find("MidT<int>") != std::string::npos)
            {
                mid_int_usr = inst.inst_usr;
            }
        }
        cg::test::check(
            r,
            !mid_int_usr.empty(),
            "found call_rec<MidT<int>> instance USR");
        if (!mid_int_usr.empty())
        {
            const auto mid_callees = cg::graph::callees(
                store,
                call_rec_id,
                1,
                true,
                cg::graph::DispatchMode::Precise,
                mid_int_usr);
            cg::test::check(
                r,
                mid_callees.entries.size() == 1
                    && has_neighbor_id(mid_callees, leaf_speak)
                    && !has_neighbor_id(mid_callees, other_sib_speak),
                "callees(call_rec<MidT<int>>) crosses Specializes downward to "
                "keep LeafInt::speak and exclude OtherSib::speak");
            const auto mid_ctx = cg::graph::context(
                store,
                call_rec_id,
                true,
                cg::graph::DispatchMode::Precise,
                mid_int_usr);
            cg::test::check(
                r,
                has_context_outgoing_id(mid_ctx, leaf_speak)
                    && !has_context_outgoing_id(mid_ctx, other_sib_speak),
                "context(call_rec<MidT<int>>) outgoing keeps LeafInt::speak "
                "and excludes OtherSib::speak");
        }

        const auto inv_union = cg::graph::callees(
            store,
            invoke_id,
            1,
            true,
            cg::graph::DispatchMode::Precise);
        cg::test::check(
            r,
            has_neighbor_id(inv_union, cbase_ping)
                && has_neighbor_id(inv_union, other_ping),
            "union callees(invoke) includes both CBase::ping and Other::ping");

        const auto inv_info =
            cg::graph::load_template_query_info(store, invoke_id);
        std::string impl_usr;
        std::string other_usr;
        for (const db::TemplateSeenInstRow& inst : inv_info.instances)
        {
            if (inst.inst_display == "ct::invoke<ct::Impl>")
            {
                impl_usr = inst.inst_usr;
            }
            if (inst.inst_display == "ct::invoke<ct::Other>")
            {
                other_usr = inst.inst_usr;
            }
        }
        cg::test::check(
            r,
            !impl_usr.empty() && !other_usr.empty(),
            "found invoke<Impl> and invoke<Other> instance USRs");
        if (!impl_usr.empty() && !other_usr.empty())
        {
            const auto impl_callees = cg::graph::callees(
                store,
                invoke_id,
                1,
                true,
                cg::graph::DispatchMode::Precise,
                impl_usr);
            cg::test::check(
                r,
                impl_callees.entries.size() == 1
                    && has_neighbor_id(impl_callees, cbase_ping)
                    && !has_neighbor_id(impl_callees, other_ping),
                "callees(invoke<Impl>) crosses Specializes upward to keep "
                "CBase::ping and exclude Other::ping");
            const auto impl_ctx = cg::graph::context(
                store,
                invoke_id,
                true,
                cg::graph::DispatchMode::Precise,
                impl_usr);
            cg::test::check(
                r,
                has_context_outgoing_id(impl_ctx, cbase_ping)
                    && !has_context_outgoing_id(impl_ctx, other_ping),
                "context(invoke<Impl>) outgoing keeps CBase::ping and excludes "
                "Other::ping");
            const auto other_callees = cg::graph::callees(
                store,
                invoke_id,
                1,
                true,
                cg::graph::DispatchMode::Precise,
                other_usr);
            cg::test::check(
                r,
                other_callees.entries.size() == 1
                    && has_neighbor_id(other_callees, other_ping)
                    && !has_neighbor_id(other_callees, cbase_ping),
                "callees(invoke<Other>) keeps Other::ping and excludes "
                "CBase::ping");
        }
    }

    /** @brief 写入一条带属性位与把握的边。 */
    auto put_typed_edge(
        db::GraphStore&  store,
        const db::FileId f,
        db::SymId        from,
        db::SymId        to,
        db::EdgeType     type,
        int              line,
        std::uint32_t    attrs = 0,
        double           confidence = 1.0) -> db::EdgeId
    {
        return store.upsert_edge(
            {.src = from,
             .dst = to,
             .type = type,
             .site_file = f,
             .site_line = line,
             .attrs = attrs,
             .confidence = confidence});
    }

    /** @brief 写入一条间接调用边（按档位设置属性位与把握）。 */
    void put_indirect_edge(
        db::GraphStore&  store,
        const db::FileId f,
        db::SymId        from,
        db::SymId        to,
        int              line,
        bool             exact)
    {
        put_typed_edge(
            store,
            f,
            from,
            to,
            db::EdgeType::IndirectCalls,
            line,
            exact ? db::edge_attrs::indirect_exact
                  : db::edge_attrs::indirect_candidate,
            exact ? 0.8 : 0.7);
    }

    /** @brief 写入一条回调注册边（默认平台来源位）。 */
    auto put_callback_reg_edge(
        db::GraphStore&  store,
        const db::FileId f,
        db::SymId        registrar,
        db::SymId        target,
        int              line,
        std::uint32_t    attrs = db::edge_attrs::callback_source_platform)
        -> db::EdgeId
    {
        return put_typed_edge(
            store,
            f,
            registrar,
            target,
            db::EdgeType::CallbackReg,
            line,
            attrs,
            0.7);
    }

    /** @brief 邻居结果里按符号编号取条目（无命中给空）。 */
    [[nodiscard]]
    auto neighbor_of(const cg::graph::NeighborsResult& res, db::SymId id)
        -> const cg::graph::NeighborEntry*
    {
        for (const auto& e : res.entries)
        {
            if (e.id == id)
            {
                return &e;
            }
        }
        return nullptr;
    }

    /** @brief 上下文入边里按对端符号编号取边（无命中给空）。 */
    [[nodiscard]]
    auto context_incoming_of(
        const cg::graph::ContextView& view,
        db::SymId                     other_id) -> const cg::graph::ContextEdge*
    {
        for (const auto& e : view.incoming)
        {
            if (e.other.id == other_id)
            {
                return &e;
            }
        }
        return nullptr;
    }

    /** @brief 上下文出边里按对端符号编号取边（无命中给空）。 */
    [[nodiscard]]
    auto context_outgoing_of(
        const cg::graph::ContextView& view,
        db::SymId                     other_id) -> const cg::graph::ContextEdge*
    {
        for (const auto& e : view.outgoing)
        {
            if (e.other.id == other_id)
            {
                return &e;
            }
        }
        return nullptr;
    }

    /** @brief 影响面结果里某符号所在深度（不在结果内给 0）。 */
    [[nodiscard]]
    auto impact_depth_of(const cg::graph::ImpactResult& res, db::SymId id)
        -> int
    {
        for (const auto& level : res.by_depth)
        {
            for (const db::SymId cur : level.ids)
            {
                if (cur == id)
                {
                    return level.depth;
                }
            }
        }
        return 0;
    }

    /** @brief 变更消费者列表里按符号编号取条目（无命中给空）。 */
    [[nodiscard]]
    auto changes_entry_of(const cg::graph::ChangesResult& res, db::SymId id)
        -> const cg::graph::ChangesEntry*
    {
        for (const auto& e : res.consumers)
        {
            if (e.id == id)
            {
                return &e;
            }
        }
        return nullptr;
    }

    /**
     * @brief 精确档间接调用边默认进入六个查询：连续间接段与直接段混排的
     *        多跳链 a -> C -> D -> E 在走查、影响面、寻路与变更传播中连通，
     *        并带间接来源、把握与精确档标注。
     */
    void indirect_exact_chain_queries(R& r)
    {
        db::GraphStore   store{":memory:"};
        const db::FileId f =
            store.upsert_file("e:/synthetic/indirect_exact.cpp");
        const std::string stem = "e:/synthetic/indirect_exact.cpp";
        const db::SymId   a = put_fn_symbol(store, f, stem, "ie_a", 1);
        const db::SymId   c = put_fn_symbol(store, f, stem, "ie_c", 10);
        const db::SymId   d = put_fn_symbol(store, f, stem, "ie_d", 20);
        const db::SymId   e = put_fn_symbol(store, f, stem, "ie_e", 30);
        // a 经函数指针调到 C，C 再经函数指针调到 D，D 直接调用 E。
        put_indirect_edge(store, f, a, c, 100, /*exact=*/true);
        put_indirect_edge(store, f, c, d, 110, /*exact=*/true);
        put_call_edge(store, f, d, e, 120);

        const cg::graph::NeighborsResult callers_c =
            cg::graph::callers(store, c, 1);
        const cg::graph::NeighborEntry* caller_a = neighbor_of(callers_c, a);
        cg::test::check(
            r,
            caller_a != nullptr && caller_a->depth == 1
                && caller_a->via == db::EdgeType::IndirectCalls
                && caller_a->dispatch_status
                       == cg::graph::DispatchStatus::Inferred
                && caller_a->dispatch_source
                       == cg::graph::DispatchSource::IndirectCalls
                && caller_a->indirect_tier == cg::graph::IndirectTier::Exact
                && caller_a->confidence == 0.8
                && caller_a->dispatch_confidence == 0.8,
            "exact indirect edge is an inferred caller with source and "
            "confidence");
        const cg::graph::NeighborsResult callees_a =
            cg::graph::callees(store, a, 1);
        const cg::graph::NeighborEntry* callee_c = neighbor_of(callees_a, c);
        cg::test::check(
            r,
            callee_c != nullptr
                && callee_c->dispatch_source
                       == cg::graph::DispatchSource::IndirectCalls
                && callee_c->indirect_tier == cg::graph::IndirectTier::Exact,
            "exact indirect edge is an inferred callee with indirect source");

        const cg::graph::NeighborsResult callers_d =
            cg::graph::callers(store, d, 2);
        cg::test::check(
            r,
            depth_in(callers_d, c) == 1 && depth_in(callers_d, a) == 2,
            "callers depth 2 walks through two consecutive indirect edges");
        const cg::graph::NeighborsResult callers_e =
            cg::graph::callers(store, e, 3);
        cg::test::check(
            r,
            depth_in(callers_e, d) == 1 && depth_in(callers_e, c) == 2
                && depth_in(callers_e, a) == 3,
            "callers depth 3 mixes static and indirect hops");
        const cg::graph::NeighborsResult callees_a3 =
            cg::graph::callees(store, a, 3);
        cg::test::check(
            r,
            depth_in(callees_a3, c) == 1 && depth_in(callees_a3, d) == 2
                && depth_in(callees_a3, e) == 3,
            "callees depth 3 walks consecutive indirect hops then a static "
            "call");

        const cg::graph::ContextView ctx_c = cg::graph::context(store, c, true);
        const cg::graph::ContextEdge* ctx_in = context_incoming_of(ctx_c, a);
        const cg::graph::ContextEdge* ctx_out = context_outgoing_of(ctx_c, d);
        cg::test::check(
            r,
            ctx_in != nullptr
                && ctx_in->edge.type == db::EdgeType::IndirectCalls
                && ctx_in->dispatch_status
                       == cg::graph::DispatchStatus::Inferred
                && ctx_in->dispatch_source
                       == cg::graph::DispatchSource::IndirectCalls
                && ctx_in->indirect_tier == cg::graph::IndirectTier::Exact
                && ctx_in->edge.confidence == 0.8,
            "context incoming shows exact indirect edge with inference "
            "metadata");
        cg::test::check(
            r,
            ctx_out != nullptr
                && ctx_out->edge.type == db::EdgeType::IndirectCalls
                && ctx_out->dispatch_source
                       == cg::graph::DispatchSource::IndirectCalls
                && ctx_out->indirect_tier == cg::graph::IndirectTier::Exact,
            "context outgoing shows exact indirect edge with inference "
            "metadata");

        const cg::graph::ImpactResult imp_up_e =
            cg::graph::impact(store, e, cg::graph::Direction::Up, 3);
        cg::test::check(
            r,
            imp_up_e.direct == 1 && imp_up_e.transitive == 2
                && imp_up_e.impacted == 3 && imp_up_e.candidate == 0
                && imp_up_e.fan_in == 1 && imp_up_e.risk_score == 6,
            "impact counts exact indirect callers and their fan-in in risk");
        cg::test::check(
            r,
            impact_depth_of(imp_up_e, c) == 2
                && imp_up_e.dispatch_status.at(c)
                       == cg::graph::DispatchStatus::Inferred
                && imp_up_e.dispatch_source.at(c)
                       == cg::graph::DispatchSource::IndirectCalls
                && imp_up_e.indirect_tier.at(c)
                       == cg::graph::IndirectTier::Exact
                && imp_up_e.dispatch_confidence.at(c) == 0.8,
            "impact up annotates indirect callers with source and confidence");
        const cg::graph::ImpactResult imp_down_a =
            cg::graph::impact(store, a, cg::graph::Direction::Down, 3);
        cg::test::check(
            r,
            imp_down_a.direct == 1 && imp_down_a.transitive == 2
                && imp_down_a.impacted == 3 && imp_down_a.fan_in == 1
                && imp_down_a.risk_score == 6
                && impact_depth_of(imp_down_a, e) == 3
                && imp_down_a.indirect_tier.at(c)
                       == cg::graph::IndirectTier::Exact,
            "impact down walks the indirect chain and counts exact fan-in");

        const cg::graph::TraceResult tr = cg::graph::trace(store, a, e, 10);
        cg::test::check(
            r,
            tr.found && tr.chain.size() == 4 && tr.hops.size() == 4
                && tr.hops[1].id == c
                && tr.hops[1].via == db::EdgeType::IndirectCalls
                && tr.hops[1].dispatch_status
                       == cg::graph::DispatchStatus::Inferred
                && tr.hops[1].dispatch_source
                       == cg::graph::DispatchSource::IndirectCalls
                && tr.hops[1].indirect_tier == cg::graph::IndirectTier::Exact
                && tr.hops[1].confidence == 0.8
                && tr.hops[1].dispatch_confidence == 0.8 && tr.hops[2].id == d
                && tr.hops[2].via == db::EdgeType::IndirectCalls
                && tr.hops[3].id == e && tr.hops[3].via == db::EdgeType::Calls
                && tr.hops[3].dispatch_source
                       == cg::graph::DispatchSource::None,
            "trace follows exact indirect hops and marks each hop");

        const std::array<db::SymId, 1> seeds{e};
        const cg::graph::ChangesResult ch = cg::graph::changes(store, seeds, 3);
        const cg::graph::ChangesEntry* ch_c = changes_entry_of(ch, c);
        cg::test::check(
            r,
            ch.direct == 1 && ch.transitive == 2 && ch.fan_in == 1
                && ch.risk_score == 6 && ch.candidate == 0
                && changes_entry_of(ch, d) != nullptr
                && changes_entry_of(ch, d)->depth == 1 && ch_c != nullptr
                && ch_c->depth == 2
                && ch_c->via_type == db::EdgeType::IndirectCalls
                && ch_c->dispatch_status == cg::graph::DispatchStatus::Inferred
                && ch_c->dispatch_source
                       == cg::graph::DispatchSource::IndirectCalls
                && ch_c->indirect_tier == cg::graph::IndirectTier::Exact
                && ch_c->dispatch_confidence == 0.8
                && changes_entry_of(ch, a) != nullptr
                && changes_entry_of(ch, a)->depth == 3,
            "changes propagates through exact indirect callers at depth > 1");

        const std::array<db::SymId, 1> d_seeds{d};
        const cg::graph::ChangesResult ch_d =
            cg::graph::changes(store, d_seeds, 1);
        const cg::graph::ChangesEntry* ch_d_c = changes_entry_of(ch_d, c);
        cg::test::check(
            r,
            ch_d.direct == 1 && ch_d.transitive == 0 && ch_d.fan_in == 1
                && ch_d.risk_score == 4 && ch_d.candidate == 0
                && ch_d_c != nullptr && ch_d_c->depth == 1
                && ch_d_c->via_type == db::EdgeType::IndirectCalls
                && ch_d_c->dispatch_status
                       == cg::graph::DispatchStatus::Inferred
                && ch_d_c->dispatch_source
                       == cg::graph::DispatchSource::IndirectCalls
                && ch_d_c->indirect_tier == cg::graph::IndirectTier::Exact,
            "changes counts exact indirect consumer as direct with fan-in in "
            "risk score");
    }

    const cg::test::Registrar reg_indirect_exact_chain{
        "graph.indirect_exact_chain_queries",
        &indirect_exact_chain_queries};

    /**
     * @brief 候选档间接边默认不进入归属与风险；回退模式降档披露并沿链
     *        传播候选标记，新增仅经候选边到达的条目，但不改变直接计数与
     *        风险分。
     */
    void indirect_candidate_fallback(R& r)
    {
        db::GraphStore   store{":memory:"};
        const db::FileId f =
            store.upsert_file("e:/synthetic/indirect_candidate.cpp");
        const std::string stem = "e:/synthetic/indirect_candidate.cpp";
        const db::SymId   mix = put_fn_symbol(store, f, stem, "ic_mix", 1);
        const db::SymId   acc = put_fn_symbol(store, f, stem, "ic_acc", 2);
        const db::SymId   cand = put_fn_symbol(store, f, stem, "ic_cand", 3);
        const db::SymId   ca = put_fn_symbol(store, f, stem, "ic_ca", 10);
        const db::SymId   cc = put_fn_symbol(store, f, stem, "ic_cc", 20);
        const db::SymId   cd = put_fn_symbol(store, f, stem, "ic_cd", 30);
        put_call_edge(store, f, acc, mix, 200);
        put_indirect_edge(store, f, cand, mix, 210, /*exact=*/false);
        put_indirect_edge(store, f, ca, cc, 220, /*exact=*/false);
        put_call_edge(store, f, cc, cd, 230);

        // 默认精确模式：候选边不出现、不进风险。
        const cg::graph::NeighborsResult def_callers =
            cg::graph::callers(store, mix, 1);
        cg::test::check(
            r,
            neighbor_of(def_callers, acc) != nullptr
                && neighbor_of(def_callers, cand) == nullptr
                && depth_in(cg::graph::callers(store, cc, 1), ca) == 0,
            "default mode excludes candidate indirect callers");
        const cg::graph::ImpactResult def_imp =
            cg::graph::impact(store, mix, cg::graph::Direction::Up, 2);
        cg::test::check(
            r,
            def_imp.direct == 1 && def_imp.impacted == 1
                && def_imp.transitive == 0 && def_imp.candidate == 0
                && def_imp.risk_score == 3,
            "default impact excludes candidate edges from risk and counts");
        const std::array<db::SymId, 1> mix_seeds{mix};
        const cg::graph::ChangesResult def_ch =
            cg::graph::changes(store, mix_seeds, 2);
        cg::test::check(
            r,
            def_ch.direct == 1 && def_ch.transitive == 0
                && def_ch.candidate == 0 && def_ch.risk_score == 3
                && changes_entry_of(def_ch, cand) == nullptr,
            "default changes excludes candidate callers");
        cg::test::check(
            r,
            !cg::graph::trace(store, ca, cc, 10).found
                && !cg::graph::trace(store, ca, cd, 10).found
                && context_incoming_of(cg::graph::context(store, cc, true), ca)
                       == nullptr,
            "default trace and context omit candidate indirect edges");

        // 回退模式：候选降档披露，能新增条目但风险分与直接计数不变。
        const cg::graph::NeighborsResult fb_callers = cg::graph::callers(
            store,
            mix,
            1,
            true,
            cg::graph::DispatchMode::Fallback);
        const cg::graph::NeighborEntry* fb_cand = neighbor_of(fb_callers, cand);
        cg::test::check(
            r,
            neighbor_of(fb_callers, acc) != nullptr && fb_cand != nullptr
                && fb_cand->via == db::EdgeType::IndirectCalls
                && fb_cand->dispatch_status == cg::graph::DispatchStatus::None
                && fb_cand->dispatch_source
                       == cg::graph::DispatchSource::IndirectCalls
                && fb_cand->indirect_tier == cg::graph::IndirectTier::Candidate
                && fb_cand->confidence == 0.7
                && fb_cand->dispatch_confidence == 0.7,
            "fallback discloses candidate caller with downgrade marker");
        const cg::graph::ImpactResult fb_imp = cg::graph::impact(
            store,
            mix,
            cg::graph::Direction::Up,
            2,
            true,
            cg::graph::DispatchMode::Fallback);
        cg::test::check(
            r,
            fb_imp.direct == def_imp.direct
                && fb_imp.risk_score == def_imp.risk_score
                && fb_imp.impacted == 1 && fb_imp.candidate == 1
                && impact_depth_of(fb_imp, cand) == 1
                && fb_imp.indirect_tier.at(cand)
                       == cg::graph::IndirectTier::Candidate,
            "fallback candidate entry appears without changing direct count "
            "or risk score");
        const cg::graph::ChangesResult fb_ch = cg::graph::changes(
            store,
            mix_seeds,
            2,
            cg::graph::DispatchMode::Fallback);
        const cg::graph::ChangesEntry* fb_ch_cand =
            changes_entry_of(fb_ch, cand);
        cg::test::check(
            r,
            fb_ch.direct == def_ch.direct
                && fb_ch.risk_score == def_ch.risk_score && fb_ch.candidate == 1
                && fb_ch_cand != nullptr
                && fb_ch_cand->indirect_tier
                       == cg::graph::IndirectTier::Candidate
                && fb_ch_cand->risk == cg::graph::Risk::Unknown,
            "fallback changes marks candidate consumer outside risk");

        const cg::graph::NeighborsResult fb_callees = cg::graph::callees(
            store,
            ca,
            2,
            true,
            cg::graph::DispatchMode::Fallback);
        const cg::graph::NeighborEntry* fb_cc = neighbor_of(fb_callees, cc);
        const cg::graph::NeighborEntry* fb_cd = neighbor_of(fb_callees, cd);
        cg::test::check(
            r,
            fb_cc != nullptr && fb_cc->depth == 1
                && fb_cc->indirect_tier == cg::graph::IndirectTier::Candidate
                && fb_cd != nullptr && fb_cd->depth == 2
                && fb_cd->via == db::EdgeType::Calls
                && fb_cd->indirect_tier == cg::graph::IndirectTier::Candidate
                && fb_cd->dispatch_confidence == 0.7,
            "fallback callees propagate candidate marker along mixed chain");

        const cg::graph::ImpactResult fb_down = cg::graph::impact(
            store,
            ca,
            cg::graph::Direction::Down,
            2,
            true,
            cg::graph::DispatchMode::Fallback);
        cg::test::check(
            r,
            fb_down.direct == 0 && fb_down.impacted == 0
                && fb_down.transitive == 0 && fb_down.candidate == 2
                && fb_down.risk_score == 0 && impact_depth_of(fb_down, cc) == 1
                && impact_depth_of(fb_down, cd) == 2,
            "fallback impact discloses candidate-only chain without counting "
            "risk or direct");
        const cg::graph::ImpactResult def_up_cd =
            cg::graph::impact(store, cd, cg::graph::Direction::Up, 2);
        const cg::graph::ImpactResult fb_up_cd = cg::graph::impact(
            store,
            cd,
            cg::graph::Direction::Up,
            2,
            true,
            cg::graph::DispatchMode::Fallback);
        cg::test::check(
            r,
            fb_up_cd.direct == def_up_cd.direct
                && fb_up_cd.risk_score == def_up_cd.risk_score
                && fb_up_cd.candidate == 1 && impact_depth_of(fb_up_cd, ca) == 2
                && impact_depth_of(def_up_cd, ca) == 0,
            "fallback adds candidate-only transitive entry without changing "
            "risk");

        const cg::graph::TraceResult fb_tr = cg::graph::trace(
            store,
            ca,
            cd,
            10,
            cg::graph::DispatchMode::Fallback);
        cg::test::check(
            r,
            fb_tr.found && fb_tr.chain.size() == 3
                && fb_tr.hops[1].via == db::EdgeType::IndirectCalls
                && fb_tr.hops[1].dispatch_source
                       == cg::graph::DispatchSource::IndirectCalls
                && fb_tr.hops[1].indirect_tier
                       == cg::graph::IndirectTier::Candidate
                && fb_tr.hops[1].dispatch_confidence == 0.7
                && fb_tr.hops[2].via == db::EdgeType::Calls
                && fb_tr.hops[2].indirect_tier
                       == cg::graph::IndirectTier::Candidate
                && fb_tr.hops[2].dispatch_confidence == 0.7,
            "fallback trace follows candidate chain and propagates marker");

        const cg::graph::ContextView fb_ctx = cg::graph::context(
            store,
            cc,
            true,
            cg::graph::DispatchMode::Fallback);
        const cg::graph::ContextEdge* fb_ctx_in =
            context_incoming_of(fb_ctx, ca);
        cg::test::check(
            r,
            fb_ctx_in != nullptr
                && fb_ctx_in->edge.type == db::EdgeType::IndirectCalls
                && fb_ctx_in->indirect_tier
                       == cg::graph::IndirectTier::Candidate
                && fb_ctx_in->dispatch_status
                       == cg::graph::DispatchStatus::None,
            "fallback context shows candidate indirect edge as downgrade");
    }

    const cg::test::Registrar reg_indirect_candidate{
        "graph.indirect_candidate_fallback",
        &indirect_candidate_fallback};

    /** @brief 纯静态模式不把间接调用边当作调用关系。 */
    void indirect_no_dispatch_static(R& r)
    {
        db::GraphStore   store{":memory:"};
        const db::FileId f = store.upsert_file("e:/synthetic/indirect_off.cpp");
        const std::string stem = "e:/synthetic/indirect_off.cpp";
        const db::SymId   a = put_fn_symbol(store, f, stem, "io_a", 1);
        const db::SymId   c = put_fn_symbol(store, f, stem, "io_c", 10);
        const db::SymId   d = put_fn_symbol(store, f, stem, "io_d", 20);
        put_indirect_edge(store, f, a, c, 100, /*exact=*/true);
        put_indirect_edge(store, f, c, d, 110, /*exact=*/true);

        const auto off = cg::graph::DispatchMode::Off;
        cg::test::check(
            r,
            cg::graph::callers(store, c, 1, true, off).entries.empty()
                && cg::graph::callers(store, d, 1, true, off).entries.empty()
                && cg::graph::callees(store, a, 1, true, off).entries.empty(),
            "no-dispatch callers and callees exclude indirect edges");
        const cg::graph::ImpactResult imp =
            cg::graph::impact(store, d, cg::graph::Direction::Up, 2, true, off);
        cg::test::check(
            r,
            imp.direct == 0 && imp.impacted == 0 && imp.candidate == 0
                && imp.risk == cg::graph::Risk::Unknown
                && imp.dispatch_status.empty(),
            "no-dispatch impact excludes indirect callers entirely");
        cg::test::check(
            r,
            !cg::graph::trace(store, a, d, 10, off).found,
            "no-dispatch trace does not follow indirect edges");
        const std::array<db::SymId, 1> seeds{d};
        cg::test::check(
            r,
            cg::graph::changes(store, seeds, 2, off).consumers.empty(),
            "no-dispatch changes does not follow indirect edges");
        const cg::graph::ContextView ctx =
            cg::graph::context(store, c, true, off);
        const cg::graph::ContextEdge* ctx_in = context_incoming_of(ctx, a);
        cg::test::check(
            r,
            ctx_in == nullptr
                || (ctx_in->dispatch_status == cg::graph::DispatchStatus::None
                    && ctx_in->dispatch_source
                           == cg::graph::DispatchSource::None
                    && ctx_in->indirect_tier == cg::graph::IndirectTier::None),
            "no-dispatch context carries no indirect inference metadata");
        const auto tier_none = cg::graph::IndirectTier::None;
        const auto tier_exact = cg::graph::IndirectTier::Exact;
        const auto tier_cand = cg::graph::IndirectTier::Candidate;
        const auto mode_off = cg::graph::DispatchMode::Off;
        const auto mode_precise = cg::graph::DispatchMode::Precise;
        const auto mode_fallback = cg::graph::DispatchMode::Fallback;
        const auto mode_additive = cg::graph::DispatchMode::Additive;
        cg::test::check(
            r,
            !cg::graph::indirect_tier_visible(tier_none, mode_off)
                && !cg::graph::indirect_tier_visible(tier_exact, mode_off)
                && !cg::graph::indirect_tier_visible(tier_cand, mode_off)
                && cg::graph::indirect_tier_visible(tier_exact, mode_precise)
                && !cg::graph::indirect_tier_visible(tier_cand, mode_precise)
                && cg::graph::indirect_tier_visible(tier_exact, mode_fallback)
                && cg::graph::indirect_tier_visible(tier_cand, mode_fallback)
                && !cg::graph::indirect_tier_visible(tier_exact, mode_additive)
                && !cg::graph::indirect_tier_visible(tier_cand, mode_additive)
                && !cg::graph::indirect_tier_visible(tier_none, mode_precise),
            "indirect tier visibility matches the dispatch mode matrix");
    }

    const cg::test::Registrar reg_indirect_off{
        "graph.indirect_no_dispatch_static",
        &indirect_no_dispatch_static};

    /**
     * @brief 候选档直达边与静态多跳路径并存时，非候选可达性优先：回退模式
     *        不改写已有非候选条目的深度、档位与计数，只新增本来没有路径的
     *        候选符号。
     */
    void indirect_candidate_coexists_with_static(R& r)
    {
        db::GraphStore   store{":memory:"};
        const db::FileId f =
            store.upsert_file("e:/synthetic/indirect_coexist.cpp");
        const std::string stem = "e:/synthetic/indirect_coexist.cpp";
        const db::SymId   x = put_fn_symbol(store, f, stem, "co_x", 1);
        const db::SymId   a = put_fn_symbol(store, f, stem, "co_a", 10);
        const db::SymId   b = put_fn_symbol(store, f, stem, "co_b", 20);
        put_indirect_edge(store, f, a, x, 100, /*exact=*/false);
        put_call_edge(store, f, a, b, 110);
        put_call_edge(store, f, b, x, 120);

        const cg::graph::NeighborsResult def_callers =
            cg::graph::callers(store, x, 2);
        const cg::graph::NeighborsResult fb_callers = cg::graph::callers(
            store,
            x,
            2,
            true,
            cg::graph::DispatchMode::Fallback);
        const cg::graph::NeighborEntry* def_a = neighbor_of(def_callers, a);
        const cg::graph::NeighborEntry* fb_a = neighbor_of(fb_callers, a);
        cg::test::check(
            r,
            def_a != nullptr && fb_a != nullptr && def_a->depth == 2
                && fb_a->depth == 2
                && def_a->indirect_tier == cg::graph::IndirectTier::None
                && fb_a->indirect_tier == cg::graph::IndirectTier::None
                && def_a->via == fb_a->via
                && fb_callers.entries.size() == def_callers.entries.size()
                && neighbor_of(fb_callers, b) != nullptr
                && neighbor_of(def_callers, b) != nullptr
                && neighbor_of(def_callers, b)->depth == 1
                && neighbor_of(fb_callers, b)->depth == 1,
            "fallback callers keeps the statically reachable caller depth and "
            "tier");
        const cg::graph::NeighborsResult def_callees =
            cg::graph::callees(store, a, 2);
        const cg::graph::NeighborsResult fb_callees = cg::graph::callees(
            store,
            a,
            2,
            true,
            cg::graph::DispatchMode::Fallback);
        const cg::graph::NeighborEntry* def_x_callee =
            neighbor_of(def_callees, x);
        const cg::graph::NeighborEntry* fb_x_callee =
            neighbor_of(fb_callees, x);
        cg::test::check(
            r,
            def_x_callee != nullptr && fb_x_callee != nullptr
                && def_x_callee->depth == 2 && fb_x_callee->depth == 2
                && fb_x_callee->indirect_tier == cg::graph::IndirectTier::None
                && fb_callees.entries.size() == def_callees.entries.size(),
            "fallback callees keeps the static multi-hop target instead of "
            "the candidate shortcut");

        const cg::graph::ImpactResult def_imp =
            cg::graph::impact(store, x, cg::graph::Direction::Up, 2);
        const cg::graph::ImpactResult fb_imp = cg::graph::impact(
            store,
            x,
            cg::graph::Direction::Up,
            2,
            true,
            cg::graph::DispatchMode::Fallback);
        cg::test::check(
            r,
            def_imp.impacted == 2 && def_imp.direct == 1
                && def_imp.transitive == 1 && def_imp.fan_in == 1
                && def_imp.risk_score == 5 && def_imp.candidate == 0
                && fb_imp.impacted == def_imp.impacted
                && fb_imp.direct == def_imp.direct
                && fb_imp.transitive == def_imp.transitive
                && fb_imp.fan_in == def_imp.fan_in
                && fb_imp.risk_score == def_imp.risk_score
                && fb_imp.candidate == def_imp.candidate
                && impact_depth_of(fb_imp, a) == 2
                && fb_imp.indirect_tier.at(a) == cg::graph::IndirectTier::None
                && fb_imp.indirect_tier.at(b) == cg::graph::IndirectTier::None,
            "fallback impact keeps the statically reachable caller counted "
            "with the default risk score");

        const db::SymId c = put_fn_symbol(store, f, stem, "co_c", 30);
        put_indirect_edge(store, f, c, x, 130, /*exact=*/false);
        const cg::graph::ImpactResult fb_imp_more = cg::graph::impact(
            store,
            x,
            cg::graph::Direction::Up,
            2,
            true,
            cg::graph::DispatchMode::Fallback);
        const cg::graph::NeighborsResult fb_callers_more = cg::graph::callers(
            store,
            x,
            2,
            true,
            cg::graph::DispatchMode::Fallback);
        const cg::graph::NeighborsResult def_callers_more =
            cg::graph::callers(store, x, 2);
        const cg::graph::NeighborEntry* more_c =
            neighbor_of(fb_callers_more, c);
        cg::test::check(
            r,
            def_callers_more.entries.size() == 2
                && fb_callers_more.entries.size() == 3 && more_c != nullptr
                && more_c->depth == 1
                && more_c->indirect_tier == cg::graph::IndirectTier::Candidate
                && neighbor_of(fb_callers_more, a) != nullptr
                && neighbor_of(fb_callers_more, a)->depth == 2
                && neighbor_of(fb_callers_more, a)->indirect_tier
                       == cg::graph::IndirectTier::None
                && fb_imp_more.impacted == def_imp.impacted
                && fb_imp_more.direct == def_imp.direct
                && fb_imp_more.transitive == def_imp.transitive
                && fb_imp_more.fan_in == def_imp.fan_in
                && fb_imp_more.risk_score == def_imp.risk_score
                && fb_imp_more.candidate == 1
                && impact_depth_of(fb_imp_more, c) == 1
                && impact_depth_of(fb_imp_more, a) == 2
                && fb_imp_more.indirect_tier.at(c)
                       == cg::graph::IndirectTier::Candidate,
            "fallback adds only the candidate-only symbol while keeping "
            "coexisting static entries intact");
    }

    const cg::test::Registrar reg_indirect_coexist{
        "graph.indirect_candidate_coexists_with_static",
        &indirect_candidate_coexists_with_static};

    /**
     * @brief changes 中候选档直达与静态多跳并存：默认与回退两个模式下已有
     *        消费者的条目和汇总数字一致，只有缺少非候选路径的消费者才新增
     *        为候选。
     */
    void changes_candidate_coexists_with_static(R& r)
    {
        db::GraphStore   store{":memory:"};
        const db::FileId f =
            store.upsert_file("e:/synthetic/changes_coexist.cpp");
        const std::string stem = "e:/synthetic/changes_coexist.cpp";
        const db::SymId   x = put_fn_symbol(store, f, stem, "ch_x", 1);
        const db::SymId   a = put_fn_symbol(store, f, stem, "ch_a", 10);
        const db::SymId   b = put_fn_symbol(store, f, stem, "ch_b", 20);
        put_indirect_edge(store, f, a, x, 100, /*exact=*/false);
        put_call_edge(store, f, a, b, 110);
        put_call_edge(store, f, b, x, 120);
        const std::array<db::SymId, 1> seeds{x};

        const cg::graph::ChangesResult def =
            cg::graph::changes(store, seeds, 2);
        const cg::graph::ChangesResult fb = cg::graph::changes(
            store,
            seeds,
            2,
            cg::graph::DispatchMode::Fallback);
        const cg::graph::ChangesEntry* def_a = changes_entry_of(def, a);
        const cg::graph::ChangesEntry* fb_a = changes_entry_of(fb, a);
        cg::test::check(
            r,
            def.direct == 1 && def.transitive == 1 && def.fan_in == 1
                && def.risk_score == 5 && def.candidate == 0
                && fb.direct == def.direct && fb.transitive == def.transitive
                && fb.fan_in == def.fan_in && fb.risk_score == def.risk_score
                && fb.candidate == def.candidate && def_a != nullptr
                && fb_a != nullptr && def_a->depth == 2 && fb_a->depth == 2
                && fb_a->seed == def_a->seed && fb_a->via_id == def_a->via_id
                && fb_a->via_type == def_a->via_type
                && fb_a->dispatch_status == def_a->dispatch_status
                && fb_a->dispatch_source == def_a->dispatch_source
                && fb_a->dispatch_confidence == def_a->dispatch_confidence
                && fb_a->indirect_tier == cg::graph::IndirectTier::None
                && fb_a->fan_in == def_a->fan_in && fb_a->risk == def_a->risk
                && fb.consumers.size() == def.consumers.size(),
            "fallback changes keeps the statically reachable consumer entry "
            "and summary identical to default");

        const db::SymId c = put_fn_symbol(store, f, stem, "ch_c", 30);
        put_indirect_edge(store, f, c, x, 130, /*exact=*/false);
        const cg::graph::ChangesResult fb_more = cg::graph::changes(
            store,
            seeds,
            2,
            cg::graph::DispatchMode::Fallback);
        const cg::graph::ChangesResult def_more =
            cg::graph::changes(store, seeds, 2);
        const cg::graph::ChangesEntry* fb_more_a = changes_entry_of(fb_more, a);
        const cg::graph::ChangesEntry* fb_more_c = changes_entry_of(fb_more, c);
        cg::test::check(
            r,
            def_more.consumers.size() == 2 && fb_more.consumers.size() == 3
                && fb_more_a != nullptr && fb_more_a->depth == 2
                && fb_more_a->indirect_tier == cg::graph::IndirectTier::None
                && fb_more_a->risk == def_a->risk && fb_more_c != nullptr
                && fb_more_c->depth == 1
                && fb_more_c->indirect_tier
                       == cg::graph::IndirectTier::Candidate
                && fb_more_c->risk == cg::graph::Risk::Unknown
                && fb_more.direct == def_more.direct
                && fb_more.transitive == def_more.transitive
                && fb_more.fan_in == def_more.fan_in
                && fb_more.risk_score == def_more.risk_score
                && fb_more.candidate == 1,
            "fallback changes adds only the candidate-only consumer and keeps "
            "the static consumer outside candidate tiering");
    }

    const cg::test::Registrar reg_changes_coexist{
        "graph.changes_candidate_coexists_with_static",
        &changes_candidate_coexists_with_static};

    /**
     * @brief 回调注册边不是调用关系：不进入走查、影响面、寻路与变更；
     *        context 分组展示并带注册标记；可按目标读取注册者。
     */
    void callback_registration_not_calls(R& r)
    {
        db::GraphStore   store{":memory:"};
        const db::FileId f =
            store.upsert_file("e:/synthetic/callback_reg_query.cpp");
        const std::string stem = "e:/synthetic/callback_reg_query.cpp";
        const db::SymId   reg1 = put_fn_symbol(store, f, stem, "cb_reg1", 1);
        const db::SymId   reg2 = put_fn_symbol(store, f, stem, "cb_reg2", 2);
        const db::SymId target = put_fn_symbol(store, f, stem, "cb_target", 10);
        put_callback_reg_edge(store, f, reg1, target, 101);
        put_callback_reg_edge(
            store,
            f,
            reg2,
            target,
            102,
            db::edge_attrs::callback_source_platform
                | db::edge_attrs::callback_source_called);

        cg::test::check(
            r,
            cg::graph::callers(store, target, 1).entries.empty()
                && cg::graph::callers(
                       store,
                       target,
                       1,
                       true,
                       cg::graph::DispatchMode::Fallback)
                       .entries.empty()
                && cg::graph::callees(store, reg1, 1).entries.empty(),
            "callback registration is not a callers/callees relation");
        const cg::graph::ImpactResult imp_up =
            cg::graph::impact(store, target, cg::graph::Direction::Up, 2);
        const cg::graph::ImpactResult imp_down =
            cg::graph::impact(store, reg1, cg::graph::Direction::Down, 2);
        cg::test::check(
            r,
            imp_up.direct == 0 && imp_up.impacted == 0 && imp_up.fan_in == 0
                && imp_up.risk == cg::graph::Risk::Unknown
                && imp_down.direct == 0 && imp_down.impacted == 0,
            "callback registration does not enter impact or fan-in");
        cg::test::check(
            r,
            !cg::graph::trace(store, reg1, target, 10).found
                && !cg::graph::trace(
                        store,
                        reg1,
                        target,
                        10,
                        cg::graph::DispatchMode::Fallback)
                        .found,
            "callback registration is not a trace hop");
        const std::array<db::SymId, 1> seeds{target};
        cg::test::check(
            r,
            cg::graph::changes(store, seeds, 2).consumers.empty(),
            "callback registration is not a changes consumer");
        const cg::graph::ContextView ctx_target =
            cg::graph::context(store, target, true);
        const cg::graph::ContextEdge* in1 =
            context_incoming_of(ctx_target, reg1);
        const cg::graph::ContextEdge* in2 =
            context_incoming_of(ctx_target, reg2);
        const cg::graph::ContextView ctx_reg =
            cg::graph::context(store, reg1, true);
        const cg::graph::ContextEdge* out =
            context_outgoing_of(ctx_reg, target);
        cg::test::check(
            r,
            in1 != nullptr && in2 != nullptr
                && in1->edge.type == db::EdgeType::CallbackReg
                && in2->edge.type == db::EdgeType::CallbackReg
                && in1->callback_registration && in2->callback_registration
                && in1->dispatch_status == cg::graph::DispatchStatus::None
                && in1->dispatch_source == cg::graph::DispatchSource::None
                && in1->indirect_tier == cg::graph::IndirectTier::None
                && !ctx_target.incoming.empty()
                && ctx_target.incoming.front().edge.type
                       == db::EdgeType::CallbackReg,
            "context groups callback_reg edges and marks them as registration");
        cg::test::check(
            r,
            out != nullptr && out->edge.type == db::EdgeType::CallbackReg
                && out->callback_registration,
            "context outgoing exposes registration edge to target");

        const std::vector<db::EdgeRow> regs =
            db::callback_registrars_of(store, target);
        bool has_reg1 = false;
        bool has_reg2 = false;
        for (const db::EdgeRow& e : regs)
        {
            has_reg1 =
                has_reg1
                || (e.src == reg1 && e.site_line == 101 && e.confidence == 0.7
                    && e.attrs == db::edge_attrs::callback_source_platform);
            has_reg2 =
                has_reg2
                || (e.src == reg2 && e.site_line == 102
                    && e.attrs
                           == (db::edge_attrs::callback_source_platform
                               | db::edge_attrs::callback_source_called));
        }
        cg::test::check(
            r,
            regs.size() == 2 && has_reg1 && has_reg2
                && db::callback_registrars_of(store, reg1).empty(),
            "callback registrars are readable by target with site metadata "
            "and source bits");
    }

    const cg::test::Registrar reg_callback_reg_query{
        "graph.callback_registration_not_calls",
        &callback_registration_not_calls};

    /**
     * @brief 回调注册边的证据贡献条目查询、按条目/主文件过滤与上下文分组。
     */
    void callback_closure_evidence_provenance(R& r)
    {
        db::GraphStore   store{":memory:"};
        const db::FileId f =
            store.upsert_file("e:/synthetic/cb_evidence_main_a.cpp");
        const db::FileId g =
            store.upsert_file("e:/synthetic/cb_evidence_main_b.cpp");
        const std::string stem = "e:/synthetic/cb_evidence_main_a.cpp";
        const db::SymId   reg = put_fn_symbol(store, f, stem, "cb_supplier", 1);
        const db::SymId   receiver =
            put_fn_symbol(store, f, stem, "cb_receiver", 5);
        const db::SymId target = put_fn_symbol(store, f, stem, "cb_target", 20);
        const std::string target_key =
            db::get_symbol(store, target)->unique_key;

        db::CallbackParamEvidenceWrite stored_row;
        stored_row.owner_id = receiver;
        stored_row.param_index = 0;
        stored_row.mode = db::callback_param_mode_stored;
        stored_row.file_id = f;
        stored_row.line = 5;
        stored_row.col = 1;
        const std::vector<db::CallbackParamEvidenceWrite> stored_rows = {
            stored_row};
        store.replace_callback_param_evidence_of_entry(
            f,
            "digest-a",
            stored_rows);
        db::CallbackParamEvidenceWrite forwarded_row;
        forwarded_row.owner_id = receiver;
        forwarded_row.param_index = 0;
        forwarded_row.mode = db::callback_param_mode_forwarded;
        forwarded_row.file_id = f;
        forwarded_row.line = 6;
        forwarded_row.col = 1;
        forwarded_row.related_key = target_key;
        forwarded_row.related_param = 0;
        const std::vector<db::CallbackParamEvidenceWrite> forwarded_rows = {
            forwarded_row};
        store.replace_callback_param_evidence_of_entry(
            g,
            "digest-b",
            forwarded_rows);
        put_callback_reg_edge(
            store,
            f,
            reg,
            target,
            30,
            db::edge_attrs::callback_source_stored
                | db::edge_attrs::callback_source_forwarded);
        // 交付事实按边的自然键落一行：通用主体交到接收方第 0 位，来源位是存储
        // 与转交的并集（两个来源位的事实行可以合成一行来种）。
        const std::vector<db::CallbackHandoffWrite> facts = {
            {.src_id = reg,
             .dst_id = target,
             .site_file_id = f,
             .site_line = 30,
             .site_col = 1,
             .callee_id = receiver,
             .param_index = 0,
             .inst_usr = {},
             .source_bits = db::edge_attrs::callback_source_stored
                            | db::edge_attrs::callback_source_forwarded}};
        store.replace_callback_handoff_sites(facts);

        const std::vector<db::CallbackParamEvidenceRow> all =
            store.callback_handoff_evidence(reg, target, f, 30);
        bool both_entries = all.size() == 2;
        bool saw_stored = false;
        bool saw_forwarded = false;
        for (const db::CallbackParamEvidenceRow& row : all)
        {
            if (row.owner_id == receiver && row.param_index == 0
                && row.mode == db::callback_param_mode_stored
                && row.entry_file_id == f && row.entry_digest == "digest-a")
            {
                saw_stored = true;
            }
            if (row.owner_id == receiver && row.param_index == 0
                && row.mode == db::callback_param_mode_forwarded
                && row.entry_file_id == g && row.entry_digest == "digest-b"
                && row.related_key == target_key && row.related_param == 0)
            {
                saw_forwarded = true;
            }
        }
        cg::test::check(
            r,
            both_entries && saw_stored && saw_forwarded,
            "edge evidence query joins handoff facts, receiver evidence and "
            "contributing entries with main file and digest");

        const std::vector<db::CallbackParamEvidenceRow> by_file =
            store.callback_handoff_evidence(reg, target, f, 30, f);
        const std::vector<db::CallbackParamEvidenceRow> by_digest =
            store.callback_handoff_evidence(reg, target, f, 30, 0, "digest-b");
        cg::test::check(
            r,
            by_file.size() == 1
                && by_file.front().mode == db::callback_param_mode_stored
                && by_digest.size() == 1
                && by_digest.front().mode == db::callback_param_mode_forwarded
                && store.callback_handoff_evidence(reg, target, f, 31).empty(),
            "query-layer entry file and digest filters select one contributing "
            "entry without changing stored rows");

        const cg::graph::ContextView extra =
            cg::graph::context(store, target, true);
        const cg::graph::ContextEdge* edge = context_incoming_of(extra, reg);
        cg::test::check(
            r,
            edge != nullptr && edge->edge.type == db::EdgeType::CallbackReg
                && edge->callback_registration
                && edge->edge.attrs
                       == (db::edge_attrs::callback_source_stored
                           | db::edge_attrs::callback_source_forwarded),
            "context groups stored and forwarded callback edges with their "
            "ORed source bits");
    }

    const cg::test::Registrar reg_callback_closure_provenance{
        "graph.callback_closure_evidence_provenance",
        &callback_closure_evidence_provenance};

    const cg::test::Registrar reg_uses_attrs_wave{
        "graph.uses_attrs_first_write_in_both_wave_modes",
        &uses_attrs_first_write_in_both_wave_modes};
    const cg::test::Registrar reg_tpl_qual_virt{
        "graph.template_qualified_virtual_call_static_edge",
        &template_qualified_virtual_call_static_edge};
    const cg::test::Registrar reg_tpl_virt_spec{
        "graph.template_virtual_inst_filter_class_template_and_crtp",
        &template_virtual_inst_filter_class_template_and_crtp};
    const cg::test::Registrar reg_tpl_virt_callers{
        "graph.template_virtual_callers_inst_filter",
        &template_virtual_callers_inst_filter};
    const cg::test::Registrar reg_alias_declared_target{
        "graph.type_alias_takes_declared_target_not_same_name_template",
        &type_alias_takes_declared_target_not_same_name_template};
    const cg::test::Registrar reg_uses_fwd_bare{
        "graph.uses_forward_declaration_not_taken_by_bare_name",
        &uses_forward_declaration_not_taken_by_bare_name};
    const cg::test::Registrar reg_tpl_ext_unres{
        "graph.template_instantiated_external_target_not_indexed",
        &template_instantiated_external_target_not_indexed};
    const cg::test::Registrar reg_tpl_budget_layers{
        "graph.template_budget_consistent_across_layers",
        &template_budget_consistent_across_layers};
    const cg::test::Registrar reg_headcache_roundtrip{
        "graph.headcache_partition_roundtrip",
        &headcache_partition_roundtrip};
    const cg::test::Registrar reg_tpl_query_budget{
        "graph.template_query_budget_and_inst_calls",
        &template_query_budget_and_inst_calls};
    const cg::test::Registrar reg_tpl_nested_virt{
        "graph.template_nested_and_virtual_sibling_filter",
        &template_nested_and_virtual_sibling_filter};
    const cg::test::Registrar reg_tpl_mid_virt_filter{
        "graph.template_virtual_mid_unoverridden_inst_filter",
        &template_virtual_mid_unoverridden_inst_filter};
    const cg::test::Registrar reg_mixed_c_cxx_header{
        "graph.mixed_c_cxx_header_identity",
        &mixed_c_cxx_header_identity};
    const cg::test::Registrar reg_decltype_space{
        "graph.decltype_dependent_space_identity",
        &decltype_dependent_space_identity};
    const cg::test::Registrar reg_decl_def_exact{
        "graph.decl_def_spelling_diff_exact_call",
        &decl_def_spelling_diff_exact_call};
    const cg::test::Registrar reg_tpl_dep_exact{
        "graph.template_dependent_call_exact_by_instantiation",
        &template_dependent_call_exact_by_instantiation};
    const cg::test::Registrar reg_tpl_forms_overloads{
        "graph.template_inst_forms_and_overloads",
        &template_inst_forms_and_overloads};
    const cg::test::Registrar reg_tpl_cross_tu{
        "graph.template_cross_tu_borrow_and_order",
        &template_cross_tu_borrow_and_order};
    const cg::test::Registrar reg_no_guess_red{
        "graph.no_guess_template_call_to_unrelated_symbol",
        &no_guess_template_call_to_unrelated_symbol};
    const cg::test::Registrar reg_unres_recorded{
        "graph.unresolved_calls_recorded_and_alias_resolved",
        &unresolved_calls_recorded_and_alias_resolved};

} // namespace

// NOLINTNEXTLINE(clang-diagnostic-main-attached-to-named-module) 用 module-unit
// main 是有意为之：项目每个源文件都是具名模块单元；普通 TU
// 的 main 会破坏这项全模块政策
export int main()
{
    if (cg::util::cstd::get_env("CCG_DUMP"))
    {
        dump_db();
        return 0;
    }
    return cg::test::run_all();
}
