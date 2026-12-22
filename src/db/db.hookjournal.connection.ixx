module;
// SQLite 原生接口的打开旗标与结果码都是宏，宏不跨模块边界，头文件只能
// 放在使用它的单元的全局模块片段里：连接配置要旗标，步进的结局要结果码。
#include <sqlite3.h>

/**
 * @module cg.db.hookjournal.connection
 *
 * @brief 钩子库的连接层：打开方式、结构核对与重建、事务守卫、语句的惰性
 *        预编译与公共跑法。
 *
 * @internal
 * 钩子库是主库旁边一个可以随时丢弃的小数据库；本单元只管连接与结构，
 * 记录、认领这些动作在 cg.db.hookjournal。结果分类 Error 在这里定义：除
 * ok 之外，对钩子来说一律等于"本轮静默、退出码 0"，调用方不重试、不打
 * 印。
 * 读路径按读写、不建打开，写路径按读写、不存在就建打开，没有任何一处按
 * 只读打开：只读连接读不了"提交进行到一半被杀"的库。文件不是数据库、或
 * 结构版本号比自己旧时，只有写记录与记投递那两条路径会关掉连接、把库文
 * 件连同同名日志文件一起删掉再重建；启动器写票的打开带建但不重建，坏库
 * 原样报错、由启动器回原地查询。版本号比自己新则一律不动文件。
 * 连接由第三方连接类的成员持有；语句槽声明在连接之后，先于连接销毁。要
 * 判断结果码的语句一律走拥有型预编译语句、从步进的结局拿结果码，只有建
 * 表的整段文本走执行助手。每一次写都是一个短事务，多步的写从立即事务
 * 开始；事务里只跑语句，出了错就回滚并放弃本轮，绝不就地重试。
 * 与图存储单元互不依赖。
 */
export module cg.db.hookjournal.connection;

import std;
import cg.util.platform;
import cg.db.native;
import sqlpp23.sqlite3;

namespace
{

    namespace fs = std::filesystem;

    /**
     * @brief 建库的整段文本：三张表、一个索引与结构版本号。
     *
     * @internal
     * 以后只加表的改动不进这段文本：结构核对只比版本号，已经按当前版本号建
     * 好的库里不会有新加的表，所以新表自己写一段"不存在就建"的文本，由它
     * 的写路径在开库之后补建（先例见下面的正则查询记录表）。记录表的编号
     * 列用永不重用的自增写法：先后只看编号，冲刷入口记下的上限也靠它保证
     * "入口之后写入的行留到下一轮"。末尾的版本号与 schema_version 是同一
     * 个数。
     */
    constexpr const char* schema_ddl =
        "CREATE TABLE IF NOT EXISTS digest_entry ("
        "id INTEGER PRIMARY KEY AUTOINCREMENT, "
        "norm TEXT NOT NULL, "
        "path TEXT NOT NULL, "
        "have_line INTEGER NOT NULL DEFAULT 0, "
        "line INTEGER NOT NULL DEFAULT 1, "
        "nlines INTEGER NOT NULL DEFAULT 1, "
        "comment_only INTEGER NOT NULL DEFAULT 0, "
        "need_queue INTEGER NOT NULL DEFAULT 0, "
        "state INTEGER NOT NULL DEFAULT 0, "
        "written_ms INTEGER NOT NULL, "
        "claimed_ms INTEGER, "
        "claimant TEXT); "
        "CREATE INDEX IF NOT EXISTS digest_entry_state "
        "ON digest_entry(state, written_ms); "
        "CREATE TABLE IF NOT EXISTS digest_delivery ("
        "id INTEGER PRIMARY KEY, source TEXT NOT NULL, "
        "ts_ms INTEGER NOT NULL); "
        "CREATE TABLE IF NOT EXISTS hook_meta ("
        "key TEXT PRIMARY KEY, value TEXT NOT NULL); "
        "PRAGMA user_version = 1;";

    /**
     * @brief 正则查询记录表的整段文本：一张表、一个索引。
     *
     * @internal
     * 这张表是结构版本号定为 1 之后才加的，所以不进建库文本、也不升版本
     * 号：已经按版本 1 建好的钩子库里没有它，由启动器这条写路径在开库之
     * 后用"不存在就建"补建一次（表已在时代价几微秒、不起写事务）；读路径
     * 不补建，表不在时预编译失败按结构不符静默。同一行先是票（状态 0），
     * 工作进程落下文本后是记录（状态 1），认领后是已认领（状态 2）；老化
     * 只在写票的立即事务里做。
     */
    constexpr const char* lookup_ddl =
        "CREATE TABLE IF NOT EXISTS lookup_result ("
        "key TEXT PRIMARY KEY, pattern TEXT NOT NULL, "
        "path_filter TEXT NOT NULL DEFAULT '', written_ms INTEGER NOT NULL, "
        "worker_pid INTEGER, state INTEGER NOT NULL DEFAULT 0, "
        "text TEXT, ready_ms INTEGER, claimed_ms INTEGER, claimant TEXT); "
        "CREATE INDEX IF NOT EXISTS lookup_result_state "
        "ON lookup_result(state, written_ms);";

} // namespace

export namespace cg::db::hookjournal
{

    /** @brief 结构版本号：只加表不升号，改已有表的列才升号。 */
    inline constexpr std::int64_t schema_version = 1;

    static_assert(
        schema_version == 1,
        "the version written by the schema text must match schema_version");

    /** @brief 忙等待（毫秒）：与钩子快速路径探测主库、入队的上限同一个
     *        数，库被别的进程占着时最多等这么久。 */
    inline constexpr std::int64_t busy_timeout_ms = 150;

    /**
     * @brief 结果分类。除 ok 之外，对钩子来说一律等于"本轮静默、退出码
     *        0"。
     */
    enum class Error
    {
        ok,            ///< 成功
        missing,       ///< 库文件不存在，或打开这一步报库打不开
        busy,          ///< 别的进程正占着库；或认领事务里复查到别人的新认领
        corrupt,       ///< 文件不是数据库或已损坏（只在读版本号那一步判定）
        newer_schema,  ///< 库的结构版本号比自己新：不动文件
        structure,     ///< 库的结构版本号比自己旧，或版本号对但表不全
        epoch_changed, ///< 库代号与入口读到的不同：库被删掉重建过，事务已回滚
        failed         ///< 其余一切错误
    };

    /**
     * @brief 打开方式。三档都按读写打开，差别只在带不带"不存在就建"与
     *        坏库要不要重建。
     */
    enum class OpenMode
    {
        read,       ///< 读写、不建：库文件不存在带回 missing
        write,      ///< 读写、不存在就建；坏库删掉重建
        create_only ///< 读写、不存在就建；坏库不重建、原样报错
    };

    /**
     * @brief 语句槽：每条语句一个槽，第一次用到才预编译。
     *
     * @internal
     * 槽放在一个结构里、声明在连接之后：整体先于连接销毁，重建库时一次赋
     * 值就能全部放掉。语句文本由使用它的动作给出，一个槽只对应一条语句。
     */
    struct Statements
    {
        cg::db::NativeStatement tx_begin, tx_commit, tx_rollback;
        cg::db::NativeStatement user_version, tables, epoch, meta_ins;
        cg::db::NativeStatement entry, recent, status_entry, status_flush;
        cg::db::NativeStatement age_entry, age_delivery;
        cg::db::NativeStatement recheck, total, claim_rows, claim_update;
        cg::db::NativeStatement claim_mark, release, delete_claimed;
        cg::db::NativeStatement insert, last_rowid, delivery_ins;
        cg::db::NativeStatement drain_paths, clear_flags;
        cg::db::NativeStatement lookup_ins, lookup_pid, lookup_row;
        cg::db::NativeStatement lookup_ready, lookup_claim, lookup_changes;
        cg::db::NativeStatement lookup_ticket_delete, lookup_row_delete;
        cg::db::NativeStatement lookup_age;
    };

    static_assert(std::is_nothrow_move_constructible_v<Statements>);
    static_assert(std::is_nothrow_move_assignable_v<Statements>);

    /**
     * @brief 一条打开的钩子库连接，连同语句槽与公共跑法。只能移动。
     *
     * @internal
     * 成员声明次序即析构次序的反面：连接最先声明、最后析构，语句槽其后，
     * 所以连接关闭时连接上没有未销毁的语句。每次使用前先复位、清绑定；读
     * 语句要么跑到结束要么立即复位，不停在半路占着共享锁。
     */
    class Connection
    {
        enum class SchemaKind
        {
            current, ///< 版本号与自己相同
            fresh,   ///< 版本号为零且没有用户表（全新库或零字节文件）
            old,     ///< 版本号不为零却比自己小，或版本号为零却已经有表
            newer    ///< 版本号比自己大
        };

        /** @brief 连接先声明、最后析构。 */
        std::optional<sqlpp::sqlite3::connection> db_;

    public:
        /**
         * @brief 事务守卫：构造时步进立即事务的开始，结局记在对象里而
         *        不抛；开成了且还没结束的守卫在析构里回滚。
         *
         * @internal
         * 形状照图存储单元的事务守卫，差别有两处：开事务的结局不抛（钩
         * 子库里"忙"是预期中的结局，要映射成结果分类）；不可移动（避免被
         * 移走的对象在析构里回滚别人的事务）。开始被拒时没有事务，既不
         * 能回滚也不能重试，析构什么都不做。
         */
        class Tx
        {
        public:
            explicit Tx(Connection& connection) : connection_{connection}
            {
                begin_();
            }

            Tx(const Tx&) = delete;
            auto operator=(const Tx&) -> Tx& = delete;
            Tx(Tx&&) = delete;
            auto operator=(Tx&&) -> Tx& = delete;

            ~Tx()
            {
                if (begun_ && !done_)
                {
                    connection_.rollback_quietly_();
                }
            }

            /** @brief 事务开成了没有。 */
            [[nodiscard]]
            auto ok() const noexcept -> bool
            {
                return begun_;
            }

            /** @brief 开事务失败时的结果分类。 */
            [[nodiscard]]
            auto error() const noexcept -> Error
            {
                return error_;
            }

            /** @brief 步进提交；不是走到末尾就带回结果分类，析构再回滚。 */
            auto commit() -> std::expected<void, Error>
            {
                const auto committed =
                    connection_.run(connection_.st.tx_commit, "COMMIT");
                if (!committed)
                {
                    return std::unexpected{committed.error()};
                }
                done_ = true;
                return {};
            }

        private:
            /** @brief 步进立即事务的开始。 */
            auto begin_() -> void
            {
                const auto begun =
                    connection_.run(connection_.st.tx_begin, "BEGIN IMMEDIATE");
                if (!begun)
                {
                    error_ = begun.error();
                    return;
                }
                begun_ = true;
            }

            Connection& connection_;
            bool        begun_ = false;
            bool        done_ = false;
            Error       error_ = Error::ok;
        };

        /** @brief 语句槽。 */
        Statements st;

        /** @brief 打开：read 按读写、不建（库不存在带回 missing，读路径
         *        绝不建出文件）；write 与 create_only 按读写、不存在就建。
         *        文件不是数据库或结构版本号比自己旧时，只有 write 会删掉
         *        重建（删不掉带回 failed），create_only 原样带回；版本号
         *        比自己新则都不动文件。 */
        [[nodiscard]]
        static auto open(std::string_view hook_db_path, OpenMode mode)
            -> std::expected<Connection, Error>;

        /** @brief 关闭连接（语句槽先于连接销毁）。函数体留空是有意为之：
         *        微软编译器的模块重发射会重复综合 defaulted 的析构函数，
         *        与图存储单元同款。 */
        ~Connection();
        Connection(const Connection&) = delete;
        auto operator=(const Connection&) -> Connection& = delete;
        Connection(Connection&&) noexcept = default;
        auto operator=(Connection&&) noexcept -> Connection& = default;

        /** @brief 取一条已预编译、已复位、已清绑定、已绑好参数的语句；
         *        第一次用到才预编译，预编译失败按结构不符，绑定失败按失
         *        败（语句已复位）。参数按 ?1、?2 的序号绑定：整数走绑整
         *        数，其余（文本）走绑文本。 */
        template <typename... Values>
        [[nodiscard]]
        auto prepared(
            cg::db::NativeStatement& slot,
            const char*              sql,
            const Values&... values)
            -> std::expected<cg::db::NativeStatement*, Error>;

        /** @brief 跑一条不返回行的语句：结局必须是走到末尾。 */
        template <typename... Values>
        auto run(
            cg::db::NativeStatement& slot,
            const char*              sql,
            const Values&... values) -> std::expected<void, Error>;

        /** @brief 跑一条恰好返回一行一列整数的语句，带回那个整数。 */
        template <typename... Values>
        [[nodiscard]]
        auto scalar(
            cg::db::NativeStatement& slot,
            const char*              sql,
            const Values&... values) -> std::expected<std::int64_t, Error>;

        /** @brief 步进一次拿到第一行；没有行就复位并报错（汇总语句恒有
         *        一行，没有行按结构不符）。 */
        [[nodiscard]]
        static auto step_row(cg::db::NativeStatement& statement)
            -> std::expected<void, Error>;

        /** @brief 步进一次：有行带回真；语句已走到末尾则复位并带回假；
         *        其余结局复位并报错。读语句靠它要么跑到结束、要么立即复
         *        位，不停在半路占着共享锁。 */
        [[nodiscard]]
        static auto step_maybe_row(cg::db::NativeStatement& statement)
            -> std::expected<bool, Error>;

        /** @brief 把一条读语句步进到结束；不是走到末尾就复位并报错。 */
        [[nodiscard]]
        static auto step_end(cg::db::NativeStatement& statement)
            -> std::expected<void, Error>;

        /** @brief 补建正则查询记录表（"不存在就建"）。只由启动器这条写
         *        路径在开库之后调；读路径不补建。失败按 failed。 */
        auto ensure_lookup_table() -> Error;

        /** @brief 语句步进出错时的结果分类：只有"忙"单独成一类，其余一
         *        律是 failed（绝不按坏库处理）。 */
        [[nodiscard]]
        static constexpr auto step_error_(int code) noexcept -> Error
        {
            return code == SQLITE_BUSY ? Error::busy : Error::failed;
        }

    private:
        /** @brief 只记路径，不开库；开库由静态入口做。 */
        explicit Connection(std::string_view hook_db_path) : path_{hook_db_path}
        {
        }

        /** @brief 读版本号那一步出错时的结果分类：忙、坏库两种单独成类。 */
        [[nodiscard]]
        static constexpr auto version_error_(int code) noexcept -> Error
        {
            if (code == SQLITE_BUSY)
            {
                return Error::busy;
            }
            if (code == SQLITE_NOTADB || code == SQLITE_CORRUPT)
            {
                return Error::corrupt;
            }
            return Error::failed;
        }

        /** @brief 建连接：create 为真时带"不存在就建"；连接器抛出的结果
         *        码 14 按库不存在，其余按失败。 */
        auto connect_(bool create) -> Error;

        /** @brief 用连接器自己的执行路径发一条设置忙等待的语句。 */
        auto arm_busy_timeout_() -> Error;

        /** @brief 核对结构并处理：版本号对就成功；版本号为零且没有用户
         *        表当作全新库（带建的一方建表、读的一方按不存在）；版本号
         *        比自己旧或文件不是数据库时，只有 write 删掉重建（至多一
         *        次），其余两种打开原样带回。 */
        auto settle_schema_(OpenMode mode) -> Error;

        /** @brief 读一次结构。 */
        [[nodiscard]]
        auto inspect_() -> std::expected<SchemaKind, Error>;

        /** @brief 建库：立即事务里跑整段建表文本、写入库代号。库代号那
         *        一行写成"有就忽略"：两个进程同时首次建库时，后到的那个
         *        留下先到的代号。 */
        auto create_schema_() -> Error;

        /** @brief 重建：放掉语句、关掉连接、删库文件与同名日志文件、再
         *        带建打开并设忙等待。删不掉带回 failed。 */
        auto rebuild_() -> Error;

        /** @brief 读结构版本号：开库后的第一条查结果的语句；坏文件的结
         *        果码落在它的步进上。 */
        [[nodiscard]]
        auto read_version_() -> std::expected<std::int64_t, Error>;

        /** @brief 数用户表：只数名字不以 sqlite_ 开头的表（带自增的表一
         *        建出来就伴随一张内部的计数表）。 */
        [[nodiscard]]
        auto count_tables_() -> std::expected<std::int64_t, Error>;

        /** @brief 按序号从 1 起依次绑定全部参数，全部成功才为真。 */
        template <typename... Values>
        static auto bind_all_(
            cg::db::NativeStatement& statement,
            const Values&... values) noexcept -> bool
        {
            bool ok = true;
            if constexpr (sizeof...(Values) != 0)
            {
                int index = 1;
                ((ok = bind_one_(statement, index++, values) && ok), ...);
            }
            return ok;
        }

        /** @brief 绑一个参数：整数走绑整数，其余（文本）走绑文本。 */
        template <typename Value>
        static auto bind_one_(
            cg::db::NativeStatement& statement,
            int                      index,
            const Value&             value) noexcept -> bool
        {
            if constexpr (std::is_integral_v<Value>)
            {
                return statement.bind_int64(
                           index,
                           static_cast<std::int64_t>(value))
                       == SQLITE_OK;
            }
            else
            {
                return statement.bind_text(index, std::string_view{value})
                       == SQLITE_OK;
            }
        }

        /** @brief 守卫析构时的回滚：结局一律忽略、绝不抛。 */
        auto rollback_quietly_() noexcept -> void
        {
            try
            {
                static_cast<void>(run(st.tx_rollback, "ROLLBACK"));
            }
            catch (...)
            {
            }
        }

        /** @brief 生成库代号：两个随机数按十六进制拼成 32 个字符。 */
        [[nodiscard]]
        static auto make_epoch_() -> std::string
        {
            return std::format(
                "{:016x}{:016x}",
                cg::util::platform::make_nonce(),
                cg::util::platform::make_nonce());
        }

        /** @brief 删一个文件；本来就不在也算删成功，探测出错按删不掉。 */
        static auto delete_file_(const std::string& file) -> bool
        {
            std::error_code ec;
            const fs::path  path{file};
            if (!fs::exists(path, ec))
            {
                return !ec;
            }
            std::error_code removed;
            fs::remove(path, removed);
            return !removed && !fs::exists(path, ec);
        }

        std::string path_;
    };

    // -----------------------------------------------------------------------
    // 打开与结构
    // -----------------------------------------------------------------------

    Connection::~Connection() {}

    auto Connection::open(std::string_view hook_db_path, OpenMode mode)
        -> std::expected<Connection, Error>
    {
        Connection  connection{hook_db_path};
        const Error connected = connection.connect_(mode != OpenMode::read);
        if (connected != Error::ok)
        {
            return std::unexpected{connected};
        }
        const Error armed = connection.arm_busy_timeout_();
        if (armed != Error::ok)
        {
            return std::unexpected{armed};
        }
        const Error settled = connection.settle_schema_(mode);
        if (settled != Error::ok)
        {
            return std::unexpected{settled};
        }
        return connection;
    }

    auto Connection::connect_(bool create) -> Error
    {
        sqlpp::sqlite3::connection_config config;
        config.path_to_database = path_;
        config.flags =
            SQLITE_OPEN_READWRITE | (create ? SQLITE_OPEN_CREATE : 0);
        try
        {
            db_.emplace(config);
        }
        catch (const sqlpp::sqlite3::exception& e)
        {
            return e.error_code() == SQLITE_CANTOPEN ? Error::missing
                                                     : Error::failed;
        }
        catch (...)
        {
            return Error::failed;
        }
        return Error::ok;
    }

    auto Connection::arm_busy_timeout_() -> Error
    {
        const std::string pragma =
            std::format("PRAGMA busy_timeout = {}", busy_timeout_ms);
        try
        {
            (*db_)(std::string_view{pragma});
        }
        catch (...)
        {
            return Error::failed;
        }
        return Error::ok;
    }

    auto Connection::settle_schema_(OpenMode mode) -> Error
    {
        const bool create = mode != OpenMode::read;
        const bool rebuild = mode == OpenMode::write;
        bool       rebuilt = false;
        for (;;)
        {
            const auto schema = inspect_();
            if (!schema)
            {
                const bool rebuildable =
                    rebuild && !rebuilt && schema.error() == Error::corrupt;
                if (!rebuildable)
                {
                    return schema.error();
                }
            }
            else if (*schema == SchemaKind::current)
            {
                return Error::ok;
            }
            else if (*schema == SchemaKind::newer)
            {
                return Error::newer_schema;
            }
            else if (*schema == SchemaKind::fresh)
            {
                return create ? create_schema_() : Error::missing;
            }
            else if (!rebuild || rebuilt)
            {
                return Error::structure;
            }
            const Error error = rebuild_();
            if (error != Error::ok)
            {
                return error;
            }
            rebuilt = true;
        }
    }

    auto Connection::inspect_() -> std::expected<SchemaKind, Error>
    {
        const auto version = read_version_();
        if (!version)
        {
            return std::unexpected{version.error()};
        }
        if (*version == schema_version)
        {
            return SchemaKind::current;
        }
        if (*version > schema_version)
        {
            return SchemaKind::newer;
        }
        if (*version == 0)
        {
            const auto tables = count_tables_();
            if (!tables)
            {
                return std::unexpected{tables.error()};
            }
            if (*tables == 0)
            {
                return SchemaKind::fresh;
            }
        }
        return SchemaKind::old;
    }

    auto Connection::read_version_() -> std::expected<std::int64_t, Error>
    {
        const auto statement = prepared(st.user_version, "PRAGMA user_version");
        if (!statement)
        {
            return std::unexpected{statement.error()};
        }
        const cg::db::StepOutcome first = (*statement)->step();
        if (!first.has_row())
        {
            (*statement)->reset();
            return std::unexpected{version_error_(first.code)};
        }
        const std::int64_t        version = (*statement)->column_int64(0);
        const cg::db::StepOutcome second = (*statement)->step();
        (*statement)->reset();
        if (!second.finished())
        {
            return std::unexpected{version_error_(second.code)};
        }
        return version;
    }

    auto Connection::count_tables_() -> std::expected<std::int64_t, Error>
    {
        return scalar(
            st.tables,
            "SELECT count(*) FROM sqlite_master WHERE type='table' "
            "AND name NOT LIKE 'sqlite_%'");
    }

    auto Connection::create_schema_() -> Error
    {
        // 库代号在开事务之前生成：事务里只跑语句，读时钟与进程号不在里面。
        const std::string epoch = make_epoch_();
        Tx                tx{*this};
        if (!tx.ok())
        {
            return tx.error();
        }
        if (!cg::db::exec_native(db_->native_handle(), schema_ddl).has_value())
        {
            return Error::failed;
        }
        if (const auto inserted = run(
                st.meta_ins,
                "INSERT OR IGNORE INTO hook_meta(key, value) VALUES (?1, ?2)",
                std::string_view{"epoch"},
                std::string_view{epoch});
            !inserted)
        {
            return inserted.error();
        }
        if (const auto committed = tx.commit(); !committed)
        {
            return committed.error();
        }
        return Error::ok;
    }

    auto Connection::ensure_lookup_table() -> Error
    {
        if (!cg::db::exec_native(db_->native_handle(), lookup_ddl).has_value())
        {
            return Error::failed;
        }
        return Error::ok;
    }

    auto Connection::rebuild_() -> Error
    {
        st = Statements{};
        db_.reset();
        if (!delete_file_(path_) || !delete_file_(path_ + "-journal"))
        {
            return Error::failed;
        }
        const Error connected = connect_(true);
        if (connected != Error::ok)
        {
            return connected;
        }
        return arm_busy_timeout_();
    }

    // -----------------------------------------------------------------------
    // 语句的公共跑法
    // -----------------------------------------------------------------------

    template <typename... Values>
    auto Connection::prepared(
        cg::db::NativeStatement& slot,
        const char*              sql,
        const Values&... values)
        -> std::expected<cg::db::NativeStatement*, Error>
    {
        if (!slot.valid())
        {
            auto made =
                cg::db::NativeStatement::prepare(db_->native_handle(), sql);
            if (!made)
            {
                return std::unexpected{Error::structure};
            }
            slot = std::move(*made);
        }
        slot.reset();
        slot.clear_bindings();
        if (!bind_all_(slot, values...))
        {
            slot.reset();
            return std::unexpected{Error::failed};
        }
        return &slot;
    }

    auto Connection::step_maybe_row(cg::db::NativeStatement& statement)
        -> std::expected<bool, Error>
    {
        const cg::db::StepOutcome outcome = statement.step();
        if (outcome.has_row())
        {
            return true;
        }
        statement.reset();
        if (outcome.finished())
        {
            return false;
        }
        return std::unexpected{step_error_(outcome.code)};
    }

    auto Connection::step_row(cg::db::NativeStatement& statement)
        -> std::expected<void, Error>
    {
        const auto present = step_maybe_row(statement);
        if (!present)
        {
            return std::unexpected{present.error()};
        }
        if (!*present)
        {
            return std::unexpected{Error::structure};
        }
        return {};
    }

    auto Connection::step_end(cg::db::NativeStatement& statement)
        -> std::expected<void, Error>
    {
        const cg::db::StepOutcome outcome = statement.step();
        statement.reset();
        if (!outcome.finished())
        {
            return std::unexpected{step_error_(outcome.code)};
        }
        return {};
    }

    template <typename... Values>
    auto Connection::run(
        cg::db::NativeStatement& slot,
        const char*              sql,
        const Values&... values) -> std::expected<void, Error>
    {
        const auto statement = prepared(slot, sql, values...);
        if (!statement)
        {
            return std::unexpected{statement.error()};
        }
        const cg::db::StepOutcome outcome = (*statement)->step();
        (*statement)->reset();
        if (!outcome.finished())
        {
            return std::unexpected{step_error_(outcome.code)};
        }
        return {};
    }

    template <typename... Values>
    auto Connection::scalar(
        cg::db::NativeStatement& slot,
        const char*              sql,
        const Values&... values) -> std::expected<std::int64_t, Error>
    {
        const auto statement = prepared(slot, sql, values...);
        if (!statement)
        {
            return std::unexpected{statement.error()};
        }
        if (const auto row = step_row(**statement); !row)
        {
            return std::unexpected{row.error()};
        }
        const std::int64_t value = (*statement)->column_int64(0);
        if (const auto end = step_end(**statement); !end)
        {
            return std::unexpected{end.error()};
        }
        return value;
    }

} // namespace cg::db::hookjournal
