module;
#include <sqlite3.h>

/**
 * @module cg.db.store.symbols
 *
 * @brief 图存储门面分层继承链的符号层 GraphStoreSymbols：符号、边、包含、导入的
 *        幂等写入，符号行物化与限定名，边聚合与原始边读取。
 *
 * @internal
 * 图存储门面 cg.db.store 家族的单元。继承 cg.db.store.files。成员函数体与拆分前
 * 一字不改，只是类外定义的限定名从门面改成这一层。
 *
 * @internal
 * 全局模块片段包含 <sqlite3.h>：步进中语句的诊断直接调 sqlite 接口。
 */
export module cg.db.store.symbols;

import std;
import cg.db.schema;
export import cg.db.store.files;

namespace cg::db::store_detail
{
    /**
     * @brief 图存储门面的符号层：符号、边、包含、导入的幂等写入，符号行物化与限
     *        定名，边聚合与原始边读取。
     *
     * @internal
     * 分层继承链的一层：链头 GraphStoreBase 在 cg.db.store.base，门面
     * GraphStore 在 cg.db.store。本层继承 GraphStoreFiles，只放成员函数，调用只
     * 能从上层到下层；函数体与拆分前一字不改，只是类外定义的限定名从门面改成这
     * 一层的类名。
     */
    export class GraphStoreSymbols : public GraphStoreFiles
    {
    public:
        using GraphStoreFiles::GraphStoreFiles;

        /**
         * @brief 以 unique_key 键控的幂等 upsert：同一
         *        unique_key 插入两次只保留一行并返回同一 sym_id；位置/旗标
         *        列从新抽取刷新。
         */
        auto upsert_symbol(const SymbolWrite& w) -> SymId;

        /**
         * @brief 符号行是否仍在库中（主键点查，不做行物化）。
         *
         * 提交段派生数据发射（类型线索/调用点）的 owner 符号在解析期
         * 解析、在逐文件 purge 之后才落库——两时点之间符号行可能被
         * purge 判死删除（源不再发射该符号，或全败清除误伤）；行缺席
         * 时按"unresolved dropped"同语义丢弃该派生行，与边发射的
         * known_symbol_ids 预检同一防线语义（实测事故先例的外键防线补全）。
         */
        [[nodiscard]]
        auto symbol_exists(SymId id) -> bool;

        /**
         * @brief 诊断：本连接上仍处步进中（已 step、既未步到完成也未
         *        reset）的语句 SQL 清单，分号分隔。
         *
         * @internal 步进中的语句把隐式读事务（其 WAL 读快照）挂在连接
         * 上；此后任何其它连接提交，本连接的写升级（BEGIN IMMEDIATE /
         * autocommit 写）都会以忙处理器不介入的 BUSY_SNAPSHOT 瞬时失
         * 败。提交段拿写锁遇到这类瞬时 busy 时，把这份清单放进错误信息
         * 可以直接点名是哪条查询的游标被中途弃置——定位残留读快照的第
         * 一现场。空串 = 连接上无步进中语句。
         */
        [[nodiscard]]
        auto busy_statements_diag() -> std::string;

        /**
         * @brief 每个 (src, dst, type, site_file, site_line) 一行；重见同一
         *        站点递增 occurrences 并返回同一 edge_id。
         */
        auto upsert_edge(const EdgeWrite& w) -> EdgeId;

        /**
         * @brief 幂等插入一条边：全键冲突时绝不累加已有行的出现次数，但按位或
         *        合并属性位域（模板证据非重写文件定点同步的新增半边使用）。
         *
         * @param w 待写入的边记录。
         */
        void insert_edge_if_absent(const EdgeWrite& w);

        /**
         * @brief 对 (file, target, line) 幂等；无出现计数器。
         */
        void upsert_include(const IncludeWrite& w);

        /**
         * @brief 对 (file, module, line) 幂等：模块翻译单元中每条书写出的
         *        import 指令一行。
         */
        void upsert_import(const ImportWrite& w);

        /**
         * @brief 组装完整的 SymbolRow（字符串已解析、限定名从父链构建、
         *        命名空间取自最外层祖先）。
         *
         * @internal
         * 第一阶段：在任何其它语句运行之前完全消费原始行。此前的形态在
         * 结果循环内部解析 str/file/parent 连接；父查找会重入这条预编译
         * 语句，在结果仍打开时重绑定它会损坏尚未读取的文本列（在带父的
         * 符号上观察到 param/template 乱码）。第二阶段：语句闲置后再做
         * 连接解析。
         */
        [[nodiscard]]
        auto symbol_row(SymId id) -> std::optional<SymbolRow>;
        /** @brief
         * 沿父链上行（带防损坏环路的守卫），再冠以最外层祖先的命名空间路径。
         */
        [[nodiscard]]
        auto qualified_name(SymId id) -> std::string;

        /**
         * @brief 单符号的出边聚合（每个 (对端, 类型) 一组：SUM(occurrences)、
         *        MIN(site_line)、MAX(confidence)、MAX(attrs)）。
         *
         * @internal 预编译读语句：类型过滤留给调用方——分组各自独立
         * 聚合，按类型丢组与 SQL 层 WHERE type IN (...) 逐位等价。结果行的
         * 组序与索引序一致（(dst_id, type_id) 升序），与旧的当场构建语句版
         * 相同。
         */
        [[nodiscard]]
        auto edges_from_agg(SymId src) -> std::vector<EdgeAggRow>;

        /**
         * @brief 单符号的入边聚合；语义与行序约定同 edges_from_agg 的镜像
         *        ((src_id, type_id) 升序)。
         */
        [[nodiscard]]
        auto edges_to_agg(SymId dst) -> std::vector<EdgeAggRow>;

        /**
         * @brief 单符号单一类型的原始边行（出边 src==id 或入边 dst==id），
         *        用于需要站点/置信度/属性的场合。
         *
         * @internal 预编译读语句；行序沿用索引自然序（出边按
         * (dst, site_file, site_line)，入边按 edge_id），与旧的当场构建
         * 语句版相同。
         */
        [[nodiscard]]
        auto edges_of_raw(SymId id, bool outgoing, EdgeType type)
            -> std::vector<EdgeRow>;

    protected:
        /** @brief
         * 按五元组唯一键查边编号与属性位域（供冲突合并与定向更新共用）。 */
        [[nodiscard]]
        auto find_edge_by_key_(
            SymId    src,
            SymId    dst,
            EdgeType type,
            FileId   site_file,
            int site_line) -> std::optional<std::pair<EdgeId, std::int64_t>>;

        /** @brief 按边编号累加出现次数并写回属性位域（delta 为 0
         * 时仅更新属性位）。 */
        void update_edge_occ_and_attrs_(
            EdgeId       edge_id,
            std::int64_t occ_delta,
            std::int64_t attrs);

        /**
         * @brief 边写入与冲突合并的共享实现。
         *
         * @param w                      待写入的边记录。
         * @param accumulate_occurrences
         *        为真时全键冲突累加出现次数并合并属性位域；为假时仅在属性位域
         *        需要扩展时回写且不累加出现次数。
         * @return 写入或命中的边编号（仅在免累加且无新属性位短路时返回 0）。
         */
        auto upsert_edge_impl_(const EdgeWrite& w, bool accumulate_occurrences)
            -> EdgeId;
    };

    namespace
    {
        /**
         * @brief 绑定符号插入与两条符号刷新语句共用的九个字段。
         */
        template <typename Stmt>
        void bind_symbol_write_common(
            Stmt&              st,
            StrId              name_id,
            StrId              ns_id,
            const SymbolWrite& w)
        {
            st.parameters.kindId = to_id(w.kind);
            st.parameters.nameId = name_id;
            st.parameters.nsId = ns_id;
            st.parameters.sigHash = w.sig_hash;
            st.parameters.fileId = w.file_id;
            st.parameters.line = w.line;
            st.parameters.col = w.col;
            st.parameters.parentId = w.parent_id;
            st.parameters.templateParams =
                to_opt_string_param(w.template_params);
        }
    } // namespace

    auto GraphStoreSymbols::upsert_symbol(const SymbolWrite& w) -> SymId
    {
        const StrId key_id = intern(w.unique_key);
        const StrId name_id = intern(w.name);
        const StrId ns_id = intern(w.ns);

        auto& ins = std::get<SYM_INSERT>(*impl_->st_);
        ins.parameters.uniqueKeyId = key_id;
        bind_symbol_write_common(ins, name_id, ns_id, w);
        ins.parameters.flags = static_cast<std::int64_t>(w.flags);
        ins.parameters.paramTypes = to_opt_string_param(w.param_types);
        const auto result = impl_->run(ins);
        if (result.affected_rows != 0)
        {
            return static_cast<SymId>(result.last_insert_id);
        }

        auto& sel = std::get<SYM_BY_KEY>(*impl_->st_);
        sel.parameters.uniqueKeyId = key_id;
        SymId         existing = 0;
        std::uint32_t existing_flags = 0;
        {
            auto rows = impl_->run(sel);
            for (const auto& row : rows)
            {
                existing = static_cast<SymId>(row.symId);
                existing_flags = static_cast<std::uint32_t>(
                    static_cast<std::int64_t>(row.flags));
            }
        }
        // 本批只有 C 发射者而库中既有行来自 C++ 时，保留库里已有的 C++ 参数
        // 显示拼写与 from_cxx 标志位，防止增量运行改写为 C 拼写。
        const bool keep_cxx_params = (existing_flags & sym_flags::from_cxx) != 0
                                     && (w.flags & sym_flags::from_cxx) == 0;
        if (keep_cxx_params)
        {
            auto& upd = std::get<SYM_REFRESH_KEEP_PARAMS>(*impl_->st_);
            upd.parameters.symId = existing;
            bind_symbol_write_common(upd, name_id, ns_id, w);
            upd.parameters.flags =
                static_cast<std::int64_t>(w.flags | sym_flags::from_cxx);
            impl_->run(upd);
            return existing;
        }
        auto& upd = std::get<SYM_REFRESH>(*impl_->st_);
        upd.parameters.symId = existing;
        bind_symbol_write_common(upd, name_id, ns_id, w);
        upd.parameters.flags = static_cast<std::int64_t>(w.flags);
        upd.parameters.paramTypes = to_opt_string_param(w.param_types);
        impl_->run(upd);
        return existing;
    }

    auto GraphStoreSymbols::symbol_exists(SymId id) -> bool
    {
        auto& sel = std::get<SYM_BY_ID>(*impl_->st_);
        sel.parameters.symId = id;
        auto rows = impl_->run(sel);
        // 循环必须跑到完成（DONE）再返回：本查询在解析段/解析期租约心跳
        // 在场的窗口里高频执行，中途 return 会把语句留在步进中——其隐
        // 式读事务钉住连接的 WAL 读快照，此后任何其它连接（心跳线程、
        // 钩子进程）提交一次，本连接提交段的 BEGIN IMMEDIATE 就永久以
        // BUSY_SNAPSHOT 瞬时失败（忙处理器不介入、重试无解）。
        bool found = false;
        for (const auto& row : rows)
        {
            static_cast<void>(row);
            found = true;
        }
        return found;
    }

    auto GraphStoreSymbols::busy_statements_diag() -> std::string
    {
        std::string   out;
        sqlite3_stmt* st = nullptr;
        while ((st = sqlite3_next_stmt(impl_->db_.native_handle(), st))
               != nullptr)
        {
            if (sqlite3_stmt_busy(st) != 0)
            {
                if (!out.empty())
                {
                    out += " ; ";
                }
                const char* sql = sqlite3_sql(st);
                out += sql != nullptr ? sql : "<unnamed>";
            }
        }
        return out;
    }

    auto GraphStoreSymbols::find_edge_by_key_(
        SymId    src,
        SymId    dst,
        EdgeType type,
        FileId   site_file,
        int      site_line) -> std::optional<std::pair<EdgeId, std::int64_t>>
    {
        auto& sel = std::get<EDGE_BY_KEY>(*impl_->st_);
        sel.parameters.srcId = src;
        sel.parameters.dstId = dst;
        sel.parameters.typeId = to_id(type);
        sel.parameters.siteFileId = site_file;
        sel.parameters.siteLine = site_line;
        std::optional<std::pair<EdgeId, std::int64_t>> existing;
        auto                                           rows = impl_->run(sel);
        for (const auto& row : rows)
        {
            existing = {
                static_cast<EdgeId>(row.edgeId),
                static_cast<std::int64_t>(row.attrs)};
        }
        return existing;
    }

    void GraphStoreSymbols::update_edge_occ_and_attrs_(
        EdgeId       edge_id,
        std::int64_t occ_delta,
        std::int64_t attrs)
    {
        auto& bump = std::get<EDGE_BUMP>(*impl_->st_);
        bump.parameters.occurrences = occ_delta;
        bump.parameters.attrs = attrs;
        bump.parameters.edgeId = edge_id;
        impl_->run(bump);
    }

    auto GraphStoreSymbols::upsert_edge_impl_(
        const EdgeWrite& w,
        bool             accumulate_occurrences) -> EdgeId
    {
        auto& ins = std::get<EDGE_INSERT>(*impl_->st_);
        ins.parameters.srcId = w.src;
        ins.parameters.dstId = w.dst;
        ins.parameters.typeId = to_id(w.type);
        ins.parameters.siteFileId = w.site_file;
        ins.parameters.siteLine = w.site_line;
        ins.parameters.attrs = static_cast<std::int64_t>(w.attrs);
        ins.parameters.confidence = w.confidence;
        ins.parameters.occurrences = w.occurrences;
        const auto result = impl_->run(ins);
        if (result.affected_rows != 0)
        {
            return static_cast<EdgeId>(result.last_insert_id);
        }
        if (!accumulate_occurrences && w.attrs == 0)
        {
            return 0;
        }

        const auto existing =
            find_edge_by_key_(w.src, w.dst, w.type, w.site_file, w.site_line);
        if (!existing.has_value())
        {
            throw std::runtime_error(
                "cg.db: edge row disappeared between upsert and select");
        }
        const std::int64_t merged_attrs =
            static_cast<std::int64_t>(merge_edge_attrs(
                w.type,
                static_cast<std::uint32_t>(existing->second),
                w.attrs));
        const std::int64_t occ_delta =
            accumulate_occurrences ? w.occurrences : 0;
        if (occ_delta != 0 || merged_attrs != existing->second)
        {
            update_edge_occ_and_attrs_(
                existing->first,
                occ_delta,
                merged_attrs);
        }
        return existing->first;
    }

    auto GraphStoreSymbols::upsert_edge(const EdgeWrite& w) -> EdgeId
    {
        return upsert_edge_impl_(w, true);
    }

    void GraphStoreSymbols::insert_edge_if_absent(const EdgeWrite& w)
    {
        static_cast<void>(upsert_edge_impl_(w, false));
    }

    void GraphStoreSymbols::upsert_include(const IncludeWrite& w)
    {
        const StrId target_id = intern(w.target);
        auto&       ps = std::get<INCLUDE_INSERT>(*impl_->st_);
        ps.parameters.fileId = w.file;
        ps.parameters.targetId = target_id;
        ps.parameters.line = w.line;
        ps.parameters.angled = w.angled ? 1 : 0;
        impl_->run(ps);
    }

    void GraphStoreSymbols::upsert_import(const ImportWrite& w)
    {
        const StrId module_id = intern(w.module_name);
        auto&       ps = std::get<IMPORT_INSERT>(*impl_->st_);
        ps.parameters.fileId = w.file;
        ps.parameters.moduleId = module_id;
        ps.parameters.line = w.line;
        impl_->run(ps);
    }

    auto GraphStoreSymbols::symbol_row(SymId id) -> std::optional<SymbolRow>
    {
        SymbolRow            out;
        StrId                name_id = 0;
        StrId                ns_id = 0;
        StrId                key_id = 0;
        std::optional<SymId> parent_id;
        bool                 found = false;
        {
            auto& sel = std::get<SYM_BY_ID>(*impl_->st_);
            sel.parameters.symId = id;
            auto rows = impl_->run(sel);
            for (const auto& row : rows)
            {
                found = true;
                out.id = static_cast<SymId>(row.symId);
                out.kind =
                    symbol_kind_of(static_cast<std::int64_t>(row.kindId));
                name_id = static_cast<StrId>(row.nameId);
                ns_id = static_cast<StrId>(row.nsId);
                key_id = static_cast<StrId>(row.uniqueKeyId);
                out.sig_hash =
                    row.sigHash.has_value()
                        ? std::optional{static_cast<std::int64_t>(*row.sigHash)}
                        : std::nullopt;
                out.file_id = static_cast<FileId>(row.fileId);
                out.line = static_cast<int>(row.line);
                out.col = static_cast<int>(row.col);
                if (row.parentId.has_value())
                {
                    parent_id = static_cast<SymId>(*row.parentId);
                }
                out.flags = static_cast<std::uint32_t>(
                    static_cast<std::int64_t>(row.flags));
                if (row.paramTypes.has_value())
                {
                    out.param_types = std::string{*row.paramTypes};
                }
                if (row.templateParams.has_value())
                {
                    out.template_params = std::string{*row.templateParams};
                }
            }
        }
        if (!found)
        {
            return std::nullopt;
        }

        out.name = str_of(name_id);
        out.ns = str_of(ns_id);
        out.unique_key = str_of(key_id);
        if (const auto path = file_path(out.file_id))
        {
            out.file = *path;
        }
        if (parent_id.has_value())
        {
            out.parent_id = parent_id;
            StrId parent_name_id = 0;
            auto& sel = std::get<SYM_BY_ID>(*impl_->st_);
            sel.parameters.symId = *parent_id;
            auto rows = impl_->run(sel);
            for (const auto& row : rows)
            {
                parent_name_id = static_cast<StrId>(row.nameId);
            }
            out.parent = str_of(parent_name_id);
        }
        out.qualified_name = qualified_name(out.id);
        return out;
    }

    auto GraphStoreSymbols::edges_from_agg(SymId src) -> std::vector<EdgeAggRow>
    {
        std::vector<EdgeAggRow> out;
        auto&                   sel = std::get<EDGES_FROM_AGG>(*impl_->st_);
        sel.parameters.srcId = src;
        auto rows = impl_->run(sel);
        for (const auto& row : rows)
        {
            out.push_back(
                {.other = static_cast<SymId>(row.dstId),
                 .type = edge_type_of(static_cast<std::int64_t>(row.typeId)),
                 .occurrences_sum = row.occ_sum.value_or(0),
                 .min_site_line = row.site_min.value_or(0),
                 .confidence = row.max_conf.value_or(1.0),
                 .attrs = static_cast<std::uint32_t>(
                     static_cast<std::int64_t>(row.max_attrs.value_or(0)))});
        }
        return out;
    }

    auto GraphStoreSymbols::edges_to_agg(SymId dst) -> std::vector<EdgeAggRow>
    {
        std::vector<EdgeAggRow> out;
        auto&                   sel = std::get<EDGES_TO_AGG>(*impl_->st_);
        sel.parameters.dstId = dst;
        auto rows = impl_->run(sel);
        for (const auto& row : rows)
        {
            out.push_back(
                {.other = static_cast<SymId>(row.srcId),
                 .type = edge_type_of(static_cast<std::int64_t>(row.typeId)),
                 .occurrences_sum = row.occ_sum.value_or(0),
                 .min_site_line = row.site_min.value_or(0),
                 .confidence = row.max_conf.value_or(1.0),
                 .attrs = static_cast<std::uint32_t>(
                     static_cast<std::int64_t>(row.max_attrs.value_or(0)))});
        }
        return out;
    }

    auto GraphStoreSymbols::edges_of_raw(SymId id, bool outgoing, EdgeType type)
        -> std::vector<EdgeRow>
    {
        std::vector<EdgeRow> out;
        if (outgoing)
        {
            auto& sel = std::get<EDGES_OF_OUT>(*impl_->st_);
            sel.parameters.srcId = id;
            sel.parameters.typeId = to_id(type);
            auto rows = impl_->run(sel);
            for (const auto& row : rows)
            {
                out.push_back(to_edge_row(row, type));
            }
        }
        else
        {
            auto& sel = std::get<EDGES_OF_IN>(*impl_->st_);
            sel.parameters.dstId = id;
            sel.parameters.typeId = to_id(type);
            auto rows = impl_->run(sel);
            for (const auto& row : rows)
            {
                out.push_back(to_edge_row(row, type));
            }
        }
        return out;
    }

    auto GraphStoreSymbols::qualified_name(SymId id) -> std::string
    {
        std::vector<std::string> parts;
        std::string              ns;
        std::optional<SymId>     current = id;
        int                      depth = 0;
        while (current.has_value())
        {
            if (++depth > 64)
            { // 损坏的父环；在此截断
                break;
            }
            auto& sel = std::get<SYM_BY_ID>(*impl_->st_);
            sel.parameters.symId = *current;
            bool advanced = false;
            auto rows = impl_->run(sel);
            for (const auto& row : rows)
            {
                parts.push_back(str_of(static_cast<StrId>(row.nameId)));
                ns = str_of(static_cast<StrId>(row.nsId));
                if (row.parentId.has_value())
                {
                    current = static_cast<SymId>(*row.parentId);
                }
                else
                {
                    current.reset();
                }
                advanced = true;
            }
            if (!advanced)
            {
                current.reset();
            }
        }
        std::ranges::reverse(parts);
        std::string qualified = ns;
        for (const std::string& part : parts)
        {
            if (!qualified.empty())
            {
                qualified += "::";
            }
            qualified += part;
        }
        return qualified;
    }

} // namespace cg::db::store_detail
