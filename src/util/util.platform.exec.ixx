module;
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cerrno>
#include <csignal>
#if defined(__linux__)
#include <dirent.h>
#include <sys/syscall.h>
#endif
#if defined(__GLIBC_PREREQ) && defined(POSIX_SPAWN_SETSID)
// 定义 CCG_EXEC_NO_POSIX_SPAWN 可以在新的 glibc 上走 fork 那条路，
// 供测试两条路的差异。
#if __GLIBC_PREREQ(2, 34) && !defined(CCG_EXEC_NO_POSIX_SPAWN)
#define CCG_POSIX_SPAWN_CLOSEFROM
#endif
#endif
#endif

/**
 * @module cg.util.platform.exec
 *
 * @brief 子进程捕获：管道辅助、只捕获标准输出的执行、带超时的执行（临时文件重定
 *        向）。
 */
export module cg.util.platform.exec;

import std;
import cg.util.cstd;
import cg.util.handle;
import cg.util.platform.environment;

export namespace cg::util::platform
{
#if defined(_WIN32)
    /** @brief 按 CRT 规则拼接程序名和 UTF-8 参数。MSBuild 的预转义尾串
     *         已是命令行片段，必须原样追加。 */
    [[nodiscard]]
    inline auto windows_command_line(
        std::wstring_view            exe,
        std::span<const std::string> args,
        std::wstring_view            raw_tail = {}) -> std::wstring
    {
        std::wstring command = quote_for_command_line(exe);
        for (const auto& arg : args)
        {
            command += L' ';
            command += quote_for_command_line(widen_utf8(arg));
        }
        if (!raw_tail.empty())
        {
            command += L' ';
            command += raw_tail;
        }
        return command;
    }
#endif

    namespace detail
    {

        /**
         * @brief 一对管道端：读端与写端，各自是拥有型句柄。
         *
         * @internal
         * 子进程派生专用的小件。建管道的接口经两个出参交回裸句柄，建管
         * 道的函数一拿到就把两端交给拥有者；调用方从头到尾只接触拥有
         * 型对象，派生之后必须提前关闭的一端用显式复位。只能移动。
         */
        struct PipePair
        {
            handle::Owned read;
            handle::Owned write;

            /** @brief 两端都建成了。 */
            [[nodiscard]]
            auto valid() const noexcept -> bool
            {
                return read.valid() && write.valid();
            }
        };

#if defined(_WIN32)

        /**
         * @brief 建一对两端都可继承的管道；有一端没建成，两端都为空。
         *
         * @internal 不抛、不分配堆内存：子进程派生的热路径专用。
         */
        [[nodiscard]]
        inline auto make_pipe(SECURITY_ATTRIBUTES& inheritable) noexcept
            -> PipePair
        {
            HANDLE   raw_read = nullptr;
            HANDLE   raw_write = nullptr;
            PipePair pair;
            if (::CreatePipe(&raw_read, &raw_write, &inheritable, 0) != 0)
            {
                pair.read = handle::Owned::adopt(raw_read);
                pair.write = handle::Owned::adopt(raw_write);
            }
            return pair;
        }

        /**
         * @brief 以可继承的方式打开空设备；失败返回空对象。
         *
         * @internal 给没有标准句柄的子进程顶上用的读端或写端，访问权
         * 由调用方给。不抛、不分配堆内存。
         */
        [[nodiscard]]
        inline auto open_inheritable_null_device(
            DWORD                access,
            SECURITY_ATTRIBUTES& inheritable) noexcept -> handle::Owned
        {
            return handle::Owned::adopt_file(
                ::CreateFileW(
                    L"NUL",
                    access,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    &inheritable,
                    OPEN_EXISTING,
                    0,
                    nullptr));
        }

#else

        // 父进程未必打开了 0/1/2。重定向源必须避开它们，否则前一个
        // dup2 可能覆盖下一次的源，或因源和目标相同而保留 FD_CLOEXEC。
        [[nodiscard]]
        inline auto redirect_fd(int fd) noexcept -> handle::Owned
        {
            auto owned = handle::Owned::adopt(fd);
            if (owned.valid() && fd <= STDERR_FILENO)
            {
                return handle::Owned::adopt(
                    ::fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1));
            }
            return owned;
        }

        /// 写端不能泄漏给并发启动的子进程，否则读端要等无关进程退出才见 EOF。
        [[nodiscard]]
        inline auto make_pipe() noexcept -> PipePair
        {
            int raw[2];
#if defined(__linux__)
            if (::pipe2(raw, O_CLOEXEC) != 0)
#else
            if (::pipe(raw) != 0)
#endif
            {
                return {};
            }
            PipePair pair{redirect_fd(raw[0]), redirect_fd(raw[1])};
#if !defined(__linux__)
            if (::fcntl(pair.read.get(), F_SETFD, FD_CLOEXEC) < 0
                || ::fcntl(pair.write.get(), F_SETFD, FD_CLOEXEC) < 0)
            {
                return {};
            }
#endif
            return pair;
        }

        enum class SpawnMode
        {
            Capture,  // 继承 stdin 和 stderr，仅重定向 stdout
            Detached, // 新会话，超时后继续运行
            Driver,   // 独立进程组，超时后连同 clang -cc1 一起终止
        };

#if !defined(CCG_POSIX_SPAWN_CLOSEFROM)
        /// 没有 spawn closefrom 的系统必须在 fork 后关闭多余描述符。
        /// 上限取硬上限：软上限调低之前打开的描述符照常有效，按软上限
        /// 截断会把它们漏给子进程。
        [[nodiscard]]
        inline auto descriptor_limit() noexcept -> int
        {
            rlimit limit{};
            if (::getrlimit(RLIMIT_NOFILE, &limit) == 0
                && limit.rlim_max != RLIM_INFINITY)
            {
                return static_cast<int>(std::min<rlim_t>(
                    limit.rlim_max,
                    std::numeric_limits<int>::max()));
            }
            const auto count = ::sysconf(_SC_OPEN_MAX);
            return count > 0 && count <= std::numeric_limits<int>::max()
                       ? static_cast<int>(count)
                       : -1;
        }

#if defined(__linux__) && defined(SYS_getdents64)
        /// 按 /proc/self/fd 关掉真实打开着的描述符。fork 后不能 opendir
        /// （分配内存、加锁），这里只用 open 和 getdents64 两个系统调用，
        /// 目录描述符交给拥有型对象关。读不了 /proc 或读到一半出错返回
        /// false，由调用方退回逐个关闭。
        inline auto close_listed_fds(int report) noexcept -> bool
        {
            handle::Owned dir = handle::Owned::adopt(
                ::open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
            if (!dir.valid())
            {
                return false;
            }
            alignas(::dirent64) char buffer[4096];
            for (;;)
            {
                const auto got = ::syscall(
                    SYS_getdents64,
                    dir.get(),
                    buffer,
                    sizeof(buffer));
                if (got == 0)
                {
                    return true;
                }
                if (got < 0)
                {
                    if (errno == EINTR)
                    {
                        continue;
                    }
                    return false;
                }
                for (long offset = 0; offset < got;)
                {
                    const auto* entry =
                        reinterpret_cast<const ::dirent64*>(buffer + offset);
                    if (entry->d_reclen == 0 || offset + entry->d_reclen > got)
                    {
                        return false; // 条目被截断，不该发生
                    }
                    offset += entry->d_reclen;
                    int fd = 0;
                    for (const char* digit = entry->d_name; *digit; ++digit)
                    {
                        if (*digit < '0' || *digit > '9')
                        {
                            fd = -1; // "." 和 ".."
                            break;
                        }
                        fd = fd * 10 + (*digit - '0');
                    }
                    if (fd > STDERR_FILENO && fd != report && fd != dir.get())
                    {
                        handle::Owned::adopt(fd).reset();
                    }
                }
            }
        }
#endif

        /// 只保留 0/1/2 和带 FD_CLOEXEC 的错误管道写端。fork 后不能使用
        /// 会分配内存或加锁的 opendir/readdir。有 close_range 用它，其次
        /// 按 /proc/self/fd 关，都没有才按上限逐个关。
        inline void close_inherited_fds(int report, int limit) noexcept
        {
#if defined(__linux__) && defined(SYS_close_range)
            if ((report == 3
                 || ::syscall(
                        SYS_close_range,
                        3u,
                        static_cast<unsigned>(report - 1),
                        0u)
                        == 0)
                && ::syscall(
                       SYS_close_range,
                       static_cast<unsigned>(report) + 1,
                       ~0u,
                       0u)
                       == 0)
            {
                return;
            }
#endif
#if defined(__linux__) && defined(SYS_getdents64)
            if (close_listed_fds(report))
            {
                return;
            }
#endif
            for (int fd = STDERR_FILENO + 1; fd < limit; ++fd)
            {
                if (fd != report)
                {
                    handle::Owned::adopt(fd).reset();
                }
            }
        }

        // 只有驱动器的裸名才搜索 PATH。预先构造候选，保留相对目录，
        // 让子进程在 chdir 后解析。用 execve，不对 ENOEXEC 隐式启动 shell。
        [[nodiscard]]
        inline auto executable_candidates(
            const std::string& exe,
            SpawnMode          mode) -> std::vector<std::string>
        {
            if (mode != SpawnMode::Driver || exe.contains('/'))
            {
                return {exe};
            }
            // PATH 里的空段按当前目录算，和 posix_spawnp 一致。
            const auto path = cstd::get_env("PATH").value_or("/bin:/usr/bin");
            std::vector<std::string> paths;
            for_each_path_entry(
                path,
                [&](std::string_view dir)
                {
                    paths.push_back(
                        dir.empty() ? exe : std::string{dir} + '/' + exe);
                    return false;
                });
            return paths;
        }

        [[noreturn]]
        inline void report_spawn_failure(int fd, int error) noexcept
        {
            while (::write(fd, &error, sizeof(error)) < 0 && errno == EINTR)
            {
            }
            ::_exit(127);
        }

#endif

        /** @brief 三种派生共用参数、重定向和描述符继承规则。
         *         返回 0 表示已进入目标程序，非零为启动失败的 errno。 */
        [[nodiscard]]
        inline auto spawn_posix(
            pid_t&                       pid,
            const std::string&           exe,
            std::span<const std::string> args,
            SpawnMode                    mode,
            int                          out,
            int                          err = -1,
            const std::string&           cwd = {}) -> int
        {
            std::vector<char*> argv;
            argv.reserve(args.size() + 2);
            argv.push_back(const_cast<char*>(exe.c_str()));
            for (const auto& arg : args)
            {
                argv.push_back(const_cast<char*>(arg.c_str()));
            }
            argv.push_back(nullptr);
            auto* const env = native_environment();
            const bool  driver = mode == SpawnMode::Driver;
            const bool  detached = mode == SpawnMode::Detached;
#if defined(CCG_POSIX_SPAWN_CLOSEFROM)
            posix_spawn_file_actions_t actions;
            int rc = ::posix_spawn_file_actions_init(&actions);
            if (rc != 0)
            {
                return rc;
            }
            posix_spawnattr_t attr;
            rc = ::posix_spawnattr_init(&attr);
            if (rc != 0)
            {
                ::posix_spawn_file_actions_destroy(&actions);
                return rc;
            }
            if (driver)
            {
                rc = ::posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
                if (rc == 0)
                {
                    rc = ::posix_spawnattr_setpgroup(&attr, 0);
                }
            }
            else if (detached)
            {
                rc = ::posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);
            }
            if (rc == 0 && !cwd.empty())
            {
                rc = ::posix_spawn_file_actions_addchdir_np(
                    &actions,
                    cwd.c_str());
            }
            if (rc == 0 && mode != SpawnMode::Capture)
            {
                rc = ::posix_spawn_file_actions_addopen(
                    &actions,
                    STDIN_FILENO,
                    "/dev/null",
                    O_RDONLY,
                    0);
            }
            if (rc == 0)
            {
                rc = ::posix_spawn_file_actions_adddup2(
                    &actions,
                    out,
                    STDOUT_FILENO);
            }
            if (rc == 0 && err >= 0)
            {
                rc = ::posix_spawn_file_actions_adddup2(
                    &actions,
                    err,
                    STDERR_FILENO);
            }
            if (rc == 0)
            {
                rc = ::posix_spawn_file_actions_addclosefrom_np(
                    &actions,
                    STDERR_FILENO + 1);
            }
            // 此分支只在支持 closefrom 的新 glibc 上使用。无 #! 的文本
            // 直接返回 ENOEXEC，与回退的 execve 一致，不经 shell 重试。
            if (rc == 0)
            {
                const auto spawn = driver ? ::posix_spawnp : ::posix_spawn;
                rc =
                    spawn(&pid, exe.c_str(), &actions, &attr, argv.data(), env);
            }
            ::posix_spawnattr_destroy(&attr);
            ::posix_spawn_file_actions_destroy(&actions);
            return rc;
#else
            PipePair control = make_pipe();
            if (!control.valid())
            {
                return errno;
            }
            const int limit = descriptor_limit();
            if (limit < 0)
            {
                return EINVAL;
            }
            handle::Owned input;
            if (mode != SpawnMode::Capture)
            {
                input = redirect_fd(::open("/dev/null", O_RDONLY | O_CLOEXEC));
                if (!input.valid())
                {
                    return errno;
                }
            }
            const auto               paths = executable_candidates(exe, mode);
            std::vector<const char*> candidates;
            candidates.reserve(paths.size() + 1);
            for (const auto& path : paths)
            {
                candidates.push_back(path.c_str());
            }
            candidates.push_back(nullptr);
            auto*             next = candidates.data();
            auto* const       arguments = argv.data();
            const char* const dir = cwd.empty() ? nullptr : cwd.c_str();
            const int         in = input.get();
            const int         report = control.write.get();
            pid = ::fork();
            if (pid < 0)
            {
                return errno;
            }
            if (pid == 0)
            {
                if ((driver && ::setpgid(0, 0) < 0)
                    || (detached && ::setsid() < 0) || (dir && ::chdir(dir) < 0)
                    || (in >= 0 && ::dup2(in, STDIN_FILENO) < 0)
                    || ::dup2(out, STDOUT_FILENO) < 0
                    || (err >= 0 && ::dup2(err, STDERR_FILENO) < 0))
                {
                    report_spawn_failure(report, errno);
                }
                close_inherited_fds(report, limit);
                int error = ENOENT;
                while (*next)
                {
                    ::execve(*next++, arguments, env);
                    if (errno == EACCES)
                    {
                        error = EACCES;
                    }
                    else if (errno != ENOENT && errno != ENOTDIR)
                    {
                        report_spawn_failure(report, errno);
                    }
                }
                report_spawn_failure(report, error);
            }
            // exec 成功时 CLOEXEC 关闭最后一个写端。只有启动失败才有
            // errno，不能误判目标程序本身返回的 127。
            control.write.reset();
            int     error = 0;
            ssize_t got;
            do
            {
                got = ::read(control.read.get(), &error, sizeof(error));
            } while (got < 0 && errno == EINTR);
            if (got == 0)
            {
                return 0;
            }
            if (got != static_cast<ssize_t>(sizeof(error)))
            {
                error = got < 0 ? errno : EIO;
                ::kill(pid, SIGKILL);
            }
            while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR)
            {
            }
            return error;
#endif
        }

#endif

    } // namespace detail

    /// capture_exec 的产出：out 为捕获到的 stdout 字节，exit_code 为
    /// 子进程状态（平台无法表达时为 -1）。
    struct CaptureExecOut
    {
        std::string out;
        int         exit_code = -1;
    };

    /**
     * @brief 以直接子进程运行 exe（args 为 UTF-8），只捕获 STDOUT。
     *
     * 中间没有 shell，也就没有引号方言要斗。stderr 留在父进程的 stderr
     * 上：ccg 的机器模式在 stdout 上恰打印一行 JSON，调用方消费的仅此
     * 而已。
     *
     * @return 进程无法孵化时返回 nullopt；否则持捕获到的字节与子进程
     *         状态（平台无法表达时 exit_code 为 -1）。
     *
     * @internal
     * 参数不得内嵌 NUL。Windows
     * 分支逐参数做 UTF-8 → UTF-16 转换（hook 载荷以 UTF-8 JSON 到达）。
     * 两个分支里管道端一取到就交给拥有型对象：派生之后我方的写端显式
     * 复位（否则读端永远等不到文件尾），其余各端随作用域关闭。
     */
    [[nodiscard]]
    inline auto capture_exec(
        const std::filesystem::path&    exe,
        const std::vector<std::string>& args) -> std::optional<CaptureExecOut>
    {
#if defined(_WIN32)
        std::wstring        cmdline = windows_command_line(exe.native(), args);
        SECURITY_ATTRIBUTES inheritable{
            sizeof(SECURITY_ATTRIBUTES),
            nullptr,
            TRUE};
        detail::PipePair pipe = detail::make_pipe(inheritable);
        if (!pipe.valid())
        {
            return std::nullopt;
        }
        CaptureExecOut captured;
        STARTUPINFOW   si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = pipe.write.get();
        si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        // 空标准句柄兜底：宿主无控制台（计划任务/服务式拉起）时
        // GetStdHandle 返回空句柄，STARTF_USESTDHANDLES 把它直传给子进程
        // 会让对方 CRT 启动即崩（微软文档登记形态）。NUL 设备读写各开一份
        // 可继承句柄顶上（同文件 capture_exec_timed 的先例）。
        handle::Owned null_input;
        handle::Owned null_error;
        if (si.hStdInput == nullptr || si.hStdInput == INVALID_HANDLE_VALUE)
        {
            null_input =
                detail::open_inheritable_null_device(GENERIC_READ, inheritable);
            if (null_input.valid())
            {
                si.hStdInput = null_input.get(); // 兜底失败时维持原句柄
            }
        }
        if (si.hStdError == nullptr || si.hStdError == INVALID_HANDLE_VALUE)
        {
            null_error = detail::open_inheritable_null_device(
                GENERIC_WRITE,
                inheritable);
            if (null_error.valid())
            {
                si.hStdError = null_error.get();
            }
        }
        PROCESS_INFORMATION pi{};
        const BOOL          spawned = CreateProcessW(
            nullptr,
            cmdline.data(),
            nullptr,
            nullptr,
            TRUE,
            CREATE_NO_WINDOW,
            nullptr,
            nullptr,
            &si,
            &pi);
        // 派生之后立刻关我方的写端：留着它，读端永远等不到文件尾。
        pipe.write.reset();
        if (!spawned)
        {
            return std::nullopt;
        }
        // 子进程与它的主线程句柄立即接管，随本函数返回关闭。
        const handle::Owned process = handle::Owned::adopt(pi.hProcess);
        const handle::Owned main_thread = handle::Owned::adopt(pi.hThread);
        char                buffer[4096];
        DWORD               got = 0;
        while (ReadFile(pipe.read.get(), buffer, sizeof(buffer), &got, nullptr)
               && got != 0)
        {
            captured.out.append(buffer, got);
        }
        WaitForSingleObject(process.get(), INFINITE);
        DWORD code = 0;
        if (GetExitCodeProcess(process.get(), &code))
        {
            captured.exit_code = static_cast<int>(code);
        }
        return captured;
#else
        CaptureExecOut   captured;
        detail::PipePair pipe = detail::make_pipe();
        if (!pipe.valid())
        {
            return std::nullopt;
        }
        pid_t pid = -1;
        if (detail::spawn_posix(
                pid,
                exe.native(),
                args,
                detail::SpawnMode::Capture,
                pipe.write.get())
            != 0)
        {
            return std::nullopt;
        }
        // 父进程只留读端：留着写端，读端永远等不到文件尾。
        pipe.write.reset();
        char    buffer[4096];
        for (;;)
        {
            const auto got = ::read(pipe.read.get(), buffer, sizeof(buffer));
            if (got > 0)
            {
                captured.out.append(buffer, static_cast<std::size_t>(got));
            }
            else if (got == 0 || errno != EINTR)
            {
                break;
            }
        }
        int status = 0;
        pid_t waited;
        do
        {
            waited = ::waitpid(pid, &status, 0);
        } while (waited < 0 && errno == EINTR);
        if (waited == pid && WIFEXITED(status))
        {
            captured.exit_code = WEXITSTATUS(status);
        }
        return captured;
#endif
    }

    /**
     * @brief 带超时的子进程执行结果。
     *
     * @internal
     * started 表示子进程已孵化；timed_out 表示等待到点仍未完成——此时
     * 子进程**没有被杀死**，仍在写它自己的临时输出文件（写端句柄随子
     * 进程存活）。超时分支返回的 out/err 为空：调用方无从得知已写出的
     * 字节，也不应等待。
     */
    struct TimedExecResult
    {
        bool        started = false;
        bool        timed_out = false;
        int         exit_code = -1;
        std::string out;
        std::string err;
        // 子进程的继承句柄是否已被收窄到恰好的重定向文件（Windows：
        // PROC_THREAD_ATTRIBUTE_HANDLE_LIST 应用成功；POSIX：exec 前关闭了
        // 3 号以上全部 fd）。false 表示走了旧的全继承回退——诊断与测试
        // 据此识别宿主管道泄漏风险，而不是把失败静默成"看起来正常"。
        bool restricted_handles = false;
        // 子进程的进程号；0 表示没派生出来或取不到。超时分支里它也有效，
        // 调用方据此记下还在后台跑的那个进程。
        std::int64_t child_pid = 0;
    };

    namespace detail
    {

#if defined(_WIN32)

        /// 重定向用的临时文件（DELETE_ON_CLOSE、句柄可继承）；取到句柄
        /// 就交给拥有型对象返回，创建失败返回空对象。
        [[nodiscard]]
        auto make_temp_capture_file(SECURITY_ATTRIBUTES& inheritable)
            -> handle::Owned
        {
            std::error_code             ec;
            const std::filesystem::path dir =
                std::filesystem::temp_directory_path(ec);
            if (ec)
            {
                return {};
            }
            wchar_t name[MAX_PATH + 1] = {};
            if (GetTempFileNameW(dir.wstring().c_str(), L"ccg", 0, name) == 0)
            {
                return {};
            }
            handle::Owned handle = handle::Owned::adopt_file(CreateFileW(
                name,
                GENERIC_READ | GENERIC_WRITE,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                &inheritable,
                OPEN_EXISTING,
                FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
                nullptr));
            if (!handle.valid())
            {
                DeleteFileW(name);
            }
            return handle;
        }

        /// 回读临时文件全部内容（读前复位于文件头；定位失败返回空串）。
        [[nodiscard]]
        std::string read_back_capture_file(HANDLE handle)
        {
            SetLastError(
                ERROR_SUCCESS); // INVALID_SET_FILE_POINTER 也是合法偏移
            if (SetFilePointer(handle, 0, nullptr, FILE_BEGIN)
                    == INVALID_SET_FILE_POINTER
                && GetLastError() != ERROR_SUCCESS)
            {
                return {};
            }
            std::string out;
            char        buffer[4096];
            DWORD       got = 0;
            while (ReadFile(handle, buffer, sizeof(buffer), &got, nullptr)
                   && got != 0)
            {
                out.append(buffer, got);
            }
            return out;
        }

        /**
         * @brief 进程启动属性列表：在自带的定长缓冲上建列表，析构时让
         *        系统回收列表的内部资源。
         *
         * @internal
         * 子进程派生的热路径专用，不分配堆内存：缓冲是对象里的字节数组，
         * 系统为单个属性只要几十字节。缓冲不够或系统拒绝时对象为空，
         * 调用方据此回退到全继承的旧写法。句柄白名单的数组不归本类持有
         * （系统只保存指针），调用方要让数组与本对象都活到派生结束。本
         * 类不可移动：列表建在哪个对象的缓冲里，就一直在那里用到析构。
         * 关闭列表的调用只在 reset 一处，析构与构造失败回滚都经它。
         */
        class ProcAttrList
        {
        public:
            ProcAttrList(const ProcAttrList&) = delete;
            ProcAttrList& operator=(const ProcAttrList&) = delete;
            ProcAttrList(ProcAttrList&&) = delete;
            ProcAttrList& operator=(ProcAttrList&&) = delete;
            ~ProcAttrList() { reset(); }

            /**
             * @brief 建一个只含句柄白名单的属性列表；建不成时对象为空。
             *
             * @internal 不抛：只调系统接口，缓冲用自己的。
             */
            explicit ProcAttrList(std::span<HANDLE> handles) noexcept
            {
                auto* raw =
                    reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buffer_);
                SIZE_T bytes = sizeof(buffer_);
                if (::InitializeProcThreadAttributeList(raw, 1, 0, &bytes) == 0)
                {
                    return; // 缓冲不够：对象保持为空
                }
                list_ = raw;
                if (::UpdateProcThreadAttribute(
                        list_,
                        0,
                        PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                        handles.data(),
                        handles.size_bytes(),
                        nullptr,
                        nullptr)
                    == 0)
                {
                    reset(); // 白名单挂不上：回收列表，对象保持为空
                }
            }

            /** @brief 是否建成了可以交给派生调用的列表。 */
            [[nodiscard]]
            auto valid() const noexcept -> bool
            {
                return list_ != nullptr;
            }

            /** @brief 列表的原生指针，只供挂到启动结构上；空对象给空值。 */
            [[nodiscard]]
            auto get() const noexcept -> LPPROC_THREAD_ATTRIBUTE_LIST
            {
                return list_;
            }

        private:
            /** @brief 回收列表，对象变为空；本来就不持有则不做任何事。 */
            void reset() noexcept
            {
                if (list_ != nullptr)
                {
                    ::DeleteProcThreadAttributeList(list_);
                    list_ = nullptr;
                }
            }

            /** @brief 缓冲容量（字节）：远大于单个属性的实际需求。 */
            static constexpr std::size_t BUFFER_CAPACITY = 256;

            alignas(std::max_align_t) std::byte buffer_[BUFFER_CAPACITY] = {};
            LPPROC_THREAD_ATTRIBUTE_LIST list_ = nullptr;
        };

        /// capture_exec_timed 的 Windows 分支：句柄白名单与脱离 job 的
        /// 机制说明随 capture_exec_timed 的文档块。
        [[nodiscard]]
        auto capture_exec_timed_windows(
            std::wstring&             cmdline,
            std::chrono::milliseconds timeout) -> TimedExecResult
        {
            TimedExecResult result;

            SECURITY_ATTRIBUTES inheritable{
                sizeof(SECURITY_ATTRIBUTES),
                nullptr,
                TRUE};
            // 三个句柄取到即接管；哪一个没建成都直接返回，已建成的随
            // 析构关闭。
            const handle::Owned out_file = make_temp_capture_file(inheritable);
            const handle::Owned err_file = make_temp_capture_file(inheritable);
            handle::Owned       dev_null =
                open_inheritable_null_device(GENERIC_READ, inheritable);
            if (!out_file.valid() || !err_file.valid() || !dev_null.valid())
            {
                return result;
            }

            // 句柄白名单：bInheritHandles=TRUE 让子进程拿到重定向句柄，但没有
            // PROC_THREAD_ATTRIBUTE_HANDLE_LIST 时它同时继承宿主的 stdout/
            // stderr 管道（以及任何其它可继承句柄）。hook 退出后宿主读管道要
            // 等后台 update 结束才见 EOF。白名单把可继承集收窄到这三个文件。
            STARTUPINFOEXW si{};
            si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
            si.StartupInfo.hStdOutput = out_file.get();
            si.StartupInfo.hStdError = err_file.get();
            si.StartupInfo.hStdInput = dev_null.get();
            // 系统要的是裸句柄值，而且只保存指针不拷贝：白名单数组必须活到
            // 派生结束，所以放在函数作用域而不是属性对象的构造处。
            HANDLE inherited_handles[] = {
                out_file.get(),
                err_file.get(),
                dev_null.get()};
            // 属性列表同理活到派生结束；建不成时对象为空，下面按全继承回退。
            const ProcAttrList attributes{inherited_handles};
            // 属性列表必须挂到 STARTUPINFOEXW::lpAttributeList 上，否则
            // CreateProcess 根本看不到白名单（只初始化不挂接 = 白名单静默失效，
            // 全继承语义照旧）。未列为扩展时保持 STARTUPINFOW 的旧 ABI（cb 与
            // 创建旗标必须一致）。
            si.lpAttributeList =
                attributes.valid() ? attributes.get() : nullptr;
            si.StartupInfo.cb = attributes.valid() ? sizeof(STARTUPINFOEXW)
                                                   : sizeof(STARTUPINFOW);
            const DWORD extended =
                attributes.valid() ? EXTENDED_STARTUPINFO_PRESENT : 0;
            PROCESS_INFORMATION pi{};
            const DWORD detached = CREATE_BREAKAWAY_FROM_JOB | DETACHED_PROCESS;
            BOOL        spawned = CreateProcessW(
                nullptr,
                cmdline.data(),
                nullptr,
                nullptr,
                TRUE,
                detached | extended,
                nullptr,
                nullptr,
                &si.StartupInfo,
                &pi);
            if (!spawned)
            {
                // job 不允许 breakaway，或平台拒绝 DETACHED_PROCESS 组合：退回
                // 无窗口但仍在 job 内的普通派生（父进程正常退出时子进程通常
                // 仍然存活；只有 kill-on-close 的 job 会连带杀死它）。
                spawned = CreateProcessW(
                    nullptr,
                    cmdline.data(),
                    nullptr,
                    nullptr,
                    TRUE,
                    CREATE_NO_WINDOW | extended,
                    nullptr,
                    nullptr,
                    &si.StartupInfo,
                    &pi);
            }
            result.restricted_handles = attributes.valid();
            dev_null.reset();
            if (!spawned)
            {
                return result;
            }
            // 子进程与它的主线程句柄立即接管，随本函数返回关闭。
            const handle::Owned process = handle::Owned::adopt(pi.hProcess);
            const handle::Owned main_thread = handle::Owned::adopt(pi.hThread);
            result.started = true;
            result.child_pid = static_cast<std::int64_t>(pi.dwProcessId);

            const DWORD wait_ms = static_cast<DWORD>(std::min<std::int64_t>(
                timeout.count(),
                static_cast<std::int64_t>(0xFFFFFFFFLL)));
            const DWORD waited = WaitForSingleObject(process.get(), wait_ms);
            if (waited == WAIT_OBJECT_0)
            {
                DWORD code = 0;
                if (GetExitCodeProcess(process.get(), &code))
                {
                    result.exit_code = static_cast<int>(code);
                }
                result.out = read_back_capture_file(out_file.get());
                result.err = read_back_capture_file(err_file.get());
            }
            else if (waited == WAIT_TIMEOUT)
            {
                result.timed_out = true;
            }
            // 超时分支刻意不读输出、不等待：本进程的两个读端一关，子进程的
            // 独立写端继续存活，临时文件在它退出时随最后一个句柄一起删除。
            return result;
        }

#else

        /// 重定向用的临时文件描述符（先 unlink 后用：进程退出
        /// 不留盘上文件）；取到描述符就交给拥有型对象返回，创建
        /// 失败返回空对象。
        [[nodiscard]]
        auto make_temp_capture_fd() -> handle::Owned
        {
            std::error_code       ec;
            std::filesystem::path dir =
                std::filesystem::temp_directory_path(ec);
            if (ec)
            {
                dir = "/tmp";
            }
            for (unsigned attempt = 0; attempt < 64; ++attempt)
            {
                const std::string name = std::format(
                    "{}/ccg-exec-{}-{}.tmp",
                    dir.string(),
                    static_cast<long long>(::getpid()),
                    attempt);
                handle::Owned fd = handle::Owned::adopt(
                    ::open(
                        name.c_str(),
                        O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC,
                        0600));
                if (fd.valid())
                {
                    // 先 unlink：父进程超时/退出都不会留下可被他人看到的
                    // 文件；描述符仍可读写，空间随最后一个引用关闭而释放。
                    ::unlink(name.c_str());
                    return redirect_fd(fd.release());
                }
                if (errno != EEXIST)
                {
                    break;
                }
            }
            return {};
        }

        /// 回读临时文件描述符的全部内容（读前复位于文件头；定位失败
        /// 返回空串）。
        [[nodiscard]]
        std::string read_back_capture_fd(int fd)
        {
            if (::lseek(fd, 0, SEEK_SET) < 0)
            {
                return {};
            }
            std::string out;
            char        buffer[4096];
            ssize_t     got = 0;
            while ((got = ::read(fd, buffer, sizeof(buffer))) > 0)
            {
                out.append(buffer, static_cast<std::size_t>(got));
            }
            return out;
        }

        inline void reap_when_done(pid_t pid) noexcept
        {
            try
            {
                std::jthread waiter{
                    [pid]
                    {
                        while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR)
                        {
                        }
                    }};
                waiter.detach();
            }
            catch (...)
            {
                // 资源耗尽无法启动线程时也不能阻塞或终止子进程。
                // 若子进程已退出，尽可能在返回前回收。
                while (::waitpid(pid, nullptr, WNOHANG) < 0 && errno == EINTR)
                {
                }
            }
        }

        /// capture_exec_timed 的 POSIX 分支：会话脱离与 fd 收窄的机制
        /// 说明随 capture_exec_timed 的文档块。
        [[nodiscard]]
        auto capture_exec_timed_posix(
            const std::filesystem::path&    exe,
            const std::vector<std::string>& args,
            std::chrono::milliseconds       timeout) -> TimedExecResult
        {
            TimedExecResult result;

            // 两个临时文件描述符取到即接管：哪一个没建成都直接返回，
            // 已建成的随析构关闭。
            handle::Owned out_fd = make_temp_capture_fd();
            handle::Owned err_fd = make_temp_capture_fd();
            if (!out_fd.valid() || !err_fd.valid())
            {
                return result;
            }

            pid_t pid = -1;
            if (spawn_posix(
                    pid,
                    exe.native(),
                    args,
                    SpawnMode::Detached,
                    out_fd.get(),
                    err_fd.get())
                != 0)
            {
                return result;
            }
            result.started = true;
            result.child_pid = static_cast<std::int64_t>(pid);
            // spawn_posix 保证新程序只拿到 0/1/2。
            result.restricted_handles = true;

            const auto start = std::chrono::steady_clock::now();
            int        status = 0;
            bool       reaped = false;
            for (;;)
            {
                const pid_t waited = ::waitpid(pid, &status, WNOHANG);
                if (waited == pid)
                {
                    reaped = true;
                    break;
                }
                if (waited < 0 && errno != EINTR)
                {
                    // ECHILD 等情况下已不能等待，不能再按旧 PID 启动回收线程。
                    result.timed_out = true;
                    return result;
                }
                if (std::chrono::steady_clock::now() - start >= timeout)
                {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{5});
            }
            if (reaped)
            {
                if (WIFEXITED(status))
                {
                    result.exit_code = WEXITSTATUS(status);
                }
                result.out = read_back_capture_fd(out_fd.get());
                result.err = read_back_capture_fd(err_fd.get());
            }
            else
            {
                // 只等待这个 PID。不能装全局 SIGCHLD 处理器，也不能
                // 用 waitpid(-1) 抢走其他调用方要读取的退出状态。
                result.timed_out = true;
                reap_when_done(pid);
            }
            return result;
        }

#endif

    } // namespace detail

    /**
     * @brief 以直接子进程运行 exe（args 为 UTF-8），stdout/stderr 重定向
     *        到临时文件，最多等待 timeout。
     *
     * 与 capture_exec 的区别是"可放弃等待"：到点关闭本进程侧的全部句柄
     * 但不杀子进程，子进程继续在后台跑完（它持有的写端句柄让临时文件
     * 存活到它退出）。临时文件一律 delete-on-close / 先 unlink 后用：
     * 超时后父进程退出也不会在盘上留下无主文件。
     *
     * @return started = 无法孵化时为 false（此时 timed_out 也为 false）；
     *         正常退出时 exit_code 有效、out/err 为完整捕获；
     *         timed_out = 等待到点（exit_code 为 -1）。
     *
     * @internal
     * Windows 分支：句柄以 bInheritHandle=TRUE 创建，子进程获得自己的
     * 文件对象引用；父进程在超时时关闭自己的副本，DELETE_ON_CLOSE 的
     * 删除要等最后一个句柄（子进程的）关闭。bInheritHandles=TRUE 是子
     * 进程拿到这三个句柄所必需，但它同时会把本进程所有可继承句柄（最
     * 要命的是宿主的 stdout/stderr 管道）一并交给后台子进程：hook 进程
     * 退出后宿主读管道要等后台 update 退出才见到 EOF，一次编辑被拖十几
     * 秒。因此用 STARTUPINFOEXW + PROC_THREAD_ATTRIBUTE_HANDLE_LIST 把
     * 可继承集收窄到 out/err/dev_null 三个句柄；属性列表创建失败时回退
     * 旧的全继承写法，并在 restricted_handles 里如实记录。CreateProcess
     * 首射 CREATE_BREAKAWAY_FROM_JOB | DETACHED_PROCESS——父进程若身处
     * 带 kill-on-close 的 job 对象，脱离 job 是子进程在父进程退出后继续
     * 存活的前提；job 不允许 breakaway 时回退到 CREATE_NO_WINDOW。
     * POSIX 分支：子进程在 exec 前 setsid()，脱离父进程的会话与控制
     * 终端，并关闭 3 号以上全部 fd（宿主的管道写端不得被后台子进程持
     * 有）；父进程用 waitpid(WNOHANG) 轮询，不 kill。到点放弃等待后，一个只等
     * 这个 pid 的线程负责回收，子进程退出后不留僵尸。
     */
    [[nodiscard]]
    inline auto capture_exec_timed(
        const std::filesystem::path&    exe,
        const std::vector<std::string>& args,
        std::chrono::milliseconds       timeout) -> TimedExecResult
    {
#if defined(_WIN32)
        std::wstring cmdline = windows_command_line(exe.native(), args);
        return detail::capture_exec_timed_windows(cmdline, timeout);
#else
        return detail::capture_exec_timed_posix(exe, args, timeout);
#endif
    }

} // namespace cg::util::platform
