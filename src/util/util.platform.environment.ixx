module;
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#elif defined(__APPLE__)
#include <crt_extern.h>
#include <mach-o/dyld.h>
#else
#include <unistd.h>
#endif

/**
 * @module cg.util.platform.environment
 *
 * @brief 进程环境与系统接口边界的文本转换：可执行文件路径、参数表、环境块、家目
 *        录、宽窄字符互转、命令行引号拼装。
 */
export module cg.util.platform.environment;

import std;
import cg.util.cstd;
import cg.util.handle;

export namespace cg::util::platform
{
#if defined(_WIN32)
    inline constexpr bool is_windows = true;
#else
    inline constexpr bool is_windows = false;
#endif
    inline constexpr std::string_view executable_suffix =
        is_windows ? ".exe" : "";
    inline constexpr char path_list_separator = is_windows ? ';' : ':';

    /// 逐项访问包括首尾空段的路径列表。调用方决定空段是否代表当前目录，
    /// 返回 true 时停止，避免在找到首个匹配项后继续探测文件系统。
    template <typename Visitor>
    inline void for_each_path_entry(std::string_view paths, Visitor&& visit)
    {
        for (;;)
        {
            const auto end = paths.find(path_list_separator);
            if (visit(paths.substr(0, end)) || end == std::string_view::npos)
            {
                return;
            }
            paths.remove_prefix(end + 1);
        }
    }

    /// 为不带扩展名的工具名补齐平台后缀，保留末尾的 NUL。
    template<std::size_t N>
    [[nodiscard]]
    constexpr auto executable_name(const char (&base)[N])
        -> std::array<char, N + executable_suffix.size()>
    {
        std::array<char, N + executable_suffix.size()> result{};
        std::copy_n(base, N - 1, result.begin());
        std::ranges::copy(executable_suffix, result.begin() + (N - 1));
        return result;
    }

    /**
     * @brief 当前可执行文件的绝对路径。
     *
     * `ccg hook` 用它推导运行中二进制周边的发布布局（随其一同发布的
     * .ccg/ 目录），使 hook 注册绝不固化源码树路径。平台查询失败时返回
     * 空路径（调用方报告可操作的错误；不做回退猜测）。
     *
     * @internal
     * Windows 分支采用增长循环：首射 MAX_PATH 大小，GetModuleFileNameW
     * 报告截断时倍增重试。Linux 与暴露 /proc 的 BSD 走规范的 self 符号
     * 链接（/proc/self/exe）。
     */
    [[nodiscard]]
    inline auto executable_path() -> std::filesystem::path
    {
#if defined(_WIN32)
        std::wstring buffer(MAX_PATH, L'\0');
        for (;;)
        {
            const DWORD len = GetModuleFileNameW(
                nullptr,
                buffer.data(),
                static_cast<DWORD>(buffer.size()));
            if (len == 0)
            {
                return {};
            }
            if (len < buffer.size() - 1)
            {
                buffer.resize(len);
                return std::filesystem::path{buffer};
            }
            buffer.resize(buffer.size() * 2);
        }
#elif defined(__APPLE__)
        uint32_t size = 0;
        if (_NSGetExecutablePath(nullptr, &size) != 0 || size == 0)
        {
            return {};
        }
        std::string buffer(size, '\0');
        if (_NSGetExecutablePath(buffer.data(), &size) != 0)
        {
            return {};
        }
        return std::filesystem::path{buffer}.lexically_normal();
#else
        std::error_code             ec;
        const std::filesystem::path self =
            std::filesystem::read_symlink("/proc/self/exe", ec);
        if (!ec && !self.empty())
        {
            return self;
        }
        return {};
#endif
    }

#if defined(_WIN32)
    namespace detail
    {
        /// 空输入或转换失败返回空串，调用方不接收部分结果。
        [[nodiscard]]
        inline auto widen_code_page(
            std::string_view value,
            unsigned int     code_page) -> std::wstring
        {
            if (value.empty())
            {
                return {};
            }
            const int chars = MultiByteToWideChar(
                code_page,
                0,
                value.data(),
                static_cast<int>(value.size()),
                nullptr,
                0);
            if (chars <= 0)
            {
                return {};
            }
            std::wstring out(static_cast<std::size_t>(chars), L'\0');
            MultiByteToWideChar(
                code_page,
                0,
                value.data(),
                static_cast<int>(value.size()),
                out.data(),
                chars);
            return out;
        }
    } // namespace detail
#endif

    /// Windows API 接收 UTF-16。POSIX 在宽字符接口两端逐字节往返。
    [[nodiscard]]
    inline auto widen_utf8(std::string_view value) -> std::wstring
    {
#if defined(_WIN32)
        return detail::widen_code_page(value, CP_UTF8);
#else
        return std::wstring{value.begin(), value.end()};
#endif
    }

    /// PATH 和旧工具的窄字符输出在 Windows 上使用系统代码页。
    [[nodiscard]]
    inline auto widen_native(std::string_view value) -> std::wstring
    {
#if defined(_WIN32)
        return detail::widen_code_page(value, CP_ACP);
#else
        return widen_utf8(value);
#endif
    }

    /**
     * @brief UTF-16 宽文本转 UTF-8 文本（OS API 边界的仓内唯一定义）。
     *
     * 空输入与转换失败都返回空串；与 widen_utf8 互为反向。
     *
     * @internal POSIX 分支逐字节收窄，理由同 widen_utf8。
     */
    [[nodiscard]]
    inline auto narrow_utf8(std::wstring_view value) -> std::string
    {
#if defined(_WIN32)
        if (value.empty())
        {
            return {};
        }
        const int bytes = WideCharToMultiByte(
            CP_UTF8,
            0,
            value.data(),
            static_cast<int>(value.size()),
            nullptr,
            0,
            nullptr,
            nullptr);
        if (bytes <= 0)
        {
            return {};
        }
        std::string out(static_cast<std::size_t>(bytes), '\0');
        WideCharToMultiByte(
            CP_UTF8,
            0,
            value.data(),
            static_cast<int>(value.size()),
            out.data(),
            bytes,
            nullptr,
            nullptr);
        return out;
#else
        return std::string{value.begin(), value.end()};
#endif
    }

    /// Windows 窄 argv、CRT 环境变量和旧配置使用系统代码页。
    /// POSIX 直接传递字节。已是 UTF-8 的编译数据库和 JSON 不经过此转换。
    [[nodiscard]]
    inline auto native_to_utf8(std::string_view value) -> std::string
    {
        if constexpr (is_windows)
        {
            return narrow_utf8(widen_native(value));
        }
        else
        {
            return std::string{value};
        }
    }

    /// UTF-8 路径不能交给 Windows 的窄字符路径构造函数按本地代码页解释。
    [[nodiscard]]
    inline auto fs_path_from_utf8(std::string_view value) -> std::filesystem::path
    {
#if defined(_WIN32)
        return std::filesystem::path{widen_utf8(value)};
#else
        return std::filesystem::path{value};
#endif
    }

    /// 保持原生路径分隔符，只转换文本编码。
    [[nodiscard]]
    inline auto fs_path_to_utf8(const std::filesystem::path& path) -> std::string
    {
#if defined(_WIN32)
        return narrow_utf8(path.native());
#else
        return path.native();
#endif
    }

    /**
     * @brief 按 MSVC CRT 规则把单个 argv 记号转回命令行拼写
     *        （cg::util::tokenize_command 的镜像，合方向）。
     *
     * 记号为空、或含空白（空格/制表符）、或含引号时整体加引号；2n 个
     * 反斜杠后跟引号产 n 个加转义引号；尾部反斜杠串翻倍（否则与收尾
     * 引号配对成转义引号，破坏记号边界）。仓内 CRT 引号合方向的唯一定义
     * （替换昔日驱动器 spawn、wrap 命令行、平台捕获执行三处的分叉），
     * 与进程派生所在的捕获单元 cg.util.platform.exec 同属平台家族
     * （拆方向的 tokenize_command 在 cg.util 核心）。
     */
    [[nodiscard]]
    inline auto quote_for_command_line(std::wstring_view token) -> std::wstring
    {
        if (!token.empty()
            && token.find_first_of(L" \t\"") == std::wstring_view::npos)
        {
            return std::wstring{token};
        }
        std::wstring out{L"\""};
        std::size_t  backslashes = 0;
        for (const wchar_t c : token)
        {
            if (c == L'\\')
            {
                ++backslashes;
                continue;
            }
            if (c == L'"')
            {
                out.append(backslashes * 2 + 1, L'\\');
                out.push_back(L'"');
                backslashes = 0;
                continue;
            }
            out.append(backslashes, L'\\');
            backslashes = 0;
            out.push_back(c);
        }
        out.append(backslashes * 2, L'\\');
        out.push_back(L'"');
        return out;
    }

    /**
     * @brief 本进程命令行的参数列表（宽字符），含首个参数，即程序自身
     *        的拼写。
     *
     * @internal
     * Windows 分支把命令行的宽字符原文按与入口函数相同的切分规则拆开；
     * 系统分配的参数数组由带删除器的拥有型指针持有，调用方只拿到列表，
     * 取不到时返回空列表。Linux 分支读 /proc/self/cmdline，macOS 分支
     * 读运行库保存的参数表，其余平台返回空列表；这三个分支都按字节
     * 拓宽（口径同 widen_utf8）。
     */
    [[nodiscard]]
    inline auto process_args_wide() -> std::vector<std::wstring>
    {
#if defined(_WIN32)
        int        argc = 0;
        const auto argv = handle::OwnedPtr<LPWSTR, handle::LocalDeleter>::adopt(
            ::CommandLineToArgvW(::GetCommandLineW(), &argc));
        if (!argv || argc <= 0)
        {
            return {};
        }
        std::vector<std::wstring> args;
        args.reserve(static_cast<std::size_t>(argc));
        for (int i = 0; i < argc; ++i)
        {
            args.emplace_back(argv.get()[i]);
        }
        return args;
#elif defined(__APPLE__)
        char**    argv = *_NSGetArgv();
        const int argc = *_NSGetArgc();

        std::vector<std::wstring> args;
        for (int i = 0; argv != nullptr && i < argc; ++i)
        {
            args.push_back(widen_utf8(argv[i]));
        }
        return args;
#elif defined(__linux__)
        std::ifstream stream{"/proc/self/cmdline", std::ios::binary};
        std::string   piece;

        std::vector<std::wstring> args;
        while (std::getline(stream, piece, '\0'))
        {
            args.push_back(widen_utf8(piece));
        }
        return args;
#else
        return {};
#endif
    }

#if !defined(_WIN32)
    /// 供 posix_spawnp 借用。环境变化后地址可能失效，调用方不得缓存或修改。
    [[nodiscard]]
    inline auto native_environment() noexcept -> char* const*
    {
#if defined(__APPLE__)
        return *_NSGetEnviron();
#else
        return ::environ;
#endif
    }
#endif

    /**
     * @brief 当前进程环境块的条目列表，每条是"名字=值"形式的原文，含以
     *        等号开头的隐藏条目。
     *
     * @internal
     * Windows 分支取到的环境块由带删除器的拥有型指针持有，条目逐个拷进
     * 列表后随作用域交还；取不到时返回空列表。非 Windows 分支遍历运行
     * 库的环境块全局变量，按字节拓宽（口径同 widen_utf8）。
     */
    [[nodiscard]]
    inline auto environment_entries_wide() -> std::vector<std::wstring>
    {
#if defined(_WIN32)
        const auto block =
            handle::OwnedPtr<wchar_t, handle::EnvBlockDeleter>::adopt(
                ::GetEnvironmentStringsW());
        if (!block)
        {
            return {};
        }
        std::vector<std::wstring> entries;
        for (const wchar_t* entry = block.get(); *entry != L'\0';
             entry += std::wcslen(entry) + 1)
        {
            entries.emplace_back(entry);
        }
        return entries;
#else
        std::vector<std::wstring> entries;
        for (auto entry = native_environment();
             entry != nullptr && *entry != nullptr;
             ++entry)
        {
            entries.push_back(widen_utf8(*entry));
        }
        return entries;
#endif
    }

    /**
     * @brief 用户的家目录（Windows 读 USERPROFILE，其余平台读 HOME）。
     *
     * 两个变量都未设置时返回空路径——调用方报告可操作的错误，而不是猜测
     * 一个回退位置。
     */
    [[nodiscard]]
    inline auto home_directory() -> std::filesystem::path
    {
#if defined(_WIN32)
        if (const auto env = cg::util::cstd::get_env("USERPROFILE"))
        {
            return std::filesystem::path{*env};
        }
#else
        if (const auto env = cg::util::cstd::get_env("HOME"))
        {
            return std::filesystem::path{*env};
        }
#endif
        return {};
    }

} // namespace cg::util::platform
