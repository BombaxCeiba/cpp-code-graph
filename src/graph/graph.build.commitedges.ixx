/**
 * @module cg.graph.build.commitedges
 *
 * @brief 索引器的边提交层：边槽喂入、边与包含写入、文件状态写入、
 *        包含覆盖重写、孤儿清扫。
 *
 * @internal 继承链的一层：继承 cg.graph.build.commitanalysis，对外只有
 *           cg.graph.build 的 Indexer。
 */
export module cg.graph.build.commitedges;

import std;
import cg.util;
import cg.util.cstd;
import cg.db;
import cg.extract;
import cg.graph.waveflush;
import cg.graph.symledger;
import cg.graph.build.model;
import cg.graph.build.files;
import cg.graph.build.digest;
import cg.graph.build.dispatchcommit;
import cg.graph.build.commitanalysis;

export namespace cg::graph
{
    /**
     * @brief 索引器的边提交层：边槽喂入、边与包含写入、文件状态写入、
     *        包含覆盖重写、孤儿清扫。
     */
    class IndexerCommitEdges : public IndexerCommitAnalysis
    {
    public:
        using IndexerCommitAnalysis::IndexerCommitAnalysis;

    protected:
        /**
         * @brief 观察者增量合并的站点放行判定：重写集/新文件之外，计数
         *        增量合并选中的目标文件也放行。
         *
         * @internal 行不清理，upsert 的冲突 bump 语义承接新增观察者的
         *           occurrences；rewrite 优先——目标若后续进了重写集，
         *           按重写语义整体重建，bump 集自然旁路。
         */
        [[nodiscard]]
        bool site_writable_(
            const BatchViews& views,
            const FileIdCtx&  reg,
            cg::db::FileId    f) const
        {
            return views.rewrite.contains(f) || reg.new_files.contains(f)
                   || hc_.bump_feed_.contains(f);
        }

        /**
         * @brief 边发射的两分支回放：波式按「账本 TU × 槽首现序」、
         *        关波逐 TU 逐边，均经 emit_edge_observation_ 收口进
         *        站点槽。
         */
        void feed_edge_slots_(
            CommitState& st,
            BatchViews&  views,
            PhaseAOut&   phase_a,
            FileIdCtx&   reg,
            LeaseBeat&   beat,
            EdgeFeed&    feed)
        {
            std::vector<RunTu>&                     batch = views.batch;
            IndexSummary&                           sum = st.sum;
            cg::util::StringViewMap<cg::db::SymId>& key_id = phase_a.key_id;
            const auto site_writable = [&](cg::db::FileId f)
            { return site_writable_(views, reg, f); };
            const auto votes_of_tu =
                [&](std::size_t t) -> std::unordered_set<cg::db::SymId>&
            { return views.entry_votes.at(t).votes; };
            const auto feed_edge = [&feed](
                                       cg::db::SymId    s,
                                       cg::db::SymId    d,
                                       cg::db::EdgeType ty,
                                       cg::db::FileId   sf,
                                       int              ln,
                                       std::uint32_t    attrs,
                                       double           conf,
                                       std::int64_t     occ)
            { feed.feed(s, d, ty, sf, ln, attrs, conf, occ); };
            if (fb_.fb_active_)
            {
                // 波式分解：按「账本 TU × 槽首现序」回放发射——与现状的
                // 全局发射序严格同构。建槽即 rowid：受限裸名的首次解析
                // 成功可能晚于其首次发射，按槽分组喂入会漂移建槽次序
                // （mid 语料实测：行集相等、行序漂移 22951 行）；每
                // （槽，TU）解析一次、以该 TU 的折叠 occurrences 一次喂
                // 入——建槽点=该组首发射，后续喂入只累加，终态与逐发射
                // 逐字节等价。
                std::vector<std::optional<std::unordered_set<cg::db::FileId>>>
                           scopes(fb_.fb_ledger_.size());
                const auto scope_of = [&](std::size_t t)
                    -> const std::unordered_set<cg::db::FileId>*
                {
                    // tu_scope 等价重建：本 TU 定义文件全集（波末从其全
                    // 部符号一次性保真采集，非槽位归属）。
                    std::optional<std::unordered_set<cg::db::FileId>>& slot =
                        scopes[t];
                    if (!slot.has_value())
                    {
                        slot.emplace();
                        for (const std::uint32_t pid :
                             fb_.fb_ledger_[t].def_paths)
                        {
                            slot->insert(
                                file_id_of_(reg, st, *fb_.fb_path_list_[pid]));
                        }
                    }
                    return &*slot;
                };
                // 每槽贡献游标：回放序（账本 TU 升序）与贡献序一致，
                // 逐槽单调推进即命中当前 TU 的贡献。
                std::vector<std::uint32_t> feed_ci(fb_.fb_edges_.size(), 0);
                for (std::size_t t = 0; t < fb_.fb_ledger_.size(); ++t)
                {
                    lease_beat_(beat);
                    for (const std::uint32_t si : fb_.fb_ledger_[t].edge_seq)
                    {
                        const detail::WaveFlush::FlushEdgeSlot& es =
                            fb_.fb_edges_[si];
                        const detail::WaveFlush::FlushEdgeContrib& c =
                            es.contribs[feed_ci[si]];
                        ++feed_ci[si];
                        emit_edge_observation_(
                            EdgeObservation{
                                .site = file_id_of_(reg, st, es.site_file),
                                .tu = t,
                                .src_key = es.src_key,
                                .dst_is_key = es.dst_is_key,
                                .dst_key = &es.dst_key,
                                .dst_meta = &es.dst_meta,
                                .kind = es.kind,
                                .site_line = es.site_line,
                                .attrs = es.attrs,
                                .emissions = c.emissions,
                                .occurrences = c.occurrences},
                            key_id,
                            sum,
                            site_writable,
                            votes_of_tu,
                            scope_of,
                            feed_edge);
                    }
                }
            }
            else
            {
                for (std::size_t t = 0; t < batch.size(); ++t)
                {
                    lease_beat_(beat);
                    // internal-linkage 串线修复：本 TU 的定义文件全集
                    // （主文件 + 本 TU 符号所处的全部头文件）。孪生裸名
                    // （跨文件同名同身份定义，即 static/匿名 ns 的逐 TU
                    // 拷贝）的解析被限定在该域内——作用域提供者按需
                    // 懒建，只在首个受限裸名出现时付一遍 O(本 TU 符号
                    // 数) 的构造。
                    std::optional<std::unordered_set<cg::db::FileId>> tu_scope;
                    const auto tu_scope_of =
                        [&tu_scope, &batch, &reg, &st, this](std::size_t tu)
                        -> const std::unordered_set<cg::db::FileId>*
                    {
                        if (!tu_scope.has_value())
                        {
                            tu_scope.emplace();
                            for (const cg::extract::SymbolRec& s :
                                 batch[tu].ex.symbols)
                            {
                                tu_scope->insert(file_id_of_(reg, st, s.file));
                            }
                        }
                        return &*tu_scope;
                    };
                    for (const cg::extract::EdgeRec& e : batch[t].ex.edges)
                    {
                        emit_edge_observation_(
                            EdgeObservation{
                                .site = file_id_of_(reg, st, e.site_file),
                                .tu = t,
                                .src_key = e.src_key,
                                .dst_is_key = e.dst.is_key,
                                .dst_key = &e.dst.key,
                                .dst_meta = &e.dst.meta,
                                .kind = e.kind,
                                .site_line = e.site_line,
                                .attrs = e.attrs,
                                .emissions = 1,
                                .occurrences = e.occurrences},
                            key_id,
                            sum,
                            site_writable,
                            votes_of_tu,
                            tu_scope_of,
                            feed_edge);
                    }
                }
            }
        }

        /**
         * @brief 边行落库（活性兜底）与包含/导入回写。
         *
         * @internal FK 兜底：边的 src/dst 必须指向当下存活的符号行。
         *           成员资格（本轮发射过）不够——符号发射之后还有逐文
         *           件 purge / 全败清除 / 盘缺清除三路删除，发射过又被
         *           删的 id 照样撞外键并拖垮整个事务（实测事故先例只
         *           挡了"从未发射"的一类）。这里在全部 purge 落定之后
         *           逐 id 活性确认，与 analysis_owner_id_ 的
         *           symbol_exists 预检同一防线语义；按"unresolved
         *           edges dropped"同语义计数跳过。
         */
        /**
         * @brief 符号 id 当下是否存活（本批发射白名单 ∪ 库内主键点查）。
         */
        [[nodiscard]]
        bool symbol_alive_(
            const std::unordered_set<cg::db::SymId>& known,
            cg::db::SymId                            id) const
        {
            return known.contains(id) || store_.symbol_exists(id);
        }

        void insert_edges_and_includes_(
            CommitState&    st,
            BatchViews&     views,
            PhaseAOut&      phase_a,
            FileIdCtx&      reg,
            LeaseBeat&      beat,
            const EdgeFeed& feed)
        {
            IndexSummary&                           sum = st.sum;
            std::vector<TuView>&                    tu_views = views.tu_views;
            cg::util::StringViewMap<cg::db::SymId>& key_id = phase_a.key_id;
            std::unordered_set<cg::db::SymId>       known_symbol_ids;
            for (const auto& [_, id] : key_id)
            {
                if (store_.symbol_exists(id))
                {
                    known_symbol_ids.insert(id);
                }
            }
            // 白名单只覆盖本批发射的符号；增量批不重解析全部 TU 时，
            // 边的端点还可以是库中存活的存量符号（定义在其他 TU 的主
            // 文件里，resolve 合法解析到它们），白名单一刀切会把这类
            // 跨 TU 边永久误丢。未命中时对该 id 追加一次主键点查复
            // 核：存活即放行，真被 purge 删除的行点查同样为 false、
            // 照旧拦截——原防线语义完整保留；本检查位于全部 purge 落
            // 定之后，时序安全。miss 边每条一次点查，批量级可忽略。
            for (const EdgeFeed::Row& edge : feed.slots)
            {
                lease_beat_(beat);
                if (!symbol_alive_(known_symbol_ids, edge.src)
                    || !symbol_alive_(known_symbol_ids, edge.dst))
                {
                    ++sum.unresolved;
                    continue;
                }
                store_.upsert_edge(
                    {.src = edge.src,
                     .dst = edge.dst,
                     .type = edge.type,
                     .site_file = edge.site_file,
                     .site_line = edge.site_line,
                     .attrs = edge.attrs,
                     .confidence = edge.confidence,
                     .occurrences = edge.occurrences});
            }

            for (const TuView& tu : tu_views)
            {
                lease_beat_(beat);
                for (const cg::extract::IncludeRec& inc : *tu.includes)
                {
                    const cg::db::FileId inc_fid =
                        file_id_of_(reg, st, inc.file);
                    if (site_writable_(views, reg, inc_fid))
                    {
                        store_.upsert_include(
                            {.file = inc_fid,
                             .target = inc.target,
                             .line = inc.line,
                             .angled = inc.angled});
                    }
                }
                for (const cg::extract::ImportRec& im : *tu.imports)
                {
                    const cg::db::FileId im_fid = file_id_of_(reg, st, im.file);
                    if (site_writable_(views, reg, im_fid))
                    {
                        store_.upsert_import(
                            {.file = im_fid,
                             .module_name = im.module_name,
                             .line = im.line});
                    }
                }
            }
        }

        /**
         * @brief 文件哈希与 parse_status 汇总写回。
         *
         * @internal files.parse_status 是整文件汇总：该文件只要有任一
         *           存活编译条目 Ok（本 run 成功，或历史 Ok 且本次
         *           fresh），就是 Ok；只有全部存活条目都失败（含失败
         *           跳过）才 Failed。这样单条目失败不会再把同文件另一
         *           条成功条目的状态污染成 Failed，也就不会在下一轮
         *           触发那条成功条目的重试。
         */
        void write_file_status_(
            CommitState&                              st,
            FileIdCtx&                                reg,
            LeaseBeat&                                beat,
            const std::string&                        now,
            const std::unordered_set<cg::db::FileId>& missing_fids)
        {
            std::vector<StaleTu>&  jobs = st.jobs;
            std::vector<TuResult>& results = st.results;
            std::vector<MainPlan>& plans = st.plans;
            const std::map<std::pair<std::string, std::string>, std::size_t>&
                                                        dedup = st.dedup;
            const cg::util::StringMap<cg::db::FileRow>& row_by_path =
                st.row_by_path;
            const std::unordered_map<cg::db::FileId, std::string>& hash_writes =
                st.hash_writes;
            std::unordered_set<cg::db::FileId> hashed_now;
            for (const StaleTu& job : jobs)
            {
                if (job.hash.empty())
                {
                    continue;
                }
                const cg::db::FileId fid =
                    job.fid != 0 ? job.fid
                                 : file_id_of_(reg, st, job.cmd->file);
                store_.set_file_hash(fid, job.hash);
                hashed_now.insert(fid);
            }
            std::unordered_set<cg::db::FileId>              final_ok;
            std::unordered_set<cg::db::FileId>              status_failed;
            std::unordered_map<cg::db::FileId, std::string> status_text;
            for (std::size_t i = 0; i < jobs.size(); ++i)
            {
                const cg::db::FileId fid =
                    jobs[i].fid != 0 ? jobs[i].fid
                                     : file_id_of_(reg, st, jobs[i].cmd->file);
                if (results[i].failure.empty())
                {
                    final_ok.insert(fid);
                }
                else
                {
                    status_failed.insert(fid);
                    status_text.try_emplace(fid, results[i].failure);
                }
            }
            for (std::size_t i = 0; i < plans.size(); ++i)
            {
                const MainPlan& p = plans[i];
                if (dedup.at(std::pair{p.cmd->file, p.digest}) != i
                    || p.fid == 0 || p.parse || p.missing)
                {
                    continue;
                }
                if (p.failure_skip != nullptr)
                {
                    status_failed.insert(p.fid);
                    status_text.try_emplace(
                        p.fid,
                        p.failure_skip->failure_text);
                }
                else
                {
                    final_ok.insert(p.fid);
                }
            }
            for (const auto& [path, id] : reg.file_ids)
            {
                if (missing_fids.contains(id)
                    || (status_failed.contains(id) && !final_ok.contains(id)))
                {
                    continue;
                }
                store_.set_file_status(
                    id,
                    cg::util::ParseStatus::Ok,
                    0,
                    std::nullopt,
                    now);
            }
            for (const cg::db::FileId fid : status_failed)
            {
                if (final_ok.contains(fid))
                {
                    continue;
                }
                store_.set_file_status(
                    fid,
                    cg::util::ParseStatus::Failed,
                    1,
                    status_text[fid],
                    std::nullopt);
            }
            for (const auto& [fid, h] : hash_writes)
            {
                store_.set_file_hash(fid, h);
            }
            for (const auto& [path, id] : reg.file_ids)
            {
                if (hash_writes.contains(id) || hashed_now.contains(id))
                {
                    continue;
                }
                const auto it = row_by_path.find(path);
                if (it != row_by_path.end()
                    && it->second.content_hash.has_value())
                {
                    continue;
                }
                const std::string h = detail::hash_file(path);
                if (!h.empty())
                {
                    store_.set_file_hash(id, h);
                }
            }
        }

        /**
         * @brief 覆盖差判定：重写集内每个被 purge 的文件（fresh_keys 键
         *        ∩ rewrite），其快照旧包含目标集是否被本批回写目标集
         *        覆盖。
         *
         * @internal 同一文件的本批全部 TU 记录取并集；旧目标缺席即净减
         *           少——仅被它包含的头会就此孤儿化，需要全量清扫兜底。
         *           覆盖差的路径解析经 file_id_of_ 落缓存（幂等 upsert）。
         */
        [[nodiscard]]
        auto rewrite_includes_covered_(
            CommitState&                              st,
            FileIdCtx&                                reg,
            const std::vector<TuView>&                tu_views,
            const std::unordered_set<cg::db::FileId>& rewrite,
            const std::unordered_map<cg::db::FileId, std::vector<std::string>>&
                old_includes,
            const std::unordered_map<
                cg::db::FileId,
                std::vector<cg::db::StrId>>& fresh_keys) -> bool
        {
            std::unordered_map<cg::db::FileId, cg::util::StringViewSet>
                fresh_targets;
            for (const TuView& tu : tu_views)
            {
                for (const cg::extract::IncludeRec& inc : *tu.includes)
                {
                    fresh_targets[file_id_of_(reg, st, inc.file)].insert(
                        std::string_view{inc.target});
                }
            }
            for (const auto& purged : fresh_keys)
            {
                const cg::db::FileId purged_file = purged.first;
                if (!rewrite.contains(purged_file))
                {
                    continue;
                }
                const auto old_it = old_includes.find(purged_file);
                if (old_it == old_includes.end())
                {
                    continue; // 本无旧行：无净减少可言
                }
                const auto fresh_it = fresh_targets.find(purged_file);
                if (fresh_it == fresh_targets.end())
                {
                    return false; // 有旧行、无回写：净减少
                }
                for (const std::string& old_target : old_it->second)
                {
                    if (!fresh_it->second.contains(
                            std::string_view{old_target}))
                    {
                        return false; // 旧目标未被回写覆盖
                    }
                }
            }
            return true;
        }

        /**
         * @brief 可达性清扫：脏文件集装配、快路径判定与不可达文件行
         *        的删除（含派生数据捕获、撤票与三张路径表的失效）。
         */
        void sweep_unreachable_files_(
            CommitState&                              st,
            BatchViews&                               views,
            PhaseAOut&                                phase_a,
            FileIdCtx&                                reg,
            LeaseBeat&                                beat,
            const std::unordered_set<cg::db::FileId>& missing_fids,
            cg::util::StringSet&                      dirty_paths,
            std::vector<std::string>&                 erased_paths,
            std::unordered_set<cg::db::FileId>&       dirty_fids)
        {
            IndexSummary&          sum = st.sum;
            std::vector<MainPlan>& plans = st.plans;
            const std::unordered_map<cg::db::FileId, std::vector<std::string>>&
                old_includes = st.old_includes;
            const std::unordered_set<cg::db::FileId>& erased = st.erased;
            std::vector<TuView>&                      tu_views = views.tu_views;
            std::unordered_set<cg::db::FileId>&       rewrite = views.rewrite;
            std::unordered_set<cg::db::FileId>&       all_failed_fids =
                st.all_failed_fids;
            std::unordered_set<cg::db::SymId>& retracted_votes =
                views.retracted_votes;
            std::unordered_map<cg::db::FileId, std::vector<cg::db::StrId>>&
                                                fresh_keys = phase_a.fresh_keys;
            std::unordered_set<cg::db::FileId>& symbol_sink_files =
                phase_a.symbol_sink_files;
            for (const cg::db::FileId f : rewrite)
            {
                dirty_fids.insert(f);
            }
            for (const cg::db::FileId f : reg.new_files)
            {
                dirty_fids.insert(f);
            }
            for (const cg::db::FileId f : all_failed_fids)
            {
                dirty_fids.insert(f);
            }
            for (const cg::db::FileId f : missing_fids)
            {
                dirty_fids.insert(f);
            }
            // 可达性清扫快路径：本批变更集（事务内已定型，无并发窗口）
            // 证明不可能产生新的不可达文件时，整场清扫（全表读 + 不可达
            // 判定）直接跳过——单文件编辑的增量小批不再付全表读。判定
            // 输入必须覆盖全部三种删除来源，任一在场即照走全量清扫：
            //   ① 变更集的删除/失踪主文件（missing_fids——事件流点名后
            //      stat 落空与编译库失踪同在此落点）；
            //   ② 新鲜度扫描（pass 1b）发现的文件消失/离开编译库
            //      （抹除集 erased）；
            //   ③ 本批清除逻辑产生的行删除：全败/失踪清除（all_failed_
            //      fids 与 missing_fids 的 purge）、主文件条目整组退役
            //      （根集失守）、重写文件的包含行 purge-回写覆盖差。
            // ①③ 的 purge 只在文件仍持有包含行时才构成行删除：常驻失败
            // TU（failure_skip——真实语料的常态）每批都进 all_failed/
            // missing 集合，但其包含行在失败当时已清空，purge 是幂等空
            // 操作——以快照 old_includes 判空区分，快路径不因常驻失败
            // TU 而永久失效。
            // 另两处保守闸：新文件行（reg.new_files）与大小写漂移重拼
            // （reg.fold_renames）都会往 IncludeResolver 的注册表里添/改
            // 路径，既有包含行的解析可能从后缀命中翻转为精确命中而丢
            // 边，故在场一律不跳。等价性：跳过成立时，包含图相对上一批
            // 清扫后的干净态只增不减（边超集、根超集、无行删除、解析输
            // 入不变），原本可达的文件仍全部可达，全量清扫只会得到空
            // 集。CCG_TEST_DISABLE_SWEEP_FASTPATH=1 强制全量清扫：等价
            // 测试的对照臂与红绿测量的红形状（默认关闭，生产零行为）。
            const auto t_sweep0 = std::chrono::steady_clock::now();
            const bool sweep_forced =
                cg::util::cstd::get_env("CCG_TEST_DISABLE_SWEEP_FASTPATH")
                    .has_value();
            const bool sweep_needed =
                sweep_forced
                || detail::purge_deletes_includes(old_includes, missing_fids)
                || detail::purge_deletes_includes(old_includes, all_failed_fids)
                || !erased.empty() || !reg.new_files.empty()
                || reg.fold_renames != 0 || st.main_entries_retired
                || !rewrite_includes_covered_(
                    st,
                    reg,
                    tu_views,
                    rewrite,
                    old_includes,
                    fresh_keys);
            if (sweep_needed)
            {
                // PCH 装载域的声明输入种子（先于快照收集，使按需复活
                // 的行也进图）：影子 PCH 的装载不重放伞头的包含预处
                // 理，伞头与其包装头在 includes 表上零边——它们是消费
                // TU 的解析输入（强制包含 / /Yu 声明），不进种子就会被
                // 误判不可达。已知边界：种子只保一级声明输入与符号
                // 写入面，伞头闭包里自身无符号发射的二级头（影子装载
                // 下零 include 边）仍会被清扫——该头无符号无边，行删
                // 除对查询面零影响；出现依赖文件行存在性的消费方时
                // 再扩种子面。
                std::vector<cg::db::FileId> pch_seed_files;
                for (const TuView& tu : tu_views)
                {
                    if (!tu.cmd->pch_use)
                    {
                        continue;
                    }
                    for (const std::string& forced : tu.cmd->forced_includes)
                    {
                        pch_seed_files.push_back(file_id_of_(reg, st, forced));
                    }
                    if (!tu.cmd->pch_header.empty())
                    {
                        const std::string abs_header = cg::util::norm_path(
                            (std::filesystem::path{tu.cmd->directory}
                             / tu.cmd->pch_header)
                                .lexically_normal()
                                .generic_string());
                        pch_seed_files.push_back(
                            file_id_of_(reg, st, abs_header));
                    }
                }
                std::vector<std::pair<cg::db::FileId, std::string>> cur_files;
                for (const cg::db::FileRow& fr : cg::db::all_files(store_))
                {
                    cur_files.emplace_back(fr.id, fr.path);
                }
                std::vector<std::pair<cg::db::FileId, std::string>> cur_links;
                for (const cg::db::IncludeLink& link :
                     cg::db::all_includes(store_))
                {
                    cur_links.emplace_back(link.includer, link.target);
                }
                std::vector<cg::db::FileId> cur_roots;
                cur_roots.reserve(
                    plans.size() + symbol_sink_files.size()
                    + pch_seed_files.size());
                for (const MainPlan& p : plans)
                {
                    cur_roots.push_back(
                        p.fid != 0 ? p.fid : file_id_of_(reg, st, p.cmd->file));
                }
                cur_roots.insert(
                    cur_roots.end(),
                    pch_seed_files.begin(),
                    pch_seed_files.end());
                // 符号写入面并入种子：本批往某文件写了符号，该文件
                // 就是活的解析产出域（PCH 装载域里符号是伞头闭包仍在
                // 解析输入中的唯一在库证据）——删除它的行等于级联清
                // 掉本批刚写的符号，随后的贡献票发射引用死符号 id 而
                // 外键失败。
                cur_roots.insert(
                    cur_roots.end(),
                    symbol_sink_files.begin(),
                    symbol_sink_files.end());
                for (const cg::db::FileId fid :
                     detail::unreachable_files(cur_files, cur_links, cur_roots))
                {
                    lease_beat_(beat);
                    // 行删除即分析输入变化：延迟批把路径记入脏集
                    // （先于 FK 级联取走行）。
                    for (const auto& [cf_id, cf_path] : cur_files)
                    {
                        if (cf_id == fid)
                        {
                            erased_paths.push_back(cf_path);
                            break;
                        }
                    }
                    incr_.capture_analysis_purge_(
                        store_,
                        opt_.dispatch,
                        fid,
                        std::span<const cg::db::StrId>{});
                    // 抹除整文件撤票先于行删除（CASCADE 只清票不收集
                    // 受影响集，显式撤票把挂别处、票全来自本文件的行
                    // 带进归零仲裁）。
                    retract_votes_into_(
                        store_.retract_file_contributions(fid),
                        retracted_votes);
                    store_.erase_file(fid);
                    // 行删除后同步失效路径→id 解析面：缓存若继续命中
                    // 已删 id，后续按该路径发射的外键列就是死引用；
                    // 失效后同一路径再次被需要时按复活语义重新
                    // upsert（file_id_of 的 miss 分支）。
                    for (auto it = reg.file_ids.begin();
                         it != reg.file_ids.end();)
                    {
                        it = it->second == fid ? reg.file_ids.erase(it) : ++it;
                    }
                    for (auto it = st.row_by_path.begin();
                         it != st.row_by_path.end();)
                    {
                        it = it->second.id == fid ? st.row_by_path.erase(it)
                                                  : ++it;
                    }
                    for (auto it = st.fold_row.begin();
                         it != st.fold_row.end();)
                    {
                        it =
                            it->second.id == fid ? st.fold_row.erase(it) : ++it;
                    }
                    reg.new_files.erase(fid);
                    ++sum.purged_files;
                    if (cg::util::cstd::get_env("CCG_DEBUG_PURGE").has_value())
                    {
                        // 调试面：逐文件打印清扫删除的路径（外键
                        // 故障定位时钉死"删了谁"的第一手证据）。
                        for (const auto& [dbg_id, dbg_path] : cur_files)
                        {
                            if (dbg_id == fid)
                            {
                                try
                                {
                                    std::println(
                                        std::cerr,
                                        "PURGE sweep_unreachable id={} "
                                        "{}",
                                        fid,
                                        dbg_path);
                                }
                                catch (...)
                                {
                                }
                                break;
                            }
                        }
                    }
                }
            }
            else
            {
                ++sum.reachability_sweeps_skipped;
            }
            timing_.t_sweep_us_ +=
                detail::phase_us(t_sweep0, std::chrono::steady_clock::now());
        }

        /**
         * @brief 单次边发射的共享处理步：站点可写分流 → src 查表 →
         *        目标解析 → 名字归类计数 → 名字面投票 → 站点槽喂入。
         *
         * @internal 站点在未重写文件的边不重发——行仍在库内
         *           （occurrences 未动），重发即翻倍；但名字证据真实：
         *           目标解析照跑、票照续（差集撤票的新票集并入存活边
         *           目标面；跳过解析曾把这类活票当批撤走）。解析失败
         *           的 unresolved 与名字归类只在可写侧计数。emissions
         *           是失败计数口径：波式取该 TU 的原始发射数，普通发
         *           射恒为 1。作用域提供者是两分支的差异点：波式走账
         *           本缓存槽、普通走懒建（首个受限裸名出现时才付一遍
         *           O(本 TU 符号数) 的构造），懒建封装在各自回调内，
         *           本步只在受限裸名分支调用它。
         */
        template <
            typename WritableOf,
            typename VotesOfTu,
            typename ScopeOf,
            typename FeedEdge>
        void emit_edge_observation_(
            const EdgeObservation&                        obs,
            const cg::util::StringViewMap<cg::db::SymId>& key_id,
            IndexSummary&                                 sum,
            const WritableOf&                             writable_of,
            const VotesOfTu&                              votes_of_tu,
            const ScopeOf&                                scope_of,
            const FeedEdge&                               feed_edge)
        {
            const bool writable = writable_of(obs.site);
            cg::util::StringViewMap<cg::db::SymId>::const_iterator src{};
            if (writable)
            {
                src = key_id.find(obs.src_key);
                if (src == key_id.end())
                {
                    sum.unresolved += obs.emissions;
                    return;
                }
            }
            std::optional<cg::db::SymId> dst;
            double                       confidence = 1.0;
            if (obs.dst_is_key)
            {
                dst = syms_.sym_index_.by_key(*obs.dst_key);
            }
            else
            {
                const detail::SymbolIndex::ResolvedCallee hit =
                    syms_.sym_index_.name_spans_files(obs.dst_meta->name)
                        ? syms_.sym_index_.resolve(
                              *obs.dst_meta,
                              obs.kind,
                              scope_of(obs.tu))
                        : syms_.sym_index_.resolve(
                              *obs.dst_meta,
                              obs.kind,
                              nullptr);
                dst = hit.id;
                confidence = hit.confidence;
            }
            if (!dst.has_value())
            {
                if (writable)
                {
                    sum.unresolved += obs.emissions;
                    if (opt_.progress)
                    {
                        const std::string callee =
                            obs.dst_is_key ? *obs.dst_key : obs.dst_meta->name;
                        if (obs.dst_is_key
                            || syms_.sym_index_.knows_name(obs.dst_meta->name))
                        {
                            syms_.unresolved_names_[callee] += obs.emissions;
                        }
                        else
                        {
                            syms_.unknown_names_[callee] += obs.emissions;
                        }
                    }
                }
                return;
            }
            // 名字面投票：边解析命中的目标符号对本条目投一票（浅引用
            // ——前置声明+指针/引用使用——经 uses 边的延迟解析命中即
            // 活票）。非可写站点不 feed 边（边行已在库内），解析命中
            // 仍续票。
            votes_of_tu(obs.tu).insert(*dst);
            if (!writable)
            {
                return;
            }
            feed_edge(
                src->second,
                *dst,
                detail::to_db_edge(obs.kind),
                obs.site,
                obs.site_line,
                obs.attrs,
                confidence,
                obs.occurrences);
        }
    };
} // namespace cg::graph
