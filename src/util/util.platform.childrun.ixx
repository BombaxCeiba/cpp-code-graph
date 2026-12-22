module;
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

/**
 * @module cg.util.platform.childrun
 *
 * @brief 启动子进程，分别捕获标准输出和错误输出，超时后终止并回收进程。
 */
export module cg.util.platform.childrun;

import std;
import cg.util.handle;
import cg.util.platform.environment;
import cg.util.platform.exec;

export namespace cg::util::platform
{

#if defined(_WIN32)

    /**
     * @brief 子进程 stdin 的三种刻意形态（捕获原语的参数之一）。
     *
     * @internal
     * 三档分别对应合一前的三份骨架：NullHandle 是 vswhere/MSBuild 讯问形态
     * （子进程没有 stdin）；ParentHandle 是被包装 Rebuild 形态（构建子进程
     * 继续继承本进程的 stdin，与旧的无管道形态等价）；EofPipe 是驱动器讯问
     * 形态（专用管道在派生后立刻关闭双端，子进程的 stdin 即时见到 EOF——
     * "喂空 stdin"正是关闭 in_write 这个动作）。
     */
    enum class ChildStdin
    {
        NullHandle,
        ParentHandle,
        EofPipe,
    };

    /**
     * @brief 单条捕获流的排水钩子（均可空）。
     *
     * @internal
     * 被包装 Rebuild 的流式转发与记录模式滤噪由此挂接：on_chunk 在每个
     * 4 KiB 块累积进结果字符串之后、从排水线程里回调；on_finish 在该流
     * EOF 收尾时回调（流尾无换行残行的判形与 flush 放在这里）。两路流各
     * 持一份互不相交的钩子状态，回调只会在该流自己的排水线程上发生。
     */
    struct DrainTap
    {
        std::function<void(const char* data, DWORD size)> on_chunk;
        std::function<void()>                             on_finish;
    };
#endif

    /**
     * @brief 普通调用传入 UTF-8 参数数组，首项是程序名，其余项可以为空串。
     *        cwd 为空时继承当前目录，指定目录只影响子进程。默认继承环境，
     *        标准输入立即见 EOF，同时捕获两路输出。无 kill_after 时一直等待。
     *
     * @internal
     * Windows 的 vswhere 参数已经带引号，Rebuild 还要逐字追加额外选项。
     * 这类调用保留 argv 为空，改用原始 cmdline 和可选的 application，
     * 不再转义，默认使用 NullHandle。env_block 非空时须为双 NUL 结尾的
     * CREATE_UNICODE_ENVIRONMENT 环境块。超时按 0 到 0x7FFFFFFF 毫秒处理。
     */
    struct ChildRunSpec
    {
        std::vector<std::string>                 argv;
        std::string                              cwd;
        std::optional<std::chrono::milliseconds> kill_after;
#if defined(_WIN32)
        std::wstring                cmdline;
        std::optional<std::wstring> application;
        std::wstring                env_block;
        std::optional<ChildStdin>   stdin_mode;
        bool                        capture_stdout = true;
        bool                        capture_stderr = true;
        /// wrap 透传形态：不建管道、不设 STARTF_USESTDHANDLES，子进程按
        /// 句柄继承直通本进程的 stdio（此刻 capture/stdin 字段被忽略）。
        bool     inherit_parent_stdio = false;
        bool     create_no_window = true;
        DrainTap out_tap;
        DrainTap err_tap;
#endif
    };

    /**
     * @brief 捕获原语的运行结果。
     *
     * @internal
     * pipes_ok=false 表示管道创建失败（此时 started 必为 false；被包装
     * Rebuild 的调用方据此抛"无法建管道"，与派生失败区分）。spawn_error
     * 是派生失败时的 GetLastError 或 posix_spawnp 错误号。timed_out 仅在
     * kill_after 有值且到点时为真。
     */
    struct ChildRunResult
    {
        bool        pipes_ok = false;
        bool        started = false;
        bool        timed_out = false;
        int         exit_code = -1;
#if defined(_WIN32)
        DWORD       spawn_error = 0;
#else
        int         spawn_error = 0; // posix_spawnp 返回的错误号
#endif
        std::string out;
        std::string err;
    };

#if defined(_WIN32)
    /**
     * @brief 配置化子进程捕获原语：派生 + 捕获（或透传）+ 等待（或到点
     *        终止）+ 收割，四份骨架合一后的唯一实现点。
     *
     * 行为清单（与合一前各骨架逐条对齐）：
     * - 我方读端与 in_write 不继承（子进程只拿到属于自己的管道端副本）；
     * - 派生后立刻关闭我方全部写端与 in_read（喂空 stdin / 令 EOF 可达）；
     * - 派生失败：GetLastError 先取，再关全部残余句柄，started=false；
     * - 两路捕获流并发排水（每路一条线程；先等 stdout 后排 stderr 的顺序
     *   排空在 stderr 洪水填满管道时死锁——审计教训，绝不能回到顺序形态）；
     * - 排水先于等待汇合：无限等待的形态在两路 EOF 后收割退出码，带
     *   kill_after 的形态先限时等待、到点 TerminateProcess 再补 5 秒等待，
     *   两种次序下排水线程都在收割退出码之前 join 完毕；
     * - 进程/线程句柄最终一律关闭（成功与失败路径同样）。
     *
     * @internal
     * Windows 的驱动器讯问、vswhere 讯问、被包装 Rebuild 和 wrap 透传
     * 共用此实现。hook 路径仍用 capture_exec / capture_exec_timed。
     * 管道端取到即交给拥有型对象，派生之后要提前关闭的四端用显式复位；
     * 读端按移动交给排水线程，线程结束时析构关闭。排水线程创建失败时
     * 已移进线程构造函数的读端随构造失败被销毁，先建成的那条排水线程
     * 随它的线程对象析构时汇合；异常照旧外抛，但不再带着没关闭的句柄。
     */
    [[nodiscard]]
    inline auto run_child(const ChildRunSpec& spec) -> ChildRunResult
    {
        ChildRunResult      result;
        SECURITY_ATTRIBUTES inheritable{
            sizeof(SECURITY_ATTRIBUTES),
            nullptr,
            TRUE};
        const bool use_std_handles = !spec.inherit_parent_stdio;
        const auto stdin_mode = spec.stdin_mode.value_or(
            spec.argv.empty() ? ChildStdin::NullHandle : ChildStdin::EofPipe);
        // 管道取到即交给拥有者：哪一条没建成都直接返回，已建成的各端随
        // 本作用域的析构关闭。
        detail::PipePair in;
        detail::PipePair out;
        detail::PipePair err;
        bool             pipes_ok = true;
        if (use_std_handles && stdin_mode == ChildStdin::EofPipe)
        {
            in = detail::make_pipe(inheritable);
            pipes_ok = in.valid();
        }
        if (pipes_ok && use_std_handles && spec.capture_stdout)
        {
            out = detail::make_pipe(inheritable);
            pipes_ok = out.valid();
        }
        if (pipes_ok && use_std_handles && spec.capture_stderr)
        {
            err = detail::make_pipe(inheritable);
            pipes_ok = err.valid();
        }
        if (!pipes_ok)
        {
            return result;
        }
        result.pipes_ok = true;
        // 我方持有的读端不继承进子进程（排水端是本进程私有的）。
        if (in.write.valid())
        {
            SetHandleInformation(in.write.get(), HANDLE_FLAG_INHERIT, 0);
        }
        if (out.read.valid())
        {
            SetHandleInformation(out.read.get(), HANDLE_FLAG_INHERIT, 0);
        }
        if (err.read.valid())
        {
            SetHandleInformation(err.read.get(), HANDLE_FLAG_INHERIT, 0);
        }

        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        if (use_std_handles)
        {
            startup.dwFlags = STARTF_USESTDHANDLES;
            switch (stdin_mode)
            {
            case ChildStdin::ParentHandle:
                startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
                break;
            case ChildStdin::EofPipe:
                startup.hStdInput = in.read.get();
                break;
            case ChildStdin::NullHandle:
            default:
                startup.hStdInput = nullptr;
                break;
            }
            startup.hStdOutput = out.write.valid()
                                     ? out.write.get()
                                     : GetStdHandle(STD_OUTPUT_HANDLE);
            startup.hStdError = err.write.valid()
                                    ? err.write.get()
                                    : GetStdHandle(STD_ERROR_HANDLE);
        }
        DWORD flags = 0;
        if (spec.create_no_window)
        {
            flags |= CREATE_NO_WINDOW;
        }
        if (!spec.env_block.empty())
        {
            flags |= CREATE_UNICODE_ENVIRONMENT;
        }
        // CreateProcessW 需要可写的命令行。裸名必须让系统搜索 PATH，
        // 指定 lpApplicationName 反而会把它当成当前目录里的相对路径。
        std::wstring cmdline = spec.cmdline;
        auto         application = spec.application;
        if (!spec.argv.empty())
        {
            if (!cmdline.empty() || application || spec.argv.front().empty())
            {
                result.spawn_error = ERROR_INVALID_PARAMETER;
                return result;
            }
            auto exe = widen_utf8(spec.argv.front());
            cmdline = L"\"" + exe + L"\"";
            if (exe.find_first_of(L"/\\") != std::wstring::npos)
            {
                application = std::move(exe);
            }
            for (std::size_t i = 1; i < spec.argv.size(); ++i)
            {
                cmdline += L' ';
                cmdline += quote_for_command_line(widen_utf8(spec.argv[i]));
            }
        }
        else if (cmdline.empty())
        {
            result.spawn_error = ERROR_INVALID_PARAMETER;
            return result;
        }
        const std::wstring  cwd = widen_utf8(spec.cwd);
        std::wstring        env_block = spec.env_block;
        PROCESS_INFORMATION process{};
        const BOOL          ok = CreateProcessW(
            application ? application->c_str() : nullptr,
            cmdline.data(),
            nullptr,
            nullptr,
            TRUE,
            flags,
            env_block.empty() ? nullptr : env_block.data(),
            cwd.empty() ? nullptr : cwd.c_str(),
            &startup,
            &process);
        const DWORD spawn_error = ok ? 0 : GetLastError();
        // 我方写端一律即刻关闭（子进程持有自己的副本）；EofPipe 的 in_read
        // 也关——关 in_write 正是令子进程 stdin 见 EOF 的动作。
        in.read.reset();
        in.write.reset();
        out.write.reset();
        err.write.reset();
        if (!ok)
        {
            result.spawn_error = spawn_error;
            return result;
        }
        result.started = true;
        // 子进程与它的主线程句柄立即接管，随本函数返回关闭。
        const handle::Owned child = handle::Owned::adopt(process.hProcess);
        const handle::Owned child_main_thread =
            handle::Owned::adopt(process.hThread);

        // 逐字排水循环（合一前四份骨架的共同核心）：阻塞读本流到 EOF、
        // 逐块累积、可选钩子、收尾关端。两路并发由各持一条线程保证。读端
        // 按值接收，归排水线程所有，线程结束时析构关闭。
        const auto drain =
            [](handle::Owned pipe, std::string& sink, const DrainTap& tap)
        {
            char  buffer[4096];
            DWORD got = 0;
            for (;;)
            {
                if (!ReadFile(pipe.get(), buffer, sizeof(buffer), &got, nullptr)
                    || got == 0)
                {
                    break;
                }
                sink.append(buffer, got);
                if (tap.on_chunk)
                {
                    tap.on_chunk(buffer, got);
                }
            }
            pipe.reset();
            if (tap.on_finish)
            {
                tap.on_finish();
            }
        };
        std::optional<std::jthread> out_reader;
        std::optional<std::jthread> err_reader;
        if (out.read.valid())
        {
            out_reader.emplace(
                drain,
                std::move(out.read),
                std::ref(result.out),
                std::cref(spec.out_tap));
        }
        if (err.read.valid())
        {
            err_reader.emplace(
                drain,
                std::move(err.read),
                std::ref(result.err),
                std::cref(spec.err_tap));
        }

        if (spec.kill_after.has_value())
        {
            const std::int64_t raw = spec.kill_after->count();
            const DWORD        ceiling = static_cast<DWORD>(
                raw <= 0 ? 0
                         : std::min<std::int64_t>(
                               raw,
                               static_cast<std::int64_t>(0x7FFFFFFF)));
            if (WaitForSingleObject(child.get(), ceiling) == WAIT_TIMEOUT)
            {
                result.timed_out = true;
                TerminateProcess(child.get(), WAIT_TIMEOUT);
                WaitForSingleObject(child.get(), 5'000);
            }
        }
        else
        {
            WaitForSingleObject(child.get(), INFINITE);
        }
        if (out_reader.has_value())
        {
            out_reader->join();
        }
        if (err_reader.has_value())
        {
            err_reader->join();
        }
        DWORD code = 0;
        GetExitCodeProcess(child.get(), &code);
        result.exit_code = static_cast<int>(code);
        return result;
    }

#else
    namespace detail
    {
        /// 写端不能泄漏到其他子进程，否则读端要等那些进程退出才看到 EOF。
        [[nodiscard]]
        inline auto child_pipe() noexcept -> PipePair
        {
            int raw[2];
            if (::pipe2(raw, O_CLOEXEC) != 0)
            {
                return {};
            }
            return {handle::Owned::adopt(raw[0]), handle::Owned::adopt(raw[1])};
        }

        /// 工作目录只在子进程里切换。独立进程组让超时终止同时覆盖 clang -cc1。
        inline auto spawn_driver(
            pid_t&             pid,
            char* const*       argv,
            const std::string& cwd,
            int                out,
            int                err) noexcept -> int
        {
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
            rc = ::posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
            if (rc == 0)
            {
                rc = ::posix_spawnattr_setpgroup(&attr, 0);
            }
            if (rc == 0 && !cwd.empty())
            {
                rc = ::posix_spawn_file_actions_addchdir_np(
                    &actions,
                    cwd.c_str());
            }
            if (rc == 0)
            {
                rc = ::posix_spawn_file_actions_adddup2(
                    &actions,
                    out,
                    STDOUT_FILENO);
            }
            if (rc == 0)
            {
                rc = ::posix_spawn_file_actions_adddup2(
                    &actions,
                    err,
                    STDERR_FILENO);
            }
            if (rc == 0)
            {
                rc = ::posix_spawn_file_actions_addopen(
                    &actions,
                    STDIN_FILENO,
                    "/dev/null",
                    O_RDONLY,
                    0);
            }
#if defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2, 34)
            if (rc == 0)
            {
                rc = ::posix_spawn_file_actions_addclosefrom_np(&actions, 3);
            }
#endif
#endif
            if (rc == 0)
            {
                rc = ::posix_spawnp(
                    &pid,
                    argv[0],
                    &actions,
                    &attr,
                    argv,
                    native_environment());
            }
            ::posix_spawnattr_destroy(&attr);
            ::posix_spawn_file_actions_destroy(&actions);
            return rc;
        }

        /// 尚未回收时若超时、读取出错或字符串分配抛异常，终止进程组并回收直接子进程。
        struct RunningChild
        {
            pid_t pid;
            ~RunningChild()
            {
                if (pid > 0)
                {
                    ::kill(-pid, SIGKILL);
                    while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR)
                    {
                    }
                }
            }
        };
    } // namespace detail

    /// 每轮每路最多读一块，确保连续输出时仍能检查另一路和超时。
    [[nodiscard]]
    inline auto run_child(const ChildRunSpec& spec) -> ChildRunResult
    {
        using namespace std::chrono;
        ChildRunResult   result;
        detail::PipePair out = detail::child_pipe();
        detail::PipePair err = detail::child_pipe();
        if (!out.valid() || !err.valid())
        {
            return result;
        }
        result.pipes_ok = true;
        if (spec.argv.empty() || spec.argv.front().empty())
        {
            result.spawn_error = EINVAL;
            return result;
        }
        std::vector<char*> argv;
        argv.reserve(spec.argv.size() + 1);
        for (const auto& arg : spec.argv)
        {
            argv.push_back(const_cast<char*>(arg.c_str()));
        }
        argv.push_back(nullptr);
        pid_t pid = -1;
        result.spawn_error = detail::spawn_driver(
            pid,
            argv.data(),
            spec.cwd,
            out.write.get(),
            err.write.get());
        if (result.spawn_error != 0)
        {
            return result;
        }
        detail::RunningChild child{pid};
        result.started = true;
        out.write.reset();
        err.write.reset();
        const auto deadline = spec.kill_after
                                  ? steady_clock::now()
                                        + std::clamp(
                                            *spec.kill_after,
                                            milliseconds::zero(),
                                            milliseconds{0x7fffffff})
                                  : steady_clock::time_point::max();
        pollfd     streams[] = {
            {out.read.get(), POLLIN, 0},
            {err.read.get(), POLLIN, 0}};
        std::string* sinks[] = {&result.out, &result.err};
        for (;;)
        {
            // 两路 EOF 后才回收，确保仍有后代持写端时可以安全地终止原进程组。
            const bool eof = streams[0].fd < 0 && streams[1].fd < 0;
            if (eof)
            {
                int         status = 0;
                const pid_t done =
                    ::waitpid(pid, &status, spec.kill_after ? WNOHANG : 0);
                if (done == pid || (done < 0 && errno == ECHILD))
                {
                    child.pid = -1;
                    if (done == pid && WIFEXITED(status))
                    {
                        result.exit_code = WEXITSTATUS(status);
                    }
                    else if (done == pid && WIFSIGNALED(status))
                    {
                        result.exit_code = 128 + WTERMSIG(status);
                    }
                    return result;
                }
                if (done < 0)
                {
                    if (errno == EINTR)
                    {
                        continue;
                    }
                    return result;
                }
            }
            int wait_ms = -1;
            if (spec.kill_after)
            {
                const auto remaining =
                    ceil<milliseconds>(deadline - steady_clock::now());
                if (remaining <= milliseconds::zero())
                {
                    result.timed_out = true;
                    result.exit_code = 128 + SIGKILL;
                    return result;
                }
                // 子进程可能先关掉两路输出再继续运行，此时还需定期检查退出状态。
                wait_ms = static_cast<int>(remaining.count());
                if (eof)
                {
                    wait_ms = std::min(wait_ms, 2);
                }
            }
            if (::poll(streams, 2, wait_ms) < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                return result;
            }
            for (std::size_t i = 0; i < 2; ++i)
            {
                if (streams[i].revents == 0)
                {
                    continue;
                }
                char       buffer[16384];
                const auto n = ::read(streams[i].fd, buffer, sizeof(buffer));
                if (n > 0)
                {
                    sinks[i]->append(buffer, static_cast<std::size_t>(n));
                }
                else if (n == 0)
                {
                    streams[i].fd = -1;
                }
                else if (errno != EINTR)
                {
                    return result;
                }
            }
        }
    }
#endif // defined(_WIN32)

} // namespace cg::util::platform
