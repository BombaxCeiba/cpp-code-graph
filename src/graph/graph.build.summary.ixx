/**
 * @module cg.graph.build.summary
 *
 * @brief 索引器的运行收尾层：计数与头级缓存旁路落盘、汇总收尾、干跑
 *        摘要。
 *
 * @internal 继承链的一层：继承 cg.graph.build.survivors，对外只有
 *           cg.graph.build 的 Indexer。
 */
export module cg.graph.build.summary;

import std;
import cg.util;
import cg.util.cstd;
import cg.db.schema;
import cg.db.store;
import cg.db.query.stats;
import cg.extract.model;
import cg.graph.headcache;
import cg.graph.build.model;
import cg.graph.build.files;
import cg.graph.build.digest;
import cg.graph.build.diagnostics;
import cg.graph.build.survivors;

export namespace cg::graph
{
    /**
     * @brief 索引器的运行收尾层：计数与头级缓存旁路落盘、汇总收尾、干跑
     *        摘要。
     */
    class IndexerSummary : public IndexerSurvivors
    {
    public:
        using IndexerSurvivors::IndexerSurvivors;

    protected:
        /**
         * @brief 干跑摘要：模拟包含图修剪，估算将被清扫的文件数。
         *
         * @internal 库内身份走只读单点；库外路径发放负模拟 id（干跑不落
         *           库）。失败/盘缺主文件与 reached 文件的包含行按修剪
         *           语义剔除，其余包含行保留；不可达判定与提交段清扫同
         *           一遍历。
         */
        void dry_run_summary_(
            const std::vector<MainPlan>&                 plans,
            const std::vector<StaleTu>&                  jobs,
            const std::vector<TuResult>&                 results,
            const RunSnapshot&                           snap,
            const detail::PathLookup&                    fid_of,
            const std::unordered_set<cg::db::FileId>&    reached,
            IndexSummary&                                sum,
            const std::chrono::steady_clock::time_point& t0)
        {
            std::vector<std::pair<cg::db::FileId, std::string>> sim_files;
            detail::SimIdIssuer                                 sim_id_of;
            for (const cg::db::FileRow& fr : snap.existing_files)
            {
                sim_files.emplace_back(fr.id, fr.path);
                sim_id_of.ids.emplace(fr.path, fr.id);
            }
            std::unordered_set<cg::db::FileId>                  mentioned;
            std::unordered_set<cg::db::FileId>                  links_purged;
            std::vector<std::pair<cg::db::FileId, std::string>> sim_links;
            for (std::size_t i = 0; i < jobs.size(); ++i)
            {
                if (!results[i].failure.empty())
                {
                    if (jobs[i].fid != 0)
                    {
                        links_purged.insert(jobs[i].fid);
                    }
                    continue;
                }
                for (const cg::extract::SymbolRec& s : results[i].ex.symbols)
                {
                    mentioned.insert(sim_id_of.of(s.file, fid_of));
                }
                for (const cg::extract::IncludeRec& inc :
                     results[i].ex.includes)
                {
                    const cg::db::FileId f = sim_id_of.of(inc.file, fid_of);
                    mentioned.insert(f);
                    if (reached.contains(f) || f < 0)
                    {
                        sim_links.emplace_back(f, inc.target);
                    }
                }
            }
            for (const MainPlan& p : plans)
            {
                if (p.missing && p.fid != 0)
                {
                    links_purged.insert(p.fid);
                }
            }
            for (const cg::db::IncludeLink& link : snap.include_links)
            {
                if ((mentioned.contains(link.includer)
                     && reached.contains(link.includer))
                    || links_purged.contains(link.includer))
                {
                    continue;
                }
                sim_links.emplace_back(link.includer, link.target);
            }
            std::vector<cg::db::FileId> sim_roots;
            sim_roots.reserve(plans.size());
            for (const MainPlan& p : plans)
            {
                sim_roots.push_back(
                    p.fid != 0 ? p.fid : sim_id_of.of(p.cmd->file, fid_of));
            }
            for (const auto& [path, id] : sim_id_of.ids)
            {
                if (id < 0)
                {
                    sim_files.emplace_back(id, path);
                }
            }
            sum.purged_files = static_cast<std::int64_t>(
                detail::unreachable_files(sim_files, sim_links, sim_roots)
                    .size());
            sum.elapsed_seconds = std::chrono::duration<double>(
                                      std::chrono::steady_clock::now() - t0)
                                      .count();
        }

        /**
         * @brief 运行收尾落账：头级缓存与指令摘要旁路落盘、悬解名面打
         *        印、运行 meta、库统计与失败类汇总、批后出队覆盖集。
         *
         * @internal 旁路落盘在提交事务结束之后（缓存行可丢弃再生，失败
         *           静默——绝不影响主流程结果）。失败类聚合计数降序、名
         *           字升序；失败跳过的条目本 run 没有 job 但仍是失败状
         *           态——摘要必须把它们计入失败类，否则会出现"failed > 0
         *           但类为空"。批后出队覆盖集：实际重解析过的每个主 TU
         *           （失败的也算——引擎已处理过它们，保留只会让同一批无
         *           限重跑）加闭包传播触及的既有文件；保守：路径无法确
         *           定的（尚未入库的新头文件）不放入；盘缺主文件不进
         *           jobs（无从解析），但引擎已把它们处理成 Failed，不
         *           纳入会让同一队列条目永远无法出队、反复重跑。历史失败
         *           跳过的条目同理纳入：也是引擎对条目做出的终态判定，
         *           索引收尾把追轮并入总汇总时按覆盖集对照命令清单，才
         *           能把它们与"从未解析"分开。批后出队判定不受影响：队
         *           列路径都是种子，种子一律强制重试，不会以历史失败跳
         *           过的形态出现。
         */
        void persist_run_counters_(
            const RunSnapshot&                        snap,
            const FileGraph&                          g,
            const ContentScan&                        content_scan,
            const BatchPlans&                         batch,
            const std::vector<StaleTu>&               jobs,
            const std::vector<TuResult>&              results,
            const std::unordered_set<cg::db::FileId>& reached,
            IndexSummary&                             sum)
        {
            if (!opt_.dry_run)
            {
                if (hc_.headcache_)
                {
                    std::vector<cg::db::FileId> invalidate{
                        content_scan.content_dirty.begin(),
                        content_scan.content_dirty.end()};
                    invalidate.insert(
                        invalidate.end(),
                        content_scan.erased.begin(),
                        content_scan.erased.end());
                    const auto resolve =
                        [&](const std::string& p) -> cg::db::FileId
                    {
                        const auto it = snap.row_by_path.find(p);
                        return it == snap.row_by_path.end() ? cg::db::FileId{0}
                                                            : it->second.id;
                    };
                    hc_.headcache_->persist(store_, resolve, invalidate);
                    const headcache::Stats hc = hc_.headcache_->stats();
                    sum.headcache_lookups = hc.lookups;
                    sum.headcache_hits = hc.hits;
                    sum.headcache_records = hc.records;
                    if (opt_.progress
                        || cg::util::cstd::get_env("CCG_DEBUG_C1").has_value())
                    {
                        try
                        {
                            std::println(
                                std::cerr,
                                "  {}",
                                hc_.headcache_->debug_line());
                        }
                        catch (...)
                        {
                        }
                    }
                }
                if (!hc_.c1_digest_writes_.empty())
                {
                    store_.file_instr_digest_store(hc_.c1_digest_writes_);
                }
                store_.set_meta(
                    "c1_normal_changes",
                    std::to_string(sum.c1_normal_changes));
                store_.set_meta(
                    "c1_instr_changes",
                    std::to_string(sum.c1_instr_changes));
                store_.set_meta(
                    "c1_first_seen",
                    std::to_string(sum.c1_first_seen));
            }

            if (opt_.progress && !syms_.unresolved_names_.empty())
            {
                std::vector<std::pair<std::string, std::int64_t>> top(
                    syms_.unresolved_names_.begin(),
                    syms_.unresolved_names_.end());
                std::ranges::sort(
                    top,
                    [](const auto& a, const auto& b)
                    {
                        return a.second != b.second ? a.second > b.second
                                                    : a.first < b.first;
                    });
                const std::size_t shown = std::min<std::size_t>(top.size(), 10);
                std::println(
                    std::cerr,
                    "  unresolved targets, name in library but no match "
                    "(top {} of {}):",
                    shown,
                    top.size());
                for (std::size_t i = 0; i < shown; ++i)
                {
                    std::println(
                        std::cerr,
                        "    {:>5}  {}",
                        top[i].second,
                        top[i].first);
                }
            }
            if (opt_.progress && !syms_.unknown_names_.empty())
            {
                std::int64_t total = 0;
                for (const auto& [name, n] : syms_.unknown_names_)
                {
                    total += n;
                }
                std::vector<std::pair<std::string, std::int64_t>> top(
                    syms_.unknown_names_.begin(),
                    syms_.unknown_names_.end());
                std::ranges::sort(
                    top,
                    [](const auto& a, const auto& b)
                    {
                        return a.second != b.second ? a.second > b.second
                                                    : a.first < b.first;
                    });
                const std::size_t shown = std::min<std::size_t>(top.size(), 10);
                std::println(
                    std::cerr,
                    "  unresolved targets, no project symbol of that name "
                    "(top {} of {}, {} drops):",
                    shown,
                    top.size(),
                    total);
                for (std::size_t i = 0; i < shown; ++i)
                {
                    std::println(
                        std::cerr,
                        "    {:>5}  {}",
                        top[i].second,
                        top[i].first);
                }
            }

            store_.set_meta(
                "last_index_at",
                cg::util::cstd::iso8601_utc_timestamp());
            // 本运行阶段 B 的悬解丢弃计数落盘：口径＝本运行发射后解析失败的
            // 边发射数（全量运行也有——外部/未知被调用者是语料固有，同一棵树
            // 全量与增量的库终态逐行一致，此键只是把 stdout/JSON 的既有数字
            // 变成库里可查的每运行事实，避免跨运行对比时误读）。收敛批不解析
            // 任何 TU，由 converge_dispatch 归零，防止旧值冒充当前态。
            store_.set_meta(
                "edges_unresolved_dropped",
                std::to_string(sum.unresolved));
            if (!opt_.compile_db_path.empty())
            {
                store_.set_meta("compile_db_path", opt_.compile_db_path);
            }
            if (!opt_.roots.empty())
            {
                store_.set_meta("project_root", opt_.roots.front());
            }

            const cg::db::Stats st = cg::db::stats(store_);
            sum.symbols = st.symbols;
            sum.edges = st.edges;
            sum.includes = st.includes;
            sum.imports = st.imports;
            // 计数口径与 `ccg stats` 一致：表内实际行数，而不是写下标次数
            // （头文件在多个 TU 重复分析后由 UNIQUE 约束去重）。
            sum.type_hints = st.type_hints;
            sum.call_sites = st.call_sites;
            {
                std::map<std::string, std::int64_t> classes;
                for (const TuResult& res : results)
                {
                    if (!res.failure.empty())
                    {
                        ++classes[std::string{
                            detail::failure_class_of(res.failure)}];
                    }
                }
                for (std::size_t i = 0; i < batch.plans.size(); ++i)
                {
                    const MainPlan& p = batch.plans[i];
                    if (p.failure_skip == nullptr || p.parse
                        || batch.dedup.at(std::pair{p.cmd->file, p.digest})
                               != i)
                    {
                        continue;
                    }
                    const std::string& cls = p.failure_skip->failure_class;
                    ++classes[cls.empty() ? "parse-failed" : cls];
                }
                sum.failure_classes.assign(classes.begin(), classes.end());
                if (const auto it = classes.find("pch-unusable");
                    it != classes.end())
                {
                    sum.pch_unusable = it->second;
                }
                std::ranges::sort(
                    sum.failure_classes,
                    [](const auto& a, const auto& b)
                    {
                        return a.second != b.second ? a.second > b.second
                                                    : a.first < b.first;
                    });
            }
            for (int i = 0; i < cg::db::edge_type_count; ++i)
            {
                sum.edges_by_type[i] = st.edges_by_type[i];
            }

            {
                cg::util::StringSet covered;
                covered.reserve(reached.size() + jobs.size());
                for (const cg::db::FileId f : reached)
                {
                    if (const auto it = g.path_of.find(f);
                        it != g.path_of.end())
                    {
                        covered.insert(it->second);
                    }
                }
                for (const StaleTu& job : jobs)
                {
                    covered.insert(job.cmd->file);
                }
                for (const MainPlan& plan : batch.plans)
                {
                    if (plan.missing || plan.failure_skip != nullptr)
                    {
                        covered.insert(plan.cmd->file);
                    }
                }
                sum.covered_files.assign(covered.begin(), covered.end());
                std::ranges::sort(sum.covered_files);
            }
        }

        /**
         * @brief run 收尾：耗时汇总、进度行 timing totals 与库体积
         *        量测。
         */
        void finalize_run_summary_(
            std::chrono::steady_clock::time_point t0,
            IndexSummary&                         sum)
        {
            const auto t1 = std::chrono::steady_clock::now();
            sum.elapsed_seconds =
                std::chrono::duration<double>(t1 - t0).count();
            if (opt_.progress)
            {
                if (fb_.fb_waves_ > 0)
                {
                    std::println(
                        std::cerr,
                        "  timing totals: parse {:.0f}us "
                        "visit {:.0f}us collect {:.0f}us flush {} waves "
                        "{:.0f}us storeA {:.0f}us "
                        "purge {:.0f}us storeB {:.0f}us commit {:.0f}us "
                        "sweep {:.0f}us",
                        timing_.t_parse_us_,
                        timing_.t_visit_us_,
                        timing_.t_collect_us_,
                        fb_.fb_waves_,
                        fb_.t_flush_us_,
                        timing_.t_store_a_us_,
                        timing_.t_purge_us_,
                        timing_.t_store_b_us_,
                        timing_.t_commit_us_,
                        timing_.t_sweep_us_);
                }
                else
                {
                    std::println(
                        std::cerr,
                        "  timing totals: parse {:.0f}us "
                        "visit {:.0f}us collect {:.0f}us storeA {:.0f}us "
                        "purge {:.0f}us storeB {:.0f}us commit {:.0f}us "
                        "sweep {:.0f}us",
                        timing_.t_parse_us_,
                        timing_.t_visit_us_,
                        timing_.t_collect_us_,
                        timing_.t_store_a_us_,
                        timing_.t_purge_us_,
                        timing_.t_store_b_us_,
                        timing_.t_commit_us_,
                        timing_.t_sweep_us_);
                }
            }
            if (!opt_.db_path.empty() && opt_.db_path != ":memory:")
            {
                std::int64_t    bytes = 0;
                std::error_code ec;
                if (const auto size =
                        std::filesystem::file_size(opt_.db_path, ec);
                    !ec)
                {
                    bytes += static_cast<std::int64_t>(size);
                }
                ec.clear();
                if (const auto size =
                        std::filesystem::file_size(opt_.db_path + "-wal", ec);
                    !ec)
                {
                    bytes += static_cast<std::int64_t>(size);
                }
                sum.db_size_bytes = bytes;
            }
        }
    };
} // namespace cg::graph
