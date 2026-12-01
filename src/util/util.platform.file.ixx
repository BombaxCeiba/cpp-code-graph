module;
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstdlib>
#if defined(__APPLE__)
#include <crt_extern.h>
#include <mach-o/dyld.h>
#endif
#endif

/**
 * @module cg.util.platform.file
 *
 * @brief 文件系统操作：扩展长度路径、元数据、原子替换与原子写、只读内存映射、跨
 *        进程文件锁、目录压缩。
 */
export module cg.util.platform.file;

import std;
import cg.util.cstd;
import cg.util.handle;
import cg.util.platform.process;

export namespace cg::util::platform
{

    namespace detail
    {

#if defined(_WIN32)
        /**
         * @brief Win32 扩展长度路径（`\\?\` / `\\?\UNC\` 前缀）。
         *
         * @internal `\\?\` 关闭 Win32 路径规范化，因此必须先绝对化并把正斜杠
         * 换成反斜杠；它绕过 MAX_PATH（260），长 tmp 清理与长目标重命名都
         * 需要。仅用于 Win32 API（CreateFileW/MoveFileExW/DeleteFileW），
         * CRT 的文件流仍受自身限制。
         */
        [[nodiscard]]
        inline auto extended_win_path(const std::filesystem::path& p)
            -> std::wstring
        {
            std::error_code       ec;
            std::filesystem::path abs = std::filesystem::absolute(p, ec);
            if (ec)
            {
                abs = p;
            }
            std::wstring native = abs.wstring();
            for (wchar_t& c : native)
            {
                if (c == L'/')
                {
                    c = L'\\';
                }
            }
            if (native.starts_with(L"\\\\?\\"))
            {
                return native;
            }
            if (native.starts_with(L"\\\\"))
            {
                return std::format(L"\\\\?\\UNC\\{}", native.substr(2));
            }
            return std::format(L"\\\\?\\{}", native);
        }
#endif

    } // namespace detail

    /**
     * @brief 带路径段边界的根列表判定：文件等于某根，或在其下（整段
     *        目录前缀），即为真。
     *
     * @internal 段边界规则与编译数据库的根过滤同语义：根不得匹配仅共享
     *           字面前缀的更长姊妹路径（根 "src" 不含 "srcx/abc.cpp"），
     *           分隔符落在根尾或其紧后一个字符。空根跳过（不把空串当
     *           万能根）；空文件恒假。纯文本判定，不碰文件系统。
     */
    [[nodiscard]]
    inline auto path_under_roots(
        const std::string&              file,
        const std::vector<std::string>& roots) -> bool
    {
        if (file.empty())
        {
            return false;
        }
        for (const std::string& root : roots)
        {
            if (root.empty())
            {
                continue;
            }
            if (file == root)
            {
                return true;
            }
            if (file.starts_with(root)
                && (root.back() == '/' || file[root.size()] == '/'))
            {
                return true;
            }
        }
        return false;
    }

    /**
     * @brief 删除单个文件（失败静默）；Windows 上走扩展长度路径。
     *
     * @internal 供原子写/缓存的失败路径清理 tmp：普通 `std::filesystem::
     * remove` 在超过 MAX_PATH 的路径上会失败并留下垃圾；DeleteFileW +
     * `\\?\` 前缀不受该限制。
     */
    inline void remove_file(const std::filesystem::path& p)
    {
#if defined(_WIN32)
        if (DeleteFileW(detail::extended_win_path(p).c_str()) != 0)
        {
            return;
        }
#endif
        std::error_code ec;
        std::filesystem::remove(p, ec);
    }

    /**
     * @brief 文件元数据（修改时间计数值与字节数；ok=false 表示读不到
     *        或目标是目录）。
     *
     * @internal mtime_ticks 的纪元随平台实现（Windows 为 FILETIME 的
     * 100ns 计数），只做同平台缓存指纹自比较，不做跨平台换算。
     */
    struct FileMeta
    {
        bool         ok{};
        std::int64_t mtime_ticks{};
        std::int64_t size_bytes{};
    };

    /**
     * @brief 读文件元数据（失败 ok=false）；Windows 上走扩展长度路径。
     *
     * @internal 与写侧（remove_file 等）同规则：模块缓存目录叠加构建树
     * 后可能超 MAX_PATH，此时 MSVC STL 的属性查询虽吃 `\\?\` 前缀、
     * libc++ 侧却落 CRT stat 不认前缀——统一改 GetFileAttributesExW，
     * 双工具链对超长路径行为一致（pcm 写成功而尺寸读回失败的误报即出
     * 在此）。
     */
    [[nodiscard]]
    inline auto file_meta(const std::filesystem::path& p) -> FileMeta
    {
#if defined(_WIN32)
        WIN32_FILE_ATTRIBUTE_DATA data{};
        if (GetFileAttributesExW(
                detail::extended_win_path(p).c_str(),
                GetFileExInfoStandard,
                &data)
            == 0)
        {
            return {};
        }
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        {
            return {};
        }
        ULARGE_INTEGER ticks{};
        ticks.LowPart = data.ftLastWriteTime.dwLowDateTime;
        ticks.HighPart = data.ftLastWriteTime.dwHighDateTime;
        return FileMeta{
            .ok = true,
            .mtime_ticks = static_cast<std::int64_t>(ticks.QuadPart),
            .size_bytes = (static_cast<std::int64_t>(data.nFileSizeHigh) << 32)
                          | static_cast<std::int64_t>(data.nFileSizeLow)};
#else
        std::error_code ec;
        const auto      mtime = std::filesystem::last_write_time(p, ec);
        if (ec)
        {
            return {};
        }
        const auto size = std::filesystem::file_size(p, ec);
        if (ec)
        {
            return {};
        }
        return FileMeta{
            .ok = true,
            .mtime_ticks =
                static_cast<std::int64_t>(mtime.time_since_epoch().count()),
            .size_bytes = static_cast<std::int64_t>(size)};
#endif
    }

    /**
     * @brief 与 final 同目录的唯一临时文件名 `<final>.<nonce>.tmp`。
     *
     * @internal 并发写者绝不共用固定 tmp 名（旧 PCH 清单的
     * `manifest.json.tmp` 会互踩）。nonce 取自 make_nonce（仓内唯一配方）；
     * 同目录保证随后的原子替换不跨卷。名字保持 12 位十六进制（约 17 字符），
     * 使常见深路径下的 tmp 仍低于 MAX_PATH——超长路径由 Win32 扩展长度前缀
     * 兜底，但不该让 tmp 主动变长。
     */
    [[nodiscard]]
    inline auto unique_temp_path(const std::filesystem::path& final_path)
        -> std::filesystem::path
    {
        std::filesystem::path tmp = final_path;
        // 12 位十六进制已含 pid（nonce 的 bit32-47）与进程内单调计数；
        // 刻意不用 16 位 + pid 文本，避免 tmp 自身把路径推过 MAX_PATH。
        tmp += std::format(".{:012x}.tmp", make_nonce() & 0xFFFFFFFFFFFFULL);
        return tmp;
    }

    /**
     * @brief 原子地把 tmp 替换到 final；失败时**保留旧 final**。
     *
     * 绝不先删除目标：Windows 上先删后换的窗口会让并发读者看到缺失。
     * Linux 用 rename(2)。Windows 首选 FileRenameInfoEx(22) +
     * REPLACE_IF_EXISTS|POSIX_SEMANTICS（目标被以 FILE_SHARE_DELETE 打开时
     * 仍可替换；旧 mmap 持有者继续读旧字节），失败回退
     * MoveFileExW(MOVEFILE_REPLACE_EXISTING)；两者都失败即返回 false，
     * 旧文件原样保留。
     *
     * @return true 表示 final 现在是 tmp 的字节；false 表示未做任何改变。
     */
    [[nodiscard]]
    inline auto atomic_replace(
        const std::filesystem::path& tmp,
        const std::filesystem::path& final_path) -> bool
    {
#if defined(_WIN32)
        // 本地布局与 FILE_RENAME_INFO 一致：Flags 联合、RootDirectory、
        // FileNameLength、尾随文件名。
        struct RenameInfo
        {
            DWORD  flags;
            HANDLE root_directory;
            DWORD  file_name_length;
            WCHAR  file_name[1];
        };
        constexpr DWORD replace_if_exists = 0x00000001;
        constexpr DWORD posix_semantics = 0x00000002;
        constexpr auto  file_rename_info_ex =
            static_cast<FILE_INFO_BY_HANDLE_CLASS>(22);

        // 扩展长度前缀：重命名目标常比 tmp 更长，且两者都可能越过
        // MAX_PATH；Win32 API 认 `\\?\`，CRT 不认。
        const std::wstring tmp_native = detail::extended_win_path(tmp);
        const std::wstring target_native =
            detail::extended_win_path(final_path);

        handle::Owned source = handle::Owned::adopt_file(CreateFileW(
            tmp_native.c_str(),
            DELETE | SYNCHRONIZE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr));
        if (source.valid())
        {
            // sizeof 已含 file_name[1] 与尾部填充；额外字符数为
            // target_native.size()（再加结尾 NUL 也在尾部填充内）。
            const std::size_t bytes =
                sizeof(RenameInfo) + target_native.size() * sizeof(WCHAR);
            std::vector<std::byte> storage(bytes);
            auto* info = reinterpret_cast<RenameInfo*>(storage.data());
            info->flags = replace_if_exists | posix_semantics;
            info->root_directory = nullptr;
            info->file_name_length =
                static_cast<DWORD>(target_native.size() * sizeof(WCHAR));
            std::copy(
                target_native.begin(),
                target_native.end(),
                info->file_name);
            info->file_name[target_native.size()] = L'\0';
            const BOOL renamed = SetFileInformationByHandle(
                source.get(),
                file_rename_info_ex,
                info,
                static_cast<DWORD>(bytes));
            if (renamed != 0)
            {
                return true;
            }
        }
        // 回退：先关掉 tmp 的句柄再改名（与首选路径的先后一致）。目标
        // 被打开且不允许删除时这里同样失败——返回 false 并保留旧文件，
        // 由调用方清理 tmp。
        source.reset();
        return MoveFileExW(
                   tmp_native.c_str(),
                   target_native.c_str(),
                   MOVEFILE_REPLACE_EXISTING)
               != 0;
#else
        return std::rename(tmp.c_str(), final_path.c_str()) == 0;
#endif
    }

    /**
     * @brief 完整字节序列化后经唯一 tmp 原子替换 final。
     *
     * 写 tmp 失败、或替换失败时删除 tmp 并返回 false；旧 final 保留。
     */
    [[nodiscard]]
    inline auto atomic_write_file(
        const std::filesystem::path& final_path,
        std::string_view             bytes) -> bool
    {
        const std::filesystem::path tmp = unique_temp_path(final_path);
#if defined(_WIN32)
        // 用 CreateFileW + 扩展长度路径写 tmp：std::ofstream 走 CRT，
        // 路径超过 MAX_PATH 时会在写入阶段就失败，原子替换根本没机会发生。
        handle::Owned file = handle::Owned::adopt_file(CreateFileW(
            detail::extended_win_path(tmp).c_str(),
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
        bool        ok = true;
        std::size_t offset = 0;
        while (offset < bytes.size())
        {
            const DWORD chunk = static_cast<DWORD>(
                std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
            DWORD written = 0;
            if (WriteFile(
                    file.get(),
                    bytes.data() + offset,
                    chunk,
                    &written,
                    nullptr)
                    == 0
                || written != chunk)
            {
                ok = false;
                break;
            }
            offset += chunk;
        }
        // 必须先关句柄再善后：失败分支要删临时文件，而句柄是零共享打开
        // 的，开着的时候删不掉。
        file.reset();
        if (!ok)
        {
            remove_file(tmp);
            return false;
        }
#else
        {
            std::ofstream out{tmp, std::ios::binary | std::ios::trunc};
            if (!out)
            {
                return false;
            }
            out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            out.flush();
            if (!out)
            {
                out.close();
                remove_file(tmp);
                return false;
            }
        }
#endif
        if (!atomic_replace(tmp, final_path))
        {
            remove_file(tmp);
            return false;
        }
        return true;
    }

    /**
     * @brief 常规文件的只读内存映射（RAII，move-only）。
     *
     * 映射建立后经 bytes() 以只读字节视图随机访问；与写者的并发安全由
     * tmp+rename 原子替换协议背书（替换发生时旧映射继续读旧字节，见
     * atomic_replace 的注释），本类不做任何额外协调。
     *
     * @internal Windows：CreateFileW(FILE_SHARE_READ|WRITE|DELETE 共享打开，
     *           防止与并发写者的 tmp 写入互斥失败）+ CreateFileMappingW
     *           (PAGE_READONLY) + MapViewOfFile(FILE_MAP_READ)；POSIX：
     *           open(O_RDONLY) + mmap(PROT_READ, MAP_PRIVATE)。空文件不建
     *           映射（MapViewOfFile 对零长度失败），bytes() 恒可安全调用。
     *           文件句柄、映射句柄与视图都由拥有型对象持有：构造函数每
     *           取到一步就交给局部拥有者，全部建成才转移给成员，中途失
     *           败的对象不持有任何句柄，回滚由局部拥有者的析构完成；析
     *           构、移动构造与移动赋值因此都是默认的。
     */
    class ReadOnlyMap
    {
    public:
        ReadOnlyMap() = default;

        /** @brief 映射视图的拥有者；析构时解除映射。 */
        using View = handle::OwnedPtr<void, handle::ViewDeleter>;

        /** @brief 打开并映射整个文件；任何一步失败则对象保持空（valid 假）。 */
        explicit ReadOnlyMap(const std::filesystem::path& path)
        {
#if defined(_WIN32)
            handle::Owned file = handle::Owned::adopt_file(CreateFileW(
                detail::extended_win_path(path).c_str(),
                GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL,
                nullptr));
            if (!file.valid())
            {
                return;
            }
            LARGE_INTEGER size{};
            if (GetFileSizeEx(file.get(), &size) == 0 || size.QuadPart <= 0)
            {
                return;
            }
            handle::Owned mapping = handle::Owned::adopt(CreateFileMappingW(
                file.get(),
                nullptr,
                PAGE_READONLY,
                0,
                0,
                nullptr));
            if (!mapping.valid())
            {
                return;
            }
            View view = View::adopt(MapViewOfFile(
                mapping.get(),
                FILE_MAP_READ,
                0,
                0,
                static_cast<std::size_t>(size.QuadPart)));
            if (!view)
            {
                return;
            }
            size_ = static_cast<std::size_t>(size.QuadPart);
            file_ = std::move(file);
            mapping_ = std::move(mapping);
            view_ = std::move(view);
#else
            handle::Owned file =
                handle::Owned::adopt(::open(path.c_str(), O_RDONLY));
            if (!file.valid())
            {
                return;
            }
            struct stat st{};
            if (::fstat(file.get(), &st) != 0 || st.st_size <= 0)
            {
                return;
            }
            const auto  size = static_cast<std::size_t>(st.st_size);
            void* const raw =
                ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, file.get(), 0);
            if (raw == MAP_FAILED)
            {
                return;
            }
            View view = View::adopt(raw, handle::ViewDeleter{.size = size});
            size_ = size;
            file_ = std::move(file);
            view_ = std::move(view);
#endif
        }

        ~ReadOnlyMap() = default;
        ReadOnlyMap(const ReadOnlyMap&) = delete;
        ReadOnlyMap& operator=(const ReadOnlyMap&) = delete;

        ReadOnlyMap(ReadOnlyMap&&) noexcept = default;
        ReadOnlyMap& operator=(ReadOnlyMap&&) noexcept = default;

        /** @brief 映射是否有效（空文件或打开失败时假）。 */
        [[nodiscard]]
        bool valid() const noexcept
        {
            return view_.valid();
        }

        /** @brief 映射字节（valid 假时空视图）。 */
        [[nodiscard]]
        auto bytes() const noexcept -> std::span<const std::byte>
        {
            return {static_cast<const std::byte*>(view_.get()), size_};
        }

    private:
        /** @brief 成员按文件、映射、视图的次序声明：析构次序相反，解除
         *          映射先于关映射、关文件。 */
        handle::Owned file_;
#if defined(_WIN32)
        handle::Owned mapping_;
#endif
        View        view_;
        std::size_t size_ = 0;
    };

    /**
     * @brief 跨进程独占锁的 RAII 句柄（move-only）。
     *
     * @internal
     * 锁文件的存在即被占用；持有者进程死亡时操作系统关闭句柄，锁文件
     * 成为可回收的孤儿（由 `try_acquire_file_lock` 的 pid 探活识别）。
     * 析构关闭句柄后删除锁文件——只在确实持有时删，故不会误删新持有者
     * 的锁（新持有者只有在旧文件被 unlink 后才可能 CREATE_NEW 成功）。
     * 是否持有只看句柄成员：路径与句柄在创建函数末尾一前一后就位，任
     * 一步抛出都由局部拥有者关掉句柄，所以「创建成功即持有」成立，不
     * 另设持有标记。路径成员存的是已转换好的原生路径，释放函数因此
     * 不分配内存。
     */
    class FileLock
    {
    public:
        FileLock() = default;
        ~FileLock() { release(); }
        FileLock(const FileLock&) = delete;
        FileLock& operator=(const FileLock&) = delete;
        FileLock(FileLock&& other) noexcept
            : path_(std::move(other.path_)), handle_(std::move(other.handle_))
        {
            other.path_.clear();
        }
        FileLock& operator=(FileLock&& other) noexcept
        {
            if (this != &other)
            {
                release();
                path_ = std::move(other.path_);
                handle_ = std::move(other.handle_);
                other.path_.clear();
            }
            return *this;
        }

        /** @brief 是否持有锁（创建了锁文件且句柄仍开着）。 */
        [[nodiscard]]
        auto held() const noexcept -> bool
        {
            return handle_.valid();
        }

        /** @brief 释放锁：先关句柄，再删锁文件；不抛、不分配。 */
        void release() noexcept
        {
            // 先关句柄再删文件：Windows 上句柄以零共享模式打开，开着时
            // 删不掉。
            handle_.reset();
            if (!path_.empty())
            {
#if defined(_WIN32)
                (void)DeleteFileW(path_.c_str());
#else
                (void)::unlink(path_.c_str());
#endif
                path_.clear();
            }
        }

    private:
        friend auto try_acquire_file_lock(
            const std::filesystem::path&,
            std::string_view,
            std::int64_t) -> FileLock;

        /// 原子创建锁文件并写入持有者三行内容（O_EXCL / CREATE_NEW：
        /// 并发争抢恰有一个赢家）；已存在时返回 false 且本对象不变。
        bool create_exclusive(
            const std::filesystem::path& lock_path,
            const std::string&           content)
        {
#if defined(_WIN32)
            std::wstring  native = detail::extended_win_path(lock_path);
            handle::Owned handle = handle::Owned::adopt_file(CreateFileW(
                native.c_str(),
                GENERIC_READ | GENERIC_WRITE,
                0,
                nullptr,
                CREATE_NEW,
                FILE_ATTRIBUTE_NORMAL,
                nullptr));
#else
            std::string   native = lock_path.native();
            handle::Owned handle = handle::Owned::adopt(
                ::open(native.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0600));
#endif
            if (!handle.valid())
            {
                return false;
            }
#if defined(_WIN32)
            DWORD written = 0;
            (void)WriteFile(
                handle.get(),
                content.data(),
                static_cast<DWORD>(content.size()),
                &written,
                nullptr);
#else
            (void)::write(handle.get(), content.data(), content.size());
#endif
            // 先记路径（可能分配内存，此时句柄仍归局部拥有者，抛出就随
            // 它关闭），最后把句柄转移给成员：两个成员要么同时就位，
            // 要么都不动。
            path_ = std::move(native);
            handle_ = std::move(handle);
            return true;
        }

#if defined(_WIN32)
        /** @brief 锁文件的原生路径：已转换的扩展长度路径，删除时直接
         *          用，不再分配。 */
        using NativePath = std::wstring;
#else
        /** @brief 锁文件的原生路径。 */
        using NativePath = std::string;
#endif
        NativePath    path_;
        handle::Owned handle_;
    };

    /**
     * @brief 非阻塞地获取 `lock_path` 上的跨进程独占锁。
     *
     * @internal
     * 调用方自己保证写者不取这把锁（它只保护"同一时刻只有一个消费者"的
     * 互斥），所以失败路径必须即时返回空句柄。创建是原子的 O_EXCL /
     * CREATE_NEW：并发争抢恰有一个赢家。
     *
     * 孤儿回收：读到的 pid 仍存活则不回收；pid 已死、pid 缺失但时间戳
     * 超龄，或 pid 与时间戳都无法解析且锁文件 mtime 比 `stale_ms` 更老，
     * 才 unlink 后重试一次——两个回收者同时 unlink 时仍只有一个能
     * CREATE_NEW 成功。Windows 上另一个进程以 `dwShareMode = 0` 持有时，
     * 读取本身失败 = 被占，同样不回收；反之读取成功且内容为空则证明创建者
     * 已死（崩溃落在 CREATE_NEW 与首次 WriteFile 之间），必须立即回收。
     */
    [[nodiscard]]
    inline auto try_acquire_file_lock(
        const std::filesystem::path& lock_path,
        std::string_view             token,
        std::int64_t                 stale_ms) -> FileLock
    {
        const std::string content = std::format(
            "{}\n{}\n{}",
            current_pid(),
            cg::util::cstd::epoch_ms(),
            token);

        FileLock lock;
        if (lock.create_exclusive(lock_path, content))
        {
            return lock;
        }

        // 已存在：读 pid/时间戳，判定是否可回收。
        std::int64_t pid = 0;
        std::int64_t stamp = 0;
        bool         readable = false;
        {
#if defined(_WIN32)
            std::ifstream in{
                std::filesystem::path{detail::extended_win_path(lock_path)},
                std::ios::binary};
#else
            std::ifstream in{lock_path, std::ios::binary};
#endif
            if (in)
            {
                std::string line;
                if (std::getline(in, line))
                {
                    try
                    {
                        pid = std::stoll(line);
                    }
                    catch (...)
                    {
                        pid = 0;
                    }
                }
                if (std::getline(in, line))
                {
                    try
                    {
                        stamp = std::stoll(line);
                    }
                    catch (...)
                    {
                        stamp = 0;
                    }
                }
                readable = true;
            }
        }
        if (!readable)
        {
            return lock; // 共享冲突/不可读：按被占处理，绝不误抢
        }
        bool reclaim = false;
        if (pid > 0)
        {
            reclaim = !process_alive(pid);
        }
        else if (stamp > 0)
        {
            reclaim = cg::util::cstd::epoch_ms() - stamp > stale_ms;
        }
        else
        {
            // pid 与时间戳都无法解析（空文件或半写）：没有任何内部时间
            // 线索，只能用文件本身的时间兜底。崩溃可能恰好落在 CREATE_NEW
            // 与首次 WriteFile 之间，这道兜底决定锁会不会永久卡住。
#if defined(_WIN32)
            // 创建者以 dwShareMode = 0 打开且写完才关闭；本次读取既然成功，
            // 创建者已不在（活着的持有者会让上面的 ifstream 打开失败并按
            // “被占”提前返回），空锁就是崩溃残留，立即回收。
            reclaim = true;
#else
            // POSIX 的 create 与 write 之间没有共享屏障，另开进程可能读到
            // 尚未落笔的空窗口；仍按 mtime + stale_ms 保守判定。
            std::error_code mtime_ec;
            const auto      mtime =
                std::filesystem::last_write_time(lock_path, mtime_ec);
            if (!mtime_ec)
            {
                const auto age =
                    std::filesystem::file_time_type::clock::now() - mtime;
                reclaim = age > std::chrono::milliseconds{stale_ms};
            }
#endif
        }
        if (!reclaim)
        {
            return lock;
        }
#if defined(_WIN32)
        (void)DeleteFileW(detail::extended_win_path(lock_path).c_str());
#else
        (void)::unlink(lock_path.native().c_str());
#endif
        (void)lock.create_exclusive(lock_path, content);
        return lock;
    }

    /**
     * @brief 只读探测：lock_path 上的文件锁是否被一个存活进程持有。
     *
     * 与 try_acquire_file_lock 同一套判活规则，但绝不创建锁文件——供"想
     * 知道别人是否在跑、自己不参赛"的调用方使用（例如采集联动方在派生
     * 采集进程前探测互斥，而真正的锁由采集执行方获取）。
     *
     * @return 锁不存在时 false；pid 仍存活时 true；pid 已死或锁内容无法
     *         解析且按时间戳/文件年龄超龄时，顺手回收（删除后返回 false）；
     *         Windows 下读取因共享冲突失败（活持有者以零共享模式打开）时
     *         按被占处理返回 true。
     */
    [[nodiscard]]
    inline auto file_lock_held_by_live_process(
        const std::filesystem::path& lock_path,
        std::int64_t                 stale_ms) -> bool
    {
        std::error_code ec;
        if (!std::filesystem::exists(lock_path, ec) || ec)
        {
            return false;
        }
        std::int64_t pid = 0;
        std::int64_t stamp = 0;
        bool         readable = false;
        {
#if defined(_WIN32)
            std::ifstream in{
                std::filesystem::path{detail::extended_win_path(lock_path)},
                std::ios::binary};
#else
            std::ifstream in{lock_path, std::ios::binary};
#endif
            if (in)
            {
                std::string line;
                if (std::getline(in, line))
                {
                    try
                    {
                        pid = std::stoll(line);
                    }
                    catch (...)
                    {
                        pid = 0;
                    }
                }
                if (std::getline(in, line))
                {
                    try
                    {
                        stamp = std::stoll(line);
                    }
                    catch (...)
                    {
                        stamp = 0;
                    }
                }
                readable = true;
            }
        }
        if (!readable)
        {
            return true; // 共享冲突/不可读：按被占处理，绝不误抢
        }
        bool reclaim = false;
        if (pid > 0)
        {
            reclaim = !process_alive(pid);
        }
        else if (stamp > 0)
        {
            reclaim = cg::util::cstd::epoch_ms() - stamp > stale_ms;
        }
        else
        {
#if defined(_WIN32)
            // 与 try_acquire_file_lock 同理：零共享模式下读取成功即证明
            // 创建者已死，空锁是崩溃残留，立即回收。
            reclaim = true;
#else
            std::error_code mtime_ec;
            const auto      mtime =
                std::filesystem::last_write_time(lock_path, mtime_ec);
            if (!mtime_ec)
            {
                const auto age =
                    std::filesystem::file_time_type::clock::now() - mtime;
                reclaim = age > std::chrono::milliseconds{stale_ms};
            }
#endif
        }
        if (!reclaim)
        {
            return true;
        }
#if defined(_WIN32)
        (void)DeleteFileW(detail::extended_win_path(lock_path).c_str());
#else
        (void)::unlink(lock_path.native().c_str());
#endif
        return false;
    }

    /**
     * @brief 对已存在的目录尽力开启 NTFS 压缩（调用点携带已规范化的
     *        路径文本）。
     *
     * 动机：BMI 缓存目录每份配置持有 30-40 MB 的 pcm 且压缩收益可观。
     * 每种失败都是静默无操作：压缩从不是正确性依赖，非 Windows 平台则
     * 什么都不做。
     *
     * @internal
     * Windows 分支：目录被打上 FSCTL_SET_COMPRESSION 标志前，卷必须先经
     * GetVolumeInformationW（FILE_FILE_COMPRESSION）声明支持压缩；此后
     * 创建的文件才会继承该标志。任意绝对路径的卷根就是其头三个字符
     * （"`<盘符>`:\"）；相对拼法无法探测。目录句柄需要
     * FILE_FLAG_BACKUP_SEMANTICS。NTFS 上实测（本机验证）：更窄的
     * 访问掩码（FILE_WRITE_DATA、+FILE_WRITE_ATTRIBUTES、+WRITE_DAC）对
     * 目录上的 FSCTL_SET_COMPRESSION 一律被拒以 ERROR_ACCESS_DENIED，而
     * 完整目录访问集成功——目录是 ccg 自己新建的缓存，请求完整访问没有
     * 代价。
     */
    inline void enable_dir_compression(const std::string& dir)
    {
#if defined(_WIN32)
        const std::wstring wide = std::filesystem::path{dir}.wstring();
        if (wide.size() < 3)
        {
            return;
        }
        DWORD              flags = 0;
        const std::wstring root = wide.substr(0, 3);
        if (!GetVolumeInformationW(
                root.c_str(),
                nullptr,
                0,
                nullptr,
                nullptr,
                &flags,
                nullptr,
                0))
        {
            return;
        }
        if ((flags & FILE_FILE_COMPRESSION) == 0)
        {
            return; // 文件系统不支持压缩（exFAT、ReFS、FAT32 等）
        }
        const handle::Owned handle = handle::Owned::adopt_file(CreateFileW(
            wide.c_str(),
            FILE_ALL_ACCESS,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS,
            nullptr));
        if (!handle.valid())
        {
            return;
        }
        constexpr USHORT format = COMPRESSION_FORMAT_DEFAULT;
        DWORD            returned = 0;
        (void)DeviceIoControl(
            handle.get(),
            FSCTL_SET_COMPRESSION,
            const_cast<USHORT*>(&format),
            sizeof(format),
            nullptr,
            0,
            &returned,
            nullptr);
#else
        (void)dir;
#endif
    }

} // namespace cg::util::platform
