/**
 * @module cg.test.hook.lookup.sandbox
 *
 * @brief "启动器加工进程"两组接口测试共用的沙盒与公共件：临时目录、库定
 *        位、发送回调的收集器、假工作进程的调用包装；绕开接口改库的裸连接
 *        与文件字节助手来自 cg.test.hookjournal.raw，这里再导出。
 *
 * @internal
 * 钩子库语句的用例与协议的用例分在两个测试模块里（合起来超过一千行），同属
 * 一个测试程序，公共件只在这里写一份。
 */
export module cg.test.hook.lookup.sandbox;

import std;
import cg.util;
import cg.db.hookjournal;
import cg.cli.layout;
import cg.cli.hook.lookup;
import cg.test.harness;
export import cg.test.hookjournal.raw;

export namespace cg::test::hook_lookup
{

    namespace hj = cg::db::hookjournal;
    namespace fs = std::filesystem;
    namespace plat = cg::util::platform;
    namespace lk = cg::cli::detail::lookup;
    using Ms = std::chrono::milliseconds;
    using cg::cli::LayoutChoice;

    /** @brief 用例共用的时刻基准（墙钟毫秒，任意取值）。 */
    constexpr std::int64_t T0 = 1'700'000'000'000;
    /** @brief 工作进程默认预算下的放弃线：总预算减查询余量。 */
    constexpr Ms GIVEUP{4200};
    /** @brief 传给协议的本进程绝对截止余量：足够长，不参与封顶。 */
    constexpr Ms LONG{10'000};

    /** @brief 本测试程序的临时目录；每个用例开工时清空重建。 */
    [[nodiscard]]
    inline auto scratch() -> cg::test::ScratchDir
    {
        return cg::test::ScratchDir{
            fs::temp_directory_path() / "ccg-hook-lookup"};
    }

    /** @brief 沙盒里的库定位：主库文件不必存在，配置目录建出来（生产里
     *        定位库时主库文件已在，目录必然存在）；一个用例要两个互不相干
     *        的库时给不同的配置名。 */
    [[nodiscard]]
    inline auto choice_under(
        const cg::test::ScratchDir& dir,
        std::string_view            config = "cfg") -> LayoutChoice
    {
        const fs::path  base{dir.base / config};
        std::error_code ec;
        fs::create_directories(base, ec);
        LayoutChoice choice;
        choice.root = dir.base.generic_string();
        choice.config = std::string{config};
        choice.config_dir = base.generic_string();
        choice.db = (base / "ccg.db").generic_string();
        return choice;
    }

    /** @brief 沙盒里的钩子库文件路径。 */
    [[nodiscard]]
    inline auto hook_db(const LayoutChoice& choice) -> std::string
    {
        return cg::cli::layout::hook_db_for(choice.db);
    }

    /** @brief 以启动器的写打开打开沙盒里的钩子库（不存在就建）。 */
    [[nodiscard]]
    inline auto open_lookup(const LayoutChoice& choice)
        -> std::expected<hj::Journal, hj::Error>
    {
        return hj::Journal::open_for_lookup(hook_db(choice));
    }

    /** @brief 以读路径打开沙盒里的钩子库（不存在按错误带回）。 */
    [[nodiscard]]
    inline auto open_reader(const LayoutChoice& choice)
        -> std::expected<hj::Journal, hj::Error>
    {
        return hj::Journal::open_for_read(hook_db(choice));
    }

    /** @brief 读打开之后这个键下没有行（库打不开或读出错按"有行"处理）。 */
    [[nodiscard]]
    inline auto row_is_gone(const LayoutChoice& choice, std::string_view key)
        -> bool
    {
        auto reader = open_reader(choice);
        if (!reader.has_value())
        {
            return false;
        }
        const auto row = reader->lookup_read(key);
        return row.has_value() && !row->has_value();
    }

    /** @brief 写一张票（模式与过滤串固定），带回成功没有。 */
    inline auto put_ticket(
        hj::Journal&     journal,
        std::string_view key,
        std::int64_t     now) -> bool
    {
        const hj::LookupRequest request{
            .key = key,
            .pattern = "note_cr\\w+",
            .path_filter = "src"};
        return journal.lookup_put_ticket(request, now).has_value();
    }

    /** @brief 发送回调收到的信封：事件名与文本按次序。 */
    struct Sent
    {
        std::vector<std::string> events;
        std::vector<std::string> texts;

        /** @brief 收到的条数。 */
        [[nodiscard]]
        auto size() const noexcept -> std::size_t
        {
            return events.size();
        }

        /** @brief 把回调接进来。 */
        void take(std::string_view event, std::string_view text)
        {
            events.emplace_back(event);
            texts.emplace_back(text);
        }
    };

    /** @brief 用假工作进程跑一次启动器，键默认是一个固定的编号。 */
    inline auto launch_with(
        const char*         fake,
        const LayoutChoice& choice,
        Sent&               sent,
        std::string_view    key = "toolu_a") -> lk::LaunchOutcome
    {
        const cg::test::EnvScope seam{"CCG_HOOK_TEST_LOOKUP_WORKER"};
        seam.set(fake);
        return lk::launch(
            choice,
            key,
            "rad\\w\\w\\w",
            "src",
            LONG,
            [&sent](std::string_view event, std::string_view text)
            { sent.take(event, text); });
    }

    /** @brief 以默认时限跑一次记录分支，带回用时。 */
    inline auto deliver_once(
        const LayoutChoice& choice,
        std::string_view    key,
        std::string_view    event,
        Sent&               sent) -> Ms
    {
        const auto started = std::chrono::steady_clock::now();
        lk::deliver(
            choice,
            key,
            event,
            GIVEUP,
            LONG,
            [&sent](std::string_view ev, std::string_view text)
            { sent.take(ev, text); });
        return std::chrono::duration_cast<Ms>(
            std::chrono::steady_clock::now() - started);
    }

    /** @brief 票里的进程号：本进程（活着）。 */
    [[nodiscard]]
    inline auto live_pid() -> std::int64_t
    {
        return plat::current_pid();
    }

    /** @brief 一个确定不是活进程的进程号（假工作进程用的那个）。 */
    [[nodiscard]]
    inline auto dead_pid() -> std::int64_t
    {
        return lk::fake_worker_pid;
    }

} // namespace cg::test::hook_lookup
