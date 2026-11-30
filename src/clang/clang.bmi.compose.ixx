/**
 * @module cg.clang.bmi.compose
 *
 * @brief 自建流水线的命令合成段（SelfBuildComposer）与总编排：
 * 前置校验、头单元语料短路、模块单元与经典消费者的命令合成、
 * 汇总备注。
 */
export module cg.clang.bmi.compose;

import std;
import cg.util;
import cg.util.cstd;
import cg.clang.capi;
import cg.clang.driver;
import cg.clang.compile_db;
import cg.clang.bmi.model;
import cg.clang.bmi.manifest;
import cg.clang.bmi.toolchain;
import cg.clang.bmi.switches;
import cg.clang.bmi.scan;
import cg.clang.bmi.build;
import cg.clang.bmi.route;
import cg.clang.bmi.plan;
import cg.clang.bmi.cache;
import cg.clang.bmi.graph;

export namespace cg::clang
{

    namespace detail
    {

        /**
         * @brief 自建流水线的命令合成段：解析基座、模块单元与经典消费者的
         * 命令合成。
         *
         * @internal 构造即定下解析基座（配方 A/B 的 --target 三元组、cl 解析
         * 基座、混合 TU 探测器的工具集根）；随后的成员函数按流程顺序逐个
         * 调用：模块单元命令合成、经典消费者命令合成。两个合成函数只读本类
         * 成员；依赖图按非常量引用收，因为闭包与降级规则的记忆化表形参是
         * 非常量引用（逐层构建前已一次算齐，合成期只命中、不新增）。
         */
        class SelfBuildComposer
        {
        public:
            SelfBuildComposer(
                const SelfBuildOptions& opt,
                const SelfBuildRoute&   route,
                const SelfBuildCache&   cache,
                SelfBuildResult&        out);

            /// 为每个模块单元合成编译命令（记录权威
            /// argv、规则归属、投喂与降级、 语言与产物字段、强制包含剥除）。
            void compose_unit_commands(
                const SelfBuildOptions&         opt,
                const SelfBuildRoute&           route,
                const SelfBuildScan&            scan,
                SelfBuildGraph&                 graph,
                const DriverInfo&               info,
                const std::vector<std::string>& module_units,
                SelfBuildResult&                out) const;

            /// 为经典消费者就地附着模块投喂与降级（降级计数记进结果对象）。
            void compose_classic_commands(
                const SelfBuildRoute&        route,
                const SelfBuildScan&         scan,
                SelfBuildGraph&              graph,
                std::vector<CompileCommand>& classic,
                SelfBuildResult&             out) const;

            /// cl 模式消费者解析向量的基座 argv。
            std::vector<std::string> cl_parse_base;
            /// 混合 TU 探测器的 STL 根（msvc-stl 布线切片；其余方言为空）。
            std::vector<std::string> toolset_roots;
        };

        SelfBuildComposer::SelfBuildComposer(
            const SelfBuildOptions& opt,
            const SelfBuildRoute&   route,
            const SelfBuildCache&   cache,
            SelfBuildResult&        out)
        {
            const bool recipe_b =
                route.dialect_cl
                && cg::util::cstd::get_env("CCG_MSVC_GNU_VECTOR").has_value();
            /**
             * @brief 配方 A/B 的 --target 三元组：引擎驱动器自述；探询失败
             * 回落写死的 x64 msvc 值并注记（绝不静默）。
             *
             * @internal 原为写死 x86_64-pc-windows-msvc——arm64 主机上它会把
             * 全部 TU 按 x64 ABI 烤进 BMI 身份；自述随主机体系走。x64 主机
             * 上探询输出与写死值逐字节相同（零行为变化）；体系不同处
             * --target 变化使生产命令摘要失配、pcm 一次性重建属预期。
             */
            std::string cl_target = cache.driver_triple;
            if (cl_target.empty())
            {
                out.notes.push_back(
                    "target-triple probe failed - the cl parse vector target "
                    "falls back to the pinned x86_64-pc-windows-msvc triple");
                cl_target = "x86_64-pc-windows-msvc";
            }
            cl_parse_base = detail::cl_parse_argv_of(
                recipe_b,
                route.cl_std,
                route.gnu_twin_std,
                cl_target,
                route.std_source_resolved.wiring,
                opt.cl_defines,
                opt.root);
            toolset_roots = route.dialect_cl
                                ? detail::stl_include_slice(
                                      route.std_source_resolved.wiring)
                                : std::vector<std::string>{};
        }

        void SelfBuildComposer::compose_unit_commands(
            const SelfBuildOptions&         opt,
            const SelfBuildRoute&           route,
            const SelfBuildScan&            scan,
            SelfBuildGraph&                 graph,
            const DriverInfo&               info,
            const std::vector<std::string>& module_units,
            SelfBuildResult&                out) const
        {
            for (const std::string& unit : module_units)
            {
                const std::string norm = cg::util::norm_path(unit);
                CompileCommand    cc;
                cc.compiler = info.driver;
                cc.directory = opt.root;
                cc.file = norm;
                if (route.db)
                {
                    const auto rec = opt.recorded.find(norm);
                    const auto strip = scan.stripped_recorded.find(norm);
                    if (rec != opt.recorded.end()
                        && strip != scan.stripped_recorded.end())
                    {
                        cc.argv = strip->second.argv;
                        cc.directory = rec->second.directory;
                        /**
                         * @brief PCH 语义保真搬运：记录条目的消费者字段随记录
                         * 权威进入合成命令。
                         *
                         * @internal 装载层把 /Yu /Fp 与 -include-pch 全部落进
                         * 结构化字段（argv 不留旗标），路由前的记录条目与普通
                         * TU 完全同权；合成若只搬 argv，这些字段就静默死亡，
                         * 模块单元的解析世界比真实构建少整个预编译头（宏与
                         * 声明）。搬运后该条目进入 PCH 规划的消费者循环：生产
                         * 者在场则影子注入（注入的三元组与 -x c++-module/
                         * -fmodule-file 末尾追加形态可共存），生产者缺失或影子
                         * 失败则文本回退——合成 argv 本无 PCH 旗标，剥离是恒
                         * 等操作，等价于搬运前的现状，无新增失败面。刻意不搬
                         * pch_create：模块单元充当 PCH 生产者是构建侧编不过的
                         * 病态语料，搬运会把合成命令错送生产者分支。
                         */
                        cc.pch_use = rec->second.pch_use;
                        cc.pch_path = rec->second.pch_path;
                        cc.pch_header = rec->second.pch_header;
                        cc.pch_involved = rec->second.pch_involved;
                        if (std::ranges::find_if(
                                cc.argv,
                                [](const std::string& a)
                                {
                                    return a.starts_with("-std=")
                                           || a.starts_with("/std:");
                                })
                            == cc.argv.end())
                        {
                            cc.argv.emplace_back(
                                route.dialect_cl
                                    ? route.cl_std
                                    : std::format("-std={}", opt.std_value));
                        }
                    }
                    else if (route.dialect_cl)
                    {
                        cc.argv =
                            cl_parse_base; // 无记录权威的 cl 单元：合成兜底
                    }
                    else
                    {
                        cc.argv = scan.scan_base.gnu_base;
                        for (const std::string& axis : opt.langopt_axes)
                        {
                            cc.argv.push_back(axis);
                        }
                    }
                }
                else
                {
                    cc.argv = route.dialect_cl ? cl_parse_base
                                               : scan.scan_base.gnu_base;
                }
                const auto rit = scan.rule_of_unit.find(norm);
                if (rit == scan.rule_of_unit.end())
                {
                    // 诊断面：降级归因附带扫描器 stderr 首行——单 TU 重扫的
                    // 报错优先，缺席时退回初始整批的首行（err 已在 ProcResult
                    // 捕获，此前被整体丢弃）。
                    std::string scanner_note;
                    if (const auto eit = scan.scan_err_of_unit.find(norm);
                        eit != scan.scan_err_of_unit.end()
                        && !eit->second.empty())
                    {
                        scanner_note =
                            std::format(" (scanner: {})", eit->second);
                    }
                    else if (!scan.batch_scan_err.empty())
                    {
                        scanner_note =
                            std::format(" (scanner: {})", scan.batch_scan_err);
                    }
                    cc.preordained_failure = std::format(
                        "self-build-unavailable: the P1689 scan produced no "
                        "rule for '{}' (syntax error, unreadable, or not a "
                        "module unit){} - the TU degrades to tier-1",
                        norm,
                        scanner_note);
                    ++out.degraded;
                    out.commands.emplace_back(std::move(cc));
                    continue;
                }
                for (const ScanRequire& rq : rit->second.requires_names)
                {
                    cc.scan_imports.push_back(rq.name);
                }
                // BMI 级失败的重试观察集：直接与传递 requires 里每个接口依赖的
                // 源路径（std 伪节点 source 为空、自然跳过）。P1689 伪预处理看
                // 不见文本 include，头文件链由解析侧的诊断定位另行补充；此处
                // 收集的是模块级依赖源，失败记录把它们压进 deps_json。
                std::vector<std::string> failure_dep_paths;
                {
                    cg::util::StringSet dep_names;
                    for (const ScanRequire& rq : rit->second.requires_names)
                    {
                        dep_names.insert(rq.name);
                        for (const std::string& deeper : detail::closure_of(
                                 rq.name,
                                 graph.nodes,
                                 graph.closure_memo))
                        {
                            dep_names.insert(deeper);
                        }
                    }
                    for (const std::string& dep : dep_names)
                    {
                        const auto dit = graph.nodes.find(dep);
                        if (dit != graph.nodes.end()
                            && !dit->second.source.empty())
                        {
                            failure_dep_paths.push_back(dit->second.source);
                        }
                    }
                    std::ranges::sort(failure_dep_paths);
                    auto [keep, last] = std::ranges::unique(failure_dep_paths);
                    failure_dep_paths.erase(keep, last);
                }
                std::vector<std::string> direct_names;
                for (const ScanRequire& rq : rit->second.requires_names)
                {
                    if (!detail::looks_like_header_unit(rq.name))
                    {
                        direct_names.push_back(rq.name);
                    }
                }
                // /reference 名单 ∪ 扫描器结果：构建系统声明的消费模块兜底扫
                // 描漏检（宏展开形态的 import 对 P1689 伪预处理不可见）——注入
                // 路径永远用影子 pcm，绝不用 .ifc 路径。
                const std::vector<std::string>* unit_references = nullptr;
                if (const auto lit = scan.reference_modules.find(norm);
                    lit != scan.reference_modules.end())
                {
                    unit_references = &lit->second;
                    for (const std::string& name : lit->second)
                    {
                        if (!detail::looks_like_header_unit(name)
                            && std::ranges::find(direct_names, name)
                                   == direct_names.end())
                        {
                            direct_names.push_back(name);
                        }
                    }
                }
                std::vector<ModuleFeed> feeds;
                if (auto blocked = detail::module_feeds_error(
                        direct_names,
                        feeds,
                        unit_references,
                        graph.nodes,
                        graph.closure_memo,
                        graph.ambiguous_of_name,
                        graph.std_node_failure))
                {
                    cc.preordained_failure = *blocked;
                    cc.bmi_failure_deps = std::move(failure_dep_paths);
                    ++out.degraded;
                    out.commands.emplace_back(std::move(cc));
                    continue;
                }
                detail::apply_degrade_rules_for(
                    cc,
                    rit->second.requires_names,
                    feeds,
                    route.dialect_cl,
                    graph.nodes,
                    graph.closure_memo,
                    toolset_roots);
                const bool interface_unit = std::ranges::any_of(
                    rit->second.provides,
                    [](const ScanProvide& p) { return p.is_interface; });
                const bool header_unit_only =
                    cc.overlay.header_unit_includes && direct_names.empty();
                if (header_unit_only)
                {
                    cc.overlay.demodule = true;
                }
                if (header_unit_only)
                {
                    cc.argv.emplace_back("-x");
                    cc.argv.emplace_back("c++");
                }
                else if (interface_unit)
                {
                    bool has_module_lang = false;
                    for (std::size_t i = 0; i + 1 < cc.argv.size(); ++i)
                    {
                        if (cc.argv[i] == "-x"
                            && cc.argv[i + 1] == "c++-module")
                        {
                            has_module_lang = true;
                            break;
                        }
                    }
                    if (!has_module_lang)
                    {
                        cc.argv.emplace_back("-x");
                        cc.argv.emplace_back("c++-module");
                    }
                    for (const ScanProvide& p : rit->second.provides)
                    {
                        if (p.is_interface)
                        {
                            const auto nit = graph.nodes.find(p.name);
                            if (nit != graph.nodes.end()
                                && !nit->second.pcm.empty())
                            {
                                cc.module_output = nit->second.pcm;
                            }
                            break;
                        }
                    }
                }
                // 自身接口的 BMI 生产失败（构建失败/环/被依赖阻塞）：本命令仍会
                // 进入解析，但其失败记录必须携带依赖闭包——自身源已有 stat 与
                // 内容哈希盯守，这里补给模块级依赖源，头文件链由解析侧的诊断
                // 定位补充。
                for (const ScanProvide& p : rit->second.provides)
                {
                    const auto nit = graph.nodes.find(p.name);
                    if (nit != graph.nodes.end()
                        && !nit->second.failure.empty())
                    {
                        cc.bmi_failure_deps = std::move(failure_dep_paths);
                        break;
                    }
                }
                if (!header_unit_only)
                {
                    // 相邻发现配套项：文本强制包含先于 module 声明注入头内容，
                    // 对按模块语义解析的单元是硬错误——显式降级（剥除）并逐文
                    // 件记名，绝不静默。头单元形态（demodule，按普通 C++ 解析）
                    // 的强制包含合法，不剥。PCH 介入的条目经生产者闭包仍以影
                    // 子形态拿到强制包含内容。
                    detail::ForcedIncludeStrip fis =
                        detail::strip_module_text_forced_includes(cc.argv);
                    if (!fis.removed.empty())
                    {
                        cc.argv = std::move(fis.argv);
                        out.notes.emplace_back(
                            std::format(
                                "{}: {} forced include{} stripped from the "
                                "module unit's replay argv - a text include "
                                "cannot precede the module declaration (a hard "
                                "error under the module rules; in the replay "
                                "the tokens carry no usable semantics either); "
                                "the PCH channel still delivers such content "
                                "through the shadow closure when a producer is "
                                "recorded",
                                norm,
                                fis.removed.size(),
                                fis.removed.size() == 1 ? "" : "s"));
                    }
                }
                for (const ModuleFeed& feed : feeds)
                {
                    cc.argv.emplace_back(
                        std::format(
                            "-fmodule-file={}={}",
                            feed.name,
                            feed.pcm));
                    cc.module_feeds.push_back(feed);
                }
                out.commands.emplace_back(std::move(cc));
            }
        }

        void SelfBuildComposer::compose_classic_commands(
            const SelfBuildRoute&        route,
            const SelfBuildScan&         scan,
            SelfBuildGraph&              graph,
            std::vector<CompileCommand>& classic,
            SelfBuildResult&             out) const
        {
            for (CompileCommand& cc : classic)
            {
                const std::string classic_norm = cg::util::norm_path(cc.file);
                const auto        rit = scan.classic_rules.find(classic_norm);
                const auto lit = scan.reference_modules.find(classic_norm);
                if (rit == scan.classic_rules.end()
                    && lit == scan.reference_modules.end())
                {
                    continue; // 无扫描规则也无 /reference 名单：不是模块消费者
                }
                const std::vector<ScanRequire>  no_requires;
                const std::vector<ScanRequire>& requires_names =
                    rit != scan.classic_rules.end() ? rit->second.requires_names
                                                    : no_requires;
                for (const ScanRequire& rq : requires_names)
                {
                    cc.scan_imports.push_back(rq.name);
                }
                std::vector<std::string> direct_names;
                for (const ScanRequire& rq : requires_names)
                {
                    if (!detail::looks_like_header_unit(rq.name))
                    {
                        direct_names.push_back(rq.name);
                    }
                }
                // /reference 名单 ∪ 扫描器结果：扫描器完全漏检（宏展开形态的
                // import）时经典条目仍按构建声明获得投喂。
                const std::vector<std::string>* classic_references = nullptr;
                if (lit != scan.reference_modules.end())
                {
                    classic_references = &lit->second;
                    for (const std::string& name : lit->second)
                    {
                        if (!detail::looks_like_header_unit(name)
                            && std::ranges::find(direct_names, name)
                                   == direct_names.end())
                        {
                            direct_names.push_back(name);
                        }
                    }
                }
                std::vector<ModuleFeed> feeds;
                if (auto blocked = detail::module_feeds_error(
                        direct_names,
                        feeds,
                        classic_references,
                        graph.nodes,
                        graph.closure_memo,
                        graph.ambiguous_of_name,
                        graph.std_node_failure))
                {
                    cc.preordained_failure = *blocked;
                    ++out.degraded;
                    continue;
                }
                detail::apply_degrade_rules_for(
                    cc,
                    requires_names,
                    feeds,
                    route.dialect_cl,
                    graph.nodes,
                    graph.closure_memo,
                    toolset_roots);
                for (const ModuleFeed& feed : feeds)
                {
                    cc.argv.emplace_back(
                        std::format(
                            "-fmodule-file={}={}",
                            feed.name,
                            feed.pcm));
                    cc.module_feeds.push_back(feed);
                }
            }
        }

        /**
         * @brief 纯头单元语料的短路分支：整库没有命名模块单元，无依赖图可建、
         * 无 std 可投喂；文本携带 import 的 classic 条目把头单元导入降级成
         * 文本包含，其余原样返回。
         *
         * @internal 扫描器不可用（无驱动器或无 clang-scan-deps）时 classic 的
         * 规则建不起来，同样维持既有行为。
         */
        [[nodiscard]]
        auto self_build_header_unit_corpus(
            const SelfBuildOptions&      opt,
            std::vector<CompileCommand>& classic) -> SelfBuildResult
        {
            SelfBuildResult out;
            // 纯头单元语料（整库零命名模块单元）：无 BMI DAG 可建、无 std
            // 可投喂；classic 条目文本携带 import 时仍走 classic 降级半边
            // （import 行改写 #include），否则头单元消费者对裸 argv 解析
            // 必败（"not known to be a header unit"，TU 基线即
            // parse-failed）。无任何文本 import 的 classic 语料维持既有快
            // 路径原样返回；扫描器不可用（无驱动器/无 clang-scan-deps）
            // 时 classic_rules 建不起来，同样维持既有行为。预判收集的命中
            // 清单直接作为降级半边的待扫清单——文本探测每条目恰读一遍。
            std::vector<const CompileCommand*> import_face;
            for (const CompileCommand& cc : classic)
            {
                if (text_has_import(cc.file))
                {
                    import_face.push_back(&cc);
                }
            }
            if (!import_face.empty())
            {
                const DriverInfo& info = driver_info();
                const std::string scan_deps =
                    detail::find_scan_deps(info.driver);
                if (!info.driver.empty() && !scan_deps.empty())
                {
                    const std::size_t touched =
                        detail::degrade_classic_header_unit_imports(
                            opt,
                            info.driver,
                            scan_deps,
                            classic,
                            import_face);
                    if (touched > 0)
                    {
                        out.notes.push_back(
                            std::format(
                                "no named module units: {} classic TU(s) had "
                                "header-unit imports degraded to text includes",
                                touched));
                    }
                }
            }
            return out;
        }

        /** @brief 装载的解析引擎自述的 clang 版本串（取不到时为空串）。 */
        [[nodiscard]]
        auto loaded_engine_version() -> std::string
        {
            try
            {
                return libclang_version();
            }
            catch (const std::exception&)
            {
                return std::string{};
            }
        }

        /**
         * @brief 自建流水线的前置校验：无驱动器、生产者版本锁不上、找不到
         * clang-scan-deps 三种情形整批降级。
         *
         * @internal 三种情形都把降级命令与备注写进结果对象 out 并返回空；
         * 通过时交出引擎事实（引擎版本串与扫描器路径）。
         */
        // ccg-out-param: 流水线各阶段共用的结果台账，降级命令与备注随台账交出
        [[nodiscard]]
        auto check_self_build_preconditions(
            const SelfBuildOptions&         opt,
            const std::vector<std::string>& module_units,
            const DriverInfo&               info,
            SelfBuildResult& out) -> std::optional<SelfBuildEngine>
        {
            namespace fs = std::filesystem;
            SelfBuildEngine engine;
            if (info.driver.empty())
            {
                for (const std::string& unit : module_units)
                {
                    CompileCommand cc;
                    cc.directory = opt.root;
                    cc.file = cg::util::norm_path(unit);
                    cc.preordained_failure =
                        "self-build-unavailable: no clang driver resolved for "
                        "the loaded engine - module TU degrades to tier-1";
                    out.commands.emplace_back(std::move(cc));
                }
                out.degraded = module_units.size();
                out.notes.emplace_back(
                    "module BMIs not built: no clang driver resolved for the "
                    "loaded engine");
                return std::nullopt;
            }

            engine.version = loaded_engine_version();
            const std::string engine_token =
                clang_version_token(engine.version);
            const std::string producer_token = compiler_version(
                info.driver,
                fs::path{info.driver}.parent_path().generic_string());

            if (engine.version.empty() || producer_token.empty()
                || producer_token != engine_token)
            {
                const std::string text = std::format(
                    "bmi-config-mismatch [axis: pcm producer version (format "
                    "lock)]: the discovered driver '{}' reports clang version "
                    "'{}' but the loaded parse engine is '{}' - the self-build "
                    "producer must be the engine's own clang; module TUs "
                    "degrade to tier-1 (set CCG_LLVM_ROOT/--llvm-root to the "
                    "engine "
                    "installation)",
                    info.driver,
                    producer_token.empty() ? "<none>" : producer_token,
                    engine_token.empty() ? "<none>" : engine_token);
                for (const std::string& unit : module_units)
                {
                    CompileCommand cc;
                    cc.directory = opt.root;
                    cc.file = cg::util::norm_path(unit);
                    cc.preordained_failure = text;
                    out.commands.emplace_back(std::move(cc));
                }
                out.degraded = module_units.size();
                out.notes.push_back(text);
                return std::nullopt;
            }

            engine.scan_deps = detail::find_scan_deps(info.driver);
            if (engine.scan_deps.empty())
            {
                const std::string text = std::format(
                    "self-build-unavailable: clang-scan-deps not found beside "
                    "the driver '{}' or on PATH - the P1689 scan cannot run, "
                    "module "
                    "TUs degrade to tier-1",
                    info.driver);
                for (const std::string& unit : module_units)
                {
                    CompileCommand cc;
                    cc.directory = opt.root;
                    cc.file = cg::util::norm_path(unit);
                    cc.preordained_failure = text;
                    out.commands.emplace_back(std::move(cc));
                }
                out.degraded = module_units.size();
                out.notes.push_back(text);
                return std::nullopt;
            }
            return engine;
        }

        /**
         * @brief 汇总备注：构建、复用、清除、降级的计数与缓存位置写进结果对象。
         */
        void note_self_build_summary(
            const SelfBuildOptions& opt,
            const SelfBuildRoute&   route,
            const SelfBuildCache&   cache,
            const SelfBuildGraph&   graph,
            SelfBuildResult&        out)
        {
            out.notes.push_back(
                std::format(
                    "module BMIs{}: {} built, {} reused, {} purged, {} TU(s) "
                    "degraded to tier-1 (stdlib {}, cache {}, {} layer{} on up "
                    "to {} worker{}){}",
                    route.db
                        ? std::format(
                              " (compile-db route{}, recorded argv authority)",
                              opt.db_config_label.empty()
                                  ? std::string{}
                                  : std::format(
                                        ", config '{}'",
                                        opt.db_config_label))
                        : std::string{},
                    out.built,
                    out.reused,
                    out.purged,
                    out.degraded,
                    route.std_source_resolved.stdlib_impl.empty()
                        ? "<none>"
                        : route.std_source_resolved.stdlib_impl,
                    cache.bmi_root,
                    graph.layers.size(),
                    graph.layers.size() == 1 ? "" : "s",
                    graph.peak_workers,
                    graph.peak_workers == 1 ? "" : "s",
                    // 干跑不评估 prior manifest 的复用（纯读盘+哈希也不做），
                    // reused 恒为计划值 0——如实注明，防止把干跑计数当真实吞吐。
                    opt.dry_run
                        ? std::string{" [dry run: built/reused are planning "
                                      "figures; prior-manifest reuse is not "
                                      "evaluated]"}
                        : std::string{}));
        }

    } // namespace detail

    /**
     * @brief 自建流水线（模块总览见 cg.clang.bmi 的模块说明，各段
     * 流程见下面的内部说明）。
     *
     * module_units 是根下发现的模块味文件；classic 携带非模块 TU 的兜底
     * 编译命令，并为 import 的消费者就地附着模块投喂。降级单元保留其命
     * 令（preordained_failure 已设、无投喂）：索引器上报点名类、其 import
     * 由 scan_imports 在 tier-1 落地。
     *
     * @internal
     * 前置校验：无驱动器时整批降级；生产者锁——产出每个 pcm 的驱动
     * 器必须与解析它们的引擎版本同一（否则整批降级并提示
     * CCG_LLVM_ROOT/--llvm-root）；找不到 clang-scan-deps 时整批降级
     * （P1689 扫描无法运行）。
     * 扫描段：cl_mode 把整条链改道经 clang-cl 配方，钉住的 include 根
     * 来自记录 cl 命令（构建实际用的工具集），否则驱动器自身自动探测
     * 的报告。cl 路由拥有 std 选择：TU 对着 MSVC STL 编译（记录 /I 根），
     * std 模块就是工具集自身的 std.ixx——libc++/libstdc++ pcm 会是静默
     * 错误的异风味。构建编排自身的工具集解析（如 VCToolsVersion 钉子）
     * 胜过一切扫描。记录 cl 目录与驱动器报告都不指名工具集时回落文件
     * 系统扫描（最新携带 modules/std.ixx 的工具集，下限在后施加）。解
     * 析到工具集后钉住其自身在布线中呈现的根：闸门绝不能是"布线为空"
     * ——真实录制带项目 /I 目录（msbuild 适配器剥工具集根，但 /I 加入的
     * SDK 目录在 MSVC 切片中存活），没有工具集 include 钉住时 clang-cl
     * 自动探测贡献最新安装工具集的头——14.44 目标构建的 std.pcm 静默对
     * 14.51 编译（ts1444 之险）。SDK 目录同理随行：缺了它们 SDK 轴掉出
     * 配置键、工具集升级复用陈旧 pcm，且混合 TU 探测器（键控于布线的
     * STL 切片）会丢 STL 根。记录的项目目录继续骑在工具集事实之后、去
     * 重。无 cl 路由发现（Windows 原生引擎自动探测工具集）时钉驱动器自
     * 身报告的根，使 std.pcm 生产确定。db 路线（clang/gcc 方言）：记录
     * argv 是 gnu 模式 flag，而 msvc-stl std 供给只在 clang-cl 方言可组
     * 合，此类引擎诚实降级 std 而非混合方言（libc++/libstdc++ 标准库
     * 生组合、继续）。本趟组的 PCM 语言选项轴（路由层从记录 argv 算出
     * 的组向量）必须骑 std pcm 生产与每个合成基线 argv，否则 clang 在
     * import 处按 LangOpts 失配拒绝 std pcm。生产/解析方言 = cl 路由或
     * msvc-stl 标准库（std.ixx pcm 链只在 clang-cl 方言组合）。
     * argv 基座：base_argv 是扫描命令与合成解析共享的（兜底路径解析所
     * 用的同一 include 布线）。cl 孪生 cl_base_argv 携带钉住的 MSVC 根；
     * /imsvc 只以 "-imsvc DIR" 空格分写形式发出、绝不用 "/imsvc:DIR" 冒
     * 号连写——冒号拼写粘上盘符冒号、cc1 收到指向不存在路径的
     * internal-isystem 条目（被静默忽略），头查找落到自动探测的最新工
     * 具集（14.44 目标构建静默对 14.51 头编译）；单元测试断言此点。逐单
     * 元扫描 flag 权威：db 模式取该文件编译数据库条目的记录 argv（与构
     * 建扫描时的同一 flag）——无记录条目的额外项回落链基线（合成基线
     * 同样骑记录轴：扫描的 LangOpts 必须与单元将被打生产与解析的相同）；
     * cl 与兜底模式保持链向量。scan_batch 一次 clang-scan-deps 调用跑合
     * 成编译数据库（"arguments" 数组形式——全程无 shell 引用）；cl 模式
     * 跑 cl 拼写条目：扫描器从 argv[0] 或命令内 --driver-mode=cl flag 取
     * 驱动模式（23.1.3 上实证：命令内形式产出完整 P1689 规则）；cl 条目
     * 里的 gnu -std 拼写被忽略、扫描落 c++14 默认（模块语法不可见），
     * 故 /std: 在此强制。scan_argv0 非空时重拼 db 的编译器 token
     * （clang-cl.exe 垫片兜底）。flags（设置时）覆盖逐单元权威（经典消
     * 费者扫描传消费者自己的记录 argv）。规则归属经 provides 的
     * source-path；未归属单元（无 provides 的规则或根本无规则——扫描器
     * 静默丢弃坏 TU 而 rc 保持 0，故规则存在即判定）回落逐文件扫描。扫
     * 描集是项目模块单元（模块路由与自建管道的输入）。U-A 兜底：忽略命令内模式
     * flag 的扫描器会对每个模块单元返 回零规则——在 .ccg 目录物化 clang-cl
     * 垫片（argv[0] 携带模式）重
     * 扫。经典消费者：逐文件扫描（罕见——预过滤器跳过每个无书写 import 行的
     * TU）；db 模式用消费者自己的记录 argv 扫描（其 include/define 事实）。
     * 缓存键段：平台三元组经 -print-target-triple 取得并消毒。体系轴
     * （self/db）与 db 路线的构建配置标签骑配置键：键命名本趟 pcm 子目
     * 录，兜底/cl 链（单一规范生产向量）与每个 db 配置（各自的记录
     * argv 变体）各拥独立的 `<config_key>`/ 目录、内放纯模块名 pcm 文件。
     * 体系或配置变更落入不同目录、旧目录由孤儿目录清理回收；只有引
     * 擎变更抹掉整个引擎目录。记录的 PCM 语言选项轴同理
     * 骑键：db 停止（或开始）记录的轴改变 std pcm 的 LangOpts 身份，
     * 必须落入新目录而非覆盖活目录（生产命令摘要反正会重建它；键使两
     * 变体不致互为载体并存）。建目录时恰好一次请求压缩（之后的文件继
     * 承 flag）——压缩从不门控正确性。先前运行的清单：同一引擎键下的
     * 唯一台账（条目携带各自 `<config_key>`/ 子目录下的 pcm 路径），引擎
     * 匹配即接受；陈旧属主清单（另一引擎写过此目录）与引擎层扁平 pcm 的
     * 目录各自抹掉整个目录（另一引擎写的 pcms 是异格式、绝不与新者
     * 混合——崩溃类教训；清单旁出现任何常规文件即按扁平 pcm 目录处理，
     * 本布局绝不写入）。先前条目按
     * 名+命令摘要查取：db 路线每（模块， 生产命令）一条目——多配置
     * 数据库产出同模块名的多个变体（记录 argv 不同），命令变更必须完
     * 全错过先前条目（重建 + 级联）而非部分匹配。
     * DAG 段：来自每条规则的提供者（接口 + 分区）；两文件提供同名模块
     * 时该模块的一切消费者降级。实现单元只消费不提供。额外项修剪：只
     * 构建项目单元 import 的传递 requires 闭包（环境模块根可能带树从不
     * import 的连接器模块——构建它们耗时且会在缺失依赖上失败）。拓扑
     * 序落选者处于（或依赖）import 环：接口 BMI 无法产出。
     * std pcm 段：std pcm 落在本趟 `<config_key>`/ 目录、用纯名（配置维度
     * 是子目录、绝不是文件名指纹）。地板/工具集缺席降级（
     * 14.44 之下零兼容投入——那些 std.ixx 世代的 STL 期导出错误无 flag
     * 向量可修）。姊妹引擎目录在本引擎下已死（绝不混喂新旧引擎
     * pcm），但只由显式 --force/--full 且超过 1 小时宽限期回收；增量/
     * update 保留它们（并发配置可能正靠其工作）。复用判定：同源内容
     * （stat 快路径 + 哈希确认）、同生产命令、pcm 在盘；db 路
     * 线每配置一趟、每配置自有 `<config_key>`/std.pcm——自身副本缺席的
     * 一趟从另一配置目录搬迁同一生产者产出（同命令摘要 = 同 pcm 字节）
     * 而非重编 30+ MB 接口。clang-cl 生产向量（配方，在 14.44 与 14.51
     * 工具集上证验）：cl 拼写、STL 源需要的 purview 内尖括号豁免、钉住
     * 的工具集/SDK 根、与 -clang:-o 的 BMI 输出命名（cl 模式
     * --precompile 下普通 -o 被静默忽略——输出默认 `<stem>`.pcm、覆盖危
     * 险——flag 与值各自包进 -clang:）。缩减 BMI：与 CMake
     * 在 -c 期间 -fmodule-output= 写出的工件字节相同，且关键的 parity
     * ——完整 pcm 序列化被 import 的定义、随后泄漏进同索引后续消费者
     * 解析成为带坏命名空间上下文的反序列化声明（自索引上实测：重复的
     * 空命名空间符号行）。记录语言选项轴同样骑 std 生产（std pcm 的
     * LangOpts 必须匹配将 import 它的记录 argv）。std 伪节点让闭包与消
     * 费者投喂看见它们。
     * 接口 BMI 段：闭包中不可用的依赖（环、构建失败、std 缺席）阻塞本
     * 节点与其全部下游（级联的降级方向——过度重建便宜、投喂坏集合是崩
     * 溃）。db 权威：接口单元的记录 argv（编译数据库自己对此文件
     * 的命令——构建用过的每个 -D/-I/-std/-target）加发接口增补；无记
     * 录条目的单元（cl 路由或无记录条目者）无权威可守：链基线适用、
     * 与其他生产向量一样折进摘要。防御性 std 钉：无任何 -std 的模块单
     * 元会骑驱动器默认（低于模块语法）——模块需要 >= c++20；记录遗漏
     * 以链的语言轴填补。无权威基线同样骑记录轴（此 pcm 与同轴下产出
     * 的 std pcm 及兄弟互喂互食）。兜底 include/define flag（
     * CCG_FALLBACK_FLAGS）随行：接口的全局模块片段必须在生产中解析其
     * 文本 include、恰如解析时。缩减 BMI 与上方 std 构建相同（与
     * CMake 消费者侧 pcm 对齐；完整 pcm 把定义泄漏进后续同索引解析）。
     * 记录的编译器身份折进摘要（以不同生产者编译器重录的数据库即命令
     * 变更）：argv 在加载时丢 argv[0]。布局重整：pcm 文件名是纯模块拼
     * 写（分区 mod:part 映射规则不变）；配置维度是本趟构建进的
     * `<config_key>`/ 子目录。一个配置内一个模块名恰有一条生产命令（db
     * 重复在路由层丢弃；兜底单向量），名字不可能相撞——命令变更重建同
     * 一文件、陈旧清单条目被下方活路径感知的清除丢弃。有效性：自身源
     * 未变（stat 快路径 + 哈希确认）、生产命令未变、每个依赖仍有效
     * （级联）、pcm 在盘。
     * 合成命令段：消费者解析向量（dialect_cl）配方 A = 带引擎自述 target
     * 与 3 轴的 cl 模式（-Xclang -fexternc-nounwind、-fstack-protector-
     * strong 与 -fms-compatibility 钉住，PATH 依赖的自动探测无从歪曲
     * /EHsc 会烤进的东西；target 取引擎驱动器 -print-target-triple 的
     * 自述、随主机体系走，探询失败回落写死的 x64 msvc 三元组并注记——
     * 写死值在 arm64 主机会把全部 TU 按 x64 ABI 烤进 BMI 身份）；配方 B
     * （CCG_MSVC_GNU_VECTOR，
     * 有文档的单元兜底、不是第二条流水线）：同一批 cl 构建 pcm 的 gnu
     * 模式解析——4 flag 向量作为一个单元施加。覆盖降级规则（模块单元
     * 与经典消费者共享）：头单元完全离开投喂解析（其 import 行改写为
     * `#include`）；会传递投喂 std 的 MSVC 地 TU——直接 import
     * std/std.compat、或 import 闭包绑 std 的任何模块（再导出链）——
     * 同时文本包含 STL 头的，绝不见 std.pcm：伞头覆盖替换 std import
     * 行、闭包含 std 的投喂全弃、被弃直接 import 的书写行消隐（无映射
     * 的 import 会让降级存活的解析硬失败）。冲突按规则避免、绝不事后
     * 诊断。扫描不报告的头单元 import 行（实测）从书写文本检测；无论
     * 方言都降级为 include（初版策略）。模块单元：接口 TU 喂其依赖
     * 闭包解析（绝不喂自己的 pcm）；降级单元携带点名类。db 模式消费
     * 者解析 argv 是记录 argv（权威）——兜底/cl 链向量绝不顶替记录命
     * 令；无权威额外项同样骑记录轴解析（其投喂——首当其冲 std pcm—
     * —带着轴产出）。接口单元需要显式语言：.ixx 对 clang 是"linker
     * input"；实现单元按普通 C++ 解析。例外是仅有头单元的降级：
     * 唯一模块级依赖是头单元（未书写全局模块片段）的接口降级为经典解
     * 析——模块声明同宽消隐、头单元 import 变文本 include（purview 内
     * include 系统味头是 ODR 错误，初版降级）。无显式 -x 时 .ixx 在
     * 两方言都是 "linker input"——去模块的解析仍需强制语言、只
     * 是非模块模式。db 路由单元的记录 argv 可能已强制模块语言；
     * 仅缺席时追加 -x c++-module，重放绝不携带双 token。本单元构建产出
     * 的 pcm 是失败分类学里该模块的生产者身份。经典消费者：同样投喂
     * 就地追加。
     * 清除段：db 路线上其他配置的变体（本次每配置一趟；每趟重写此清
     * 单）只要 pcm 存在且源仍在数据库模块单元之列就在趟内存活——同配
     * 置陈旧摘要（记录命令变了；其文件名此刻也是活条目的）、离开数据
     * 库的模块、或配置前时代的旧条目（config ""）不结转、被清除。项目
     * 模块需要其源在数据库单元中；std/std.compat 条目的源按设计在数
     * 据库之外（引擎自身安装）——其存活性随配置。模块离开 DAG（或其
     * 记录命令变更、文件已在同一纯名下重建）时：仅当无活/结转条目仍
     * 需要该文件才删除。零条目的探针趟（如 gnu 引擎下的 msvc-stl 标准库
     * 探测）不得持久化空台账——姊妹平台族目录保持干净（首条目时才建
     * 文件）。孤儿产物：只有显式 --force/--full 且 mtime 超过 1 小时宽限
     * 期、且不被重新读取的完整清单（含兄弟配置条目）引用时才删除；增量/
     * update 从不删除其它 `<config_key>`/ 目录（"作废一个配置" 不再由一次
     * 普通索引触发）。
     */
    [[nodiscard]]
    auto self_build_modules(
        const SelfBuildOptions&         opt,
        const std::vector<std::string>& module_units,
        std::vector<CompileCommand>&    classic) -> SelfBuildResult
    {
        if (module_units.empty())
        {
            return detail::self_build_header_unit_corpus(opt, classic);
        }
        SelfBuildResult   out;
        const DriverInfo& info = driver_info();
        const auto        engine = detail::check_self_build_preconditions(
            opt,
            module_units,
            info,
            out);
        if (!engine.has_value())
        {
            return out;
        }
        const detail::SelfBuildRoute route(opt);
        detail::SelfBuildScan scan(opt, route, info, *engine, module_units);
        scan.rescan_with_cl_shim(opt, route, info, *engine, out);
        scan.rescan_unruled_units(info, *engine);
        scan.prepare_classic_consumers(route, info, *engine, classic);
        scan.note_scan_plan(opt, route, info, classic, out);
        detail::SelfBuildCache cache(opt, route, info, *engine, scan, out);
        cache.load_prior_manifest(opt, route, *engine, out);
        detail::SelfBuildGraph graph(scan);
        cache.build_std_pcm(opt, route, info, *engine, scan, out);
        graph.add_std_pseudo_nodes(opt, cache);
        graph.build_layers(opt, route, scan, info, cache, out);
        const detail::SelfBuildComposer composer(opt, route, cache, out);
        composer.compose_unit_commands(
            opt,
            route,
            scan,
            graph,
            info,
            module_units,
            out);
        composer.compose_classic_commands(route, scan, graph, classic, out);
        cache.write_back_manifest(opt, out);
        detail::note_self_build_summary(opt, route, cache, graph, out);
        return out;
    }

} // namespace cg::clang
