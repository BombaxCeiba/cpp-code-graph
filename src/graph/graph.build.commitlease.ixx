/**
 * @module cg.graph.build.commitlease
 *
 * @brief 索引器的提交协调层：提交租约认领、提交前新鲜度复核、批视图、
 *        陈旧快照核对、提交事务的开关与收尾、提交期测试钩子。
 *
 * @internal 继承链的一层：继承 cg.graph.build.summary，对外只有
 *           cg.graph.build 的 Indexer。
 */
export module cg.graph.build.commitlease;

import std;
import cg.util;
import cg.util.cstd;
import cg.db;
import cg.graph.waveflush;
import cg.graph.symledger;
import cg.graph.build.model;
import cg.graph.build.files;
import cg.graph.build.digest;
import cg.graph.build.dispatchcommit;
import cg.graph.build.summary;

export namespace cg::graph
{
    /**
     * @brief 索引器的提交协调层：提交租约认领、提交前新鲜度复核、批视图、
     *        陈旧快照核对、提交事务的开关与收尾、提交期测试钩子。
     */
    class IndexerCommitLease : public IndexerSummary
    {
    public:
        using IndexerSummary::IndexerSummary;

    protected:
        /**
         * @brief 提交段租约协调：排队认领或接线 caller-held 形态。
         *
         * @internal 解析段只读、不持锁不参与协调；从这里到 release，
         *           `ccg index` 走 `ccg update` 的既有协议：排队 claim →
         *           提交前新鲜度复核 → 提交段事务内心跳 → COMMIT 后释放
         *           与记账。coordination 为 none 且调用方未自带声明（内存
         *           库；干跑）时整块旁路，行为与协调引入之前逐字节一
         *           致。caller-held（caller_holder 非空）：调用方在进程
         *           级已持有/主动偷取了声明（update 的持有者循环、index
         *           尾部的启动偷取），提交段只事务内心跳 + 被偷让位，
         *           不再认领、不建守卫——释放权在调用方的 RAII 手里。
         *
         *           租约自适应：有提交段实测记账（index_commit_ms，
         *           COMMIT 后写入）时租约盖过它的两倍；首轮无记账用保
         *           守大值（两倍默认租约）——旧二进制在 WAL 下读不到提
         *           交段事务内未提交的心跳，只能看 claim 时写入的初始
         *           lease_until，竞争下的长提交段期间全靠它判定 live。
         *           caller-held 的租约时长优先取调用方显式值（update 用
         *           自己的 update_lease_ms 旋钮，钩子的活性判定与它同一
         *           口径），零值回落自适应公式。
         *
         *           排队等待（默认开，--no-wait 快速失败）：claim 落败不
         *           弃权——读只读快照、报告排在谁后面、封顶退避重试，
         *           到 --wait 上界诚实失败。等待由这个可观测、可中断的
         *           循环承担，而非把 busy_timeout 武装到分钟级（那会把
         *           进程困在 busy handler 里，无法心跳也无法报告）。
         *           claim_update 的 BEGIN IMMEDIATE 与持有者的写锁直接
         *           相撞：探测事务必须配短 busy（默认 30 s 会把进程钉在
         *           锁队列上静默睡到持有者退场——其 RAII 届时已删 claim
         *           行，排队者醒来直接拿锁成功，waiting 报告与心跳全部
         *           失声）；claim 到手后恢复默认 busy 熬提交段。声明记
         *           号走 db 层的 claim token 单点（与 `ccg update` 同格
         *           式的纯文本协议）：claim 的持有者语义与进程角色无
         *           关，跨二进制（msvc hook 与 clang index 写同一库）的
         *           pid 探活靠它互通。
         */
        // CommitLease 持不可搬移的守卫 RAII 成员，经出参装配而非返回。
        // ccg-out-param: 不可搬移守卫类型的唯一装配路径（返回值无法承载）
        void claim_commit_lease_(IndexSummary& sum, CommitLease& out)
        {
            out.caller_held = !opt_.caller_holder.empty();
            out.coordinate =
                (opt_.coordination != IndexOptions::Coordination::none
                 || out.caller_held)
                && !opt_.dry_run && opt_.db_path != ":memory:";
            if (!out.coordinate)
            {
                return;
            }
            out.lease_ms = cg::util::parse_bounded(
                store_.meta("update_lease_ms"),
                cg::db::default_update_lease_ms);
            const std::int64_t recorded_commit_ms =
                cg::util::parse_bounded(store_.meta("index_commit_ms"), 0);
            out.lease_ms = std::max(
                out.lease_ms,
                2
                    * (recorded_commit_ms > 0
                           ? recorded_commit_ms
                           : cg::db::default_update_lease_ms));
            if (out.caller_held)
            {
                out.holder = opt_.caller_holder;
                if (opt_.caller_lease_ms > 0)
                {
                    out.lease_ms = opt_.caller_lease_ms;
                }
                sum.coord_holder = out.holder;
            }
            else
            {
                out.holder = cg::db::update_claim_token();
                const bool fail_fast =
                    opt_.coordination == IndexOptions::Coordination::fail_fast;
                store_.set_busy_timeout_ms(cg::db::default_coord_probe_busy_ms);
                const auto wait_started = std::chrono::steady_clock::now();
                const auto wait_deadline =
                    wait_started
                    + std::chrono::milliseconds{opt_.wait_limit_ms};
                const std::chrono::milliseconds backoff_steps[] = {
                    std::chrono::milliseconds{1000},
                    std::chrono::milliseconds{2000},
                    std::chrono::milliseconds{5000},
                    std::chrono::milliseconds{10000}};
                std::size_t backoff_i = 0;
                for (;;)
                {
                    bool claimed = false;
                    try
                    {
                        claimed = store_.claim_update(out.lease_ms, out.holder);
                    }
                    catch (const std::exception& e)
                    {
                        // claim 的 BEGIN IMMEDIATE 排在并发引擎批次后
                        // 面，busy 耗尽是"写锁被持有"的常态而非失败：
                        // 按一次落败退避重试；其余异常（盘错误）照常上
                        // 抛。
                        const std::string_view msg = e.what();
                        if (msg.find("database is locked")
                            == std::string_view::npos)
                        {
                            throw;
                        }
                    }
                    if (claimed)
                    {
                        break;
                    }
                    if (fail_fast)
                    {
                        throw std::runtime_error(
                            "the database is held by a live update session "
                            "(--no-wait) - re-run later, or `ccg update "
                            "--drain` to converge the queue first");
                    }
                    cg::db::ClaimSnapshot snap;
                    try
                    {
                        snap = store_.claim_snapshot();
                    }
                    catch (const std::exception&)
                    {
                        // 快照只是诊断：读不到就报一行骨架继续等。
                    }
                    const std::int64_t lease_left_s = std::max<std::int64_t>(
                        0,
                        (snap.lease_until - cg::util::cstd::epoch_ms()) / 1000);
                    std::println(
                        std::cerr,
                        "ccg index: waiting for update holder (pid {}, "
                        "~{}s lease left, queue {} file{})",
                        snap.pid,
                        lease_left_s,
                        snap.pending.size(),
                        snap.pending.size() == 1 ? "" : "s");
                    if (std::chrono::steady_clock::now() >= wait_deadline)
                    {
                        throw std::runtime_error(
                            std::format(
                                "still waiting for the update holder '{}' "
                                "after {} ms (--wait limit) - re-run later",
                                snap.holder,
                                opt_.wait_limit_ms));
                    }
                    std::this_thread::sleep_for(
                        backoff_steps[std::min(backoff_i, std::size_t{3})]);
                    if (backoff_i < 3)
                    {
                        ++backoff_i;
                    }
                }
                sum.coord_waited_ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - wait_started)
                        .count();
                // claim 到手：恢复默认 busy——提交段（拿锁/心跳/写入）是
                // 自己的领地，长 busy 用于熬引擎批次的尾部竞争。
                store_.set_busy_timeout_ms(cg::db::default_busy_timeout_ms);
                sum.coord_holder = out.holder;
                out.guard.emplace(store_, out.holder);
            }
        }

        /**
         * @brief 提交前新鲜度复核：解析段（分钟级）期间落地的编辑按槽
         *        重解析或降级 pending。
         *
         * @internal 对本批每个主 TU 复核 stat（mtime_ns 与 size——指纹的
         *           现成身份字段）：变更槽当场重解析（结果在内存里替
         *           换，提交段拾取新值；同 TU 双记录会让边 occurrences
         *           双计，故替换而非追加）；缺失/不可读的降级 pending
         *           ——update 事件流的引擎按缺失清除语义收敛，绝不把已
         *           知过时的成果写进提交段。波式分解的复核退路（罕见：
         *           解析期文件被改）：载荷已拆解释放，无法按现状"保留
         *           未变槽+尾部重跑"精细替换——整批重解析（本运行余下
         *           关波）。终态库行集与现状一致（未变文件同内容重解析
         *           产出相同载荷）；与现状的排布差异：重跑槽留在原位
         *           （现状挪尾部），首现序可能不同——SymId 与 rowid 的
         *           分配序在该罕见路径可能与现状不同；计时类计数翻
         *           倍。实施期需按 TU 撤销贡献精细化。重跑槽统一挪到
         *           尾部并重置结果——run_parse_pool_ 按 result_base_ 基线只跑
         *           尾部，中部重置槽不会被执行；指纹写的是 plan 的
         *           stat 身份，同步刷新，下一次运行的 stat 快路径对着
         *           复核后的字节。重跑可能翻转成败：按最新结果重算"文
         *           件存在任一存活 Ok 条目"判定——all_failed 的整体清
         *           除（提交段）用的正是这个差集，翻成功的文件绝不能
         *           按旧判定被清空；重跑成功槽的旧符号末日由阶段 A 的
         *           复活机制回收（upsert_entry 从 retired_ 抹除）。
         */
        void verify_freshness_and_rerun_(CommitState& st, IndexSummary& sum)
        {
            std::vector<MainPlan>& plans = st.plans;
            const std::map<std::pair<std::string, std::string>, std::size_t>&
                                                dedup = st.dedup;
            std::vector<StaleTu>&               jobs = st.jobs;
            std::vector<TuResult>&              results = st.results;
            std::unordered_set<cg::db::FileId>& ok_entries = st.ok_entries;
            std::unordered_set<cg::db::FileId>& failed_entries =
                st.failed_entries;
            std::unordered_set<cg::db::FileId>& all_failed_fids =
                st.all_failed_fids;
            std::vector<std::size_t> rerun;
            std::vector<std::string> degrade;
            for (std::size_t i = 0; i < jobs.size(); ++i)
            {
                const detail::FileStat st_ =
                    detail::stat_file(jobs[i].cmd->file);
                if (st_.ok && st_.mtime_ns == jobs[i].mtime_ns
                    && st_.size == static_cast<std::int64_t>(jobs[i].size))
                {
                    continue; // parse 成果仍新鲜
                }
                if (st_.ok)
                {
                    rerun.push_back(i);
                }
                else
                {
                    degrade.push_back(jobs[i].cmd->file);
                }
            }
            if (rerun.empty() && degrade.empty())
            {
                return;
            }
            std::println(
                std::cerr,
                "ccg: note: {} file{} changed while "
                "parsing - re-parsing before commit",
                rerun.size() + degrade.size(),
                rerun.size() + degrade.size() == 1 ? "" : "s");
            if (fb_.fb_active_)
            {
                std::println(
                    std::cerr,
                    "ccg: note: wave buffers dropped - "
                    "full re-parse without wave release");
                fb_.abort_recheck_();
                for (TuResult& r : results)
                {
                    r = TuResult{};
                }
                result_base_ = 0;
                for (const std::size_t i : rerun)
                {
                    const detail::FileStat st_ =
                        detail::stat_file(jobs[i].cmd->file);
                    jobs[i].mtime_ns = st_.mtime_ns;
                    jobs[i].size = st_.size;
                    jobs[i].hash = detail::hash_file(jobs[i].cmd->file);
                    for (MainPlan& p : plans)
                    {
                        if (p.parse && !p.missing
                            && p.cmd->file == jobs[i].cmd->file)
                        {
                            p.st = st_;
                            p.hash = jobs[i].hash;
                        }
                    }
                }
                run_parse_pool_(
                    jobs,
                    results,
                    sum,
                    st.engine_token,
                    st.producer_std_of,
                    st.fid_of);
                ++sum.stale;
            }
            else
            {
                std::vector<bool> stale(jobs.size(), false);
                for (const std::size_t i : rerun)
                {
                    stale[i] = true;
                }
                for (std::size_t i = 0; i < jobs.size(); ++i)
                {
                    if (std::ranges::find(degrade, jobs[i].cmd->file)
                        != degrade.end())
                    {
                        stale[i] = true; // 同文件其余摘要一并降级
                    }
                }
                std::vector<StaleTu>  keep_jobs;
                std::vector<TuResult> keep_results;
                keep_jobs.reserve(jobs.size());
                keep_results.reserve(jobs.size());
                std::vector<StaleTu> redo_jobs;
                for (std::size_t i = 0; i < jobs.size(); ++i)
                {
                    if (!stale[i])
                    {
                        keep_jobs.push_back(std::move(jobs[i]));
                        keep_results.push_back(std::move(results[i]));
                        continue;
                    }
                    if (std::ranges::find(rerun, i) != rerun.end())
                    {
                        redo_jobs.push_back(std::move(jobs[i]));
                    }
                    // 降级槽：整体剔除（旧成果描述已不存在的字节）
                }
                const std::size_t fresh_base = keep_jobs.size();
                for (StaleTu& job : redo_jobs)
                {
                    const detail::FileStat st_ =
                        detail::stat_file(job.cmd->file);
                    job.mtime_ns = st_.mtime_ns;
                    job.size = st_.size;
                    job.hash = detail::hash_file(job.cmd->file);
                    for (MainPlan& p : plans)
                    {
                        if (p.parse && !p.missing
                            && p.cmd->file == job.cmd->file)
                        {
                            p.st = st_;
                            p.hash = job.hash;
                        }
                    }
                    keep_jobs.push_back(std::move(job));
                    keep_results.emplace_back();
                }
                jobs = std::move(keep_jobs);
                results = std::move(keep_results);
                result_base_ = fresh_base;
                run_parse_pool_(
                    jobs,
                    results,
                    sum,
                    st.engine_token,
                    st.producer_std_of,
                    st.fid_of);
                ++sum.stale; // 复核触发的重解析计入观感口径
            }
            // 重跑可能翻转成败：复用幸存者层统计最新成败（见函数说明）。
            SurvivorSets latest =
                collect_survivors_(plans, dedup, jobs, results);
            ok_entries = std::move(latest.ok_entries);
            failed_entries = std::move(latest.failed_entries);
            for (auto it = all_failed_fids.begin();
                 it != all_failed_fids.end();)
            {
                if (latest.all_failed_fids.contains(*it))
                {
                    ++it;
                    continue;
                }
                // 翻成功：撤销整体清除，新符号是全量重索引会写的
                it = all_failed_fids.erase(it);
            }
            if (!degrade.empty())
            {
                store_.enqueue_pending(degrade);
            }
        }

        /**
         * @brief 按最终解析结果运行统一判死对账，装配统一消费视图与选票集，
         *        并预演重写面的暂退集退休。
         *
         * @internal 必须在 verify_freshness_and_rerun_ 之后、搬空 results 之
         *           前运行：若提交前复核触发了重跑（含波式模式整批重解析），
         *           确死集、名字桶警报与三锚删除名单都基于最终成败与提取结果
         *           计算，避免过时删除名单把刚刚写回的活行删掉。归零仲裁候选
         *           的正确性：行从创建起至少有一票，"从有票变零票"必经一次撤
         *           票，故归零集是撤票触及集的子集。重写面的暂退集级联与
         *           sym_index 退休在此收口（后续阶段 A 的复活机制从 retired_
         *           抹除重跑成功槽）。
         */
        auto build_tu_views_(CommitState& st, IndexSummary& sum) -> BatchViews
        {
            std::vector<StaleTu>&  jobs = st.jobs;
            std::vector<TuResult>& results = st.results;
            BatchViews             out;

            const detail::CertainDeadSymbols certain_dead =
                reconcile_certain_dead_(
                    jobs,
                    results,
                    st.fid_of,
                    st.erased,
                    st.all_failed_fids,
                    st.retirements);
            out.name_lift_escalation =
                syms_.sym_index_.purge_lifts_name_ambiguity(certain_dead);
            out.dead_symbol_rows = escalate_name_buckets_(certain_dead);
            if (const auto v = cg::util::cstd::get_env("CCG_DEBUG_PURGE");
                v.has_value())
            {
                try
                {
                    std::println(
                        std::cerr,
                        "PURGE lifted_ambiguity={} -> analysis escalation "
                        "(full-site dispatch resolve) existing_files={} "
                        "reached={}",
                        out.name_lift_escalation,
                        st.existing_files.size(),
                        st.reached.size());
                }
                catch (...)
                {
                }
            }

            if (!fb_.fb_active_)
            {
                for (std::size_t i = 0; i < jobs.size(); ++i)
                {
                    if (!results[i].failure.empty())
                    {
                        ++sum.failed;
                        continue;
                    }
                    if (results[i].analysis_failed)
                    {
                        ++sum.analysis_failed_tus;
                    }
                    out.batch.push_back(
                        RunTu{
                            .cmd = jobs[i].cmd,
                            .fid = jobs[i].fid,
                            .hash = jobs[i].hash,
                            .digest = jobs[i].digest,
                            .ex = std::move(results[i].ex),
                            .analysis = std::move(results[i].analysis)});
                }
                out.tu_views.reserve(out.batch.size());
                for (const RunTu& tu : out.batch)
                {
                    out.tu_views.push_back(
                        TuView{
                            .cmd = tu.cmd,
                            .fid = tu.fid,
                            .digest = tu.digest,
                            .analysis = &tu.analysis,
                            .includes = &tu.ex.includes,
                            .imports = &tu.ex.imports});
                }
            }
            else
            {
                for (std::size_t i = 0; i < jobs.size(); ++i)
                {
                    if (!results[i].failure.empty())
                    {
                        ++sum.failed;
                        continue;
                    }
                    if (results[i].analysis_failed)
                    {
                        ++sum.analysis_failed_tus;
                    }
                }
                out.tu_views.reserve(fb_.fb_ledger_.size());
                for (const detail::WaveFlush::FlushLedgerTu& lt :
                     fb_.fb_ledger_)
                {
                    out.tu_views.push_back(
                        TuView{
                            .cmd = lt.cmd,
                            .fid = lt.fid,
                            .digest = lt.digest,
                            .analysis = &lt.analysis,
                            .includes = &lt.includes,
                            .imports = &lt.imports});
                }
            }

            out.entry_votes.reserve(out.tu_views.size());
            for (const TuView& tv : out.tu_views)
            {
                out.entry_votes.push_back(
                    EntryVotes{.cmd = tv.cmd, .digest = tv.digest});
            }

            out.rewrite = st.reached;
            detail::ProvisionalRetireSymbols provisional;
            provisional.insert_all(certain_dead);
            for (const cg::db::FileId f : out.rewrite)
            {
                provisional.insert_file_symbols(store_, f);
            }
            provisional.cascade_children(store_);
            syms_.sym_index_.retire(provisional);
            return out;
        }

        /**
         * @brief 开提交事务：拿写锁（协调形态带退避重试与声明续租）。
         *
         * @internal 拿锁段心跳保活：claim 与 BEGIN IMMEDIATE 之间的窗口
         *           是唯一可偷窗口（提交段一旦持写锁，偷 claim 的
         *           BEGIN IMMEDIATE 同样被 busy 挡死）。超长 busy_timeout
         *           会把进程困在 busy handler 里无法心跳（租约在等待中
         *           过期必被偷），故协调模式用默认 30s 分段：失败即退
         *           避、先用 peek_pending 心跳续租约（它自己的
         *           IMMEDIATE 抢到锁的瞬间完成续约）再重试拿锁，同受
         *           --wait 上界约束。非协调路径直接拿锁。
         *
         *           快败分类（永久失败保险丝）：本连接忙超时（30s）在
         *           身，真锁竞争的 BEGIN 会先在忙处理器里等到接近超时
         *           才以 busy 失败（慢败——锁很快会放手，重试有意义）；
         *           而本连接持旧读快照时的快照冲突，忙处理器按 SQLite
         *           语义不介入、瞬间失败（快败）——重试永远无法治愈。
         *           连续两次快败（含 peek 续租事务的同类失败）即中止自
         *           旋、抛可行动错误，绝不把 --wait 上界（默认 30 分钟）
         *           耗成静默挂死。续租事务自己也在排队失败：写锁仍被持
         *           有，此刻同样无人能偷（偷 claim 也需要写锁），继续
         *           等；续约被偷则按既有语义干净让位（本批一行业务行都
         *           不落库）。
         */
        auto open_commit_tx_(
            bool               coordinate,
            std::int64_t       coord_lease_ms,
            const std::string& coord_holder)
            -> std::optional<cg::db::GraphStore::Tx>
        {
            // Tx 声明了析构与删除拷贝（RAII 事务守卫），移动构造不可用，
            // 返回语句一律原地构造进调用方的 optional 对象。
            if (!coordinate)
            {
                return std::optional<cg::db::GraphStore::Tx>{
                    std::in_place,
                    store_,
                    true};
            }
            const std::chrono::milliseconds lock_steps[] = {
                std::chrono::milliseconds{500},
                std::chrono::milliseconds{1000},
                std::chrono::milliseconds{2000},
                std::chrono::milliseconds{5000}};
            std::size_t lock_backoff = 0;
            const auto  lock_deadline =
                std::chrono::steady_clock::now()
                + std::chrono::milliseconds{opt_.wait_limit_ms};
            int fast_busy_streak = 0;
            for (;;)
            {
                const auto attempt_started = std::chrono::steady_clock::now();
                try
                {
                    return std::optional<cg::db::GraphStore::Tx>{
                        std::in_place,
                        store_,
                        true};
                }
                catch (const std::exception& e)
                {
                    if (!detail::is_busy_lock_error(e))
                    {
                        throw;
                    }
                    const detail::BusyStreakStep busy =
                        detail::fast_busy_streak_step(
                            fast_busy_streak,
                            std::chrono::duration_cast<
                                std::chrono::milliseconds>(
                                std::chrono::steady_clock::now()
                                - attempt_started));
                    fast_busy_streak = busy.streak;
                    if (busy.fuse)
                    {
                        throw std::runtime_error(
                            std::format(
                                "cannot acquire the write lock: {} "
                                "consecutive instant lock failures on "
                                "this connection (stale read snapshot "
                                "shape; the busy handler never "
                                "engages); statements still stepping "
                                "on this connection: [{}]; retrying "
                                "cannot heal this - re-run the "
                                "command",
                                busy.streak,
                                store_.busy_statements_diag()));
                    }
                }
                if (std::chrono::steady_clock::now() >= lock_deadline)
                {
                    throw std::runtime_error(
                        std::format(
                            "still waiting for the write lock after {} ms "
                            "(--wait limit) - a concurrent engine batch "
                            "holds it; re-run later",
                            opt_.wait_limit_ms));
                }
                std::this_thread::sleep_for(
                    lock_steps[std::min(lock_backoff, std::size_t{3})]);
                if (lock_backoff < 3)
                {
                    ++lock_backoff;
                }
                const auto peek_started = std::chrono::steady_clock::now();
                bool       renewed = false;
                try
                {
                    renewed = !store_.peek_pending(coord_lease_ms, coord_holder)
                                   .claim_lost;
                }
                catch (const std::exception& e)
                {
                    if (!detail::is_busy_lock_error(e))
                    {
                        throw;
                    }
                    // 快照冲突的续约事务同样瞬间失败，计入同一连败；慢
                    // 败（真竞争）则清零连败重新观察。
                    const detail::BusyStreakStep renew_busy =
                        detail::fast_busy_streak_step(
                            fast_busy_streak,
                            std::chrono::duration_cast<
                                std::chrono::milliseconds>(
                                std::chrono::steady_clock::now()
                                - peek_started));
                    fast_busy_streak = renew_busy.streak;
                    if (renew_busy.fuse)
                    {
                        throw std::runtime_error(
                            std::format(
                                "cannot renew the claim while waiting "
                                "for the write lock: {} consecutive "
                                "instant lock failures on this "
                                "connection (stale read snapshot "
                                "shape); statements still stepping "
                                "on this connection: [{}] - re-run "
                                "the command",
                                renew_busy.streak,
                                store_.busy_statements_diag()));
                    }
                    renewed = true;
                }
                if (!renewed)
                {
                    throw ClaimStolenError(
                        "ccg index: claim stolen while waiting for the "
                        "write lock - nothing written; the thief owns "
                        "the queue; re-run when idle");
                }
            }
        }

        /**
         * @brief 陈旧快照核对（并发删除的插入侧兜底）。
         *
         * @internal 解析期在事务外拿的 file_id 快照（row_by_path/
         *           fold_row/plans/jobs 携带的 fid），在"启动偷取生效
         *           但对方在飞批仍在收尾"的过渡窗口里可能已无对应的
         *           files 行（对方提交段先于本事务删除了它们）。旧 id
         *           直接流进外键列会以 FOREIGN KEY 整批回滚收场（受控
         *           双进程实验 2/2 坐实）；这里在写事务内用一次在场 id
         *           全集作差：死 id 的路径引用
         *           改为复活（重新 upsert 拿新 id，语义=首见文件），死
         *           id 的快照旁路载荷（指纹/哈希）整体丢弃。单写者常态
         *           = 零命中，只剩一次主键列扫描的常数开销。
         */
        void verify_snapshot_liveness_(
            CommitState& st,
            BatchViews&  views,
            FileIdCtx&   reg)
        {
            std::vector<MainPlan>&                   plans = st.plans;
            std::vector<StaleTu>&                    jobs = st.jobs;
            std::vector<RunTu>&                      batch = views.batch;
            const std::unordered_set<cg::db::FileId> live_ids =
                cg::db::all_file_ids(store_);
            std::unordered_set<cg::db::FileId> dead_ids;
            for (const auto& [path, row] : st.row_by_path)
            {
                static_cast<void>(path);
                if (row.id != 0 && !live_ids.contains(row.id))
                {
                    dead_ids.insert(row.id);
                }
            }
            if (dead_ids.empty())
            {
                return;
            }
            std::println(
                std::cerr,
                "ccg: note: {} indexed file row{} vanished "
                "while parsing (concurrent writer) - "
                "re-registering before commit",
                dead_ids.size(),
                dead_ids.size() == 1 ? "" : "s");
            for (auto& [path, row] : st.row_by_path)
            {
                if (!dead_ids.contains(row.id))
                {
                    continue;
                }
                const cg::db::FileId fresh = store_.upsert_file(path);
                reg.new_files.insert(fresh);
                row.id = fresh;
                row.content_hash.reset(); // 新行无哈希记录
            }
            for (auto& [key, row] : st.fold_row)
            {
                static_cast<void>(key);
                if (!dead_ids.contains(row.id))
                {
                    continue;
                }
                if (const auto it = st.row_by_path.find(row.path);
                    it != st.row_by_path.end())
                {
                    row = it->second;
                }
            }
            for (MainPlan& p : plans)
            {
                if (p.fid != 0 && dead_ids.contains(p.fid))
                {
                    p.fid = file_id_of_(reg, st, p.cmd->file);
                }
            }
            for (StaleTu& j : jobs)
            {
                if (j.fid != 0 && dead_ids.contains(j.fid))
                {
                    j.fid = file_id_of_(reg, st, j.cmd->file);
                }
            }
            for (RunTu& tu : batch)
            {
                if (tu.fid != 0 && dead_ids.contains(tu.fid))
                {
                    tu.fid = file_id_of_(reg, st, tu.cmd->file);
                }
            }
            // 波式分解：账本 TU 的 fid 同步复活（等价于批 TU）。
            for (detail::WaveFlush::FlushLedgerTu& lt : fb_.fb_ledger_)
            {
                if (lt.fid != 0 && dead_ids.contains(lt.fid))
                {
                    lt.fid = file_id_of_(reg, st, lt.cmd->file);
                }
            }
            std::erase_if(
                st.fp_writes,
                [&](const cg::db::FingerprintRow& fp)
                { return dead_ids.contains(fp.file_id); });
            std::erase_if(
                st.hash_writes,
                [&](const auto& kv) { return dead_ids.contains(kv.first); });
        }

        /**
         * @brief 提交事务收尾：快照原子写回、四分段计时累加、提交段
         *        墙钟 meta 与进度行打印。
         */
        void commit_tx_epilogue_(
            const std::string&                    coord_holder,
            const detail::DispatchCommitOut&      commit_out,
            std::chrono::steady_clock::time_point t_store0,
            std::chrono::steady_clock::time_point t_a1,
            std::chrono::steady_clock::time_point t_purge1,
            std::chrono::steady_clock::time_point t_b1,
            std::size_t                           batch_size,
            IndexSummary&                         sum)
        {
            // 先库后快照：提交成功后原子替换快照文件（tmp+rename 语义，
            // 旧 mmap 读者继续读旧字节）。写失败只丢加速无正确性影响——
            // 下一批哈希对不上自弃快照。
            persist_dispatch_snapshot(store_, commit_out);
            const auto t_commit1 = std::chrono::steady_clock::now();
            timing_.t_store_a_us_ += detail::phase_us(t_store0, t_a1);
            timing_.t_purge_us_ += detail::phase_us(t_a1, t_purge1);
            timing_.t_store_b_us_ += detail::phase_us(t_purge1, t_b1);
            timing_.t_commit_us_ += detail::phase_us(t_b1, t_commit1);
            if (!coord_holder.empty())
            {
                // 实测提交段墙钟写回 meta：下一次运行的 claim 租约按
                // max(update_lease_ms, 2x) 自适应（见上方租约计算）。
                store_.set_meta(
                    "index_commit_ms",
                    std::to_string(
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            t_commit1 - t_store0)
                            .count()));
            }
            if (opt_.progress)
            {
                std::println(
                    std::cerr,
                    "  store batch: {} TUs (A {:.0f}us, purge "
                    "{:.0f}us, B {:.0f}us, commit {:.0f}us, sweep "
                    "{:.0f}us, contrib read {:.0f}us diff {:.0f}us "
                    "insert {:.0f}us{})",
                    batch_size,
                    timing_.t_store_a_us_,
                    timing_.t_purge_us_,
                    timing_.t_store_b_us_,
                    timing_.t_commit_us_,
                    timing_.t_sweep_us_,
                    timing_.t_contrib_read_us_,
                    timing_.t_contrib_diff_us_,
                    timing_.t_contrib_insert_us_,
                    sum.reachability_sweeps_skipped > 0
                        ? std::format(
                              " [fast-path skipped {}/1 sweep]",
                              sum.reachability_sweeps_skipped)
                        : std::string{});
            }
        }

        /**
         * @brief 提交事务开张前的测试注入：连根删除指定路径的 files
         *        行。
         *
         * @internal 生产零开销：无环境变量即什么都不做。等价于真实
         *           场景里并发清扫进程在解析期提交的短删除事务，而
         *           解析期拿好的 row_by_path 快照原样留着——精确复现
         *           "快照引用已删行"的删-插穿插现场，供陈旧 id 复活
         *           兜底的回归钉住"不应外键失败"。
         */
        void erase_test_victim_before_commit_(CommitState& st)
        {
            if (const auto victim = cg::util::cstd::get_env(
                    "CCG_TEST_INDEX_DELETE_BEFORE_COMMIT");
                victim.has_value() && !victim->empty())
            {
                // 与库内拼写同一归一化（驱动器盘符小写等），否则快照
                // 查找被大小写漂移误伤。
                const auto row =
                    st.row_by_path.find(cg::util::norm_path(*victim));
                if (row != st.row_by_path.end() && row->second.id != 0)
                {
                    store_.erase_file(row->second.id);
                }
            }
        }

        /**
         * @brief 提交段事务内的测试注入：睡眠（可选伪造偷取者）。
         *
         * @internal 生产零开销：无环境变量即什么都不做。复现"提交段
         *           持写锁分钟级"的现场（hook 快速路径与心跳保活据此
         *           成为可断言的事实）；可选在睡眠中途把声明行改写为
         *           伪造偷取者（同连接同事务 UPDATE 合法），钉住"事务
         *           内心跳零行 → 干净 ROLLBACK、库行数不变"。marker
         *           在写事务内、睡眠之前写：e2e 轮询到它即证明提交段
         *           已持有写锁（hook 快速路径的判定前提）。伪造偷取者
         *           带死 pid + 远期租约：本连接的心跳立刻匹配零行
         *           （让位路径可断言），而下一个真实更新者的 pid 探活
         *           把它判死偷回（测试收尾无需手工清行）。
         */
        void hold_commit_for_test_(
            const std::string& coord_holder,
            LeaseBeat&         beat)
        {
            if (const long long hold_ms = cg::util::parse_bounded(
                    cg::util::cstd::get_env("CCG_TEST_INDEX_HOLD_COMMIT_MS"),
                    0);
                hold_ms > 0)
            {
                // marker 在写事务内、睡眠之前写：e2e 轮询到它即证明
                // 提交段已持有写锁（hook 快速路径的判定前提）。
                if (const auto marker =
                        cg::util::cstd::get_env("CCG_TEST_INDEX_CLAIM_MARKER"))
                {
                    std::ofstream out{
                        *marker,
                        std::ios::binary | std::ios::trunc};
                    if (out)
                    {
                        out << coord_holder << "\n";
                    }
                }
                if (cg::util::cstd::get_env("CCG_TEST_INDEX_STEAL_CLAIM")
                        .has_value())
                {
                    // 伪造偷取者带死 pid + 远期租约：本连接的心跳立刻
                    // 匹配零行（让位路径可断言），而下一个真实更新者的
                    // pid 探活把它判死偷回（测试收尾无需手工清行）。
                    store_.exec(
                        "update update_claim set holder = "
                        "'ccg-update:pid:4000000000:t1', lease_until = "
                        "99999999999999 where id = 1");
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{hold_ms});
                lease_beat_(beat);
            }
        }
    };
} // namespace cg::graph
