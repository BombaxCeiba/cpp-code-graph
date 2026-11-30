module;
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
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
// 进程环境块的全局变量：各平台的头文件未必声明它，这里自行声明。
extern "C" char** environ;
#endif

/**
 * @module cg.util.platform.exec
 *
 * @brief 子进程捕获：管道辅助、只捕获标准输出的执行、带超时的执行（临时文件重定
 *        向）。
 */
export module cg.util.platform.exec;

import std;
import cg.util.handle;
import cg.util.platform.environment;

export namespace cg::util::platform
{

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

        /**
         * @brief 建一对管道；有一端没建成，两端都为空。
         *
         * @internal 不抛、不分配堆内存：子进程派生的热路径专用。
         */
        [[nodiscard]]
        inline auto make_pipe() noexcept -> PipePair
        {
            int      raw[2] = {-1, -1};
            PipePair pair;
            if (::pipe(raw) == 0)
            {
                pair.read = handle::Owned::adopt(raw[0]);
                pair.write = handle::Owned::adopt(raw[1]);
            }
            return pair;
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
     * 参数不得内嵌引号或 NUL（调用方早在到达这里之前就会拒绝）。Windows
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
        std::wstring cmdline = quote_for_command_line(exe.wstring());
        for (const std::string& arg : args)
        {
            cmdline += L" ";
            cmdline += quote_for_command_line(widen_utf8(arg));
        }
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
        const std::string        exe_native = exe.native();
        std::vector<std::string> storage;
        storage.reserve(args.size() + 1);
        storage.push_back(exe_native);
        for (const std::string& arg : args)
        {
            storage.push_back(arg);
        }
        const pid_t pid = ::fork();
        if (pid == 0)
        {
            // 子进程：我方的读端不要；写端挪到标准输出之后关闭，随即
            // 执行新程序。
            pipe.read.reset();
            ::dup2(pipe.write.get(), STDOUT_FILENO);
            pipe.write.reset();
            std::vector<char*> argv;
            argv.reserve(storage.size() + 1);
            for (const std::string& arg : storage)
            {
                argv.push_back(const_cast<char*>(arg.c_str()));
            }
            argv.push_back(nullptr);
            ::execv(exe_native.c_str(), argv.data());
            ::_exit(127); // exec 失败：子进程内没有可为之事
        }
        if (pid < 0)
        {
            return std::nullopt;
        }
        // 父进程只留读端：留着写端，读端永远等不到文件尾。
        pipe.write.reset();
        char    buffer[4096];
        ssize_t got = 0;
        while ((got = ::read(pipe.read.get(), buffer, sizeof(buffer))) > 0)
        {
            captured.out.append(buffer, static_cast<std::size_t>(got));
        }
        int status = 0;
        if (::waitpid(pid, &status, 0) == pid && WIFEXITED(status))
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
                    ::open(name.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
                if (fd.valid())
                {
                    // 先 unlink：父进程超时/退出都不会留下可被他人看到的
                    // 文件；描述符仍可读写，空间随最后一个引用关闭而释放。
                    ::unlink(name.c_str());
                    return fd;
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

            // exec 失败哨兵：写端带 FD_CLOEXEC，exec 成功即在子进程里关闭，
            // 父进程读端看到 EOF；失败时子进程先把 errno 写进来。没有它，
            // fork 成功而 execv 失败会以 exit 127/空输出伪装成"已启动"。
            PipePair   exec_ctl = make_pipe();
            const bool have_exec_ctl = exec_ctl.valid();
            if (have_exec_ctl)
            {
                (void)::fcntl(exec_ctl.read.get(), F_SETFD, FD_CLOEXEC);
                (void)::fcntl(exec_ctl.write.get(), F_SETFD, FD_CLOEXEC);
            }

            const std::string        exe_native = exe.native();
            std::vector<std::string> storage;
            storage.reserve(args.size() + 1);
            storage.push_back(exe_native);
            for (const std::string& arg : args)
            {
                storage.push_back(arg);
            }
            const pid_t pid = ::fork();
            if (pid == 0)
            {
                if (have_exec_ctl)
                {
                    exec_ctl.read.reset();
                }
                // 新会话：脱离父进程的进程组与控制终端，父进程退出后继续运行。
                (void)::setsid();
                handle::Owned dev_null =
                    handle::Owned::adopt(::open("/dev/null", O_RDONLY));
                if (dev_null.valid())
                {
                    ::dup2(dev_null.get(), STDIN_FILENO);
                    if (dev_null.get() > STDERR_FILENO)
                    {
                        dev_null.reset();
                    }
                }
                ::dup2(out_fd.get(), STDOUT_FILENO);
                ::dup2(err_fd.get(), STDERR_FILENO);
                if (out_fd.get() > STDERR_FILENO)
                {
                    out_fd.reset();
                }
                if (err_fd.get() > STDERR_FILENO)
                {
                    err_fd.reset();
                }
                // 关闭 3 号以上全部 fd：detached 子进程不得继承宿主的管道/套接
                // 字写端，否则宿主读端要等后台 update 退出才见到 EOF。stdin/
                // stdout/stderr 已换成 /dev/null 与临时文件。Linux 用
                // /proc/self/fd 精确枚举；其它 POSIX 扫描 RLIMIT_NOFILE。
                // 继承来的描述符不是这里取用的资源，逐个交给拥有型对象再
                // 立即复位，是为了让关闭调用只出现在拥有者那里。
#if defined(__linux__)
                if (handle::OwnedPtr<DIR, handle::DirDeleter> fds =
                        handle::OwnedPtr<DIR, handle::DirDeleter>::adopt(
                            ::opendir("/proc/self/fd")))
                {
                    const int scan = ::dirfd(fds.get());
                    while (const dirent* entry = ::readdir(fds.get()))
                    {
                        const int fd = std::atoi(entry->d_name);
                        if (fd > STDERR_FILENO && fd != scan
                            && (!have_exec_ctl || fd != exec_ctl.write.get()))
                        {
                            handle::Owned::adopt(fd).reset();
                        }
                    }
                }
                else
#endif
                {
                    long limit = ::sysconf(_SC_OPEN_MAX);
                    if (limit < 0 || limit > 65536)
                    {
                        limit = 65536;
                    }
                    for (int fd = STDERR_FILENO + 1;
                         fd < static_cast<int>(limit);
                         ++fd)
                    {
                        if (have_exec_ctl && fd == exec_ctl.write.get())
                        {
                            continue; // 哨兵写端：exec 成功时由 FD_CLOEXEC 关闭
                        }
                        handle::Owned::adopt(fd).reset();
                    }
                }
                std::vector<char*> argv;
                argv.reserve(storage.size() + 1);
                for (const std::string& arg : storage)
                {
                    argv.push_back(const_cast<char*>(arg.c_str()));
                }
                argv.push_back(nullptr);
                ::execv(exe_native.c_str(), argv.data());
                if (have_exec_ctl)
                {
                    const int exec_errno = errno;
                    (void)::write(
                        exec_ctl.write.get(),
                        &exec_errno,
                        sizeof(exec_errno));
                }
                ::_exit(127);
            }
            if (have_exec_ctl)
            {
                // 父进程只留读端：自己攥着写端，读端就永远等不到文件尾。
                exec_ctl.write.reset();
            }
            if (pid < 0)
            {
                return result;
            }
            result.started = true;
            result.child_pid = static_cast<std::int64_t>(pid);
            // exec 前的关闭循环保证子进程只拿到 0/1/2。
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
                    break; // 无法再观察（ECHILD 等）：按已分离处理
                }
                if (std::chrono::steady_clock::now() - start >= timeout)
                {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{5});
            }
            // 哨兵判定：4 字节 errno = execv 失败（子进程从未变成目标程序）；
            // EOF（0 字节）或 EAGAIN（超时前还没轮到它 exec）都按已启动处理。
            bool exec_failed = false;
            if (have_exec_ctl)
            {
                int     exec_errno = 0;
                ssize_t got = -1;
                do
                {
                    got = ::read(
                        exec_ctl.read.get(),
                        &exec_errno,
                        sizeof(exec_errno));
                } while (got < 0 && errno == EINTR);
                exec_failed = got == static_cast<ssize_t>(sizeof(exec_errno));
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
                result.timed_out = true; // 不 kill、不 wait：让它跑完
            }
            if (exec_failed
                || (!have_exec_ctl && reaped && result.exit_code == 127
                    && result.out.empty() && result.err.empty()))
            {
                // 没有可观察的输出、且退出码正是 execv 失败约定值：保守地
                // 报"未启动"，绝不向 hook 谎报"已入库"。
                result.started = false;
                result.timed_out = false;
                result.exit_code = -1;
                result.child_pid = 0;
                result.out.clear();
                result.err.clear();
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
     * 有）；父进程用 waitpid(WNOHANG) 轮询，不 kill、超时后不再 wait。
     */
    [[nodiscard]]
    inline auto capture_exec_timed(
        const std::filesystem::path&    exe,
        const std::vector<std::string>& args,
        std::chrono::milliseconds       timeout) -> TimedExecResult
    {
#if defined(_WIN32)
        std::wstring cmdline = quote_for_command_line(exe.wstring());
        for (const std::string& arg : args)
        {
            cmdline += L" ";
            cmdline += quote_for_command_line(widen_utf8(arg));
        }
        return detail::capture_exec_timed_windows(cmdline, timeout);
#else
        return detail::capture_exec_timed_posix(exe, args, timeout);
#endif
    }

} // namespace cg::util::platform
