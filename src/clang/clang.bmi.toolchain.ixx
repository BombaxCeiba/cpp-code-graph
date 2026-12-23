/**
 * @module cg.clang.bmi.toolchain
 *
 * @brief 工具链与标准库源发现：驱动器子进程、路径上的 g++、
 * MSVC 工具集与 Windows SDK 探测、libstdc++ 模块清单解析、
 * std 模块源的选择。
 */
export module cg.clang.bmi.toolchain;

import std;
import cg.util;
import cg.util.cstd;
import cg.clang.loader;
import cg.clang.driver;
import cg.clang.bmi.model;

export namespace cg::clang
{

    namespace detail
    {

        /** @brief 规范化通用字符串上的目录前缀测试。 */
        [[nodiscard]]
        auto under_dir(std::string_view path, std::string_view dir) -> bool
        {
            if (dir.empty())
            {
                return false;
            }
            if (path == dir)
            {
                return true;
            }
            return path.starts_with(dir)
                   && (dir.back() == '/' || path[dir.size()] == '/');
        }

        /** @brief 模块源相对路径按基目录解析为规范绝对路径。 */
        [[nodiscard]]
        inline auto resolve_under(
            const std::string& base_dir,
            std::string_view   rel) -> std::string
        {
            namespace fs = std::filesystem;
            const fs::path p{std::string{rel}};
            const fs::path abs = p.is_absolute() ? p : fs::path{base_dir} / p;
            return cg::util::norm_path(abs.lexically_normal().generic_string());
        }

        /**
         * @brief 驱动器可执行文件所在的安装前缀（bin/ 布局取上一级），以
         * norm_path 的规范拼写给出。
         *
         * @internal 守卫要与 resolve_under 解析出的模块源路径比较，后者经
         * norm_path 小写了盘符；显式 --llvm-root 带进来的驱动器路径保留用户
         * 拼写的大小写，不规范化就会让同一安装的两个拼写在字节比较下不等。
         */
        [[nodiscard]]
        inline auto driver_prefix_of(const std::string& driver) -> std::string
        {
            auto dir = tool_directory(cg::util::to_forward_slashes(driver));
            if (dir.filename() == engine::driver_subdir)
            {
                dir = dir.parent_path();
            }
            return engine::detail::normalized(dir);
        }

        [[nodiscard]]
        auto parse_modules_json(
            const std::string& text,
            const std::string& base_dir) -> ModulesJson
        {
            namespace fs = std::filesystem;
            namespace json = cg::util::json;
            ModulesJson out;
            try
            {
                const json::Document doc = json::Document::parse(text);
                const auto           root = doc.root();
                if (!root.is_object())
                {
                    return out;
                }
                const auto modules = root.get("modules");
                if (!modules || !modules->is_array())
                {
                    return out;
                }
                for (std::size_t i = 0; i < modules->size(); ++i)
                {
                    const auto entry = modules->at(i);
                    if (!entry || !entry->is_object())
                    {
                        continue;
                    }
                    std::string name;
                    if (const auto v = entry->get("logical-name");
                        v && v->is_string())
                    {
                        name = std::string{*v->as_string()};
                    }
                    else if (
                        const auto n = entry->get("name"); n && n->is_string())
                    {
                        name = std::string{*n->as_string()};
                    }
                    std::string source;
                    if (const auto v = entry->get("source-path");
                        v && v->is_string())
                    {
                        source = std::string{*v->as_string()};
                    }
                    else if (
                        const auto s = entry->get("source");
                        s && s->is_string())
                    {
                        source = std::string{*s->as_string()};
                    }
                    if (name.empty() || source.empty())
                    {
                        continue;
                    }
                    if (const auto args = entry->get("local-arguments");
                        args && args->is_object())
                    {
                        const auto dirs =
                            args->get("system-include-directories");
                        if (dirs && dirs->is_array())
                        {
                            for (std::size_t d = 0; d < dirs->size(); ++d)
                            {
                                if (const auto dv = dirs->at(d);
                                    dv && dv->is_string())
                                {
                                    const std::string dir = resolve_under(
                                        base_dir,
                                        *dv->as_string());
                                    cg::util::push_unique(out.wiring, dir);
                                }
                            }
                        }
                    }
                    if (name == "std")
                    {
                        out.std_path = resolve_under(base_dir, source);
                    }
                    else if (name == "std.compat")
                    {
                        out.compat_path = resolve_under(base_dir, source);
                    }
                }
            }
            catch (const std::exception&)
            {
                return ModulesJson{};
            }
            return out;
        }

        /**
         * @brief 以窄字符串参数运行工具（驱动器分区的进程运行器是宽字符串
         * 引擎，此处每个探针都经它）。
         */
        [[nodiscard]]
        auto run_tool(
            const std::string&              exe,
            const std::vector<std::string>& args,
            const std::string&              cwd = std::string{}) -> ProcResult
        {
            std::vector<std::wstring> wide;
            wide.reserve(args.size());
            for (const std::string& a : args)
            {
                wide.push_back(to_wide(a));
            }
            // cwd 由 CreateProcess 的 lpCurrentDirectory 逐子进程传递；调用方
            // 绝不能以 chdir 模拟（线程池共享进程 cwd）。
            return run_process(
                cg::util::platform::widen_utf8(exe),
                wide,
                cwd.empty() ? std::wstring{} : to_wide(cwd));
        }

        /**
         * @brief -print-file-name 解析：驱动器打印它会用的文件，不知道时把
         * 查询名原样回显（clang 经此查 libstdc++.modules.json 的已知 MSYS2
         * 行为）。
         *
         * @internal 只有存在的绝对路径才算数。
         */
        [[nodiscard]]
        auto print_file_name(const std::string& driver, const std::string& name)
            -> std::string
        {
            namespace fs = std::filesystem;
            const ProcResult r = run_tool(driver, {"-print-file-name=" + name});
            if (!r.started || r.exit_code != 0)
            {
                return {};
            }
            std::string out = std::string{
                std::string_view{r.out}.substr(0, r.out.find('\n'))};
            while (!out.empty() && (out.back() == '\r' || out.back() == ' '))
            {
                out.pop_back();
            }
            std::error_code ec;
            if (out.empty() || out == name
                || !fs::is_regular_file(fs::path{out}, ec))
            {
                return {};
            }
            return cg::util::norm_path(out);
        }

        /**
         * @brief 在 PATH 文本中查找 g++（libstdc++ json 通道：clang 自己的
         * -print-file-name 在 MSYS2 上失败，g++ 为其安装作答）。
         */
        [[nodiscard]]
        auto gxx_on_path_from(const std::string& path_env) -> std::string
        {
            namespace fs = std::filesystem;
            if (path_env.empty())
            {
                return {};
            }
            std::error_code   ec;
            std::string       entry;
            std::stringstream env{path_env};
            constexpr auto tool = cg::util::platform::executable_name("g++");
            const auto* name = tool.data();
            while (std::getline(env, entry, engine::path_list_separator))
            {
                if (entry.empty())
                {
                    continue;
                }
                const fs::path candidate =
                    cg::util::platform::fs_path_from_utf8(entry) / name;
                if (fs::is_regular_file(candidate, ec))
                {
                    return engine::detail::normalized(candidate);
                }
            }
            return {};
        }

        /**
         * @brief 驱动器报告的 include 列表中首个
         * "VC/Tools/MSVC/`<版本>`/include" 根（自动探测 MSVC 工具链的 clang
         * 会携带它）——MSVC 地 std 源的发现 通道。
         *
         * @internal vswhere 看不见相关组件元数据；工具集路径才是事实。
         *
         * @return (工具集目录, 版本)。
         */
        [[nodiscard]]
        auto msvc_toolset_from_report(
            const std::vector<std::string>& cxx_include_dirs)
            -> std::pair<std::string, std::string>
        {
            constexpr std::string_view marker = "/VC/Tools/MSVC/";
            for (const std::string& dir : cxx_include_dirs)
            {
                const std::size_t at = dir.find(marker);
                if (at == std::string::npos || dir.size() < 8 + marker.size()
                    || dir.substr(dir.size() - 8) != "/include")
                {
                    continue;
                }
                const std::string toolset = dir.substr(0, dir.size() - 8);
                std::string       version = toolset.substr(at + marker.size());
                while (!version.empty() && version.back() == '/')
                {
                    version.pop_back();
                }
                if (!version.empty())
                {
                    return {toolset, version};
                }
            }
            return {};
        }

        /**
         * @brief 工具集下限：14.44 是自建支持的最老 MSVC STL
         * 世代；更老的工具集以零兼容投入降级。按 major.minor 数值比较。
         */
        [[nodiscard]]
        auto toolset_at_floor(const std::string& version) -> bool
        {
            const std::size_t dot = version.find('.');
            if (dot == std::string::npos)
            {
                return false;
            }
            const std::size_t dot2 = version.find('.', dot + 1);
            if (dot2 == std::string::npos)
            {
                return false;
            }
            const long major =
                std::strtol(version.substr(0, dot).c_str(), nullptr, 10);
            const long minor = std::strtol(
                version.substr(dot + 1, dot2 - dot - 1).c_str(),
                nullptr,
                10);
            return major > 14 || (major == 14 && minor >= 44);
        }

        /**
         * @brief 报告 include 列表中的 Windows SDK 身份（缓存键轴；列表无
         * Windows Kits 根时为 ""）。
         */
        [[nodiscard]]
        auto windows_sdk_from_report(
            const std::vector<std::string>& cxx_include_dirs) -> std::string
        {
            constexpr std::string_view kits = "/Windows Kits/";
            constexpr std::string_view include = "/Include/";
            for (const std::string& dir : cxx_include_dirs)
            {
                const std::size_t at = dir.find(kits);
                if (at == std::string::npos)
                {
                    continue;
                }
                const std::size_t inc = dir.find(include, at);
                if (inc == std::string::npos)
                {
                    continue;
                }
                std::string       sdk = dir.substr(inc + include.size());
                const std::size_t slash = sdk.find('/');
                if (slash != std::string::npos)
                {
                    sdk = sdk.substr(0, slash);
                }
                return sdk;
            }
            return {};
        }

        /**
         * @brief 从 MSVC 工具集目录组装 msvc-stl 的 StdModuleSource。
         *
         * @internal modules/std.ixx 不存在时返回 nullopt——失败文案由各
         * 调用方按自己的路由给出。sdk 身份与 wiring 均由调用方传入：发现
         * 层的 sdk 证据来自驱动器报告、wiring 留空待消费层按方言补，cl
         * 路由两者都用合并后的接线目录。toolset_id 与 14.44 地板文案在此
         * 是两条路由共享的唯一事实源（toolset_id 折进配置键，两处漂移会
         * 让同一工具链在缓存里分裂成两个身份）。
         */
        [[nodiscard]]
        auto msvc_stl_source(
            const std::string&              toolset,
            const std::string&              version,
            const std::vector<std::string>& sdk_dirs,
            std::vector<std::string> wiring) -> std::optional<StdModuleSource>
        {
            namespace fs = std::filesystem;
            const std::string std_ixx = cg::util::norm_path(
                (fs::path{toolset} / "modules" / "std.ixx").generic_string());
            std::error_code ec;
            if (!fs::is_regular_file(fs::path{std_ixx}, ec))
            {
                return std::nullopt;
            }
            StdModuleSource src;
            src.stdlib_impl = "msvc-stl";
            src.std_path = std_ixx;
            const std::string compat_ixx = cg::util::norm_path(
                (fs::path{toolset} / "modules" / "std.compat.ixx")
                    .generic_string());
            if (fs::is_regular_file(fs::path{compat_ixx}, ec))
            {
                src.compat_path = compat_ixx;
            }
            src.wiring = std::move(wiring);
            src.toolset_id = std::format(
                "msvc:{}:sdk:{}",
                version,
                windows_sdk_from_report(sdk_dirs));
            if (!toolset_at_floor(version))
            {
                src.note = std::format(
                    "MSVC toolset {} is below the 14.44 floor - the "
                    "std.ixx route is known-bad there (degrade tier)",
                    version);
            }
            return src;
        }

        /**
         * @brief 记录 cl 目录与驱动器报告都不指名工具集时，从文件系统发现
         * MSVC 工具集。
         *
         * @internal
         * msbuild 适配器刻意剥掉工具集根（clang-cl 自行配置它们），而 msys2
         * 引擎的 cl 模式在干净机器上什么也自动探测不到；vswhere 看不见相关
         * 组件元数据，工具集路径才是事实。纯 std::filesystem：非 Windows 树
         * 上这些根不存在，链以点名类降级而不碰平台 API。VS 根从环境推导
         * （无机器绝对字面量；无这些变量的树上扫描无产出、cl 链以点名类
         * 降级）。版本排序取新优先：逐点数值段比较（14.51 > 14.44）。
         *
         * @return 新者优先、携带 modules/std.ixx 的工具集目录。
         */
        /** @brief 环境变量指向的 "Microsoft Visual Studio" 根（未设置为空）。
         */
        [[nodiscard]]
        inline auto vs_root_from_env(const char* name) -> std::string
        {
            const auto value = cg::util::cstd::get_env(name);
            if (!value.has_value())
            {
                return std::string{};
            }
            return std::format(
                "{}/Microsoft Visual Studio",
                cg::util::to_forward_slashes(*value));
        }

        [[nodiscard]]
        auto discover_msvc_toolsets() -> std::vector<std::string>
        {
            namespace fs = std::filesystem;
            std::error_code          ec;
            std::vector<std::string> roots;
            for (const std::string& root :
                 {vs_root_from_env("ProgramFiles"),
                  vs_root_from_env("ProgramFiles(x86)")})
            {
                if (!root.empty())
                {
                    roots.push_back(root);
                }
            }
            std::vector<std::string>         versions; // 工具集版本串
            cg::util::StringMap<std::string> dir_of;
            for (const std::string& vs_root : roots)
            {
                for (const fs::directory_entry& edition :
                     fs::directory_iterator(vs_root, ec))
                {
                    std::error_code skuc;
                    for (const fs::directory_entry& sku :
                         fs::directory_iterator(edition.path(), skuc))
                    {
                        std::error_code vec;
                        for (const fs::directory_entry& toolset :
                             fs::directory_iterator(
                                 sku.path() / "VC" / "Tools" / "MSVC",
                                 vec))
                        {
                            std::error_code isc;
                            if (!toolset.is_directory(isc))
                            {
                                continue;
                            }
                            const std::string version =
                                toolset.path().filename().generic_string();
                            if (!fs::is_regular_file(
                                    toolset.path() / "modules" / "std.ixx",
                                    isc))
                            {
                                continue;
                            }
                            const std::string dir =
                                cg::util::norm_path(toolset.path()
                                                        .lexically_normal()
                                                        .generic_string());
                            if (!dir_of.contains(version))
                            {
                                dir_of.emplace(version, dir);
                                versions.push_back(version);
                            }
                        }
                    }
                }
            }
            std::ranges::sort(
                versions,
                [](const std::string& a, const std::string& b)
                {
                    std::size_t ia = 0;
                    std::size_t ib = 0;
                    while (ia < a.size() && ib < b.size())
                    {
                        std::size_t ja = a.find('.', ia);
                        std::size_t jb = b.find('.', ib);
                        if (ja == std::string::npos)
                        {
                            ja = a.size();
                        }
                        if (jb == std::string::npos)
                        {
                            jb = b.size();
                        }
                        const long na = std::strtol(
                            a.substr(ia, ja - ia).c_str(),
                            nullptr,
                            10);
                        const long nb = std::strtol(
                            b.substr(ib, jb - ib).c_str(),
                            nullptr,
                            10);
                        if (na != nb)
                        {
                            return na > nb;
                        }
                        ia = ja == a.size() ? ja : ja + 1;
                        ib = jb == b.size() ? jb : jb + 1;
                    }
                    return a.size() > b.size();
                });
            std::vector<std::string> out;
            out.reserve(versions.size());
            for (const std::string& v : versions)
            {
                out.push_back(dir_of.at(v));
            }
            return out;
        }

        /**
         * @brief /imsvc 布线用的 Windows SDK include 根（最新 SDK）：工具集
         * 编译所对的 ucrt/shared/um/winrt/cppwinrt 五件套。
         */
        [[nodiscard]]
        auto discover_windows_sdk_dirs() -> std::vector<std::string>
        {
            namespace fs = std::filesystem;
            std::error_code ec;
            const auto kits_env = cg::util::cstd::get_env("ProgramFiles(x86)");
            const std::string kits =
                kits_env.has_value() ? cg::util::to_forward_slashes(*kits_env)
                                     : std::string{};
            if (kits.empty())
            {
                return {};
            }
            const fs::path base =
                fs::path{kits} / "Windows Kits" / "10" / "Include";
            std::string newest;
            for (const fs::directory_entry& sdk :
                 fs::directory_iterator(base, ec))
            {
                std::error_code isd;
                if (!sdk.is_directory(isd))
                {
                    continue;
                }
                const std::string name = sdk.path().filename().generic_string();
                if (newest.empty() || name > newest)
                { // 点数值排序可用
                    newest = name;
                }
            }
            if (newest.empty())
            {
                return {};
            }
            constexpr std::string_view sub[] =
                {"ucrt", "shared", "um", "winrt", "cppwinrt"};
            std::vector<std::string> out;
            for (const std::string_view s : sub)
            {
                std::error_code isc;
                const fs::path  dir = base / newest / s;
                if (fs::is_directory(dir, isc))
                {
                    out.push_back(
                        cg::util::norm_path(
                            dir.lexically_normal().generic_string()));
                }
            }
            return out;
        }

        /**
         * @brief include 目录表的 MSVC 工具链切片（工具集 + atlmfc + VS 辅助
         * + Windows SDK 根，保序去重）——std.ixx 生产与 cl 模式解析经
         * -imsvc 钉住的根。
         */
        [[nodiscard]]
        auto msvc_include_slice(const std::vector<std::string>& dirs)
            -> std::vector<std::string>
        {
            std::vector<std::string> out;
            for (const std::string& dir : dirs)
            {
                const std::string lower = cg::util::ascii_lower(dir);
                const bool        msvc_root =
                    lower.find("/vc/tools/msvc/") != std::string::npos
                    || lower.find("/vc/auxiliary/vs/") != std::string::npos
                    || lower.find("/windows kits/") != std::string::npos;
                if (msvc_root)
                {
                    cg::util::push_unique(out, dir);
                }
            }
            return out;
        }

        /**
         * @brief include 目录表的 MSVC STL 本体（工具集 include + atlmfc + VS
         * 辅助根；刻意丢掉 SDK 根）——"绝不投喂 std"规则的触发根。
         *
         * @internal 非 STL 头与 `import std` 混用无碍，故 SDK 根下解析的
         * `<windows.h>` 或 ucrt `<stdio.h>` 绝不能把 TU 降级到伞头层。
         */
        [[nodiscard]]
        auto stl_include_slice(const std::vector<std::string>& dirs)
            -> std::vector<std::string>
        {
            std::vector<std::string> out;
            for (const std::string& dir : dirs)
            {
                const std::string lower = cg::util::ascii_lower(dir);
                const bool        stl_root =
                    lower.find("/vc/tools/msvc/") != std::string::npos
                    || lower.find("/vc/auxiliary/vs/") != std::string::npos;
                if (stl_root)
                {
                    cg::util::push_unique(out, dir);
                }
            }
            return out;
        }

    } // namespace detail

    /**
     * @brief 从某个驱动器的 libstdc++.modules.json 发现 std 源。
     *
     * @param json libstdc++.modules.json 路径（空则无源）。
     * @param origin toolset_id 的来源标注（"driver"/"g++"）。
     * @param cxx_include_dirs 驱动器报告的 C++ include 根（守卫：报告
     *        列表确实含该 GCC 头根才采信，默认 libc++ 或 MSVC 的驱动
     *        器绝不可被喂异风味的 std pcm）。
     */
    [[nodiscard]]
    auto libstdcxx_modules_source(
        const std::string&              json,
        const std::string&              origin,
        const std::vector<std::string>& cxx_include_dirs)
        -> std::optional<StdModuleSource>
    {
        namespace fs = std::filesystem;
        if (json.empty())
        {
            return std::nullopt;
        }
        const auto json_text = cg::util::read_text_file(json);
        if (!json_text.has_value())
        {
            return std::nullopt;
        }
        const detail::ModulesJson parsed = detail::parse_modules_json(
            *json_text,
            fs::path{json}.parent_path().generic_string());
        if (parsed.std_path.empty())
        {
            return std::nullopt;
        }
        const std::string cxx_root = cg::util::norm_path(
            fs::path{parsed.std_path}
                .parent_path()
                .parent_path()
                .generic_string());
        for (const std::string& dir : cxx_include_dirs)
        {
            // Clang 报告的搜索目录可能包含 ../ 或指向同一目录的符号链接。
            std::error_code ec;
            if (dir == cxx_root || fs::equivalent(dir, cxx_root, ec))
            {
                StdModuleSource src;
                src.stdlib_impl = "libstdc++";
                src.std_path = parsed.std_path;
                src.compat_path = parsed.compat_path;
                src.toolset_id = origin;
                src.toolset_id += ':';
                src.toolset_id += cxx_root;
                return src;
            }
        }
        return std::nullopt;
    }

    /**
     * @brief 为已加载引擎按标准库实现发现 std 模块源。
     *
     * 顺序：显式 $CCG_STD_SOURCE 覆盖（std 模块接口路径；
     * $CCG_STD_COMPAT_SOURCE 可选相伴）——然后 libc++（驱动器自身的
     * libc++.modules.json，以源位于驱动器安装前缀之下为守卫）——然后
     * libstdc++（经驱动器或 g++：$CCG_GXX，再 PATH；以驱动器报告的
     * include 列表确实含该 GCC 头根为守卫——默认 libc++ 或 MSVC 的驱动
     * 器绝不可被喂异风味的 std pcm）——然后驱动器自动探测到的工具集的
     * MSVC STL（modules/std.ixx，下限 14.44）。
     *
     * @internal GCC 头根是 bits/ 目录的父目录。工具集下限之下的标准库实现
     * 报告自身但不构建（降级层）。
     */
    [[nodiscard]]
    auto discover_std_source() -> StdModuleSource
    {
        namespace fs = std::filesystem;
        const DriverInfo& info = driver_info();
        if (info.driver.empty())
        {
            StdModuleSource none;
            none.note = "no clang driver resolved for the loaded engine";
            return none;
        }
        const std::string driver_prefix = detail::driver_prefix_of(info.driver);

        if (const auto env = cg::util::cstd::get_env("CCG_STD_SOURCE"))
        {
            const std::string path = cg::util::norm_path(*env);
            std::error_code   ec;
            if (fs::is_regular_file(fs::path{path}, ec))
            {
                StdModuleSource src;
                src.stdlib_impl = "override";
                src.std_path = path;
                src.toolset_id = std::format("env:{}", path);
                if (const auto compat =
                        cg::util::cstd::get_env("CCG_STD_COMPAT_SOURCE"))
                {
                    const std::string cpath = cg::util::norm_path(*compat);
                    if (fs::is_regular_file(fs::path{cpath}, ec))
                    {
                        src.compat_path = cpath;
                    }
                }
                return src;
            }
        }

        if (const std::string json =
                detail::print_file_name(info.driver, "libc++.modules.json");
            !json.empty())
        {
            if (const auto json_text = cg::util::read_text_file(json))
            {
                const detail::ModulesJson parsed = detail::parse_modules_json(
                    *json_text,
                    fs::path{json}.parent_path().generic_string());
                if (!parsed.std_path.empty()
                    && detail::under_dir(parsed.std_path, driver_prefix))
                {
                    StdModuleSource src;
                    src.stdlib_impl = "libc++";
                    src.std_path = parsed.std_path;
                    src.compat_path = parsed.compat_path;
                    for (const std::string& dir : parsed.wiring)
                    {
                        src.wiring.emplace_back("-isystem");
                        src.wiring.push_back(dir);
                    }
                    src.toolset_id = std::format("libc++:{}", driver_prefix);
                    return src;
                }
            }
        }

        if (auto src = libstdcxx_modules_source(
                detail::print_file_name(info.driver, "libstdc++.modules.json"),
                "driver",
                info.cxx_include_dirs))
        {
            return *src;
        }
        std::string gxx;
        if (const auto env = engine::path_environment("CCG_GXX"); !env.empty())
        {
            gxx = cg::util::norm_path(env);
            std::error_code ec;
            if (!fs::is_regular_file(
                    cg::util::platform::fs_path_from_utf8(gxx),
                    ec))
            {
                gxx.clear();
            }
        }
        if (gxx.empty())
        {
            gxx = detail::gxx_on_path_from(engine::path_environment("PATH"));
        }
        if (!gxx.empty())
        {
            if (auto src = libstdcxx_modules_source(
                    detail::print_file_name(gxx, "libstdc++.modules.json"),
                    "g++",
                    info.cxx_include_dirs))
            {
                return *src;
            }
        }

        const auto [toolset, version] =
            detail::msvc_toolset_from_report(info.cxx_include_dirs);
        if (!toolset.empty())
        {
            if (auto src = detail::msvc_stl_source(
                    toolset,
                    version,
                    info.cxx_include_dirs,
                    {}))
            {
                return *src;
            }
        }

        StdModuleSource none;
        none.note = "no std module source discovered (libc++ json via the "
                    "driver, libstdc++ json via the driver/g++, MSVC toolset "
                    "all failed for this engine's wiring)";
        return none;
    }

    namespace detail
    {

        /**
         * @brief 自建规划期的 std 源决议。
         *
         * @internal cl 方言在此钉扎工具集：显式 hint（须带 modules/std.ixx）
         * 优先，其次自动发现（版本下限门控）；命中后 include 布线 =
         * 工具集 include + atlmfc + Windows SDK 的并集再叠记录切片。
         * gnu 方言的 msvc-stl 源沿用驱动器报告的布线。
         */
        [[nodiscard]]
        inline auto resolve_std_source_for_plan(
            const SelfBuildOptions&         opt,
            bool                            cl,
            const std::vector<std::string>& cl_dirs) -> StdModuleSource
        {
            namespace fs = std::filesystem;
            StdModuleSource discovered = discover_std_source();
            if (cl)
            {
                auto [toolset, version] =
                    detail::msvc_toolset_from_report(cl_dirs);
                std::vector<std::string> wiring_dirs = cl_dirs;
                if (toolset.empty() && !opt.msvc_toolset_hint.empty())
                {
                    std::error_code hec;
                    if (fs::is_regular_file(
                            fs::path{opt.msvc_toolset_hint} / "modules"
                                / "std.ixx",
                            hec))
                    {
                        toolset = cg::util::norm_path(opt.msvc_toolset_hint);
                        version = fs::path{toolset}.filename().generic_string();
                    }
                }
                if (toolset.empty())
                {
                    for (const std::string& candidate :
                         detail::discover_msvc_toolsets())
                    {
                        const std::string v =
                            fs::path{candidate}.filename().generic_string();
                        if (!detail::toolset_at_floor(v))
                        {
                            continue;
                        }
                        toolset = candidate;
                        version = v;
                        break;
                    }
                }
                if (!toolset.empty())
                {
                    std::vector<std::string> pinned;
                    pinned.push_back(
                        cg::util::norm_path(
                            (fs::path{toolset} / "include").generic_string()));
                    std::error_code aec;
                    const fs::path  atlmfc =
                        fs::path{toolset} / "atlmfc" / "include";
                    if (fs::is_directory(atlmfc, aec))
                    {
                        pinned.push_back(
                            cg::util::norm_path(
                                atlmfc.lexically_normal().generic_string()));
                    }
                    for (const std::string& d :
                         detail::discover_windows_sdk_dirs())
                    {
                        pinned.push_back(d);
                    }
                    std::vector<std::string> merged;
                    for (const std::string& d : pinned)
                    {
                        cg::util::push_unique(merged, d);
                    }
                    for (const std::string& d : wiring_dirs)
                    {
                        cg::util::push_unique(merged, d);
                    }
                    wiring_dirs = std::move(merged);
                }
                if (toolset.empty())
                {
                    discovered = StdModuleSource{};
                    discovered.note =
                        "cl-mode chain found no MSVC toolset in the "
                        "recorded or auto-detected include roots - std.pcm "
                        "cannot be produced";
                }
                else if (
                    auto src = detail::msvc_stl_source(
                        toolset,
                        version,
                        wiring_dirs,
                        wiring_dirs))
                {
                    discovered = *src;
                }
                else
                {
                    discovered = StdModuleSource{};
                    discovered.note = std::format(
                        "cl-mode chain: toolset {} carries no modules/std.ixx",
                        toolset);
                }
            }
            else if (discovered.stdlib_impl == "msvc-stl")
            {
                discovered.wiring =
                    detail::msvc_include_slice(driver_info().cxx_include_dirs);
            }
            return discovered;
        }

    } // namespace detail
} // namespace cg::clang
