/**
 * @module cg.cli.hook.childproc
 *
 * @brief 钩子家族的子进程派生与时间预算：派生 ccg 子进程取 JSON 应答、
 *        总预算与截止探针、应答信封。
 *
 * @internal 家族里唯一的条件编译块在这里：总预算按平台取 9 秒或 8 秒。
 *           环境变量的读法住在正则查询单元里，这里不抄第二份。
 */
export module cg.cli.hook.childproc;

import std;
import cg.util;
import cg.util.cstd;
import cg.cli.hook.lookup;

export namespace cg::cli
{
    namespace detail
    {
        namespace fs = std::filesystem;
        namespace json = cg::util::json;

        /**
         * @brief 从捕获的子进程输出提取一份 JSON 文档：机器模式恰在 stdout
         *        打印一行，故区间取首个 '{' 到末个 '}'，周围他物忽略。
         */
        [[nodiscard]]
        auto parse_child_json(const std::string& captured)
            -> std::optional<json::Document>
        {
            const std::size_t brace = captured.find('{');
            const std::size_t last = captured.rfind('}');
            if (brace == std::string::npos || last == std::string::npos
                || last <= brace)
            {
                return std::nullopt;
            }
            try
            {
                return json::Document::parse(
                    std::string_view{
                        captured.data() + brace,
                        last - brace + 1});
            }
            catch (const std::exception&)
            {
                return std::nullopt;
            }
        }

        /**
         * @brief 测试注入：让本模块的全部子进程派生立即以"未启动"失败。
         *
         * @internal
         * 生产路径绝不设置该变量。单测用它覆盖 `started=false` 的诚实分支
         * （文案 + 直接入队兜底）而不真的派生 ccg——测试二进制不是 ccg，
         * 派生它只会递归跑测试。
         */
        [[nodiscard]]
        auto hook_child_start_failure_injected() -> bool
        {
            const auto env =
                cg::util::cstd::get_env("CCG_HOOK_TEST_FAIL_CHILD_START");
            return env.has_value() && *env == "1";
        }

        /**
         * @brief 测试注入：让带超时的子进程调用假装"一直在跑"。
         *
         * @internal
         * 返回的非空值表示要模拟的 update 运行时长：超过 timeout 即按超时
         * 分支返回（睡眠恰好 timeout，绝不真的等完），用于断言等待预算本身
         * ≤ 总预算减预留。
         */
        [[nodiscard]]
        auto hook_test_stall() -> std::optional<std::chrono::milliseconds>
        {
            if (const long long ms = cg::util::parse_bounded(
                    cg::util::cstd::get_env("CCG_HOOK_TEST_STALL_MS"),
                    0);
                ms > 0)
            {
                return std::chrono::milliseconds{ms};
            }
            return std::nullopt;
        }

        /**
         * @brief 以 args（UTF-8、无内嵌引号）把本可执行文件作为子进程运行，
         *        返回其解析后的机器模式 JSON 文档。
         *
         * @internal
         * 派生是直接 exec（无 shell），子进程继承工作目录与环境；库定位由
         * 父进程解析成显式的 `-o <文件夹> --config <配置>` 转发，两侧绝不
         * 各自猜。防御上绝不与无 shell 的派生纠缠引号问题。
         */
        [[nodiscard]]
        auto run_child_json(const std::vector<std::string>& args)
            -> std::optional<json::Document>
        {
            if (hook_child_start_failure_injected())
            {
                return std::nullopt;
            }
            const fs::path exe = cg::util::platform::executable_path();
            for (const std::string& arg : args)
            {
                if (arg.find('"') != std::string::npos)
                {
                    return std::nullopt;
                }
            }
            if (exe.empty())
            {
                return std::nullopt;
            }
            const auto captured = cg::util::platform::capture_exec(exe, args);
            if (!captured.has_value())
            {
                return std::nullopt;
            }
            return parse_child_json(captured->out);
        }

/**
 * @brief PostToolUse 从进程真实创建时刻起算的总预算；宿主硬超时是
 *        10 秒。
 *
 * @internal
 * 只扣等待预算是不够的：等待结束后还要算影响面、派生查询、写注入，
 * 12k TU 库上这段固定开销实测约 1.3 秒。因此预算从进程创建起算，
 * 等待只拿"总预算 − 已存活 − 预留"的剩余部分，保证整个 hook 进程
 * 在宿主 timeout 之前结束（留至少 0.5 秒余量）。基准取自
 * cg::util::platform::process_elapsed_since_creation：Windows 上
 * 包含镜像加载与 DLL 初始化（实测冷启动可达数秒），不再从模块静态
 * 初始化才开始计时。
 *
 * @internal 非 Linux 的其它 POSIX（含 macOS）没有免权限的真实创建
 * 时刻，回退基准只能看到模块静态初始化之后的时长，镜像加载不可见；
 * 那里的默认总预算收紧到 8 秒，把这段不可观测的时间留进宿主余量。
 */
#if defined(_WIN32) || defined(__linux__)
        inline constexpr auto HOOK_TOTAL_BUDGET =
            std::chrono::milliseconds{9000};
#else
        inline constexpr auto HOOK_TOTAL_BUDGET =
            std::chrono::milliseconds{8000};
#endif

        /** @brief 等待结束后留给影响面计算与注入写出的余量。 */
        inline constexpr auto HOOK_POST_RESERVE =
            std::chrono::milliseconds{1000};

        // 环境变量读法（毫秒数与三态开关）住在正则查询单元里，这里不抄第二
        // 份：下面的预算函数与注入单元的两个正则开关都经 lookup:: 调它。
        [[nodiscard]]
        auto hook_total_budget() -> std::chrono::milliseconds
        {
            return lookup::env_millis(
                "CCG_HOOK_TOTAL_BUDGET_MS",
                HOOK_TOTAL_BUDGET);
        }

        [[nodiscard]]
        auto hook_post_reserve() -> std::chrono::milliseconds
        {
            return lookup::env_millis(
                "CCG_HOOK_POST_RESERVE_MS",
                HOOK_POST_RESERVE);
        }

        /**
         * @brief 本进程绝对截止的剩余余量：总预算 − 进程已存活 − 预留，不为负。
         *
         * @internal
         * 给要等一段时间的步骤当上限（更新子进程的等待、启动器等工作进程、
         * 搜索后钩子轮询），任何一步都不能把进程推过宿主的硬超时。为 0 时
         * 调用方各自决定：原地查询照常（它自己的截止探针会处理），派生工作
         * 进程则不派、回原地。
         */
        [[nodiscard]]
        auto hook_remaining_budget() -> std::chrono::milliseconds
        {
            const auto elapsed =
                cg::util::platform::process_elapsed_since_creation();
            const auto budget = hook_total_budget();
            auto       remaining = budget - elapsed - hook_post_reserve();
            if (remaining < std::chrono::milliseconds{0})
            {
                remaining = std::chrono::milliseconds{0};
            }
            return remaining;
        }

        /**
         * @brief 本次 update 等待可用的预算：总截止 − 进程已存活 − 预留。
         *
         * @internal
         * 绝对截止 = 进程真实创建时刻 + CCG_HOOK_TOTAL_BUDGET_MS（默认 9 秒；
         * 非 Linux 的其它 POSIX 为 8 秒，见 HOOK_TOTAL_BUDGET）。
         * 已存活时长取自 cg::util::platform::process_elapsed_since_creation，
         * Windows 上包含镜像加载/DLL 初始化；POSIX 为 best-effort（见
         * process_elapsed_since_creation
         * 的平台差异注释）。`CCG_HOOK_UPDATE_TIMEOUT_MS` 仍可进一步收紧
         * （测试超时路径），但绝不能把预算推过绝对截止。结果非负；为 0 时
         * 子进程照样派生后立即 detach（绝不 kill）。
         */
        [[nodiscard]]
        auto hook_update_timeout() -> std::chrono::milliseconds
        {
            const auto remaining = hook_remaining_budget();
            return std::min(
                remaining,
                lookup::env_millis("CCG_HOOK_UPDATE_TIMEOUT_MS", remaining));
        }

        /**
         * @brief 绝对截止（进程创建起算）是否已到；margin 留给最终的 emit。
         *
         * @internal
         * 等待预算只约束 update 子进程。等待结束后的符号定位与影响面查询各自
         * 派生 ccg
         * 子进程，参考语料这类大库上单次可达数百毫秒；等待用满预算时这些
         * 步骤会把整个 hook 推过宿主 10 秒硬超时，注入因此丢失。每一步昂贵操作
         * 前用本探针给 emit 留出余量：宁可少报影响面，也必须在截止前把注入发
         * 出去。
         */
        [[nodiscard]]
        auto hook_deadline_reached(std::chrono::milliseconds margin) -> bool
        {
            // margin 之外还要算上 emit 预留：margin 只描述被启动的那一步能
            // 等多久，最终写注入同样不能越过宿主硬超时。
            return cg::util::platform::process_elapsed_since_creation() + margin
                       + hook_post_reserve()
                   >= hook_total_budget();
        }

        /**
         * @brief 派生查询子进程的单次上限。
         *
         * @internal
         * 数据库被后台 update 持有时，查询子进程会卡在 busy_timeout（默认
         * 5 秒）；给每类查询一个明确上限，并用同一个值当作"现在还能不能
         * 开始这一步"的截止余量——凡是要等超过余量的操作都不再启动。
         */
        inline constexpr auto HOOK_QUERY_TIMEOUT =
            std::chrono::milliseconds{4000};
        inline constexpr auto HOOK_IMPACT_TIMEOUT =
            std::chrono::milliseconds{2000};
        inline constexpr auto HOOK_CHANGES_TIMEOUT =
            std::chrono::milliseconds{1500};
        /** @brief 各查询阶段前给截止探针留的余量（毫秒）。搜索后钩子用它
         *        算工作进程的放弃线（工作进程总预算减去它），所以声明在预
         *        算量这一组里。 */
        inline constexpr auto PTU_QUERY_MARGIN = std::chrono::milliseconds{800};

        /**
         * @brief 进程内查询会话的忙等待上限（毫秒）。
         *
         * @internal
         * 库开在 WAL 下，读不受写者阻塞；这个上限只保险开库与极端窗口
         * （与 pretooluse 处理器的短忙超时同款）。撞上即让位，绝不拖住宿主。
         */
        inline constexpr std::int64_t HOOK_QUERY_BUSY_MS = 300;

        /** @brief 带超时的子进程 JSON 结果：超时时 doc 为空而子进程继续跑。 */
        struct TimedChildJson
        {
            std::optional<json::Document> doc;
            bool                          started = false;
            bool                          timed_out = false;
        };

        /**
         * @brief 以 args 运行本可执行文件，最多等 timeout；超时即放弃等待。
         *
         * @internal
         * stdout/stderr 被重定向到平台层的临时文件（子进程在父进程退出后
         * 继续写并继续完成更新）。子进程的 stderr 在完成时转回本进程的
         * stderr——与 capture_exec 的可见性一致；超时分支没有已捕获字节。
         * 派生本身（含拒收带引号的参数与句柄白名单的提示）经启动器单元的
         * run_self_timed，与派工作进程共用一处。
         */
        [[nodiscard]]
        auto run_child_json_timed(
            const std::vector<std::string>& args,
            std::chrono::milliseconds       timeout) -> TimedChildJson
        {
            TimedChildJson out;
            if (hook_child_start_failure_injected())
            {
                return out; // started=false：调用方走诚实文案与直接入队兜底
            }
            if (const auto stall = hook_test_stall())
            {
                // 测试注入：模拟一个跑不完的 update，但最多只睡等待预算本身。
                const auto waited = std::min(*stall, timeout);
                std::this_thread::sleep_for(waited);
                out.started = true;
                out.timed_out = *stall > timeout;
                return out;
            }
            const cg::util::platform::TimedExecResult result =
                lookup::run_self_timed(args, timeout);
            out.started = result.started;
            out.timed_out = result.timed_out;
            if (result.started && !result.timed_out)
            {
                // Document 只可移动构造（没有可用的赋值运算符）：emplace 而不是
                // 给 optional 赋值。
                auto parsed = parse_child_json(result.out);
                if (parsed.has_value())
                {
                    out.doc.emplace(std::move(*parsed));
                }
            }
            return out;
        }

        /**
         * @brief 把非法 UTF-8 字节替换为 U+FFFD，保证 JSON 写出不会整体失败。
         */
        [[nodiscard]]
        auto sanitize_utf8(std::string_view text) -> std::string
        {
            std::string out;
            out.reserve(text.size());
            std::size_t i = 0;
            while (i < text.size())
            {
                const std::size_t len = cg::util::utf8_seq_len(text[i]);
                bool              valid =
                    len != 1 || static_cast<unsigned char>(text[i]) < 0x80U;
                valid = valid && i + len <= text.size();
                for (std::size_t k = 1; valid && k < len; ++k)
                {
                    valid = cg::util::utf8_is_continuation(text[i + k]);
                }
                if (valid)
                {
                    out.append(text.substr(i, len));
                    i += len;
                }
                else
                {
                    out += "\xEF\xBF\xBD";
                    ++i;
                }
            }
            return out;
        }

        /**
         * @brief 组装 Claude Code 钩子应答信封的 JSON 文本。
         */
        [[nodiscard]]
        auto hook_envelope(std::string_view event, std::string_view ctx)
            -> std::string
        {
            json::Object inner;
            inner.set("hookEventName", event);
            inner.set("additionalContext", ctx);
            json::Object root;
            root.set("hookSpecificOutput", std::move(inner));
            return json::stringify(std::move(root));
        }

        /** @brief 在 stdout 发出 Claude Code 钩子应答信封。 */
        void emit_hook_context(std::string_view event, std::string_view context)
        {
            std::string out = hook_envelope(event, context);
            if (out.empty())
            {
                // 兜底：非法 UTF-8 只应来自意外的外部输入；替换后重试，
                // 绝不让整条注入退化成空行。
                out = hook_envelope(event, sanitize_utf8(context));
            }
            if (out.empty())
            {
                out = std::format(
                    R"({{"hookSpecificOutput":{{"hookEventName":"{}",)"
                    R"("additionalContext":"[ccg] 注入生成失败)"
                    R"(（JSON 写出错误）"}}}})",
                    sanitize_utf8(event));
            }
            std::println("{}", out);
        }
    } // namespace detail
} // namespace cg::cli
