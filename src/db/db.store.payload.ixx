/**
 * @module cg.db.store.payload
 *
 * @brief 图存储门面分层继承链的分析载荷层 GraphStorePayload：调用点、槽终态、透
 *        传包装、实例桥三表的写入与读取，以及清除前捕获。
 *
 * @internal
 * 图存储门面 cg.db.store 家族的单元。继承 cg.db.store.typehints。成员函数体与拆
 * 分前一字不改，只是类外定义的限定名从门面改成这一层。
 */
export module cg.db.store.payload;

import std;
import sqlpp23.core;
import sqlpp23.sqlite3;
import cg.db.schema;
import cg.db.tables;
import cg.db.typeset;
export import cg.db.store.typehints;

namespace cg::db::store_detail
{
    /**
     * @brief 图存储门面的分析载荷层：调用点、槽终态、透传包装、实例桥三表的写入
     *        与读取，以及清除前捕获。
     *
     * @internal
     * 分层继承链的一层：链头 GraphStoreBase 在 cg.db.store.base，门面
     * GraphStore 在 cg.db.store。本层继承 GraphStoreTypeHints，只放成员函数，调
     * 用只能从上层到下层；函数体与拆分前一字不改，只是类外定义的限定名从门面改
     * 成这一层的类名。
     */
    export class GraphStorePayload : public GraphStoreTypeHints
    {
    public:
        using GraphStoreTypeHints::GraphStoreTypeHints;

        /**
         * @brief 写入一条调用点并返回 site_id；同一唯一键重复写返回既有 id
         *        （本批与历史行的身份一致）。
         */
        auto upsert_call_site(const CallSiteWrite& w) -> std::int64_t;
        /** @brief 整表读取调用点（传播与 dispatch 输入），确定性顺序。 */
        [[nodiscard]]
        auto all_call_sites() -> std::vector<CallSiteRow>;
        /**
         * @brief 传播装载的列裁剪读取（all_call_sites 的投影形）。
         *
         * @internal 固定点装载与写回比对不消费 callee_usr/callee_expr/
         *           callee_param/arg_targets（间接消费走专用投影查询
         *           indirect_site_rows/arg_target_rows，不经本行）——裁掉
         *           四列。未选字段保持默认值；顺序与全表读逐字节一致。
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
        impl_->run(ins);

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
        {
            auto rows = impl_->run(sel);
            for (const auto& row : rows)
            {
                found = static_cast<std::int64_t>(row.siteId);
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
                cs.fallbackReason)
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
            const tab::CallSites cs{};
            auto                 rows = impl_->run(
                sqlpp::select(cs.calleeKey)
                    .from(cs)
                    .where(cs.fileId == file and cs.calleeKey != ""));
            std::set<std::string> seen;
            for (const auto& row : rows)
            {
                seen.insert(std::string{row.calleeKey});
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

} // namespace cg::db::store_detail
