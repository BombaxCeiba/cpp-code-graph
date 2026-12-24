/**
 * @module cg.cli.msbuild.run
 *
 * @brief `ccg msbuild` 的运行段：总入口、翻译落盘、索引尾，
 *        以及逐配置的编排与注册表写回。
 *
 * @internal 除总入口外全部用到只在 Windows 分支定义的名字，包在条件编译里；
 *           总入口保持入口、配置清单解析、非 Windows 抛错的形状。
 */
export module cg.cli.msbuild.run;

import std;
import cg.util;
import cg.msbuild.pipeline.configs;
import cg.cli.parse.model;
import cg.cli.msbuild.setup;
#if defined(_WIN32)
import cg.clang.compile_db.model;
import cg.clang.compile_db.load;
import cg.clang.pch.model;
import cg.clang.pch.plan;
import cg.graph.build.model;
import cg.msbuild.translate;
import cg.msbuild.pipeline.registry;
import cg.msbuild.pipeline.wraplog;
import cg.msbuild.pipeline.extractargs;
import cg.msbuild.eval;
import cg.cli.runners.engine;
import cg.cli.runners.tail;
import cg.cli.layout;
import cg.cli.msbuild.channel;
#endif

export namespace cg::cli
{

    namespace detail
    {
        namespace fs = std::filesystem;
        namespace json = cg::util::json;

#if defined(_WIN32)
        // 翻译落盘、索引尾与逐配置编排用到只在 Windows 分支定义的名字。

        /** @brief 翻译结果：由调用清单适配出的编译数据库条目。 */
        class Translation
        {
        public:
            std::vector<cg::msbuild::CdbEntry> entries;

            /**
             * @brief 翻译调用清单并落盘：逐条适配与预编译头分类，写编译数据库
             *        与旁车。
             *
             * @internal 空条目是运行时错误（求值与记录两种措辞）。
             */
            Translation(
                const Invocation&                  inv,
                const std::string&                 stem,
                bool                               evaluate,
                const cg::msbuild::ConfigPlatform& cp,
                const ConfigPaths&                 paths,
                const ChannelOutput&               channel);

            /** @brief `--export-only` 的 JSON 或文本报告。 */
            void report_export_only(
                const Invocation&                  inv,
                const cg::msbuild::ConfigPlatform& cp,
                const std::string&                 stem,
                const std::string&                 mode_text,
                bool                               evaluate,
                bool                               record_run,
                const ConfigPaths&                 paths,
                const ChannelOutput&               channel,
                const LeakScan&                    leak_scan) const;
        };

        Translation::Translation(
            const Invocation&                  inv,
            const std::string&                 stem,
            bool                               evaluate,
            const cg::msbuild::ConfigPlatform& cp,
            const ConfigPaths&                 paths,
            const ChannelOutput&               channel)
        {
            std::vector<cg::msbuild::PchProducerRecord> pch_producers;
            std::vector<cg::msbuild::PchConsumerRecord> pch_consumers;
            std::vector<std::string>                    pch_not_using;
            for (const cg::msbuild::ClInvocation& ci : channel.invocations)
            {
                // 工具集版本不可解析时不追加兼容版本；verbose 下如实说明，
                // 绝不静默假装精确。兼容版本按 INCLUDE 的逐 TU 工具集优先，
                // 回退 real_cl，与 adapt_cl 的决议同源。
                if (inv.verbose)
                {
                    const std::string argv0 =
                        ci.argv_utf8.empty() ? std::string{} : ci.argv_utf8[0];
                    if (cg::msbuild::detail::invocation_compat_version(
                            ci,
                            argv0)
                            .empty())
                    {
                        std::println(
                            std::cerr,
                            "ccg msbuild: note: cannot derive MSVC toolset "
                            "version from INCLUDE or real_cl ({}) - no "
                            "-fms-compatibility-version for {}",
                            ci.real_cl,
                            ci.argv_utf8.empty() ? std::string{"<unknown TU>"}
                                                 : ci.argv_utf8.back());
                    }
                }
                const cg::msbuild::PchClassification cls =
                    cg::msbuild::classify_cl_pch(ci);
                std::vector<cg::msbuild::CdbEntry> adapted =
                    cg::msbuild::adapt_cl(ci);
                if (cls.is_producer && !cls.pch_key.empty()
                    && !cls.sources.empty())
                {
                    cg::msbuild::PchProducerRecord rec;
                    rec.pch_key = cls.pch_key;
                    rec.source = cg::msbuild::detail::to_abs(
                        cls.sources.front(),
                        ci.cwd);
                    rec.umbrella = cls.pch_header;
                    if (cls.pch_header.find_first_of("/\\")
                        != std::string::npos)
                    {
                        rec.umbrella_path =
                            cg::msbuild::detail::to_abs(cls.pch_header, ci.cwd);
                    }
                    rec.cwd = ci.cwd;
                    for (char& ch : rec.cwd)
                    {
                        if (ch == '\\')
                        {
                            ch = '/';
                        }
                    }
                    // 适配后的 argv 携带 /D /I 与 INCLUDE 环境投递的 -imsvc
                    // （producer 与 consumer 的 include
                    // 世界观一致）；再补回 适配器剥掉的 /Yc 与 /Fp 供重放。
                    rec.argv = cls.argv;
                    for (const cg::msbuild::CdbEntry& e : adapted)
                    {
                        if (e.file == rec.source)
                        {
                            rec.argv = e.arguments;
                            break;
                        }
                    }
                    if (!cls.pch_header.empty())
                    {
                        rec.argv.push_back("/Yc" + cls.pch_header);
                    }
                    else
                    {
                        rec.argv.push_back("/Yc");
                    }
                    rec.argv.push_back("/Fp" + cls.pch_key);
                    std::string canonical;
                    for (const std::string& a : rec.argv)
                    {
                        canonical += a + "\n";
                    }
                    canonical += rec.cwd;
                    rec.command_digest = cg::util::sha256_hex(
                        std::as_bytes(std::span{canonical}));
                    pch_producers.push_back(std::move(rec));
                }
                else if (cls.pch_use && !cls.pch_key.empty())
                {
                    for (const cg::msbuild::CdbEntry& e : adapted)
                    {
                        cg::msbuild::PchConsumerRecord rec;
                        rec.file = e.file;
                        rec.pch_key = cls.pch_key;
                        rec.pch_header = cls.pch_header;
                        std::string canonical = e.directory + "\n";
                        for (const std::string& a : e.arguments)
                        {
                            canonical += a + "\n";
                        }
                        rec.command_digest = cg::util::sha256_hex(
                            std::as_bytes(std::span{canonical}));
                        pch_consumers.push_back(std::move(rec));
                    }
                }
                else
                {
                    for (const cg::msbuild::CdbEntry& e : adapted)
                    {
                        pch_not_using.push_back(e.file);
                    }
                }
                entries.insert(
                    entries.end(),
                    std::make_move_iterator(adapted.begin()),
                    std::make_move_iterator(adapted.end()));
            }
            if (entries.empty())
            {
                if (evaluate)
                {
                    throw std::runtime_error(
                        std::format(
                            "ccg msbuild: no ClCompile items composed "
                            "for {} ({} member projects evaluated, {} "
                            "failed) - check that the solution declares "
                            "C++ projects building under this "
                            "configuration",
                            stem,
                            channel.eval_project_total,
                            channel.eval_project_failed));
                }
                // 报错自带 capture.db 完整路径：库完好、行在、零可用条目
                // 时的第一现场（缺库/坏行分支 read_wrap_log 已各自带路径，
                // 这里补齐最后一环——用户拿着路径即可直接开箱取证）。
                throw std::runtime_error(
                    std::format(
                        "ccg msbuild: no compiler invocations captured "
                        "for {} (capture db: {}; log: {}) - was the "
                        "project already up to date? (-t:Rebuild is used "
                        "by default; check --msbuild-args)",
                        stem,
                        channel.capture.db_path,
                        paths.log));
            }
            cg::msbuild::write_compile_commands(paths.cdb, entries);
            if (!pch_producers.empty() || !pch_consumers.empty())
            {
                cg::msbuild::write_pch_sidecar(
                    cg::util::norm_path(
                        (fs::path{paths.cdb}.parent_path() / "pch.json")
                            .lexically_normal()
                            .generic_string()),
                    paths.cdb,
                    cp.configuration,
                    cp.platform,
                    pch_producers,
                    pch_consumers,
                    pch_not_using);
            }
        }

        void Translation::report_export_only(
            const Invocation&                  inv,
            const cg::msbuild::ConfigPlatform& cp,
            const std::string&                 stem,
            const std::string&                 mode_text,
            bool                               evaluate,
            bool                               record_run,
            const ConfigPaths&                 paths,
            const ChannelOutput&               channel,
            const LeakScan&                    leak_scan) const
        {
            if (inv.json)
            {
                json::Object out;
                out.set("config", cp.configuration);
                out.set("platform", cp.platform);
                out.set("mode", mode_text);
                out.set("compile_commands", paths.cdb);
                out.set("tus", static_cast<std::int64_t>(entries.size()));
                if (evaluate)
                {
                    // 部分失败的如实计数（成功工程产物照常组装）。
                    out.set(
                        "failed_projects",
                        static_cast<std::int64_t>(channel.eval_project_failed));
                }
                if (record_run)
                {
                    out.set("sandbox_root", paths.sandbox_root);
                    json::Array leaks;
                    for (const std::string& l : leak_scan.sandbox_leaks)
                    {
                        leaks.add(l);
                    }
                    out.set("sandbox_leaks", std::move(leaks));
                    json::Array products;
                    for (const std::string& g : leak_scan.generator_products)
                    {
                        products.add(g);
                    }
                    out.set("generator_products", std::move(products));
                }
                std::println("{}", json::stringify(std::move(out)));
            }
            else
            {
                std::println(
                    "{} compile commands ({} TUs, {}) -> {}",
                    stem,
                    entries.size(),
                    mode_text,
                    paths.cdb);
                if (evaluate && channel.eval_project_failed > 0)
                {
                    std::println(
                        std::cerr,
                        "ccg msbuild: {} projects failed to "
                        "evaluate (see eval project failure lines "
                        "above); the remaining projects' commands "
                        "were composed",
                        channel.eval_project_failed);
                }
                if (record_run && !leak_scan.sandbox_leaks.empty())
                {
                    std::println(
                        std::cerr,
                        "ccg msbuild: sandbox leaks: {} (see "
                        "sandbox-leak warnings above)",
                        leak_scan.sandbox_leaks.size());
                }
            }
        }

        /**
         * @brief 一次 `ccg msbuild` 运行的循环层：运行级输入、注册表与
         *        通道旗标，逐配置编排，收尾的默认配置修正与注册表保存。
         */
        class MsbuildRun
        {
        public:
            Invocation                               inv;
            std::string                              input;
            std::string                              root;
            std::string                              registry_path;
            std::string                              layout_root;
            std::vector<cg::msbuild::ConfigPlatform> configs;
            cg::msbuild::Registry                    registry;
            bool                                     full_build = false;
            bool                                     record_run = false;
            bool                                     evaluate = false;
            cg::msbuild::ExtractMode mode = cg::msbuild::ExtractMode::Record;
            std::string              mode_text;
            bool                     any_aborted = false;

            /** @brief 绑定运行级输入，装载注册表，定布局根与通道旗标。 */
            MsbuildRun(
                const Invocation&  inv_in,
                const std::string& input_in,
                const std::string& root_in,
                const std::string& registry_path_in,
                const std::vector<cg::msbuild::ConfigPlatform>& configs_in);

            /**
             * @brief 逐配置走一遍，收尾修正默认配置并保存注册表。
             *
             * @return 有配置中止时为 1，否则为 0。
             */
            [[nodiscard]]
            auto run() -> int;

            /**
             * @brief 一个配置的整轮：捕获锁、各阶段类按次序构造与调用、注册表
             *        条目落槽。
             *
             * @return 本配置是否中止（中止时编译数据库不写、库不动、注册表
             *         不更新）。
             */
            [[nodiscard]]
            auto run_msbuild_config(const cg::msbuild::ConfigPlatform& cp)
                -> bool;

            /**
             * @brief 索引尾：装载编译数据库、旗标注入、模块路由、预编译头规划、
             *        索引。
             */
            [[nodiscard]]
            auto index_config(
                const std::string& stem,
                const ConfigPaths& paths,
                const Toolchain&   toolchain,
                const LeakScan&    leak_scan) -> cg::graph::IndexSummary;

            /** @brief 注册表条目替换或追加，求值通道的快照写回。 */
            void commit_config(
                const std::string&         stem,
                const ChannelOutput&       channel,
                cg::msbuild::RegistryEntry e);
        };

        MsbuildRun::MsbuildRun(
            const Invocation&                               inv_in,
            const std::string&                              input_in,
            const std::string&                              root_in,
            const std::string&                              registry_path_in,
            const std::vector<cg::msbuild::ConfigPlatform>& configs_in)
            : inv(inv_in), input(input_in), root(root_in),
              registry_path(registry_path_in), configs(configs_in)
        {
            if (const std::optional<std::string> text =
                    cg::msbuild::detail::read_text_file(input);
                text && text->find("CLToolExe") != std::string::npos)
            {
                std::println(
                    std::cerr,
                    "ccg msbuild: note: {} sets CLToolExe/CLToolPath; this "
                    "run's /p: overrides win for the invocation only",
                    input);
            }

            if (const auto existing = cg::msbuild::load_registry(registry_path))
            {
                registry = *existing;
            }

            // 布局并轨（裁量 b）：`<Config>`-`<Platform>` 成为配置目录名，db 与
            // compile_commands.json 入其内；注册表仍住 `<root>`/.ccg/
            // 根（跨配置 发现入口）；捕获日志是运行期工作区，留 .ccg/msbuild/
            // 下。
            layout_root = inv.db_explicit
                              ? layout::absolute_norm_dir(inv.output_dir)
                              : cg::util::norm_path((fs::path{root} / ".ccg")
                                                        .lexically_normal()
                                                        .generic_string());

            // 通道三态分派（解析层已保证 --record 与 --full-build 互斥）：
            // 默认（无旗标）= 求值通道；--record 显式记录管线（对照真值
            // 臂，测试/验证设施）；--full-build 真编（金标准对账逃生口）。
            full_build = inv.msbuild_full_build;
            record_run = inv.msbuild_record;
            evaluate = !full_build && !record_run;
            // ExtractMode 只对构建通道有意义（求值分支不构造 ExtractParams）。
            mode = full_build ? cg::msbuild::ExtractMode::FullBuild
                              : cg::msbuild::ExtractMode::Record;
            mode_text = full_build ? "full-build"
                                   : (record_run ? "record" : "evaluate");
        }

        auto MsbuildRun::run() -> int
        {
            for (const cg::msbuild::ConfigPlatform& cp : configs)
            {
                if (run_msbuild_config(cp))
                {
                    any_aborted = true;
                }
            }

            if (registry.default_config.empty()
                || std::ranges::find(
                       registry.entries,
                       registry.default_config,
                       &cg::msbuild::RegistryEntry::name)
                       == registry.entries.end())
            {
                registry.default_config =
                    cg::msbuild::config_stem(configs.front());
            }
            cg::msbuild::save_registry(registry_path, registry);
            return any_aborted ? 1 : 0;
        }

        auto MsbuildRun::run_msbuild_config(
            const cg::msbuild::ConfigPlatform& cp) -> bool
        {
            const std::string stem = cg::msbuild::config_stem(cp);

            // capture_claim：同配置采集的长窗口互斥（MSBuild
            // 管线规格）。记录 模式一跑就是"清沙箱 + 逐 TU
            // 桩"的整轮，两个并发采集会互删日志 与互覆写 cdb；锁文件（pid +
            // 时间戳，CREATE_NEW 原子创建）与 update_claim
            // 同构——过期可偷、持有进程死亡即回收（自愈）。联
            // 动触发方在派生前只读探测同一把锁（util 的
            // file_lock_held_by_live_process），本处才是唯一获取点。锁住
            // `<root>`/.ccg/msbuild/ 下（捕获日志同级的运行期工作区）。生命
            // 周期=本配置整轮：翻译/索引/注册表全部完成后随析构释放；中途
            // 提前返回（中止）或 throw（真失败）同样释放，垂死残留按
            // 普通方式回收。
            std::error_code lock_dir_ec;
            fs::create_directories(
                fs::path{root + "/.ccg/msbuild"},
                lock_dir_ec);
            const std::string capture_lock_path =
                root + "/.ccg/msbuild/capture-" + stem + ".lock";
            const cg::util::platform::FileLock capture_lock =
                cg::util::platform::try_acquire_file_lock(
                    fs::path{capture_lock_path},
                    std::format(
                        "ccg-msbuild:pid:{}",
                        cg::util::platform::current_pid()),
                    900'000);
            if (!capture_lock.held())
            {
                throw std::runtime_error(
                    std::format(
                        "ccg msbuild: another capture is running for {} "
                        "(lock {} is "
                        "held by a live process) - retry when it finishes",
                        stem,
                        capture_lock_path));
            }

            // 基准快照必须先于工具链发现：逐工程属性询问要数秒，快照若在其后
            // 就有一段启动窗口盲区。
            const ConfigPaths
                      paths(inv, root, layout_root, stem, evaluate, record_run);
            LeakScan  leaks(root, layout_root, record_run);
            Toolchain toolchain(inv, input, registry, cp, stem);
            toolchain.note_verbose(
                inv,
                stem,
                mode_text,
                evaluate,
                record_run,
                registry_path,
                paths);
            std::error_code mkdir_ec;
            fs::create_directories(fs::path{paths.cdb_dir}, mkdir_ec);
            fs::create_directories(fs::path{paths.config_dir}, mkdir_ec);

            // —— 通道中段分派——求值分支产出组装的 ClInvocation；构建
            // 通道（record/full-build）的沙箱准备、包装提取、失败归类、
            // wrap 日志读取收进 !evaluate 守卫，泄漏扫描本就只在记录
            // 通道有意义。两分支产出统一的 invocations 进共享翻译段。

            ChannelOutput channel;
            bool          aborted = false;
            if (evaluate)
            {
                aborted = channel.run_evaluate(inv, input, stem, cp, toolchain);
            }
            else
            {
                aborted = channel.run_build(
                    inv,
                    input,
                    stem,
                    cp,
                    paths,
                    toolchain,
                    mode,
                    full_build,
                    record_run);
            }
            if (aborted)
            {
                return true;
            }

            leaks.scan(root, layout_root, input, record_run, paths, channel);

            const Translation
                translation(inv, stem, evaluate, cp, paths, channel);

            cg::msbuild::RegistryEntry e = make_registry_entry(
                root,
                input,
                cp,
                stem,
                mode_text,
                paths,
                toolchain);

            if (inv.msbuild_export_only)
            {
                e.tus = static_cast<int>(translation.entries.size());
                e.failed = 0;
                translation.report_export_only(
                    inv,
                    cp,
                    stem,
                    mode_text,
                    evaluate,
                    record_run,
                    paths,
                    channel,
                    leaks);
            }
            else
            {
                const cg::graph::IndexSummary sum =
                    index_config(stem, paths, toolchain, leaks);
                e.tus = static_cast<int>(sum.tus);
                e.failed = static_cast<int>(sum.failed);
            }

            commit_config(stem, channel, std::move(e));
            return false;
        }

        auto MsbuildRun::index_config(
            const std::string& stem,
            const ConfigPaths& paths,
            const Toolchain&   toolchain,
            const LeakScan&    leak_scan) -> cg::graph::IndexSummary
        {
            Invocation run_inv = inv;
            run_inv.db_path = paths.db;
            run_inv.layout_root = layout_root;
            run_inv.config_name = stem;
            run_inv.compile_db = paths.cdb;
            std::vector<std::string>               index_roots{root};
            std::vector<cg::clang::CompileCommand> commands =
                cg::clang::load(paths.cdb, index_roots);
            // 重放层旗标注入（--clang-compile-flags / 配置键）：cdb
            // 文件 本身不动，注入只活在本次索引运行；先于模块路由与 PCH
            // 规划。
            apply_clang_compile_flags(run_inv, commands);
            // 工具集提示（cl 模式库模块自构建）：逐 TU 的 INCLUDE
            // 已物化为 -imsvc，按多数派工具集目录推导——钉 14.44 的工程
            // 不再拿到 find_cl 单值的 14.51 提示；解析不出时回退主 cl
            // 路径向上四级（既有行为）。
            const std::string toolset_hint =
                toolchain.vote_toolset_hint(commands);
            EnginePrepared ms_engine;
            route_cl_module_tus(
                run_inv,
                index_roots,
                commands,
                ms_engine,
                toolset_hint);
            cg::clang::PchPlanResult pch_plan;
            const auto pch_data = [](const cg::clang::CompileCommand& c)
            { return c.pch_involved || c.pch_create || c.pch_use; };
            const std::string sidecar = cg::util::norm_path(
                (fs::path{paths.cdb}.parent_path() / "pch.json")
                    .lexically_normal()
                    .generic_string());
            if (std::ranges::any_of(commands, pch_data)
                || fs::is_regular_file(fs::path{sidecar}))
            {
                if (!ms_engine.valid)
                {
                    ms_engine = prepare_index_engine(
                        run_inv,
                        read_db_engine_pin(run_inv));
                }
                cg::clang::PchOptions pch_opt;
                pch_opt.ccg_config_dir =
                    layout::config_dir_of_db(run_inv.db_path);
                pch_opt.compile_db_path = paths.cdb;
                pch_opt.sidecar_path = sidecar;
                // --full 只影响索引全量；影子缓存仅由显式 --force
                // 重建。
                pch_opt.force = run_inv.force;
                pch_opt.dry_run = run_inv.dry_run;
                const std::vector<cg::clang::CompileCommand> coverage =
                    commands;
                pch_plan =
                    cg::clang::plan_pch(std::move(commands), coverage, pch_opt);
                commands = std::move(pch_plan.commands);
                pch_plan.commands.clear();
                for (const std::string& note : pch_plan.notes)
                {
                    std::println(std::cerr, "ccg: note: {}", note);
                }
            }
            const cg::graph::IndexSummary sum = run_index_tail(
                run_inv,
                std::move(index_roots),
                paths.cdb,
                commands,
                std::move(ms_engine),
                &pch_plan);
            if (record_run && !leak_scan.sandbox_leaks.empty())
            {
                std::println(
                    std::cerr,
                    "ccg msbuild: sandbox leaks: {} (see "
                    "sandbox-leak warnings above)",
                    leak_scan.sandbox_leaks.size());
            }
            return sum;
        }

        void MsbuildRun::commit_config(
            const std::string&         stem,
            const ChannelOutput&       channel,
            cg::msbuild::RegistryEntry e)
        {
            const auto slot = std::ranges::find(
                registry.entries,
                stem,
                &cg::msbuild::RegistryEntry::name);
            if (slot != registry.entries.end())
            {
                *slot = std::move(e);
            }
            else
            {
                registry.entries.push_back(std::move(e));
            }

            // 求值通道的快照写回（哈希门写侧）：本配置整轮成功（cdb、
            // 索引尾、注册表条目）后落盘。路径与捕获锁同区
            // （<root>/.ccg/msbuild/<stem>/，构建早前已建目录）；写
            // 失败按运行时错误抛出——快照缺席只让下一次联动多重采一
            // 轮，但吞错会让"哈希门永不生效"无声化。
            if (evaluate && channel.pending_snapshot.has_value())
            {
                cg::msbuild::eval::save_refresh_snapshot(
                    cg::msbuild::eval::refresh_snapshot_path(root, stem),
                    *channel.pending_snapshot);
            }
        }

#endif // defined(_WIN32)

        /**
         * @brief `ccg msbuild` 运行器：逐配置走完整个提取管线。
         *
         * 管线（MSBuild 管线规格）：发现 MSBuild 与逐工程 cl，随后按通道
         * 三态分派——默认（无旗标）= 求值通道（evaluate）：对解决方案做
         * 工程求值（进程内装载 VS 自带 Microsoft.Build 引擎、枚举
         * ClCompile 条目与最终 metadata），argv 由 ccg 侧组装器合成，不跑
         * 构建、不桩化工具、无沙箱；--record 显式走记录管线（wrap 捕获的
         * 对照真值臂——测试/验证基础设施：跑包装的 -t:Rebuild、编译类工具
         * 全部桩化、生成器真跑、沙箱重定向 + 泄漏扫描）；--full-build 恢复
         * 真编（金标准对账逃生口）。三态共享骨架：输入/配置解析、
         * capture_claim 锁、工具链发现、翻译（adapt_cl/PCH 分类）、cdb 与
         * 旁车落盘、索引尾、注册表写回；中段（沙箱准备、run_extract、
         * 失败归类、wrap 日志读取、泄漏扫描）只属于构建通道，把日志翻译成
         * compile_commands.json、经共享索引尾部索引、把运行记入注册表。
         *
         * 求值失败语义（诚实失败，绝不静默换通道）：发现链不可推导（VS 根/
         * VCTargetsPath 推导失败）与通道级失败（垫片/CLR 不可用、错误码、
         * 看门狗超时、坏事件行）以及全工程失败都按失败保旧处理；部分工程
         * 失败继续（成功工程产物进组装、失败工程逐条 stderr 披露 + JSON
         * failed_projects 如实计数）；缺 import 的降级求值继续并披露 note
         * 行；冷检出的缺失源文件只做存在性披露、不拦截（索引侧 per-TU
         * 失败才是权威判定）。
         *
         * @internal
         * 默认级：显式选项 > 注册表默认 > Debug/x64（MSBuild 管线规格）；注册表
         * 损坏时即使只要默认值也高声抛出。未知条目名：词干在最后一个 '-'
         * 处拆分（平台名绝不含 '-'）。跨平台指令：提取管线按设计仅限
         * Windows（注册表/列表保持平台中立；此乃对一切会驱动 MSBuild 的路径
         * 的文档化不支持错误）。项目文件自设 CLToolExe/CLToolPath 时输给本次
         * 调用的 /p: 全局量——按 MSBuild 管线规格 警告。逐运行捕获日志用一次性
         * 记号名：MSBuild 的 tracker 把日志记进项目写 tlog，固定名会被后续
         * 项目的 Clean 在构建中途删掉（cg.msbuild.pipeline 细节）。全新捕获：
         * 早先运行的陈旧日志绝不混进本次（空捕获检查只假设本次运行）；
         * 缓存目录首次运行可能尚不存在——那时修剪为空操作。诚实契约
         * （MSBuild 管线规格）按失败类分两半：exec 类（MSB3073/VCEnd——记录模
         * 式桩零写盘的预期产物）与 --full-build 的一切失败（wrapper 转发前已
         * 记录完整调用面，捕获可信）仍翻译已捕获的内容；记录模式的非 exec 类
         * 失败（评估/编排层坏：坏 XML、缺 import、MSBuild 崩溃）放弃本次语料
         * 刷新——cdb 不写、库不动、注册表不更新、退出码 1（失败保旧，绝无半
         * 库，联动触发方据此保留队列行）。非零退出被呈现、绝不吞掉。工具链发
         * 现优先复用注册表缓存（无显式覆盖/调参且路径仍在盘上时），失效即整
         * 轮重新发现。--export-only 在 cdb 后即停：它可
         * 直接供 clangd/cl-tidy 使用。cl 模式库的模块单元走自构建——
         * 与 `ccg index` 对 cl 模式 cdb 共享；工具集提示携带构建自身的工具集
         * 解析（VCToolsVersion 钉在记录的 argv 里不可见）。替换或追加使同根
         * 其他配置的条目保住、本配置绝不重复。
         *
         * 逐配置的编排在 MsbuildRun::run_msbuild_config：工作区路径、
         * 工具链、通道产物、泄漏扫描、翻译结果各是一个拥有数据的类，
         * 各段是它们的成员函数，按上面写的次序调用。
         */
        auto run_msbuild(const Invocation& inv) -> int
        {
            const std::string operand = inv.positional.empty()
                                            ? std::string{"."}
                                            : inv.positional.front();
            const auto [input, root] =
                resolve_msbuild_input(operand, inv.msbuild_list);
            const std::string registry_path = root + "/.ccg/msbuild.json";

            if (inv.msbuild_list)
            {
                return run_msbuild_list(inv, root, registry_path);
            }

            const std::vector<cg::msbuild::ConfigPlatform> configs =
                resolve_msbuild_configs(inv, input, registry_path);

#if !defined(_WIN32)
            static_cast<void>(input);
            static_cast<void>(configs);
            throw std::runtime_error(
                "ccg msbuild: not supported on this platform - the MSBuild "
                "integration is Windows-only ('ccg msbuild --list' "
                "still works)");
#else

            MsbuildRun run(inv, input, root, registry_path, configs);
            return run.run();
#endif // defined(_WIN32)
        }

    } // namespace detail

} // namespace cg::cli
