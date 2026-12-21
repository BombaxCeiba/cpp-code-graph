/**
 * @module cg.db.store.payload
 *
 * @brief 图存储门面分层继承链的分析载荷层 GraphStorePayload：调用点、槽终态、透
 *        传包装、实例桥三表与模板实例调用证据表的写入与读取，以及清除前捕获。
 *
 * @internal
 * 图存储门面 cg.db.store 家族的单元。继承 cg.db.store.unresolved；模板调用证据
 * 旁路表统一经 cg.db.native 的 NativeStatement 封装执行，不直接包含底层 C 头。
 */
export module cg.db.store.payload;

import std;
import cg.util;
import sqlpp23.core;
import sqlpp23.sqlite3;
import cg.db.schema;
import cg.db.native;
import cg.db.tables;
import cg.db.typeset;
export import cg.db.store.unresolved;

namespace cg::db::store_detail
{
    /**
     * @brief 图存储门面的分析载荷层：调用点、槽终态、透传包装、实例桥三表的写入
     *        与读取，以及清除前捕获。
     *
     * @internal
     * 分层继承链的一层：链头 GraphStoreBase 在 cg.db.store.base，门面
     * GraphStore 在 cg.db.store。本层继承 GraphStoreUnresolved，只放成员函数，
     * 调用只能从上层到下层。
     */
    export class GraphStorePayload : public GraphStoreUnresolved
    {
    public:
        using GraphStoreUnresolved::GraphStoreUnresolved;

        /**
         * @brief 写入一条调用点并返回 site_id；同一唯一键重复写返回既有 id
         *        （本批与历史行的身份一致）。
         *
         * @internal 撞键路径（插入零行且按键回查到既有行）做两件事：被调是否
         *           声明在界外（callee_external）更新成这次采集的值；虚调用站点
         *           另合并静态接收者类型。头文件里的站点不在重写集里时，包含
         *           它的翻译单元重新解析会让同一站点再发射一遍，编译命令的包含
         *           路径一变，这一位就得跟着这次采集走，否则平台位的发射与全量
         *           重建不一致。同一站点被多个翻译单元各自采集出不同的值时后写
         *           覆盖先写：库里留下本批最后一个发射它的翻译单元给出的值。
         *           其余采集期列保持首次写入的值。
         */
        auto upsert_call_site(const CallSiteWrite& w) -> std::int64_t;
        /** @brief 整表读取调用点（传播与 dispatch 输入），确定性顺序。 */
        [[nodiscard]]
        auto all_call_sites() -> std::vector<CallSiteRow>;
        /**
         * @brief 传播装载的列裁剪读取（all_call_sites 的投影形）。
         *
         * @internal 固定点装载与写回比对不消费 callee_usr/callee_expr/
         *           callee_param/arg_targets：间接消费与回调连接改走
         *           indirect_site_rows 等专用投影，不经本行。裁掉四列，未选
         *           字段保持默认值，顺序与全表读逐字节一致。callee_external
         *           在选：装载期按它决定平台名单站点要不要短路按名解析。
         */
        [[nodiscard]]
        auto load_call_sites_analysis() -> std::vector<CallSiteRow>;
        /** @brief 回填一个调用点的解析结果（传播/dispatch 之后）。 */
        void refresh_call_site(const CallSiteRow& row);
        /** @brief 删除某一类型的全部边（dispatch、indirect_calls
         * 边全局重算前调用）。 */
        void erase_edges_of_type(EdgeType type);
        /**
         * @brief 删除某文件站点上的全部 virtual_dispatch 边（编辑路径：
         *      延迟收敛批只按文件粒度撤旧派发边，绝不整类清空）。
         *
         * @internal edges_own(site_file_id) 服务本形状的文件过滤；与
         * purge_file 的全类型站点边删除互补——这里只动
         * type_id=7，供派发数据自身的失效纪律单独调用。
         */
        void erase_vd_edges_of_file(FileId file);
        /**
         * @brief 删除一个站点三元组 (caller, site_file, site_line) 上的全部
         *        virtual_dispatch 边（站点粒度边 diff 的删除半边）。
         *
         * @internal 同一行多个调用点（同 caller 同文件同行不同列）共享三元
         *           组：调用方必须把受影响集合按三元组扩张后一起重解析。
         */
        void erase_vd_edges_of_site(
            SymId  caller,
            FileId site_file,
            int    site_line);

        /**
         * @brief 写入/刷新一行传播槽终态（schema v12）。
         *
         * @internal 冲突路径拆分形态（本 sqlpp23 pin 无 excluded.）：insert
         *           do nothing 命中冲突时落到按键 update 全列。类型集由载荷
         *           里的编号数组编码成字节块再绑定。
         */
        void upsert_analysis_slot(const AnalysisSlotWrite& w);

        /**
         * @brief 整表读取槽终态（确定序：属主编号, 变量名编号）。
         *
         * @internal 行里只有编号：类型集解码成编号数组，不反查文本。
         */
        [[nodiscard]]
        auto all_analysis_slots() -> std::vector<AnalysisSlotRow>;

        /**
         * @brief 透传包装登记 upsert（schema v13）：per-file 重写语义靠
         *        file_id 外键的 purge 级联（与 type_hints 同款）。
         */
        void upsert_passthrough_wrapper(const PassthroughWrapperWrite& w);
        /** @brief 整表读取透传包装登记（确定序：wrapper_key, getter_key）。 */
        [[nodiscard]]
        auto all_passthrough_wrappers() -> std::vector<PassthroughWrapperRow>;
        /** @brief 实例桥传入侧 upsert（schema v15，冲突 do nothing 幂等）。 */
        void upsert_external_param_arg(const ExternalParamArgWrite& w);
        /** @brief 整表读取实例桥传入侧（确定序：host_usr, param_index, file,
         * line）。
         */
        [[nodiscard]]
        auto all_external_param_args() -> std::vector<ExternalParamArgRow>;
        /** @brief 实例桥体内侧 upsert。 */
        void upsert_external_invoke(const ExternalInvokeWrite& w);
        /** @brief 整表读取实例桥体内侧（确定序）。 */
        [[nodiscard]]
        auto all_external_invokes() -> std::vector<ExternalInvokeRow>;
        /** @brief 清空槽终态表（降级全量重算后的整表重写前调用）。 */
        void erase_analysis_slots_all();
        /** @brief 删除一行槽终态（增量写回的消失槽半边）。 */
        void erase_analysis_slot(SlotId id);

        /**
         * @brief 定点清理失去全部模板证据支撑的 calls 边：无普通调用来源位时
         *        删除整行；包含普通调用来源位时保留该行并仅清除模板证据来源位。
         *
         * @param src       主模板符号编号。
         * @param dst       失去所有条目支撑的旧目标符号编号。
         * @param site_file 调用站点所属文件编号。
         * @param site_line 调用站点行号。
         */
        void erase_exact_call_edge(
            SymId  src,
            SymId  dst,
            FileId site_file,
            int    site_line);

        /**
         * @name 模板实例调用证据表与见到实例表读写。
         *
         * @internal 两张表均按贡献条目归属并挂外键级联；条目刷新或退役前先读
         *           旧站点集以驱动非重写文件的增量定点边同步。
         */
        ///@{
        /** @brief 读取指定贡献条目在证据表里登记过的全部去重站点。 */
        [[nodiscard]]
        auto template_evidence_sites_of_entry(
            FileId           file,
            std::string_view digest) -> std::vector<TemplateCallSite>;

        /** @brief 读取指定文件全部贡献条目在证据表里登记过的去重站点。 */
        [[nodiscard]]
        auto template_evidence_sites_of_file(FileId file)
            -> std::vector<TemplateCallSite>;

        /**
         * @brief 整体替换单个贡献条目的模板调用证据、见到实例与调用点实例记录。
         *
         * @param file       条目主文件编号。
         * @param digest     条目命令摘要。
         * @param evs 本条目本批解析出的模板实例调用证据（含静态与虚调用）。
         * @param seen       本条目本批见到的项目模板实例（含预算截断标记）。
         * @param inst_calls 本条目本批调用项目模板实例的使用点记录。
         */
        void replace_template_evidence_of_entry(
            FileId                                     file,
            std::string_view                           digest,
            std::span<const TemplateCallEvidenceWrite> evs,
            std::span<const TemplateSeenInstWrite>     seen,
            std::span<const TemplateInstCallWrite>     inst_calls = {});

        /** @brief 删除指定贡献条目的模板调用证据与见到实例记录。 */
        void erase_template_evidence_of_entry(
            FileId           file,
            std::string_view digest);

        /** @brief 删除指定文件全部贡献条目的模板调用证据与见到实例记录。 */
        void erase_template_evidence_of_file(FileId file);

        /**
         * @brief
         * 批量查询一组站点在全项目存活条目下汇总的全部静态调用目标符号编号。
         *
         * @param sites 待查询的模板依赖调用站点列表。
         * @return
         * 站点到静态调用目标符号编号升序去重列表的映射（无证据的站点不入映射）。
         */
        [[nodiscard]]
        auto template_evidence_targets_of_sites(
            std::span<const TemplateCallSite> sites)
            -> std::unordered_map<
                TemplateCallSite,
                std::vector<SymId>,
                TemplateCallSiteHash>;

        /**
         * @brief 判断同一行上（不限列号）是否仍有任一静态证据支撑 (src, dst)。
         */
        [[nodiscard]]
        auto template_evidence_line_has_target(
            SymId  src,
            FileId site_file,
            int    site_line,
            SymId  dst) -> bool;

        /** @brief 读取指定主模板符号在全项目见到的实例清单（按 inst_usr
         * 去重）。 */
        [[nodiscard]]
        auto template_seen_instances_of(SymId src_id)
            -> std::vector<TemplateSeenInstRow>;
        ///@}

        /**
         * @brief purge/erase 前捕获该文件的派生数据旧边见证（设计评审修正）。
         *
         * @internal 只读不删：调用方先捕获再走 purge_file/erase_file。行仍
         *           在是前提——符号行此时尚未被级联（purge 的符号删除在
         *           站点/线索行删除之后，此处 join 仍能解析 owner）。
         */
        [[nodiscard]]
        auto capture_analysis_purge(
            FileId                 file,
            std::span<const StrId> fresh_unique_key_ids) -> PurgeCapture;

    protected:
        /**
         * @internal 条目映射表里（文件，命令摘要）对应的条目编号；这个
         *           条目还没有映射行时无值。条目编号不做内存缓存：文件行
         *           被删时映射行随外键级联消失，编号可能被新条目复用，
         *           每次都问库。
         */
        [[nodiscard]]
        auto contrib_entry_of_(FileId file, std::string_view digest)
            -> std::optional<std::int64_t>;

        /** @internal 同上，但这个条目第一次落库时建映射行。 */
        auto intern_contrib_entry_(FileId file, std::string_view digest)
            -> std::int64_t;

    private:
        void merge_call_site_static_types_(
            std::int64_t     site_id,
            std::string_view existing_static,
            std::string_view existing_types,
            std::string_view incoming_static);

        void erase_template_evidence_by_entry_id_(std::int64_t entry_id);

        [[nodiscard]]
        auto query_template_evidence_sites_(const char* sql, std::int64_t key)
            -> std::vector<TemplateCallSite>;
    };

    auto GraphStorePayload::upsert_call_site(const CallSiteWrite& w)
        -> std::int64_t
    {
        auto& ins = std::get<SITE_INSERT>(*impl_->st_);
        ins.parameters.callerId = w.caller_id;
        ins.parameters.calleeId = w.callee_id;
        ins.parameters.calleeKey = to_string_param(w.callee_key);
        ins.parameters.calleeName = to_string_param(w.callee_name);
        ins.parameters.calleeNs = to_string_param(w.callee_ns);
        ins.parameters.calleeParent = to_string_param(w.callee_parent);
        ins.parameters.calleeSig = w.callee_sig;
        ins.parameters.calleeConst = w.callee_const ? 1 : 0;
        ins.parameters.methodId = w.method_id;
        ins.parameters.methodKey = to_string_param(w.method_key);
        ins.parameters.isVirtual = w.is_virtual ? 1 : 0;
        ins.parameters.qualified = w.qualified ? 1 : 0;
        ins.parameters.indirect = w.indirect ? 1 : 0;
        ins.parameters.receiverName = to_string_param(w.receiver_name);
        ins.parameters.receiverIsThis = w.receiver_is_this ? 1 : 0;
        ins.parameters.receiverOwnerKey = to_string_param(w.receiver_owner_key);
        ins.parameters.staticTypeId = w.static_type_id;
        ins.parameters.fileId = w.file_id;
        ins.parameters.line = w.line;
        ins.parameters.col = w.col;
        ins.parameters.argTypes = to_string_param(w.arg_types);
        ins.parameters.argVars = to_string_param(w.arg_vars);
        ins.parameters.argCallKeys = to_string_param(w.arg_call_keys);
        ins.parameters.argTargets = to_string_param(w.arg_targets);
        ins.parameters.receiverTypes = to_string_param(w.receiver_types);
        ins.parameters.receiverStatic = to_string_param(w.receiver_static);
        ins.parameters.calleeResolved = w.callee_resolved ? 1 : 0;
        ins.parameters.resolved = w.resolved ? 1 : 0;
        ins.parameters.confidence = w.confidence;
        ins.parameters.candidates = to_string_param(w.candidates);
        ins.parameters.fallbackReason = to_string_param(w.fallback_reason);
        ins.parameters.calleeUsr = to_string_param(w.callee_usr);
        ins.parameters.calleeExpr = to_string_param(w.callee_expr);
        ins.parameters.calleeParam = w.callee_param;
        ins.parameters.calleeExternal = w.callee_external ? 1 : 0;
        const auto ins_res = impl_->run(ins);

        auto& sel = std::get<SITE_BY_KEY>(*impl_->st_);
        sel.parameters.callerId = w.caller_id;
        sel.parameters.fileId = w.file_id;
        sel.parameters.line = w.line;
        sel.parameters.col = w.col;
        sel.parameters.calleeKey = to_string_param(w.callee_key);
        sel.parameters.isVirtual = w.is_virtual ? 1 : 0;
        // 回查 WHERE 含 indirect 第七条件（与唯一键七列一致）：漏绑时参数
        // 零初始化为 0，indirect=1 的行回查失配返回 0——"重复 upsert 返回
        // 既有 id"的承诺对这类行被打破。
        sel.parameters.indirect = w.indirect ? 1 : 0;
        std::int64_t found = 0;
        std::string  existing_static;
        std::string  existing_types;
        bool         existing_external = false;
        {
            auto rows = impl_->run(sel);
            for (const auto& row : rows)
            {
                found = static_cast<std::int64_t>(row.siteId);
                existing_static = std::string{row.receiverStatic};
                existing_types = std::string{row.receiverTypes};
                existing_external =
                    static_cast<std::int64_t>(row.calleeExternal) != 0;
            }
        }
        if (ins_res.affected_rows == 0 && found != 0)
        {
            if (existing_external != w.callee_external)
            {
                auto& ext = std::get<SITE_UPDATE_EXTERNAL>(*impl_->st_);
                ext.parameters.siteId = found;
                ext.parameters.calleeExternal = w.callee_external ? 1 : 0;
                impl_->run(ext);
            }
            if (w.is_virtual && !w.receiver_static.empty()
                && w.receiver_static != "[]")
            {
                merge_call_site_static_types_(
                    found,
                    existing_static,
                    existing_types,
                    w.receiver_static);
            }
        }
        return found;
    }

    auto GraphStorePayload::all_call_sites() -> std::vector<CallSiteRow>
    {
        const tab::CallSites     cs{};
        std::vector<CallSiteRow> out;
        auto                     rows = impl_->run(
            sqlpp::select(sqlpp::all_of(cs))
                .from(cs)
                .order_by(
                    cs.callerId.asc(),
                    cs.fileId.asc(),
                    cs.line.asc(),
                    cs.col.asc(),
                    cs.calleeKey.asc(),
                    cs.isVirtual.asc(),
                    cs.indirect.asc()));
        for (const auto& row : rows)
        {
            CallSiteRow r = to_call_site_row(row);
            r.arg_targets = std::string{row.argTargets};
            r.callee_usr = std::string{row.calleeUsr};
            r.callee_expr = std::string{row.calleeExpr};
            r.callee_param = static_cast<int>(row.calleeParam);
            out.push_back(std::move(r));
        }
        return out;
    }

    auto GraphStorePayload::load_call_sites_analysis()
        -> std::vector<CallSiteRow>
    {
        const tab::CallSites     cs{};
        std::vector<CallSiteRow> out;
        auto                     rows = impl_->run(
            sqlpp::select(
                cs.siteId,
                cs.callerId,
                cs.calleeId,
                cs.calleeKey,
                cs.calleeName,
                cs.calleeNs,
                cs.calleeParent,
                cs.calleeSig,
                cs.calleeConst,
                cs.methodId,
                cs.methodKey,
                cs.isVirtual,
                cs.qualified,
                cs.indirect,
                cs.receiverName,
                cs.receiverIsThis,
                cs.receiverOwnerKey,
                cs.staticTypeId,
                cs.fileId,
                cs.line,
                cs.col,
                cs.argTypes,
                cs.argVars,
                cs.argCallKeys,
                cs.receiverTypes,
                cs.receiverStatic,
                cs.calleeResolved,
                cs.resolved,
                cs.confidence,
                cs.candidates,
                cs.fallbackReason,
                cs.calleeExternal)
                .from(cs)
                .order_by(
                    cs.callerId.asc(),
                    cs.fileId.asc(),
                    cs.line.asc(),
                    cs.col.asc(),
                    cs.calleeKey.asc(),
                    cs.isVirtual.asc(),
                    cs.indirect.asc()));
        for (const auto& row : rows)
        {
            out.push_back(to_call_site_row(row));
        }
        return out;
    }

    void GraphStorePayload::refresh_call_site(const CallSiteRow& row)
    {
        auto& upd = std::get<SITE_REFRESH>(*impl_->st_);
        upd.parameters.siteId = row.id;
        upd.parameters.calleeId = row.callee_id;
        upd.parameters.methodId = row.method_id;
        upd.parameters.methodKey = to_string_param(row.method_key);
        upd.parameters.staticTypeId = row.static_type_id;
        upd.parameters.receiverTypes = to_string_param(row.receiver_types);
        upd.parameters.calleeResolved = row.callee_resolved ? 1 : 0;
        upd.parameters.resolved = row.resolved ? 1 : 0;
        upd.parameters.confidence = row.confidence;
        upd.parameters.candidates = to_string_param(row.candidates);
        upd.parameters.fallbackReason = to_string_param(row.fallback_reason);
        impl_->run(upd);
    }

    void GraphStorePayload::erase_edges_of_type(EdgeType type)
    {
        auto& del = std::get<EDGE_DELETE_TYPE>(*impl_->st_);
        del.parameters.typeId = to_id(type);
        impl_->run(del);
    }

    void GraphStorePayload::erase_vd_edges_of_file(FileId file)
    {
        auto& del = std::get<EDGE_DELETE_VD_FILE>(*impl_->st_);
        del.parameters.typeId = to_id(EdgeType::VirtualDispatch);
        del.parameters.siteFileId = file;
        impl_->run(del);
    }

    void GraphStorePayload::erase_vd_edges_of_site(
        SymId  caller,
        FileId site_file,
        int    site_line)
    {
        auto& del = std::get<EDGE_DELETE_VD_SITE>(*impl_->st_);
        del.parameters.typeId = to_id(EdgeType::VirtualDispatch);
        del.parameters.srcId = caller;
        del.parameters.siteFileId = site_file;
        del.parameters.siteLine = site_line;
        impl_->run(del);
    }

    void GraphStorePayload::upsert_analysis_slot(const AnalysisSlotWrite& w)
    {
        const TypeSetBytes bytes = encode_type_set(w.type_ids);
        auto&              ins = std::get<SLOT_INSERT>(*impl_->st_);
        ins.parameters.ownerKeyId = w.id.owner;
        ins.parameters.varId = w.id.var;
        set_blob_param(ins.parameters.typeSet, bytes);
        ins.parameters.confidence = w.confidence;
        ins.parameters.source = w.source;
        ins.parameters.reason = to_string_param(w.reason);
        ins.parameters.truncated = w.truncated ? 1 : 0;
        ins.parameters.ver = w.ver;
        ins.parameters.aliasOwnerId = w.alias_src.owner;
        ins.parameters.aliasVarId = w.alias_src.var;
        ins.parameters.retOwnerId = w.ret_src.owner;
        ins.parameters.retVarId = w.ret_src.var;
        if (impl_->run(ins).affected_rows != 0)
        {
            return;
        }
        auto& upd = std::get<SLOT_UPDATE>(*impl_->st_);
        upd.parameters.ownerKeyId = w.id.owner;
        upd.parameters.varId = w.id.var;
        set_blob_param(upd.parameters.typeSet, bytes);
        upd.parameters.confidence = w.confidence;
        upd.parameters.source = w.source;
        upd.parameters.reason = to_string_param(w.reason);
        upd.parameters.truncated = w.truncated ? 1 : 0;
        upd.parameters.ver = w.ver;
        upd.parameters.aliasOwnerId = w.alias_src.owner;
        upd.parameters.aliasVarId = w.alias_src.var;
        upd.parameters.retOwnerId = w.ret_src.owner;
        upd.parameters.retVarId = w.ret_src.var;
        impl_->run(upd);
    }

    auto GraphStorePayload::all_analysis_slots() -> std::vector<AnalysisSlotRow>
    {
        auto& sel = std::get<SLOT_SELECT_ALL>(*impl_->st_);
        std::vector<AnalysisSlotRow> out;
        auto                         rows = impl_->run(sel);
        for (const auto& row : rows)
        {
            AnalysisSlotRow r;
            r.id = SlotId{
                static_cast<StrId>(row.ownerKeyId),
                static_cast<StrId>(row.varId)};
            r.type_ids =
                decode_type_set({row.typeSet.data(), row.typeSet.size()});
            r.confidence = static_cast<int>(row.confidence);
            r.source = static_cast<int>(row.source);
            r.reason = std::string{row.reason};
            r.truncated = static_cast<std::int64_t>(row.truncated) != 0;
            r.ver = static_cast<int>(row.ver);
            r.alias_src = SlotId{
                static_cast<StrId>(row.aliasOwnerId),
                static_cast<StrId>(row.aliasVarId)};
            r.ret_src = SlotId{
                static_cast<StrId>(row.retOwnerId),
                static_cast<StrId>(row.retVarId)};
            out.push_back(std::move(r));
        }
        return out;
    }

    void GraphStorePayload::erase_analysis_slots_all()
    {
        impl_->run(std::get<SLOT_DELETE_ALL>(*impl_->st_));
    }

    void GraphStorePayload::erase_analysis_slot(SlotId id)
    {
        auto& del = std::get<SLOT_DELETE_KEY>(*impl_->st_);
        del.parameters.ownerKeyId = id.owner;
        del.parameters.varId = id.var;
        impl_->run(del);
    }

    void GraphStorePayload::upsert_passthrough_wrapper(
        const PassthroughWrapperWrite& w)
    {
        auto& ins = std::get<PTW_INSERT>(*impl_->st_);
        ins.parameters.wrapperKey = to_string_param(w.wrapper_key);
        ins.parameters.getterKey = to_string_param(w.getter_key);
        ins.parameters.getterName = to_string_param(w.getter_name);
        ins.parameters.fileId = static_cast<std::int64_t>(w.file_id);
        ins.parameters.line = w.line;
        ins.parameters.argIndex = w.arg_index;
        // on_conflict do nothing：同 (wrapper, getter) 重复登记幂等，登记
        // 字段在定义处一次定型（结构事实），无 update 分支需求。
        impl_->run(ins);
    }

    auto GraphStorePayload::all_passthrough_wrappers()
        -> std::vector<PassthroughWrapperRow>
    {
        auto& sel = std::get<PTW_SELECT_ALL>(*impl_->st_);
        std::vector<PassthroughWrapperRow> out;
        auto                               rows = impl_->run(sel);
        for (const auto& row : rows)
        {
            PassthroughWrapperRow r;
            r.wrapper_key = std::string{row.wrapperKey};
            r.getter_key = std::string{row.getterKey};
            r.getter_name = std::string{row.getterName};
            r.file_id = static_cast<std::int64_t>(row.fileId);
            r.line = static_cast<int>(row.line);
            r.arg_index = static_cast<int>(row.argIndex);
            out.push_back(std::move(r));
        }
        return out;
    }

    void GraphStorePayload::upsert_external_param_arg(
        const ExternalParamArgWrite& w)
    {
        auto& ins = std::get<EPA_INSERT>(*impl_->st_);
        ins.parameters.hostUsr = to_string_param(w.host_usr);
        ins.parameters.paramIndex = w.param_index;
        ins.parameters.callerKey = to_string_param(w.caller_key);
        ins.parameters.targetKey = to_string_param(w.target_key);
        ins.parameters.fileId = static_cast<std::int64_t>(w.file_id);
        ins.parameters.line = w.line;
        ins.parameters.col = w.col;
        impl_->run(ins);
    }

    auto GraphStorePayload::all_external_param_args()
        -> std::vector<ExternalParamArgRow>
    {
        auto& sel = std::get<EPA_SELECT_ALL>(*impl_->st_);
        std::vector<ExternalParamArgRow> out;
        auto                             rows = impl_->run(sel);
        for (const auto& row : rows)
        {
            ExternalParamArgRow r;
            r.host_usr = std::string{row.hostUsr};
            r.param_index = static_cast<int>(row.paramIndex);
            r.caller_key = std::string{row.callerKey};
            r.target_key = std::string{row.targetKey};
            r.file_id = static_cast<std::int64_t>(row.fileId);
            r.line = static_cast<int>(row.line);
            r.col = static_cast<int>(row.col);
            out.push_back(std::move(r));
        }
        return out;
    }

    void GraphStorePayload::upsert_external_invoke(const ExternalInvokeWrite& w)
    {
        auto& ins = std::get<EVI_INSERT>(*impl_->st_);
        ins.parameters.hostUsr = to_string_param(w.host_usr);
        ins.parameters.paramIndex = w.param_index;
        ins.parameters.fileId = static_cast<std::int64_t>(w.file_id);
        ins.parameters.line = w.line;
        ins.parameters.col = w.col;
        impl_->run(ins);
    }

    auto GraphStorePayload::all_external_invokes()
        -> std::vector<ExternalInvokeRow>
    {
        auto& sel = std::get<EVI_SELECT_ALL>(*impl_->st_);
        std::vector<ExternalInvokeRow> out;
        auto                           rows = impl_->run(sel);
        for (const auto& row : rows)
        {
            ExternalInvokeRow r;
            r.host_usr = std::string{row.hostUsr};
            r.param_index = static_cast<int>(row.paramIndex);
            r.file_id = static_cast<std::int64_t>(row.fileId);
            r.line = static_cast<int>(row.line);
            r.col = static_cast<int>(row.col);
            out.push_back(std::move(r));
        }
        return out;
    }

    auto GraphStorePayload::capture_analysis_purge(
        FileId                 file,
        std::span<const StrId> fresh_unique_key_ids) -> PurgeCapture
    {
        PurgeCapture out;
        {
            // 该文件线索行涉及的槽（C++ 侧去重）：行删除即槽输入变化——
            // 槽的 owner 可以属于别的文件（字段槽按使用点落行）。属主取
            // 唯一键编号，变量名取编号，都是稳定身份。
            const tab::TypeHints th{};
            const tab::Symbols   s{};
            auto                 rows = impl_->run(
                sqlpp::select(s.uniqueKeyId, th.varId)
                    .from(th.join(s).on(th.ownerId == s.symId))
                    .where(th.fileId == file));
            std::set<SlotId> seen;
            for (const auto& row : rows)
            {
                seen.emplace(
                    SlotId{
                        static_cast<StrId>(row.uniqueKeyId),
                        static_cast<StrId>(row.varId)});
            }
            out.slots.assign(seen.begin(), seen.end());
        }
        {
            // 被删站点喂过的被调方：其形参槽多在别的文件里（行不在本文件，
            // 不会被整槽剔除），要靠这份清单当“被删行下游”的种子重算。直连
            // 站点的键列恒为空串（插入时未解析，目标编号由传播回填），所以
            // 既收直接写了键文本的行，也按回填的目标编号反查唯一键。
            const tab::CallSites  cs{};
            const tab::Symbols    m{};
            const tab::Str        k{};
            std::set<std::string> seen;
            for (const auto& row : impl_->run(
                     sqlpp::select(cs.calleeKey)
                         .from(cs)
                         .where(cs.fileId == file and cs.calleeKey != "")))
            {
                seen.insert(std::string{row.calleeKey});
            }
            for (const auto& row : impl_->run(
                     sqlpp::select(k.s)
                         .from(cs.join(m)
                                   .on(m.symId == cs.calleeId)
                                   .join(k)
                                   .on(k.id == m.uniqueKeyId))
                         .where(cs.fileId == file)))
            {
                seen.insert(std::string{row.s});
            }
            out.callee_keys.assign(seen.begin(), seen.end());
        }
        {
            std::vector<StrId> keep{
                fresh_unique_key_ids.begin(),
                fresh_unique_key_ids.end()};
            std::ranges::sort(keep);
            const tab::Symbols s{};
            auto               rows = impl_->run(
                sqlpp::select(s.uniqueKeyId, s.nameId)
                    .from(s)
                    .where(s.fileId == file));
            for (const auto& row : rows)
            {
                const StrId key = static_cast<StrId>(row.uniqueKeyId);
                if (!std::ranges::binary_search(keep, key))
                {
                    out.doomed_keys.push_back(str_of(key));
                    out.doomed_names.push_back(
                        str_of(static_cast<StrId>(row.nameId)));
                }
            }
        }
        return out;
    }

    namespace
    {
        /** @brief
         * 把新来的静态接收者类型并入既有数组并排序去重，返回数组与是否变化。 */
        [[nodiscard]]
        auto merge_json_type_list(
            std::string_view             existing,
            std::span<const std::string> incoming)
            -> std::pair<std::vector<std::string>, bool>
        {
            std::vector<std::string> out =
                cg::util::json::parse_json_string_array(existing);
            std::ranges::sort(out);
            out.erase(std::unique(out.begin(), out.end()), out.end());
            const std::size_t before = out.size();
            for (const std::string& item : incoming)
            {
                if (!std::ranges::binary_search(
                        out.begin(),
                        out.begin() + static_cast<std::ptrdiff_t>(before),
                        item))
                {
                    out.push_back(item);
                }
            }
            if (out.size() == before)
            {
                return {std::move(out), existing.empty()};
            }
            std::ranges::sort(out);
            out.erase(std::unique(out.begin(), out.end()), out.end());
            return {std::move(out), true};
        }
    } // namespace

    void GraphStorePayload::erase_exact_call_edge(
        SymId  src,
        SymId  dst,
        FileId site_file,
        int    site_line)
    {
        const auto existing =
            find_edge_by_key_(src, dst, EdgeType::Calls, site_file, site_line);
        if (!existing.has_value())
        {
            return;
        }
        constexpr auto direct_bit =
            static_cast<std::int64_t>(edge_attrs::call_source_direct);
        constexpr auto tpl_bit = static_cast<std::int64_t>(
            edge_attrs::call_source_template_evidence);
        if ((existing->second & direct_bit) == 0)
        {
            auto& del = std::get<EDGE_DELETE_EXACT>(*impl_->st_);
            del.parameters.srcId = src;
            del.parameters.dstId = dst;
            del.parameters.typeId = to_id(EdgeType::Calls);
            del.parameters.siteFileId = site_file;
            del.parameters.siteLine = site_line;
            impl_->run(del);
            return;
        }
        if ((existing->second & tpl_bit) != 0)
        {
            update_edge_occ_and_attrs_(
                existing->first,
                0,
                existing->second & ~tpl_bit);
        }
    }

    auto GraphStorePayload::contrib_entry_of_(
        FileId           file,
        std::string_view digest) -> std::optional<std::int64_t>
    {
        auto& sel = std::get<CONTRIB_ENTRY_OF_KEY>(*impl_->st_);
        sel.parameters.fileId = file;
        sel.parameters.cmdDigest = to_string_param(digest);
        auto                        rows = impl_->run(sel);
        std::optional<std::int64_t> found;
        for (const auto& row : rows)
        {
            found = row.entryId;
        }
        return found;
    }

    auto GraphStorePayload::intern_contrib_entry_(
        FileId           file,
        std::string_view digest) -> std::int64_t
    {
        auto& ins = std::get<CONTRIB_ENTRY_INSERT>(*impl_->st_);
        ins.parameters.fileId = file;
        ins.parameters.cmdDigest = to_string_param(digest);
        const auto result = impl_->run(ins);
        if (result.affected_rows != 0)
        {
            return result.last_insert_id;
        }
        const auto found = contrib_entry_of_(file, digest);
        if (!found.has_value())
        {
            throw std::runtime_error(
                "cg.db: contrib entry row disappeared between upsert and "
                "select");
        }
        return *found;
    }

    void GraphStorePayload::merge_call_site_static_types_(
        std::int64_t     site_id,
        std::string_view existing_static,
        std::string_view existing_types,
        std::string_view incoming_static)
    {
        const std::vector<std::string> incoming =
            cg::util::json::parse_json_string_array(incoming_static);
        if (incoming.empty())
        {
            return;
        }
        const auto [merged_static, static_changed] =
            merge_json_type_list(existing_static, incoming);
        const auto [merged_types, types_changed] =
            merge_json_type_list(existing_types, incoming);
        if (!static_changed && !types_changed)
        {
            return;
        }
        auto& upd = std::get<SITE_UPDATE_STATIC>(*impl_->st_);
        upd.parameters.receiverStatic =
            cg::util::json::json_string_array(merged_static);
        upd.parameters.receiverTypes =
            cg::util::json::json_string_array(merged_types);
        upd.parameters.siteId = site_id;
        impl_->run(upd);
    }

    void GraphStorePayload::erase_template_evidence_by_entry_id_(
        std::int64_t entry_id)
    {
        exec_native_int64_(
            "DELETE FROM template_call_evidence WHERE entry_id = ?",
            entry_id);
        exec_native_int64_(
            "DELETE FROM template_seen_instances WHERE entry_id = ?",
            entry_id);
        exec_native_int64_(
            "DELETE FROM template_inst_calls WHERE entry_id = ?",
            entry_id);
    }

    auto GraphStorePayload::query_template_evidence_sites_(
        const char*  sql,
        std::int64_t key) -> std::vector<TemplateCallSite>
    {
        std::vector<TemplateCallSite> out;
        cg::db::NativeStatement       sel = prepare_native_(sql);
        static_cast<void>(sel.bind_int64(1, key));
        while (sel.step().has_row())
        {
            out.push_back(
                TemplateCallSite{
                    .src_id = sel.column_int64(0),
                    .site_file_id = sel.column_int64(1),
                    .site_line = static_cast<int>(sel.column_int64(2)),
                    .site_col = static_cast<int>(sel.column_int64(3))});
        }
        return out;
    }

    auto GraphStorePayload::template_evidence_sites_of_entry(
        FileId           file,
        std::string_view digest) -> std::vector<TemplateCallSite>
    {
        const auto entry = contrib_entry_of_(file, digest);
        if (!entry.has_value())
        {
            return {};
        }
        return query_template_evidence_sites_(
            "SELECT DISTINCT src_id, site_file_id, site_line, site_col "
            "FROM template_call_evidence WHERE entry_id = ? "
            "ORDER BY src_id, site_file_id, site_line, site_col",
            *entry);
    }

    auto GraphStorePayload::template_evidence_sites_of_file(FileId file)
        -> std::vector<TemplateCallSite>
    {
        return query_template_evidence_sites_(
            "SELECT DISTINCT e.src_id, e.site_file_id, e.site_line, e.site_col "
            "FROM template_call_evidence e "
            "JOIN contrib_entries c ON e.entry_id = c.entry_id "
            "WHERE c.file_id = ? "
            "ORDER BY e.src_id, e.site_file_id, e.site_line, e.site_col",
            file);
    }

    void GraphStorePayload::replace_template_evidence_of_entry(
        FileId                                     file,
        std::string_view                           digest,
        std::span<const TemplateCallEvidenceWrite> evs,
        std::span<const TemplateSeenInstWrite>     seen,
        std::span<const TemplateInstCallWrite>     inst_calls)
    {
        if (evs.empty() && seen.empty() && inst_calls.empty())
        {
            erase_template_evidence_of_entry(file, digest);
            return;
        }
        const std::int64_t entry = intern_contrib_entry_(file, digest);
        erase_template_evidence_by_entry_id_(entry);
        if (!evs.empty())
        {
            cg::db::NativeStatement ins = prepare_native_(
                "INSERT OR IGNORE INTO template_call_evidence"
                "(entry_id, src_id, site_file_id, site_line, site_col, "
                "dst_id, inst_display, inst_usr, callee_text, "
                "unresolved_reason, is_virtual, static_receiver_key) "
                "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
            for (const TemplateCallEvidenceWrite& w : evs)
            {
                static_cast<void>(ins.bind_int64(1, entry));
                static_cast<void>(ins.bind_int64(2, w.src_id));
                static_cast<void>(ins.bind_int64(3, w.site_file_id));
                static_cast<void>(ins.bind_int64(4, w.site_line));
                static_cast<void>(ins.bind_int64(5, w.site_col));
                static_cast<void>(ins.bind_int64(6, w.dst_id));
                static_cast<void>(ins.bind_text(7, w.inst_display));
                static_cast<void>(ins.bind_text(8, w.inst_usr));
                static_cast<void>(ins.bind_text(9, w.callee_text));
                static_cast<void>(ins.bind_text(10, w.unresolved_reason));
                static_cast<void>(ins.bind_int64(11, w.is_virtual ? 1 : 0));
                static_cast<void>(ins.bind_text(12, w.static_receiver_key));
                static_cast<void>(ins.step());
                static_cast<void>(ins.reset());
                ins.clear_bindings();
            }
        }
        if (!seen.empty())
        {
            cg::db::NativeStatement ins = prepare_native_(
                "INSERT OR IGNORE INTO template_seen_instances"
                "(entry_id, src_id, inst_display, inst_usr, truncated) "
                "VALUES(?, ?, ?, ?, ?)");
            for (const TemplateSeenInstWrite& w : seen)
            {
                static_cast<void>(ins.bind_int64(1, entry));
                static_cast<void>(ins.bind_int64(2, w.src_id));
                static_cast<void>(ins.bind_text(3, w.inst_display));
                static_cast<void>(ins.bind_text(4, w.inst_usr));
                static_cast<void>(ins.bind_int64(5, w.truncated ? 1 : 0));
                static_cast<void>(ins.step());
                static_cast<void>(ins.reset());
                ins.clear_bindings();
            }
        }
        insert_template_inst_calls_(entry, inst_calls);
    }

    void GraphStorePayload::erase_template_evidence_of_entry(
        FileId           file,
        std::string_view digest)
    {
        const auto entry = contrib_entry_of_(file, digest);
        if (!entry.has_value())
        {
            return;
        }
        erase_template_evidence_by_entry_id_(*entry);
    }

    void GraphStorePayload::erase_template_evidence_of_file(FileId file)
    {
        exec_native_int64_(
            "DELETE FROM template_call_evidence WHERE entry_id IN "
            "(SELECT entry_id FROM contrib_entries WHERE file_id = ?)",
            file);
        exec_native_int64_(
            "DELETE FROM template_seen_instances WHERE entry_id IN "
            "(SELECT entry_id FROM contrib_entries WHERE file_id = ?)",
            file);
        exec_native_int64_(
            "DELETE FROM template_inst_calls WHERE entry_id IN "
            "(SELECT entry_id FROM contrib_entries WHERE file_id = ?)",
            file);
    }

    auto GraphStorePayload::template_evidence_targets_of_sites(
        std::span<const TemplateCallSite> sites)
        -> std::unordered_map<
            TemplateCallSite,
            std::vector<SymId>,
            TemplateCallSiteHash>
    {
        std::unordered_map<
            TemplateCallSite,
            std::vector<SymId>,
            TemplateCallSiteHash>
            out;
        for_each_site_stmt_(
            "SELECT DISTINCT dst_id FROM template_call_evidence "
            "WHERE src_id = ? AND site_file_id = ? AND site_line = ? "
            "AND site_col = ? AND is_virtual = 0 ORDER BY dst_id",
            sites,
            [&](cg::db::NativeStatement& sel, const TemplateCallSite& s)
            {
                std::vector<SymId> dsts;
                while (sel.step().has_row())
                {
                    dsts.push_back(sel.column_int64(0));
                }
                if (!dsts.empty())
                {
                    out.emplace(s, std::move(dsts));
                }
            });
        return out;
    }

    auto GraphStorePayload::template_evidence_line_has_target(
        SymId  src,
        FileId site_file,
        int    site_line,
        SymId  dst) -> bool
    {
        cg::db::NativeStatement sel = prepare_native_(
            "SELECT 1 FROM template_call_evidence "
            "WHERE src_id = ? AND site_file_id = ? AND site_line = ? "
            "AND dst_id = ? AND is_virtual = 0 LIMIT 1");
        static_cast<void>(sel.bind_int64(1, src));
        static_cast<void>(sel.bind_int64(2, site_file));
        static_cast<void>(sel.bind_int64(3, site_line));
        static_cast<void>(sel.bind_int64(4, dst));
        return sel.step().has_row();
    }

    auto GraphStorePayload::template_seen_instances_of(SymId src_id)
        -> std::vector<TemplateSeenInstRow>
    {
        std::vector<TemplateSeenInstRow> out;
        cg::db::NativeStatement          sel = prepare_native_(
            "SELECT inst_display, inst_usr, MIN(truncated) "
            "FROM template_seen_instances WHERE src_id = ? "
            "GROUP BY inst_usr ORDER BY inst_display, inst_usr");
        static_cast<void>(sel.bind_int64(1, src_id));
        while (sel.step().has_row())
        {
            out.push_back(
                TemplateSeenInstRow{
                    .src_id = src_id,
                    .inst_display = std::string{sel.column_text(0)},
                    .inst_usr = std::string{sel.column_text(1)},
                    .truncated = sel.column_int64(2) != 0});
        }
        return out;
    }

} // namespace cg::db::store_detail
