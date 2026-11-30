module;
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// winioctl 提供 reparse 点解析的控制码。
#include <winioctl.h>
// offsetof 的宏来源：宏不跨模块，用到它的单元要自己带。
#include <cstddef>
#else
// POSIX 分支：进程内 C# 对象宿主路线整体不可用（Windows 专属能力），
// 全部入口返回不可用。
#endif

/**
 * @module cg.util.cshost.hostfxr
 *
 * @brief hostfxr 候选计划探测：dotnet 根下的版本目录与运行时配置、商店版
 *        PowerShell 执行别名的解析、复制布局（含时间戳自刷新）。Windows 专属：
 *        非 Windows 平台上整个单元为空。
 */
export module cg.util.cshost.hostfxr;

import std;
import cg.util.cshost.engine;
import cg.util.platform;
import cg.util.handle;

#if defined(_WIN32)

namespace cg::util::cshost
{
    namespace
    {

// —— reparse 数据缓冲（user-mode 的 winioctl.h 不提供 REPARSE_DATA_BUFFER，
//    官方文档指向内核侧 Ntifs.h；此处按该结构的标准布局自声明，仅用于
//    读 APPEXECLINK 执行别名的重解析数据）。
#ifndef REPARSE_DATA_BUFFER_HEADER
#define REPARSE_DATA_BUFFER_HEADER
        struct CcgReparseDataBuffer
        {
            DWORD ReparseTag;
            WORD  ReparseDataLength;
            WORD  Reserved;
            union
            {
                struct
                {
                    WORD  SubstituteNameOffset;
                    WORD  SubstituteNameLength;
                    WORD  PrintNameOffset;
                    WORD  PrintNameLength;
                    ULONG Flags;
                    WCHAR PathBuffer[1];
                } SymbolicLinkReparseBuffer;
                struct
                {
                    UCHAR DataBuffer[1];
                } GenericReparseBuffer;
            };
        };
#endif // REPARSE_DATA_BUFFER_HEADER

    } // namespace
} // namespace cg::util::cshost

export namespace cg::util::cshost
{
    namespace detail
    {

        struct HostfxrPlan
        {
            std::filesystem::path hostfxr;
            std::filesystem::path rtconfig;
            std::filesystem::path pshome; // SMA 全家桶目录（CCG_PSHOME）
            std::string           name;   // 候选名（诊断）
        };

        /// 目录下指定子模式取语义最高版本（版本目录名按数值分量比较）。
        [[nodiscard]]
        auto latest_version_dir(
            const std::filesystem::path& parent,
            const wchar_t* child_prefix) -> std::optional<std::filesystem::path>
        {
            std::error_code ec;
            if (!std::filesystem::exists(parent, ec))
            {
                return std::nullopt;
            }
            std::optional<std::vector<std::uint64_t>> best_key;
            std::filesystem::path                     best;
            for (const auto& entry :
                 std::filesystem::directory_iterator(parent, ec))
            {
                if (ec || !entry.is_directory())
                {
                    continue;
                }
                const std::wstring name = entry.path().filename().wstring();
                if (!name.starts_with(child_prefix))
                {
                    continue;
                }
                // 数值分量键（"10.0.14" → {10,0,14}；非数值段计 0）。
                std::vector<std::uint64_t> key;
                std::uint64_t              number = 0;
                bool                       any = false;
                for (const wchar_t ch : name)
                {
                    if (ch >= L'0' && ch <= L'9')
                    {
                        number =
                            number * 10 + static_cast<std::uint64_t>(ch - L'0');
                        any = true;
                    }
                    else if (ch == L'.' && any)
                    {
                        key.push_back(number);
                        number = 0;
                        any = false;
                    }
                    else if (any)
                    {
                        break;
                    }
                }
                if (any)
                {
                    key.push_back(number);
                }
                if (key.empty())
                {
                    continue;
                }
                if (!best_key.has_value() || key > *best_key)
                {
                    best_key = key;
                    best = entry.path();
                }
            }
            if (best_key.has_value())
            {
                return best;
            }
            return std::nullopt;
        }

        /// 文件 ProductVersion 的前三个数值段（"10.0.14"）。
        [[nodiscard]]
        auto product_version(const std::filesystem::path& file)
            -> std::optional<std::wstring>
        {
            const std::wstring path = file.wstring();
            DWORD              handle = 0;
            DWORD size = GetFileVersionInfoSizeW(path.c_str(), &handle);
            if (size == 0)
            {
                return std::nullopt;
            }
            std::vector<unsigned char> buffer(size);
            if (!GetFileVersionInfoW(path.c_str(), 0, size, buffer.data()))
            {
                return std::nullopt;
            }
            void* fixed_info = nullptr;
            UINT  fixed_len = 0;
            if (!VerQueryValueW(buffer.data(), L"\\", &fixed_info, &fixed_len)
                || fixed_len < sizeof(VS_FIXEDFILEINFO))
            {
                return std::nullopt;
            }
            const auto* info = static_cast<const VS_FIXEDFILEINFO*>(fixed_info);
            const DWORD major = info->dwFileVersionMS >> 16;
            const DWORD minor = info->dwFileVersionMS & 0xFFFF;
            const DWORD build = info->dwFileVersionLS >> 16;
            return std::format(L"{}.{}.{}", major, minor, build);
        }

        /// 框架依赖形态的 runtimeconfig 内容（探测到的版本写入 framework）。
        [[nodiscard]]
        auto rtconfig_text(const std::wstring& framework_version) -> std::string
        {
            const std::string version{
                framework_version.begin(),
                framework_version.end()};
            const std::string major = version.substr(0, version.find('.'));
            return std::format(
                "{{\"runtimeOptions\":{{\"tfm\":\"net{}.0\",\"framework\":"
                "{{\"name\":\"Microsoft.NETCore.App\",\"version\":\"{}\"}}}}}}",
                major,
                version);
        }

        [[nodiscard]]
        auto write_text_file(
            const std::filesystem::path& path,
            std::string_view             content) -> bool
        {
            // 文件句柄一取到就交给拥有者：打开失败交回的无效值句柄被接管
            // 成空对象，随后的写入不做，析构也不去关它。
            const handle::Owned file = handle::Owned::adopt_file(CreateFileW(
                path.c_str(),
                GENERIC_WRITE,
                0,
                nullptr,
                CREATE_ALWAYS,
                FILE_ATTRIBUTE_NORMAL,
                nullptr));
            if (!file.valid())
            {
                return false;
            }
            DWORD      written = 0;
            const BOOL ok = WriteFile(
                file.get(),
                content.data(),
                static_cast<DWORD>(content.size()),
                &written,
                nullptr);
            return ok && written == content.size();
        }

        /// 从一个 dotnet 根（host/fxr + shared 布局）构造候选计划。
        [[nodiscard]]
        auto plan_from_dotnet_root(
            const std::filesystem::path& dotnet_root,
            const wchar_t* candidate_name) -> std::optional<HostfxrPlan>
        {
            const auto fxr =
                latest_version_dir(dotnet_root / L"host" / L"fxr", L"");
            if (!fxr.has_value()
                || !std::filesystem::exists(*fxr / L"hostfxr.dll"))
            {
                return std::nullopt;
            }
            const auto shared = latest_version_dir(
                dotnet_root / L"shared" / L"Microsoft.NETCore.App",
                L"");
            if (!shared.has_value())
            {
                return std::nullopt;
            }
            // SMA 全家桶：pwsh 安装目录（7 的 SMA 不在 dotnet 目录里）。
            const std::filesystem::path pshome = program_files_sub(
                L"PowerShell"
                L"\\7");
            if (pshome.empty()
                || !std::filesystem::exists(
                    pshome / L"System.Management.Automation.dll"))
            {
                return std::nullopt;
            }
            HostfxrPlan plan;
            plan.hostfxr = *fxr / L"hostfxr.dll";
            plan.pshome = pshome;
            plan.rtconfig =
                cache_root()
                / (std::wstring{candidate_name} + L"-rtconfig.json");
            std::error_code ec;
            std::filesystem::create_directories(cache_root(), ec);
            if (!write_text_file(
                    plan.rtconfig,
                    rtconfig_text(shared->filename().wstring())))
            {
                return std::nullopt;
            }
            plan.name = "hostfxr-";
            for (const wchar_t ch : std::wstring_view{candidate_name})
            {
                plan.name.push_back(static_cast<char>(ch)); // 恒为 ASCII 标识
            }
            return plan;
        }

        /// 商店版 pwsh 执行别名的 reparse 解析（APPEXECLINK 的第二串是包
        /// 目录完整路径；格式无官方文档，按 NUL 分段取第一段含盘符路径）。
        [[nodiscard]]
        auto resolve_appexec_link(const std::filesystem::path& alias)
            -> std::optional<std::filesystem::path>
        {
            // 别名文件的句柄一取到就交给拥有者，随本函数返回关闭。
            const handle::Owned file = handle::Owned::adopt_file(CreateFileW(
                alias.c_str(),
                GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_OPEN_REPARSE_POINT,
                nullptr));
            if (!file.valid())
            {
                return std::nullopt;
            }
            std::vector<unsigned char> buffer(
                4096 + offsetof(CcgReparseDataBuffer, GenericReparseBuffer));
            DWORD      returned = 0;
            const BOOL ok = DeviceIoControl(
                file.get(),
                FSCTL_GET_REPARSE_POINT,
                nullptr,
                0,
                buffer.data(),
                static_cast<DWORD>(buffer.size()),
                &returned,
                nullptr);
            if (!ok || returned < sizeof(CcgReparseDataBuffer))
            {
                return std::nullopt;
            }
            const auto* reparse =
                reinterpret_cast<const CcgReparseDataBuffer*>(buffer.data());
            const wchar_t* data = reinterpret_cast<const wchar_t*>(
                reparse->GenericReparseBuffer.DataBuffer);
            const std::size_t data_chars =
                (returned
                 - offsetof(CcgReparseDataBuffer, GenericReparseBuffer))
                / sizeof(wchar_t);
            // 按 NUL 分段；找第一段形如盘符加反斜杠开头的完整路径。
            std::size_t i = 0;
            while (i < data_chars)
            {
                std::size_t end = i;
                while (end < data_chars && data[end] != L'\0')
                {
                    ++end;
                }
                const std::wstring_view segment{data + i, end - i};
                if (segment.size() >= 3 && segment[1] == L':'
                    && segment[2] == L'\\')
                {
                    return std::filesystem::path{segment};
                }
                i = end + 1;
            }
            return std::nullopt;
        }

        /// 两文件时间戳比对（商店版自刷新的核心探测，微秒级）。
        [[nodiscard]]
        auto same_mtime(
            const std::filesystem::path& a,
            const std::filesystem::path& b) -> bool
        {
            const auto ma = cg::util::platform::file_meta(a);
            const auto mb = cg::util::platform::file_meta(b);
            return ma.ok && mb.ok && ma.mtime_ticks == mb.mtime_ticks;
        }

        /// 把源的 LastWriteTime 抄给目标（镜像回退路径专用）。
        ///
        /// copy_file 不保留修改时间，而商店版复制路线的新鲜度判据是
        /// 源/缓存两个标志性文件的时间戳比对——回退
        /// 拷贝若不带时间戳，判据恒假，每次引擎使用都会整目录重摆（秒级
        /// 千文件 IO，且重摆质量波动会漏注入）。硬链接天然共享时间戳，
        /// 无需此步。
        void copy_mtime(
            const std::filesystem::path& src,
            const std::filesystem::path& dst)
        {
            WIN32_FILE_ATTRIBUTE_DATA from{};
            if (!GetFileAttributesExW(
                    src.c_str(),
                    GetFileExInfoStandard,
                    &from))
            {
                return;
            }
            // 目标文件的句柄一取到就交给拥有者，随本函数返回关闭。
            const handle::Owned file = handle::Owned::adopt_file(CreateFileW(
                dst.c_str(),
                FILE_WRITE_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE,
                nullptr,
                OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL,
                nullptr));
            if (!file.valid())
            {
                return;
            }
            SetFileTime(file.get(), nullptr, nullptr, &from.ftLastWriteTime);
        }

        /// 递归物化目录树：优先硬链接（同卷，省 284MB 级复制），失败回退
        /// 拷贝（拷贝必须抄回源时间戳，理由见 copy_mtime）。
        void mirror_tree(
            const std::filesystem::path& src,
            const std::filesystem::path& dst)
        {
            std::error_code ec;
            std::filesystem::create_directories(dst, ec);
            for (const auto& entry :
                 std::filesystem::recursive_directory_iterator(src, ec))
            {
                if (ec)
                {
                    return;
                }
                const auto target =
                    dst / std::filesystem::relative(entry.path(), src, ec);
                if (ec)
                {
                    return;
                }
                if (entry.is_directory())
                {
                    std::filesystem::create_directories(target, ec);
                }
                else if (entry.is_regular_file())
                {
                    std::filesystem::create_hard_link(target, entry.path(), ec);
                    if (ec)
                    {
                        ec.clear();
                        std::filesystem::copy_file(
                            entry.path(),
                            target,
                            std::filesystem::copy_options::overwrite_existing,
                            ec);
                        copy_mtime(entry.path(), target);
                    }
                }
            }
        }

        /// 候选三：商店版 pwsh 复制布局（含时间戳自刷新）。
        [[nodiscard]]
        auto plan_store_copy() -> std::optional<HostfxrPlan>
        {
            const auto alias =
                local_app_data() / L"Microsoft" / L"WindowsApps" / L"pwsh.exe";
            auto linked = resolve_appexec_link(alias);
            if (!linked.has_value())
            {
                return std::nullopt;
            }
            // reparse 数据给出的是 pwsh.exe 的完整文件路径（实测段 3），
            // 布局探测以包目录为源。
            const std::filesystem::path src = linked->parent_path();
            if (!std::filesystem::exists(src / L"pwsh.exe")
                || !std::filesystem::exists(src / L"hostfxr.dll"))
            {
                return std::nullopt;
            }
            const std::filesystem::path store = cache_root() / L"store";
            const std::filesystem::path pwsh_copy = store / L"pwsh";
            const std::filesystem::path ver_file = store / L"ver.txt";

            // 自刷新判定：两个标志性文件时间戳与源一致且布局完整即新鲜。
            std::optional<std::wstring> ver;
            {
                std::error_code ec;
                if (std::filesystem::exists(ver_file, ec))
                {
                    std::ifstream in{ver_file, std::ios::binary};
                    std::string   narrow(
                        (std::istreambuf_iterator<char>(in)),
                        std::istreambuf_iterator<char>{});
                    if (!narrow.empty())
                    {
                        ver = std::wstring{narrow.begin(), narrow.end()};
                    }
                }
            }
            const bool fresh =
                ver.has_value()
                && same_mtime(src / L"pwsh.exe", pwsh_copy / L"pwsh.exe")
                && same_mtime(src / L"hostfxr.dll", pwsh_copy / L"hostfxr.dll")
                && std::filesystem::exists(
                    store / L"dotnet" / L"host" / L"fxr" / *ver
                    / L"hostfxr.dll");

            if (!fresh)
            {
                // Store 静默升级导致时间戳漂移：整目录重摆，绝不用陈旧引擎。
                std::error_code ec;
                std::filesystem::remove_all(store, ec);
                mirror_tree(src, pwsh_copy);
                const auto raw = product_version(pwsh_copy / L"hostfxr.dll");
                if (!raw.has_value())
                {
                    return std::nullopt;
                }
                ver = *raw;
                const auto fxr_dir =
                    store / L"dotnet" / L"host" / L"fxr" / *ver;
                const auto shared_dir = store / L"dotnet" / L"shared"
                                        / L"Microsoft.NETCore.App" / *ver;
                std::filesystem::create_directories(fxr_dir, ec);
                std::filesystem::copy_file(
                    pwsh_copy / L"hostfxr.dll",
                    fxr_dir / L"hostfxr.dll",
                    ec);
                mirror_tree(pwsh_copy, shared_dir);
                // 两把身份钥匙（沙盒实证：缺任一 hostfxr 拒启动框架）。
                static_cast<void>(write_text_file(
                    shared_dir / L"Microsoft.NETCore.App.runtimeconfig.json",
                    rtconfig_text(*ver)));
                const std::filesystem::path deps =
                    shared_dir / L"Microsoft.NETCore.App.deps.json";
                bool deps_ok = false;
                // 优先从任何系统 dotnet 框架目录借身份文件（沙盒验证形态）。
                if (const auto system_shared = latest_version_dir(
                        program_files_sub(
                            L"dotnet"
                            L"\\shared")
                            / L"Microsoft.NETCore.App",
                        L"");
                    system_shared.has_value())
                {
                    std::error_code copy_ec;
                    std::filesystem::copy_file(
                        *system_shared / L"Microsoft.NETCore.App.deps.json",
                        deps,
                        std::filesystem::copy_options::overwrite_existing,
                        copy_ec);
                    deps_ok = !copy_ec;
                }
                if (!deps_ok)
                {
                    // 借不到时的最小身份骨架（未沙盒实证，初始化失败即自然
                    // 降级到 5.1，方向安全）。
                    deps_ok = write_text_file(
                        deps,
                        std::format(
                            "{{\"runtimeTarget\":{{\"name\":"
                            "\".NETCoreApp,Version=v{0}\"}},\"targets\":"
                            "{{\".NETCoreApp,Version=v{0}\":{{}}}}}}",
                            std::string{ver->begin(), ver->end()}));
                }
                if (!deps_ok)
                {
                    return std::nullopt;
                }
                const std::string narrow_ver{ver->begin(), ver->end()};
                static_cast<void>(write_text_file(ver_file, narrow_ver));
                static_cast<void>(write_text_file(
                    store / L"rtconfig.json",
                    rtconfig_text(*ver)));
            }

            HostfxrPlan plan;
            plan.hostfxr =
                store / L"dotnet" / L"host" / L"fxr" / *ver / L"hostfxr.dll";
            plan.rtconfig = store / L"rtconfig.json";
            plan.pshome = pwsh_copy;
            plan.name = "hostfxr-store";
            return plan;
        }

    } // namespace detail

} // namespace cg::util::cshost

#endif // defined(_WIN32)
