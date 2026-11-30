module;
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

/**
 * @module cg.util.platform.childrun
 *
 * @brief 配置化子进程捕获原语（仅 Windows）：派生、捕获或透传、等待或到点终止、
 *        收割。
 */
export module cg.util.platform.childrun;

import std;
import cg.util.handle;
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

    /**
     * @brief 捕获原语的完整配置：四份骨架的全部刻意差异都参数化在此。
     *
     * @internal
     * cmdline 由调用方完成全部引号拼装传入（各调用面的引号方言不同：
     * 驱动器给 exe 裸引号、vswhere 拼预引号的 args_text、被包装 Rebuild
     * 逐参数 quote 后追加逐字 extra）。application 为 nullopt 时
     * lpApplicationName 传 nullptr——裸名（cmd.exe、PATH 上的 vswhere.exe）
     * 必须交给 CreateProcess 的标准 PATH 搜索；有值时禁用搜索按全路径
     * 派生。env_block 为空串时继承本进程环境；非空时必须是双 NUL 结尾的
     * CREATE_UNICODE_ENVIRONMENT 布局（调用方负责构造）。kill_after 有值
     * 表示带硬上限的等待，到点终止子进程（驱动器形态：任何运行都不得
     * 永久挂起索引）；无值表示无限等待（讯问/构建/转发三形态）。超时值
     * 非正数按 0 处理（即刻判超时），上限被钳到 0x7FFFFFFF 毫秒。
     */
    struct ChildRunSpec
    {
        std::wstring                cmdline;
        std::optional<std::wstring> application;
        std::wstring                cwd;
        std::wstring                env_block;
        ChildStdin                  stdin_mode = ChildStdin::NullHandle;
        bool                        capture_stdout = true;
        bool                        capture_stderr = true;
        /// wrap 透传形态：不建管道、不设 STARTF_USESTDHANDLES，子进程按
        /// 句柄继承直通本进程的 stdio（此刻 capture/stdin 字段被忽略）。
        bool                                     inherit_parent_stdio = false;
        bool                                     create_no_window = true;
        std::optional<std::chrono::milliseconds> kill_after;
        DrainTap                                 out_tap;
        DrainTap                                 err_tap;
    };

    /**
     * @brief 捕获原语的运行结果。
     *
     * @internal
     * pipes_ok=false 表示管道创建失败（此时 started 必为 false；被包装
     * Rebuild 的调用方据此抛"无法建管道"，与派生失败区分）。spawn_error
     * 是派生失败时的 GetLastError（在关闭任何句柄之前取好；wrap 形态的
     * 调用方把它编进错误行）。timed_out 仅在 kill_after 有值且到点时为
     * 真——终止路径的 exit_code 是 TerminateProcess 的约定码。
     */
    struct ChildRunResult
    {
        bool        pipes_ok = false;
        bool        started = false;
        bool        timed_out = false;
        int         exit_code = -1;
        DWORD       spawn_error = 0;
        std::string out;
        std::string err;
    };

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
     * 仅 Windows：合一前的四份骨架（驱动器讯问、vswhere 讯问、被包装
     * Rebuild、wrap 透传）全部是 Windows-only 调用面，本原语是对它们的
     * 收敛而非新平台功能；可移植的捕获族仍是 capture_exec /
     * capture_exec_timed（两分支皆实现，供 hook 路径跨平台使用）。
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
        // 管道取到即交给拥有者：哪一条没建成都直接返回，已建成的各端随
        // 本作用域的析构关闭。
        detail::PipePair in;
        detail::PipePair out;
        detail::PipePair err;
        bool             pipes_ok = true;
        if (use_std_handles && spec.stdin_mode == ChildStdin::EofPipe)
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
            switch (spec.stdin_mode)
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
        // CreateProcessW 可能写入命令行与环境块缓冲，本进程只持有 const
        // 配置，两处都拷出可写副本。
        std::wstring        cmdline = spec.cmdline;
        std::wstring        env_block = spec.env_block;
        PROCESS_INFORMATION process{};
        const BOOL          ok = CreateProcessW(
            spec.application ? spec.application->c_str() : nullptr,
            cmdline.data(),
            nullptr,
            nullptr,
            TRUE,
            flags,
            env_block.empty() ? nullptr : env_block.data(),
            spec.cwd.empty() ? nullptr : spec.cwd.c_str(),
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

#endif // defined(_WIN32)

} // namespace cg::util::platform
