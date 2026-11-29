/**
 * @module cg.db.hookjournal
 *
 * @brief 钩子摘要积压的存放库：主库旁边一个可以随时丢弃的小数据库。
 *
 * @internal
 * 钩子摘要的结论是汇报时对着主库现算的，这里只存"哪些文件被编辑过、还没
 * 汇报"：路径、编辑落点、有没有进主库队列的标记，外加认领、投递计数与
 * 老化。它与主库之间没有跨库的事务：主库的写锁被后台索引批次长时间占着
 * 伤不到它，它坏了、丢了也只丢一轮结论，不碰索引。
 * 记录表的编号列永不重用，冲刷入口记下当时最大的编号当"上限"，之后的认
 * 领与清标记只看上限之内的行：入口之后别的进程写入的行一定留到下一轮。
 * 认领是一个立即事务：老化、核对库代号（变了说明库被删掉重建过，回滚）、
 * 复查别人的新认领（有就回滚、让路）、数总组数、认领上限之内最早的至多
 * 若干组、认到了组就把这次认领的时刻记进键值表。认领时刻在事务里读时
 * 钟、不取入口时刻，紧挨着认领更新读：提交得晚的认领时刻不会更早。入口
 * 把那个快照里记着的最近一次认领时刻记在入口状态里，复查只问"库里记着
 * 的比它晚吗"——晚就是入口之后有人认领过，认领者发完删了自己的行，这道
 * 痕迹还在，入口比认领早、认领事务却落在删行之后的进程也挡得住。已认领
 * 的行要么发出后删除、要么截止放回；认领后崩溃的行一小时后老化，绝不重
 * 放。
 * 连接、打开方式、结构核对在 cg.db.hookjournal.connection，本单元经它跑
 * 语句。除 ok 之外的结果都是"放弃本轮"：调用方不重试、不打印。与图存储
 * 单元互不依赖。
 * 同一个库里还住着正则查询的记录表 lookup_result：搜索前钩子当启动器时把
 * 一次请求写成一行（票），工作进程算完把文本写回同一行（记录），启动器或
 * 搜索后钩子认领后注入。这张表是后加的，不进建库文本、不升版本号，由启动
 * 器专用的写打开补建；老化只随写票的立即事务发生。认领是一条只把状态从
 * 1 改成 2 的更新语句，影响一行才算认领到，这是"绝不注入两次"的全部依据。
 */
export module cg.db.hookjournal;

import std;
import cg.util;
import cg.util.cstd;
import cg.db.native;

export import cg.db.hookjournal.connection;

export namespace cg::db::hookjournal
{

    /** @brief 已认领的行活多久（毫秒）：认领后崩溃的行绝不重放，到期删。 */
    inline constexpr std::int64_t claimed_keep_ms = 3'600'000;

    /** @brief 待处理的行与投递记录活多久（毫秒）。 */
    inline constexpr std::int64_t entry_keep_ms = 86'400'000;

    /** @brief "一分钟内的认领"的窗口（毫秒）：别人刚认领过就让路。 */
    inline constexpr std::int64_t claim_window_ms = 60'000;

    /** @brief 正则查询的键（工具调用编号）截到这么长，只当主键用。 */
    inline constexpr std::size_t lookup_key_max = 96;

    /** @brief 票与未认领的记录活多久（毫秒）：搜索被拒绝、取消或会话结
     *        束时没有搜索后事件，残留的行到期由下一次写票顺手清掉。 */
    inline constexpr std::int64_t lookup_ticket_keep_ms = 600'000;

    /** @brief 一次编辑的落点（钩子单元自己有一份同义的结构，两层互不
     *        依赖）。行号与行数落库时不小于 1。 */
    struct Span
    {
        bool         have_line = false;
        std::int64_t line = 1;
        std::int64_t nlines = 1;
        bool         comment_only = false;
    };

    /** @brief 写一条记录的输入。展示路径与规范化路径都非空才会插入。 */
    struct EntryInput
    {
        std::string_view norm;               ///< 规范化绝对路径：同一路径为一组
        std::string_view path;               ///< 展示用路径（工具载荷原样）
        Span             span;               ///< 编辑落点
        bool             need_queue = false; ///< 还没进主库队列
        std::int64_t     written_ms = 0;     ///< 写入时刻（墙钟毫秒），老化用
    };

    /** @brief 冲刷入口读到的五个数、库代号与入口时见到的最近一次认领时刻。 */
    struct EntryState
    {
        std::int64_t upper_bound = 0;   ///< 入口时最大的编号（0 表示空表）
        std::int64_t pending = 0;       ///< 待处理行数
        std::int64_t flagged = 0;       ///< 待处理且带"还没进队列"标记的行数
        std::int64_t recent_claims = 0; ///< 一分钟内的认领数
        std::int64_t claimed = 0;       ///< 已认领总数
        /// 入口那个快照里库中记着的最近一次认领时刻（从没认领过为 0）：
        /// 它之后又有认领，就是入口时没见过的
        std::int64_t seen_claim_ms = 0;
        std::string  epoch; ///< 库代号
    };

    /** @brief 一组：同一规范化路径的全部待处理行。展示路径与落点取组内
     *        编号最大的一行。 */
    struct Group
    {
        std::string norm;
        std::string path;
        Span        span;
    };

    /** @brief 认领的产物。 */
    struct Claimed
    {
        std::vector<Group> groups;           ///< 认领到的组，按组内最小编号升序
        std::int64_t       total_groups = 0; ///< 上限之内的总组数，"等 N 项"用
    };

    /** @brief 状态命令的四个计数。 */
    struct StatusCounts
    {
        std::int64_t pending = 0;    ///< 待处理行数
        std::int64_t need_queue = 0; ///< 待处理且带"还没进队列"标记的行数
        std::int64_t claimed = 0;    ///< 已认领总数
        std::int64_t flushes = 0;    ///< 窗口内搜索前钩子的投递数
    };

    /** @brief 写一张票的输入：键、模式原文、路径过滤串。 */
    struct LookupRequest
    {
        std::string_view key;         ///< 工具调用编号（已截断）
        std::string_view pattern;     ///< 模式原文，按字节原样存
        std::string_view path_filter; ///< 路径过滤串，可空
    };

    /** @brief 正则查询记录表里一行的状态；没有行时读回空。 */
    enum class LookupKind
    {
        ticket, ///< 票：只有请求，工作进程还没落下文本
        ready,  ///< 记录就绪：文本在，等人认领
        claimed ///< 已认领：已经被某个出口认走，不再注入
    };

    /** @brief 读回的一行。进程号 0 表示票里还没记工作进程。 */
    struct LookupRow
    {
        LookupKind   kind = LookupKind::ticket;
        std::string  pattern;
        std::string  path_filter;
        std::int64_t worker_pid = 0;
        std::string  text;
        std::int64_t written_ms = 0; ///< 写票时刻，算票的年龄用
    };

    /**
     * @brief 一条打开的钩子库连接上的各个动作。只能移动。
     *
     * @internal
     * 多步的写都从立即事务开始，出错就由守卫回滚并带回结果分类，不重试。
     */
    class Journal
    {
    public:
        /** @brief 按读写、不建打开：冲刷入口与状态命令用。库不存在带回
         *        missing，读路径绝不建出文件。 */
        [[nodiscard]]
        static auto open_for_read(std::string_view hook_db_path)
            -> std::expected<Journal, Error>
        {
            return open(hook_db_path, OpenMode::read);
        }

        /** @brief 按读写、不存在就建打开：写记录、记投递、建库用。文件不
         *        是数据库或结构版本号比自己旧就删掉重建，版本号比自己新
         *        则不动文件（细则见连接层）。 */
        [[nodiscard]]
        static auto open_for_write(std::string_view hook_db_path)
            -> std::expected<Journal, Error>
        {
            return open(hook_db_path, OpenMode::write);
        }

        /** @brief 启动器专用的打开：读写、不存在就建，但坏库不重建——文件
         *        不是数据库或结构版本号比自己旧就原样带回，启动器按"票写
         *        不出"回原地查询。开成之后补建正则查询记录表（结构版本号
         *        不升）。补建失败按 failed。 */
        [[nodiscard]]
        static auto open_for_lookup(std::string_view hook_db_path)
            -> std::expected<Journal, Error>;

        Journal(const Journal&) = delete;
        auto operator=(const Journal&) -> Journal& = delete;
        Journal(Journal&&) noexcept = default;
        auto operator=(Journal&&) noexcept -> Journal& = default;

        /** @brief 冲刷入口：读库代号，再数出五个数（上限、待处理、带标
         *        记、一分钟内的认领、已认领）。两条读语句，不开事务。 */
        [[nodiscard]]
        auto entry(std::int64_t now_ms) -> std::expected<EntryState, Error>;

        /** @brief since_ms 之后最新的认领者记号；没有就带回空。 */
        [[nodiscard]]
        auto recent_claimant(std::int64_t since_ms)
            -> std::expected<std::optional<std::string>, Error>;

        /** @brief 老化：一个短事务、两条删除（入口顺手老化用）。 */
        auto age(std::int64_t now_ms) -> std::expected<void, Error>
        {
            Connection::Tx tx{conn_};
            if (!tx.ok())
            {
                return std::unexpected{tx.error()};
            }
            if (const auto aged = age_in_tx_(now_ms); !aged)
            {
                return std::unexpected{aged.error()};
            }
            return tx.commit();
        }

        /** @brief 上限之内、带"还没进队列"标记的待处理路径（去重）。 */
        [[nodiscard]]
        auto drain_paths(std::int64_t upper_bound)
            -> std::expected<std::vector<std::string>, Error>;

        /** @brief 清标记：立即事务里先核对库代号（与入口读到的不同就回
         *        滚、带回 epoch_changed），再清掉上限之内的标记。 */
        auto clear_flags(std::int64_t upper_bound, std::string_view epoch)
            -> std::expected<void, Error>;

        /** @brief 认领事务：老化、核对库代号、复查别人的新认领、数总组
         *        数、认领上限之内最早的至多 max_groups 组、读回这些组，
         *        认到了组就把这次认领的时刻记进键值表。复查到入口时没见
         *        过的认领就回滚并带回 busy（让路）；max_groups 至少为
         *        1。now_ms 只给老化用；认领时刻是事务里读的时钟（紧挨着
         *        认领更新读，见模块说明）。一个进程只认领一次：同一份入
         *        口状态不会被同一个进程拿去认领第二次（痕迹不分认领
         *        者）。 */
        auto claim(
            const EntryState& state,
            std::string_view  claimant,
            std::int64_t      now_ms,
            std::size_t       max_groups) -> std::expected<Claimed, Error>;

        /** @brief 截止放回：把这些组里自己认领的行改回待处理，一个事务。
         *        没有组就直接成功，不开事务。 */
        auto release(
            std::string_view             claimant,
            std::span<const std::string> norms) -> std::expected<void, Error>;

        /** @brief 发出之后：删掉自己认领的全部行（单条自动提交的写）。 */
        auto delete_claimed(std::string_view claimant)
            -> std::expected<void, Error>
        {
            return conn_.run(
                conn_.st.delete_claimed,
                "DELETE FROM digest_entry WHERE claimant=?1",
                claimant);
        }

        /** @brief 写一条记录：立即事务里先老化两条、再插入一行，带回新行
         *        的编号。展示路径或规范化路径为空时不插入、带回 0。 */
        [[nodiscard]]
        auto append(const EntryInput& input)
            -> std::expected<std::int64_t, Error>;

        /** @brief 记一次投递（单条自动提交的插入）。 */
        auto record_delivery(std::string_view source, std::int64_t now_ms)
            -> std::expected<void, Error>
        {
            return conn_.run(
                conn_.st.delivery_ins,
                "INSERT INTO digest_delivery(source, ts_ms) VALUES (?1, ?2)",
                source,
                now_ms);
        }

        /** @brief 状态命令的计数：待处理数、其中带标记的数、已认领数，
         *        以及 flush_since_ms 之后、来源是搜索前钩子的投递数。 */
        [[nodiscard]]
        auto status_counts(std::int64_t flush_since_ms)
            -> std::expected<StatusCounts, Error>;

        /** @brief 写一张票：立即事务里先老化、再插入一行。键已经存在时
         *        插入被拒，带回 failed，原来那一行原样不动。 */
        auto lookup_put_ticket(
            const LookupRequest& request,
            std::int64_t         now_ms) -> std::expected<void, Error>;

        /** @brief 票还在就补写工作进程的进程号（单条带条件的更新；票不
         *        在时影响零行，也带回成功）。 */
        auto lookup_set_worker_pid(std::string_view key, std::int64_t pid)
            -> std::expected<void, Error>;

        /** @brief 读一行；没有行带回空。 */
        [[nodiscard]]
        auto lookup_read(std::string_view key)
            -> std::expected<std::optional<LookupRow>, Error>;

        /** @brief 认领一条就绪的记录：一条只把状态从 1 改成 2 的更新，影
         *        响一行才算认领到，这时才读回文本；影响零行带回空。 */
        [[nodiscard]]
        auto lookup_claim(
            std::string_view key,
            std::string_view claimant,
            std::int64_t     now_ms)
            -> std::expected<std::optional<std::string>, Error>;

        /** @brief 工作进程落下结果：有文本就把票改成记录（票已不在时影
         *        响零行、什么都不做）；文本为空表示静默，删票。 */
        auto lookup_finish(
            std::string_view key,
            std::string_view text,
            std::int64_t     now_ms) -> std::expected<void, Error>;

        /** @brief 放弃一张票：只删状态仍是票的那一行。 */
        auto lookup_discard_ticket(std::string_view key)
            -> std::expected<void, Error>;

        /** @brief 发出之后删掉这一行，不论状态（尽力而为）。 */
        auto lookup_delete_row(std::string_view key)
            -> std::expected<void, Error>;

    private:
        explicit Journal(Connection connection) : conn_{std::move(connection)}
        {
        }

        /** @brief 三个静态入口的公共部分。 */
        [[nodiscard]]
        static auto open(std::string_view hook_db_path, OpenMode mode)
            -> std::expected<Journal, Error>
        {
            auto connection = Connection::open(hook_db_path, mode);
            if (!connection)
            {
                return std::unexpected{connection.error()};
            }
            return Journal{std::move(*connection)};
        }

        /** @brief 读回一行并走完语句；没有行带回空。 */
        [[nodiscard]]
        auto read_lookup_(std::string_view key)
            -> std::expected<std::optional<LookupRow>, Error>;

        /** @brief 写票事务里的老化删除：两条时间窗口合成一条语句。 */
        auto lookup_age_in_tx_(std::int64_t now_ms)
            -> std::expected<void, Error>;

        /** @brief 读库代号；没有那一行按结构不符。 */
        [[nodiscard]]
        auto read_epoch_() -> std::expected<std::string, Error>;

        /** @brief 核对库代号与入口读到的是否相同：读不出按错误带回，不同
         *        带回 epoch_changed（库被删掉重建过，事务由守卫回滚）。 */
        [[nodiscard]]
        auto epoch_matches_(std::string_view expected)
            -> std::expected<void, Error>;

        /** @brief 读出将被认领的行并合成组（与认领更新同一条筛选条件；
         *        同一事务里写锁在手，读出的正是更新会碰到的行）。 */
        [[nodiscard]]
        auto select_claim_rows_(
            std::int64_t upper_bound,
            std::int64_t max_groups)
            -> std::expected<std::vector<Group>, Error>;

        /** @brief 事务里的两条老化删除。 */
        auto age_in_tx_(std::int64_t now_ms) -> std::expected<void, Error>;

        Connection conn_;
    };

    // -----------------------------------------------------------------------
    // 各个动作
    // -----------------------------------------------------------------------

    auto Journal::read_epoch_() -> std::expected<std::string, Error>
    {
        const auto statement = conn_.prepared(
            conn_.st.epoch,
            "SELECT value FROM hook_meta WHERE key='epoch'");
        if (!statement)
        {
            return std::unexpected{statement.error()};
        }
        if (const auto row = Connection::step_row(**statement); !row)
        {
            return std::unexpected{row.error()};
        }
        std::string epoch{(*statement)->column_text(0)};
        if (const auto end = Connection::step_end(**statement); !end)
        {
            return std::unexpected{end.error()};
        }
        return epoch;
    }

    auto Journal::epoch_matches_(std::string_view expected)
        -> std::expected<void, Error>
    {
        const auto current = read_epoch_();
        if (!current)
        {
            return std::unexpected{current.error()};
        }
        if (*current != expected)
        {
            return std::unexpected{Error::epoch_changed};
        }
        return {};
    }

    auto Journal::entry(std::int64_t now_ms) -> std::expected<EntryState, Error>
    {
        EntryState state;
        const auto epoch = read_epoch_();
        if (!epoch)
        {
            return std::unexpected{epoch.error()};
        }
        state.epoch = *epoch;
        // 五个数与"见到的最近一次认领时刻"出自同一条语句：它们是同一个快照。
        const auto statement = conn_.prepared(
            conn_.st.entry,
            "SELECT coalesce(max(id),0), coalesce(sum(state=0),0), "
            "coalesce(sum(state=0 AND need_queue=1),0), "
            "coalesce(sum(state=1 AND claimed_ms > ?1),0), "
            "coalesce(sum(state=1),0), "
            "coalesce((SELECT CAST(value AS INTEGER) FROM hook_meta "
            "WHERE key='last_claim'),0) FROM digest_entry",
            now_ms - claim_window_ms);
        if (!statement)
        {
            return std::unexpected{statement.error()};
        }
        if (const auto row = Connection::step_row(**statement); !row)
        {
            return std::unexpected{row.error()};
        }
        state.upper_bound = (*statement)->column_int64(0);
        state.pending = (*statement)->column_int64(1);
        state.flagged = (*statement)->column_int64(2);
        state.recent_claims = (*statement)->column_int64(3);
        state.claimed = (*statement)->column_int64(4);
        state.seen_claim_ms = (*statement)->column_int64(5);
        if (const auto end = Connection::step_end(**statement); !end)
        {
            return std::unexpected{end.error()};
        }
        return state;
    }

    auto Journal::recent_claimant(std::int64_t since_ms)
        -> std::expected<std::optional<std::string>, Error>
    {
        const auto statement = conn_.prepared(
            conn_.st.recent,
            "SELECT claimant FROM digest_entry "
            "WHERE state=1 AND claimed_ms > ?1 "
            "ORDER BY claimed_ms DESC, id DESC LIMIT 1",
            since_ms);
        if (!statement)
        {
            return std::unexpected{statement.error()};
        }
        const auto present = Connection::step_maybe_row(**statement);
        if (!present)
        {
            return std::unexpected{present.error()};
        }
        if (!*present)
        {
            return std::nullopt;
        }
        std::optional<std::string> claimant;
        const std::string_view     token = (*statement)->column_text(0);
        if (!token.empty())
        {
            claimant.emplace(token);
        }
        if (const auto end = Connection::step_end(**statement); !end)
        {
            return std::unexpected{end.error()};
        }
        return claimant;
    }

    auto Journal::age_in_tx_(std::int64_t now_ms) -> std::expected<void, Error>
    {
        if (const auto entries = conn_.run(
                conn_.st.age_entry,
                "DELETE FROM digest_entry WHERE (state=1 AND claimed_ms <= ?1) "
                "OR (state=0 AND written_ms <= ?2)",
                now_ms - claimed_keep_ms,
                now_ms - entry_keep_ms);
            !entries)
        {
            return std::unexpected{entries.error()};
        }
        return conn_.run(
            conn_.st.age_delivery,
            "DELETE FROM digest_delivery WHERE ts_ms <= ?1",
            now_ms - entry_keep_ms);
    }

    auto Journal::drain_paths(std::int64_t upper_bound)
        -> std::expected<std::vector<std::string>, Error>
    {
        const auto statement = conn_.prepared(
            conn_.st.drain_paths,
            "SELECT DISTINCT norm FROM digest_entry "
            "WHERE state=0 AND need_queue=1 AND id <= ?1",
            upper_bound);
        if (!statement)
        {
            return std::unexpected{statement.error()};
        }
        std::vector<std::string> paths;
        for (;;)
        {
            const auto present = Connection::step_maybe_row(**statement);
            if (!present)
            {
                return std::unexpected{present.error()};
            }
            if (!*present)
            {
                return paths;
            }
            paths.emplace_back((*statement)->column_text(0));
        }
    }

    auto Journal::clear_flags(std::int64_t upper_bound, std::string_view epoch)
        -> std::expected<void, Error>
    {
        Connection::Tx tx{conn_};
        if (!tx.ok())
        {
            return std::unexpected{tx.error()};
        }
        if (const auto same = epoch_matches_(epoch); !same)
        {
            return std::unexpected{same.error()};
        }
        if (const auto cleared = conn_.run(
                conn_.st.clear_flags,
                "UPDATE digest_entry SET need_queue=0 "
                "WHERE state=0 AND need_queue=1 AND id <= ?1",
                upper_bound);
            !cleared)
        {
            return std::unexpected{cleared.error()};
        }
        return tx.commit();
    }

    auto Journal::select_claim_rows_(
        std::int64_t upper_bound,
        std::int64_t max_groups) -> std::expected<std::vector<Group>, Error>
    {
        const auto statement = conn_.prepared(
            conn_.st.claim_rows,
            "SELECT id, norm, path, have_line, line, nlines, comment_only "
            "FROM digest_entry WHERE state=0 AND id <= ?1 AND norm IN "
            "(SELECT norm FROM (SELECT norm, MIN(id) AS first_id "
            "FROM digest_entry WHERE state=0 AND id <= ?1 GROUP BY norm "
            "ORDER BY first_id, norm LIMIT ?2)) ORDER BY id",
            upper_bound,
            max_groups);
        if (!statement)
        {
            return std::unexpected{statement.error()};
        }
        // 行按编号升序读出：组按各自第一行出现的次序排列，同组编号最大
        // 的那一行最后到达，给出组的展示路径与落点。
        std::vector<Group>               groups;
        cg::util::StringMap<std::size_t> index;
        for (;;)
        {
            const auto present = Connection::step_maybe_row(**statement);
            if (!present)
            {
                return std::unexpected{present.error()};
            }
            if (!*present)
            {
                return groups;
            }
            const std::string_view norm = (*statement)->column_text(1);
            const auto             found = index.find(norm);
            const bool             fresh = found == index.end();
            if (fresh)
            {
                index.emplace(std::string{norm}, groups.size());
                groups.emplace_back();
            }
            Group& group = fresh ? groups.back() : groups[found->second];
            group.norm = norm;
            group.path = (*statement)->column_text(2);
            group.span.have_line = (*statement)->column_int64(3) != 0;
            group.span.line =
                std::max<std::int64_t>((*statement)->column_int64(4), 1);
            group.span.nlines =
                std::max<std::int64_t>((*statement)->column_int64(5), 1);
            group.span.comment_only = (*statement)->column_int64(6) != 0;
        }
    }

    auto Journal::claim(
        const EntryState& state,
        std::string_view  claimant,
        std::int64_t      now_ms,
        std::size_t       max_groups) -> std::expected<Claimed, Error>
    {
        const std::int64_t limit = static_cast<std::int64_t>(max_groups);
        Claimed            out;
        Connection::Tx     tx{conn_};
        if (!tx.ok())
        {
            return std::unexpected{tx.error()};
        }
        if (const auto aged = age_in_tx_(now_ms); !aged)
        {
            return std::unexpected{aged.error()};
        }
        if (const auto same = epoch_matches_(state.epoch); !same)
        {
            return std::unexpected{same.error()};
        }
        // 复查入口时没见过的认领：库里记着的最近一次认领时刻比入口快照里
        // 见到的晚，就是入口之后有人认领过（认领者发完删了自己的行，这道
        // 痕迹还在）。入口时见过的（认领者可能已经死了）不算，认领者已死
        // 就处理剩余积压。
        const auto later = conn_.scalar(
            conn_.st.recheck,
            "SELECT coalesce((SELECT CAST(value AS INTEGER) FROM hook_meta "
            "WHERE key='last_claim'),0) > ?1",
            state.seen_claim_ms);
        if (!later)
        {
            return std::unexpected{later.error()};
        }
        if (*later != 0)
        {
            return std::unexpected{Error::busy};
        }
        const auto total = conn_.scalar(
            conn_.st.total,
            "SELECT count(DISTINCT norm) FROM digest_entry "
            "WHERE state=0 AND id <= ?1",
            state.upper_bound);
        if (!total)
        {
            return std::unexpected{total.error()};
        }
        out.total_groups = *total;
        const auto groups = select_claim_rows_(state.upper_bound, limit);
        if (!groups)
        {
            return std::unexpected{groups.error()};
        }
        // 认领时刻：写锁已经在手，紧挨着认领更新读一次时钟（只读时钟，
        // 不做探活与文件操作）。紧挨着更新读，这次提交之前别的进程见到
        // 的认领时刻都比它小，复查才认得出来这次认领。
        const std::int64_t claimed_ms = cg::util::cstd::epoch_ms();
        if (const auto updated = conn_.run(
                conn_.st.claim_update,
                "UPDATE digest_entry SET state=1, claimed_ms=?2, claimant=?3 "
                "WHERE state=0 AND id <= ?1 AND norm IN (SELECT norm FROM "
                "(SELECT norm, MIN(id) AS first_id FROM digest_entry "
                "WHERE state=0 AND id <= ?1 GROUP BY norm "
                "ORDER BY first_id, norm LIMIT ?4))",
                state.upper_bound,
                claimed_ms,
                claimant,
                limit);
            !updated)
        {
            return std::unexpected{updated.error()};
        }
        // 认到了组才留痕迹：零组的认领没有消费任何行，不该挡住后来的人。
        if (!groups->empty())
        {
            if (const auto marked = conn_.run(
                    conn_.st.claim_mark,
                    "INSERT INTO hook_meta(key, value) "
                    "VALUES ('last_claim', ?1) "
                    "ON CONFLICT(key) DO UPDATE SET value=excluded.value",
                    std::to_string(claimed_ms));
                !marked)
            {
                return std::unexpected{marked.error()};
            }
        }
        out.groups = std::move(*groups);
        if (const auto committed = tx.commit(); !committed)
        {
            return std::unexpected{committed.error()};
        }
        return out;
    }

    auto Journal::release(
        std::string_view             claimant,
        std::span<const std::string> norms) -> std::expected<void, Error>
    {
        if (norms.empty())
        {
            return {};
        }
        Connection::Tx tx{conn_};
        if (!tx.ok())
        {
            return std::unexpected{tx.error()};
        }
        for (const std::string& norm : norms)
        {
            if (const auto released = conn_.run(
                    conn_.st.release,
                    "UPDATE digest_entry SET state=0, claimed_ms=NULL, "
                    "claimant=NULL WHERE claimant=?1 AND norm=?2",
                    claimant,
                    std::string_view{norm});
                !released)
            {
                return std::unexpected{released.error()};
            }
        }
        return tx.commit();
    }

    auto Journal::append(const EntryInput& input)
        -> std::expected<std::int64_t, Error>
    {
        if (input.norm.empty() || input.path.empty())
        {
            return std::int64_t{0};
        }
        Connection::Tx tx{conn_};
        if (!tx.ok())
        {
            return std::unexpected{tx.error()};
        }
        if (const auto aged = age_in_tx_(input.written_ms); !aged)
        {
            return std::unexpected{aged.error()};
        }
        if (const auto inserted = conn_.run(
                conn_.st.insert,
                "INSERT INTO digest_entry(norm, path, have_line, line, nlines, "
                "comment_only, need_queue, written_ms) "
                "VALUES (?1,?2,?3,?4,?5,?6,?7,?8)",
                input.norm,
                input.path,
                static_cast<std::int64_t>(input.span.have_line),
                std::max<std::int64_t>(input.span.line, 1),
                std::max<std::int64_t>(input.span.nlines, 1),
                static_cast<std::int64_t>(input.span.comment_only),
                static_cast<std::int64_t>(input.need_queue),
                input.written_ms);
            !inserted)
        {
            return std::unexpected{inserted.error()};
        }
        const auto id =
            conn_.scalar(conn_.st.last_rowid, "SELECT last_insert_rowid()");
        if (!id)
        {
            return std::unexpected{id.error()};
        }
        if (const auto committed = tx.commit(); !committed)
        {
            return std::unexpected{committed.error()};
        }
        return *id;
    }

    auto Journal::status_counts(std::int64_t flush_since_ms)
        -> std::expected<StatusCounts, Error>
    {
        const auto statement = conn_.prepared(
            conn_.st.status_entry,
            "SELECT coalesce(sum(state=0),0), "
            "coalesce(sum(state=0 AND need_queue=1),0), "
            "coalesce(sum(state=1),0) FROM digest_entry");
        if (!statement)
        {
            return std::unexpected{statement.error()};
        }
        if (const auto row = Connection::step_row(**statement); !row)
        {
            return std::unexpected{row.error()};
        }
        StatusCounts counts;
        counts.pending = (*statement)->column_int64(0);
        counts.need_queue = (*statement)->column_int64(1);
        counts.claimed = (*statement)->column_int64(2);
        if (const auto end = Connection::step_end(**statement); !end)
        {
            return std::unexpected{end.error()};
        }
        const auto flushes = conn_.scalar(
            conn_.st.status_flush,
            "SELECT count(*) FROM digest_delivery "
            "WHERE source='pretooluse' AND ts_ms > ?1",
            flush_since_ms);
        if (!flushes)
        {
            return std::unexpected{flushes.error()};
        }
        counts.flushes = *flushes;
        return counts;
    }

    // -----------------------------------------------------------------------
    // 正则查询的票与记录
    // -----------------------------------------------------------------------

    auto Journal::open_for_lookup(std::string_view hook_db_path)
        -> std::expected<Journal, Error>
    {
        auto journal = Journal::open(hook_db_path, OpenMode::create_only);
        if (!journal)
        {
            return std::unexpected{journal.error()};
        }
        if (const Error ensured = journal->conn_.ensure_lookup_table();
            ensured != Error::ok)
        {
            return std::unexpected{ensured};
        }
        return journal;
    }

    auto Journal::lookup_age_in_tx_(std::int64_t now_ms)
        -> std::expected<void, Error>
    {
        return conn_.run(
            conn_.st.lookup_age,
            "DELETE FROM lookup_result WHERE (state = 2 AND claimed_ms <= ?1) "
            "OR (state <> 2 AND written_ms <= ?2)",
            now_ms - claimed_keep_ms,
            now_ms - lookup_ticket_keep_ms);
    }

    auto Journal::lookup_put_ticket(
        const LookupRequest& request,
        std::int64_t         now_ms) -> std::expected<void, Error>
    {
        Connection::Tx tx{conn_};
        if (!tx.ok())
        {
            return std::unexpected{tx.error()};
        }
        if (const auto aged = lookup_age_in_tx_(now_ms); !aged)
        {
            return std::unexpected{aged.error()};
        }
        // 键已存在：主键约束拒绝插入，带回 failed，守卫回滚；绝不用"有就
        // 替换"，那会抹掉一份还没送出的记录。
        if (const auto inserted = conn_.run(
                conn_.st.lookup_ins,
                "INSERT INTO lookup_result(key, pattern, path_filter, "
                "written_ms) VALUES (?1, ?2, ?3, ?4)",
                request.key,
                request.pattern,
                request.path_filter,
                now_ms);
            !inserted)
        {
            return std::unexpected{inserted.error()};
        }
        return tx.commit();
    }

    auto Journal::lookup_set_worker_pid(std::string_view key, std::int64_t pid)
        -> std::expected<void, Error>
    {
        return conn_.run(
            conn_.st.lookup_pid,
            "UPDATE lookup_result SET worker_pid=?2 WHERE key=?1 AND state=0",
            key,
            pid);
    }

    auto Journal::read_lookup_(std::string_view key)
        -> std::expected<std::optional<LookupRow>, Error>
    {
        const auto statement = conn_.prepared(
            conn_.st.lookup_row,
            "SELECT pattern, path_filter, worker_pid, state, text, written_ms "
            "FROM lookup_result WHERE key=?1",
            key);
        if (!statement)
        {
            return std::unexpected{statement.error()};
        }
        const auto present = Connection::step_maybe_row(**statement);
        if (!present)
        {
            return std::unexpected{present.error()};
        }
        if (!*present)
        {
            return std::nullopt;
        }
        LookupRow row;
        row.pattern = (*statement)->column_text(0);
        row.path_filter = (*statement)->column_text(1);
        row.worker_pid = (*statement)->column_int64(2);
        switch ((*statement)->column_int64(3))
        {
        case 1:
            row.kind = LookupKind::ready;
            break;
        case 2:
            row.kind = LookupKind::claimed;
            break;
        default:
            row.kind = LookupKind::ticket;
            break;
        }
        row.text = (*statement)->column_text(4);
        row.written_ms = (*statement)->column_int64(5);
        if (const auto end = Connection::step_end(**statement); !end)
        {
            return std::unexpected{end.error()};
        }
        return row;
    }

    auto Journal::lookup_read(std::string_view key)
        -> std::expected<std::optional<LookupRow>, Error>
    {
        return read_lookup_(key);
    }

    auto Journal::lookup_claim(
        std::string_view key,
        std::string_view claimant,
        std::int64_t now_ms) -> std::expected<std::optional<std::string>, Error>
    {
        // 单条更新本身就是原子的，不另开事务；changes() 读的是本连接最近
        // 一条语句的影响行数，复位与清绑定都不改变它。
        if (const auto updated = conn_.run(
                conn_.st.lookup_claim,
                "UPDATE lookup_result SET state=2, claimed_ms=?2, "
                "claimant=?3 WHERE key=?1 AND state=1",
                key,
                now_ms,
                claimant);
            !updated)
        {
            return std::unexpected{updated.error()};
        }
        const auto changes =
            conn_.scalar(conn_.st.lookup_changes, "SELECT changes()");
        if (!changes)
        {
            return std::unexpected{changes.error()};
        }
        if (*changes != 1)
        {
            return std::nullopt;
        }
        // 认领到了：这一行已经是自己的，读回文本。
        const auto row = read_lookup_(key);
        if (!row)
        {
            return std::unexpected{row.error()};
        }
        if (!row->has_value())
        {
            return std::nullopt;
        }
        return (*row)->text;
    }

    auto Journal::lookup_finish(
        std::string_view key,
        std::string_view text,
        std::int64_t     now_ms) -> std::expected<void, Error>
    {
        if (!text.empty())
        {
            return conn_.run(
                conn_.st.lookup_ready,
                "UPDATE lookup_result SET state=1, text=?2, ready_ms=?3 "
                "WHERE key=?1 AND state=0",
                key,
                text,
                now_ms);
        }
        return lookup_discard_ticket(key);
    }

    auto Journal::lookup_discard_ticket(std::string_view key)
        -> std::expected<void, Error>
    {
        return conn_.run(
            conn_.st.lookup_ticket_delete,
            "DELETE FROM lookup_result WHERE key=?1 AND state=0",
            key);
    }

    auto Journal::lookup_delete_row(std::string_view key)
        -> std::expected<void, Error>
    {
        return conn_.run(
            conn_.st.lookup_row_delete,
            "DELETE FROM lookup_result WHERE key=?1",
            key);
    }

    // -----------------------------------------------------------------------
    // 一次性写与认领者记号
    // -----------------------------------------------------------------------

    /** @brief 一次性写一条记录：自带开库（不存在就建、坏库就重建）。展示
     *        路径或规范化路径为空时直接返回成功，不开库。 */
    auto append_entry(std::string_view hook_db_path, const EntryInput& input)
        -> std::expected<void, Error>
    {
        if (input.norm.empty() || input.path.empty())
        {
            return {};
        }
        auto journal = Journal::open_for_write(hook_db_path);
        if (!journal)
        {
            return std::unexpected{journal.error()};
        }
        if (const auto appended = journal->append(input); !appended)
        {
            return std::unexpected{appended.error()};
        }
        return {};
    }

    /** @brief 一次性记一次投递：自带开库（不存在就建、坏库就重建）。 */
    auto record_delivery(
        std::string_view hook_db_path,
        std::string_view source,
        std::int64_t     now_ms) -> std::expected<void, Error>
    {
        auto journal = Journal::open_for_write(hook_db_path);
        if (!journal)
        {
            return std::unexpected{journal.error()};
        }
        return journal->record_delivery(source, now_ms);
    }

    /** @brief 认领者记号：一个进程一个（首次调用时生成，之后原样返回）。
     *        形如 pid:<进程号>:t<滴答>:n<随机>。 */
    auto claimant_token() -> std::string_view
    {
        static const std::string token = std::format(
            "pid:{}:t{}:n{}",
            cg::util::platform::current_pid(),
            std::chrono::steady_clock::now().time_since_epoch().count(),
            cg::util::platform::make_nonce() & 0xFFFFFFFFFFFFULL);
        return token;
    }

    /** @brief 从认领者记号里取进程号；形状不对返回 0。 */
    auto claimant_pid(std::string_view token) -> std::int64_t
    {
        constexpr std::string_view prefix = "pid:";
        if (!token.starts_with(prefix))
        {
            return 0;
        }
        const std::string_view digits = token.substr(prefix.size());
        const std::string_view number = digits.substr(0, digits.find(':'));
        std::int64_t           pid = 0;
        const char* const      first = number.data();
        const auto parsed = std::from_chars(first, first + number.size(), pid);
        if (parsed.ec != std::errc{} || parsed.ptr != first + number.size()
            || pid <= 0)
        {
            return 0;
        }
        return pid;
    }

} // namespace cg::db::hookjournal
