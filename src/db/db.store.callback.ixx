/**
 * @module cg.db.store.callback
 *
 * @brief 图存储门面分层继承链的回调事实层 GraphStoreCallback：回调形参证据
 *        表的写入、按条目与按文件清除、整表读取；回调交付事实表的整表替换、
 *        整表读取与按边的自然键溯源。
 *
 * @internal
 * 图存储门面 cg.db.store 家族的单元。继承 cg.db.store.payload；两张表的 SQL
 * 统一经 cg.db.native 的 NativeStatement 封装执行，不直接包含底层 C 头。
 */
export module cg.db.store.callback;

import std;
import cg.db.schema;
import cg.db.native;
export import cg.db.store.payload;

namespace cg::db::store_detail
{
    /**
     * @brief 图存储门面的回调事实层：回调形参证据（被调方的签名事实，按贡献条目
     *        归属）与回调交付事实（调用方的事实，随派发提交整表重写）。
     *
     * @internal
     * 分层继承链的一层：链头 GraphStoreBase 在 cg.db.store.base，门面
     * GraphStore 在 cg.db.store。本层继承 GraphStorePayload，只放成员函数，调用
     * 只能从上层到下层。
     */
    export class GraphStoreCallback : public GraphStorePayload
    {
    public:
        using GraphStorePayload::GraphStorePayload;

        /**
         * @name 回调形参证据表读写。
         *
         * @internal 按贡献条目归属：每个条目先删旧行再插本批行（同一头文件的
         *           多个读者的证据各记在各自主文件对应的条目下）；符号死亡经
         *           owner_id 外键级联；证据所在文件改写时由 purge_file 按
         *           file_id 清掉。空行集等价于删除该条目的全部证据。
         */
        ///@{
        /**
         * @brief 整体替换单个贡献条目的回调形参证据。
         *
         * @param file   条目主文件编号。
         * @param digest 条目命令摘要。
         * @param rows   本条目本批解析出的证据行（空集即清除该条目旧行）。
         */
        void replace_callback_param_evidence_of_entry(
            FileId                                      file,
            std::string_view                            digest,
            std::span<const CallbackParamEvidenceWrite> rows);

        /** @brief 删除指定贡献条目的回调形参证据。 */
        void erase_callback_param_evidence_of_entry(
            FileId           file,
            std::string_view digest);

        /** @brief 删除指定主文件全部贡献条目的回调形参证据。 */
        void erase_callback_param_evidence_of_file(FileId file);

        /** @brief 整表读取回调形参证据（连条目主文件与命令摘要，确定序）。 */
        [[nodiscard]]
        auto all_callback_param_evidence()
            -> std::vector<CallbackParamEvidenceRow>;
        ///@}

        /**
         * @name 回调交付事实表读写。
         *
         * @internal 事实随派发提交整类重算，与 callback_reg 边同一趟里先清后
         *           写；站点文件按文件重写时，随该文件上的回调边一起在
         *           purge_file 里清掉。起点、目标、接收方外键到符号并级联，
         *           站点文件外键到文件并级联，与边表同生同灭。
         */
        ///@{
        /** @brief 整表替换回调交付事实（先清空再写入全部行；空集等价于清空）。
         */
        void replace_callback_handoff_sites(
            std::span<const CallbackHandoffWrite> rows);

        /** @brief 整表读取回调交付事实（主键序）。 */
        [[nodiscard]]
        auto all_callback_handoff_sites() -> std::vector<CallbackHandoffRow>;

        /**
         * @brief 读取一条回调注册边（按自然键：起点、目标、站点文件、站点行）
         *        对应的被调函数形参证据贡献条目。
         *
         * @internal 事实表按 owner_id = callee_id、param_index、inst_usr 连接
         *           callback_param_evidence，再连 contrib_entries 取条目主文件
         *           与命令摘要；取回后只保留模式对应的来源位包含在同一主体事实行
         *           来源位并集里的证据行：通用证据只由通用事实行带出，实例证据
         *           只由同实例的事实行带出。entry_file_filter 非零时只保留该主
         *           文件的条目，entry_digest_filter 非空时只保留该命令摘要的
         *           条目，两项过滤都在查询层完成，不影响存表内容。
         *
         * @param src                 回调交付者符号编号。
         * @param dst                 回调目标符号编号。
         * @param site_file           调用点文件编号。
         * @param site_line           调用点行号。
         * @param entry_file_filter   条目主文件过滤（0 表示不过滤）。
         * @param entry_digest_filter 条目命令摘要过滤（空表示不过滤）。
         */
        [[nodiscard]]
        auto callback_handoff_evidence(
            SymId            src,
            SymId            dst,
            FileId           site_file,
            int              site_line,
            FileId           entry_file_filter = 0,
            std::string_view entry_digest_filter = {})
            -> std::vector<CallbackParamEvidenceRow>;
        ///@}

    private:
        void erase_callback_param_evidence_by_entry_id_(std::int64_t entry_id);

        /**
         * @internal 从已绑定参数的查询语句读出回调形参证据行。
         *
         * @param sel 已就绪的查询语句，投影须依次为 entry_id、条目主文件、
         *            条目命令摘要、owner_id、inst_usr、param_index、mode、
         *            file_id、line、col、related_key、related_param、
         *            related_inst_usr。
         */
        [[nodiscard]]
        auto read_callback_param_evidence_rows_(cg::db::NativeStatement& sel)
            -> std::vector<CallbackParamEvidenceRow>;

        /** @internal 事实主体的来源位并集表：键为（接收方函数，形参位，实例
         *            编号）。 */
        using HandoffSubjectBits =
            std::map<std::tuple<SymId, int, std::string>, std::uint32_t>;

        /**
         * @internal 一条回调注册边自然键下各事实主体的来源位并集（同一主体在
         *            多个调用点列号下的事实行按位或）。
         */
        [[nodiscard]]
        auto callback_handoff_subject_bits_(
            SymId  src,
            SymId  dst,
            FileId site_file,
            int    site_line) -> HandoffSubjectBits;
    };

    void GraphStoreCallback::erase_callback_param_evidence_by_entry_id_(
        std::int64_t entry_id)
    {
        exec_native_int64_(
            "DELETE FROM callback_param_evidence WHERE entry_id = ?",
            entry_id);
    }

    void GraphStoreCallback::replace_callback_param_evidence_of_entry(
        FileId                                      file,
        std::string_view                            digest,
        std::span<const CallbackParamEvidenceWrite> rows)
    {
        if (rows.empty())
        {
            erase_callback_param_evidence_of_entry(file, digest);
            return;
        }
        const std::int64_t entry = intern_contrib_entry_(file, digest);
        erase_callback_param_evidence_by_entry_id_(entry);
        cg::db::NativeStatement ins = prepare_native_(
            "INSERT OR IGNORE INTO callback_param_evidence"
            "(entry_id, owner_id, inst_usr, param_index, mode, file_id, line, "
            "col, related_key, related_param, related_inst_usr) "
            "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
        for (const CallbackParamEvidenceWrite& w : rows)
        {
            static_cast<void>(ins.bind_int64(1, entry));
            static_cast<void>(ins.bind_int64(2, w.owner_id));
            static_cast<void>(ins.bind_text(3, w.inst_usr));
            static_cast<void>(ins.bind_int64(4, w.param_index));
            static_cast<void>(ins.bind_int64(5, w.mode));
            static_cast<void>(ins.bind_int64(6, w.file_id));
            static_cast<void>(ins.bind_int64(7, w.line));
            static_cast<void>(ins.bind_int64(8, w.col));
            static_cast<void>(ins.bind_text(9, w.related_key));
            static_cast<void>(ins.bind_int64(10, w.related_param));
            static_cast<void>(ins.bind_text(11, w.related_inst_usr));
            static_cast<void>(ins.step());
            static_cast<void>(ins.reset());
            ins.clear_bindings();
        }
    }

    void GraphStoreCallback::erase_callback_param_evidence_of_entry(
        FileId           file,
        std::string_view digest)
    {
        const auto entry = contrib_entry_of_(file, digest);
        if (!entry.has_value())
        {
            return;
        }
        erase_callback_param_evidence_by_entry_id_(*entry);
    }

    void GraphStoreCallback::erase_callback_param_evidence_of_file(FileId file)
    {
        exec_native_int64_(
            "DELETE FROM callback_param_evidence WHERE entry_id IN "
            "(SELECT entry_id FROM contrib_entries WHERE file_id = ?)",
            file);
    }

    auto GraphStoreCallback::read_callback_param_evidence_rows_(
        cg::db::NativeStatement& sel) -> std::vector<CallbackParamEvidenceRow>
    {
        std::vector<CallbackParamEvidenceRow> out;
        while (sel.step().has_row())
        {
            out.push_back(
                {.entry_id = sel.column_int64(0),
                 .entry_file_id = sel.column_int64(1),
                 .entry_digest = std::string{sel.column_text(2)},
                 .owner_id = sel.column_int64(3),
                 .inst_usr = std::string{sel.column_text(4)},
                 .param_index = static_cast<int>(sel.column_int64(5)),
                 .mode = static_cast<int>(sel.column_int64(6)),
                 .file_id = sel.column_int64(7),
                 .line = static_cast<int>(sel.column_int64(8)),
                 .col = static_cast<int>(sel.column_int64(9)),
                 .related_key = std::string{sel.column_text(10)},
                 .related_param = static_cast<int>(sel.column_int64(11)),
                 .related_inst_usr = std::string{sel.column_text(12)}});
        }
        return out;
    }

    auto GraphStoreCallback::all_callback_param_evidence()
        -> std::vector<CallbackParamEvidenceRow>
    {
        cg::db::NativeStatement sel = prepare_native_(
            "SELECT e.entry_id, c.file_id, c.cmd_digest, e.owner_id, "
            "e.inst_usr, e.param_index, e.mode, e.file_id, e.line, e.col, "
            "e.related_key, e.related_param, e.related_inst_usr "
            "FROM callback_param_evidence e "
            "JOIN contrib_entries c ON e.entry_id = c.entry_id "
            "ORDER BY e.owner_id, e.inst_usr, e.param_index, e.mode, "
            "e.file_id, e.line, e.col, e.related_key, e.related_param, "
            "e.related_inst_usr, e.entry_id");
        return read_callback_param_evidence_rows_(sel);
    }

    void GraphStoreCallback::replace_callback_handoff_sites(
        std::span<const CallbackHandoffWrite> rows)
    {
        static_cast<void>(
            prepare_native_("DELETE FROM callback_handoff_sites").step());
        if (rows.empty())
        {
            return;
        }
        cg::db::NativeStatement ins = prepare_native_(
            "INSERT OR IGNORE INTO callback_handoff_sites"
            "(src_id, dst_id, site_file_id, site_line, site_col, callee_id, "
            "param_index, inst_usr, source_bits) "
            "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?)");
        for (const CallbackHandoffWrite& w : rows)
        {
            static_cast<void>(ins.bind_int64(1, w.src_id));
            static_cast<void>(ins.bind_int64(2, w.dst_id));
            static_cast<void>(ins.bind_int64(3, w.site_file_id));
            static_cast<void>(ins.bind_int64(4, w.site_line));
            static_cast<void>(ins.bind_int64(5, w.site_col));
            static_cast<void>(ins.bind_int64(6, w.callee_id));
            static_cast<void>(ins.bind_int64(7, w.param_index));
            static_cast<void>(ins.bind_text(8, w.inst_usr));
            static_cast<void>(ins.bind_int64(9, w.source_bits));
            static_cast<void>(ins.step());
            static_cast<void>(ins.reset());
            ins.clear_bindings();
        }
    }

    auto GraphStoreCallback::all_callback_handoff_sites()
        -> std::vector<CallbackHandoffRow>
    {
        std::vector<CallbackHandoffRow> out;
        cg::db::NativeStatement         sel = prepare_native_(
            "SELECT src_id, dst_id, site_file_id, site_line, site_col, "
            "callee_id, param_index, inst_usr, source_bits "
            "FROM callback_handoff_sites "
            "ORDER BY src_id, dst_id, site_file_id, site_line, site_col, "
            "callee_id, param_index, inst_usr");
        while (sel.step().has_row())
        {
            out.push_back(
                {.src_id = sel.column_int64(0),
                 .dst_id = sel.column_int64(1),
                 .site_file_id = sel.column_int64(2),
                 .site_line = static_cast<int>(sel.column_int64(3)),
                 .site_col = static_cast<int>(sel.column_int64(4)),
                 .callee_id = sel.column_int64(5),
                 .param_index = static_cast<int>(sel.column_int64(6)),
                 .inst_usr = std::string{sel.column_text(7)},
                 .source_bits =
                     static_cast<std::uint32_t>(sel.column_int64(8))});
        }
        return out;
    }

    auto GraphStoreCallback::callback_handoff_subject_bits_(
        SymId  src,
        SymId  dst,
        FileId site_file,
        int    site_line) -> HandoffSubjectBits
    {
        HandoffSubjectBits      out;
        cg::db::NativeStatement sel = prepare_native_(
            "SELECT callee_id, param_index, inst_usr, source_bits "
            "FROM callback_handoff_sites "
            "WHERE src_id = ? AND dst_id = ? AND site_file_id = ? "
            "AND site_line = ?");
        static_cast<void>(sel.bind_int64(1, src));
        static_cast<void>(sel.bind_int64(2, dst));
        static_cast<void>(sel.bind_int64(3, site_file));
        static_cast<void>(sel.bind_int64(4, site_line));
        while (sel.step().has_row())
        {
            out[{
                sel.column_int64(0),
                static_cast<int>(sel.column_int64(1)),
                std::string{sel.column_text(2)}}] |=
                static_cast<std::uint32_t>(sel.column_int64(3));
        }
        return out;
    }

    auto GraphStoreCallback::callback_handoff_evidence(
        const SymId      src,
        const SymId      dst,
        const FileId     site_file,
        const int        site_line,
        const FileId     entry_file_filter,
        std::string_view entry_digest_filter)
        -> std::vector<CallbackParamEvidenceRow>
    {
        const HandoffSubjectBits subject_bits =
            callback_handoff_subject_bits_(src, dst, site_file, site_line);
        if (subject_bits.empty())
        {
            return {};
        }
        std::string sql =
            "SELECT DISTINCT e.entry_id, c.file_id, c.cmd_digest, "
            "e.owner_id, e.inst_usr, e.param_index, e.mode, e.file_id, "
            "e.line, e.col, e.related_key, e.related_param, "
            "e.related_inst_usr "
            "FROM callback_handoff_sites h "
            "JOIN callback_param_evidence e ON e.owner_id = h.callee_id "
            "AND e.param_index = h.param_index AND e.inst_usr = h.inst_usr "
            "JOIN contrib_entries c ON e.entry_id = c.entry_id "
            "WHERE h.src_id = ? AND h.dst_id = ? AND h.site_file_id = ? "
            "AND h.site_line = ?";
        if (entry_file_filter != 0)
        {
            sql += " AND c.file_id = ?";
        }
        if (!entry_digest_filter.empty())
        {
            sql += " AND c.cmd_digest = ?";
        }
        sql += " ORDER BY e.owner_id, e.inst_usr, e.param_index, e.mode, "
               "e.file_id, e.line, e.col, e.related_key, e.related_param, "
               "e.related_inst_usr, e.entry_id";
        cg::db::NativeStatement sel = prepare_native_(sql.c_str());
        static_cast<void>(sel.bind_int64(1, src));
        static_cast<void>(sel.bind_int64(2, dst));
        static_cast<void>(sel.bind_int64(3, site_file));
        static_cast<void>(sel.bind_int64(4, site_line));
        int bind_index = 5;
        if (entry_file_filter != 0)
        {
            static_cast<void>(sel.bind_int64(bind_index++, entry_file_filter));
        }
        if (!entry_digest_filter.empty())
        {
            static_cast<void>(sel.bind_text(bind_index, entry_digest_filter));
        }
        std::vector<CallbackParamEvidenceRow> rows =
            read_callback_param_evidence_rows_(sel);
        std::erase_if(
            rows,
            [&](const CallbackParamEvidenceRow& row)
            {
                const std::uint32_t bits = subject_bits.at(
                    {row.owner_id, row.param_index, row.inst_usr});
                return (bits & callback_source_bit_of_mode(row.mode)) == 0;
            });
        return rows;
    }

} // namespace cg::db::store_detail
