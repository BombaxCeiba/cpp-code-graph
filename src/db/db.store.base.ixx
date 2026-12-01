module;
#include <sqlite3.h>

/**
 * @module cg.db.store.base
 *
 * @brief 图存储门面分层继承链的链头 GraphStoreBase：数据库连接的唯一拥有者。数
 *        据成员、事务守卫、打开与引导、版本守卫、元数据、字符串驻留都在这一层。
 *
 * @internal
 * 图存储门面 cg.db.store 家族的单元。门面 GraphStore 是一条分层继承链的最上层，
 * 对外只有它：链头在本单元，其上每层一个接口单元、只放成员函数并继承下一层，调
 * 用只能从上层到下层。
 *
 * @internal
 * 语句表（cg.db.store.statements）与私有实现结构（cg.db.store.core）在细节命名
 * 空间 cg::db::store_detail 里，链头类也定义在这个命名空间里（成员函数体里裸写
 * 的语句下标与辅助函数名照常解析）。
 *
 * @internal
 * 全局模块片段包含 <sqlite3.h>：字符串批量收养直接调 sqlite 接口。
 */
export module cg.db.store.base;

import std;
import cg.util;
import cg.util.json;
import sqlpp23.core;
import sqlpp23.sqlite3;
import cg.db.schema;
import cg.db.tables;
export import cg.db.store.core;

namespace cg::db
{
    /**
     * @brief schema 版本不匹配：库由另一代 ccg 写就，拒绝打开。
     *
     * 类型化（而非裸 runtime_error）使调用方（cg.cli.runners 的
     * open_store_create）能按类型识别这一类失败并决定是否重建文件，
     * 不依赖错误文案匹配。
     */
    export struct SchemaMismatchError final : std::runtime_error
    {
        using std::runtime_error::runtime_error;
    };
} // namespace cg::db

namespace cg::db::store_detail
{
    /**
     * @brief 图存储门面分层继承链的链头：进程内数据库连接的唯一拥有者。数据成
     *        员、事务守卫、打开与引导、版本守卫、元数据、字符串驻留都在这一层；
     *        门面 GraphStore 是链的最上层，对外只有它。
     *
     * @internal
     * 全店不变式：sqlpp 的结果包装器从不重置其缓存的语句，因此每个结果循环都必
     * 须跑到完成（步进到 DONE）——DONE 释放隐式读事务；中途弃置的游标会把它挂
     * 着，而一旦任何其它连接提交，本连接后续的每个 autocommit 写都会立刻以
     * BUSY_SNAPSHOT 失败（busy_timeout 熬不过过期快照）。绝不在结果循环内部
     * return。这条不变式约束链上每一层的成员函数。
     *
     * @internal
     * 调用只能从上层到下层：链头的函数不调用任何上层的函数。被上层用到的
     * impl_、file_path_cache_ 与 indexed_hash_of_ 放在 protected 段；只有链头自
     * 己用的（interner_ 与字符串读写、引导、字典种子四个函数）留在 private 段。
     */
    export class GraphStoreBase
    {
    public:
        /**
         * @brief 打开（必要时创建）`path` 处的数据库（":memory:" 可用），
         *        武装忙超时与 PRAGMA，在全新文件上建 schema，并拒绝不兼容
         *        的 schema_version。
         *
         * @internal
         * 忙超时先于任何触碰文件的操作：WAL pragma 与引导 DDL 也是
         * 写，它们必须排在并发写者（实时协调、引擎批处理）后面，而不是
         * 以未等待的 "database is locked" 失败。connection_config 没有超时
         * 字段，该 PRAGMA 是每条连接唯一的武装点。
         */
        explicit GraphStoreBase(std::string_view path);
        /**
         * @brief 同上，但把忙超时（毫秒）作为连接上的**第一条**语句武装。
         *
         * @internal
         * 钩子的快速路径必须在一个仍持有写锁的批次前进场：默认 30 秒的忙
         * 超时会让一次探测/入队把整个工具事件拖住。专用重载让调用方把等待
         * 压到百毫秒级，失败即走旁路（journal），绝不阻塞会话。
         */
        explicit GraphStoreBase(
            std::string_view path,
            std::int64_t     busy_timeout_ms);
        /**
         * @internal
         * 用户提供的空函数体，刻意不是 `= default`：MSVC 的模块重发射路径
         * 会从 BMI 把类外 defaulted 成员重新综合成 COMDAT，而本模块 TU
         * 仍持有强定义 → LNK2005（已探针验证，MSVC 移植注记）。此处语义
         * 等价：该类既非平凡可析构、也不经析构函数多态。
         */
        ~GraphStoreBase();
        GraphStoreBase(const GraphStoreBase&) = delete;
        GraphStoreBase& operator=(const GraphStoreBase&) = delete;
        GraphStoreBase(GraphStoreBase&&) = delete;
        GraphStoreBase& operator=(GraphStoreBase&&) = delete;

        /**
         * @brief 返回 `s` 的 str id，首次见到时存入。重复调用由内存缓存
         *        供答。
         */
        auto intern(std::string_view s) -> StrId;
        [[nodiscard]]
        auto find_str(std::string_view s) -> std::optional<StrId>;
        auto str_of(StrId id) -> std::string;

        /**
         * @brief 编号对应的文本视图，指向驻留器里的稳定拷贝（整轮不失效）。
         *
         * @internal 内存里没见过的编号先从库里取一次并收养。视图的有效期
         *           与存储对象相同：驻留器的字符串池只增不搬。
         */
        [[nodiscard]]
        auto str_view_of(StrId id) -> std::string_view;

        /**
         * @brief 批量收养一批编号的文本：一条按编号列表的查询取回库里
         *        已有的行，逐个收养；内存里已有的跳过。
         *
         * @internal 热启动装填快照时，变量名与类型键的编号成千上万，逐个
         *           查库每次都是一条语句；这里合成一条查询。库里没有的编
         *           号（不该出现）在补取时由 `str_of` 抛错。
         */
        void adopt_strings(std::span<const StrId> ids);

        /**
         * @internal
         * 罕见写：每次调用序列化字面值（无参数，因此冲突路径的赋值可以
         * 复用同一个值而不撞参数名字标签）。
         */
        void set_meta(std::string_view key, std::string_view value);
        [[nodiscard]]
        auto meta(std::string_view key) -> std::optional<std::string>;
        /**
         * @brief 移除一条 meta 行（键不存在 = 无操作）。
         *
         * @internal
         * meta 键值契约的 NULL 侧：llvm_path 缺席意味着"默认引擎解析"
         * （ccg config unset）。
         */
        void erase_meta(std::string_view key);

        /**
         * @brief 为图构建器的批量重建（单个事务内数以百万计的键控
         *        upsert）调高连接的页缓存，事后回落到 SQLite 默认。
         *
         * @internal
         * cache_size 是 per-connection 旋钮：不向文件写任何东西，
         * journal/synchronous 保持打开时的原样——批处理无论如何都是单个
         * 事务。负值 cache_size = 每连接 KiB；64 MiB 覆盖批 upsert 的
         * 工作集（符号 + 边 + str 索引），默认 2 MiB 不够。
         */
        void set_bulk_cache(bool on);

        /**
         * @brief 武装本连接的 SQLite 忙超时（毫秒）。
         *
         * 并发的引擎批处理可能持有写锁数分钟，下面的入队/声明事务把它们
         * 熬过去而不是失败（busy_timeout 是 per-connection 的；不向文件
         * 写任何东西）。
         *
         * @internal
         * 实时协调（schema v6，租约判定协议）一组的原则：SQLite 本身
         * 就是协调者——无锁文件；活性由租约时间戳判定，持有者记号里的 pid
         * 只用于识别"租约未到期但持有进程已被杀死"的孤儿声明。组内每个
         * 方法跑一个短事务即返回；它们周围的引擎工作发生在任何协调事务
         * 之外。
         */
        void set_busy_timeout_ms(std::int64_t ms);

        /**
         * @brief 事务 RAII 守卫。
         *
         * 经连接自身的执行路径跑 BEGIN/COMMIT/ROLLBACK（与 sqlpp23 的
         * transaction_t 内部发出的相同语句；那个类类型未被 sqlpp23 模块
         * 导出，因此守卫直接驱动语句）。销毁未完成的 Tx 即回滚。
         *
         * @internal
         * `immediate` 在 BEGIN（BEGIN IMMEDIATE）时取写锁而非首次写时：
         * 实时 claim/take 事务必须相对其它写者原子判定，引擎批处理事务
         * 也不得竞速升级其 WAL 读快照——窗口期内已有写者提交时，升级以
         * 不可等待的 BUSY（SQLITE_BUSY_SNAPSHOT）失败，而 BEGIN
         * IMMEDIATE 像任何取锁一样停在 busy_timeout 里。
         *
         * 刻意只持有 store 引用与 std 状态：这里出现 sqlpp 类型的成员会
         * 把该类型放进导出（嵌套）类的 IFC（实现结构 Impl 在
         * cg.db.store.core）。
         */
        class Tx
        {
        public:
            explicit Tx(GraphStoreBase& store, bool immediate = false)
                : store_(store)
            {
                exec_(immediate ? "BEGIN IMMEDIATE" : "BEGIN");
            }
            Tx(const Tx&) = delete;
            Tx&  operator=(const Tx&) = delete;
            void commit()
            {
                exec_("COMMIT");
                done_ = true;
            }
            void rollback()
            {
                exec_("ROLLBACK");
                done_ = true;
            }
            ~Tx()
            {
                if (!done_)
                {
                    try
                    {
                        exec_("ROLLBACK");
                    }
                    catch (...)
                    {
                    }
                }
            }

        private:
            void exec_(std::string_view sql);

            GraphStoreBase& store_;
            bool            done_ = false;
        };
        auto begin_tx(bool immediate = false) -> Tx
        {
            return Tx{*this, immediate};
        }

    protected:
        /**
         * @internal 库内记录的内容哈希（files.content_hash，按路径查）：
         * 未驻留或无 files 行时无值。出队判定用它对快照哈希——不一致
         * 说明索引不是当前字节的结论。
         */
        auto indexed_hash_of_(std::string_view path)
            -> std::optional<std::string>;

        /** @internal 连接与语句表的拥有者；实现结构见 cg.db.store.core。 */
        std::unique_ptr<Impl> impl_;

    private:
        auto store_str_(std::string_view s) -> StrId;
        auto load_str_(std::string_view s) -> std::optional<StrId>;

        /**
         * @internal
         * 全新文件探测保持在 catalog 表上走类型化 sqlpp23（cg.db 内无任何
         * 裸 SQL）。项目未发布：不维护跨版本迁移——已存库的版本戳与当前
         * schema_version 不符（旧版本或缺戳）时抛 SchemaMismatchError 拒绝
         * 打开，由调用方重建文件（`ccg index --force`；`ccg msbuild` 对
         * schema 失配默认重建）。
         */
        void bootstrap_();

        /**
         * @internal 全新库的字典种子写入：symbol_kinds/edge_types 各一条
         * 多行类型化 insert（DDL 建表后调用，仅全新库一次）。名单唯一来源
         * 是 schema 模块的 name_of(SymbolKind)/name_of(EdgeType)，枚举值即
         * 种子 id，杜绝名单双份。
         */
        void seed_dictionaries_();

        /**
         * @internal 字符串驻留器。三个数据成员按连接、驻留器、文件路径缓存的
         *           次序声明，析构次序反之（文件路径缓存先于驻留器，二者都先于
         *           连接）。
         */
        cg::util::Interner interner_;

    protected:
        /** @internal FileId -> 路径文本的小缓存（失效规则见 file_path）。 */
        std::unordered_map<FileId, std::string> file_path_cache_;
    };

    GraphStoreBase::GraphStoreBase(std::string_view path)
        : GraphStoreBase(path, default_busy_timeout_ms)
    {
    }

    GraphStoreBase::GraphStoreBase(
        std::string_view path,
        std::int64_t     busy_timeout_ms)
        : impl_(std::make_unique<Impl>(make_config(path))), interner_()
    {
        impl_->run(std::format("PRAGMA busy_timeout = {}", busy_timeout_ms));
        for (const std::string_view pragma : open_pragmas)
        {
            impl_->run(pragma);
        }
        bootstrap_();
        impl_->st_.emplace(make_statements(impl_->db_));
        interner_ = cg::util::Interner(
            [this](std::string_view s) { return load_str_(s); },
            [this](std::string_view s) { return store_str_(s); });
    }

    GraphStoreBase::~GraphStoreBase() {}

    void GraphStoreBase::Tx::exec_(std::string_view sql)
    {
        store_.impl_->run(sql);
    }

    void GraphStoreBase::bootstrap_()
    {
        const tab::SqliteMaster sm{};
        bool                    have_meta = false;
        {
            auto rows = impl_->run(
                sqlpp::select(sm.name).from(sm).where(
                    sm.type == "table" and sm.name == "meta"));
            have_meta = std::ranges::distance(rows) > 0;
        }
        if (!have_meta)
        {
            for (const std::string_view stmt : ddl_statements)
            {
                impl_->run(stmt);
            }
            seed_dictionaries_();
            set_meta("schema_version", std::to_string(schema_version));
            set_meta("app_version", cg::util::version);
        }
        else
        {
            const auto version = meta("schema_version");
            if (!(version && std::atoi(version->c_str()) == schema_version))
            {
                throw SchemaMismatchError(
                    std::format(
                        "database schema version mismatch (db has '{}', "
                        "expected {}); recreate it with 'ccg index --force'",
                        version.value_or("<missing>"),
                        schema_version));
            }
        }
        // coord_events 的幂等补建（新库已由上方 DDL 建成，此处为 no-op；
        // 已存的同版本库在这里拿到这张后加的旁路审计表——见
        // coord_events_ddl 的块注释）。失败（探针连接的短 busy 撞上
        // 写者等）只意味着审计暂时缺席：语句层的惰性补建会兜底，
        // 绝不让打开失败。
        try
        {
            for (const std::string_view stmt : coord_events_ddl)
            {
                impl_->run(stmt);
            }
        }
        catch (const std::exception&)
        {
        }
        // 头缓存旁路表的幂等补建 + 侧版本复核（head_cache_side_ddl 块注
        // 释）：版本不匹配的缓存行整表丢弃——缓存是加速器不是事实源，
        // 旧版本行留着只会造成错读。只读连接的写失败被吞（查询路径不消
        // 费缓存表）。meta 戳缺席（老库首次补建）时同样清一次再写戳。
        try
        {
            for (const std::string_view stmt : head_cache_side_ddl)
            {
                impl_->run(stmt);
            }
            const auto side_ver = meta("head_cache_side_ver");
            if (!side_ver.has_value()
                || std::atoi(side_ver->c_str()) != head_cache_side_ver)
            {
                impl_->run("delete from head_cache");
                impl_->run("delete from file_instr_digest");
                set_meta(
                    "head_cache_side_ver",
                    std::to_string(head_cache_side_ver));
            }
        }
        catch (const std::exception&)
        {
        }
    }

    void GraphStoreBase::seed_dictionaries_()
    {
        const tab::SymbolKinds sk{};
        const tab::EdgeTypes   et{};
        auto                   kinds =
            sqlpp::sqlite3::insert_into(sk).columns(sk.kindId, sk.name);
        for (std::int64_t i = 0; i < static_cast<std::int64_t>(kind_count); ++i)
        {
            kinds.add_values(
                sk.kindId = i,
                sk.name = std::string{name_of(symbol_kind_of(i))});
        }
        impl_->run(kinds);
        auto edges =
            sqlpp::sqlite3::insert_into(et).columns(et.typeId, et.name);
        for (std::int64_t i = 0; i < static_cast<std::int64_t>(edge_type_count);
             ++i)
        {
            edges.add_values(
                et.typeId = i,
                et.name = std::string{name_of(edge_type_of(i))});
        }
        impl_->run(edges);
    }

    auto GraphStoreBase::store_str_(std::string_view s) -> StrId
    {
        auto& ins = std::get<INTERN>(*impl_->st_);
        ins.parameters.s = to_string_param(s);
        const auto result = impl_->run(ins);
        if (result.affected_rows != 0)
        {
            return static_cast<StrId>(result.last_insert_id); // 新 rowid
        }
        auto& sel = std::get<STR_BY_S>(*impl_->st_);
        sel.parameters.s = to_string_param(s);
        auto  rows = impl_->run(sel);
        StrId found = 0;
        for (const auto& row : rows)
        {
            found = static_cast<StrId>(row.id);
        }
        if (found == 0)
        {
            throw std::runtime_error(
                "cg.db: str row disappeared between upsert and select");
        }
        return found;
    }

    auto GraphStoreBase::indexed_hash_of_(std::string_view path)
        -> std::optional<std::string>
    {
        const StrId path_id = find_str(path).value_or(0);
        if (path_id == 0)
        {
            return std::nullopt; // 未驻留 / 无 files 行：无法核对
        }
        auto& sel = std::get<FILE_HASH_BY_PATH>(*impl_->st_);
        sel.parameters.pathId = path_id;
        auto                       rows = impl_->run(sel);
        std::optional<std::string> found;
        for (const auto& row : rows)
        {
            if (row.contentHash.has_value())
            {
                found = std::string{*row.contentHash};
            }
        }
        return found;
    }

    auto GraphStoreBase::load_str_(std::string_view s) -> std::optional<StrId>
    {
        auto& sel = std::get<STR_BY_S>(*impl_->st_);
        sel.parameters.s = to_string_param(s);
        auto                 rows = impl_->run(sel);
        std::optional<StrId> found;
        for (const auto& row : rows)
        {
            found = static_cast<StrId>(row.id);
        }
        return found;
    }

    auto GraphStoreBase::intern(std::string_view s) -> StrId
    {
        return interner_.intern(s);
    }

    auto GraphStoreBase::find_str(std::string_view s) -> std::optional<StrId>
    {
        if (const auto cached = interner_.lookup(s))
        {
            return *cached;
        }
        return load_str_(s);
    }

    auto GraphStoreBase::str_of(StrId id) -> std::string
    {
        if (const auto cached = interner_.str(id))
        {
            return std::string{*cached};
        }
        auto& sel = std::get<STR_BY_ID>(*impl_->st_);
        sel.parameters.id = id;
        auto                       rows = impl_->run(sel);
        std::optional<std::string> found;
        for (const auto& row : rows)
        {
            found = std::string{row.s};
        }
        if (!found.has_value())
        {
            throw std::runtime_error(
                std::format("cg.db: no str row with id {}", id));
        }
        return *found;
    }

    auto GraphStoreBase::str_view_of(StrId id) -> std::string_view
    {
        if (const auto cached = interner_.str(id))
        {
            return *cached;
        }
        // str_of 对库里不存在的编号会抛；取到即收养进池，视图从此稳定。
        interner_.adopt(id, str_of(id));
        return *interner_.str(id);
    }

    void GraphStoreBase::adopt_strings(std::span<const StrId> ids)
    {
        std::vector<StrId>        missing;
        std::unordered_set<StrId> seen;
        missing.reserve(ids.size());
        seen.reserve(ids.size() * 2);
        for (const StrId id : ids)
        {
            if (!interner_.str(id).has_value() && seen.insert(id).second)
            {
                missing.push_back(id);
            }
        }
        if (missing.empty())
        {
            return;
        }
        // 一条按编号列表的查询：编号以 JSON 数组交给库里的 json_each。
        cg::util::json::Array arr;
        for (const StrId id : missing)
        {
            arr.add(id);
        }
        const std::string json = cg::util::json::stringify(std::move(arr));
        if (!impl_->str_ids_sel_)
        {
            impl_->str_ids_sel_ = impl_->prepare_side_stmt_(
                "select id, s from str where id in (select value from "
                "json_each(?))");
        }
        if (impl_->str_ids_sel_)
        {
            sqlite3_stmt* sel = impl_->str_ids_sel_.get();
            sqlite3_bind_text(
                sel,
                1,
                json.c_str(),
                static_cast<int>(json.size()),
                SQLITE_TRANSIENT);
            while (sqlite3_step(sel) == SQLITE_ROW)
            {
                const StrId id = sqlite3_column_int64(sel, 0);
                const char* text =
                    reinterpret_cast<const char*>(sqlite3_column_text(sel, 1));
                const auto len =
                    static_cast<std::size_t>(sqlite3_column_bytes(sel, 1));
                interner_.adopt(id, std::string_view{text, len});
            }
            sqlite3_reset(sel);
            sqlite3_clear_bindings(sel);
        }
        // 旁路语句不可用（库版本没有 json_each 等），或查询没返回的编号：
        // 逐个补取（库里没有的编号在 str_of 里抛错）。
        for (const StrId id : missing)
        {
            if (!interner_.str(id).has_value())
            {
                interner_.adopt(id, str_of(id));
            }
        }
    }

    void GraphStoreBase::set_bulk_cache(bool on)
    {
        impl_->run(
            on ? "PRAGMA cache_size = -65536" : "PRAGMA cache_size = -2000");
    }

    void GraphStoreBase::set_busy_timeout_ms(std::int64_t ms)
    {
        impl_->run(std::format("PRAGMA busy_timeout = {}", ms));
    }

    void GraphStoreBase::set_meta(std::string_view key, std::string_view value)
    {
        const tab::Meta m{};
        impl_->run(
            sqlpp::sqlite3::insert_into(m)
                .set(m.key = key, m.value = value)
                .on_conflict(m.key)
                .do_update(m.value = value));
    }

    auto GraphStoreBase::meta(std::string_view key)
        -> std::optional<std::string>
    {
        const tab::Meta m{};
        auto            rows =
            impl_->run(sqlpp::select(m.value).from(m).where(m.key == key));
        std::optional<std::string> out;
        for (const auto& row : rows)
        {
            out = std::string{row.value};
        }
        return out;
    }

    void GraphStoreBase::erase_meta(std::string_view key)
    {
        const tab::Meta m{};
        impl_->run(sqlpp::delete_from(m).where(m.key == key));
    }

} // namespace cg::db::store_detail
