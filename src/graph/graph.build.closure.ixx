/**
 * @module cg.graph.build.closure
 *
 * @brief 索引器的闭包扩张层：重写集闭包、种子闭包、末日闭包、包含差
 *        种子与配置变更域的第二遍补解析。
 *
 * @internal 继承链的一层：继承 cg.graph.build.pool，对外只有
 *           cg.graph.build 的 Indexer。
 */
export module cg.graph.build.closure;

import std;
import cg.util;
import cg.util.cstd;
import cg.db.schema;
import cg.db.query.stats;
import cg.extract.model;
import cg.graph.waveflush;
import cg.graph.build.model;
import cg.graph.build.files;
import cg.graph.build.digest;
import cg.graph.build.pool;

export namespace cg::graph
{
    /**
     * @brief 索引器的闭包扩张层：重写集闭包、种子闭包、末日闭包、包含差
     *        种子与配置变更域的第二遍补解析。
     */
    class IndexerClosure : public IndexerPool
    {
    public:
        using IndexerPool::IndexerPool;

    protected:
        /**
         * @brief 反向闭包扩张：种子及其包含者们并入 reached。
         *
         * @internal walked 是本运行的访问去重集（多次扩张间共享）。
         */
        void expand_closure_(
            const std::
                unordered_map<cg::db::FileId, std::vector<cg::db::FileId>>& rev,
            std::unordered_set<cg::db::FileId>& walked,
            std::unordered_set<cg::db::FileId>& reached,
            const std::vector<cg::db::FileId>&  seed_list)
        {
            std::vector<cg::db::FileId> queue;
            for (const cg::db::FileId f : seed_list)
            {
                if (walked.insert(f).second)
                {
                    reached.insert(f);
                    queue.push_back(f);
                }
            }
            while (!queue.empty())
            {
                const cg::db::FileId f = queue.back();
                queue.pop_back();
                if (const auto it = rev.find(f); it != rev.end())
                {
                    for (const cg::db::FileId includer : it->second)
                    {
                        if (walked.insert(includer).second)
                        {
                            reached.insert(includer);
                            queue.push_back(includer);
                        }
                    }
                }
            }
        }

        /**
         * @brief 重写域种子装配与闭包扩展：批内重解析条目与强制全量
         *        沿反向包含边展开，内容脏/抹除集随后并入；闭包内的
         *        存活条目翻位重解析并计入 stale。
         */
        void expand_rewrite_closure_(
            std::vector<MainPlan>& plans,
            const std::map<std::pair<std::string, std::string>, std::size_t>&
                               dedup,
            const RunSnapshot& snap,
            const std::
                unordered_map<cg::db::FileId, std::vector<cg::db::FileId>>& rev,
            const std::unordered_set<cg::db::FileId>& content_dirty,
            const std::unordered_set<cg::db::FileId>& erased,
            IndexSummary&                             sum,
            std::unordered_set<cg::db::FileId>&       walked,
            std::unordered_set<cg::db::FileId>&       reached)
        {
            const std::vector<cg::db::FileRow>& existing_files =
                snap.existing_files;
            const bool                  force_all = snap.force_all;
            std::vector<cg::db::FileId> rewrite_seeds;
            for (std::size_t i = 0; i < plans.size(); ++i)
            {
                const auto key = std::pair{plans[i].cmd->file, plans[i].digest};
                if (dedup.at(key) != i || plans[i].missing || !plans[i].parse)
                {
                    continue;
                }
                if (plans[i].fid != 0)
                {
                    rewrite_seeds.push_back(plans[i].fid);
                }
            }
            if (force_all)
            {
                rewrite_seeds.reserve(
                    rewrite_seeds.size() + existing_files.size());
                for (const cg::db::FileRow& fr : existing_files)
                {
                    rewrite_seeds.push_back(fr.id);
                }
            }
            expand_closure_(rev, walked, reached, rewrite_seeds);
            expand_closure_(
                rev,
                walked,
                reached,
                {content_dirty.begin(), content_dirty.end()});
            expand_closure_(
                rev,
                walked,
                reached,
                {erased.begin(), erased.end()});

            for (std::size_t i = 0; i < plans.size(); ++i)
            {
                const auto key = std::pair{plans[i].cmd->file, plans[i].digest};
                if (dedup.at(key) != i || plans[i].missing)
                {
                    continue;
                }
                if (plans[i].fid != 0 && !plans[i].parse
                    && reached.contains(plans[i].fid))
                {
                    plans[i].parse = true;
                    ++sum.stale;
                    --sum.skipped;
                }
            }
        }

        /**
         * @brief 本批全部观察者都在批内的非重写文件：未解析调用表对它们按
         *        整文件清除重写处理。
         *
         * @internal 重写规则只在文件是种子时才保证“观察它的每个翻译单元都
         *           在批次中”。主文件重解析而它包含的头不是种子时，头的观察
         *           者同样全在批内，头的站点行却按“内容与观察者集合未变”原
         *           样保留；编译命令一变（包含路径、宏定义），同一份头文件就
         *           会产生不同的观察。未解析调用表没有出现计数可沿，这类文
         *           件的行只有按重写文件的口径清除并重写才与全量重建一致。
         *           观察者按运行前包含图取：不在批内的主文件沿包含边走到的
         *           一切都有观察者不在批内。候选只取本批主文件走得到、且本批
         *           写过符号或包含指令的文件（预编译头装载进来的声明没有包含
         *           边，不在其中），重写集与新建文件另有整文件清除。
         * @param walked_files 本批写过符号或包含指令的文件的新鲜键集（这里
         *                      只取它的键）。
         * @return 文件编号集合。
         */
        [[nodiscard]]
        auto collect_reobserved_files_(
            const CommitState& st,
            const BatchViews&  views,
            const FileIdCtx&   reg,
            const std::unordered_map<
                cg::db::FileId,
                std::vector<cg::db::StrId>>& walked_files)
            -> std::unordered_set<cg::db::FileId>
        {
            std::unordered_set<cg::db::FileId> batch_fids;
            std::unordered_set<cg::db::FileId> outside_fids;
            for (const TuView& tv : views.tu_views)
            {
                batch_fids.insert(tv.fid);
            }
            for (const MainPlan& p : st.plans)
            {
                if (p.fid != 0 && !batch_fids.contains(p.fid))
                {
                    outside_fids.insert(p.fid);
                }
            }
            // 两路走查的播种去重集与种子列表各用各的（共用去重集会让后一路
            // 漏掉前一路到过的文件），这里只取到达集。
            std::unordered_set<cg::db::FileId> observed_outside;
            {
                std::unordered_set<cg::db::FileId> seeded;
                std::vector<cg::db::FileId>        seeds;
                seed_closure_(
                    st.fwd,
                    seeded,
                    seeds,
                    observed_outside,
                    {outside_fids.begin(), outside_fids.end()});
            }
            std::unordered_set<cg::db::FileId> included_by_batch;
            {
                std::unordered_set<cg::db::FileId> seeded;
                std::vector<cg::db::FileId>        seeds;
                seed_closure_(
                    st.fwd,
                    seeded,
                    seeds,
                    included_by_batch,
                    {batch_fids.begin(), batch_fids.end()});
            }
            std::unordered_set<cg::db::FileId> out;
            for (const auto& walked : walked_files)
            {
                const cg::db::FileId fid = walked.first;
                if (included_by_batch.contains(fid)
                    && !observed_outside.contains(fid)
                    && !site_rebuilt_(views, reg, fid))
                {
                    out.insert(fid);
                }
            }
            return out;
        }

        /**
         * @brief 前向闭包播种：种子及其解析目标们并入 seeds 与 reached。
         *
         * @internal seeded 是播种去重集（多次播种间共享）；死者社会关系
         *           种子收集（doomed 的边站点/定义文件塞 seeds 引发解
         *           析）已删——跨文件影响由分析层全站点重做兜住。
         */
        void seed_closure_(
            const std::
                unordered_map<cg::db::FileId, std::vector<cg::db::FileId>>& fwd,
            std::unordered_set<cg::db::FileId>& seeded,
            std::vector<cg::db::FileId>&        seeds,
            std::unordered_set<cg::db::FileId>& reached,
            const std::vector<cg::db::FileId>&  roots)
        {
            std::vector<cg::db::FileId> queue;
            for (const cg::db::FileId f : roots)
            {
                if (seeded.insert(f).second)
                {
                    seeds.push_back(f);
                    reached.insert(f);
                    queue.push_back(f);
                }
            }
            while (!queue.empty())
            {
                const cg::db::FileId f = queue.back();
                queue.pop_back();
                if (const auto it = fwd.find(f); it != fwd.end())
                {
                    for (const cg::db::FileId t : it->second)
                    {
                        if (seeded.insert(t).second)
                        {
                            seeds.push_back(t);
                            reached.insert(t);
                            queue.push_back(t);
                        }
                    }
                }
            }
        }

        /**
         * @brief 死者播种与摘要退役：抹除/失败/盘缺/全败清除的前向闭包
         *        播种，主文件条目整组退役与摘要退役（stored != live）
         *        判定。
         *
         * @internal failure_skip 绝不播种前向闭包（那正是 633 TU 波次的
         *           来源）；只有"全部存活条目失败且仍有旧符号"的清除才
         *           需要播种，让共享头的出现计数扣掉死 TU 的那一份
         *           bump。摘要退役的主文件是旧观察者的退出者之一，计数
         *           增量合并的丢失名单要把它们算上（幻影观察者防误并）。
         *           主文件条目整组退役标记是可达性清扫快路径的输入之一
         *           （见 CommitState::main_entries_retired 的说明）。
         */
        auto expand_doomed_closure_(
            const std::vector<MainPlan>& plans,
            const std::vector<StaleTu>&  jobs,
            const std::vector<TuResult>& results,
            const RunSnapshot&           snap,
            const std::map<std::pair<std::string, std::string>, std::size_t>&
                                                      dedup,
            const std::unordered_set<cg::db::FileId>& erased,
            const std::unordered_set<cg::db::FileId>& prune_seed_fids,
            const std::
                unordered_map<cg::db::FileId, std::vector<cg::db::FileId>>& fwd,
            std::unordered_set<cg::db::FileId>& reached) -> DoomedSeeds
        {
            DoomedSeeds out;
            for (const cg::db::IncludeLink& link : snap.include_links)
            {
                out.old_includes[link.includer].push_back(link.target);
            }
            for (const cg::db::FileId f : erased)
            {
                seed_closure_(fwd, out.seeded, out.seeds, reached, {f});
            }
            for (std::size_t i = 0; i < jobs.size(); ++i)
            {
                if (!results[i].failure.empty() && jobs[i].fid != 0)
                {
                    seed_closure_(
                        fwd,
                        out.seeded,
                        out.seeds,
                        reached,
                        {jobs[i].fid});
                }
            }
            for (const cg::db::FileId fid : prune_seed_fids)
            {
                seed_closure_(fwd, out.seeded, out.seeds, reached, {fid});
            }
            for (const MainPlan& p : plans)
            {
                if (p.missing && p.fid != 0)
                {
                    seed_closure_(fwd, out.seeded, out.seeds, reached, {p.fid});
                }
            }
            {
                std::unordered_map<cg::db::FileId, std::size_t> live_entries;
                for (const auto& entry : dedup)
                {
                    const cg::db::FileId fid = detail::entry_main_fid(
                        snap.row_by_path,
                        snap.drift_row,
                        entry.first.first);
                    if (fid != 0)
                    {
                        ++live_entries[fid];
                    }
                }
                for (const auto& [fid, rows] : snap.fp_by_file)
                {
                    std::size_t stored = 0;
                    for (const cg::db::FingerprintRow& fp : rows)
                    {
                        stored += fp.cmd_digest.empty() ? 0U : 1U;
                    }
                    if (stored > 0 && live_entries[fid] == 0)
                    {
                        out.main_entries_retired = true;
                    }
                    if (stored != live_entries[fid])
                    {
                        out.retired_digest_fids.insert(fid);
                        seed_closure_(
                            fwd,
                            out.seeded,
                            out.seeds,
                            reached,
                            {fid});
                    }
                }
            }
            return out;
        }

        /**
         * @brief 包含差种子收集与观察者增量合并（形态一载体）。
         *
         * @internal 先盘点本运行「失去观察者」的目标文件（抹除/失败/盘
         *           缺/摘要退役的包含者的旧包含目标）。新增观察者（包含
         *           差量 add）的目标若不在任何丢失名单上且内容未变，无
         *           需拉全闭包重解析——新增 TU 的贡献走 occurrences
         *           bump-upsert（提交段 site_writable 的 bump_feed 补充
         *           集），其余观察者的行原样保留。计数增量合并的安全门
         *           （五条全过才放行）：目标内容未变、未被抹除、无任何
         *           观察者退出、尚不在重写集、缓存通道在开；任何一条不
         *           过都回退既有全闭包重解析（正确性优先）。
         *
         *           默认关（CCG_HEADCACHE_INCLUDE_MERGE=1 开启）：增量等
         *           价测试（incr.equiv.*）钉住的全闭包重解析语义在本路
         *           径下有边集差（含 friend_of/uses 的行级出入与
         *           occurrences 口径），等价性未收敛前不进默认路径——宁
         *           可漏收益不错语义。
         */
        void collect_include_diff_seeds_(
            const RunSnapshot&                        snap,
            const FileGraph&                          g,
            const std::vector<StaleTu>&               jobs,
            const std::vector<TuResult>&              results,
            const std::vector<MainPlan>&              plans,
            const std::unordered_set<cg::db::FileId>& erased,
            const std::unordered_set<cg::db::FileId>& all_failed_fids,
            const std::unordered_set<cg::db::FileId>& retired_digest_fids,
            const std::unordered_set<cg::db::FileId>& content_dirty,
            const std::
                unordered_map<cg::db::FileId, std::vector<cg::db::FileId>>& fwd,
            std::unordered_set<cg::db::FileId>& reached,
            DoomedSeeds&                        seed_domain)
        {
            const bool include_merge_on =
                cg::util::cstd::get_env("CCG_HEADCACHE_INCLUDE_MERGE")
                == std::optional<std::string>{"1"};
            std::unordered_map<cg::db::FileId, std::size_t> lost_targets;
            {
                std::vector<cg::db::FileId> lost_includers{
                    erased.begin(),
                    erased.end()};
                for (std::size_t i = 0; i < jobs.size(); ++i)
                {
                    if (!results[i].failure.empty() && jobs[i].fid != 0)
                    {
                        lost_includers.push_back(jobs[i].fid);
                    }
                }
                for (const MainPlan& p : plans)
                {
                    if (p.missing && p.fid != 0)
                    {
                        lost_includers.push_back(p.fid);
                    }
                }
                for (const cg::db::FileId fid : all_failed_fids)
                {
                    lost_includers.push_back(fid);
                }
                for (const cg::db::FileId fid : retired_digest_fids)
                {
                    lost_includers.push_back(fid);
                }
                for (const cg::db::FileId fid : lost_includers)
                {
                    const auto pit = g.path_of.find(fid);
                    if (pit == g.path_of.end())
                    {
                        continue;
                    }
                    for (const std::string& t : seed_domain.old_includes[fid])
                    {
                        for (const cg::db::FileId target :
                             g.resolver.resolve(t, pit->second))
                        {
                            ++lost_targets[target];
                        }
                    }
                }
            }
            cg::util::StringMap<std::vector<std::string>> fresh_by_path;
            if (fb_.fb_active_)
            {
                // 波式分解：包含差原料在账本（搬运序=现状 jobs 序）。
                for (const detail::WaveFlush::FlushLedgerTu& lt :
                     fb_.fb_ledger_)
                {
                    for (const cg::extract::IncludeRec& inc : lt.includes)
                    {
                        fresh_by_path[inc.file].emplace_back(inc.target);
                    }
                }
            }
            else
            {
                for (std::size_t i = 0; i < jobs.size(); ++i)
                {
                    if (!results[i].failure.empty())
                    {
                        continue;
                    }
                    for (const cg::extract::IncludeRec& inc :
                         results[i].ex.includes)
                    {
                        fresh_by_path[inc.file].emplace_back(inc.target);
                    }
                }
            }
            for (const auto& [path, targets] : fresh_by_path)
            {
                const auto           row_it = snap.row_by_path.find(path);
                const cg::db::FileId fid =
                    row_it == snap.row_by_path.end() ? 0 : row_it->second.id;
                const bool changed_file = fid == 0 || reached.contains(fid);
                if (!changed_file)
                {
                    continue;
                }
                std::unordered_set<cg::db::FileId> now_ids;
                for (const std::string& t : targets)
                {
                    for (const cg::db::FileId f : g.resolver.resolve(t, path))
                    {
                        now_ids.insert(f);
                    }
                }
                std::unordered_set<cg::db::FileId> old_ids;
                if (fid != 0)
                {
                    for (const std::string& t : seed_domain.old_includes[fid])
                    {
                        for (const cg::db::FileId f :
                             g.resolver.resolve(t, path))
                        {
                            old_ids.insert(f);
                        }
                    }
                }
                for (const cg::db::FileId f : now_ids)
                {
                    if (!old_ids.contains(f))
                    {
                        const auto pit = g.path_of.find(f);
                        if (const auto v =
                                cg::util::cstd::get_env("CCG_DEBUG_PURGE");
                            v.has_value())
                        {
                            try
                            {
                                std::println(
                                    std::cerr,
                                    "PURGE include_diff add target fid={} "
                                    "path='{}' includer='{}'",
                                    f,
                                    pit != g.path_of.end() ? pit->second
                                                           : std::string{"?"},
                                    path);
                            }
                            catch (...)
                            {
                            }
                        }
                        const bool mergeable =
                            include_merge_on && hc_.headcache_.has_value()
                            && !content_dirty.contains(f) && !erased.contains(f)
                            && !lost_targets.contains(f) && !reached.contains(f)
                            && pit != g.path_of.end();
                        if (mergeable)
                        {
                            hc_.bump_feed_.insert(f);
                            if (cg::util::cstd::get_env("CCG_DEBUG_PURGE")
                                    .has_value())
                            {
                                try
                                {
                                    std::println(
                                        std::cerr,
                                        "PURGE include_diff add-merge "
                                        "fid={} path='{}'",
                                        f,
                                        pit->second);
                                }
                                catch (...)
                                {
                                }
                            }
                            continue;
                        }
                        seed_closure_(
                            fwd,
                            seed_domain.seeded,
                            seed_domain.seeds,
                            reached,
                            {f});
                    }
                }
                for (const cg::db::FileId f : old_ids)
                {
                    if (!now_ids.contains(f))
                    {
                        if (const auto v =
                                cg::util::cstd::get_env("CCG_DEBUG_PURGE");
                            v.has_value())
                        {
                            const auto pit = g.path_of.find(f);
                            try
                            {
                                std::println(
                                    std::cerr,
                                    "PURGE include_diff drop target fid={} "
                                    "path='{}' includer='{}'",
                                    f,
                                    pit != g.path_of.end() ? pit->second
                                                           : std::string{"?"},
                                    path);
                            }
                            catch (...)
                            {
                            }
                        }
                        seed_closure_(
                            fwd,
                            seed_domain.seeded,
                            seed_domain.seeds,
                            reached,
                            {f});
                    }
                }
            }
        }

        /**
         * @brief 配置变更域的第二遍解析（解析范围封死规则的合法扩张）。
         *
         * @internal seeds 此刻只含编译库/包含图/内容变更驱动的种子（抹
         *           除/失败/盘缺/摘要退役的前向闭包、包含差目标）——名
         *           字桶全塞与死者社会关系种子已删，分析层判定无权出现
         *           在这里。种子的观察者闭包拉满后统一翻位补解析。
         *           run_parse_pool_ 按基线只跑新增尾部。
         */
        void run_config_change_pass2_(
            std::vector<MainPlan>& plans,
            const std::map<std::pair<std::string, std::string>, std::size_t>&
                                   dedup,
            std::vector<StaleTu>&  jobs,
            std::vector<TuResult>& results,
            const std::
                unordered_map<cg::db::FileId, std::vector<cg::db::FileId>>& rev,
            std::unordered_set<cg::db::FileId>&     walked,
            std::unordered_set<cg::db::FileId>&     reached,
            const std::vector<cg::db::FileId>&      seeds,
            const std::string&                      engine_token,
            const cg::util::StringMap<std::string>& producer_std_of,
            const detail::PathLookup&               fid_of,
            IndexSummary&                           sum)
        {
            expand_closure_(rev, walked, reached, seeds);
            if (const auto v = cg::util::cstd::get_env("CCG_DEBUG_PURGE");
                v.has_value())
            {
                try
                {
                    std::println(
                        std::cerr,
                        "PURGE after_expand seeds={} reached={}",
                        seeds.size(),
                        reached.size());
                }
                catch (...)
                {
                }
            }
            std::size_t added = 0;
            for (std::size_t i = 0; i < plans.size(); ++i)
            {
                const auto key = std::pair{plans[i].cmd->file, plans[i].digest};
                if (dedup.at(key) != i || plans[i].missing)
                {
                    continue;
                }
                if (plans[i].fid != 0 && !plans[i].parse
                    && reached.contains(plans[i].fid))
                {
                    plans[i].parse = true;
                    ++sum.stale;
                    --sum.skipped;
                    add_job_(jobs, results, plans[i]);
                    sum.dirty_bytes +=
                        static_cast<std::int64_t>(plans[i].st.size);
                    ++added;
                }
            }
            if (added > 0 && !opt_.dry_run)
            {
                if (const auto v = cg::util::cstd::get_env("CCG_DEBUG_PURGE");
                    v.has_value())
                {
                    try
                    {
                        std::println(
                            std::cerr,
                            "PURGE second_wave added_jobs={} total_stale={}",
                            added,
                            sum.stale);
                    }
                    catch (...)
                    {
                    }
                }
                run_parse_pool_(
                    jobs,
                    results,
                    sum,
                    engine_token,
                    producer_std_of,
                    fid_of);
            }
        }
    };
} // namespace cg::graph
