module;
// 只为连接配置的打开旗标与原生语句接口里的连接指针类型：用例要绕开被测
// 接口直接再开一条连接，再经拥有型预编译语句读回计数。
#include <sqlite3.h>

/**
 * @module cg.test.hook.lookup.journal
 *
 * @brief 钩子库里正则查询的票与记录的语句测试：写票与读票、记录表由写路径
 *        补建、补写进程号、落记录与删票、认领恰好一次、只有票时认领不到、
 *        老化边界、键重复、含汉字与引号换行的往返、键截断。
 *
 * @internal
 * 与协议用例（cg.test.hook.lookup）同属一个测试程序，公共件在
 * cg.test.hook.lookup.sandbox。用临时目录现场建库，不依赖任何夹具库；时刻
 * 全部由用例给定，老化的边界才能落在差一毫秒的两侧。要核对表结构或改库时，
 * 用第三方连接类直接再开一条连接。
 */
export module cg.test.hook.lookup.journal;

import std;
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
    namespace lk = cg::cli::detail::lookup;
    using cg::cli::LayoutChoice;
    using sb::T0;

    // -----------------------------------------------------------------------
    // 钩子库里票与记录的语句
    // -----------------------------------------------------------------------

    /** @brief 写一张票读回：模式、路径过滤串、状态"只有票"、没有进程号、
     *        写入时刻都对；键只当主键用，原样存。 */
    void ticket_round_trips(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        auto                       journal = sb::open_lookup(choice);
        cg::test::check(r, journal.has_value(), "the journal opens for lookup");
        const hj::LookupRequest request{
            .key = "toolu_a",
            .pattern = "rad\\w\\w\\w",
            .path_filter = "src/*.cpp"};
        cg::test::check(
            r,
            journal->lookup_put_ticket(request, T0).has_value(),
            "the ticket is written");
        const auto row = journal->lookup_read("toolu_a");
        cg::test::check(r, row.has_value(), "the ticket reads back");
        cg::test::check(
            r,
            row->has_value() && (*row)->kind == hj::LookupKind::ticket,
            "the row is a ticket");
        cg::test::check(
            r,
            row->has_value() && (*row)->pattern == "rad\\w\\w\\w"
                && (*row)->path_filter == "src/*.cpp",
            "pattern and path filter round-trip");
        cg::test::check(
            r,
            row->has_value() && (*row)->worker_pid == 0 && (*row)->text.empty()
                && (*row)->written_ms == T0,
            "a fresh ticket has no worker pid, no text and the given time");
        cg::test::check(
            r,
            !journal->lookup_read("toolu_missing")->has_value(),
            "a missing key reads as no row");
    }

    /** @brief 记录表由启动器这条写路径补建：只按摘要写记录的写打开不建它；
     *        读写打开的旧库读票按结构不符静默，不建表、不删库。 */
    void table_is_added_by_the_write_path(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        const std::string          path = sb::hook_db(choice);
        cg::test::check(
            r,
            hj::Journal::open_for_write(path).has_value(),
            "the digest write path creates the journal");
        {
            sqlpp::sqlite3::connection raw = rj::open_raw(path);
            cg::test::check(
                r,
                rj::named_objects(raw.native_handle(), "lookup_result") == 0,
                "the digest write path does not create the lookup table");
        }
        cg::test::check(
            r,
            sb::open_lookup(choice).has_value(),
            "the lookup write path opens the existing journal");
        {
            sqlpp::sqlite3::connection raw = rj::open_raw(path);
            cg::test::check(
                r,
                rj::named_objects(raw.native_handle(), "lookup_result") == 1,
                "the lookup write path adds the lookup table");
        }
        // 只有三张表的旧库（同一沙盒的另一个配置）：读写打开读票按结构不符
        // 静默，文件一个字节不动。
        const LayoutChoice old = sb::choice_under(dir, "old");
        const std::string  old_path = sb::hook_db(old);
        cg::test::check(
            r,
            hj::Journal::open_for_write(old_path).has_value(),
            "an old journal without the lookup table");
        const std::string before = rj::read_bytes(old_path);
        auto              reader = sb::open_reader(old);
        cg::test::check(r, reader.has_value(), "the read path opens");
        const auto row = reader->lookup_read("toolu_a");
        cg::test::check(
            r,
            !row && row.error() == hj::Error::structure,
            "reading a ticket without the table reports a structure error");
        cg::test::check(
            r,
            rj::read_bytes(old_path) == before,
            "the read path leaves the file untouched");
    }

    /** @brief 补写进程号只改票：票在就写进去；键不存在时影响零行、不报错；
     *        行已经是记录时不再改。 */
    void worker_pid_is_written_to_a_live_ticket(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        auto                       journal = sb::open_lookup(choice);
        cg::test::check(r, sb::put_ticket(*journal, "toolu_a", T0), "a ticket");
        cg::test::check(
            r,
            journal->lookup_set_worker_pid("toolu_a", 4242).has_value(),
            "the worker pid is written");
        auto row = journal->lookup_read("toolu_a");
        cg::test::check(
            r,
            row->has_value() && (*row)->worker_pid == 4242,
            "the ticket carries the worker pid");
        cg::test::check(
            r,
            journal->lookup_set_worker_pid("toolu_missing", 1).has_value(),
            "writing a pid to a missing key is not an error");
        static_cast<void>(journal->lookup_finish("toolu_a", "text", T0 + 1));
        static_cast<void>(journal->lookup_set_worker_pid("toolu_a", 7));
        row = journal->lookup_read("toolu_a");
        cg::test::check(
            r,
            row->has_value() && (*row)->worker_pid == 4242,
            "a record is not touched by the pid update");
    }

    /** @brief 落记录：有文本把票改成记录并带上文本；空文本删票；票已不在时
     *        两种都不报错、库里零行。 */
    void finish_records_or_discards(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        auto                       journal = sb::open_lookup(choice);
        cg::test::check(r, sb::put_ticket(*journal, "k1", T0), "a ticket");
        cg::test::check(
            r,
            journal->lookup_finish("k1", "found", T0 + 1).has_value(),
            "the record is written");
        auto row = journal->lookup_read("k1");
        cg::test::check(
            r,
            row->has_value() && (*row)->kind == hj::LookupKind::ready
                && (*row)->text == "found",
            "the row is a record with the text");
        cg::test::check(
            r,
            sb::put_ticket(*journal, "k2", T0),
            "another ticket");
        cg::test::check(
            r,
            journal->lookup_finish("k2", "", T0 + 1).has_value(),
            "silence is accepted");
        cg::test::check(
            r,
            !journal->lookup_read("k2")->has_value(),
            "silence deletes the ticket");
        cg::test::check(
            r,
            journal->lookup_finish("k3", "late", T0 + 1).has_value()
                && journal->lookup_finish("k4", "", T0 + 1).has_value()
                && !journal->lookup_read("k3")->has_value()
                && !journal->lookup_read("k4")->has_value(),
            "finishing a missing ticket is not an error and writes nothing");
    }

    /** @brief 认领恰好一次：就绪的记录连续认领两次，第一次带回文本、状态变
     *        已认领、认领者记号在；第二次带回空、不改任何列。 */
    void claim_happens_exactly_once(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        auto                       journal = sb::open_lookup(choice);
        sb::put_ticket(*journal, "k", T0);
        static_cast<void>(journal->lookup_finish("k", "text", T0 + 1));
        const auto first = journal->lookup_claim("k", "pid:1", T0 + 2);
        cg::test::check(
            r,
            first.has_value() && first->has_value() && **first == "text",
            "the first claim brings back the text");
        const auto row = journal->lookup_read("k");
        cg::test::check(
            r,
            row->has_value() && (*row)->kind == hj::LookupKind::claimed,
            "the row is claimed");
        sqlpp::sqlite3::connection raw = rj::open_raw(sb::hook_db(choice));
        sqlite3*                   db = raw.native_handle();
        const std::int64_t         claimed_ms = rj::raw_int(
            db,
            "SELECT claimed_ms FROM lookup_result WHERE key='k'");
        const std::int64_t claimant = rj::raw_int(
            db,
            "SELECT count(*) FROM lookup_result WHERE key='k' "
            "AND claimant='pid:1'");
        const auto second = journal->lookup_claim("k", "pid:2", T0 + 3);
        cg::test::check(
            r,
            second.has_value() && !second->has_value(),
            "the second claim brings back nothing");
        cg::test::check(
            r,
            rj::raw_int(
                db,
                "SELECT claimed_ms FROM lookup_result WHERE key='k'")
                    == claimed_ms
                && rj::raw_int(
                       db,
                       "SELECT count(*) FROM lookup_result WHERE key='k' "
                       "AND claimant='pid:1'")
                       == claimant
                && claimant == 1 && claimed_ms == T0 + 2,
            "the second claim changes no column");
    }

    /** @brief 只有票时认领：影响零行、带回空、不报错，状态仍是票。 */
    void ticket_cannot_be_claimed(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        auto                       journal = sb::open_lookup(choice);
        sb::put_ticket(*journal, "k", T0);
        const auto claimed = journal->lookup_claim("k", "pid:1", T0 + 1);
        cg::test::check(
            r,
            claimed.has_value() && !claimed->has_value(),
            "claiming a ticket claims nothing");
        const auto row = journal->lookup_read("k");
        cg::test::check(
            r,
            row->has_value() && (*row)->kind == hj::LookupKind::ticket,
            "the row is still a ticket");
    }

    /** @brief 老化边界（固定时钟）：票与未认领的记录在十分钟边界上删、边界
     *        内留；已认领在一小时边界上删、边界内留；老化只随写票事务发生，
     *        读路径与其它写语句都不动行。 */
    void aging_boundaries(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        auto                       journal = sb::open_lookup(choice);
        constexpr std::int64_t     KEEP = hj::lookup_ticket_keep_ms;
        constexpr std::int64_t     HOUR_MS = hj::claimed_keep_ms;
        sb::put_ticket(*journal, "ticket_edge", T0 - KEEP);
        sb::put_ticket(*journal, "ticket_in", T0 - KEEP + 1);
        sb::put_ticket(*journal, "record_edge", T0 - KEEP);
        static_cast<void>(journal->lookup_finish("record_edge", "t", T0));
        sb::put_ticket(*journal, "record_in", T0 - KEEP + 1);
        static_cast<void>(journal->lookup_finish("record_in", "t", T0));
        sb::put_ticket(*journal, "claimed_edge", T0 - HOUR_MS);
        static_cast<void>(journal->lookup_finish("claimed_edge", "t", T0));
        static_cast<void>(
            journal->lookup_claim("claimed_edge", "pid:1", T0 - HOUR_MS));
        sb::put_ticket(*journal, "claimed_in", T0 - HOUR_MS + 1);
        static_cast<void>(journal->lookup_finish("claimed_in", "t", T0));
        static_cast<void>(
            journal->lookup_claim("claimed_in", "pid:1", T0 - HOUR_MS + 1));
        // 读路径不动行：六行都还在。
        auto reader = sb::open_reader(choice);
        cg::test::check(
            r,
            reader->lookup_read("ticket_edge")->has_value()
                && reader->lookup_read("ticket_in")->has_value()
                && reader->lookup_read("record_edge")->has_value()
                && reader->lookup_read("record_in")->has_value()
                && reader->lookup_read("claimed_edge")->has_value()
                && reader->lookup_read("claimed_in")->has_value(),
            "reading leaves the old rows alone");
        // 其它写语句不老化：对边界上的票补写一次进程号，行仍在。
        static_cast<void>(journal->lookup_set_worker_pid("ticket_edge", 5));
        cg::test::check(
            r,
            journal->lookup_read("ticket_edge")->has_value(),
            "other write statements do not age rows");
        // 再写一张票（时刻取基准）：边界上的三行删掉，边界内的三行留着。
        cg::test::check(
            r,
            sb::put_ticket(*journal, "fresh", T0),
            "a fresh ticket");
        cg::test::check(
            r,
            !journal->lookup_read("ticket_edge")->has_value()
                && !journal->lookup_read("record_edge")->has_value()
                && !journal->lookup_read("claimed_edge")->has_value(),
            "rows on the age boundary are deleted by the next ticket");
        cg::test::check(
            r,
            journal->lookup_read("ticket_in")->has_value()
                && journal->lookup_read("record_in")->has_value()
                && journal->lookup_read("claimed_in")->has_value()
                && journal->lookup_read("fresh")->has_value(),
            "rows inside the window stay");
    }

    /** @brief 同一个键写两次票：第二次按失败带回，第一次的行原样。 */
    void duplicate_key_is_refused(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        auto                       journal = sb::open_lookup(choice);
        sb::put_ticket(*journal, "k", T0);
        const hj::LookupRequest other{
            .key = "k",
            .pattern = "other",
            .path_filter = ""};
        const auto again = journal->lookup_put_ticket(other, T0 + 1);
        cg::test::check(
            r,
            !again && again.error() == hj::Error::failed,
            "the second ticket for the same key fails");
        const auto row = journal->lookup_read("k");
        cg::test::check(
            r,
            row->has_value() && (*row)->pattern == "note_cr\\w+"
                && (*row)->written_ms == T0,
            "the first row is untouched");
    }

    /** @brief 含汉字、引号、注释组与换行的模式，路径过滤串含汉字：写票读回
     *        逐字节相同；落记录再认领，文本逐字节相同。 */
    void cjk_and_quotes_round_trip(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        auto                       journal = sb::open_lookup(choice);
        const std::string          pattern = "note_cr(?#注释)\\w+\"'\n";
        const std::string          filter = "目录/源码/*.cpp";
        // 文本含汉字、双引号、单引号与换行。
        const std::string text = "[ccg] 注入 \"引号\" '单引' 换行\n第二行";
        const hj::LookupRequest request{
            .key = "toolu_cjk",
            .pattern = pattern,
            .path_filter = filter};
        cg::test::check(
            r,
            journal->lookup_put_ticket(request, T0).has_value(),
            "the ticket is written");
        const auto row = journal->lookup_read("toolu_cjk");
        cg::test::check(
            r,
            row->has_value() && (*row)->pattern == pattern
                && (*row)->path_filter == filter,
            "pattern and filter round-trip byte for byte");
        static_cast<void>(journal->lookup_finish("toolu_cjk", text, T0 + 1));
        const auto claimed =
            journal->lookup_claim("toolu_cjk", "pid:1", T0 + 2);
        cg::test::check(
            r,
            claimed.has_value() && claimed->has_value() && **claimed == text,
            "the claimed text round-trips byte for byte");
    }

    /** @brief 键截到 96 个字符：一百个字符的编号写出的票，用前 96 个字符读
     *        得到、用原编号读不到。 */
    void key_is_truncated(R& r)
    {
        const cg::test::ScratchDir dir = sb::scratch();
        const LayoutChoice         choice = sb::choice_under(dir);
        const std::string          long_key(100, 'k');
        auto                       journal = sb::open_lookup(choice);
        sb::put_ticket(*journal, lk::key_of(long_key), T0);
        cg::test::check(
            r,
            lk::key_of(long_key).size() == hj::lookup_key_max,
            "the key is cut to the limit");
        cg::test::check(
            r,
            journal->lookup_read(lk::key_of(long_key))->has_value()
                && !journal->lookup_read(long_key)->has_value(),
            "the ticket is stored under the cut key only");
    }

    const cg::test::Registrar REG_TICKET{
        "lookup.ticket_round_trips",
        &ticket_round_trips};
    const cg::test::Registrar REG_TABLE{
        "lookup.table_is_added_by_the_write_path",
        &table_is_added_by_the_write_path};
    const cg::test::Registrar REG_PID{
        "lookup.worker_pid_is_written_to_a_live_ticket",
        &worker_pid_is_written_to_a_live_ticket};
    const cg::test::Registrar REG_FINISH{
        "lookup.finish_records_or_discards",
        &finish_records_or_discards};
    const cg::test::Registrar REG_CLAIM{
        "lookup.claim_happens_exactly_once",
        &claim_happens_exactly_once};
    const cg::test::Registrar REG_TICKET_CLAIM{
        "lookup.ticket_cannot_be_claimed",
        &ticket_cannot_be_claimed};
    const cg::test::Registrar REG_AGING{
        "lookup.aging_boundaries",
        &aging_boundaries};
    const cg::test::Registrar REG_DUPLICATE{
        "lookup.duplicate_key_is_refused",
        &duplicate_key_is_refused};
    const cg::test::Registrar REG_CJK{
        "lookup.cjk_and_quotes_round_trip",
        &cjk_and_quotes_round_trip};
    const cg::test::Registrar REG_KEY{
        "lookup.key_is_truncated",
        &key_is_truncated};

} // namespace
