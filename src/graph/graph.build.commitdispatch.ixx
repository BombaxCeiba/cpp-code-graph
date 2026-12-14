/**
 * @module cg.graph.build.commitdispatch
 *
 * @brief 索引器的派发收口层：贡献差集撤票与续票、派发提交或延迟标注。
 *
 * @internal 继承链的一层：继承 cg.graph.build.commitedges，对外只有
 *           cg.graph.build 的 Indexer。
 */
export module cg.graph.build.commitdispatch;

import std;
import cg.util;
import cg.util.cstd;
import cg.db;
import cg.graph.build.model;
import cg.graph.build.dispatchcommit;
import cg.graph.build.commitedges;

export namespace cg::graph
{
    /**
     * @brief 索引器的派发收口层：贡献差集撤票与续票、派发提交或延迟标注。
     */
    class IndexerCommitDispatch : public IndexerCommitEdges
    {
    public:
        using IndexerCommitEdges::IndexerCommitEdges;

    protected:
        /**
         * @brief 删除归零的符号行，并处理这次删除级联清掉的模板证据：证据行随
         *        目标符号一并消失，起点仍存活而就此失去全部证据的站点补回未解析
         *        调用行（原因按主模板是否仍有已走过函数体的实例判定）。
         *
         * @internal 与抹除不可达文件时的清理同构，只是受影响的站点按被删的目标
         *           符号反查，站点文件本身没有改动。
         */
        void erase_dead_symbols_and_restore_unresolved_(
            const std::vector<cg::db::SymId>& dead,
            IndexSummary&                     sum)
        {
            const auto cascaded =
                store_.template_evidence_fallbacks_of_dsts(dead);
            const std::vector<cg::db::TemplateCallSite> sites =
                cg::db::sorted_template_sites_of(cascaded);
            const auto before_virt =
                store_.template_virtual_receivers_of_sites(sites);
            store_.erase_symbols(dead);
            if (sites.empty())
            {
                return;
            }
            const auto after_virt =
                store_.template_virtual_receivers_of_sites(sites);
            const auto still_present =
                store_.template_evidence_present_sites(sites);
            for (const cg::db::TemplateCallSite& site : sites)
            {
                if (sync_virtual_call_site_(
                        site,
                        virt_receivers_of_(before_virt, site),
                        virt_receivers_of_(after_virt, site)))
                {
                    tpl_ev_sync_.dirty_dispatch_files.insert(site.site_file_id);
                }
                if (!still_present.contains(site)
                    && store_.symbol_exists(site.src_id))
                {
                    restore_unresolved_call_if_known_(site, cascaded, sum);
                }
            }
        }

        /**
         * @brief 贡献差集撤票/续票 + 归零删行（schema v18）。
         *
         * @internal 位置纪律：边发射（名字面投票）与抹除清扫都已完成、
         *           dispatch/传播装载尚未开始——票账此刻是本批终态；
         *           行删除遵守"装载前删行"的既有教训（决议表按存量行
         *           构建，幽灵行在场会污染候选计数——与 Extends 锚删
         *           除同一防线）。
         */
        void settle_contributions_(
            CommitState& st,
            BatchViews&  views,
            FileIdCtx&   reg,
            LeaseBeat&   beat)
        {
            std::vector<EntryVotes>&           entry_votes = views.entry_votes;
            std::unordered_set<cg::db::SymId>& retracted_votes =
                views.retracted_votes;
            {
                // 记账三段计时（旧票读/差集撤票/新票落库；归零仲裁并入
                // 差集段）：端到端包络与 store/commit 四分段都圈不出这
                // 块的独立成本，六键（分析段）也不含它——三段累计器
                // 落 meta 供增量批与全量批对照（性能纪律的观测面）。
                const auto  t_cr0 = std::chrono::steady_clock::now();
                auto        t_cd0 = t_cr0;
                auto        t_ci0 = t_cr0;
                std::size_t contrib_entry_i = 0;
                for (EntryVotes& ev : entry_votes)
                {
                    lease_beat_(beat);
                    // 测试注入（生产零开销：无环境变量即什么都不做）：
                    // 撤票差集循环中途硬崩——崩溃一致性测试的精确现
                    // 场（事务外杀进程 = 部分撤票永不落盘，重启后票账
                    // 必须与崩溃前完全一致）。
                    if (contrib_entry_i == 1
                        && cg::util::cstd::get_env("CCG_TEST_CRASH_IN_CONTRIB")
                               .has_value())
                    {
                        std::abort();
                    }
                    ++contrib_entry_i;
                    // 条目身份的 files 行一律按主文件路径经 file_id_of_
                    // 解析（陈旧快照核对的复活映射与“新 TU fid=0”两
                    // 种形态都被覆盖——绝不把死 id 或 0 写进外键）。
                    const cg::db::FileId fid =
                        file_id_of_(reg, st, ev.cmd->file);
                    t_cd0 = std::chrono::steady_clock::now();
                    const std::vector<cg::db::SymId> old_votes =
                        store_.contributions_of_entry(fid, ev.digest);
                    t_ci0 = std::chrono::steady_clock::now();
                    timing_.t_contrib_read_us_ +=
                        detail::phase_us(t_cd0, t_ci0);
                    for (const cg::db::SymId sid : old_votes)
                    {
                        if (!ev.votes.contains(sid))
                        {
                            store_.retract_contribution(sid, fid, ev.digest);
                            retracted_votes.insert(sid);
                        }
                    }
                    std::vector<cg::db::SymId> fresh_span(
                        ev.votes.begin(),
                        ev.votes.end());
                    t_cd0 = std::chrono::steady_clock::now();
                    timing_.t_contrib_diff_us_ +=
                        detail::phase_us(t_ci0, t_cd0);
                    store_.contribute_symbols(fid, ev.digest, fresh_span);
                    t_ci0 = std::chrono::steady_clock::now();
                    timing_.t_contrib_insert_us_ +=
                        detail::phase_us(t_cd0, t_ci0);
                }
                // heal 折叠（解析前的独立小事务）删 loser 文件行时
                // CASCADE 清票但不走受影响集收集——并入归零仲裁候选，
                // 否则票数虚低的窗口内其它撤票触及同符号会提前归零
                // 删行（syms_.heal_vote_affected_ 在 heal 调用点填）。
                retracted_votes.insert(
                    syms_.heal_vote_affected_.begin(),
                    syms_.heal_vote_affected_.end());
                std::vector<cg::db::SymId> candidates(
                    retracted_votes.begin(),
                    retracted_votes.end());
                std::ranges::sort(candidates);
                const std::vector<cg::db::SymId> zeroed =
                    store_.zero_contribution_symbols(candidates);
                timing_.t_contrib_diff_us_ +=
                    detail::phase_us(t_ci0, std::chrono::steady_clock::now());
                if (!zeroed.empty())
                {
                    if (opt_.dispatch)
                    {
                        for (const cg::db::SymId id : zeroed)
                        {
                            const auto row = store_.symbol_row(id);
                            if (row.has_value())
                            {
                                incr_.incr_doomed_keys_.push_back(
                                    row->unique_key);
                                incr_.incr_doomed_names_.push_back(row->name);
                            }
                        }
                    }
                    erase_dead_symbols_and_restore_unresolved_(zeroed, st.sum);
                    if (cg::util::cstd::get_env("CCG_DEBUG_PURGE").has_value())
                    {
                        try
                        {
                            std::println(
                                std::cerr,
                                "PURGE contrib_zero_erase count={} "
                                "(zero-vote rows)",
                                zeroed.size());
                        }
                        catch (...)
                        {
                        }
                    }
                }
                store_.set_meta(
                    "contrib_read_us",
                    std::to_string(
                        static_cast<std::int64_t>(timing_.t_contrib_read_us_)));
                store_.set_meta(
                    "contrib_diff_us",
                    std::to_string(
                        static_cast<std::int64_t>(timing_.t_contrib_diff_us_)));
                store_.set_meta(
                    "contrib_insert_us",
                    std::to_string(
                        static_cast<std::int64_t>(
                            timing_.t_contrib_insert_us_)));
            }
        }

        /**
         * @brief dispatch 收口：延迟批落脏集 meta 与增量捕获，立即批
         *        跑全局传播固定点与派发决议。
         *
         * @internal 放在 extends/overrides 边与孤儿清扫之后、同一事务
         *           提交之前——家族闭包看见本批边，且本运行将抹除的
         *           文件（重命名/移出构建的旧行）已先消失，绝不参与
         *           符号解析或类型传播。
         */
        void finalize_dispatch_(
            CommitState&                              st,
            BatchViews&                               views,
            PhaseAOut&                                phase_a,
            FileIdCtx&                                reg,
            LeaseBeat&                                beat,
            const std::unordered_set<cg::db::FileId>& missing_fids,
            cg::util::StringSet&                      dirty_paths,
            const std::vector<std::string>&           erased_paths,
            const std::unordered_set<cg::db::FileId>& dirty_fids,
            detail::DispatchCommitOut&                commit_out)
        {
            IndexSummary&                       sum = st.sum;
            std::unordered_set<cg::db::FileId>& rewrite = views.rewrite;
            std::unordered_set<cg::db::FileId>& all_failed_fids =
                st.all_failed_fids;
            if (opt_.dispatch && opt_.defer_dispatch)
            {
                // 挪时机设计（编辑批）：阶段 A 行已就位，这里只按文件
                // 粒度撤掉脏文件站点上的 vd 边（防旧边对已替换的站点
                // 顶名存续），RTA/类型传播/dispatch/写回整体推迟到收敛批
                // （ccg update --drain / UserPromptSubmit 派生）。库旧一
                // 会：dispatch_stale 记滞后文件数、dispatch_stale_files
                // 记脏文件集（与既有集合取并，多批编辑累积），查询侧
                // DispatchIndex 读到即显式标注，绝不静默。
                lease_beat_(beat);
                for (const cg::db::FileId f : rewrite)
                {
                    detail::mark_dispatch_dirty(
                        store_,
                        f,
                        st.path_of,
                        dirty_paths);
                }
                for (const cg::db::FileId f : reg.new_files)
                {
                    detail::mark_dispatch_dirty(
                        store_,
                        f,
                        st.path_of,
                        dirty_paths);
                }
                for (const cg::db::FileId f : all_failed_fids)
                {
                    detail::mark_dispatch_dirty(
                        store_,
                        f,
                        st.path_of,
                        dirty_paths);
                }
                for (const cg::db::FileId f : missing_fids)
                {
                    detail::mark_dispatch_dirty(
                        store_,
                        f,
                        st.path_of,
                        dirty_paths);
                }
                for (const cg::db::FileId f : tpl_ev_sync_.dirty_dispatch_files)
                {
                    detail::mark_dispatch_dirty(
                        store_,
                        f,
                        st.path_of,
                        dirty_paths);
                }
                tpl_ev_sync_.dirty_dispatch_files.clear();
                for (const std::string& p : erased_paths)
                {
                    dirty_paths.insert(p);
                }
                // 与既有脏集合并（前一批延迟编辑未收敛时累积）。
                for (const std::string& line :
                     detail::read_meta_lines(store_, "dispatch_stale_files"))
                {
                    dirty_paths.insert(line);
                }
                std::vector<std::string> joined(
                    dirty_paths.begin(),
                    dirty_paths.end());
                std::ranges::sort(joined);
                const std::string packed = cg::util::join(joined, "\n");
                store_.set_meta("dispatch_stale_files", packed);
                store_.set_meta(
                    "dispatch_stale",
                    std::to_string(static_cast<std::int64_t>(joined.size())));
                sum.dispatch_stale_files =
                    static_cast<std::int64_t>(joined.size());
                // 增量捕获（被删行下游见证）落盘给收敛批，与既有 meta
                // 内容取并（多批延迟编辑累积；收敛批消费后清空）。
                detail::persist_meta_lines(
                    store_,
                    "dispatch_prev_slots",
                    incr_.incr_prev_slots_);
                detail::persist_meta_lines(
                    store_,
                    "dispatch_prev_callees",
                    incr_.incr_prev_callees_);
                detail::persist_meta_lines(
                    store_,
                    "dispatch_doomed_keys",
                    incr_.incr_doomed_keys_);
                detail::persist_meta_lines(
                    store_,
                    "dispatch_doomed_names",
                    incr_.incr_doomed_names_);
                // 名字桶警报的升级腿同样跨批传递：收敛批的
                // dispatch_commit 读到即升级并消费清除。
                if (views.name_lift_escalation)
                {
                    store_.set_meta("dispatch_name_escalation", "1");
                }
            }
            else if (opt_.dispatch)
            {
                std::unordered_set<cg::db::FileId>        merged_dirty;
                const std::unordered_set<cg::db::FileId>* dispatch_dirty =
                    &dirty_fids;
                if (!tpl_ev_sync_.dirty_dispatch_files.empty())
                {
                    merged_dirty = dirty_fids;
                    merged_dirty.insert(
                        tpl_ev_sync_.dirty_dispatch_files.begin(),
                        tpl_ev_sync_.dirty_dispatch_files.end());
                    tpl_ev_sync_.dirty_dispatch_files.clear();
                    dispatch_dirty = &merged_dirty;
                }
                commit_out = detail::dispatch_commit(
                    {.store = &store_,
                     .roots = &opt_.roots,
                     .sum = &sum,
                     .db_path = opt_.db_path,
                     .batch_key_id = &phase_a.key_id,
                     .reg = &reg,
                     .row_by_path = &st.row_by_path,
                     .fold_row = &st.fold_row,
                     .beat = &beat,
                     .dirty_files = dispatch_dirty,
                     .prev_slots = &incr_.incr_prev_slots_,
                     .prev_callees = &incr_.incr_prev_callees_,
                     .doomed_keys = &incr_.incr_doomed_keys_,
                     .doomed_names = &incr_.incr_doomed_names_,
                     .name_escalation = views.name_lift_escalation});
                sum.dispatch_stale_files = 0;
            }
        }
    };
} // namespace cg::graph
