/**
 * @module cg.graph.build.commitanalysis
 *
 * @brief 索引器的分析提交层：逐 TU 分析载荷发射、槽位分析发射、
 *        import 行写入、失败记录结算。
 *
 * @internal 继承链的一层：继承 cg.graph.build.commitsymbols，对外只有
 *           cg.graph.build 的 Indexer。
 */
export module cg.graph.build.commitanalysis;

import std;
import cg.util;
import cg.util.cstd;
import cg.db.schema;
import cg.db.store;
import cg.clang.compile_db.model;
import cg.extract.model;
import cg.analysis.model;
import cg.graph.waveflush;
import cg.graph.build.files;
import cg.graph.build.digest;
import cg.graph.build.diagnostics;
import cg.graph.build.commitsymbols;

export namespace cg::graph
{
    /**
     * @brief 索引器的分析提交层：逐 TU 分析载荷发射、槽位分析发射、
     *        import 行写入、失败记录结算。
     */
    class IndexerCommitAnalysis : public IndexerCommitSymbols
    {
    public:
        using IndexerCommitSymbols::IndexerCommitSymbols;

    protected:
        /**
         * @brief 逐条目的回调形参证据刷库：先按退役、全败与盘缺清旧行，再对
         *        本批每个成功条目整批替换（先删该条目旧行再插新行）。
         *
         * @internal 同一头文件被多个读者看到时，每个条目的证据各记在各自
         *           主文件与命令摘要下；关波与开波两条提交路径的 TU 视图都
         *           带分析产物，此函数只消费统一视图，不依赖波式槽。证据行
         *           的 file_id 是证据站点所在文件（通常是头文件），entry_id
         *           是产生它的编译条目；符号死亡由 owner_id 外键级联。
         */
        void emit_callback_param_evidence_(
            CommitState& st,
            BatchViews&  views,
            PhaseAOut&   phase_a,
            FileIdCtx&   reg,
            LeaseBeat&   beat)
        {
            std::vector<cg::db::FileId>        tu_fids(views.tu_views.size());
            std::unordered_set<cg::db::FileId> emitted_fids;
            for (std::size_t i = 0; i < views.tu_views.size(); ++i)
            {
                lease_beat_(beat);
                const TuView& tu = views.tu_views[i];
                // 主文件编号一律经 file_id_of_ 现取：TU 视图在提交前复核
                // 之前构建，视图里的 fid 可能已被并发写者清扫（复活补丁只
                // 修 plans/jobs/batch/账本，不回填视图）；死编号写
                // contrib_entries 触发外键失败会整笔回滚提交。
                tu_fids[i] = file_id_of_(reg, st, tu.cmd->file);
                emitted_fids.insert(tu_fids[i]);
            }
            for (const auto& [fid, digest] :
                 st.retirements.retired_fingerprints)
            {
                store_.erase_callback_param_evidence_of_entry(fid, digest);
            }
            for (const cg::db::FileId fid :
                 stale_evidence_files_(st, emitted_fids))
            {
                store_.erase_callback_param_evidence_of_file(fid);
            }
            for (std::size_t i = 0; i < views.tu_views.size(); ++i)
            {
                lease_beat_(beat);
                const TuView& tu = views.tu_views[i];
                std::vector<cg::db::CallbackParamEvidenceWrite> rows;
                rows.reserve(tu.analysis->callback_param_evidence.size());
                for (const cg::analysis::CallbackParamEvidenceRec& ev :
                     tu.analysis->callback_param_evidence)
                {
                    const auto owner =
                        analysis_owner_id_(phase_a.key_id, ev.owner_key);
                    if (!owner.has_value())
                    {
                        continue;
                    }
                    rows.push_back(
                        {.owner_id = *owner,
                         .inst_usr = ev.inst_usr,
                         .param_index = ev.param_index,
                         .mode = static_cast<int>(ev.mode),
                         .file_id = file_id_of_(reg, st, ev.file),
                         .line = ev.line,
                         .col = ev.col,
                         .related_key = ev.related_key,
                         .related_param = ev.related_param,
                         .related_inst_usr = ev.related_inst_usr});
                }
                store_.replace_callback_param_evidence_of_entry(
                    tu_fids[i],
                    tu.digest,
                    rows);
            }
        }

        /**
         * @brief 逐 TU 分析载荷发射：lambda 符号、类型线索、调用点、
         *        透传包装、外部桥两表与回调形参证据。
         *
         * @internal 符号已 upsert、逐文件 purge 已跑完，故写入即为该
         *           文件的当前事实。lambda 符号（function 形态，间接
         *           调用的边目标承接）先于本 TU 的站点/边落库（边按
         *           key 查符号）。波式分解：三段重载荷已去重进全局槽，
         *           由 emit_slotted_analysis_ 独立发射，本函数在波式
         *           路径只跑槽位基建/实例桥与回调形参证据（账本 TU 视图
         *           同样有效）。
         */
        void emit_batch_analysis_(
            CommitState& st,
            BatchViews&  views,
            PhaseAOut&   phase_a,
            FileIdCtx&   reg,
            LeaseBeat&   beat)
        {
            emit_callback_param_evidence_(st, views, phase_a, reg, beat);
            std::vector<TuView>& tu_views = views.tu_views;
            for (std::size_t tv_i = 0; tv_i < tu_views.size(); ++tv_i)
            {
                const TuView& tu = tu_views[tv_i];
                lease_beat_(beat);
                if (!fb_.fb_active_)
                {
                    // lambda 符号（function 形态，间接调用的边目标承接）
                    // ——先于本 TU 的站点/边落库（边按 key 查符号）。
                    // 界外体内的 lambda（界外模板/实例桥引入的采集，如
                    // stdexec operation state 的就地 lambda）：真实坐标在
                    // name（operator()@L行:文件）里保全；symbols.file_id 是
                    // NOT NULL+FK，界外路径登记 files 会连带 fingerprints
                    // FK 违规（实测同族）——挂靠本 TU 主文件作锚。
                    for (const cg::analysis::LambdaSymRec& l :
                         tu.analysis->lambda_symbols)
                    {
                        const bool lambda_in_roots =
                            detail::path_in_roots(l.file, collect_opt_.roots);
                        const cg::db::SymId lam_id = store_.upsert_symbol(
                            {.unique_key = l.key,
                             .kind = cg::db::SymbolKind::Function,
                             .name = l.name,
                             .ns = std::string_view{},
                             .sig_hash = std::nullopt,
                             .file_id =
                                 lambda_in_roots
                                     ? file_id_of_(reg, st, l.file)
                                     : file_id_of_(reg, st, tu.cmd->file),
                             .line = l.line,
                             .col = l.col,
                             .parent_id = std::nullopt,
                             .flags = cg::db::sym_flags::external_body,
                             .param_types = std::nullopt,
                             .template_params = std::nullopt});
                        views.entry_votes.at(tv_i).votes.insert(lam_id);
                    }
                    for (const cg::analysis::TypeHintRec& hint :
                         tu.analysis->hints)
                    {
                        const auto owner =
                            analysis_owner_id_(phase_a.key_id, hint.owner_key);
                        if (!owner.has_value())
                        {
                            continue;
                        }
                        const bool declared =
                            hint.source == cg::analysis::HintSource::Declared;
                        // 类型键直接交文本：驻留成编号、排序去重、编码
                        // 字节块都在存储层做。
                        const std::vector<std::string>& types =
                            declared ? hint.static_types : hint.type_keys;
                        store_.upsert_type_hint(
                            {.owner_id = *owner,
                             .var_name = hint.var_name,
                             .file_id = file_id_of_(reg, st, hint.file),
                             .line = hint.line,
                             .col = hint.col,
                             .type_keys = types,
                             .source = static_cast<int>(hint.source),
                             .confidence = static_cast<int>(hint.confidence),
                             .fallback_reason = hint.fallback_reason,
                             .param_index = hint.param_index,
                             .related_var = hint.related_var,
                             .related_key = hint.related_key});
                    }
                    for (const cg::analysis::CallSiteRec& site :
                         tu.analysis->call_sites)
                    {
                        emit_call_site_(st, phase_a, reg, site);
                    }
                } // !fb_.fb_active_：三段重载荷已去重进全局槽，独立发射
                // 槽位基建：透传包装登记（纯登记零消费；per-file 重写
                // 语义由 file_id 外键的 purge 级联承载，upsert
                // 即当前事实）。
                for (const cg::analysis::PassthroughWrapperRec& w :
                     tu.analysis->passthrough_wrappers)
                {
                    store_.upsert_passthrough_wrapper(
                        {.wrapper_key = w.wrapper_key,
                         .getter_key = w.getter_key,
                         .getter_name = w.getter_name,
                         .file_id = file_id_of_(reg, st, w.file),
                         .line = w.line,
                         .arg_index = w.arg_index});
                }
                // 实例桥两侧行（消费 join 在本批 TU 落库完成后统一跑）。
                for (const cg::analysis::ExternalParamArgRec& a :
                     tu.analysis->external_param_args)
                {
                    store_.upsert_external_param_arg(
                        {.host_usr = a.host_usr,
                         .param_index = a.param_index,
                         .caller_key = a.caller_key,
                         .target_key = a.target_key,
                         .file_id = bridge_site_fid_(st, reg, a.file),
                         .line = a.line,
                         .col = a.col});
                }
                for (const cg::analysis::ExternalInvokeRec& v :
                     tu.analysis->external_invokes)
                {
                    store_.upsert_external_invoke(
                        {.host_usr = v.host_usr,
                         .param_index = v.param_index,
                         .file_id = bridge_site_fid_(st, reg, v.file),
                         .line = v.line,
                         .col = v.col});
                }
            }
        }

        /**
         * @brief 落库单条调用点记录（逐 TU 与波式槽位两路径共用）。
         *
         * @internal 模板实例体采集的依赖虚调用点携带目标虚方法含文件路径的
         *           真实符号唯一键（rec.callee_key），落库前优先按 by_key
         *           精确直查以隔离不同翻译单元匿名命名空间或内部链接同名虚类，
         *           仅直查未命中（如头文件声明与源文件类外定义分离的外部链接
         *           虚方法）时回退到符号索引解析；最终将库中权威 unique_key
         *           写进 call_sites.callee_key，目标未索引时跳过以与证据表保持
         *           一致。普通调用点维持 callee_key 为空串的既有语义。
         */
        void emit_call_site_(
            CommitState&                     st,
            PhaseAOut&                       phase_a,
            FileIdCtx&                       reg,
            const cg::analysis::CallSiteRec& site)
        {
            const auto caller =
                analysis_owner_id_(phase_a.key_id, site.caller_key);
            if (!caller.has_value())
            {
                return;
            }
            std::string persisted_callee_key;
            if (!site.callee_key.empty())
            {
                std::optional<cg::db::SymId> resolved_id =
                    syms_.sym_index_.by_key(site.callee_key);
                if (!resolved_id.has_value()
                    || !store_.symbol_exists(*resolved_id))
                {
                    resolved_id.reset();
                    const cg::extract::CalleeMeta meta{
                        .name = site.callee.name,
                        .ns = site.callee.ns,
                        .parent = site.callee.parent,
                        .sig_hash = site.callee.sig_hash,
                        .const_method = site.callee.const_method,
                        .kind = cg::extract::SymKind::Method};
                    const auto hit = syms_.sym_index_.resolve(
                        meta,
                        cg::extract::EdgeKind::Calls,
                        nullptr);
                    if (hit.id.has_value())
                    {
                        resolved_id = hit.id;
                    }
                }
                if (!resolved_id.has_value())
                {
                    return;
                }
                const auto row = store_.symbol_row(*resolved_id);
                if (!row.has_value() || row->unique_key.empty())
                {
                    return;
                }
                persisted_callee_key = std::move(row->unique_key);
            }
            std::vector<std::string> static_types = site.static_receiver_types;
            std::ranges::sort(static_types);
            static_types.erase(
                std::unique(static_types.begin(), static_types.end()),
                static_types.end());
            const std::string static_json =
                cg::analysis::json_string_array(static_types);
            const std::string args_json =
                cg::analysis::json_string_array_2d(site.arg_types);
            const std::string arg_vars_json =
                cg::analysis::json_string_array(site.arg_vars);
            const std::string arg_keys_json =
                cg::analysis::json_string_array(site.arg_call_keys);
            const std::string targets_json =
                cg::analysis::json_string_array(site.arg_targets);
            store_.upsert_call_site(
                {.caller_id = *caller,
                 .callee_id = std::nullopt,
                 .callee_key = persisted_callee_key,
                 .callee_name = site.callee.name,
                 .callee_ns = site.callee.ns,
                 .callee_parent = site.callee.parent,
                 .callee_sig = site.callee.sig_hash,
                 .callee_const = site.callee.const_method,
                 .method_id = std::nullopt,
                 .method_key = std::string_view{},
                 .is_virtual = site.is_virtual,
                 .qualified = site.qualified,
                 .indirect = site.indirect,
                 .receiver_name = site.receiver_name,
                 .receiver_is_this = site.receiver_is_this,
                 .receiver_owner_key = site.receiver_owner_key,
                 .file_id = file_id_of_(reg, st, site.file),
                 .line = site.line,
                 .col = site.col,
                 .arg_types = args_json,
                 .arg_vars = arg_vars_json,
                 .arg_call_keys = arg_keys_json,
                 .arg_targets = targets_json,
                 .receiver_types = static_json,
                 .receiver_static = static_json,
                 .callee_resolved = false,
                 .resolved = false,
                 .confidence = 3,
                 .candidates = std::string_view{},
                 .fallback_reason = std::string_view{},
                 .callee_usr = site.callee_usr,
                 .callee_expr = site.callee_expr,
                 .callee_param = site.callee_param,
                 .callee_external = site.callee_external});
        }

        /**
         * @brief 外部桥两表的站点 file_id：界内取登记 id，界外写 0。
         *
         * @internal 界外（界外头体内的 invoke/级联转发站点）不把路径
         *           登记进 files（files 语义=收录文件集；登记会连带
         *           fingerprints FK 违规）。schema v16 两表 file_id 已
         *           无 FK。
         */
        [[nodiscard]]
        auto bridge_site_fid_(
            CommitState&       st,
            FileIdCtx&         reg,
            const std::string& path) -> cg::db::FileId
        {
            return detail::path_in_roots(path, collect_opt_.roots)
                       ? file_id_of_(reg, st, path)
                       : cg::db::FileId{0};
        }

        /**
         * @brief 波式分解的三段重载荷槽发射（lambda/线索/站点，全局槽
         *        首现序=首插序）。
         *
         * @internal 仅波式路径调用。三表各自独立，跨表交错不影响
         *           rowid。lambda 末写胜出、锚定取末次出现 TU 的账本
         *           条目（fid 修补联动）；线索/站点首写胜出。
         */
        void emit_slotted_analysis_(
            CommitState& st,
            BatchViews&  views,
            PhaseAOut&   phase_a,
            FileIdCtx&   reg,
            LeaseBeat&   beat)
        {
            for (const detail::WaveFlush::FlushLamSlot& ls : fb_.fb_lams_)
            {
                lease_beat_(beat);
                const cg::analysis::LambdaSymRec&       l = ls.rec;
                const detail::WaveFlush::FlushLedgerTu& anchor =
                    fb_.fb_ledger_[ls.tu];
                const bool lambda_in_roots =
                    detail::path_in_roots(l.file, collect_opt_.roots);
                const cg::db::SymId lam_id = store_.upsert_symbol(
                    {.unique_key = l.key,
                     .kind = cg::db::SymbolKind::Function,
                     .name = l.name,
                     .ns = std::string_view{},
                     .sig_hash = std::nullopt,
                     .file_id =
                         lambda_in_roots
                             ? file_id_of_(reg, st, l.file)
                             : (anchor.fid != 0
                                    ? anchor.fid
                                    : file_id_of_(reg, st, anchor.cmd->file)),
                     .line = l.line,
                     .col = l.col,
                     .parent_id = std::nullopt,
                     .flags = cg::db::sym_flags::external_body,
                     .param_types = std::nullopt,
                     .template_params = std::nullopt});
                views.entry_votes.at(ls.tu).votes.insert(lam_id);
            }
            for (const cg::analysis::TypeHintRec& hint : fb_.fb_hints_)
            {
                lease_beat_(beat);
                const auto owner =
                    analysis_owner_id_(phase_a.key_id, hint.owner_key);
                if (!owner.has_value())
                {
                    continue;
                }
                const bool declared =
                    hint.source == cg::analysis::HintSource::Declared;
                // 类型键直接交文本：驻留成编号、排序去重、编码字节块都
                // 在存储层做。
                const std::vector<std::string>& types =
                    declared ? hint.static_types : hint.type_keys;
                store_.upsert_type_hint(
                    {.owner_id = *owner,
                     .var_name = hint.var_name,
                     .file_id = file_id_of_(reg, st, hint.file),
                     .line = hint.line,
                     .col = hint.col,
                     .type_keys = types,
                     .source = static_cast<int>(hint.source),
                     .confidence = static_cast<int>(hint.confidence),
                     .fallback_reason = hint.fallback_reason,
                     .param_index = hint.param_index,
                     .related_var = hint.related_var,
                     .related_key = hint.related_key});
            }
            for (const cg::analysis::CallSiteRec& site : fb_.fb_sites_)
            {
                lease_beat_(beat);
                emit_call_site_(st, phase_a, reg, site);
            }
        }

        /**
         * @brief imports 行写回：成功 TU 记 overlay_imports，失败 TU 记
         *        scan_imports（两路均 line=0）。
         */
        void upsert_import_rows_(CommitState& st, FileIdCtx& reg)
        {
            std::vector<StaleTu>&  jobs = st.jobs;
            std::vector<TuResult>& results = st.results;
            for (std::size_t i = 0; i < jobs.size(); ++i)
            {
                if (results[i].failure.empty())
                {
                    for (const std::string& name : jobs[i].cmd->overlay_imports)
                    {
                        const cg::db::FileId fid =
                            jobs[i].fid != 0
                                ? jobs[i].fid
                                : file_id_of_(reg, st, jobs[i].cmd->file);
                        store_.upsert_import(
                            {.file = fid, .module_name = name, .line = 0});
                    }
                    continue;
                }
                if (jobs[i].cmd->scan_imports.empty())
                {
                    continue;
                }
                const cg::db::FileId fid =
                    jobs[i].fid != 0 ? jobs[i].fid
                                     : file_id_of_(reg, st, jobs[i].cmd->file);
                for (const std::string& name : jobs[i].cmd->scan_imports)
                {
                    store_.upsert_import(
                        {.file = fid, .module_name = name, .line = 0});
                }
            }
        }

        /**
         * @brief 失败条目生命周期与盘缺条目清除：成功 job 删除自己的
         *        失败记录；失败 job 写下"本次失败时的世界状态"；盘缺
         *        条目整文件清除并标记 Failed。
         *
         * @internal 失败快照含内容哈希、引擎、feed、根集、依赖闭包、
         *           瞬时退避；failure_skip 条目不动记录。盘缺条目与
         *           全败同族：整文件撤票+归零仲裁候选；盘缺主文件绝不
         *           携带失败记录——文件重新出现时必须重试（失败记录会
         *           把同一字节判成"世界未变"，而其符号已在缺失时被清
         *           除）。
         */
        void settle_failure_records_(
            CommitState&                        st,
            BatchViews&                         views,
            FileIdCtx&                          reg,
            LeaseBeat&                          beat,
            const std::string&                  now,
            std::unordered_set<cg::db::FileId>& missing_fids)
        {
            std::vector<StaleTu>&                       jobs = st.jobs;
            std::vector<TuResult>&                      results = st.results;
            const cg::util::StringMap<cg::db::FileRow>& row_by_path =
                st.row_by_path;
            const std::unordered_map<
                cg::db::FileId,
                std::vector<cg::db::FileId>>&                      fwd = st.fwd;
            const std::unordered_map<cg::db::FileId, std::string>& path_of =
                st.path_of;
            const std::unordered_map<
                cg::db::FileId,
                std::vector<cg::db::FailureRow>>& fail_by_file =
                st.fail_by_file;
            std::vector<MainPlan>& plans = st.plans;
            const std::map<std::pair<std::string, std::string>, std::size_t>&
                                               dedup = st.dedup;
            const std::string&                 roots_digest = st.roots_digest;
            std::unordered_set<cg::db::SymId>& retracted_votes =
                views.retracted_votes;
            for (std::size_t i = 0; i < jobs.size(); ++i)
            {
                lease_beat_(beat);
                const cg::db::FileId fid =
                    jobs[i].fid != 0 ? jobs[i].fid
                                     : file_id_of_(reg, st, jobs[i].cmd->file);
                if (results[i].failure.empty())
                {
                    store_.erase_failure(fid, jobs[i].digest);
                    continue;
                }
                cg::db::FailureRow failure;
                failure.file_id = fid;
                failure.cmd_digest = jobs[i].digest;
                failure.content_hash = jobs[i].hash;
                failure.mtime_ns = jobs[i].mtime_ns;
                failure.size = static_cast<std::int64_t>(jobs[i].size);
                // 池运行后引擎必已加载：这里取真实记号（首次运行时
                // run() 开头的 engine_token 可能还是空串）。
                failure.engine_token = detail::engine_token_now();
                failure.feed_digest = detail::feed_digest_of(*jobs[i].cmd);
                failure.roots_digest = roots_digest;
                failure.failure_class =
                    std::string{detail::failure_class_of(results[i].failure)};
                failure.failure_text = results[i].failure;
                std::string deps;
                if (fid != 0)
                {
                    // 失败 TU 的 includes 行（旧成功运行时记录的）即将
                    // 被清除；把其传递闭包连同 stat 身份冻结在失败
                    // 记录里，下一次运行据此判断依赖是否变化。
                    std::unordered_set<cg::db::FileId> seen;
                    std::vector<cg::db::FileId>        queue{fid};
                    // 模块 TU 的 BMI 级补充观察集：命令侧注记的模块依赖源
                    // （BMI
                    // 生产失败语境）与解析诊断定位的文件（含头文件）。 BMI
                    // 生产失败的 TU 从未成功解析、库内没有它的 includes
                    // 行，上面的闭包走查对其一无所获——世界快照只能由这两路
                    // 补给。已知文件身份的条目同时入队，让走查顺带展开它们
                    // 自己的包含链（其他 TU 的 includes 行里已有该图）。
                    std::vector<std::string> extra_deps;
                    if (cg::clang::is_module_tu(*jobs[i].cmd))
                    {
                        extra_deps = jobs[i].cmd->bmi_failure_deps;
                        for (const std::string& blamed :
                             results[i].failure_files)
                        {
                            extra_deps.push_back(blamed);
                        }
                        std::ranges::sort(extra_deps);
                        auto [keep, last] = std::ranges::unique(extra_deps);
                        extra_deps.erase(keep, last);
                    }
                    cg::util::StringViewSet encoded;
                    for (const std::string& extra : extra_deps)
                    {
                        if (const auto row = row_by_path.find(extra);
                            row != row_by_path.end()
                            && seen.insert(row->second.id).second)
                        {
                            queue.push_back(row->second.id);
                        }
                    }
                    std::size_t emitted = 0;
                    while (!queue.empty() && emitted < 4096)
                    {
                        const cg::db::FileId f = queue.back();
                        queue.pop_back();
                        const auto it = fwd.find(f);
                        if (it == fwd.end())
                        {
                            continue;
                        }
                        for (const cg::db::FileId target : it->second)
                        {
                            if (!seen.insert(target).second)
                            {
                                continue;
                            }
                            queue.push_back(target);
                            if (const auto pit = path_of.find(target);
                                pit != path_of.end())
                            {
                                detail::encode_dep(
                                    deps,
                                    pit->second,
                                    detail::stat_file(pit->second));
                                encoded.insert(std::string_view{pit->second});
                                ++emitted;
                            }
                        }
                    }
                    for (const std::string& extra : extra_deps)
                    {
                        if (encoded.insert(std::string_view{extra}).second)
                        {
                            detail::encode_dep(
                                deps,
                                extra,
                                detail::stat_file(extra));
                        }
                    }
                }
                const cg::db::FailureRow* prior_failure = nullptr;
                if (const auto fit = fail_by_file.find(fid);
                    fit != fail_by_file.end())
                {
                    for (const cg::db::FailureRow& prior : fit->second)
                    {
                        if (prior.cmd_digest == jobs[i].digest)
                        {
                            prior_failure = &prior;
                            break;
                        }
                    }
                }
                // 合并而非覆盖：本次依赖闭包通常为空（失败 TU 的
                // includes 已在上一次失败时清除），空快照会抹掉重试
                // 所需的依赖身份，让后续修复的头文件再也触发不了重试。
                failure.deps_json =
                    prior_failure != nullptr
                        ? detail::merge_deps(prior_failure->deps_json, deps)
                        : std::move(deps);
                std::int64_t attempts = 1;
                std::string  first_failed_at = now;
                if (prior_failure != nullptr)
                {
                    attempts = prior_failure->attempts + 1;
                    if (!prior_failure->first_failed_at.empty())
                    {
                        first_failed_at = prior_failure->first_failed_at;
                    }
                }
                failure.attempts = attempts;
                failure.first_failed_at = std::move(first_failed_at);
                failure.last_failed_at = now;
                failure.retry_after =
                    detail::is_transient_failure_class(failure.failure_class)
                        ? cg::util::cstd::epoch_ms()
                              + detail::retry_delay_ms(attempts)
                        : 0;
                store_.set_failure(failure);
            }
            for (std::size_t i = 0; i < plans.size(); ++i)
            {
                const MainPlan& p = plans[i];
                if (dedup.at(std::pair{p.cmd->file, p.digest}) != i)
                {
                    continue; // 重复条目只处理首个（同族守卫）
                }
                if (p.missing)
                {
                    const cg::db::FileId fid =
                        p.fid != 0 ? p.fid : file_id_of_(reg, st, p.cmd->file);
                    missing_fids.insert(fid);
                    // 盘缺条目与全败同族：整文件撤票+归零仲裁候选。
                    retract_votes_into_(
                        store_.retract_file_contributions(fid),
                        retracted_votes);
                    incr_.capture_analysis_purge_(
                        store_,
                        opt_.dispatch,
                        fid,
                        std::span<const cg::db::StrId>{});
                    store_.purge_file(fid);
                    store_.set_file_status(
                        fid,
                        cg::util::ParseStatus::Failed,
                        1,
                        "file not found on disk",
                        std::nullopt);
                    store_.clear_file_hash(fid);
                    // 盘缺主文件绝不携带失败记录：文件重新出现时
                    // 必须重试（失败记录会把同一字节判成"世界未变"，
                    // 而其符号已在缺失时被清除）。
                    store_.erase_failure(fid, p.digest);
                }
            }
        }
    };
} // namespace cg::graph
