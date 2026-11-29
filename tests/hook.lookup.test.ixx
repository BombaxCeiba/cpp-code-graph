/**
 * @module cg.test.hook.lookup
 *
 * @brief 搜索前钩子"启动器加工进程"协议的接口测试：启动器的五个结局与三种
 *        钩子库故障（经假工作进程注入缝，绝不真的派生）、工作进程的协议、
 *        搜索后钩子的记录分支、分支判定。
 *
 * @internal
 * 钩子库里票与记录的语句用例在 cg.test.hook.lookup.journal，公共件在
 * cg.test.hook.lookup.sandbox，三者同属一个测试程序。用临时目录现场建库，
 * 不依赖任何夹具库。环境变量经夹具的作用域保存恢复；时钟只在"票的年龄"与
 * "等工作进程"两类用例里读，计时断言只卡下限或卡很宽的上限。
 */
export module cg.test.hook.lookup;

import std;
import cg.util;
import cg.util.cstd;
import cg.db.hookjournal;
import cg.cli.layout;
import cg.cli.hook.lookup;
import sqlpp23.sqlite3;
import cg.test.harness;
import cg.test.hook.lookup.sandbox;

namespace
{

    using R = cg::test::Result;
    namespace sb = cg::test::hook_lookup;
    namespace rj = cg::test::hookjournal_raw;
    namespace hj = cg::db::hookjournal;
    namespace cstd = cg::util::cstd;
    namespace fs = std::filesystem;
    namespace plat = cg::util::platform;
    namespace lk = cg::cli::detail::lookup;
    using Ms = std::chrono::milliseconds;
    using cg::cli::LayoutChoice;
    using sb::T0;

    /** @brief 以写打开建出钩子库，写一张票并落成记录。 */
    auto seed_record(const LayoutChoice& choice, std::string_view key) -> void
    {
        auto journal = sb::open_lookup(choice);
        if (!journal)
        {
            return;
        }
        static_cast<void>(sb::put_ticket(*journal, key, T0));
        static_cast<void>(journal->lookup_finish(key, "late text", T0 + 1));
    }

    // -----------------------------------------------------------------------
    // 启动器
    // -----------------------------------------------------------------------

    /** @brief 假工作进程按时结束：结局 done；发送回调收到一次记录文本；库里
     *        零行。 */
    void launch_delivers_an_ontime_record(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        sb::Sent                   sent;
        const auto outcome = sb::launch_with("ontime", choice, sent);
        cg::test::check(r, outcome == lk::LaunchOutcome::done, "done");
        cg::test::check(
            r,
            sent.size() == 1 && sent.events[0] == "PreToolUse"
                && sent.texts[0] == lk::fake_worker_text,
            "the record text is emitted once under PreToolUse");
        cg::test::check(
            r,
            sb::row_is_gone(choice, "toolu_a"),
            "the row is gone after emitting");
    }

    /** @brief 假工作进程超时：结局 piggyback；没发送；票还在且带进程号。 */
    void launch_leaves_a_late_ticket_in_place(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        sb::Sent                   sent;
        const auto outcome = sb::launch_with("late", choice, sent);
        cg::test::check(
            r,
            outcome == lk::LaunchOutcome::piggyback,
            "piggyback");
        cg::test::check(r, sent.size() == 0, "nothing is emitted");
        auto       journal = sb::open_reader(choice);
        const auto row = journal->lookup_read("toolu_a");
        cg::test::check(
            r,
            row->has_value() && (*row)->kind == hj::LookupKind::ticket
                && (*row)->worker_pid == sb::dead_pid(),
            "the ticket stays and carries the worker pid");
    }

    /** @brief 假工作进程崩溃（退出码非零）：结局 piggyback；没发送；票已删。 */
    void launch_discards_the_ticket_of_a_crashed_worker(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        sb::Sent                   sent;
        cg::test::check(
            r,
            sb::launch_with("crash", choice, sent)
                == lk::LaunchOutcome::piggyback,
            "piggyback");
        cg::test::check(r, sent.size() == 0, "nothing is emitted");
        cg::test::check(
            r,
            sb::row_is_gone(choice, "toolu_a"),
            "the ticket is deleted");
    }

    /** @brief 假工作进程按时结束但静默：结局 piggyback；没发送；库里零行。 */
    void launch_piggybacks_when_the_worker_is_silent(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        sb::Sent                   sent;
        cg::test::check(
            r,
            sb::launch_with("silent", choice, sent)
                == lk::LaunchOutcome::piggyback,
            "piggyback");
        cg::test::check(r, sent.size() == 0, "nothing is emitted");
        cg::test::check(
            r,
            sb::row_is_gone(choice, "toolu_a"),
            "the row is gone");
    }

    /** @brief 假工作进程没起来：结局 fallback；没发送；票已删。 */
    void launch_falls_back_when_the_worker_cannot_start(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        sb::Sent                   sent;
        cg::test::check(
            r,
            sb::launch_with("nostart", choice, sent)
                == lk::LaunchOutcome::fallback,
            "fallback");
        cg::test::check(r, sent.size() == 0, "nothing is emitted");
        cg::test::check(
            r,
            sb::row_is_gone(choice, "toolu_a"),
            "the ticket is deleted");
    }

    /** @brief 关闭开关：结局 fallback；不碰钩子库，文件不被建出。 */
    void launch_switch_off_never_touches_the_journal(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        sb::Sent                   sent;
        const cg::test::EnvScope   off{"CCG_PRETOOLUSE_LOOKUP_WORKER"};
        off.set("0");
        const auto outcome = sb::launch_with("ontime", choice, sent);
        cg::test::check(r, outcome == lk::LaunchOutcome::fallback, "fallback");
        cg::test::check(r, sent.size() == 0, "nothing is emitted");
        cg::test::check(
            r,
            !fs::exists(fs::path{sb::hook_db(choice)}),
            "the journal file is not created");
    }

    /** @brief 键为空：结局 fallback；不碰钩子库。 */
    void launch_empty_key_falls_back(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        sb::Sent                   sent;
        const auto outcome = sb::launch_with("ontime", choice, sent, "");
        cg::test::check(r, outcome == lk::LaunchOutcome::fallback, "fallback");
        cg::test::check(
            r,
            !fs::exists(fs::path{sb::hook_db(choice)}),
            "the journal file is not created");
    }

    /** @brief 钩子库文件损坏：启动器的打开带建但不重建，按"票写不出"处
     *        理；结局 fallback；没发送；文件一个字节不动。 */
    void launch_leaves_a_corrupt_journal_alone(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        const std::string          path = sb::hook_db(choice);
        rj::write_bytes(path, std::string(65'536, static_cast<char>(0xA5)));
        const std::string before = rj::read_bytes(path);
        sb::Sent          sent;
        const auto        outcome = sb::launch_with("ontime", choice, sent);
        cg::test::check(r, outcome == lk::LaunchOutcome::fallback, "fallback");
        cg::test::check(r, sent.size() == 0, "nothing is emitted");
        cg::test::check(
            r,
            rj::read_bytes(path) == before,
            "the file is left untouched");
    }

    /** @brief 结构版本比自己大：结局 fallback；文件一个字节不动。 */
    void launch_leaves_a_newer_journal_alone(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        const std::string          path = sb::hook_db(choice);
        cg::test::check(
            r,
            sb::open_lookup(choice).has_value(),
            "the journal is created");
        sqlpp::sqlite3::connection raw = rj::open_raw(path);
        rj::run_raw(raw, "PRAGMA user_version = 99");
        const std::string before = rj::read_bytes(path);
        sb::Sent          sent;
        const auto        outcome = sb::launch_with("ontime", choice, sent);
        cg::test::check(r, outcome == lk::LaunchOutcome::fallback, "fallback");
        cg::test::check(r, sent.size() == 0, "nothing is emitted");
        cg::test::check(
            r,
            rj::read_bytes(path) == before,
            "the file is left untouched");
    }

    /** @brief 写锁被别的连接占着：结局 fallback；用时不少于忙等待。 */
    void launch_falls_back_when_the_journal_is_busy(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        cg::test::check(
            r,
            sb::open_lookup(choice).has_value(),
            "the journal is created");
        sqlpp::sqlite3::connection other = rj::open_raw(sb::hook_db(choice));
        rj::run_raw(other, "BEGIN IMMEDIATE");
        const cg::test::EnvScope seam{"CCG_HOOK_TEST_LOOKUP_WORKER"};
        seam.set("ontime");
        sb::Sent   sent;
        const auto started = std::chrono::steady_clock::now();
        const auto outcome = lk::launch(
            choice,
            "toolu_a",
            "rad\\w\\w\\w",
            "src",
            sb::LONG,
            [&sent](std::string_view event, std::string_view text)
            { sent.take(event, text); });
        const auto elapsed = std::chrono::duration_cast<Ms>(
            std::chrono::steady_clock::now() - started);
        rj::run_raw(other, "COMMIT");
        cg::test::check(r, outcome == lk::LaunchOutcome::fallback, "fallback");
        cg::test::check(r, sent.size() == 0, "nothing is emitted");
        cg::test::check(
            r,
            elapsed >= Ms{hj::busy_timeout_ms},
            "the refused ticket waited out the busy timeout");
    }

    /** @brief 键截到 96 个字符：一百个字符的编号写出的票，用前 96 个字符读
     *        得到、用原编号读不到。 */
    void launch_truncates_the_key(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        const std::string          long_key(100, 'k');
        sb::Sent                   sent;
        cg::test::check(
            r,
            sb::launch_with("late", choice, sent, long_key)
                == lk::LaunchOutcome::piggyback,
            "piggyback");
        auto       journal = sb::open_reader(choice);
        const auto cut = journal->lookup_read(lk::key_of(long_key));
        const auto whole = journal->lookup_read(long_key);
        cg::test::check(
            r,
            cut->has_value() && !whole->has_value(),
            "the ticket is stored under the cut key only");
    }

    // -----------------------------------------------------------------------
    // 工作进程的协议
    // -----------------------------------------------------------------------

    /** @brief 票在、算出文本：回调收到票里的模式与路径过滤串；行变成记录。 */
    void worker_writes_the_record(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        auto                       journal = sb::open_lookup(choice);
        const hj::LookupRequest    request{
            .key = "k",
            .pattern = "note_cr\\w+",
            .path_filter = "src"};
        static_cast<void>(journal->lookup_put_ticket(request, T0));
        std::string seen_pattern;
        std::string seen_filter;
        lk::worker_run(
            choice,
            "k",
            [&](const std::string& pattern,
                const std::string& filter) -> std::optional<std::string>
            {
                seen_pattern = pattern;
                seen_filter = filter;
                return "computed";
            });
        cg::test::check(
            r,
            seen_pattern == "note_cr\\w+" && seen_filter == "src",
            "the callback sees the pattern and the path filter of the ticket");
        const auto row = journal->lookup_read("k");
        cg::test::check(
            r,
            row->has_value() && (*row)->kind == hj::LookupKind::ready
                && (*row)->text == "computed",
            "the row became a record with the computed text");
    }

    /** @brief 票在、回调带回空：票被删。 */
    void worker_discards_the_ticket_when_silent(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        auto                       journal = sb::open_lookup(choice);
        sb::put_ticket(*journal, "k", T0);
        lk::worker_run(
            choice,
            "k",
            [](const std::string&,
               const std::string&) -> std::optional<std::string>
            { return std::nullopt; });
        cg::test::check(
            r,
            sb::row_is_gone(choice, "k"),
            "the ticket is deleted");
    }

    /** @brief 票不在、或行已经是记录：回调不被调；库不变。 */
    void worker_ignores_a_missing_ticket(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        auto                       journal = sb::open_lookup(choice);
        bool                       called = false;
        lk::worker_run(
            choice,
            "missing",
            [&called](const std::string&, const std::string&)
                -> std::optional<std::string>
            {
                called = true;
                return "x";
            });
        sb::put_ticket(*journal, "k", T0);
        static_cast<void>(journal->lookup_finish("k", "kept", T0 + 1));
        lk::worker_run(
            choice,
            "k",
            [&called](const std::string&, const std::string&)
                -> std::optional<std::string>
            {
                called = true;
                return "x";
            });
        cg::test::check(r, !called, "the callback is not called");
        const auto row = journal->lookup_read("k");
        cg::test::check(
            r,
            row->has_value() && (*row)->kind == hj::LookupKind::ready
                && (*row)->text == "kept",
            "the record is left alone");
    }

    /** @brief 回调抛异常：当静默，票被删。 */
    void worker_treats_a_throwing_callback_as_silence(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        auto                       journal = sb::open_lookup(choice);
        sb::put_ticket(*journal, "k", T0);
        lk::worker_run(
            choice,
            "k",
            [](const std::string&,
               const std::string&) -> std::optional<std::string>
            { throw std::runtime_error{"boom"}; });
        cg::test::check(
            r,
            sb::row_is_gone(choice, "k"),
            "the ticket is deleted");
    }

    /** @brief 钩子库不存在：什么都不建（文件仍不存在），回调不被调。 */
    void worker_creates_no_journal(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        bool                       called = false;
        lk::worker_run(
            choice,
            "k",
            [&called](const std::string&, const std::string&)
                -> std::optional<std::string>
            {
                called = true;
                return "x";
            });
        cg::test::check(r, !called, "the callback is not called");
        cg::test::check(
            r,
            !fs::exists(fs::path{sb::hook_db(choice)}),
            "the journal file is not created");
    }

    // -----------------------------------------------------------------------
    // 搜索后钩子的记录分支
    // -----------------------------------------------------------------------

    /** @brief 记录就绪：发送回调收到事件名与文本；行被删。 */
    void deliver_claims_a_ready_record(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        seed_record(choice, "k");
        sb::Sent sent;
        sb::deliver_once(choice, "k", "PostToolUseFailure", sent);
        cg::test::check(
            r,
            sent.size() == 1 && sent.events[0] == "PostToolUseFailure"
                && sent.texts[0] == "late text",
            "the record is emitted under the payload's event name");
        cg::test::check(
            r,
            sb::row_is_gone(choice, "k"),
            "the row is deleted after emitting");
    }

    /** @brief 记录已被别人认领：不发送；行不动。 */
    void deliver_leaves_a_claimed_record_alone(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        auto                       journal = sb::open_lookup(choice);
        sb::put_ticket(*journal, "k", T0);
        static_cast<void>(journal->lookup_finish("k", "taken", T0 + 1));
        static_cast<void>(journal->lookup_claim("k", "pid:9", T0 + 2));
        sb::Sent sent;
        sb::deliver_once(choice, "k", "PostToolUse", sent);
        cg::test::check(r, sent.size() == 0, "nothing is emitted");
        const auto row = journal->lookup_read("k");
        cg::test::check(
            r,
            row->has_value() && (*row)->kind == hj::LookupKind::claimed,
            "the claimed row is left alone");
    }

    /** @brief 只有票、进程号是本进程（活着）：轮询到上限，不发送、票被删；
     *        用时不低于上限。 */
    void deliver_polls_a_live_worker_to_the_limit(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        auto                       journal = sb::open_lookup(choice);
        const cg::test::EnvScope   cap{"CCG_HOOK_LOOKUP_POST_WAIT_MS"};
        cap.set("60");
        sb::put_ticket(*journal, "k", cstd::epoch_ms());
        static_cast<void>(journal->lookup_set_worker_pid("k", sb::live_pid()));
        sb::Sent sent;
        const Ms elapsed = sb::deliver_once(choice, "k", "PostToolUse", sent);
        cg::test::check(r, sent.size() == 0, "nothing is emitted");
        cg::test::check(
            r,
            sb::row_is_gone(choice, "k"),
            "the ticket is discarded at the limit");
        cg::test::check(r, elapsed >= Ms{60}, "the wait lasted the cap");
    }

    /** @brief 只有票、进程号已退出、没有记录：立即放弃，不发送、票被删。 */
    void deliver_discards_the_ticket_of_a_dead_worker(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        auto                       journal = sb::open_lookup(choice);
        cg::test::check(
            r,
            !plat::process_alive(sb::dead_pid()),
            "the fake worker pid is not a live process");
        sb::put_ticket(*journal, "k", cstd::epoch_ms());
        static_cast<void>(journal->lookup_set_worker_pid("k", sb::dead_pid()));
        sb::Sent sent;
        const Ms elapsed = sb::deliver_once(choice, "k", "PostToolUse", sent);
        cg::test::check(r, sent.size() == 0, "nothing is emitted");
        cg::test::check(
            r,
            sb::row_is_gone(choice, "k"),
            "the ticket is discarded at once");
        cg::test::check(
            r,
            elapsed < Ms{1000},
            "giving up on a dead worker does not wait out the cap");
    }

    /** @brief 工作进程已退出但记录在：认领并发送。 */
    void deliver_claims_the_record_of_a_dead_worker(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        auto                       journal = sb::open_lookup(choice);
        sb::put_ticket(*journal, "k", cstd::epoch_ms());
        static_cast<void>(journal->lookup_set_worker_pid("k", sb::dead_pid()));
        static_cast<void>(
            journal->lookup_finish("k", "just in time", cstd::epoch_ms()));
        sb::Sent sent;
        sb::deliver_once(choice, "k", "PostToolUse", sent);
        cg::test::check(
            r,
            sent.size() == 1 && sent.texts[0] == "just in time",
            "the record of a dead worker is delivered");
    }

    /** @brief 轮询中记录出现：另一线程稍后落记录，发送恰好一次。 */
    void deliver_sees_a_record_that_lands_while_polling(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        const std::string          path = sb::hook_db(choice);
        auto                       journal = sb::open_lookup(choice);
        sb::put_ticket(*journal, "k", cstd::epoch_ms());
        static_cast<void>(journal->lookup_set_worker_pid("k", sb::live_pid()));
        const std::int64_t written = cstd::epoch_ms();
        std::jthread       writer(
            [path, written](std::stop_token)
            {
                std::this_thread::sleep_for(Ms{40});
                auto late = hj::Journal::open_for_write(path);
                if (late.has_value())
                {
                    static_cast<void>(
                        late->lookup_finish("k", "poll me", written));
                }
            });
        sb::Sent sent;
        const Ms elapsed = sb::deliver_once(choice, "k", "PostToolUse", sent);
        writer.join();
        cg::test::check(
            r,
            sent.size() == 1 && sent.texts[0] == "poll me",
            "the record that lands while polling is delivered once");
        cg::test::check(r, elapsed >= Ms{30}, "the wait really polled");
    }

    /** @brief 等待上限按票的年龄封顶：年龄 3800 毫秒的票上限约 600 毫秒，
     *        不等到 1500 毫秒。 */
    void deliver_caps_the_wait_by_ticket_age(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        auto                       journal = sb::open_lookup(choice);
        sb::put_ticket(*journal, "k", cstd::epoch_ms() - 3800);
        static_cast<void>(journal->lookup_set_worker_pid("k", sb::live_pid()));
        sb::Sent sent;
        const Ms elapsed = sb::deliver_once(choice, "k", "PostToolUse", sent);
        cg::test::check(r, sent.size() == 0, "nothing is emitted");
        cg::test::check(
            r,
            sb::row_is_gone(choice, "k"),
            "the ticket is discarded at the capped limit");
        cg::test::check(
            r,
            elapsed >= Ms{550} && elapsed < Ms{1400},
            "the wait is capped by the ticket age, not by 1500 ms");
    }

    /** @brief 票的年龄超过工作进程的放弃线：上限不为正，立刻删票返回。 */
    void deliver_discards_a_ticket_past_the_worker_budget(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        auto                       journal = sb::open_lookup(choice);
        sb::put_ticket(*journal, "k", cstd::epoch_ms() - 5000);
        static_cast<void>(journal->lookup_set_worker_pid("k", sb::live_pid()));
        sb::Sent sent;
        const Ms elapsed = sb::deliver_once(choice, "k", "PostToolUse", sent);
        cg::test::check(r, sent.size() == 0, "nothing is emitted");
        cg::test::check(
            r,
            sb::row_is_gone(choice, "k"),
            "the stale ticket is discarded");
        cg::test::check(r, elapsed < Ms{500}, "it returns at once");
    }

    /** @brief 没有行、或钩子库不存在：不发送；库文件不被建出。 */
    void deliver_without_a_journal_or_a_row(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        sb::Sent                   sent;
        sb::deliver_once(choice, "k", "PostToolUse", sent);
        cg::test::check(r, sent.size() == 0, "nothing is emitted");
        cg::test::check(
            r,
            !fs::exists(fs::path{sb::hook_db(choice)}),
            "the journal file is not created");
        const LayoutChoice other = sb::choice_under(dir, "other");
        cg::test::check(
            r,
            hj::Journal::open_for_write(sb::hook_db(other)).has_value(),
            "a journal without the lookup table");
        sb::deliver_once(other, "k", "PostToolUse", sent);
        cg::test::check(
            r,
            sent.size() == 0,
            "nothing is emitted without a row");
    }

    // -----------------------------------------------------------------------
    // 分支判定
    // -----------------------------------------------------------------------

    /** @brief 按工具名与事件名拼一份负载，问它走不走记录分支。 */
    [[nodiscard]]
    auto branch_of(std::string_view tool, std::string_view event)
        -> lk::RecordBranch
    {
        const std::string payload = std::format(
            R"({{"hook_event_name":"{}","tool_name":"{}"}})",
            event,
            tool);
        const cg::util::json::Document doc =
            cg::util::json::Document::parse(payload);
        return lk::record_branch_of(doc.root());
    }

    /** @brief 四种搜索工具在 PostToolUse 下是成功、在 PostToolUseFailure 下是
     *        失败；编辑工具与 Read 都是"不走记录分支"；信封事件名随之。 */
    void record_branch_classifies_tools_and_events(R& r)
    {
        for (const std::string_view tool : lk::search_tools)
        {
            cg::test::check(
                r,
                branch_of(tool, "PostToolUse") == lk::RecordBranch::success
                    && branch_of(tool, "PostToolUseFailure")
                           == lk::RecordBranch::failure,
                "search tools take the record branch under both events");
        }
        cg::test::check(
            r,
            branch_of("Edit", "PostToolUse") == lk::RecordBranch::none
                && branch_of("Edit", "PostToolUseFailure")
                       == lk::RecordBranch::none
                && branch_of("Read", "PostToolUse") == lk::RecordBranch::none
                && branch_of("Write", "PostToolUseFailure")
                       == lk::RecordBranch::none,
            "editing tools and Read never take the record branch");
        cg::test::check(
            r,
            branch_of("Grep", "PreToolUse") == lk::RecordBranch::none
                && branch_of("Grep", "") == lk::RecordBranch::none,
            "other or missing events are not the record branch");
        cg::test::check(
            r,
            std::string_view{lk::envelope_event_of(lk::RecordBranch::failure)}
                    == "PostToolUseFailure"
                && std::string_view{lk::envelope_event_of(
                       lk::RecordBranch::success)}
                       == "PostToolUse",
            "the envelope carries the payload's event spelling");
    }

    const cg::test::Registrar REG_LAUNCH_ONTIME{
        "launch.delivers_an_ontime_record",
        &launch_delivers_an_ontime_record};
    const cg::test::Registrar REG_LAUNCH_LATE{
        "launch.leaves_a_late_ticket_in_place",
        &launch_leaves_a_late_ticket_in_place};
    const cg::test::Registrar REG_LAUNCH_CRASH{
        "launch.discards_the_ticket_of_a_crashed_worker",
        &launch_discards_the_ticket_of_a_crashed_worker};
    const cg::test::Registrar REG_LAUNCH_SILENT{
        "launch.piggybacks_when_the_worker_is_silent",
        &launch_piggybacks_when_the_worker_is_silent};
    const cg::test::Registrar REG_LAUNCH_NOSTART{
        "launch.falls_back_when_the_worker_cannot_start",
        &launch_falls_back_when_the_worker_cannot_start};
    const cg::test::Registrar REG_LAUNCH_OFF{
        "launch.switch_off_never_touches_the_journal",
        &launch_switch_off_never_touches_the_journal};
    const cg::test::Registrar REG_LAUNCH_EMPTY{
        "launch.empty_key_falls_back",
        &launch_empty_key_falls_back};
    const cg::test::Registrar REG_LAUNCH_CORRUPT{
        "launch.leaves_a_corrupt_journal_alone",
        &launch_leaves_a_corrupt_journal_alone};
    const cg::test::Registrar REG_LAUNCH_NEWER{
        "launch.leaves_a_newer_journal_alone",
        &launch_leaves_a_newer_journal_alone};
    const cg::test::Registrar REG_LAUNCH_BUSY{
        "launch.falls_back_when_the_journal_is_busy",
        &launch_falls_back_when_the_journal_is_busy};
    const cg::test::Registrar REG_LAUNCH_KEY{
        "launch.truncates_the_key",
        &launch_truncates_the_key};
    const cg::test::Registrar REG_WORKER_RECORD{
        "worker.writes_the_record",
        &worker_writes_the_record};
    const cg::test::Registrar REG_WORKER_SILENT{
        "worker.discards_the_ticket_when_silent",
        &worker_discards_the_ticket_when_silent};
    const cg::test::Registrar REG_WORKER_MISSING{
        "worker.ignores_a_missing_ticket",
        &worker_ignores_a_missing_ticket};
    const cg::test::Registrar REG_WORKER_THROWS{
        "worker.treats_a_throwing_callback_as_silence",
        &worker_treats_a_throwing_callback_as_silence};
    const cg::test::Registrar REG_WORKER_NO_JOURNAL{
        "worker.creates_no_journal",
        &worker_creates_no_journal};
    const cg::test::Registrar REG_DELIVER_READY{
        "deliver.claims_a_ready_record",
        &deliver_claims_a_ready_record};
    const cg::test::Registrar REG_DELIVER_CLAIMED{
        "deliver.leaves_a_claimed_record_alone",
        &deliver_leaves_a_claimed_record_alone};
    const cg::test::Registrar REG_DELIVER_LIVE{
        "deliver.polls_a_live_worker_to_the_limit",
        &deliver_polls_a_live_worker_to_the_limit};
    const cg::test::Registrar REG_DELIVER_DEAD{
        "deliver.discards_the_ticket_of_a_dead_worker",
        &deliver_discards_the_ticket_of_a_dead_worker};
    const cg::test::Registrar REG_DELIVER_DEAD_RECORD{
        "deliver.claims_the_record_of_a_dead_worker",
        &deliver_claims_the_record_of_a_dead_worker};
    const cg::test::Registrar REG_DELIVER_POLLING{
        "deliver.sees_a_record_that_lands_while_polling",
        &deliver_sees_a_record_that_lands_while_polling};
    const cg::test::Registrar REG_DELIVER_AGE{
        "deliver.caps_the_wait_by_ticket_age",
        &deliver_caps_the_wait_by_ticket_age};
    const cg::test::Registrar REG_DELIVER_STALE{
        "deliver.discards_a_ticket_past_the_worker_budget",
        &deliver_discards_a_ticket_past_the_worker_budget};
    const cg::test::Registrar REG_DELIVER_NOTHING{
        "deliver.without_a_journal_or_a_row",
        &deliver_without_a_journal_or_a_row};
    const cg::test::Registrar REG_BRANCH{
        "branch.classifies_tools_and_events",
        &record_branch_classifies_tools_and_events};

} // namespace

// 用 module-unit main 是有意为之：项目每个源文件都是具名模块单元；普通
// TU 的 main 会破坏这项全模块政策。
// NOLINTNEXTLINE(clang-diagnostic-main-attached-to-named-module)
export int main() { return cg::test::run_all(); }
