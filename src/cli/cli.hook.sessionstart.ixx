/**
 * @module cg.cli.hook.sessionstart
 *
 * @brief 钩子家族的会话开始处理器 `ccg hook sessionstart` 与库新鲜度文案。
 */
export module cg.cli.hook.sessionstart;

import std;
import cg.util;
import cg.util.cstd;
import cg.cli.parse.model;
import cg.cli.hook.childproc;
import cg.cli.hook.digest;
import cg.cli.hook.changes;

namespace
{
    /**
     * @brief 让 std::format 一族在本单元的第一次实例化落在这段常量的初始化上。
     *
     * @internal clang 23.1.5 配 libc++ 时，本单元去掉这段常量，前端就在实例化
     *           std::format 一族的格式串检查模板（basic_format_string 的
     *           构造函数与 __handles_）时访问违例：崩在函数体里第一次调用
     *           std::format 的位置，发布配置下重编两次结果相同；带上这段常量
     *           就通过。哪些单元会触发，规律没有查清，这里只记实测到的事实。
     *
     *           这段常量抢在一切使用之前，把 std::format 一族在本单元的
     *           第一次实例化固定成一次最简单的直接使用。升级 clang 之后可以
     *           去掉试编，不崩就删。
     */
    [[maybe_unused]]
    inline const std::string FORMAT_WARMUP_TEXT =
        std::format("{} {} {} {} {}", "a", std::string("b"), 1, 2.5, 'c');
} // namespace

export namespace cg::cli
{
    namespace detail
    {
        namespace fs = std::filesystem;

        /** @brief 注入上下文的字节预算（PostToolUse 与 SessionStart 各一档）。
         */
        inline constexpr std::size_t SESSION_START_CONTEXT_BUDGET = 600;

        /**
         * @brief "YYYY-MM-DDTHH:MM:SSZ" 距当前 UTC 的小时数（解析失败返回空）。
         *        库内 indexedAt 的写入口径即该格式（cli.render 侧 set）。
         */
        [[nodiscard]]
        auto iso8601_age_hours(std::string_view iso)
            -> std::optional<std::int64_t>
        {
            // std::get_time 标准时间解析（C++11 设施，MSVC STL 与
            // libc++ 双工具链齐备——libc++ 尚未实现更新的 chrono
            // from_stream，故用本设施）一把解析六字段进 tm；数字
            // 越界由流的数值解析置失败位（无 sscanf 的溢出未定义
            // 行为）。日历合法性（2 月 30 日等不存在的日子）由
            // year_month_day.ok() 后验拒绝；尾随垃圾由流尾读拒绝；
            // 非零填充等非规范形态由还原比对拒绝。
            std::tm            parts{};
            std::istringstream in{std::string{iso}};
            in >> std::get_time(&parts, "%Y-%m-%dT%H:%M:%SZ");
            char trailing = '\0';
            if (!in || in.get(trailing))
            {
                return std::nullopt;
            }
            const std::chrono::year_month_day ymd{
                std::chrono::year{parts.tm_year + 1900},
                std::chrono::month{static_cast<unsigned>(parts.tm_mon + 1)},
                std::chrono::day{static_cast<unsigned>(parts.tm_mday)}};
            if (!ymd.ok() || parts.tm_hour > 23 || parts.tm_min > 59
                || parts.tm_sec > 59)
            {
                return std::nullopt;
            }
            const std::chrono::sys_seconds indexed{
                std::chrono::sys_days{ymd}
                + std::chrono::seconds{
                    parts.tm_hour * 3600 + parts.tm_min * 60 + parts.tm_sec}};
            if (std::format("{:%Y-%m-%dT%H:%M:%SZ}", indexed) != iso)
            {
                // 非零填充等非规范形态经还原比对拒绝：写入口径为
                // 零填充全格式，对不上即非本口径时间戳。
                return std::nullopt;
            }
            const auto epoch =
                static_cast<long long>(indexed.time_since_epoch().count());
            if (epoch < 0)
            {
                // 1970 前的时间戳不参与新鲜度判定（与旧实现的
                // y < 1970 同判失败）。
                return std::nullopt;
            }
            const auto now = static_cast<long long>(std::time(nullptr));
            const auto diff_s = now - epoch;
            return diff_s / 3600
                   + ((diff_s % 3600 + 3600) % 3600 >= 1800 ? 1 : 0);
        }

        /** @brief 小时数的中文时段表述（SessionStart 陈旧分支用）。 */
        [[nodiscard]]
        auto age_phrase(std::int64_t hours) -> std::string
        {
            if (hours < 1)
            {
                return "1 小时前";
            }
            if (hours < 48)
            {
                return std::format("{} 小时前", hours);
            }
            return std::format("{} 天前", hours / 24);
        }

        /** @brief PATH 里是否存在 ccg.exe（命中则注入短写 "ccg"）。 */
        [[nodiscard]]
        auto ccg_on_path() -> bool
        {
            const auto path_env = cg::util::cstd::get_env("PATH");
            if (!path_env.has_value() || path_env->empty())
            {
                return false;
            }
            std::error_code ec;
            std::size_t     at = 0;
            while (at <= path_env->size())
            {
                const std::size_t      semi = path_env->find(';', at);
                const std::string_view dir =
                    std::string_view{*path_env}.substr(at, semi - at);
                if (!dir.empty() && fs::exists(fs::path{dir} / "ccg.exe", ec)
                    && !ec)
                {
                    return true;
                }
                if (semi == std::string_view::npos)
                {
                    break;
                }
                at = semi + 1;
            }
            return false;
        }

        /**
         * @brief SessionStart 处理器：两行有界的库状态（就绪+新鲜度、CLI 可达
         *        与场景映射），使会话一开始就知道代码图在场与何时该用它。
         *        工作上下文无库时静默。
         *
         * @internal 文案要点：
         * - 不放"N 符号/N 边/N 文件"仪表盘数字与"常用查询 query/context/impact"
         *   泛点名——泛点名会把会话带偏去跑 impact 向上视图（答非所问的
         *   家族枚举），数字对模型无行动价值；
         * - 需求表述与"同名消歧/找调用者/影响面/调用链"场景高度重合，故采用
         *   场景→命令精确映射，只点名确定正确的命令；
         * - CLI 路径取自身 exe（模型此前要翻 settings.json 挖路径才调得通）；
         *   PATH 里探测到 ccg.exe 时只写 "ccg"。
         */
        auto hook_sessionstart(const Invocation& inv) -> int
        {
            try
            {
                const auto choice = hook_resolved_db(inv);
                if (!choice.has_value())
                {
                    return 0;
                }
                const std::vector<std::string> db_args{
                    "-o",
                    choice->root,
                    "--config",
                    choice->config};
                std::vector<std::string> args{"stats", "--json"};
                args.insert(args.end(), db_args.begin(), db_args.end());
                auto stats = run_child_json(args);
                if (!stats.has_value())
                {
                    return 0;
                }
                // 新鲜度：无 pending 且索引时间在 24h 内视为最新；陈旧时给
                // "行号可能漂移"警示与收敛命令（此时点名 update 是对的）。
                std::int64_t pending = 0;
                if (const auto files = stats->root().get("files");
                    files.has_value() && files->is_object())
                {
                    if (const auto v = files->get("pending");
                        v.has_value() && v->is_number())
                    {
                        pending = v->as_int().value_or(0);
                    }
                }
                std::optional<std::int64_t> age_hours;
                if (const auto db = stats->root().get("db");
                    db.has_value() && db->is_object())
                {
                    if (const auto at = db->get("indexedAt");
                        at.has_value() && at->is_string())
                    {
                        age_hours = iso8601_age_hours(*at->as_string());
                    }
                }
                std::string line = "[ccg] 代码图就绪";
                const bool  fresh =
                    pending == 0 && age_hours.has_value() && *age_hours <= 24;
                if (fresh)
                {
                    line = std::format("{}，索引最新。", line);
                }
                else if (age_hours.has_value())
                {
                    line += std::format(
                        "，索引于 {}（行号可能漂移，必要时 "
                        "ccg update --drain）。",
                        age_phrase(*age_hours));
                }
                else
                {
                    line =
                        std::format("{}（索引时间未知，行号可能漂移）。", line);
                }
                // CLI 可达：自身 exe 路径；PATH 命中时短写。
                std::string cli = "ccg";
                if (!ccg_on_path())
                {
                    const fs::path exe = cg::util::platform::executable_path();
                    if (!exe.empty())
                    {
                        cli = exe.string();
                    }
                }
                line += std::format("CLI：{}。", cli);
                const std::string context_map =
                    "[ccg] 同名消歧/找调用者/影响面/调用链 → ccg "
                    "query/callers/impact/trace（--help 详见）";
                std::string status = std::format("{}\n{}", line, context_map);
                if (status.size() > SESSION_START_CONTEXT_BUDGET)
                {
                    status = clip_at_most(status, SESSION_START_CONTEXT_BUDGET);
                }
                // 兜底通道：只清崩溃/会话结束残留，不承担实时性；预算服从既有
                // 600B（状态与场景映射两行之后剩下的字节）。
                std::optional<std::string> digest;
                if (status.size() + 1 < SESSION_START_CONTEXT_BUDGET)
                {
                    digest = hook_digest_flush(
                        *choice,
                        FlushMode::Poll,
                        SESSION_START_CONTEXT_BUDGET - status.size() - 1);
                }
                std::string context = status;
                if (digest.has_value())
                {
                    context = std::format("{}\n", context);
                    context += *digest;
                }
                if (context.size() > SESSION_START_CONTEXT_BUDGET)
                {
                    context =
                        clip_at_most(context, SESSION_START_CONTEXT_BUDGET);
                }
                emit_hook_context("SessionStart", context);
                if (digest.has_value())
                {
                    digest_flush_done(*choice);
                }
                // 会话开始的收敛时机与 UserPromptSubmit 同理（上个会话遗留的
                // 快速批滞后在会话开始即后台收敛）。
                maybe_detach_dispatch_drain(*choice);
                return 0;
            }
            catch (const std::exception&)
            {
                return 0;
            }
        }
    } // namespace detail
} // namespace cg::cli
