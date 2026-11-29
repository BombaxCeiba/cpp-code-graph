module;
// 只为原生语句接口里的连接指针类型：用例把绕开接口开出来的连接的指针交给
// 裸连接助手读回计数。
#include <sqlite3.h>

/**
 * @module cg.test.hookjournal
 *
 * @brief 钩子库接口的测试：打开方式与结构处理、写记录、认领、放回、删除、
 *        老化边界、清标记与上限、库代号核对、忙等待、投递计数与认领者
 *        记号。
 *
 * @internal
 * 用临时目录现场建库，不依赖任何夹具库。入口、老化与写入的时刻由用例给定
 * （不读时钟），老化的边界才能落在差一毫秒的两侧；认领时刻是接口在事务里
 * 读的时钟，要把它摆到边界两侧的已认领行得经裸连接改认领时刻。绕开接口改
 * 库（改版本号、改认领时刻、持写事务）、核对表结构、写文件（垃圾字节、零
 * 字节文件）都用裸连接助手（cg.test.hookjournal.raw）。
 */
export module cg.test.hookjournal;

import std;
import cg.util.cstd;
import cg.util.platform;
import cg.db.hookjournal;
import sqlpp23.sqlite3;
import cg.test.harness;
import cg.test.hookjournal.raw;

namespace
{

    using R = cg::test::Result;
    namespace hj = cg::db::hookjournal;
    namespace rj = cg::test::hookjournal_raw;
    namespace fs = std::filesystem;
    namespace plat = cg::util::platform;
    namespace cstd = cg::util::cstd;

    /** @brief 用例共用的时刻基准（墙钟毫秒，任意取值）。 */
    constexpr std::int64_t T0 = 1'700'000'000'000;
    /** @brief 一小时的毫秒数。 */
    constexpr std::int64_t HOUR = 3'600'000;
    /** @brief 一天的毫秒数。 */
    constexpr std::int64_t DAY = 86'400'000;

    /** @brief 本测试程序的临时目录；每个用例开工时清空重建。 */
    [[nodiscard]]
    auto scratch() -> cg::test::ScratchDir
    {
        return cg::test::ScratchDir{
            fs::temp_directory_path() / "ccg-hookjournal"};
    }

    /** @brief 沙盒里的钩子库文件路径。 */
    [[nodiscard]]
    auto journal_path(const cg::test::ScratchDir& dir) -> std::string
    {
        return (dir.base / "ccg-hook.db").string();
    }

    /** @brief 一条记录的输入：展示路径与规范化路径相同，落点未知。 */
    [[nodiscard]]
    auto input(
        std::string_view norm,
        std::int64_t     written_ms,
        bool             need_queue = false) -> hj::EntryInput
    {
        hj::EntryInput made;
        made.norm = norm;
        made.path = norm;
        made.written_ms = written_ms;
        made.need_queue = need_queue;
        return made;
    }

    /** @brief 入口的五个数是否恰好是给定的五个。 */
    [[nodiscard]]
    auto counts_are(
        const hj::EntryState& state,
        std::int64_t          upper_bound,
        std::int64_t          pending,
        std::int64_t          flagged,
        std::int64_t          recent_claims,
        std::int64_t          claimed) -> bool
    {
        return state.upper_bound == upper_bound && state.pending == pending
               && state.flagged == flagged
               && state.recent_claims == recent_claims
               && state.claimed == claimed;
    }

    /** @brief 认领到的组的规范化路径，按次序。 */
    [[nodiscard]]
    auto group_norms(const hj::Claimed& claimed) -> std::vector<std::string>
    {
        std::vector<std::string> norms;
        for (const hj::Group& group : claimed.groups)
        {
            norms.push_back(group.norm);
        }
        return norms;
    }

    // -----------------------------------------------------------------------
    // 打开方式与结构
    // -----------------------------------------------------------------------

    /** @brief 读路径不建库：不存在的文件按读写、不建打开，带回库不存
     *        在，文件仍不存在。 */
    void open_read_never_creates(R& r)
    {
        const cg::test::ScratchDir dir = scratch();
        const std::string          path = journal_path(dir);
        const auto                 journal = hj::Journal::open_for_read(path);
        cg::test::check(
            r,
            !journal && journal.error() == hj::Error::missing,
            "opening a missing file for read reports missing");
        cg::test::check(
            r,
            !fs::exists(fs::path{path}),
            "the read path leaves no file behind");
    }

    /** @brief 写路径建库：文件出现，结构版本号是 1，三张表、索引与自增
     *        编号在，库代号是 32 个字符。 */
    void open_write_creates_schema(R& r)
    {
        const cg::test::ScratchDir dir = scratch();
        const std::string          path = journal_path(dir);
        auto                       journal = hj::Journal::open_for_write(path);
        cg::test::check(
            r,
            journal.has_value(),
            "opening a missing file for write creates it");
        cg::test::check(
            r,
            fs::is_regular_file(fs::path{path})
                && fs::file_size(fs::path{path}) > 0,
            "the created file exists and is not empty");
        sqlpp::sqlite3::connection raw = rj::open_raw(path);
        sqlite3*                   db = raw.native_handle();
        cg::test::check(
            r,
            rj::raw_int(db, "PRAGMA user_version") == 1,
            "the structure version is written by the creating transaction");
        cg::test::check(
            r,
            rj::raw_int(
                db,
                "SELECT count(*) FROM sqlite_master WHERE type='table' "
                "AND name IN ('digest_entry','digest_delivery','hook_meta')")
                == 3,
            "the three tables exist");
        cg::test::check(
            r,
            rj::raw_int(
                db,
                "SELECT count(*) FROM sqlite_master WHERE type='index' "
                "AND name='digest_entry_state'")
                == 1,
            "the state index exists");
        cg::test::check(
            r,
            rj::raw_int(
                db,
                "SELECT count(*) FROM sqlite_master WHERE name='digest_entry' "
                "AND sql LIKE '%AUTOINCREMENT%'")
                == 1,
            "entry ids are declared never-reused");
        const auto state = journal->entry(T0);
        cg::test::check(
            r,
            state && state->epoch.size() == 32,
            "creating the file also writes a 32-character epoch");
    }

    /** @brief 版本号被改小（表还在）：读路径带回结构不符且文件一个字节
     *        不动；写路径删掉重建，库代号变了、旧行没了。 */
    void older_version_is_rebuilt_by_write_only(R& r)
    {
        const cg::test::ScratchDir dir = scratch();
        const std::string          path = journal_path(dir);
        std::string                old_epoch;
        {
            auto journal = hj::Journal::open_for_write(path);
            cg::test::check(r, journal.has_value(), "the journal opens");
            cg::test::check(
                r,
                journal->append(input("e:/p/a.cpp", T0)).has_value(),
                "a row is written into the old structure");
            const auto state = journal->entry(T0 + 1);
            cg::test::check(r, state.has_value(), "the entry reads");
            old_epoch = state->epoch;
        }
        {
            sqlpp::sqlite3::connection raw = rj::open_raw(path);
            rj::run_raw(raw, "PRAGMA user_version = 0");
        }
        const std::string before = rj::read_bytes(path);
        const auto        read = hj::Journal::open_for_read(path);
        const std::string untouched = rj::read_bytes(path);
        cg::test::check(
            r,
            !read && read.error() == hj::Error::structure,
            "the read path reports an older structure");
        cg::test::check(
            r,
            untouched == before,
            "the read path leaves the file untouched");
        auto rewritten = hj::Journal::open_for_write(path);
        cg::test::check(r, rewritten.has_value(), "the write path rebuilds");
        const auto state = rewritten->entry(T0 + 1);
        cg::test::check(
            r,
            state && counts_are(*state, 0, 0, 0, 0, 0)
                && state->epoch != old_epoch && state->epoch.size() == 32,
            "the rebuilt journal is empty and carries a new epoch");
        sqlpp::sqlite3::connection raw = rj::open_raw(path);
        cg::test::check(
            r,
            rj::raw_int(raw.native_handle(), "PRAGMA user_version") == 1,
            "the rebuilt journal has the current structure version");
    }

    /** @brief 文件是垃圾字节：读路径带回坏库且文件不动；写路径重建。 */
    void garbage_file_is_corrupt(R& r)
    {
        const cg::test::ScratchDir dir = scratch();
        const std::string          path = journal_path(dir);
        std::string                garbage(64 * 1024, '\0');
        std::mt19937_64            rng{42ULL};
        for (char& byte : garbage)
        {
            byte = static_cast<char>(rng() % 251 + 1);
        }
        garbage[0] = 'X';
        rj::write_bytes(path, garbage);
        const auto read = hj::Journal::open_for_read(path);
        cg::test::check(
            r,
            !read && read.error() == hj::Error::corrupt,
            "the read path reports a corrupt file");
        cg::test::check(
            r,
            rj::read_bytes(path) == garbage,
            "the read path leaves the corrupt file untouched");
        auto rebuilt = hj::Journal::open_for_write(path);
        cg::test::check(r, rebuilt.has_value(), "the write path rebuilds");
        cg::test::check(
            r,
            rebuilt->append(input("e:/p/a.cpp", T0)).has_value(),
            "the rebuilt journal accepts rows");
        sqlpp::sqlite3::connection raw = rj::open_raw(path);
        cg::test::check(
            r,
            rj::raw_int(raw.native_handle(), "PRAGMA user_version") == 1,
            "the rebuilt journal has the current structure version");
    }

    /** @brief 版本号比自己大：读写两条路径都带回版本更新，文件一个字节
     *        不动。 */
    void newer_version_is_left_alone(R& r)
    {
        const cg::test::ScratchDir dir = scratch();
        const std::string          path = journal_path(dir);
        {
            auto journal = hj::Journal::open_for_write(path);
            cg::test::check(r, journal.has_value(), "the journal opens");
        }
        {
            sqlpp::sqlite3::connection raw = rj::open_raw(path);
            rj::run_raw(raw, "PRAGMA user_version = 99");
        }
        const std::string before = rj::read_bytes(path);
        const auto        read = hj::Journal::open_for_read(path);
        const auto        written = hj::Journal::open_for_write(path);
        const std::string after = rj::read_bytes(path);
        cg::test::check(
            r,
            !read && read.error() == hj::Error::newer_schema,
            "the read path reports a newer structure");
        cg::test::check(
            r,
            !written && written.error() == hj::Error::newer_schema,
            "the write path reports a newer structure too");
        cg::test::check(r, after == before, "neither path touches the file");
    }

    /** @brief 零字节文件（带建打开后一句语句都没发留下的）：读路径当作
     *        库不存在；写路径建表。 */
    void zero_byte_file_is_fresh(R& r)
    {
        const cg::test::ScratchDir dir = scratch();
        const std::string          path = journal_path(dir);
        rj::write_bytes(path, {});
        cg::test::check(
            r,
            fs::is_regular_file(fs::path{path})
                && fs::file_size(fs::path{path}) == 0,
            "the fixture is an empty file");
        const auto read = hj::Journal::open_for_read(path);
        cg::test::check(
            r,
            !read && read.error() == hj::Error::missing,
            "the read path treats an empty file as missing");
        auto created = hj::Journal::open_for_write(path);
        cg::test::check(
            r,
            created.has_value(),
            "the write path creates tables");
        sqlpp::sqlite3::connection raw = rj::open_raw(path);
        cg::test::check(
            r,
            rj::raw_int(raw.native_handle(), "PRAGMA user_version") == 1,
            "the empty file became a journal");
    }

    // -----------------------------------------------------------------------
    // 写记录
    // -----------------------------------------------------------------------

    /** @brief 写一条记录：带回编号 1；入口的五个数是上限 1、待处理 1、
     *        其余 0；库代号非空；移动过的连接照常写。 */
    void append_one_record(R& r)
    {
        const cg::test::ScratchDir dir = scratch();
        const std::string          path = journal_path(dir);
        auto                       journal = hj::Journal::open_for_write(path);
        cg::test::check(r, journal.has_value(), "the journal opens");
        hj::Journal moved{std::move(*journal)};
        const auto  id = moved.append(input("e:/p/a.cpp", T0));
        cg::test::check(
            r,
            id.has_value() && *id == 1,
            "the first row gets id 1");
        const auto state = moved.entry(T0 + 1);
        cg::test::check(
            r,
            state && counts_are(*state, 1, 1, 0, 0, 0) && !state->epoch.empty()
                && state->seen_claim_ms == 0,
            "the entry counts one pending row and has seen no claim");
    }

    /** @brief 展示路径或规范化路径为空：一次性写入口直接成功、不建出库
     *        文件；在连接上直接写也带回 0、不插入。 */
    void append_skips_empty_paths(R& r)
    {
        const cg::test::ScratchDir dir = scratch();
        const std::string          path = journal_path(dir);
        hj::EntryInput             no_norm;
        no_norm.path = "a.cpp";
        cg::test::check(
            r,
            hj::append_entry(path, no_norm).has_value(),
            "an empty normalized path is accepted");
        hj::EntryInput no_path;
        no_path.norm = "e:/p/a.cpp";
        cg::test::check(
            r,
            hj::append_entry(path, no_path).has_value(),
            "an empty display path is accepted");
        cg::test::check(
            r,
            !fs::exists(fs::path{path}),
            "skipped rows never create the file");
        auto journal = hj::Journal::open_for_write(path);
        cg::test::check(r, journal.has_value(), "the journal opens");
        const auto id = journal->append(no_norm);
        const auto state = journal->entry(T0 + 1);
        cg::test::check(
            r,
            id.has_value() && *id == 0,
            "writing on the connection reports id 0 for a skipped row");
        cg::test::check(
            r,
            state && counts_are(*state, 0, 0, 0, 0, 0),
            "a skipped row leaves the table empty");
    }

    // -----------------------------------------------------------------------
    // 认领、放回、删除
    // -----------------------------------------------------------------------

    /** @brief 同一路径多条记录：组带编号最大那一行的展示路径与落点。 */
    void group_takes_latest_row(R& r)
    {
        const cg::test::ScratchDir dir = scratch();
        const std::string          path = journal_path(dir);
        auto                       journal = hj::Journal::open_for_write(path);
        cg::test::check(r, journal.has_value(), "the journal opens");
        cg::test::check(
            r,
            journal->append(input("e:/p/a.cpp", T0)).has_value(),
            "the first row is written");
        hj::EntryInput second = input("e:/p/a.cpp", T0 + 1);
        second.path = "src/a.cpp";
        second.span = hj::Span{
            .have_line = true,
            .line = 12,
            .nlines = 3,
            .comment_only = true};
        cg::test::check(
            r,
            journal->append(second).has_value(),
            "the second row is written");
        const auto state = journal->entry(T0 + 2);
        cg::test::check(
            r,
            state && counts_are(*state, 2, 2, 0, 0, 0),
            "two rows, one group");
        const auto claimed = journal->claim(*state, "me", T0 + 2, 8);
        cg::test::check(
            r,
            claimed && claimed->groups.size() == 1
                && claimed->total_groups == 1,
            "the group is claimed once");
        cg::test::check(
            r,
            claimed && claimed->groups[0].norm == "e:/p/a.cpp"
                && claimed->groups[0].path == "src/a.cpp",
            "the group carries the latest row's paths");
        cg::test::check(
            r,
            claimed && claimed->groups[0].span.have_line
                && claimed->groups[0].span.line == 12
                && claimed->groups[0].span.nlines == 3
                && claimed->groups[0].span.comment_only,
            "the group carries the latest row's span");
    }

    /** @brief 三组交错写入：认领的组次序等于各组第一行的先后。 */
    void groups_are_claimed_in_first_row_order(R& r)
    {
        const cg::test::ScratchDir dir = scratch();
        const std::string          path = journal_path(dir);
        auto                       journal = hj::Journal::open_for_write(path);
        cg::test::check(r, journal.has_value(), "the journal opens");
        for (const char* norm :
             {"e:/p/a.cpp",
              "e:/p/b.cpp",
              "e:/p/a.cpp",
              "e:/p/c.cpp",
              "e:/p/b.cpp"})
        {
            cg::test::check(
                r,
                journal->append(input(norm, T0)).has_value(),
                "a row is written");
        }
        const auto state = journal->entry(T0 + 1);
        const auto claimed = journal->claim(*state, "me", T0 + 1, 8);
        const std::vector<std::string> expected{
            "e:/p/a.cpp",
            "e:/p/b.cpp",
            "e:/p/c.cpp"};
        cg::test::check(
            r,
            claimed && group_norms(*claimed) == expected,
            "groups come out in first-row order");
    }

    /** @brief 十组各一行：至多认领八组，总组数是十。 */
    void claim_is_capped(R& r)
    {
        const cg::test::ScratchDir dir = scratch();
        const std::string          path = journal_path(dir);
        auto                       journal = hj::Journal::open_for_write(path);
        cg::test::check(r, journal.has_value(), "the journal opens");
        for (int i = 0; i < 10; ++i)
        {
            const auto id =
                journal->append(input(std::format("e:/p/{}.cpp", i), T0));
            cg::test::check(r, id.has_value(), "a row is written");
        }
        const auto state = journal->entry(T0 + 1);
        const auto claimed = journal->claim(*state, "me", T0 + 1, 8);
        cg::test::check(
            r,
            claimed && claimed->groups.size() == 8
                && claimed->total_groups == 10,
            "eight of ten groups are claimed and ten are counted");
        const auto after = journal->entry(T0 + 2);
        cg::test::check(
            r,
            after && counts_are(*after, 10, 2, 0, 8, 8),
            "two rows stay pending and eight are claimed");
    }

    /** @brief 认领至多一次：甲乙都先过了入口（谁都没见过认领），甲认领成
     *        功；乙换一个记号认领，复查到甲的认领（认领时刻比乙入口时见
     *        到的最新认领晚），带回忙，行数不变。认领时刻是事务里读的时
     *        钟，不是传进来给老化用的时刻。 */
    void claim_happens_at_most_once(R& r)
    {
        const cg::test::ScratchDir dir = scratch();
        const std::string          path = journal_path(dir);
        auto                       first = hj::Journal::open_for_write(path);
        cg::test::check(r, first.has_value(), "the first journal opens");
        cg::test::check(
            r,
            first->append(input("e:/p/a.cpp", T0)).has_value(),
            "a row is written");
        auto second = hj::Journal::open_for_read(path);
        cg::test::check(r, second.has_value(), "the second journal opens");
        const auto first_entry = first->entry(T0 + 1);
        const auto second_entry = second->entry(T0 + 2);
        const auto before = cstd::epoch_ms();
        const auto won = first->claim(*first_entry, "first", T0 + 1, 8);
        const auto lost = second->claim(*second_entry, "second", T0 + 2, 8);
        cg::test::check(
            r,
            won && won->groups.size() == 1,
            "the first claimant wins");
        cg::test::check(
            r,
            !lost && lost.error() == hj::Error::busy,
            "the later entrant sees the claim made after its entry and yields");
        const auto after = second->entry(T0 + 4);
        cg::test::check(
            r,
            after && counts_are(*after, 1, 0, 0, 1, 1)
                && after->seen_claim_ms >= before,
            "the refused claim changed nothing; the claim carries the clock "
            "read inside its transaction");
    }

    /** @brief 入口时见过的认领不算新认领：甲认领一组之后乙才过入口（库
     *        里记着甲的认领时刻）；乙换一个记号认领，不报忙，拿到剩下的
     *        那一组。认领者已经死了的时候，乙就是这样接手剩余积压的。 */
    void claim_seen_at_entry_is_not_new(R& r)
    {
        const cg::test::ScratchDir dir = scratch();
        const std::string          path = journal_path(dir);
        auto                       first = hj::Journal::open_for_write(path);
        cg::test::check(r, first.has_value(), "the first journal opens");
        cg::test::check(
            r,
            first->append(input("e:/p/a.cpp", T0)).has_value()
                && first->append(input("e:/p/b.cpp", T0)).has_value(),
            "two rows are written");
        const auto first_entry = first->entry(T0 + 1);
        const auto won = first->claim(*first_entry, "first", T0 + 1, 1);
        cg::test::check(
            r,
            won && won->groups.size() == 1,
            "the first claim takes one group");
        auto second = hj::Journal::open_for_read(path);
        cg::test::check(r, second.has_value(), "the second journal opens");
        const auto second_entry = second->entry(T0 + 2);
        cg::test::check(
            r,
            second_entry && second_entry->claimed == 1
                && second_entry->seen_claim_ms > 0,
            "the second entry has seen the first claim");
        const auto rest = second->claim(*second_entry, "second", T0 + 2, 8);
        cg::test::check(
            r,
            rest && rest->total_groups == 1
                && group_norms(*rest) == std::vector<std::string>{"e:/p/b.cpp"},
            "the second claimant takes the group left over, not blocked");
    }

    /** @brief 自己的认领不算别人：同一个记号再认领一次，成功、零组。 */
    void own_claim_is_not_a_rival(R& r)
    {
        const cg::test::ScratchDir dir = scratch();
        const std::string          path = journal_path(dir);
        auto                       first = hj::Journal::open_for_write(path);
        cg::test::check(r, first.has_value(), "the first journal opens");
        cg::test::check(
            r,
            first->append(input("e:/p/a.cpp", T0)).has_value(),
            "a row is written");
        const auto first_entry = first->entry(T0 + 1);
        const auto won = first->claim(*first_entry, "me", T0 + 2, 8);
        cg::test::check(
            r,
            won && won->groups.size() == 1,
            "the first claim takes the row");
        auto second = hj::Journal::open_for_read(path);
        cg::test::check(r, second.has_value(), "the second journal opens");
        const auto second_entry = second->entry(T0 + 3);
        cg::test::check(
            r,
            second_entry && counts_are(*second_entry, 1, 0, 0, 1, 1),
            "the second entry sees the claim as recent");
        const auto again = second->claim(*second_entry, "me", T0 + 4, 8);
        cg::test::check(
            r,
            again && again->groups.empty() && again->total_groups == 0,
            "claiming again with the same token succeeds with no groups");
    }

    /** @brief 截止放回：三组认领后放回一组，该组的行回到待处理，另外两组
     *        仍是已认领；最近的认领者仍是自己；再认领只拿到放回的那一组。 */
    void release_puts_groups_back(R& r)
    {
        const cg::test::ScratchDir dir = scratch();
        const std::string          path = journal_path(dir);
        auto                       journal = hj::Journal::open_for_write(path);
        cg::test::check(r, journal.has_value(), "the journal opens");
        for (const char* norm : {"e:/p/a.cpp", "e:/p/b.cpp", "e:/p/c.cpp"})
        {
            cg::test::check(
                r,
                journal->append(input(norm, T0)).has_value(),
                "a row is written");
        }
        const auto state = journal->entry(T0 + 1);
        const auto claimed = journal->claim(*state, "me", T0 + 2, 8);
        cg::test::check(
            r,
            claimed && claimed->groups.size() == 3,
            "three groups are claimed");
        const std::vector<std::string> back{"e:/p/b.cpp"};
        cg::test::check(
            r,
            journal->release("me", back).has_value(),
            "one group is released");
        const auto after = journal->entry(T0 + 3);
        cg::test::check(
            r,
            after && counts_are(*after, 3, 1, 0, 2, 2),
            "one row is pending again and two stay claimed");
        const auto recent = journal->recent_claimant(T0);
        cg::test::check(
            r,
            recent && recent->has_value() && **recent == "me",
            "the latest claimant is still me");
        const auto again = journal->claim(*after, "me", T0 + 4, 8);
        cg::test::check(
            r,
            again
                && group_norms(*again)
                       == std::vector<std::string>{"e:/p/b.cpp"},
            "claiming again takes only the released group");
    }

    /** @brief 发出之后删除自己认领的行：表清空，已认领数归零。 */
    void delete_claimed_removes_rows(R& r)
    {
        const cg::test::ScratchDir dir = scratch();
        const std::string          path = journal_path(dir);
        auto                       journal = hj::Journal::open_for_write(path);
        cg::test::check(r, journal.has_value(), "the journal opens");
        for (const char* norm : {"e:/p/a.cpp", "e:/p/b.cpp"})
        {
            cg::test::check(
                r,
                journal->append(input(norm, T0)).has_value(),
                "a row is written");
        }
        const auto state = journal->entry(T0 + 1);
        const auto taken = journal->claim(*state, "me", T0 + 2, 8);
        cg::test::check(
            r,
            taken && taken->groups.size() == 2,
            "two groups are claimed");
        cg::test::check(
            r,
            journal->delete_claimed("me").has_value(),
            "the claimed rows are deleted");
        const auto after = journal->entry(T0 + 3);
        cg::test::check(
            r,
            after && counts_are(*after, 0, 0, 0, 0, 0),
            "the table is empty and the upper bound falls back to zero");
        const auto counts = journal->status_counts(T0);
        cg::test::check(
            r,
            counts && counts->pending == 0 && counts->claimed == 0,
            "the status counts agree");
    }

    // -----------------------------------------------------------------------
    // 上限与清标记
    // -----------------------------------------------------------------------

    /** @brief 入口之后写入的行不被认领：入口上限 1，之后写入一条带标记
     *        的行；认领只拿到前一行，入口显示待处理 1、带标记 1。 */
    void rows_after_entry_wait_for_the_next_round(R& r)
    {
        const cg::test::ScratchDir dir = scratch();
        const std::string          path = journal_path(dir);
        auto                       journal = hj::Journal::open_for_write(path);
        cg::test::check(r, journal.has_value(), "the journal opens");
        cg::test::check(
            r,
            journal->append(input("e:/p/a.cpp", T0)).has_value(),
            "the first row is written");
        const auto state = journal->entry(T0 + 1);
        cg::test::check(
            r,
            state && state->upper_bound == 1,
            "the entry's upper bound is 1");
        cg::test::check(
            r,
            journal->append(input("e:/p/b.cpp", T0 + 2, true)).has_value(),
            "a flagged row is written after the entry");
        const auto claimed = journal->claim(*state, "me", T0 + 3, 8);
        cg::test::check(
            r,
            claimed
                && group_norms(*claimed)
                       == std::vector<std::string>{"e:/p/a.cpp"}
                && claimed->total_groups == 1,
            "only the row inside the bound is claimed");
        const auto after = journal->entry(T0 + 4);
        cg::test::check(
            r,
            after && counts_are(*after, 2, 1, 1, 1, 1),
            "the later row stays pending with its flag");
    }

    /** @brief 清标记只看上限之内：两条都带标记，清掉上限 1 的标记后，第
     *        二条的标记还在、它的路径仍待并入队列。 */
    void clear_flags_stops_at_the_bound(R& r)
    {
        const cg::test::ScratchDir dir = scratch();
        const std::string          path = journal_path(dir);
        auto                       journal = hj::Journal::open_for_write(path);
        cg::test::check(r, journal.has_value(), "the journal opens");
        cg::test::check(
            r,
            journal->append(input("e:/p/a.cpp", T0, true)).has_value(),
            "a flagged row is written");
        const auto state = journal->entry(T0 + 1);
        cg::test::check(
            r,
            state && counts_are(*state, 1, 1, 1, 0, 0),
            "the entry sees one flagged row");
        cg::test::check(
            r,
            journal->append(input("e:/p/b.cpp", T0 + 2, true)).has_value(),
            "another flagged row is written after the entry");
        cg::test::check(
            r,
            journal->clear_flags(1, state->epoch).has_value(),
            "flags inside the bound are cleared");
        const auto after = journal->entry(T0 + 3);
        cg::test::check(
            r,
            after && counts_are(*after, 2, 2, 1, 0, 0),
            "only the later row keeps its flag");
        const auto late = journal->drain_paths(2);
        const auto early = journal->drain_paths(1);
        cg::test::check(
            r,
            late && *late == std::vector<std::string>{"e:/p/b.cpp"},
            "the later row still waits for the queue");
        cg::test::check(
            r,
            early && early->empty(),
            "the earlier row no longer waits for the queue");
    }

    /** @brief 删清场之后新行的编号不落回上限之内：旧上限 1，新行编号 2；
     *        用旧入口认领，库里记着的认领比它见过的晚，让路；新行成为下
     *        一轮的上限。 */
    void ids_are_never_reused(R& r)
    {
        const cg::test::ScratchDir dir = scratch();
        const std::string          path = journal_path(dir);
        auto                       journal = hj::Journal::open_for_write(path);
        cg::test::check(r, journal.has_value(), "the journal opens");
        const auto first = journal->append(input("e:/p/a.cpp", T0));
        const auto state = journal->entry(T0 + 1);
        cg::test::check(
            r,
            first.has_value() && *first == 1 && state->upper_bound == 1,
            "the first row is id 1 and bounds the entry");
        const auto taken = journal->claim(*state, "me", T0 + 2, 8);
        const auto gone = journal->delete_claimed("me");
        cg::test::check(
            r,
            taken.has_value() && gone.has_value(),
            "the row is claimed and deleted");
        const auto second = journal->append(input("e:/p/b.cpp", T0 + 3));
        cg::test::check(
            r,
            second.has_value() && *second == 2,
            "the new row gets id 2, outside the old bound");
        const auto stale = journal->claim(*state, "me", T0 + 4, 8);
        cg::test::check(
            r,
            !stale && stale.error() == hj::Error::busy,
            "an entry taken before a claim yields once a claim has happened");
        const auto after = journal->entry(T0 + 5);
        cg::test::check(
            r,
            after && after->pending == 1 && after->upper_bound == 2,
            "the new row is still pending and bounds the next round");
    }

    // -----------------------------------------------------------------------
    // 老化、库代号、忙等待、投递
    // -----------------------------------------------------------------------

    /** @brief 老化边界：二十四小时前加一毫秒的待处理行留着、恰好二十四
     *        小时前的删掉；一小时前加一毫秒的已认领行留着、恰好一小时前
     *        的删掉；投递记录同理。经一次认领事务之后核对。 */
    void aging_boundaries(R& r)
    {
        const cg::test::ScratchDir dir = scratch();
        const std::string          path = journal_path(dir);
        auto                       journal = hj::Journal::open_for_write(path);
        cg::test::check(r, journal.has_value(), "the journal opens");
        // 两条已认领行：先各写一行、一次认领，再经裸连接把认领时刻改到边
        // 界的两侧（认领时刻是接口在事务里读的时钟，用例给定不了）。
        cg::test::check(
            r,
            journal->append(input("e:/p/c1.cpp", T0 - 2 * HOUR)).has_value()
                && journal->append(input("e:/p/c2.cpp", T0 - 2 * HOUR))
                       .has_value(),
            "two rows are written");
        const auto early = journal->entry(T0 - HOUR);
        const auto both = journal->claim(*early, "me", T0 - HOUR, 8);
        cg::test::check(
            r,
            both && both->groups.size() == 2,
            "both rows are claimed");
        {
            sqlpp::sqlite3::connection raw = rj::open_raw(path);
            rj::run_raw(
                raw,
                std::format(
                    "UPDATE digest_entry SET claimed_ms=CASE norm "
                    "WHEN 'e:/p/c1.cpp' THEN {0} ELSE {1} END "
                    "WHERE state=1",
                    T0 - HOUR + 1,
                    T0 - HOUR));
        }
        cg::test::check(
            r,
            journal->append(input("e:/p/p1.cpp", T0 - DAY + 1)).has_value()
                && journal->append(input("e:/p/p2.cpp", T0 - DAY)).has_value(),
            "two pending rows are written on either side of a day");
        cg::test::check(
            r,
            journal->record_delivery("pretooluse", T0 - DAY + 1).has_value()
                && journal->record_delivery("pretooluse", T0 - DAY).has_value(),
            "two deliveries are recorded on either side of a day");
        const auto state = journal->entry(T0);
        cg::test::check(
            r,
            state && counts_are(*state, 4, 2, 0, 0, 2),
            "the entry sees two pending and two claimed rows");
        const auto claimed = journal->claim(*state, "me", T0, 8);
        cg::test::check(
            r,
            claimed
                && group_norms(*claimed)
                       == std::vector<std::string>{"e:/p/p1.cpp"}
                && claimed->total_groups == 1,
            "only the pending row inside the window is left to claim");
        const auto after = journal->entry(T0);
        cg::test::check(
            r,
            after && counts_are(*after, 3, 0, 0, 1, 2),
            "the rows on the far side of each boundary are gone");
        const auto counts = journal->status_counts(T0 - DAY);
        cg::test::check(
            r,
            counts && counts->flushes == 1,
            "only the delivery inside the window is counted");
    }

    /** @brief 入口顺手老化是一个独立的短事务：过期的行与投递记录删掉，
     *        窗口内的留着；没有认领时认领者为空，没有标记时队列为空。 */
    void age_is_a_short_transaction(R& r)
    {
        const cg::test::ScratchDir dir = scratch();
        const std::string          path = journal_path(dir);
        auto                       journal = hj::Journal::open_for_write(path);
        cg::test::check(r, journal.has_value(), "the journal opens");
        cg::test::check(
            r,
            journal->append(input("e:/p/old.cpp", T0 - DAY)).has_value()
                && journal->append(input("e:/p/new.cpp", T0)).has_value(),
            "an expired row and a fresh row are written");
        cg::test::check(
            r,
            journal->record_delivery("pretooluse", T0 - DAY).has_value()
                && journal->record_delivery("pretooluse", T0 - DAY + 1)
                       .has_value(),
            "an expired delivery and a fresh delivery are recorded");
        const auto recent = journal->recent_claimant(T0);
        cg::test::check(
            r,
            recent && !recent->has_value(),
            "there is no claimant before any claim");
        const std::vector<std::string> none;
        cg::test::check(
            r,
            journal->release("me", none).has_value(),
            "releasing nothing succeeds");
        const auto drained = journal->drain_paths(2);
        cg::test::check(
            r,
            drained && drained->empty(),
            "nothing waits for the queue without flags");
        cg::test::check(r, journal->age(T0).has_value(), "aging succeeds");
        const auto after = journal->entry(T0);
        cg::test::check(
            r,
            after && counts_are(*after, 2, 1, 0, 0, 0),
            "only the fresh row is left");
        const auto counts = journal->status_counts(T0 - DAY);
        cg::test::check(
            r,
            counts && counts->flushes == 1 && counts->pending == 1,
            "only the fresh delivery is counted");
    }

    /** @brief 库代号变了事务回滚：入口状态来自被换掉之前的库，库被换掉
     *        之后再用它认领或清标记，带回库代号变了，新库的行一条没动。 */
    void epoch_change_rolls_back(R& r)
    {
        const cg::test::ScratchDir dir = scratch();
        const std::string          path = journal_path(dir);
        hj::EntryState             stale;
        {
            auto old = hj::Journal::open_for_write(path);
            cg::test::check(r, old.has_value(), "the old journal opens");
            cg::test::check(
                r,
                old->append(input("e:/p/old.cpp", T0)).has_value(),
                "a row is written into the old journal");
            const auto state = old->entry(T0 + 1);
            cg::test::check(r, state.has_value(), "the old entry reads");
            stale = *state;
        }
        {
            // 模拟别的进程把库删掉重建：版本号被改小之后，写路径会重建。
            // 改版本号的连接要先关掉，库文件才删得动。
            sqlpp::sqlite3::connection raw = rj::open_raw(path);
            rj::run_raw(raw, "PRAGMA user_version = 0");
        }
        {
            auto fresh = hj::Journal::open_for_write(path);
            cg::test::check(
                r,
                fresh.has_value(),
                "the write path rebuilds the journal");
            cg::test::check(
                r,
                fresh->append(input("e:/p/new.cpp", T0 + 2)).has_value(),
                "a row is written into the rebuilt journal");
        }
        auto journal = hj::Journal::open_for_read(path);
        cg::test::check(r, journal.has_value(), "the journal opens");
        const auto claimed = journal->claim(stale, "me", T0 + 3, 8);
        cg::test::check(
            r,
            !claimed && claimed.error() == hj::Error::epoch_changed,
            "claiming with a stale entry reports the changed epoch");
        const auto state = journal->entry(T0 + 3);
        cg::test::check(
            r,
            state && counts_are(*state, 1, 1, 0, 0, 0)
                && state->epoch != stale.epoch,
            "the rebuilt journal carries a new epoch and its row is intact");
        const auto cleared =
            journal->clear_flags(state->upper_bound, stale.epoch);
        cg::test::check(
            r,
            !cleared && cleared.error() == hj::Error::epoch_changed,
            "clearing flags with a stale epoch reports the change too");
    }

    /** @brief 事务被拒时不回滚也不重试：另一条连接持着立即事务，本连接
     *        的认领等满忙等待后带回忙；对方释放之后再认领成功。 */
    void refused_transaction_is_not_left_open(R& r)
    {
        const cg::test::ScratchDir dir = scratch();
        const std::string          path = journal_path(dir);
        auto                       journal = hj::Journal::open_for_write(path);
        cg::test::check(r, journal.has_value(), "the journal opens");
        cg::test::check(
            r,
            journal->append(input("e:/p/a.cpp", T0)).has_value(),
            "a row is written");
        const auto                 state = journal->entry(T0 + 1);
        sqlpp::sqlite3::connection other = rj::open_raw(path);
        rj::run_raw(other, "BEGIN IMMEDIATE");
        const auto started = std::chrono::steady_clock::now();
        const auto refused = journal->claim(*state, "me", T0 + 2, 8);
        const auto elapsed = std::chrono::steady_clock::now() - started;
        cg::test::check(
            r,
            !refused && refused.error() == hj::Error::busy,
            "a claim under a held writer reports busy");
        cg::test::check(
            r,
            elapsed >= std::chrono::milliseconds{150},
            "the refused claim waited out the busy timeout");
        rj::run_raw(other, "COMMIT");
        const auto claimed = journal->claim(*state, "me", T0 + 3, 8);
        cg::test::check(
            r,
            claimed && claimed->groups.size() == 1,
            "the next claim succeeds, so no transaction was left open");
    }

    /** @brief 投递计数只认来源与窗口：两次搜索前钩子的投递、一次别的来源
     *        的投递、一次窗口之外的同来源投递，计数是 2。 */
    void delivery_count_filters_by_source_window(R& r)
    {
        const cg::test::ScratchDir dir = scratch();
        const std::string          path = journal_path(dir);
        auto                       journal = hj::Journal::open_for_write(path);
        cg::test::check(r, journal.has_value(), "the journal opens");
        cg::test::check(
            r,
            journal->record_delivery("pretooluse", T0).has_value()
                && journal->record_delivery("pretooluse", T0).has_value()
                && journal->record_delivery("sessionstart", T0).has_value()
                && journal->record_delivery("pretooluse", T0 - DAY).has_value(),
            "four deliveries are recorded");
        const auto counts = journal->status_counts(T0 - DAY + 1);
        cg::test::check(
            r,
            counts && counts->flushes == 2,
            "only the in-window pre-tool-use deliveries are counted");
    }

    /** @brief 认领者记号：一个进程一个，带着本进程的进程号；形状不对的
     *        记号读出 0。 */
    void claimant_token_round_trips(R& r)
    {
        const std::string_view token = hj::claimant_token();
        cg::test::check(
            r,
            token.data() == hj::claimant_token().data(),
            "one token per process");
        cg::test::check(
            r,
            hj::claimant_pid(token) == plat::current_pid(),
            "the token carries the process id");
        cg::test::check(
            r,
            hj::claimant_pid("pid:123:t1:n2") == 123
                && hj::claimant_pid("pid:123") == 123,
            "a well-formed token reads its process id");
        cg::test::check(
            r,
            hj::claimant_pid("pid:0:t1:n2") == 0
                && hj::claimant_pid("pid:x:t1") == 0
                && hj::claimant_pid("pid:12x") == 0
                && hj::claimant_pid("xpid:12") == 0
                && hj::claimant_pid("") == 0,
            "malformed tokens read as zero");
    }

    const cg::test::Registrar REG_READ_NEVER_CREATES{
        "hookjournal.open_read_never_creates",
        &open_read_never_creates};
    const cg::test::Registrar REG_WRITE_CREATES_SCHEMA{
        "hookjournal.open_write_creates_schema",
        &open_write_creates_schema};
    const cg::test::Registrar REG_OLDER_VERSION{
        "hookjournal.older_version_is_rebuilt_by_write_only",
        &older_version_is_rebuilt_by_write_only};
    const cg::test::Registrar REG_GARBAGE{
        "hookjournal.garbage_file_is_corrupt",
        &garbage_file_is_corrupt};
    const cg::test::Registrar REG_NEWER_VERSION{
        "hookjournal.newer_version_is_left_alone",
        &newer_version_is_left_alone};
    const cg::test::Registrar REG_ZERO_BYTE{
        "hookjournal.zero_byte_file_is_fresh",
        &zero_byte_file_is_fresh};
    const cg::test::Registrar REG_APPEND_ONE{
        "hookjournal.append_one_record",
        &append_one_record};
    const cg::test::Registrar REG_APPEND_EMPTY{
        "hookjournal.append_skips_empty_paths",
        &append_skips_empty_paths};
    const cg::test::Registrar REG_LATEST_ROW{
        "hookjournal.group_takes_latest_row",
        &group_takes_latest_row};
    const cg::test::Registrar REG_FIRST_ROW_ORDER{
        "hookjournal.groups_are_claimed_in_first_row_order",
        &groups_are_claimed_in_first_row_order};
    const cg::test::Registrar REG_CAPPED{
        "hookjournal.claim_is_capped",
        &claim_is_capped};
    const cg::test::Registrar REG_AT_MOST_ONCE{
        "hookjournal.claim_happens_at_most_once",
        &claim_happens_at_most_once};
    const cg::test::Registrar REG_SEEN_AT_ENTRY{
        "hookjournal.claim_seen_at_entry_is_not_new",
        &claim_seen_at_entry_is_not_new};
    const cg::test::Registrar REG_OWN_CLAIM{
        "hookjournal.own_claim_is_not_a_rival",
        &own_claim_is_not_a_rival};
    const cg::test::Registrar REG_RELEASE{
        "hookjournal.release_puts_groups_back",
        &release_puts_groups_back};
    const cg::test::Registrar REG_DELETE_CLAIMED{
        "hookjournal.delete_claimed_removes_rows",
        &delete_claimed_removes_rows};
    const cg::test::Registrar REG_ROWS_AFTER_ENTRY{
        "hookjournal.rows_after_entry_wait_for_the_next_round",
        &rows_after_entry_wait_for_the_next_round};
    const cg::test::Registrar REG_CLEAR_FLAGS{
        "hookjournal.clear_flags_stops_at_the_bound",
        &clear_flags_stops_at_the_bound};
    const cg::test::Registrar REG_IDS_NEVER_REUSED{
        "hookjournal.ids_are_never_reused",
        &ids_are_never_reused};
    const cg::test::Registrar REG_AGING{
        "hookjournal.aging_boundaries",
        &aging_boundaries};
    const cg::test::Registrar REG_AGE{
        "hookjournal.age_is_a_short_transaction",
        &age_is_a_short_transaction};
    const cg::test::Registrar REG_EPOCH{
        "hookjournal.epoch_change_rolls_back",
        &epoch_change_rolls_back};
    const cg::test::Registrar REG_REFUSED{
        "hookjournal.refused_transaction_is_not_left_open",
        &refused_transaction_is_not_left_open};
    const cg::test::Registrar REG_DELIVERY{
        "hookjournal.delivery_count_filters_by_source_window",
        &delivery_count_filters_by_source_window};
    const cg::test::Registrar REG_TOKEN{
        "hookjournal.claimant_token_round_trips",
        &claimant_token_round_trips};

} // namespace

// 用 module-unit main 是有意为之：项目每个源文件都是具名模块单元；普通
// TU 的 main 会破坏这项全模块政策。
// NOLINTNEXTLINE(clang-diagnostic-main-attached-to-named-module)
export int main() { return cg::test::run_all(); }
