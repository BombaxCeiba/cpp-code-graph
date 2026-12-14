/**
 * @module cg.db.store.unresolved
 *
 * @brief 图存储门面分层继承链的未解析调用表层 GraphStoreUnresolved：
 *        unresolved_calls 旁路表的写入、按文件与按站点清理、查询与计数，
 *        以及模板虚调用证据归零、缩减与新增时对合并虚调用点行的同步。
 *
 * @internal
 * 图存储门面 cg.db.store 家族的单元。继承 cg.db.store.typehints，为上层
 * GraphStorePayload 提供原生单整数执行助手与未解析调用表读写。全部 SQL 经
 * cg.db.native 的 NativeStatement 封装执行，不直接包含底层 C 头文件。
 */
export module cg.db.store.unresolved;

import std;
import cg.util;
import cg.db.schema;
import cg.db.native;
export import cg.db.schema.side;
export import cg.db.store.typehints;

namespace cg::db::store_detail
{
    /**
     * @brief 图存储门面的未解析调用表层：管理 unresolved_calls 旁路表。
     */
    export class GraphStoreUnresolved : public GraphStoreTypeHints
    {
    public:
        using GraphStoreTypeHints::GraphStoreTypeHints;

        /** @brief 幂等写入一条未解析调用点记录。 */
        void upsert_unresolved_call(const UnresolvedCallWrite& w);

        /** @brief 批量幂等写入未解析调用点记录（复用单条预编译语句）。 */
        void upsert_unresolved_calls(std::span<const UnresolvedCallWrite> rows);

        /** @brief 删除指定站点文件上的全部未解析调用点记录。 */
        void erase_unresolved_calls_of_file(FileId site_file);

        /** @brief 按四元组站点定点删除未解析调用点记录（证据由无变有时用）。 */
        void erase_unresolved_calls_at_site(
            SymId  src_id,
            FileId site_file,
            int    site_line,
            int    site_col);

        /** @brief 查询指定调用者符号的全部未解析调用点记录（确定序）。 */
        [[nodiscard]]
        auto unresolved_calls_of(SymId src_id)
            -> std::vector<UnresolvedCallRow>;

        /** @brief 整表读取未解析调用点记录（确定序，供增量等价验证）。 */
        [[nodiscard]]
        auto all_unresolved_calls() -> std::vector<UnresolvedCallRow>;

        /** @brief 统计未解析调用点表的总行数。 */
        [[nodiscard]]
        auto count_unresolved_calls() -> std::int64_t;

        /** @brief 判断主模板在 template_seen_instances 中是否有至少一条已走过
         *        函数体（truncated = 0）的实例记录。 */
        [[nodiscard]]
        auto template_has_walked_instance(SymId src_id) -> bool;

        /** @brief 查询指定贡献条目在 template_seen_instances
         * 里登记的主模板编号。
         */
        [[nodiscard]]
        auto template_seen_srcs_of_entry(FileId file, std::string_view digest)
            -> std::vector<SymId>;

        /** @brief 查询指定文件作为贡献条目在 template_seen_instances 里登记的
         *        全部主模板编号。 */
        [[nodiscard]]
        auto template_seen_srcs_of_file(FileId file) -> std::vector<SymId>;

        /**
         * @brief 按 template_seen_instances 中是否存在已走过函数体的实例，同步
         *        刷新给定主模板集合下模板依赖未解析调用行的原因列。
         *
         * @internal 仅作用于 is_dependent = 1 的行，不动非依赖调用、泛型匿名
         *           函数与宏展开的未解析原因。
         */
        void sync_dependent_unresolved_reasons(std::span<const SymId> src_ids);

        /**
         * @brief
         * 批量查询一组站点在模板证据表里是否存在任意行（含静态与虚调用证据）。
         *
         * @param sites 待查询的模板依赖调用站点列表。
         * @return 当前存在至少一条证据行的站点集合。
         */
        [[nodiscard]]
        auto template_evidence_present_sites(
            std::span<const TemplateCallSite> sites)
            -> std::unordered_set<TemplateCallSite, TemplateCallSiteHash>;

        /** @brief 批量读取一组模板站点在证据表里登记过的未解析原文与原因。 */
        [[nodiscard]]
        auto template_evidence_fallbacks_of_sites(
            std::span<const TemplateCallSite> sites)
            -> std::unordered_map<
                TemplateCallSite,
                TemplateSiteFallback,
                TemplateCallSiteHash>;

        /**
         * @brief 按即将删除的目标符号编号列表反查受级联影响的证据站点与原文。
         *
         * @param dst_ids 即将执行 erase_symbols 删除的目标符号编号列表。
         * @return
         * 受影响站点到其未解析原文与原因的映射（键集即全部受影响站点）。
         */
        [[nodiscard]]
        auto template_evidence_fallbacks_of_dsts(std::span<const SymId> dst_ids)
            -> std::unordered_map<
                TemplateCallSite,
                TemplateSiteFallback,
                TemplateCallSiteHash>;

        /** @brief 查询指定主模板符号在证据表中的全部去重实例调用证据。 */
        [[nodiscard]]
        auto template_evidence_of_src(SymId src_id)
            -> std::vector<TemplateCallEvidenceRow>;

        /** @brief 查询调用指定主模板符号的全部去重实例使用点。 */
        [[nodiscard]]
        auto template_inst_calls_of_callee(SymId callee_id)
            -> std::vector<TemplateInstCallRow>;

        /** @brief 整表读取模板实例三张旁路表（连贡献条目的主文件与命令摘要，
         *        确定序，供增量等价验证）。 */
        [[nodiscard]]
        auto all_template_side_rows() -> std::vector<TemplateSideRow>;

        /**
         * @brief 批量查询一组模板依赖调用站点在全项目存活条目下的虚调用证据：
         *        按目标虚方法唯一键分组，聚合真实静态接收者记录键（升序去重）。
         */
        [[nodiscard]]
        auto template_virtual_receivers_of_sites(
            std::span<const TemplateCallSite> sites)
            -> std::unordered_map<
                TemplateCallSite,
                VirtualTargetReceivers,
                TemplateCallSiteHash>;

        /**
         * @brief 删除指定站点与目标虚方法键对应的虚调用点行（该虚方法失去全部
         *        实例证据支撑时清理投影行，不波及同站点其他虚方法行）。
         */
        void erase_virtual_call_site(
            const TemplateCallSite& site,
            std::string_view        callee_key);

        /**
         * @brief 用存活证据行汇总出的真实静态接收者记录键重写指定虚调用点的静
         *        态与接收者类型集合（绝不以虚方法声明类替代接收者静态类型）。
         */
        void refresh_virtual_call_site_static_types(
            const TemplateCallSite&      site,
            std::string_view             callee_key,
            std::span<const std::string> static_keys);

    protected:
        /** @brief 预编译一条原生 SQL 语句，失败时抛出异常而不静默吞错。 */
        [[nodiscard]]
        auto prepare_native_(const char* sql) -> cg::db::NativeStatement;

        /** @brief 绑定模板调用站点的四元组主键参数（位置 1..4）。 */
        static void bind_site_params_(
            cg::db::NativeStatement& st,
            const TemplateCallSite&  site);

        /**
         * @brief 对一组模板调用站点准备语句、逐站点绑定四元组并执行回调。
         *
         * @param sql     前四个占位符依次为 (src_id, site_file_id, site_line,
         *                site_col) 的原生语句。
         * @param sites   待查询的模板调用站点列表。
         * @param on_site 每次绑定后调用的回调，负责步进读取结果。
         */
        template <typename Fn>
        void for_each_site_stmt_(
            const char*                       sql,
            std::span<const TemplateCallSite> sites,
            Fn&&                              on_site)
        {
            if (sites.empty())
            {
                return;
            }
            cg::db::NativeStatement sel = prepare_native_(sql);
            for (const TemplateCallSite& s : sites)
            {
                bind_site_params_(sel, s);
                on_site(sel, s);
                static_cast<void>(sel.reset());
                sel.clear_bindings();
            }
        }

        /** @brief 执行单 64 位整数参数的原生写语句（本层与上层共用）。 */
        void exec_native_int64_(const char* sql, std::int64_t param);

        /** @brief 按贡献条目批量写入模板实例调用使用点（供上层替换证据共用）。
         */
        void insert_template_inst_calls_(
            std::int64_t                           entry_id,
            std::span<const TemplateInstCallWrite> rows);
    };

    auto GraphStoreUnresolved::prepare_native_(const char* sql)
        -> cg::db::NativeStatement
    {
        auto st =
            cg::db::NativeStatement::prepare(impl_->db_.native_handle(), sql);
        if (!st.has_value())
        {
            throw std::runtime_error(
                std::format(
                    "cg.db: prepare native SQL failed: {}",
                    st.error()));
        }
        return std::move(*st);
    }

    void GraphStoreUnresolved::bind_site_params_(
        cg::db::NativeStatement& st,
        const TemplateCallSite&  site)
    {
        static_cast<void>(st.bind_int64(1, site.src_id));
        static_cast<void>(st.bind_int64(2, site.site_file_id));
        static_cast<void>(st.bind_int64(3, site.site_line));
        static_cast<void>(st.bind_int64(4, site.site_col));
    }

    void GraphStoreUnresolved::exec_native_int64_(
        const char*  sql,
        std::int64_t param)
    {
        cg::db::NativeStatement st = prepare_native_(sql);
        static_cast<void>(st.bind_int64(1, param));
        static_cast<void>(st.step());
    }

    void GraphStoreUnresolved::upsert_unresolved_call(
        const UnresolvedCallWrite& w)
    {
        const UnresolvedCallWrite one[1] = {w};
        upsert_unresolved_calls(one);
    }

    void GraphStoreUnresolved::upsert_unresolved_calls(
        std::span<const UnresolvedCallWrite> rows)
    {
        if (rows.empty())
        {
            return;
        }
        cg::db::NativeStatement ins = prepare_native_(
            "INSERT OR IGNORE INTO unresolved_calls"
            "(src_id, site_file_id, site_line, site_col, callee_text, reason, "
            "is_dependent) "
            "VALUES(?, ?, ?, ?, ?, ?, ?)");
        for (const UnresolvedCallWrite& w : rows)
        {
            static_cast<void>(ins.bind_int64(1, w.src_id));
            static_cast<void>(ins.bind_int64(2, w.site_file_id));
            static_cast<void>(ins.bind_int64(3, w.site_line));
            static_cast<void>(ins.bind_int64(4, w.site_col));
            static_cast<void>(ins.bind_text(5, w.callee_text));
            static_cast<void>(ins.bind_text(6, w.reason));
            static_cast<void>(ins.bind_int64(7, w.is_dependent ? 1 : 0));
            static_cast<void>(ins.step());
            static_cast<void>(ins.reset());
            ins.clear_bindings();
        }
    }

    void GraphStoreUnresolved::erase_unresolved_calls_of_file(FileId site_file)
    {
        exec_native_int64_(
            "DELETE FROM unresolved_calls WHERE site_file_id = ?",
            site_file);
    }

    void GraphStoreUnresolved::erase_unresolved_calls_at_site(
        SymId  src_id,
        FileId site_file,
        int    site_line,
        int    site_col)
    {
        cg::db::NativeStatement del = prepare_native_(
            "DELETE FROM unresolved_calls "
            "WHERE src_id = ? AND site_file_id = ? "
            "AND site_line = ? AND site_col = ?");
        bind_site_params_(
            del,
            {.src_id = src_id,
             .site_file_id = site_file,
             .site_line = site_line,
             .site_col = site_col});
        static_cast<void>(del.step());
    }

    auto GraphStoreUnresolved::unresolved_calls_of(SymId src_id)
        -> std::vector<UnresolvedCallRow>
    {
        std::vector<UnresolvedCallRow> out;
        cg::db::NativeStatement        sel = prepare_native_(
            "SELECT site_file_id, site_line, site_col, callee_text, reason, "
            "is_dependent "
            "FROM unresolved_calls WHERE src_id = ? "
            "ORDER BY site_file_id, site_line, site_col, callee_text");
        static_cast<void>(sel.bind_int64(1, src_id));
        while (sel.step().has_row())
        {
            out.push_back(
                UnresolvedCallRow{
                    .src_id = src_id,
                    .site_file_id = sel.column_int64(0),
                    .site_line = static_cast<int>(sel.column_int64(1)),
                    .site_col = static_cast<int>(sel.column_int64(2)),
                    .callee_text = std::string{sel.column_text(3)},
                    .reason = std::string{sel.column_text(4)},
                    .is_dependent = sel.column_int64(5) != 0});
        }
        return out;
    }

    auto GraphStoreUnresolved::all_unresolved_calls()
        -> std::vector<UnresolvedCallRow>
    {
        std::vector<UnresolvedCallRow> out;
        cg::db::NativeStatement        sel = prepare_native_(
            "SELECT src_id, site_file_id, site_line, site_col, "
            "callee_text, reason, is_dependent "
            "FROM unresolved_calls "
            "ORDER BY src_id, site_file_id, site_line, site_col, callee_text");
        while (sel.step().has_row())
        {
            out.push_back(
                UnresolvedCallRow{
                    .src_id = sel.column_int64(0),
                    .site_file_id = sel.column_int64(1),
                    .site_line = static_cast<int>(sel.column_int64(2)),
                    .site_col = static_cast<int>(sel.column_int64(3)),
                    .callee_text = std::string{sel.column_text(4)},
                    .reason = std::string{sel.column_text(5)},
                    .is_dependent = sel.column_int64(6) != 0});
        }
        return out;
    }

    auto GraphStoreUnresolved::count_unresolved_calls() -> std::int64_t
    {
        cg::db::NativeStatement sel =
            prepare_native_("SELECT COUNT(*) FROM unresolved_calls");
        return sel.step().has_row() ? sel.column_int64(0) : 0;
    }

    auto GraphStoreUnresolved::template_has_walked_instance(SymId src_id)
        -> bool
    {
        cg::db::NativeStatement sel = prepare_native_(
            "SELECT 1 FROM template_seen_instances "
            "WHERE src_id = ? AND truncated = 0 LIMIT 1");
        static_cast<void>(sel.bind_int64(1, src_id));
        return sel.step().has_row();
    }

    auto GraphStoreUnresolved::template_seen_srcs_of_entry(
        FileId           file,
        std::string_view digest) -> std::vector<SymId>
    {
        std::vector<SymId>      out;
        cg::db::NativeStatement sel = prepare_native_(
            "SELECT DISTINCT s.src_id FROM template_seen_instances s "
            "JOIN contrib_entries c ON s.entry_id = c.entry_id "
            "WHERE c.file_id = ? AND c.cmd_digest = ? ORDER BY s.src_id");
        static_cast<void>(sel.bind_int64(1, file));
        static_cast<void>(sel.bind_text(2, digest));
        while (sel.step().has_row())
        {
            out.push_back(sel.column_int64(0));
        }
        return out;
    }

    auto GraphStoreUnresolved::template_seen_srcs_of_file(FileId file)
        -> std::vector<SymId>
    {
        std::vector<SymId>      out;
        cg::db::NativeStatement sel = prepare_native_(
            "SELECT DISTINCT s.src_id FROM template_seen_instances s "
            "JOIN contrib_entries c ON s.entry_id = c.entry_id "
            "WHERE c.file_id = ? ORDER BY s.src_id");
        static_cast<void>(sel.bind_int64(1, file));
        while (sel.step().has_row())
        {
            out.push_back(sel.column_int64(0));
        }
        return out;
    }

    void GraphStoreUnresolved::sync_dependent_unresolved_reasons(
        std::span<const SymId> src_ids)
    {
        if (src_ids.empty())
        {
            return;
        }
        cg::db::NativeStatement upd = prepare_native_(
            "UPDATE unresolved_calls "
            "SET reason = CASE WHEN EXISTS ("
            "  SELECT 1 FROM template_seen_instances "
            "  WHERE src_id = unresolved_calls.src_id AND truncated = 0"
            ") THEN 'target_not_indexed' ELSE 'dependent_uninstantiated' END "
            "WHERE src_id = ? AND is_dependent = 1");
        for (const SymId src_id : src_ids)
        {
            static_cast<void>(upd.bind_int64(1, src_id));
            static_cast<void>(upd.step());
            static_cast<void>(upd.reset());
            upd.clear_bindings();
        }
    }

    auto GraphStoreUnresolved::template_evidence_present_sites(
        std::span<const TemplateCallSite> sites)
        -> std::unordered_set<TemplateCallSite, TemplateCallSiteHash>
    {
        std::unordered_set<TemplateCallSite, TemplateCallSiteHash> out;
        for_each_site_stmt_(
            "SELECT 1 FROM template_call_evidence "
            "WHERE src_id = ? AND site_file_id = ? AND site_line = ? "
            "AND site_col = ? LIMIT 1",
            sites,
            [&](cg::db::NativeStatement& sel, const TemplateCallSite& s)
            {
                if (sel.step().has_row())
                {
                    out.insert(s);
                }
            });
        return out;
    }

    auto GraphStoreUnresolved::template_evidence_fallbacks_of_sites(
        std::span<const TemplateCallSite> sites)
        -> std::unordered_map<
            TemplateCallSite,
            TemplateSiteFallback,
            TemplateCallSiteHash>
    {
        std::unordered_map<
            TemplateCallSite,
            TemplateSiteFallback,
            TemplateCallSiteHash>
            out;
        for_each_site_stmt_(
            "SELECT callee_text, unresolved_reason FROM template_call_evidence "
            "WHERE src_id = ? AND site_file_id = ? AND site_line = ? "
            "AND site_col = ? AND callee_text <> '' LIMIT 1",
            sites,
            [&](cg::db::NativeStatement& sel, const TemplateCallSite& s)
            {
                if (sel.step().has_row())
                {
                    out.emplace(
                        s,
                        TemplateSiteFallback{
                            .callee_text = std::string{sel.column_text(0)},
                            .reason = std::string{sel.column_text(1)}});
                }
            });
        return out;
    }

    auto GraphStoreUnresolved::template_evidence_fallbacks_of_dsts(
        std::span<const SymId> dst_ids)
        -> std::unordered_map<
            TemplateCallSite,
            TemplateSiteFallback,
            TemplateCallSiteHash>
    {
        std::unordered_map<
            TemplateCallSite,
            TemplateSiteFallback,
            TemplateCallSiteHash>
            out;
        if (dst_ids.empty())
        {
            return out;
        }
        cg::db::NativeStatement sel = prepare_native_(
            "SELECT src_id, site_file_id, site_line, site_col, "
            "callee_text, unresolved_reason "
            "FROM template_call_evidence WHERE dst_id = ?");
        for (const SymId dst : dst_ids)
        {
            static_cast<void>(sel.bind_int64(1, dst));
            while (sel.step().has_row())
            {
                const TemplateCallSite site{
                    .src_id = sel.column_int64(0),
                    .site_file_id = sel.column_int64(1),
                    .site_line = static_cast<int>(sel.column_int64(2)),
                    .site_col = static_cast<int>(sel.column_int64(3))};
                TemplateSiteFallback fb{
                    .callee_text = std::string{sel.column_text(4)},
                    .reason = std::string{sel.column_text(5)}};
                auto [it, inserted] = out.try_emplace(site, std::move(fb));
                if (!inserted && it->second.callee_text.empty()
                    && !fb.callee_text.empty())
                {
                    it->second = std::move(fb);
                }
            }
            static_cast<void>(sel.reset());
            sel.clear_bindings();
        }
        return out;
    }

    auto GraphStoreUnresolved::template_evidence_of_src(SymId src_id)
        -> std::vector<TemplateCallEvidenceRow>
    {
        std::vector<TemplateCallEvidenceRow> out;
        cg::db::NativeStatement              sel = prepare_native_(
            "SELECT DISTINCT site_file_id, site_line, dst_id, inst_usr, "
            "is_virtual, static_receiver_key "
            "FROM template_call_evidence WHERE src_id = ? "
            "ORDER BY site_file_id, site_line, dst_id, inst_usr, "
            "static_receiver_key");
        static_cast<void>(sel.bind_int64(1, src_id));
        while (sel.step().has_row())
        {
            out.push_back(
                TemplateCallEvidenceRow{
                    .site_file_id = sel.column_int64(0),
                    .site_line = static_cast<int>(sel.column_int64(1)),
                    .dst_id = sel.column_int64(2),
                    .inst_usr = std::string{sel.column_text(3)},
                    .is_virtual = sel.column_int64(4) != 0,
                    .static_receiver_key = std::string{sel.column_text(5)}});
        }
        return out;
    }

    auto GraphStoreUnresolved::template_inst_calls_of_callee(SymId callee_id)
        -> std::vector<TemplateInstCallRow>
    {
        std::vector<TemplateInstCallRow> out;
        cg::db::NativeStatement          sel = prepare_native_(
            "SELECT DISTINCT caller_id, site_file_id, site_line, "
            "inst_display, inst_usr "
            "FROM template_inst_calls WHERE callee_id = ? "
            "ORDER BY caller_id, site_file_id, site_line, "
            "inst_display, inst_usr");
        static_cast<void>(sel.bind_int64(1, callee_id));
        while (sel.step().has_row())
        {
            out.push_back(
                TemplateInstCallRow{
                    .caller_id = sel.column_int64(0),
                    .site_file_id = sel.column_int64(1),
                    .site_line = static_cast<int>(sel.column_int64(2)),
                    .inst_display = std::string{sel.column_text(3)},
                    .inst_usr = std::string{sel.column_text(4)}});
        }
        return out;
    }

    auto GraphStoreUnresolved::template_virtual_receivers_of_sites(
        std::span<const TemplateCallSite> sites)
        -> std::unordered_map<
            TemplateCallSite,
            VirtualTargetReceivers,
            TemplateCallSiteHash>
    {
        std::unordered_map<
            TemplateCallSite,
            VirtualTargetReceivers,
            TemplateCallSiteHash>
            out;
        for_each_site_stmt_(
            "SELECT d_uk.s, e.static_receiver_key "
            "FROM template_call_evidence e "
            "JOIN symbols d ON d.sym_id = e.dst_id "
            "JOIN str d_uk ON d_uk.id = d.unique_key_id "
            "WHERE e.src_id = ? AND e.site_file_id = ? AND e.site_line = ? "
            "AND e.site_col = ? AND e.is_virtual = 1 "
            "ORDER BY d_uk.s, e.static_receiver_key",
            sites,
            [&](cg::db::NativeStatement& sel, const TemplateCallSite& s)
            {
                VirtualTargetReceivers by_target;
                while (sel.step().has_row())
                {
                    const std::string_view dst_key = sel.column_text(0);
                    if (dst_key.empty())
                    {
                        continue;
                    }
                    std::vector<std::string>& keys =
                        by_target[std::string{dst_key}];
                    const std::string_view recv_key = sel.column_text(1);
                    if (!recv_key.empty()
                        && (keys.empty() || keys.back() != recv_key))
                    {
                        keys.emplace_back(recv_key);
                    }
                }
                if (!by_target.empty())
                {
                    out.emplace(s, std::move(by_target));
                }
            });
        return out;
    }

    void GraphStoreUnresolved::erase_virtual_call_site(
        const TemplateCallSite& site,
        std::string_view        callee_key)
    {
        cg::db::NativeStatement del = prepare_native_(
            "DELETE FROM call_sites "
            "WHERE caller_id = ? AND file_id = ? AND line = ? AND col = ? "
            "AND callee_key = ? AND is_virtual = 1");
        bind_site_params_(del, site);
        static_cast<void>(del.bind_text(5, callee_key));
        static_cast<void>(del.step());
    }

    void GraphStoreUnresolved::refresh_virtual_call_site_static_types(
        const TemplateCallSite&      site,
        std::string_view             callee_key,
        std::span<const std::string> static_keys)
    {
        if (static_keys.empty())
        {
            return;
        }
        std::vector<std::string> keys(static_keys.begin(), static_keys.end());
        std::ranges::sort(keys);
        keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
        const std::string       json = cg::util::json::json_string_array(keys);
        cg::db::NativeStatement upd = prepare_native_(
            "UPDATE call_sites SET receiver_static = ?, receiver_types = ? "
            "WHERE caller_id = ? AND file_id = ? AND line = ? AND col = ? "
            "AND callee_key = ? AND is_virtual = 1");
        static_cast<void>(upd.bind_text(1, json));
        static_cast<void>(upd.bind_text(2, json));
        static_cast<void>(upd.bind_int64(3, site.src_id));
        static_cast<void>(upd.bind_int64(4, site.site_file_id));
        static_cast<void>(upd.bind_int64(5, site.site_line));
        static_cast<void>(upd.bind_int64(6, site.site_col));
        static_cast<void>(upd.bind_text(7, callee_key));
        static_cast<void>(upd.step());
    }

    auto GraphStoreUnresolved::all_template_side_rows()
        -> std::vector<TemplateSideRow>
    {
        std::vector<TemplateSideRow> out;
        cg::db::NativeStatement      sel = prepare_native_(
            "SELECT 'evidence', c.file_id, c.cmd_digest, e.src_id, "
            "e.site_file_id, e.site_line, e.site_col, e.dst_id, "
            "e.inst_display, e.inst_usr, e.callee_text, e.unresolved_reason, "
            "e.is_virtual, 0, e.static_receiver_key "
            "FROM template_call_evidence e "
            "JOIN contrib_entries c ON c.entry_id = e.entry_id "
            "UNION ALL "
            "SELECT 'seen', c.file_id, c.cmd_digest, s.src_id, 0, 0, 0, 0, "
            "s.inst_display, s.inst_usr, '', '', 0, s.truncated, '' "
            "FROM template_seen_instances s "
            "JOIN contrib_entries c ON c.entry_id = s.entry_id "
            "UNION ALL "
            "SELECT 'inst_call', c.file_id, c.cmd_digest, i.caller_id, "
            "i.site_file_id, i.site_line, i.site_col, i.callee_id, "
            "i.inst_display, i.inst_usr, '', '', 0, 0, '' "
            "FROM template_inst_calls i "
            "JOIN contrib_entries c ON c.entry_id = i.entry_id "
            "ORDER BY 1, 2, 3, 4, 5, 6, 7, 8, 10, 11, 12, 13, 15");
        while (sel.step().has_row())
        {
            out.push_back(
                TemplateSideRow{
                    .entry_file_id = sel.column_int64(1),
                    .entry_digest = std::string{sel.column_text(2)},
                    .table = std::string{sel.column_text(0)},
                    .src_id = sel.column_int64(3),
                    .site_file_id = sel.column_int64(4),
                    .site_line = static_cast<int>(sel.column_int64(5)),
                    .site_col = static_cast<int>(sel.column_int64(6)),
                    .dst_id = sel.column_int64(7),
                    .inst_display = std::string{sel.column_text(8)},
                    .inst_usr = std::string{sel.column_text(9)},
                    .callee_text = std::string{sel.column_text(10)},
                    .unresolved_reason = std::string{sel.column_text(11)},
                    .is_virtual = sel.column_int64(12) != 0,
                    .truncated = sel.column_int64(13) != 0,
                    .static_receiver_key = std::string{sel.column_text(14)}});
        }
        return out;
    }

    void GraphStoreUnresolved::insert_template_inst_calls_(
        std::int64_t                           entry_id,
        std::span<const TemplateInstCallWrite> rows)
    {
        if (rows.empty())
        {
            return;
        }
        cg::db::NativeStatement ins = prepare_native_(
            "INSERT OR IGNORE INTO template_inst_calls"
            "(entry_id, caller_id, callee_id, site_file_id, site_line, "
            "site_col, inst_display, inst_usr) "
            "VALUES(?, ?, ?, ?, ?, ?, ?, ?)");
        for (const TemplateInstCallWrite& w : rows)
        {
            static_cast<void>(ins.bind_int64(1, entry_id));
            static_cast<void>(ins.bind_int64(2, w.caller_id));
            static_cast<void>(ins.bind_int64(3, w.callee_id));
            static_cast<void>(ins.bind_int64(4, w.site_file_id));
            static_cast<void>(ins.bind_int64(5, w.site_line));
            static_cast<void>(ins.bind_int64(6, w.site_col));
            static_cast<void>(ins.bind_text(7, w.inst_display));
            static_cast<void>(ins.bind_text(8, w.inst_usr));
            static_cast<void>(ins.step());
            static_cast<void>(ins.reset());
            ins.clear_bindings();
        }
    }
} // namespace cg::db::store_detail
