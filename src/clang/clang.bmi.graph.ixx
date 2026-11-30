/**
 * @module cg.clang.bmi.graph
 *
 * @brief 自建流水线的依赖图段（SelfBuildGraph）与投喂规则：模块依赖图、
 * 拓扑分层、传递闭包、降级规则、层内构建。
 */
export module cg.clang.bmi.graph;

import std;
import cg.util;
import cg.util.cstd;
import cg.clang.driver;
import cg.clang.compile_db;
import cg.clang.bmi.model;
import cg.clang.bmi.manifest;
import cg.clang.bmi.switches;
import cg.clang.bmi.scan;
import cg.clang.bmi.build;
import cg.clang.bmi.route;
import cg.clang.bmi.plan;
import cg.clang.bmi.cache;

export namespace cg::clang
{

    namespace detail
    {

        /**
         * @brief 接口节点的 Kahn 分层：每层收集"度数同时归零"的一批接口，
         *        层内保持名字序（确定性）；层间只依赖不交叉。
         *
         * @internal 同层两节点不可能有依赖边（u 传递依赖 v 则 u 的度数归零
         * 必然晚于 v，u 层 > v 层），互不在彼此传递闭包内——这是层内可并行
         * 构建、层间屏障后下游闭包的依据。未入任何层的节点在环上（或
         * 依赖环），由调用方按展平集标 module-dag-cycle（文本不变）。std
         * 伪节点绝不阻塞分层。
         */
        [[nodiscard]]
        auto topo_layers(
            const cg::util::StringMap<BmiNode>& nodes,
            const std::vector<std::string>&     interface_names)
            -> std::vector<std::vector<std::string>>
        {
            cg::util::StringMap<std::size_t>              degree;
            cg::util::StringMap<std::vector<std::string>> dependents;
            for (const std::string& name : interface_names)
            {
                const auto it = nodes.find(name);
                if (it == nodes.end())
                {
                    continue;
                }
                std::size_t pending = 0;
                for (const std::string& dep : it->second.direct)
                {
                    const auto dit = nodes.find(dep);
                    if (dit == nodes.end() || !dit->second.interface)
                    {
                        continue; // std 伪节点绝不阻塞分层
                    }
                    ++pending;
                    dependents[dep].push_back(name);
                }
                degree[name] = pending;
            }
            std::vector<std::string> ready;
            for (const auto& [name, pending] : degree)
            {
                if (pending == 0)
                {
                    ready.push_back(name);
                }
            }
            std::ranges::sort(ready);
            std::vector<std::vector<std::string>> layers;
            while (!ready.empty())
            {
                // 整层弹出：度数归零轮次即并行波次，层内名字序延续既有确定性
                // 纪律；弹层时对层内节点的 dependents 减度收集下层。
                layers.push_back(ready);
                std::vector<std::string> next;
                for (const std::string& name : ready)
                {
                    for (const std::string& follower : dependents[name])
                    {
                        if (--degree[follower] == 0)
                        {
                            next.push_back(follower);
                        }
                    }
                }
                std::ranges::sort(next);
                ready = std::move(next);
            }
            return layers;
        }

        /**
         * @brief 节点 requires 在节点表上的传递闭包（按调用方记忆化）。
         *
         * @internal 这是分区与 `export import` 再导出整模块都必须在每次消费
         * 编译被投喂的依据。
         */
        [[nodiscard]]
        auto closure_of(
            const std::string&                             name,
            const cg::util::StringMap<BmiNode>&            nodes,
            cg::util::StringMap<std::vector<std::string>>& memo)
            -> std::vector<std::string>
        {
            if (const auto it = memo.find(name); it != memo.end())
            {
                return it->second;
            }
            std::vector<std::string> out;
            const auto               it = nodes.find(name);
            if (it != nodes.end())
            {
                cg::util::StringSet      seen;
                std::vector<std::string> stack = it->second.direct;
                while (!stack.empty())
                {
                    const std::string dep = stack.back();
                    stack.pop_back();
                    if (!seen.insert(dep).second)
                    {
                        continue;
                    }
                    out.push_back(dep);
                    if (const auto dit = nodes.find(dep); dit != nodes.end())
                    {
                        for (const std::string& deeper : dit->second.direct)
                        {
                            stack.push_back(deeper);
                        }
                    }
                }
            }
            std::ranges::sort(out);
            memo.emplace(name, out);
            return out;
        }

        /**
         * @brief TU 的 P1689 扫描规则是否牵涉 std 模块（直接 require 或经依赖
         *        闭包传递）。
         *
         * 这是 std 伞头 overlay（`import std;` 行替换为工具链伞头文件、
         * std 系投喂丢弃）的第一道前提：不 import std 的 TU（哪怕文本包含
         * 整个 STL——stdafx 文本包含是合法且常见的 MSVC 形态）绝不进入伞头
         * 层，否则伞头替换无从发生而 std 系投喂已被抹除，解析反被拆台。
         * 头单元 require（名字即头路径拼写）与 std 无关，恒不触发。闭包传递
         * 是真实前提而非保守放大：依赖模块的 BMI 自建自 std 系 pcm，投喂它
         * 就传递加载 std.pcm，与 TU 文本包含的 STL 头冲突（two-stdlib-clash）。
         *
         * @param reqs 该 TU 的 P1689 requires（扫描规则原文；/reference 名单
         *             兜底由调用方并入后同样适用）
         * @param nodes 工程模块 DAG（含 std 伪节点）
         * @param memo  闭包记忆化（调用方持有，跨 TU 复用）
         */
        [[nodiscard]]
        auto requires_std(
            const std::vector<ScanRequire>&                reqs,
            const cg::util::StringMap<BmiNode>&            nodes,
            cg::util::StringMap<std::vector<std::string>>& memo) -> bool
        {
            return std::ranges::any_of(
                reqs,
                [&](const ScanRequire& rq)
                {
                    if (looks_like_header_unit(rq.name))
                    {
                        return false;
                    }
                    if (rq.name == "std" || rq.name == "std.compat")
                    {
                        return true;
                    }
                    const std::vector<std::string> closure =
                        closure_of(rq.name, nodes, memo);
                    return std::ranges::find(closure, "std") != closure.end()
                           || std::ranges::find(closure, "std.compat")
                                  != closure.end();
                });
        }

        /**
         * @brief 降级面：头单元 overlay 与 std 伞头前提门。
         *
         * @internal 伞头前提门（requires_std）：P1689 规则确实牵涉 std 才
         * 允许 overlay；文本 STL 包含（stdafx 形态）单独绝不触发。
         */
        inline void apply_degrade_rules_for(
            CompileCommand&                                cc,
            const std::vector<ScanRequire>&                reqs,
            std::vector<ModuleFeed>&                       feeds,
            bool                                           dialect_cl,
            const cg::util::StringMap<BmiNode>&            nodes,
            cg::util::StringMap<std::vector<std::string>>& closure_memo,
            const std::vector<std::string>&                toolset_roots)
        {
            attach_header_unit_overlay(cc, reqs);
            const bool needs_std = requires_std(reqs, nodes, closure_memo);
            if (dialect_cl && needs_std
                && text_has_stl_include(cc.file, toolset_roots))
            {
                cc.overlay.std_umbrella = true;
                for (const ScanRequire& rq : reqs)
                {
                    if (rq.name == "std" || rq.name == "std.compat")
                    {
                        cg::util::push_unique(cc.overlay_imports, rq.name);
                    }
                }
                std::erase_if(
                    feeds,
                    [&](const ModuleFeed& feed)
                    {
                        const bool is_std =
                            feed.name == "std" || feed.name == "std.compat";
                        const std::vector<std::string> closure =
                            closure_of(feed.name, nodes, closure_memo);
                        const bool std_bound =
                            is_std
                            || std::ranges::find(closure, "std")
                                   != closure.end()
                            || std::ranges::find(closure, "std.compat")
                                   != closure.end();
                        if (std_bound && !looks_like_header_unit(feed.name)
                            && std::ranges::any_of(
                                reqs,
                                [&](const ScanRequire& rq)
                                { return rq.name == feed.name; }))
                        {
                            cg::util::push_unique(
                                cc.overlay.dropped_modules,
                                feed.name);
                            cg::util::push_unique(
                                cc.overlay_imports,
                                feed.name);
                        }
                        return std_bound;
                    });
            }
        }

        /**
         * @brief 消费者的模块投喂表组装。
         *
         * @return 投喂不可满足时的失败文本（调用方逐文件降级）。
         */
        [[nodiscard]]
        inline auto module_feeds_error(
            const std::vector<std::string>&                names,
            std::vector<ModuleFeed>&                       feeds,
            const std::vector<std::string>*                reference_names,
            const cg::util::StringMap<BmiNode>&            nodes,
            cg::util::StringMap<std::vector<std::string>>& closure_memo,
            const cg::util::StringMap<std::string>&        ambiguous_of_name,
            const cg::util::StringMap<std::string>&        std_node_failure)
            -> std::optional<std::string>
        {
            std::map<std::string, std::string> resolved; // 有序、去重
            for (const std::string& direct : names)
            {
                if (const auto a = ambiguous_of_name.find(direct);
                    a != ambiguous_of_name.end())
                {
                    return a->second;
                }
                std::vector<std::string> closure =
                    closure_of(direct, nodes, closure_memo);
                closure.push_back(direct);
                for (const std::string& dep : closure)
                {
                    const auto dit = nodes.find(dep);
                    if (dit != nodes.end() && dit->second.available
                        && !dit->second.pcm.empty())
                    {
                        resolved.emplace(dep, dit->second.pcm);
                        continue;
                    }
                    if (const auto f = std_node_failure.find(dep);
                        f != std_node_failure.end())
                    {
                        return f->second;
                    }
                    if (dit != nodes.end() && !dit->second.failure.empty())
                    {
                        return dit->second.failure;
                    }
                    return std::format(
                        "module-not-found: no provider under the roots for "
                        "module '{}' ({}) - the TU degrades to tier-1",
                        dep,
                        reference_names != nullptr
                                && std::ranges::find(*reference_names, dep)
                                       != reference_names->end()
                            ? "the build's /reference names it, but no module "
                              "source under the roots provides it"
                            : "self-build scan");
                }
            }
            for (const auto& [dep, pcm] : resolved)
            {
                feeds.push_back(ModuleFeed{.name = dep, .pcm = pcm});
            }
            return std::nullopt;
        }

        /**
         * @brief 自建流水线的依赖图段：模块依赖图、拓扑分层、传递闭包、
         * 层内构建。
         *
         * @internal 构造即建图（节点表、二义模块名、分层、层序、环标记）；
         * 随后的成员函数按流程顺序逐个调用：标准库伪节点（在标准库产物
         * 构建之后）、逐层构建。
         */
        class SelfBuildGraph
        {
        public:
            explicit SelfBuildGraph(const SelfBuildScan& scan);

            /// 把 std 与 std.compat 伪节点挂进依赖图（缺席记进失败表），
            /// 并确保配置目录存在。
            void add_std_pseudo_nodes(
                const SelfBuildOptions& opt,
                const SelfBuildCache&   cache);

            /// 逐层构建接口
            /// BMI：层前预检与复用判定、层内并行或串行执行、层收尾写回
            /// （新产出的条目推进缓存段的清单）。
            void build_layers(
                const SelfBuildOptions& opt,
                const SelfBuildRoute&   route,
                const SelfBuildScan&    scan,
                const DriverInfo&       info,
                SelfBuildCache&         cache,
                SelfBuildResult&        out);

            /// 模块依赖图的节点，按模块名索引（含 std 伪节点）。
            cg::util::StringMap<BmiNode> nodes;
            /// 两文件提供同名模块时的失败文本，按模块名索引。
            cg::util::StringMap<std::string> ambiguous_of_name;
            /// 拓扑分层（层间依赖序，层内名字序）。
            std::vector<std::vector<std::string>> layers;
            /// 展平层序（层间依赖序，层内名字序）。
            std::vector<std::string> order;
            /// std 伪节点缺席时的失败文本，按模块名索引。
            cg::util::StringMap<std::string> std_node_failure;
            /// 传递闭包的记忆化表，按模块名索引。
            cg::util::StringMap<std::vector<std::string>> closure_memo;
            /// 峰值工人数观测（汇总 note 披露）。
            int peak_workers = 1;
        };

        SelfBuildGraph::SelfBuildGraph(const SelfBuildScan& scan)
        {
            cg::util::StringMap<std::string> source_of_name;

            for (const auto& [unit, rule] : scan.rule_of_unit)
            {
                for (const ScanProvide& p : rule.provides)
                {
                    if (!p.is_interface)
                    {
                        continue; // 实现单元只消费、不提供
                    }
                    const std::string source =
                        p.source.empty() ? unit : cg::util::norm_path(p.source);
                    const auto it = source_of_name.find(p.name);
                    if (it != source_of_name.end() && it->second != source)
                    {
                        ambiguous_of_name.emplace(
                            p.name,
                            std::format(
                                "self-build-unavailable: module '{}' is "
                                "provided by two files ('{}' and '{}') - "
                                "the module DAG is ambiguous",
                                p.name,
                                it->second,
                                source));
                        continue;
                    }
                    if (it != source_of_name.end())
                    {
                        continue;
                    }
                    source_of_name.emplace(p.name, source);
                    detail::BmiNode node;
                    node.name = p.name;
                    node.source = source;
                    node.interface = true;
                    for (const ScanRequire& rq : rule.requires_names)
                    {
                        node.direct.push_back(rq.name);
                    }
                    std::ranges::sort(node.direct);
                    auto [keep, last] = std::ranges::unique(node.direct);
                    node.direct.erase(keep, last);
                    nodes.emplace(p.name, std::move(node));
                }
            }

            std::vector<std::string> interface_names;
            interface_names.reserve(nodes.size());
            for (const auto& [name, node] : nodes)
            {
                interface_names.push_back(name);
            }
            std::ranges::sort(interface_names);
            layers = detail::topo_layers(nodes, interface_names);
            for (const std::vector<std::string>& layer : layers)
            {
                order.insert(order.end(), layer.begin(), layer.end());
            }
            {
                const cg::util::StringSet ordered{order.begin(), order.end()};
                for (const std::string& name : interface_names)
                {
                    if (ordered.contains(name))
                    {
                        continue;
                    }
                    const auto it = nodes.find(name);
                    if (it != nodes.end() && it->second.failure.empty())
                    {
                        it->second.failure = std::format(
                            "module-dag-cycle: module '{}' participates in (or "
                            "depends on) an import cycle - the interface BMI "
                            "cannot be produced; the TU degrades to tier-1",
                            name);
                    }
                }
            }
        }

        void SelfBuildGraph::add_std_pseudo_nodes(
            const SelfBuildOptions& opt,
            const SelfBuildCache&   cache)
        {
            if (cache.std_available)
            {
                detail::BmiNode node;
                node.name = "std";
                node.interface = false;
                node.pcm = detail::std_pcm_path(cache.config_dir, "std");
                node.available = true;
                nodes.emplace("std", node);
                detail::BmiNode compat;
                compat.name = "std.compat";
                compat.interface = false;
                compat.direct = {"std"};
                compat.pcm =
                    detail::std_pcm_path(cache.config_dir, "std.compat");
                // 存在还不够：0 字节/半截文件是失败构建的残骸，投喂它只会让
                // 消费者以同样的错误失败。非空才算可用。
                compat.available =
                    opt.dry_run || detail::artifact_size(compat.pcm) > 0;
                if (compat.available)
                {
                    nodes.emplace("std.compat", compat);
                }
                else
                {
                    std_node_failure.emplace(
                        "std.compat",
                        "std-bmi-build-failed: the std.compat BMI is absent - "
                        "TUs importing it degrade to tier-1");
                }
            }
            else
            {
                std_node_failure.emplace("std", cache.std_failure);
                std_node_failure.emplace("std.compat", cache.std_failure);
            }

            if (!opt.dry_run)
            {
                detail::ensure_cache_dir(cache.config_dir);
            }
        }

        void SelfBuildGraph::build_layers(
            const SelfBuildOptions& opt,
            const SelfBuildRoute&   route,
            const SelfBuildScan&    scan,
            const DriverInfo&       info,
            SelfBuildCache&         cache,
            SelfBuildResult&        out)
        {
            namespace fs = std::filesystem;
            // 闭包预算：closure_of 只读构建期不变的 direct 字段（扫描期冻结），
            // 循环前按展平序一次算齐——此后含层内并行任务全程只读零锁。
            for (const std::string& name : order)
            {
                (void)detail::closure_of(name, nodes, closure_memo);
            }

            // 层前预备（主线程纯读组装，构建任务的输入）与结果槽（任务按下标
            // 独占写，屏障后主线程按名字序读——节点表与清单条目绝不被工人
            // 线程触碰，无锁协议）。
            // 串行对照门（测试与排障的逃生门，非产品面）：置 CCG_BMI_SERIAL 时
            // 层内任务改在主线程逐个执行——同一任务体、同一收尾顺序，产物与
            // 并行形态逐字节一致，供逐字节对照与并行无关缺陷的二分。
            const bool serial_bmi =
                cg::util::cstd::get_env("CCG_BMI_SERIAL").has_value();
            // 峰值工人数观测（汇总 note 披露）：各层开工数 =
            // resolve_worker_count (opt.jobs,
            // 层宽)，全程峰值即统一并发上限在本段的实际生效面（窄层
            // 天然封顶：层宽 3 时开不出 8 路）。全复用/干跑/串行门下无池运行，
            // 恒为 1。
            peak_workers = 1;

            for (const std::vector<std::string>& layer : layers)
            {
                // —— 层前主线程预检（纯读；屏障保证上游 failure/reusable
                // 已确定，
                // 同层节点互不在彼此闭包内，批量预检与逐节点串行判定等价）——
                std::vector<detail::LayerPrep> preps;
                for (const std::string& name : layer)
                {
                    detail::BmiNode& node = nodes.at(name);
                    if (!node.failure.empty())
                    {
                        continue;
                    }
                    const std::vector<std::string>& closure =
                        detail::closure_of(name, nodes, closure_memo);
                    bool        blocked = false;
                    std::string blocker;
                    for (const std::string& dep : closure)
                    {
                        if (const auto a = ambiguous_of_name.find(dep);
                            a != ambiguous_of_name.end())
                        {
                            blocked = true;
                            blocker = a->second;
                            break;
                        }
                        if (const auto f = std_node_failure.find(dep);
                            f != std_node_failure.end())
                        {
                            blocked = true;
                            blocker = f->second;
                            break;
                        }
                        const auto dit = nodes.find(dep);
                        if (dit != nodes.end() && !dit->second.failure.empty())
                        {
                            blocked = true;
                            blocker = dit->second.failure;
                            break;
                        }
                    }
                    if (blocked)
                    {
                        node.failure = blocker;
                        continue;
                    }

                    // 参数向量经 detail::bmi_replay_argv
                    // 组装：不含引擎可执行路径 （run_tool
                    // 首参已带；参数向量里再带一份就是参数逃逸真凶—— 命令行双份
                    // .exe，/TP 把第二份强制成 C++ 输入，双输入 + -clang:-o 报
                    // cannot specify -o when generating multiple output
                    // files）。argv 结构随本修复变化，canonical 命令哈希随
                    // 之改变：旧清单条目一律 miss、BMI
                    // 一次性全量重建（预期行为）。
                    const CompileCommand*          recorded = nullptr;
                    const detail::MsvcModuleStrip* recorded_strip = nullptr;
                    if (route.db)
                    {
                        const auto rit =
                            scan.stripped_recorded.find(node.source);
                        if (rit != scan.stripped_recorded.end())
                        {
                            recorded = &opt.recorded.find(node.source)->second;
                            recorded_strip = &rit->second;
                        }
                    }
                    std::vector<std::pair<std::string, std::string>> dep_feeds;
                    for (const std::string& dep : closure)
                    {
                        const auto dit = nodes.find(dep);
                        if (dit != nodes.end())
                        {
                            dep_feeds.emplace_back(dep, dit->second.pcm);
                        }
                    }
                    std::vector<std::string> argv = detail::bmi_replay_argv(
                        recorded_strip,
                        route.dialect_cl,
                        route.cl_std,
                        opt.std_value,
                        opt.langopt_axes,
                        scan.scan_base.cl_base,
                        scan.scan_base.gnu_base,
                        dep_feeds);
                    std::string canonical;
                    for (const std::string& a : argv)
                    {
                        canonical += a + "\n";
                    }
                    canonical += node.source + "\n";
                    if (recorded != nullptr && !recorded->compiler.empty())
                    {
                        canonical += recorded->compiler + "\n";
                    }
                    const std::string command = detail::hash_text(canonical);
                    const std::string pcm = cg::util::norm_path(
                        (fs::path{cache.config_dir}
                         / std::format(
                             "{}.pcm",
                             detail::sanitize_pcm_name(name)))
                            .lexically_normal()
                            .generic_string());
                    const auto entry_it = cache.prior.find(
                        detail::bmi_entry_key(name, std::string_view{command}));
                    const BmiEntry* entry_prior = entry_it == cache.prior.end()
                                                      ? nullptr
                                                      : &entry_it->second;
                    const detail::SourceCheck check =
                        detail::check_source(node.source, entry_prior);
                    if (!opt.force && check.matches_prior
                        && entry_prior != nullptr
                        && entry_prior->command == command)
                    {
                        bool deps_valid = true;
                        for (const std::string& dep : closure)
                        {
                            const auto dit = nodes.find(dep);
                            if (dit != nodes.end()
                                && dit->second
                                       .interface && !dit->second.reusable)
                            {
                                deps_valid = false;
                                break;
                            }
                        }
                        const std::int64_t cached =
                            detail::cached_pcm_size(pcm, entry_prior->pcm_size);
                        if (deps_valid && cached > 0)
                        {
                            node.reusable = true;
                            node.available = true;
                            node.pcm = pcm;
                            BmiEntry entry = *entry_prior;
                            entry.mtime = check.stat.mtime;
                            entry.size = check.stat.size;
                            entry.pcm_size = cached;
                            entry.requires_names = node.direct;
                            cache.manifest.entries.push_back(std::move(entry));
                            ++out.reused;
                            continue;
                        }
                    }
                    if (opt.dry_run)
                    {
                        node.available = true;
                        node.pcm = pcm;
                        continue;
                    }
                    detail::LayerPrep prep;
                    prep.name = name;
                    prep.argv = std::move(argv);
                    prep.command = command;
                    prep.prior_entry = entry_prior;
                    prep.pcm = pcm;
                    preps.push_back(std::move(prep));
                }
                if (preps.empty())
                {
                    continue;
                }

                // —— 层内构建：每任务一个 clang 子进程（run_tool 每调用独立
                // CreateProcess，进程级隔离）；源身份在任务体内、构建动作前一
                // 刻取——排队与调度延迟不拉长 stat 与编译器读源之间的观测窗口
                // （update 期间 ixx 被改的边缘处理锚点：身份与内容至多在毫秒
                // 级窗口内错位，下一轮 stat/hash 必不匹配而重建自愈）。——
                std::vector<detail::LayerOutcome> outcomes(preps.size());
                if (serial_bmi)
                {
                    for (std::size_t i = 0; i < preps.size(); ++i)
                    {
                        detail::run_layer_build_task(
                            preps,
                            outcomes,
                            nodes,
                            info.driver,
                            cache.engine_dir,
                            opt.db_config_label,
                            route.dialect_cl,
                            i);
                    }
                }
                else
                {
                    cg::util::pool::PoolRun pool_spec;
                    pool_spec.count = preps.size();
                    pool_spec.requested = cg::util::pool::resolve_worker_count(
                        opt.jobs,
                        preps.size());
                    peak_workers = std::max(peak_workers, pool_spec.requested);
                    pool_spec.task = [&](std::size_t i, int /*worker_id*/)
                    {
                        detail::run_layer_build_task(
                            preps,
                            outcomes,
                            nodes,
                            info.driver,
                            cache.engine_dir,
                            opt.db_config_label,
                            route.dialect_cl,
                            i);
                    };
                    cg::util::pool::run(std::move(pool_spec));
                } // 池 join 点即层屏障：本层产物全部落盘、结果槽全部写满

                // —— 层收尾（主线程，按层内名字序写回）：下一层此刻才开 ——
                for (std::size_t i = 0; i < preps.size(); ++i)
                {
                    detail::BmiNode&      node = nodes.at(preps[i].name);
                    detail::LayerOutcome& outcome = outcomes[i];
                    if (outcome.entry.has_value())
                    {
                        node.available = true;
                        node.reusable = false;
                        node.pcm = preps[i].pcm;
                        cache.manifest.entries.push_back(
                            std::move(*outcome.entry));
                        ++out.built;
                    }
                    else
                    {
                        node.failure = std::move(outcome.failure);
                    }
                }
            }
            for (const std::string& name : order)
            {
                detail::BmiNode& node = nodes.at(name);
                if (node.failure.empty() && !node.available)
                {
                    node.failure = std::format(
                        "module-build-failed: a dependency of module '{}' did "
                        "not build",
                        name);
                }
            }
        }

    } // namespace detail
} // namespace cg::clang
