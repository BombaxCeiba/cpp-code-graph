module;
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#include <psapi.h>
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
 * @module cg.util.platform.process
 *
 * @brief 进程探针：进程号与存活、创建以来的时长、工作集与软裁剪、标准输入形态、
 *        系统代码页、一次性混合数。
 */
export module cg.util.platform.process;

import std;
import cg.util.handle;

export namespace cg::util::platform
{

    /**
     * @brief 系统当前 ANSI 代码页对应的输入字符集名（clang -finput-charset
     *        的取值），探不到或映射未知时为空串。
     *
     * 运行时探测（Windows GetACP），绝不硬编码：同一二进制装在不同区域的
     * 机器上各自拿到正确的字符集。常见页给规范名，未知页回退 "CP`<n>`"
     * （iconv 家族的通用别名拼写）。65001（UTF-8 系统）返回空——追加
     * -finput-charset=UTF-8 没有信息量，调用方按"已对齐"处理。非 Windows
     * 无系统 ANSI 代码页概念，恒空（调用方不加旗标）。
     */
    [[nodiscard]]
    inline auto ansi_input_charset() -> std::string
    {
#if defined(_WIN32)
        const UINT cp = GetACP();
        switch (cp)
        {
        case 936:
            return "GBK";
        case 950:
            return "Big5";
        case 932:
            return "Shift_JIS";
        case 949:
            return "EUC-KR";
        case 65001:
            return {};
        default:
            if (cp >= 1250 && cp <= 1258)
            {
                return std::format("windows-{}", cp);
            }
            return std::format("CP{}", cp);
        }
#else
        return {};
#endif
    }

    /**
     * @brief stdin 是管道或常规文件重定向而非交互式控制台时为 true。
     *
     * ccg changes 在该情形下把 stdin 读作变更路径列表；交互式调用绝不能
     * 挂在 stdin 上等待。
     *
     * @internal
     * 控制台的判定用 GetConsoleMode 而非 _isatty：Windows 上 NUL 设备
     * （以及一切字符设备）也会让 _isatty 返回非零，否则 `ccg changes < NUL`
     * 会被误判成交互式。int 转指针正是 _get_osfhandle 的 CRT 惯用法；悲观
     * 告警不适用于每进程只跑一次的句柄探测。
     */
    [[nodiscard]]
    inline auto stdin_is_piped() -> bool
    {
#if defined(_WIN32)
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        const auto console = reinterpret_cast<HANDLE>(_get_osfhandle(0));
        if (console == INVALID_HANDLE_VALUE)
        {
            return true; // 连 stdin 句柄都没有：必非控制台
        }
        DWORD mode = 0;
        return GetConsoleMode(console, &mode) == 0;
#else
        return isatty(STDIN_FILENO) == 0;
#endif
    }

    /**
     * @brief 调用进程的进程 id。
     *
     * 用作 `ccg update`
     * 认领持有者令牌的人类可读一半（租约协议：令牌只指名持有者）：
     * 只指名持有认领的是谁，从不是存活检查（租约时间戳才是权威——已死
     * 持有者的认领会过期并被窃取）。
     */
    [[nodiscard]]
    inline auto current_pid() -> std::int64_t
    {
#if defined(_WIN32)
        return static_cast<std::int64_t>(GetCurrentProcessId());
#else
        return static_cast<std::int64_t>(::getpid());
#endif
    }

    /**
     * @brief 调用进程当前工作集大小（MB），取不到为 -1。
     *
     * 波尾软裁剪的打点面：Windows 经 GetProcessMemoryInfo 读
     * WorkingSetSize；POSIX 分支恒回 -1（该平台无裁剪协同，打印侧
     * 据此隐藏打点字段）。
     */
    [[nodiscard]]
    inline auto working_set_mb() -> double
    {
#if defined(_WIN32)
        PROCESS_MEMORY_COUNTERS counters{};
        if (GetProcessMemoryInfo(
                GetCurrentProcess(),
                &counters,
                sizeof(counters))
            == 0)
        {
            return -1.0;
        }
        return static_cast<double>(counters.WorkingSetSize) / (1024.0 * 1024.0);
#else
        return -1.0;
#endif
    }

    /**
     * @brief 软裁剪：把调用进程工作集里能挪走的页全部还回操作系统。
     *
     * 只降物理驻留（挪走的页进系统备用名单，下次访问经软缺页微秒级
     * 取回），不释放任何分配——提交内存不变。必须在内存最低点调用
     * （波式拆解+释放刚完成时）：波峰调用会把活数据一并踢出，热页
     * 软缺页重填白付代价。尽力而为，失败静默（锁定页等残留属正常）。
     * POSIX 分支空操作。
     */
    inline void trim_working_set()
    {
#if defined(_WIN32)
        (void)::EmptyWorkingSet(::GetCurrentProcess());
#endif
    }

    /**
     * @brief 一次性用途的不碰撞混合数（时钟 ^ 单调计数 × 黄金比例 ^ pid）。
     *
     * 仓内 nonce 配方的唯一定义（收敛昔日临时文件名与 hook 挂起文件名
     * 各写一份的分叉）；消费方按用途截取低位（12 位十六进制等）。
     */
    [[nodiscard]]
    inline auto make_nonce() -> std::uint64_t
    {
        static std::atomic<std::uint64_t> counter{0};
        const std::uint64_t               sequence =
            counter.fetch_add(1, std::memory_order_relaxed);
        const auto ticks = static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        return ticks ^ (sequence * 0x9e3779b97f4a7c15ULL)
               ^ (static_cast<std::uint64_t>(current_pid()) << 32);
    }

    namespace detail
    {

        /**
         * @brief 本模块静态初始化时记录的时刻——POSIX 上无 /proc 时的兜底基线。
         *
         * @internal
         * 模块静态初始化先于 main，但镜像加载与动态库初始化已经发生，所以它
         * 只是"进程已存活时长"的下界（会低估启动阶段），不是真实创建时刻。
         */
        inline const auto EARLIEST_STATIC_INIT =
            std::chrono::steady_clock::now();

        [[nodiscard]]
        inline auto earliest_static_elapsed() -> std::chrono::milliseconds
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - EARLIEST_STATIC_INIT);
        }

#if defined(_WIN32)
        /** @brief FILETIME 的 100 ns 刻度合并为 64 位值。 */
        [[nodiscard]]
        inline auto filetime_ticks(const FILETIME& value) -> std::uint64_t
        {
            ULARGE_INTEGER combined{};
            combined.LowPart = value.dwLowDateTime;
            combined.HighPart = value.dwHighDateTime;
            return combined.QuadPart;
        }

        /**
         * @brief GetProcessTimes 的创建时刻与当前系统时间的差额（毫秒）。
         *
         * @internal 系统时钟回拨时 current <= creation，返回 0——这本身不能
         * 当作"进程还很年轻"，调用方必须与单调时钟基准取上界。
         */
        [[nodiscard]]
        inline auto creation_wall_elapsed_ms() -> std::uint64_t
        {
            FILETIME created{};
            FILETIME exited{};
            FILETIME kernel{};
            FILETIME user{};
            if (GetProcessTimes(
                    GetCurrentProcess(),
                    &created,
                    &exited,
                    &kernel,
                    &user)
                == 0)
            {
                return 0;
            }
            FILETIME now{};
            GetSystemTimeAsFileTime(&now);
            const std::uint64_t creation = filetime_ticks(created);
            const std::uint64_t current = filetime_ticks(now);
            if (current <= creation)
            {
                return 0;
            }
            // FILETIME 的 1 ms = 10,000 个 100 ns 刻度。
            return (current - creation) / 10'000;
        }

        /**
         * @brief 静态初始化时的创建基准快照。
         *
         * @internal 墙钟差额在静态初始化时已经包含镜像加载与 DLL 初始化；
         * 此后再叠加单调时钟（QPC 与 GetTickCount64 取较大者）的增量，就是
         * 系统时钟被回拨时仍然可靠、只增不减的保守上界。
         */
        struct CreationBaseline
        {
            std::uint64_t wall_elapsed_ms = 0;
            std::uint64_t tick_ms = 0;
            std::uint64_t qpc_ticks = 0;
            std::uint64_t qpc_frequency = 0;
        };

        /// @brief 静态初始化时刻的创建基线快照（墙钟差额、滴答数、性能计数）。
        [[nodiscard]]
        inline auto make_creation_baseline() -> CreationBaseline
        {
            CreationBaseline baseline;
            baseline.wall_elapsed_ms = creation_wall_elapsed_ms();
            baseline.tick_ms = GetTickCount64();
            LARGE_INTEGER counter{};
            LARGE_INTEGER frequency{};
            if (QueryPerformanceCounter(&counter) != 0
                && QueryPerformanceFrequency(&frequency) != 0
                && frequency.QuadPart > 0)
            {
                baseline.qpc_ticks =
                    static_cast<std::uint64_t>(counter.QuadPart);
                baseline.qpc_frequency =
                    static_cast<std::uint64_t>(frequency.QuadPart);
            }
            return baseline;
        }

        // 非 inline：仅本模块单元内消费的具名常量（const 命名空间作用域
        // 隐含内部链接）；MSVC 模块单元对 import-only inline 变量不发射
        // COMDAT（见 db.sqlpp.anchor.cpp 先例），去掉 inline 使符号在本地
        // obj 内解析，clang 侧行为不变。
        const auto CREATION_BASELINE = make_creation_baseline();

        /** @brief QPC 自静态基准以来的毫秒增量；不可用时为 0。 */
        [[nodiscard]]
        inline auto qpc_elapsed_ms() -> std::uint64_t
        {
            if (CREATION_BASELINE.qpc_frequency == 0)
            {
                return 0;
            }
            LARGE_INTEGER counter{};
            if (QueryPerformanceCounter(&counter) == 0)
            {
                return 0;
            }
            const std::uint64_t current =
                static_cast<std::uint64_t>(counter.QuadPart);
            if (current < CREATION_BASELINE.qpc_ticks)
            {
                return 0;
            }
            return static_cast<std::uint64_t>(
                (static_cast<double>(current - CREATION_BASELINE.qpc_ticks)
                 * 1000.0)
                / static_cast<double>(CREATION_BASELINE.qpc_frequency));
        }
#endif

    } // namespace detail

    /**
     * @brief 本进程从**真实创建时刻**起已经过的时长。
     *
     * `ccg hook` 的绝对截止以此为基准：镜像加载、DLL/共享库初始化与
     * 杀软扫描都算在预算之内，而不是从模块静态初始化才开始计时。
     *
     * @internal
     * Windows：GetProcessTimes 返回的创建时间（FILETIME，UTC）与
     * GetSystemTimeAsFileTime 的当前时间相减；两者都是 100 ns 刻度，
     * 差额包含镜像加载与 DLL 初始化。该差额完全依赖墙钟，系统时钟被
     * 回拨时会读出 0 甚至负数——若直接采用会把已用预算重置。因此与
     * 静态初始化时的基准（当时的墙钟差额 + QPC/GetTickCount64 单调
     * 增量）取较大者：回拨时继续沿用保守上界（只增不减），正常时两者
     * 一致。GetProcessTimes 不可用时退回静态初始化基准（此时等于
     * detail::EARLIEST_STATIC_INIT 的单调增量，是下界）。
     *
     * Linux：/proc/self/stat 的 starttime（字段 22，自开机起的时钟滴答）
     * 与 /proc/uptime 的开机时长相减，得到真实已存活时长。comm 字段可能
     * 含空格与右括号，故从最后一个 ')' 之后开始数字段。
     *
     * 其它 POSIX（含 macOS）：没有可靠的免权限创建时刻接口，退回模块
     * 静态初始化——这是 best-effort，只保证是从本进程内可观察到的尽早
     * 时刻起算，仍可能低估镜像加载时间。调用方（hook 预算）据此留出
     * 更大的安全余量即可；平台差异已在各平台实现处如实标注。
     */
    [[nodiscard]]
    inline auto process_elapsed_since_creation() -> std::chrono::milliseconds
    {
#if defined(_WIN32)
        const std::uint64_t wall_elapsed = detail::creation_wall_elapsed_ms();
        // 单调增量：GetTickCount64 与 QPC 交叉校验，取较大者，避免任一
        // 来源的倒退/精度问题把基准拉小。
        std::uint64_t monotonic_elapsed = 0;
        if (const std::uint64_t ticks = GetTickCount64();
            ticks >= detail::CREATION_BASELINE.tick_ms)
        {
            monotonic_elapsed = ticks - detail::CREATION_BASELINE.tick_ms;
        }
        monotonic_elapsed =
            std::max(monotonic_elapsed, detail::qpc_elapsed_ms());
        const std::uint64_t conservative =
            detail::CREATION_BASELINE.wall_elapsed_ms + monotonic_elapsed;
        // 系统时钟回拨让 wall_elapsed 变小/归零时，保守上界继续计时；
        // 正常时钟下墙钟差额与它一致或更大（前跳方向也取较大者）。
        const std::uint64_t elapsed = std::max(wall_elapsed, conservative);
        return std::chrono::milliseconds{
            static_cast<std::chrono::milliseconds::rep>(elapsed)};
#elif defined(__linux__)
        std::ifstream stat_file{"/proc/self/stat"};
        std::string   stat_line;
        if (std::getline(stat_file, stat_line))
        {
            const std::size_t comm_end = stat_line.rfind(')');
            if (comm_end != std::string::npos)
            {
                std::istringstream fields{stat_line.substr(comm_end + 1)};
                std::string        token;
                bool               complete = true;
                for (int field = 3; field <= 22; ++field)
                {
                    if (!(fields >> token))
                    {
                        complete = false;
                        break;
                    }
                }
                if (complete)
                {
                    const long long start_ticks = std::atoll(token.c_str());
                    const long      hz = ::sysconf(_SC_CLK_TCK);
                    std::ifstream   uptime_file{"/proc/uptime"};
                    double          uptime_seconds = 0.0;
                    if (hz > 0 && (uptime_file >> uptime_seconds))
                    {
                        const double elapsed_seconds =
                            uptime_seconds
                            - static_cast<double>(start_ticks)
                                  / static_cast<double>(hz);
                        if (elapsed_seconds <= 0.0)
                        {
                            return std::chrono::milliseconds{0};
                        }
                        return std::chrono::duration_cast<
                            std::chrono::milliseconds>(
                            std::chrono::duration<double>{elapsed_seconds});
                    }
                }
            }
        }
        return detail::earliest_static_elapsed();
#else
        return detail::earliest_static_elapsed();
#endif
    }

    /**
     * @brief 给定进程 id 的进程当前是否仍存活。
     *
     * `ccg update` 的声明持有者记号内嵌 pid（`update_claim_token`）：租约
     * 存在只为覆盖活着的持有者——持有进程被宿主超时杀死后，其租约仍是
     * 未来时间戳，单看 `lease_until` 会把已死进程当作活持有者，队列因此
     * 停滞直到租约自然到期。本探针让下一个更新者立即接管孤儿声明。
     *
     * @internal
     * 只作否定判断：报 "死" 必须是确定的（Windows 打开进程成功且退出码
     * 非 STILL_ACTIVE；POSIX kill(pid, 0) 给出 ESRCH）。权限不足、查询失败
     * 一律按 "活" 处理——把权限墙误判成死亡会抢走真正持有者的声明，比多
     * 等一个租约糟得多。pid <= 0 是无效 id，报死（调用方据此忽略解析失败）
     * 但 holder 无 pid 的调用方根本不会走到这里。
     * Windows 分支：PROCESS_QUERY_LIMITED_INFORMATION 是 GetExitCodeProcess
     * 所需的最小权限；ERROR_ACCESS_DENIED 说明进程存在但被保护，按活处理。
     */
    [[nodiscard]]
    inline auto process_alive(std::int64_t pid) -> bool
    {
        if (pid <= 0)
        {
            return false;
        }
#if defined(_WIN32)
        const handle::Owned process = handle::Owned::adopt(OpenProcess(
            PROCESS_QUERY_LIMITED_INFORMATION,
            FALSE,
            static_cast<DWORD>(pid)));
        if (!process.valid())
        {
            return GetLastError() == ERROR_ACCESS_DENIED;
        }
        DWORD      code = 0;
        const bool queried = GetExitCodeProcess(process.get(), &code) != 0;
        return queried && code == STILL_ACTIVE;
#else
        if (pid > static_cast<std::int64_t>(std::numeric_limits<pid_t>::max()))
        {
            return false; // 超出 pid_t：必不存在（也避免负值变成进程组）
        }
        if (::kill(static_cast<pid_t>(pid), 0) == 0)
        {
            return true;
        }
        return errno == EPERM;
#endif
    }

} // namespace cg::util::platform
