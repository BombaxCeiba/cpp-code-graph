module;
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

/**
 * @module cg.clang.loader
 *
 * @brief LLVM 引擎库的运行时加载（按数据库解析的世界观）：
 * ccg 永不对 libclang 做链接期依赖。
 *
 * 本模块持有动态库加载的全部平台 API 与引擎 PATH 解析链；cg.clang.capi
 * 持有由本模块填充的 clang-c 符号表。项目中其他任何地方不得接触加载器
 * 平台 API。打开的库一律由 Library 对象持有，卸载只经 cg.util.handle 的
 * 动态库删除器发生；取库失败时系统分配的错误消息缓冲由带删除器的
 * 拥有型指针持有。
 *
 * @internal
 * 解析优先级（既定设计）：数据库的 llvm-path 配置，其次 $CCG_LLVM_ROOT，
 * 最后从 PATH 上的 clang 驱动器发现。显式根可以是库文件本身或安装前缀。
 * 优先看前缀本身（PATH 发现时为驱动器旁），再按安装布局清单查找。
 * 解析不到东西的根是可行动的硬错误，绝不静默落到另一个引擎。
 * 全局模块片段说明：Windows 用
 * LoadLibraryExW/GetProcAddress/GetModuleHandleW，POSIX 用 dlopen/dlsym。
 * 卸载调用（FreeLibrary/dlclose）只出现在 cg.util.handle 的删除器里。两分支都已
 * 实现（跨平台要求），宏与 C 声明绝不穿越模块边界，故 include 置于全局
 * 模块片段。
 */
export module cg.clang.loader;

import std;
import cg.util;
import cg.util.cstd;

export namespace cg::clang::dylib
{

    /**
     * @brief 一个已打开的动态库句柄的拥有者：析构时卸载库。
     *
     * @internal
     * 只能移动，移动构造、移动赋值与析构都由成员（带删除器的拥有型指针）
     * 给出：被移动走的对象不持有库，析构不做任何事，所以三者都不抛。
     * 移动赋值先卸载自己原有的库再接管对方的，自己赋给自己保持原样。
     * 卸载库的平台调用只出现在通用句柄单元的删除器里，本类不直接调它。
     * 系统接口经出参交回库句柄时（按模块名取已装载库的句柄），先默认
     * 构造出空的拥有者，再把 release_and_get_address_of 交出的地址交给
     * 它。按设计要常驻到进程退出的库，在装载成功之后经 release 交出去
     * （见 cg.clang.capi.api 的引擎状态），此后本对象不再管它。
     */
    class Library
    {
    public:
        /** @brief 不持有库。 */
        Library() = default;

        Library(const Library&) = delete;
        auto operator=(const Library&) -> Library& = delete;
        Library(Library&&) noexcept = default;
        auto operator=(Library&&) noexcept -> Library& = default;
        ~Library() = default;

        /** @brief 接管一个已经打开的库；空指针表示没有库，对象保持为空。 */
        [[nodiscard]]
        static auto adopt(void* library) noexcept -> Library
        {
            return Library{Handle::adopt(library)};
        }

        /** @brief 库句柄的原生值，只供传给符号解析；不持有库时是空值。 */
        [[nodiscard]]
        auto get() const noexcept -> void*
        {
            return library_.get();
        }

        /**
         * @brief 交出所有权：返回库句柄的原生值，此后本对象不再持有它，
         *        析构也不会卸载它。
         */
        [[nodiscard]]
        auto release() noexcept -> void*
        {
            return library_.release();
        }

        /**
         * @brief 交出内部指针的地址，供系统接口把库句柄写进来；先卸载
         *        已持有的库。
         */
        [[nodiscard]]
        auto release_and_get_address_of() noexcept -> void**
        {
            return library_.release_and_get_address_of();
        }

    private:
        /** @brief 库句柄的拥有者；卸载库的调用只在它的删除器里。 */
        using Handle =
            cg::util::handle::OwnedPtr<void, cg::util::handle::ModuleDeleter>;

        explicit Library(Handle library) noexcept : library_{std::move(library)}
        {
        }

        Handle library_;
    };

    /**
     * @brief 按 UTF-8 路径打开共享库。
     *
     * @internal
     * Windows 用 LOAD_WITH_ALTERED_SEARCH_PATH：引擎自身的目录解析其依赖
     * （引擎前缀绝不能静默绑定到另一工具链的 DLL）；POSIX 用 RTLD_NOW：
     * 缺失依赖在此处失败，而不是解析中途失败。失败时抛出携带平台错误
     * 文本的 std::runtime_error。
     */
    [[nodiscard]]
    auto open(const std::string& path) -> Library
    {
#if defined(_WIN32)
        auto    native = cg::util::platform::fs_path_from_utf8(path);
        HMODULE library = LoadLibraryExW(
            native.make_preferred().c_str(),
            nullptr,
            LOAD_WITH_ALTERED_SEARCH_PATH);
        if (library == nullptr)
        {
            const DWORD err = GetLastError();
            namespace handle = cg::util::handle;
            handle::OwnedPtr<wchar_t, handle::LocalDeleter> message;
            // 系统分配的错误消息缓冲直接由拥有者接住：下面拼接错误文本
            // 的语句会分配内存，抛出时缓冲也随本作用域交还。
            const DWORD n = FormatMessageW(
                FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM
                    | FORMAT_MESSAGE_IGNORE_INSERTS,
                nullptr,
                err,
                0,
                reinterpret_cast<LPWSTR>(&message),
                0,
                nullptr);
            std::string text = std::format("Windows error {}", err);
            if (n != 0 && message)
            {
                std::string decoded = cg::util::platform::narrow_utf8(
                    std::wstring_view{message.get(), n});
                while (!decoded.empty()
                       && (decoded.back() == '\r' || decoded.back() == '\n'
                           || decoded.back() == ' '))
                {
                    decoded.pop_back();
                }
                if (!decoded.empty())
                {
                    text = std::format("{} ({})", decoded, err);
                }
            }
            throw std::runtime_error(
                std::format("cannot load LLVM engine '{}': {}", path, text));
        }
        return Library::adopt(reinterpret_cast<void*>(library));
#else
        void* library = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (library == nullptr)
        {
            const char* err = dlerror();
            throw std::runtime_error(
                std::format(
                    "cannot load LLVM engine '{}': {}",
                    path,
                    err != nullptr ? std::string{err}
                                   : std::string{"unknown"}));
        }
        return Library::adopt(library);
#endif
    }

    /** @brief 当前平台能否在不装载新库的前提下查询映射。 */
    inline constexpr bool can_query_mapping =
#if defined(_WIN32) || defined(RTLD_NOLOAD)
        true;
#else
        false;
#endif

    /** @brief 按与 open 相同的 UTF-8 路径查询映射，不保留额外引用。 */
    [[nodiscard]]
    auto is_mapped(const std::string& path) -> bool
    {
#if defined(_WIN32)
        auto native = cg::util::platform::fs_path_from_utf8(path);
        return GetModuleHandleW(native.make_preferred().c_str()) != nullptr;
#elif defined(RTLD_NOLOAD)
        // 命中时 dlopen 增加一次引用，离开作用域时由 Library 归还。
        const auto probe =
            Library::adopt(dlopen(path.c_str(), RTLD_NOW | RTLD_NOLOAD));
        return probe.get() != nullptr;
#else
        (void)path;
        throw std::logic_error("library mapping queries are unavailable");
#endif
    }

    /** @brief 解析 library 里的一个符号；库未导出该符号时返回 nullptr。 */
    [[nodiscard]]
    auto symbol(const Library& library, const char* name) -> void*
    {
        void* handle = library.get();
#if defined(_WIN32)
        return reinterpret_cast<void*>(
            GetProcAddress(reinterpret_cast<HMODULE>(handle), name));
#else
        (void)dlerror(); // 清掉陈旧状态，使命中可辨别
        return dlsym(handle, name);
#endif
    }

} // namespace cg::clang::dylib

export namespace cg::clang::engine
{

    /** @brief 按平台选择引擎文件名。 */
    inline constexpr std::string_view library_file_name =
#if defined(_WIN32)
        "libclang.dll"
#else
        "libclang.so"
#endif
        ;

    namespace detail
    {
        // 让下方的视图指向常驻数组，不能直接引用函数返回的临时数组。
        inline constexpr auto clangxx_name =
            cg::util::platform::executable_name("clang++");
        inline constexpr auto clang_name =
            cg::util::platform::executable_name("clang");
    }

    /** @brief 默认发现时逐 PATH 条目探测的驱动器可执行名。 */
    inline constexpr std::string_view discovery_driver_names[] = {
        detail::clangxx_name.data(),
        detail::clang_name.data()
    };

    // 库查找与从库反推驱动器共用这份清单。lib64 排在原有目录之后，
    // 避免改变已能找到引擎的安装所选用的库。
    inline constexpr std::string_view driver_subdir = "bin";
    inline constexpr std::string_view installation_subdirs[] = {
        driver_subdir,
        "lib",
        "lib64"};

    /**
     * @brief 项目中一切引擎失败消息共用的可行动解析提示。
     *
     * @internal 覆盖加载器、分发表加载与 CLI 错误三处。
     */
    [[nodiscard]]
    auto resolution_hint() -> std::string_view
    {
        return "The engine is resolved per database, in order: the llvm-path "
               "config (`ccg config set llvm-path <prefix-or-libclang-file>`; "
               "`ccg config unset llvm-path` restores default resolution), "
               "then the CCG_LLVM_ROOT environment variable, then the clang "
               "toolchain found on PATH (the library is looked up beside the "
               "clang++/clang driver, then in bin/, lib/ and lib64/ under its "
               "installation prefix). One database "
               "is parsed by exactly one engine - a missing engine is never "
               "silently replaced by another.";
    }

    namespace detail
    {

        [[nodiscard]]
        auto normalized(const std::filesystem::path& p) -> std::string
        {
            return cg::util::norm_path(
                cg::util::platform::fs_path_to_utf8(p.lexically_normal()));
        }

        // 工具链发现忽略 PATH 的空段，不隐式搜索当前工作目录。
        template <typename Probe>
        [[nodiscard]]
        auto first_on_path(std::string_view paths, Probe&& probe) -> std::string
        {
            std::string hit;
            cg::util::platform::for_each_path_entry(
                paths,
                [&](std::string_view entry)
                {
                    if (!entry.empty())
                    {
                        hit =
                            probe(cg::util::platform::fs_path_from_utf8(entry));
                    }
                    return !hit.empty();
                });
            return hit;
        }

        [[nodiscard]]
        auto tool_on_path(std::string_view paths, std::string_view name)
            -> std::string
        {
            return first_on_path(
                paths,
                [&](const std::filesystem::path& dir)
                {
                    std::error_code ec;
                    const auto      candidate = dir / name;
                    return std::filesystem::is_regular_file(candidate, ec)
                               ? normalized(candidate)
                               : std::string{};
                });
        }

        /**
         * @brief 先探测指定目录，再按安装前缀下的子目录顺序查找。
         * 显式配置优先看前缀根，PATH 发现优先看驱动器所在目录。
         */
        [[nodiscard]]
        auto library_near(
            const std::filesystem::path& first,
            const std::filesystem::path& prefix) -> std::string
        {
            namespace fs = std::filesystem;
            std::error_code ec;
            const fs::path  beside = first / library_file_name;
            if (fs::is_regular_file(beside, ec))
            {
                return normalized(beside);
            }
            for (const auto sub : installation_subdirs)
            {
                const fs::path candidate = prefix / sub / library_file_name;
                if (candidate != beside && fs::is_regular_file(candidate, ec))
                {
                    return normalized(candidate);
                }
            }
            return {};
        }

    } // namespace detail

    /**
     * @brief 纯净可测的解析核心。
     *
     * configured（数据库的 llvm-path，或代表它的会话覆盖）优先，其次
     * env_root（$CCG_LLVM_ROOT），最后对 path_env（$PATH）做发现。返回
     * 规范化的库路径；给定根解析不到或完全无根可解析时抛出携带可行动
     * 消息的 std::runtime_error。
     *
     * @internal
     * PATH 上的第一个 clang 驱动器就是唯一的工具链：其根没有引擎库时解析
     * 直接失败，而不尝试下一个 PATH 条目（确定性世界观，绝不静默换引擎）。
     * 默认发现的细节：PATH 条目合法地可以以分隔符或点结尾
     * （"`<toolchain>`/bin/"、"`<toolchain>`/bin/."），须先折叠——
     * parent_path() 会保留空的末尾元素，未修剪的 "`<toolchain>`/bin/" 会把
     * 工具链根推导成 "`<toolchain>`/bin" 自身，随后的驱动器旁探测会找进
     * bin/bin，漏掉合法的驱动器旁布局。
     */
    [[nodiscard]]
    auto resolve_library_from(
        const std::string& configured,
        const std::string& env_root,
        const std::string& path_env) -> std::string
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        for (const std::string& root : {configured, env_root})
        {
            if (root.empty())
            {
                continue;
            }
            const auto base = cg::util::platform::fs_path_from_utf8(root);
            if (fs::is_regular_file(base, ec))
            {
                return detail::normalized(base);
            }
            const std::string hit = detail::library_near(base, base);
            if (hit.empty())
            {
                throw std::runtime_error(
                    std::format(
                        "LLVM engine resolution failed for '{}': no {} in the "
                        "specified directory or its installation subdirectories. {}",
                        root,
                        library_file_name,
                        resolution_hint()));
            }
            return hit;
        }

        const auto resolved = detail::first_on_path(
            path_env,
            [&](fs::path dir) -> std::string
            {
                dir = dir.lexically_normal();
                while (!dir.empty() && dir != dir.root_path()
                       && dir.filename().empty())
                {
                    dir = dir.parent_path();
                }
                if (dir.empty())
                {
                    return {};
                }
                for (const std::string_view name : discovery_driver_names)
                {
                    const fs::path driver = dir / name;
                    if (!fs::is_regular_file(driver, ec))
                    {
                        continue;
                    }
                    const auto hit =
                        detail::library_near(dir, dir.parent_path());
                    if (!hit.empty())
                    {
                        return hit;
                    }
                    throw std::runtime_error(
                        std::format(
                            "the clang driver '{}' found on PATH provides no {} "
                            "beside it or under its installation prefix. {}",
                            cg::util::platform::fs_path_to_utf8(driver),
                            library_file_name,
                            resolution_hint()));
                }
                return {};
            });
        if (!resolved.empty())
        {
            return resolved;
        }
        std::string message =
            "no usable LLVM engine found (nothing configured and no clang++/"
            "clang on PATH). ";
        message += resolution_hint();
        throw std::runtime_error(message);
    }

    /// C 运行库在 Windows 上按系统代码页返回路径。发现链统一接收 UTF-8。
    [[nodiscard]]
    auto path_environment(const char* name) -> std::string
    {
        if (const auto value = cg::util::cstd::get_env(name))
        {
            return cg::util::platform::native_to_utf8(*value);
        }
        return {};
    }

    /** @brief 进程侧包装：实时读取 $CCG_LLVM_ROOT 与 $PATH。 */
    [[nodiscard]]
    auto resolve_library(const std::string& configured) -> std::string
    {
        return resolve_library_from(
            configured,
            path_environment("CCG_LLVM_ROOT"),
            path_environment("PATH"));
    }

} // namespace cg::clang::engine
