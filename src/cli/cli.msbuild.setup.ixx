/**
 * @module cg.cli.msbuild.setup
 *
 * @brief `ccg msbuild` 的准备段：输入与列表、配置清单的解析，
 *        逐配置的工作区路径与工具链发现。
 *
 * @internal 逐配置工作区与工具链发现仅在 Windows 编译。
 *           列表、输入解析、成员查找与配置清单保持平台中立。
 */
export module cg.cli.msbuild.setup;

import std;
import cg.util;
import cg.msbuild.pipeline.configs;
import cg.msbuild.pipeline.registry;
import cg.msbuild.pipeline.hostfind;
import cg.cli.parse.model;
import cg.cli.parse.usage;
#if defined(_WIN32)
import cg.util.cstd;
import cg.clang.compile_db.model;
import cg.msbuild.pipeline.extract;
import cg.cli.layout;
#endif

export namespace cg::cli
{

    namespace detail
    {
        namespace fs = std::filesystem;
        namespace json = cg::util::json;

        /**
         * @brief `ccg msbuild --list`：列出注册表里逐配置的提取记录。
         *
         * 无注册表是运行时错误（先跑 'ccg msbuild `<project>`'）。与 `index`
         * 一致：允许存在失败 TU 时退出 0；运行时失败抛出（-> 退出 1）——
         * 吞掉退出码会让失败看似成功。
         */
        auto run_msbuild_list(
            const Invocation&  inv,
            const std::string& root,
            const std::string& registry_path) -> int
        {
            const auto registry = cg::msbuild::load_registry(registry_path);
            if (!registry)
            {
                throw std::runtime_error(
                    std::format(
                        "ccg msbuild: no registry at {} (run 'ccg msbuild "
                        "<project>' first; --list reads what a run wrote)",
                        registry_path));
            }
            if (inv.json)
            {
                json::Object out;
                out.set("root", root);
                out.set("default", registry->default_config);
                json::Array configs;
                for (const cg::msbuild::RegistryEntry& e : registry->entries)
                {
                    json::Object c;
                    cg::msbuild::registry_entry_to_json(e, c);
                    configs.add(std::move(c));
                }
                out.set("configs", std::move(configs));
                std::println("{}", json::stringify(std::move(out)));
                return 0;
            }
            std::println(
                "msbuild configurations under {} (default {})",
                root,
                registry->default_config.empty() ? std::string{"<none>"}
                                                 : registry->default_config);
            for (const cg::msbuild::RegistryEntry& e : registry->entries)
            {
                // mode 列：evaluate（默认求值）/record（对照真值臂）/
                // full-build；早于 mode 字段的旧条目显示 "?"。
                std::println(
                    "  {:<24} {:<10} tus {:<4} failed {:<3} "
                    "db {}  extracted {}",
                    e.name,
                    e.mode.empty() ? std::string{"?"} : e.mode,
                    e.tus,
                    e.failed,
                    e.db,
                    e.extracted_at.empty() ? std::string{"?"} : e.extracted_at);
            }
            return 0;
        }

        /** @brief 按工程名在解决方案成员清单里查找成员，找不到返回空指针。 */
        [[nodiscard]]
        auto find_sln_member(
            const std::vector<cg::msbuild::SlnProject>& members,
            const std::string& name) -> const cg::msbuild::SlnProject*
        {
            const auto member = std::ranges::find(
                members,
                name,
                &cg::msbuild::SlnProject::name);
            return member == members.end() ? nullptr : &*member;
        }

        /** @brief 路径的扩展名（转小写后）是否等于给定的扩展名。 */
        [[nodiscard]]
        auto has_extension(const fs::path& p, std::string_view ext) -> bool
        {
            return cg::util::ascii_lower(p.extension().string()) == ext;
        }
        /**
         * @brief 把 `ccg msbuild` 操作数解析为（输入, 项目根）。
         *
         * 提取只接受 .sln 文件：.vcxproj（单工程）与目录输入显式拒绝——
         * 可行动报错请用户传解决方案文件（暂不支持单工程输入）。--list 是
         * 纯注册表读：操作数只定位注册表根（目录即根；文件取其目录），缺省
         * 为 cwd。路径缺失是运行时错误；拒绝类是用法错误（退出 2）。
         */
        [[nodiscard]]
        auto resolve_msbuild_input(const std::string& operand, bool list_mode)
            -> std::pair<std::string, std::string>
        {
            std::error_code ec;
            const fs::path  abs = fs::absolute(fs::path{operand}, ec);
            if (ec || !fs::exists(abs, ec))
            {
                throw std::runtime_error("project path not found: " + operand);
            }
            std::error_code sec;
            if (list_mode)
            {
                const fs::path anchor =
                    fs::is_directory(abs, sec) ? abs : abs.parent_path();
                const std::string root = cg::util::norm_path(
                    anchor.lexically_normal().generic_string());
                return {std::string{}, root};
            }
            if (fs::is_directory(abs, sec))
            {
                throw UsageError{
                    std::format(
                        "directory input is not supported - "
                        "pass the solution file (.sln): {}",
                        operand),
                    usage_for(Invocation::Cmd::Msbuild)};
            }
            if (has_extension(abs, ".vcxproj"))
            {
                throw UsageError{
                    std::format(
                        "single-project input is not supported "
                        "- pass the solution file (.sln): {}",
                        operand),
                    usage_for(Invocation::Cmd::Msbuild)};
            }
            if (!fs::is_regular_file(abs, sec) || !has_extension(abs, ".sln"))
            {
                throw UsageError{
                    std::format(
                        "msbuild input must be a .sln file: {}",
                        operand),
                    usage_for(Invocation::Cmd::Msbuild)};
            }
            const std::string input =
                cg::util::norm_path(abs.lexically_normal().generic_string());
            const std::string root = cg::util::norm_path(
                abs.parent_path().lexically_normal().generic_string());
            return {input, root};
        }

        /**
         * @brief 把配置与平台选项解析成逐配置清单。
         *
         * `--all` 枚举解决方案声明的全部配置；否则显式选项 > 注册表默认 >
         * Debug/x64。注册表损坏时即使只要默认值也高声抛出。
         */
        auto resolve_msbuild_configs(
            const Invocation&  inv,
            const std::string& input,
            const std::string& registry_path)
            -> std::vector<cg::msbuild::ConfigPlatform>
        {
            std::vector<cg::msbuild::ConfigPlatform> configs;
            if (inv.msbuild_all)
            {
                configs = cg::msbuild::enumerate_configs(input);
                if (configs.empty())
                {
                    throw std::runtime_error(
                        "ccg msbuild: no Configuration|Platform "
                        "declarations found "
                        "in "
                        + input);
                }
            }
            else
            {
                std::string config = inv.msbuild_config;
                std::string platform = inv.msbuild_platform;
                if (config.empty() || platform.empty())
                {
                    if (const auto registry =
                            cg::msbuild::load_registry(registry_path))
                    {
                        const std::string& want = registry->default_config;
                        if (!want.empty())
                        {
                            const auto entry = std::ranges::find_if(
                                registry->entries,
                                [&](const cg::msbuild::RegistryEntry& e)
                                { return e.name == want; });
                            if (entry != registry->entries.end())
                            {
                                if (config.empty())
                                {
                                    config = entry->configuration;
                                }
                                if (platform.empty())
                                {
                                    platform = entry->platform;
                                }
                            }
                            else
                            {
                                if (const std::size_t dash = want.rfind('-');
                                    dash != std::string::npos && dash > 0
                                    && dash + 1 < want.size())
                                {
                                    if (config.empty())
                                    {
                                        config = want.substr(0, dash);
                                    }
                                    if (platform.empty())
                                    {
                                        platform = want.substr(dash + 1);
                                    }
                                }
                            }
                        }
                    }
                }
                if (config.empty())
                {
                    config = "Debug";
                }
                if (platform.empty())
                {
                    platform = "x64";
                }
                configs.push_back(
                    cg::msbuild::ConfigPlatform{
                        .configuration = std::move(config),
                        .platform = std::move(platform)});
            }
            return configs;
        }

#if defined(_WIN32)
        // 逐配置的工作区路径与工具链发现用到只在 Windows 分支定义的名字。

        /**
         * @brief 逐配置的工作区路径：捕获日志目录、配置目录、编译数据库与图库
         *        路径，以及记录模式专用的捕获日志、沙箱与桩目录。
         */
        class ConfigPaths
        {
        public:
            std::string cdb_dir;
            std::string config_dir;
            std::string cdb;
            std::string db;
            std::string log;
            std::string sandbox_root;
            std::string int_dir;
            std::string out_dir;
            std::string stub_tool_dir;

            /** @brief 由运行级输入定出本配置的各路径。 */
            ConfigPaths(
                const Invocation&  inv,
                const std::string& root,
                const std::string& layout_root,
                const std::string& stem,
                bool               evaluate,
                bool               record_run);
        };

        ConfigPaths::ConfigPaths(
            const Invocation&  inv,
            const std::string& root,
            const std::string& layout_root,
            const std::string& stem,
            bool               evaluate,
            bool               record_run)
        {
            cdb_dir = root;
            cdb_dir += "/.ccg/msbuild/";
            cdb_dir += stem;
            config_dir = layout::config_dir_under(layout_root, stem);
            cdb = !inv.compile_db.empty()
                      ? inv.compile_db
                      : cg::util::norm_path(
                            (fs::path{config_dir} / "compile_commands.json")
                                .lexically_normal()
                                .generic_string());
            db = layout::db_under(config_dir);
            // 记录模式的捕获日志与沙箱/桩目录（求值通道全部不出现——
            // 不跑构建、不桩化工具，正是快的来源）：沙箱住配置目录
            // （.ccg 布局内、泄漏扫描的排除面），桩工具住捕获日志同级
            // 的瞬态区。
            log = evaluate ? std::string{}
                           : cg::msbuild::detail::new_capture_log_path(cdb_dir);
            sandbox_root = record_run
                               ? cg::util::norm_path(
                                     (fs::path{config_dir} / "msbuild-sandbox")
                                         .lexically_normal()
                                         .generic_string())
                               : std::string{};
            int_dir = record_run ? sandbox_root + "/int/" : std::string{};
            out_dir = record_run ? sandbox_root + "/out/" : std::string{};
            stub_tool_dir =
                record_run ? cdb_dir + "/stub-tools" : std::string{};
        }

        /**
         * @brief 工具链发现的结果：MSBuild 路径、逐工程 cl 映射、主 cl
         *        与前缀映射表。
         */
        class Toolchain
        {
        public:
            std::string                         msbuild_exe;
            std::vector<cg::msbuild::ProjectCl> project_cls;
            bool                                discovery_cached = false;
            std::string                         primary_cl;
            std::string                         cl_map;

            /**
             * @brief 发现或复用本配置的工具链。
             *
             * 优先复用注册表缓存（无显式覆盖、无调参且路径仍在盘上时），任何
             * 一环失效即整轮重新发现；找不到 MSBuild 或 cl 时抛出。
             */
            Toolchain(
                const Invocation&                  inv,
                const std::string&                 input,
                const cg::msbuild::Registry&       registry,
                const cg::msbuild::ConfigPlatform& cp,
                const std::string&                 stem);

            /**
             * @brief `--verbose` 下打印本配置的通道、库、工具链与沙箱路径。
             *
             * @internal 详注打印拆成多次少参调用：clang 23 的 std::format
             *           实例化在 7 参 std::println 上确定性 ICE（微软编译器
             *           移植早期发现；拆分零代价，保留）。
             */
            void note_verbose(
                const Invocation&  inv,
                const std::string& stem,
                const std::string& mode_text,
                bool               evaluate,
                bool               record_run,
                const std::string& registry_path,
                const ConfigPaths& paths) const;

            /**
             * @brief 工具集提示（cl 模式库模块自构建用）：按多数派工具集目录
             *        推导，解析不出时回退主 cl 路径向上四级。
             */
            [[nodiscard]]
            auto vote_toolset_hint(
                const std::vector<cg::clang::CompileCommand>& commands) const
                -> std::string;
        };

        Toolchain::Toolchain(
            const Invocation&                  inv,
            const std::string&                 input,
            const cg::msbuild::Registry&       registry,
            const cg::msbuild::ConfigPlatform& cp,
            const std::string&                 stem)
        {
            // 工具链发现缓存（项目文件事件联动）：注册表已存上次解析的
            // msbuild/cl
            // 绝对路径；路径仍在盘上、且本轮没有显式覆盖（--msbuild/--cl）
            // 与 MSBuild 调参（--msbuild-args 可能改写 VCToolsInstallDir 的
            // 求值结果）时直接复用，省掉 vswhere 与逐工程 -getProperty 的
            // 数秒。任何一环失效（路径消失、sln 成员对不上、注册表无该配
            // 置）即整轮重新发现，绝不半缓存。
            const cg::msbuild::RegistryEntry* prior = nullptr;
            {
                const auto prior_slot = std::ranges::find(
                    registry.entries,
                    stem,
                    &cg::msbuild::RegistryEntry::name);
                if (prior_slot != registry.entries.end())
                {
                    prior = &*prior_slot;
                }
            }
            if (prior != nullptr && inv.msbuild_path.empty()
                && inv.cl_path.empty() && inv.msbuild_args.empty())
            {
                std::error_code cache_ec;
                const bool      msbuild_cached =
                    !prior->msbuild.empty()
                    && fs::is_regular_file(fs::path{prior->msbuild}, cache_ec);
                bool cls_cached =
                    msbuild_cached && !prior->cl.empty()
                    && fs::is_regular_file(fs::path{prior->cl}, cache_ec);
                std::vector<cg::msbuild::ProjectCl> rebuilt;
                if (cls_cached)
                {
                    // 成员事实是纯文本 sln 解析（无进程代价）：注册表只存
                    // 工程名与 cl，cl 映射的前缀键（dir）与披露字段
                    // （active_cfg/in_build）需从 sln 现场推导。
                    const std::vector<cg::msbuild::SlnProject> members =
                        cg::msbuild::enumerate_sln_projects(
                            input,
                            std::format(
                                "{}|{}",
                                cp.configuration,
                                cp.platform));
                    if (!prior->cl_projects.empty())
                    {
                        for (const cg::msbuild::ProjectClEntry& pc :
                             prior->cl_projects)
                        {
                            if (pc.cl.empty())
                            {
                                continue;
                            }
                            const cg::msbuild::SlnProject* member =
                                find_sln_member(members, pc.project);
                            if (member == nullptr
                                || !fs::is_regular_file(
                                    fs::path{pc.cl},
                                    cache_ec))
                            {
                                cls_cached = false;
                                break;
                            }
                            cg::msbuild::ProjectCl e;
                            e.project = pc.project;
                            e.dir = cg::util::norm_path(
                                fs::path{member->path}
                                    .parent_path()
                                    .lexically_normal()
                                    .generic_string());
                            e.cl = pc.cl;
                            e.resolution = pc.resolution;
                            e.active_cfg = member->active_cfg;
                            e.in_build = member->build;
                            rebuilt.push_back(std::move(e));
                        }
                    }
                    else
                    {
                        // 旧注册条目（逐工程记录之前的版本）：只有主 cl，
                        // 前缀键退化为解决方案目录（wrap 未命中时回退全局
                        // real_cl，语义等价）。
                        cg::msbuild::ProjectCl e;
                        e.project = fs::path{input}.stem().generic_string();
                        e.dir = cg::util::norm_path(
                            fs::path{input}
                                .parent_path()
                                .lexically_normal()
                                .generic_string());
                        e.cl = prior->cl;
                        e.resolution = prior->cl_resolution;
                        rebuilt.push_back(std::move(e));
                    }
                }
                if (cls_cached && !rebuilt.empty())
                {
                    msbuild_exe = prior->msbuild;
                    project_cls = std::move(rebuilt);
                    discovery_cached = true;
                }
            }
            if (!discovery_cached)
            {
                msbuild_exe = cg::msbuild::find_msbuild(inv.msbuild_path);
                // 逐工程解析 cl（带配置的属性查询；.sln 按成员各归各——混合
                // 工具集的版本感知主修）。
                project_cls = cg::msbuild::resolve_project_cls(
                    msbuild_exe,
                    input,
                    cp.configuration,
                    cp.platform,
                    inv.cl_path,
                    inv.msbuild_args);
            }
            if (msbuild_exe.empty())
            {
                throw std::runtime_error(
                    "MSBuild not found (Visual Studio + C++ workload required; "
                    "pass --msbuild PATH or set CCG_MSBUILD_EXE)");
            }
            for (const cg::msbuild::ProjectCl& pc : project_cls)
            {
                if (!pc.cl.empty())
                {
                    primary_cl = pc.cl;
                    break;
                }
            }
            if (primary_cl.empty())
            {
                throw std::runtime_error(
                    "ccg msbuild: could not resolve cl.exe for " + stem
                    + " (tried MSBuild -getProperty:VCToolsInstallDir with "
                      "-p:Configuration/-p:Platform + bin/HostX86/"
                    + cg::msbuild::cl_target_dir(cp.platform)
                    + " join, then vswhere -find VC/Tools/MSVC; "
                      "pass --cl PATH)");
            }
            cl_map = cg::msbuild::build_cl_map(project_cls);
        }

        void Toolchain::note_verbose(
            const Invocation&  inv,
            const std::string& stem,
            const std::string& mode_text,
            bool               evaluate,
            bool               record_run,
            const std::string& registry_path,
            const ConfigPaths& paths) const
        {
            if (inv.verbose)
            {
                std::println(
                    std::cerr,
                    "ccg msbuild: {} [{}] -> db {}",
                    stem,
                    mode_text,
                    paths.db);
                if (evaluate)
                {
                    std::println(std::cerr, "  cdb {}", paths.cdb);
                }
                else
                {
                    std::println(
                        std::cerr,
                        "  cdb {} (log {})",
                        paths.cdb,
                        paths.log);
                }
                std::println(std::cerr, "  msbuild {}", msbuild_exe);
                if (discovery_cached)
                {
                    std::println(
                        std::cerr,
                        "  toolchain discovery reused from the "
                        "registry ({}); paths probed, no re-discovery",
                        registry_path);
                }
                for (const cg::msbuild::ProjectCl& pc : project_cls)
                {
                    if (pc.cl.empty())
                    {
                        std::println(
                            std::cerr,
                            "  cl <unresolved> for project {}",
                            pc.project);
                        continue;
                    }
                    std::println(
                        std::cerr,
                        "  cl {} (project {}, {})",
                        pc.cl,
                        pc.project,
                        pc.resolution.empty()
                            ? std::string{"unspecified"}
                            : pc.resolution
                                  + (pc.resolution == "vswhere-fallback"
                                         ? "; project pins not consulted"
                                         : ""));
                }
                if (record_run)
                {
                    std::println(std::cerr, "  sandbox {}", paths.sandbox_root);
                }
            }
        }

        auto Toolchain::vote_toolset_hint(
            const std::vector<cg::clang::CompileCommand>& commands) const
            -> std::string
        {
            std::vector<std::pair<std::string, int>> votes;
            for (const cg::clang::CompileCommand& c : commands)
            {
                for (std::size_t i = 1; i < c.argv.size(); ++i)
                {
                    if (c.argv[i - 1] != "-imsvc")
                    {
                        continue;
                    }
                    const std::string r =
                        cg::msbuild::msvc_toolset_root_of(c.argv[i]);
                    if (r.empty())
                    {
                        continue;
                    }
                    const auto slot = std::ranges::find_if(
                        votes,
                        [&](const std::pair<std::string, int>& v)
                        { return v.first == r; });
                    if (slot != votes.end())
                    {
                        ++slot->second;
                    }
                    else
                    {
                        votes.emplace_back(r, 1);
                    }
                }
            }
            if (!votes.empty())
            {
                const auto best = std::ranges::max_element(
                    votes,
                    [](const std::pair<std::string, int>& a,
                       const std::pair<std::string, int>& b)
                    { return a.second < b.second; });
                std::error_code hec;
                if (fs::is_directory(fs::path{best->first}, hec))
                {
                    return cg::util::norm_path(
                        fs::path{best->first}
                            .lexically_normal()
                            .generic_string());
                }
            }
            if (primary_cl.empty())
            {
                return std::string{};
            }
            fs::path p = fs::path{primary_cl};
            for (int i = 0; i < 4; ++i)
            {
                p = p.parent_path();
            }
            std::error_code hec;
            return fs::is_directory(p, hec)
                       ? cg::util::norm_path(
                             p.lexically_normal().generic_string())
                       : std::string{};
        }

        /** @brief 组装本配置的注册表条目（提取时刻取当前时间）。 */
        [[nodiscard]]
        auto make_registry_entry(
            const std::string&                 root,
            const std::string&                 input,
            const cg::msbuild::ConfigPlatform& cp,
            const std::string&                 stem,
            const std::string&                 mode_text,
            const ConfigPaths&                 paths,
            const Toolchain& toolchain) -> cg::msbuild::RegistryEntry
        {
            cg::msbuild::RegistryEntry e;
            e.name = stem;
            e.configuration = cp.configuration;
            e.platform = cp.platform;
            e.solution = cg::msbuild::detail::relative_path_text(root, input);
            e.db = cg::msbuild::detail::relative_path_text(root, paths.db);
            e.compile_commands =
                cg::msbuild::detail::relative_path_text(root, paths.cdb);
            e.msbuild = toolchain.msbuild_exe;
            e.cl = toolchain.primary_cl;
            e.cl_resolution = toolchain.project_cls.empty()
                                  ? std::string{}
                                  : toolchain.project_cls.front().resolution;
            for (const cg::msbuild::ProjectCl& pc : toolchain.project_cls)
            {
                if (!pc.cl.empty())
                {
                    cg::msbuild::ProjectClEntry entry;
                    entry.project = pc.project;
                    entry.cl = pc.cl;
                    entry.resolution = pc.resolution;
                    entry.dir = pc.dir;
                    entry.active_cfg = pc.active_cfg;
                    entry.in_build = pc.in_build;
                    e.cl_projects.push_back(std::move(entry));
                }
            }
            e.mode = mode_text;
            e.extracted_at = cg::util::cstd::iso8601_utc_timestamp();
            return e;
        }

#endif // defined(_WIN32)

    } // namespace detail

} // namespace cg::cli
