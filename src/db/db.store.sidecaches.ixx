module;
#include <sqlite3.h>

/**
 * @module cg.db.store.sidecaches
 *
 * @brief 图存储门面分层继承链的旁路缓存层 GraphStoreSideCaches：头缓存与指令摘
 *        要两张旁路表的原生语句读写。
 *
 * @internal
 * 图存储门面 cg.db.store 家族的单元。继承 cg.db.store.contrib。成员函数体与拆分
 * 前一字不改，只是类外定义的限定名从门面改成这一层。
 *
 * @internal
 * 全局模块片段包含 <sqlite3.h>：四个函数直接调 sqlite 接口、用 SQLITE_* 宏。
 */
export module cg.db.store.sidecaches;

import std;
import cg.db.schema;
export import cg.db.store.contrib;

namespace cg::db::store_detail
{
    /**
     * @brief 图存储门面的旁路缓存层：头缓存与指令摘要两张旁路表的原生语句读写。
     *
     * @internal
     * 分层继承链的一层：链头 GraphStoreBase 在 cg.db.store.base，门面
     * GraphStore 在 cg.db.store。本层继承 GraphStoreContrib，只放成员函数，调用
     * 只能从上层到下层；函数体与拆分前一字不改，只是类外定义的限定名从门面改成
     * 这一层的类名。
     */
    export class GraphStoreSideCaches : public GraphStoreContrib
    {
    public:
        using GraphStoreContrib::GraphStoreContrib;

        /**
         * @name 头缓存旁路表读写（head_cache/file_instr_digest）。
         *
         * @internal 原生惰性语句（coord_events 同款形态：表可能缺席于
         * busy 窗口，绝不反噬主流程——失败即空集/静默 false，调用方一律
         * 把失败当缓存 miss 处理）。payload 对本层不透明，编解码归
         * cg.graph.headcache。
         */
        ///@{
        /** @brief 载入指定行版本戳的全部缓存行（他版本行被忽略）。 */
        [[nodiscard]]
        auto head_cache_load(std::int64_t row_ver)
            -> std::vector<cg::db::HeadCacheRow>;

        /**
         * @brief 在调用方事务内存放缓存行：先删 invalidate 文件的全部
         * 变体行，再 INSERT OR REPLACE 新行。
         *
         * @return 落盘行数；失败静默返回 0（缓存可丢弃再生）。
         */
        auto head_cache_store(
            const std::vector<cg::db::HeadCacheRow>& entries,
            const std::vector<cg::db::FileId>&       invalidate) -> std::size_t;

        /** @brief 载入全部指令摘要行（键 file_id）。 */
        [[nodiscard]]
        auto file_instr_digest_all()
            -> std::unordered_map<cg::db::FileId, cg::db::FileInstrDigestRow>;

        /** @brief 在调用方事务内存放指令摘要行（INSERT OR REPLACE）。 */
        void file_instr_digest_store(
            const std::vector<cg::db::FileInstrDigestRow>& rows);
        ///@}
    };

    auto GraphStoreSideCaches::head_cache_load(std::int64_t row_ver)
        -> std::vector<cg::db::HeadCacheRow>
    {
        std::vector<HeadCacheRow> out;
        try
        {
            sqlite3_stmt* sel = impl_->side_stmt_(
                impl_->hc_sel_,
                "select file_id,main_id,variant_digest,closure_digest,"
                "payload,ver from head_cache where ver = ?");
            if (sel == nullptr)
            {
                return out;
            }
            sqlite3_bind_int64(sel, 1, row_ver);
            int rc = SQLITE_ROW;
            while ((rc = sqlite3_step(sel)) == SQLITE_ROW)
            {
                const auto* payload = static_cast<const unsigned char*>(
                    sqlite3_column_blob(sel, 4));
                const int    payload_len = sqlite3_column_bytes(sel, 4);
                HeadCacheRow row;
                row.file_id = sqlite3_column_int64(sel, 0);
                row.main_id = sqlite3_column_int64(sel, 1);
                row.variant_digest.assign(
                    reinterpret_cast<const char*>(sqlite3_column_text(sel, 2)),
                    static_cast<std::size_t>(sqlite3_column_bytes(sel, 2)));
                row.closure_digest.assign(
                    reinterpret_cast<const char*>(sqlite3_column_text(sel, 3)),
                    static_cast<std::size_t>(sqlite3_column_bytes(sel, 3)));
                if (payload != nullptr && payload_len > 0)
                {
                    row.payload.assign(
                        reinterpret_cast<const char*>(payload),
                        static_cast<std::size_t>(payload_len));
                }
                row.ver = sqlite3_column_int64(sel, 5);
                out.push_back(std::move(row));
            }
        }
        catch (const std::exception&)
        {
        }
        return out;
    }

    auto GraphStoreSideCaches::head_cache_store(
        const std::vector<cg::db::HeadCacheRow>& entries,
        const std::vector<cg::db::FileId>&       invalidate) -> std::size_t
    {
        std::size_t stored = 0;
        try
        {
            sqlite3_stmt* del = impl_->side_stmt_(
                impl_->hc_del_file_,
                "delete from head_cache where file_id = ?");
            if (del != nullptr)
            {
                for (const FileId fid : invalidate)
                {
                    sqlite3_bind_int64(del, 1, fid);
                    sqlite3_step(del);
                    sqlite3_reset(del);
                    sqlite3_clear_bindings(del);
                }
            }
            sqlite3_stmt* ins = impl_->side_stmt_(
                impl_->hc_ins_,
                "insert or replace into head_cache"
                "(file_id,main_id,variant_digest,closure_digest,payload,ver) "
                "values(?,?,?,?,?,?)");
            if (ins == nullptr)
            {
                return stored;
            }
            for (const HeadCacheRow& row : entries)
            {
                sqlite3_bind_int64(ins, 1, row.file_id);
                sqlite3_bind_int64(ins, 2, row.main_id);
                sqlite3_bind_text(
                    ins,
                    3,
                    row.variant_digest.c_str(),
                    static_cast<int>(row.variant_digest.size()),
                    SQLITE_TRANSIENT);
                sqlite3_bind_text(
                    ins,
                    4,
                    row.closure_digest.c_str(),
                    static_cast<int>(row.closure_digest.size()),
                    SQLITE_TRANSIENT);
                sqlite3_bind_blob(
                    ins,
                    5,
                    row.payload.data(),
                    static_cast<int>(row.payload.size()),
                    SQLITE_TRANSIENT);
                sqlite3_bind_int64(ins, 6, row.ver);
                if (sqlite3_step(ins) == SQLITE_DONE)
                {
                    ++stored;
                }
                sqlite3_reset(ins);
                sqlite3_clear_bindings(ins);
            }
        }
        catch (const std::exception&)
        {
        }
        return stored;
    }

    auto GraphStoreSideCaches::file_instr_digest_all()
        -> std::unordered_map<cg::db::FileId, cg::db::FileInstrDigestRow>
    {
        std::unordered_map<FileId, FileInstrDigestRow> out;
        try
        {
            sqlite3_stmt* sel = impl_->side_stmt_(
                impl_->fid_sel_,
                "select file_id,d_narrow,d_all,d_include,n_narrow,n_all,"
                "n_include,ver from file_instr_digest where ver = ?");
            if (sel == nullptr)
            {
                return out;
            }
            sqlite3_bind_int64(sel, 1, head_cache_side_ver);
            int rc = SQLITE_ROW;
            while ((rc = sqlite3_step(sel)) == SQLITE_ROW)
            {
                FileInstrDigestRow row;
                row.file_id = sqlite3_column_int64(sel, 0);
                row.d_narrow.assign(
                    reinterpret_cast<const char*>(sqlite3_column_text(sel, 1)),
                    static_cast<std::size_t>(sqlite3_column_bytes(sel, 1)));
                row.d_all.assign(
                    reinterpret_cast<const char*>(sqlite3_column_text(sel, 2)),
                    static_cast<std::size_t>(sqlite3_column_bytes(sel, 2)));
                row.d_include.assign(
                    reinterpret_cast<const char*>(sqlite3_column_text(sel, 3)),
                    static_cast<std::size_t>(sqlite3_column_bytes(sel, 3)));
                row.n_narrow = sqlite3_column_int64(sel, 4);
                row.n_all = sqlite3_column_int64(sel, 5);
                row.n_include = sqlite3_column_int64(sel, 6);
                row.ver = sqlite3_column_int64(sel, 7);
                out.emplace(row.file_id, std::move(row));
            }
        }
        catch (const std::exception&)
        {
        }
        return out;
    }

    void GraphStoreSideCaches::file_instr_digest_store(
        const std::vector<cg::db::FileInstrDigestRow>& rows)
    {
        try
        {
            sqlite3_stmt* ins = impl_->side_stmt_(
                impl_->fid_ins_,
                "insert or replace into file_instr_digest"
                "(file_id,d_narrow,d_all,d_include,n_narrow,n_all,n_include,"
                "ver) values(?,?,?,?,?,?,?,?)");
            if (ins == nullptr)
            {
                return;
            }
            for (const FileInstrDigestRow& row : rows)
            {
                sqlite3_bind_int64(ins, 1, row.file_id);
                sqlite3_bind_text(
                    ins,
                    2,
                    row.d_narrow.c_str(),
                    static_cast<int>(row.d_narrow.size()),
                    SQLITE_TRANSIENT);
                sqlite3_bind_text(
                    ins,
                    3,
                    row.d_all.c_str(),
                    static_cast<int>(row.d_all.size()),
                    SQLITE_TRANSIENT);
                sqlite3_bind_text(
                    ins,
                    4,
                    row.d_include.c_str(),
                    static_cast<int>(row.d_include.size()),
                    SQLITE_TRANSIENT);
                sqlite3_bind_int64(ins, 5, row.n_narrow);
                sqlite3_bind_int64(ins, 6, row.n_all);
                sqlite3_bind_int64(ins, 7, row.n_include);
                sqlite3_bind_int64(ins, 8, head_cache_side_ver);
                sqlite3_step(ins);
                sqlite3_reset(ins);
                sqlite3_clear_bindings(ins);
            }
        }
        catch (const std::exception&)
        {
        }
    }

} // namespace cg::db::store_detail
