module;
#include <sqlite3.h>
#include <cstdio>

/**
 * @module cg.db.store.core
 *
 * @brief 图存储的私有实现结构 store_detail::Impl（连接、预编译语句元组、语句诊
 *        断环、原生旁路语句与统一执行口）与文本、字节块的参数绑定辅助。
 *
 * @internal
 * 图存储门面 cg.db.store 家族的细节层单元。实现结构随细节命名空间导出：门面继承
 * 链各层的成员函数要用它的完整类型；sqlpp23 的连接与语句元组类型只出现在它内
 * 部，不出现在门面与各层类的数据成员里。
 *
 * @internal
 * 全局模块片段包含 <sqlite3.h>（旁路语句与诊断直接调 sqlite 接口、用 SQLITE_*
 * 宏）与 <cstdio>（诊断倾倒直接用裸的 stderr）。
 */
export module cg.db.store.core;

import std;
import cg.util;
import cg.util.cstd;
import sqlpp23.core;
import sqlpp23.sqlite3;
import cg.db.native;
import cg.db.schema;
import cg.db.typeset;
export import cg.db.store.statements;

namespace cg::db::store_detail
{
    /**
     * @internal
     * GraphStore 携带 sqlpp23 的状态，藏在 unique_ptr 后面：连接、配置与
     * 预编译语句表的类型只出现在这个实现结构里，不出现在门面与各层类的
     * 数据成员描述中。实现结构随细节命名空间导出（链上各层的成员函数要
     * 用它的完整类型），sqlpp23 的类型只在它内部出现。
     */
    export struct Impl
    {
        explicit Impl(std::shared_ptr<sqlpp::sqlite3::connection_config> c)
            : cfg_{std::move(c)}, db_{cfg_}
        {
            install_sql_diag_();
        }

        std::shared_ptr<sqlpp::sqlite3::connection_config> cfg_;
        sqlpp::sqlite3::connection                         db_;
        std::optional<Statements>                          st_;

        /**
         * @internal 语句级失败诊断（默认关闭，置环境变量 CCG_SQL_DIAG 开启）。
         *
         * 开启时经 sqlite3_trace_v2(SQLITE_TRACE_STMT) 把本连接逐条语句的
         * 展开文本（绑定参数已内联成字面量）连同序号/墙钟记入定长环缓冲；
         * 任何一条语句抛错时（run 包装层捕获）把 sqlite 主/扩展错误码、
         * errmsg 与环缓冲倾倒到 stderr。供并发写库类故障定位"哪条语句、
         * 哪张表、什么顺序"——外键失败时失败语句即缓冲末条（或紧邻末条，
         * SQLITE_TRACE_STMT 在语句开跑的首次 step 前即回调）。单连接单
         * 线程使用，缓冲不加锁。
         */
        static constexpr std::size_t diag_ring_cap = 64;
        static constexpr std::size_t diag_sql_max = 4000;
        bool                         diag_on_ = false;
        std::uint64_t                diag_seq_ = 0;
        std::deque<std::string>      diag_ring_;

        // coord_events 的原生惰性语句：这张旁路审计表可能缺席于同版本
        // 已存库首次打开的极端 busy 窗口（bootstrap 的幂等补建拿不到
        // 写锁），把它的语句放进 make_statements 会让整个连接打不开——
        // 审计是尽力而为通道，绝不反噬协调主流程，故走原生 sqlite3 C
        // API、首次使用时才 prepare（表缺失时当场补建一次再试）。
        /** @brief 旁路语句的删除器；销毁语句的调用只在这一处出现。 */
        struct StmtDeleter
        {
            auto operator()(sqlite3_stmt* stmt) const noexcept -> void
            {
                sqlite3_finalize(stmt);
            }
        };
        using NativeStmt =
            cg::util::handle::OwnedPtr<sqlite3_stmt, StmtDeleter>;
        NativeStmt coord_ins_;
        NativeStmt coord_sel_;
        NativeStmt coord_counts_;
        NativeStmt coord_age_;
        NativeStmt coord_trim_;
        NativeStmt coord_cnt_;
        NativeStmt coord_dangling_;

        // 头缓存旁路表的原生惰性语句（coord_stmt_ 同款容错哲学：表缺席
        // 先补建，仍失败返回空——缓存读写绝不反噬主流程）。
        NativeStmt hc_ins_;
        NativeStmt hc_del_file_;
        NativeStmt hc_sel_;
        NativeStmt fid_ins_;
        NativeStmt fid_sel_;
        /** @internal 按编号列表批量取字符串的旁路查询（adopt_strings）。 */
        NativeStmt str_ids_sel_;

        /** @internal 在连接上预编译一条旁路语句并交给拥有型指针；预编译
         *            失败返回空，库可能留下的半成品语句随拥有者回收。 */
        [[nodiscard]]
        auto prepare_side_stmt_(const char* sql) -> NativeStmt
        {
            // 出参直接落进拥有者：预编译失败时库可能留下半成品语句，由
            // 拥有者的析构销毁。
            NativeStmt prepared;
            const int  rc = sqlite3_prepare_v2(
                db_.native_handle(),
                sql,
                -1,
                &prepared,
                nullptr);
            if (rc != SQLITE_OK)
            {
                return {};
            }
            return prepared;
        }

        /** @internal 首次使用时 prepare 并确保旁路表在位；失败返回空。 */
        auto side_stmt_(NativeStmt& slot, const char* sql) -> sqlite3_stmt*
        {
            if (!slot)
            {
                try
                {
                    for (const std::string_view ddl : head_cache_side_ddl)
                    {
                        run(ddl);
                    }
                }
                catch (const std::exception&)
                {
                }
                slot = prepare_side_stmt_(sql);
                if (!slot)
                {
                    return nullptr;
                }
            }
            sqlite3_reset(slot.get());
            sqlite3_clear_bindings(slot.get());
            return slot.get();
        }

        /** @internal 首次使用时 prepare；表缺失先补建，仍失败返回空。 */
        auto coord_stmt_(NativeStmt& slot, const char* sql) -> sqlite3_stmt*
        {
            if (!slot)
            {
                try
                {
                    for (const std::string_view ddl : coord_events_ddl)
                    {
                        run(ddl);
                    }
                }
                catch (const std::exception&)
                {
                }
                slot = prepare_side_stmt_(sql);
                if (!slot)
                {
                    // 旁路失败留痕（一行 stderr，绝不抛）：调试与运维唯一
                    // 的现场线索——表缺席之外的原因（连接状态等）在此现形。
                    std::println(
                        std::cerr,
                        "ccg: note: coord audit statement unavailable - {}",
                        sqlite3_errmsg(db_.native_handle()));
                    return nullptr;
                }
            }
            sqlite3_reset(slot.get());
            sqlite3_clear_bindings(slot.get());
            return slot.get();
        }

        void install_sql_diag_()
        {
            if (!cg::util::cstd::get_env("CCG_SQL_DIAG").has_value())
            {
                return;
            }
            diag_on_ = true;
            sqlite3_trace_v2(
                db_.native_handle(),
                SQLITE_TRACE_STMT,
                &Impl::diag_trace_cb_,
                this);
        }

        static int diag_trace_cb_(unsigned, void* ctx, void*, void* x)
        {
            auto*       self = static_cast<Impl*>(ctx);
            const char* sql = static_cast<const char*>(x);
            if (sql == nullptr)
            {
                return 0;
            }
            const std::int64_t ms = cg::util::cstd::epoch_ms();
            std::string        line =
                std::format("[{:>6} {:>16}] ", ++self->diag_seq_, ms);
            line.append(sql, std::strlen(sql));
            if (line.size() > diag_sql_max)
            {
                line.resize(diag_sql_max);
                line.append(" ...<truncated>");
            }
            self->diag_ring_.push_back(std::move(line));
            if (self->diag_ring_.size() > diag_ring_cap)
            {
                self->diag_ring_.pop_front();
            }
            return 0;
        }

        /** @internal 倾倒诊断（语句失败时自动触发）；绝不抛出。 */
        void diag_dump_(std::string_view banner)
        {
            if (!diag_on_)
            {
                return;
            }
            try
            {
                const int ext = sqlite3_extended_errcode(db_.native_handle());
                std::println(std::cerr, "ccg-sql-diag: {}", banner);
                if (!banner.empty() && ext != 0)
                {
                    std::println(
                        std::cerr,
                        "ccg-sql-diag: sqlite primary={} extended={} msg={}",
                        ext & 0xff,
                        ext,
                        sqlite3_errmsg(db_.native_handle()));
                }
                std::println(
                    std::cerr,
                    "ccg-sql-diag: recent statements on this "
                    "connection (oldest first, seq + epoch-ms):");
                for (const std::string& line : diag_ring_)
                {
                    std::println(std::cerr, "ccg-sql-diag:   {}", line);
                }
                std::fflush(stderr);
            }
            catch (...)
            {
            }
        }

        /**
         * @internal 本连接所有语句的统一执行口：失败时带上下文倾倒再重抛。
         *
         * 转发引用保持 sqlpp connection::operator() 的 const/右值重载语义，
         * 预编译语句与动态语句（含 BEGIN/COMMIT 字面 SQL）一概覆盖。失败
         * 语句若为预编译语句（暴露 native_handle），先经 sqlite3_expanded_sql
         * 把绑定参数内联成字面量打出来——trace_v2 回调只给未展开文本，
         * 参数值是定位外键缺哪行父表的钥匙。
         */
        template <typename S>
        auto run(S&& s) -> decltype(db_(std::forward<S>(s)))
        {
            try
            {
                return db_(std::forward<S>(s));
            }
            catch (const std::exception& e)
            {
                if constexpr (requires { s.native_handle(); })
                {
                    if (diag_on_)
                    {
                        // 展开文本由库分配，交给拥有型对象持有，用完随作用
                        // 域交还。
                        const NativeText expanded{
                            sqlite3_expanded_sql(s.native_handle())};
                        if (expanded.valid())
                        {
                            std::println(
                                std::cerr,
                                "ccg-sql-diag: failed statement (expanded): {}",
                                expanded.view());
                        }
                    }
                }
                diag_dump_(std::format("statement failed: {}", e.what()));
                throw;
            }
        }
    };

    /**
     * @internal
     * 文本参数绑定 std::string（parameter_value_t`<text>`）；string_view 只
     * 显式转换。
     */
    export inline auto to_string_param(std::string_view s) -> std::string
    {
        return std::string{s};
    }
    export inline auto to_opt_string_param(std::optional<std::string_view> s)
        -> std::optional<std::string>
    {
        if (!s.has_value())
        {
            return std::nullopt;
        }
        return std::string{*s};
    }

    /**
     * @brief 把类型集字节块交给语句参数。
     *
     * @internal 连接器按"数据地址加长度"绑定字节块，地址是空指针时
     *           绑成空值，撞上类型集列的非空约束（空类型集必须是长度
     *           为 0 的字节块）。参数里的向量经拷贝赋值得到空集时没
     *           有任何存储，数据地址就是空指针，所以空集要补一块存储。
     */
    export inline void set_blob_param(
        TypeSetBytes&       param,
        const TypeSetBytes& bytes)
    {
        param = bytes;
        if (param.empty())
        {
            param.reserve(1);
        }
    }
} // namespace cg::db::store_detail
