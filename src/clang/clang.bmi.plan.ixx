/**
 * @module cg.clang.bmi.plan
 *
 * @brief 自建流水线的扫描段（SelfBuildScan）：记录命令剥开关、整批扫描与
 * 补扫、经典消费者准备、干跑诊断。
 */
export module cg.clang.bmi.plan;

import std;
import cg.util;
import cg.clang.driver;
import cg.clang.compile_db;
import cg.clang.bmi.model;
import cg.clang.bmi.switches;
import cg.clang.bmi.scan;
import cg.clang.bmi.build;
import cg.clang.bmi.route;

export namespace cg::clang
{

    namespace detail
    {

        /**
         * @brief 自建流水线的扫描段：记录命令剥开关、整批扫描与补扫、
         * 经典消费者准备、干跑诊断。
         *
         * @internal 构造即完成整批扫描（会跑一次 clang-scan-deps 子进程）；
         * 随后的成员函数按流程顺序逐个调用：垫片重扫、无规则单元补扫、
         * 经典消费者准备、干跑诊断。
         */
        class SelfBuildScan
        {
        public:
            SelfBuildScan(
                const SelfBuildOptions&         opt,
                const SelfBuildRoute&           route,
                const DriverInfo&               info,
                const SelfBuildEngine&          engine,
                const std::vector<std::string>& module_units);

            /// cl 模式整批扫描零规则时物化 clang-cl
            /// 垫片重扫（干跑只指向未来路径）。
            void rescan_with_cl_shim(
                const SelfBuildOptions& opt,
                const SelfBuildRoute&   route,
                const DriverInfo&       info,
                const SelfBuildEngine&  engine,
                SelfBuildResult&        out);

            /// 无规则单元逐个补扫（整批扫描静默丢弃的单元单独再扫一次）。
            void rescan_unruled_units(
                const DriverInfo&      info,
                const SelfBuildEngine& engine);

            /// 经典消费者准备：就地剥除重放 argv 的模块开关，按记录 argv 扫描。
            void prepare_classic_consumers(
                const SelfBuildRoute&        route,
                const DriverInfo&            info,
                const SelfBuildEngine&       engine,
                std::vector<CompileCommand>& classic);

            /// 干跑诊断：逐 TU 打印扫描规则与实际发往扫描器的 argv。
            void note_scan_plan(
                const SelfBuildOptions&            opt,
                const SelfBuildRoute&              route,
                const DriverInfo&                  info,
                const std::vector<CompileCommand>& classic,
                SelfBuildResult&                   out) const;

            /// 记录 argv 剥除 MSVC 模块开关后的结果，按文件索引。
            cg::util::StringMap<MsvcModuleStrip> stripped_recorded;
            /// /reference 名单（构建系统声明的消费名单），按文件索引。
            cg::util::StringMap<std::vector<std::string>> reference_modules;
            /// 扫描旗标基座（方言与钉扎目录的只读快照）。
            ScanFlagsBase scan_base;
            /// 扫描器的 argv[0]；非空时指向 clang-cl
            /// 垫片（干跑只指向未来路径）。
            std::string scan_argv0;
            /// 去重后的扫描单元清单（规范路径）。
            std::vector<std::string> scan_units;
            /// 模块单元的 P1689 规则，按单元索引。
            cg::util::StringMap<ScanRule> rule_of_unit;
            /// 初始整批扫描的 stderr 首行（归属模糊）。
            std::string batch_scan_err;
            /// ccg 配置目录：BMI 缓存子树与 clang-cl 垫片的锚。
            std::filesystem::path ccg_cfg;
            /// 引擎无关共享物的根（布局文件夹根，配置目录的父）。
            std::string shared_ccg_root;
            /// 逐单元补扫仍无规则时的扫描器 stderr，按单元索引。
            cg::util::StringMap<std::string> scan_err_of_unit;
            /// 经典消费者的扫描规则，按文件索引。
            cg::util::StringMap<ScanRule> classic_rules;
        };

        SelfBuildScan::SelfBuildScan(
            const SelfBuildOptions&         opt,
            const SelfBuildRoute&           route,
            const DriverInfo&               info,
            const SelfBuildEngine&          engine,
            const std::vector<std::string>& module_units)
        {
            namespace fs = std::filesystem;
            // 剥离层 + /reference 名单：记录 argv 的 MSVC 模块开关在每个消费
            // 点（扫描/BMI 生产/重放）剥除——clang 家工具一律不再见到它们；
            // /reference 的名字是构建系统声明的消费名单，喂给注入与扫描器结
            // 果取并集（扫描器漏检由它兜底）。gnu 方言命令无这些开关，剥离是
            // 逐字节恒等操作。
            for (const auto& [file, rec] : opt.recorded)
            {
                detail::MsvcModuleStrip strip =
                    detail::strip_msvc_module_switches(rec.argv);
                stripped_recorded.emplace(file, std::move(strip));
            }
            for (const auto& [file, strip] : stripped_recorded)
            {
                if (!strip.references.empty())
                {
                    reference_modules.emplace(file, strip.references);
                }
            }

            // 扫描旗标基座：cl 基座的钉扎目录在 msvc-stl 无布线时取记录切片，
            // 其余情形取 std 源布线（与 cl 基座口径一致）。
            const std::vector<std::string>& cl_pin_dirs =
                route.std_source_resolved.stdlib_impl == "msvc-stl"
                        && route.std_source_resolved.wiring.empty()
                    ? route.cl_dirs
                    : route.std_source_resolved.wiring;
            scan_base = detail::ScanFlagsBase{
                .db = route.db,
                .cl = route.cl,
                .root = opt.root,
                .std_value = opt.std_value,
                .langopt_axes = opt.langopt_axes,
                .gnu_base = detail::gnu_base_argv(opt.root),
                .cl_base = detail::cl_base_argv_of(
                    route.cl_std,
                    cl_pin_dirs,
                    opt.cl_defines,
                    opt.root)};

            {
                cg::util::StringSet seen;
                for (const std::string& unit : module_units)
                {
                    const std::string norm = cg::util::norm_path(unit);
                    if (seen.insert(norm).second)
                    {
                        scan_units.push_back(norm);
                    }
                }
            }
            {
                detail::P1689Scan batch = detail::scan_unit_batch(
                    scan_base,
                    stripped_recorded,
                    scan_argv0.empty() ? std::string{info.driver} : scan_argv0,
                    engine.scan_deps,
                    scan_units,
                    true);
                batch_scan_err = std::move(batch.err);
                detail::populate_unit_rules(
                    batch.rules,
                    scan_units,
                    rule_of_unit);
            }
            // 布局锚（裁量 a/b）：BMI 缓存子树整体挂配置目录；垫片等引擎无关
            // 共享物留配置目录的父（布局文件夹根）。垫片物化在扫描兜底之前
            // 就需要它，故在此先行定锚。
            ccg_cfg = !opt.ccg_config_dir.empty()
                          ? fs::path{opt.ccg_config_dir}
                          : fs::path{opt.root} / ".ccg" / "self";
            shared_ccg_root = cg::util::norm_path(
                ccg_cfg.parent_path().lexically_normal().generic_string());
        }

        void SelfBuildScan::rescan_with_cl_shim(
            const SelfBuildOptions& opt,
            const SelfBuildRoute&   route,
            const DriverInfo&       info,
            const SelfBuildEngine&  engine,
            SelfBuildResult&        out)
        {
            namespace fs = std::filesystem;
            if (route.cl && rule_of_unit.empty() && !scan_units.empty())
            {
                std::error_code ec;
                const fs::path  shim =
                    fs::path{shared_ccg_root} / "clang-cl.exe";
                if (opt.dry_run)
                {
                    // 干跑保真：垫片在扫描里只作 argv[0] 的身份供扫描器判方言
                    // （从不被执行），无需物化文件即可指向未来路径重扫——干跑
                    // 的规则集与降级计数和真实运行完全一致，不再更悲观。
                    scan_argv0 = shim.lexically_normal().generic_string();
                    detail::P1689Scan rescan = detail::scan_unit_batch(
                        scan_base,
                        stripped_recorded,
                        scan_argv0,
                        engine.scan_deps,
                        scan_units,
                        true);
                    batch_scan_err = std::move(rescan.err);
                    detail::populate_unit_rules(
                        rescan.rules,
                        scan_units,
                        rule_of_unit);
                }
                else
                {
                    fs::create_directories(shim.parent_path(), ec);
                    std::error_code copy_ec;
                    fs::copy_file(
                        cg::util::platform::fs_path_from_utf8(info.driver),
                        shim,
                        fs::copy_options::overwrite_existing,
                        copy_ec);
                    if (copy_ec)
                    {
                        out.notes.push_back(
                            std::format(
                                "module BMIs: cl-mode scan produced no rules "
                                "and the clang-cl shim could not be "
                                "materialized ({}) - module TUs degrade to "
                                "tier-1",
                                copy_ec.message()));
                    }
                    else
                    {
                        scan_argv0 = shim.lexically_normal().generic_string();
                        detail::P1689Scan rescan = detail::scan_unit_batch(
                            scan_base,
                            stripped_recorded,
                            scan_argv0,
                            engine.scan_deps,
                            scan_units,
                            true);
                        batch_scan_err = std::move(rescan.err);
                        detail::populate_unit_rules(
                            rescan.rules,
                            scan_units,
                            rule_of_unit);
                    }
                }
            }
        }

        void SelfBuildScan::rescan_unruled_units(
            const DriverInfo&      info,
            const SelfBuildEngine& engine)
        {
            for (const std::string& unit : scan_units)
            {
                if (rule_of_unit.contains(unit))
                {
                    continue;
                }
                detail::P1689Scan solo = detail::scan_unit_batch(
                    scan_base,
                    stripped_recorded,
                    scan_argv0.empty() ? std::string{info.driver} : scan_argv0,
                    engine.scan_deps,
                    {unit},
                    true);
                if (solo.rules.size() == 1)
                {
                    rule_of_unit.emplace(unit, std::move(solo.rules.front()));
                }
                else
                {
                    scan_err_of_unit.emplace(unit, std::move(solo.err));
                }
            }
        }

        void SelfBuildScan::prepare_classic_consumers(
            const SelfBuildRoute&        route,
            const DriverInfo&            info,
            const SelfBuildEngine&       engine,
            std::vector<CompileCommand>& classic)
        {
            // classic 重放 argv 的剥离（第三个消费点）：模块消费 TU 记录命令里
            // 的 /reference /ifcSearchDir 等就地剥除（/reference 名单记账），
            // 扫描与重放共用同一份干净 argv。
            for (CompileCommand& cc : classic)
            {
                if (!route.db)
                {
                    break; // gnu 记录命令不含 MSVC 开关——argv 逐字节不动
                }
                detail::MsvcModuleStrip strip =
                    detail::strip_msvc_module_switches(cc.argv);
                if (strip.stripped)
                {
                    cc.argv = std::move(strip.argv);
                }
                if (!strip.references.empty())
                {
                    reference_modules.emplace(
                        cg::util::norm_path(cc.file),
                        std::move(strip.references));
                }
            }
            for (const CompileCommand& cc : classic)
            {
                if (!text_has_import(cc.file))
                {
                    continue;
                }
                const std::vector<std::string>* flags = nullptr;
                const std::vector<std::string>  db_flags =
                    route.db ? cc.argv : std::vector<std::string>{};
                if (route.db && !db_flags.empty())
                {
                    flags = &db_flags;
                }
                const std::vector<ScanRule> rules =
                    detail::scan_unit_batch(
                        scan_base,
                        stripped_recorded,
                        scan_argv0.empty() ? std::string{info.driver}
                                           : scan_argv0,
                        engine.scan_deps,
                        {cg::util::norm_path(cc.file)},
                        false,
                        flags)
                        .rules;
                if (rules.size() == 1)
                {
                    classic_rules.emplace(
                        cg::util::norm_path(cc.file),
                        rules.front());
                }
            }
        }

        void SelfBuildScan::note_scan_plan(
            const SelfBuildOptions&            opt,
            const SelfBuildRoute&              route,
            const DriverInfo&                  info,
            const std::vector<CompileCommand>& classic,
            SelfBuildResult&                   out) const
        {
            // 诊断面（--dry-run 扩展）：逐 TU 打印扫描规则（provides/requires）
            // 与实际发往扫描器的 argv——计划面与执行面用同一份 argv 组装逻辑，
            // 打印即取证。
            if (opt.dry_run)
            {
                const std::string scan_argv0_now =
                    scan_argv0.empty() ? std::string{info.driver} : scan_argv0;
                for (const std::string& unit : scan_units)
                {
                    const auto  rit = rule_of_unit.find(unit);
                    std::string rule_text;
                    if (rit != rule_of_unit.end())
                    {
                        rule_text = " provides [";
                        for (const ScanProvide& p : rit->second.provides)
                        {
                            rule_text +=
                                p.name
                                + (p.is_interface ? std::string{"(interface)"}
                                                  : std::string{"(partition)"})
                                + " ";
                        }
                        if (rule_text.back() == ' ')
                        {
                            rule_text.pop_back();
                        }
                        rule_text += "] requires [";
                        for (const ScanRequire& rq : rit->second.requires_names)
                        {
                            rule_text += rq.name + " ";
                        }
                        if (rule_text.back() == ' ')
                        {
                            rule_text.pop_back();
                        }
                        rule_text += "]";
                    }
                    else
                    {
                        rule_text = " <no rule - degrades to tier-1>";
                    }
                    out.notes.push_back(
                        std::format(
                            "scan rule: {}{} | scan argv: {}",
                            unit,
                            rule_text,
                            detail::describe_scan_argv(
                                scan_argv0_now,
                                detail::unit_scan_flags_of(
                                    scan_base,
                                    stripped_recorded,
                                    unit),
                                true,
                                unit)));
                }
                for (const CompileCommand& cc : classic)
                {
                    const std::string norm = cg::util::norm_path(cc.file);
                    const auto        rit = classic_rules.find(norm);
                    if (rit == classic_rules.end())
                    {
                        continue;
                    }
                    std::string rule_text = " requires [";
                    for (const ScanRequire& rq : rit->second.requires_names)
                    {
                        rule_text += rq.name + " ";
                    }
                    if (rule_text.back() == ' ')
                    {
                        rule_text.pop_back();
                    }
                    rule_text += "]";
                    out.notes.push_back(
                        std::format(
                            "scan rule: {}{} | scan argv: {}",
                            norm,
                            rule_text,
                            detail::describe_scan_argv(
                                scan_argv0_now,
                                route.db ? cc.argv
                                         : detail::unit_scan_flags_of(
                                               scan_base,
                                               stripped_recorded,
                                               norm),
                                false,
                                norm)));
                }
            }
        }

    } // namespace detail
} // namespace cg::clang
