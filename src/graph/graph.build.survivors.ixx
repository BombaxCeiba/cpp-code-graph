/**
 * @module cg.graph.build.survivors
 *
 * @brief 索引器的幸存者层：条目存活面统计、统一判死规则对账、三锚删除名单
 *        收集。
 *
 * @internal 继承链的一层：继承 cg.graph.build.closure，对外只有
 *           cg.graph.build 的 Indexer。
 */
export module cg.graph.build.survivors;

import std;
import cg.util;
import cg.util.cstd;
import cg.db.schema;
import cg.db.store;
import cg.db.query.dumpkeys;
import cg.extract.model;
import cg.analysis.model;
import cg.graph.waveflush;
import cg.graph.symledger;
import cg.graph.build.files;
import cg.graph.build.closure;

export namespace cg::graph
{
    /**
     * @brief 索引器的幸存者层：条目存活面统计、统一判死规则对账、三锚删除
     *        名单收集。
     */
    class IndexerSurvivors : public IndexerClosure
    {
    public:
        using IndexerClosure::IndexerClosure;

    protected:
        /**
         * @brief 幸存者判定：按“文件存在任一存活 Ok 条目”分账 ok 与 failed，
         *        收集全败文件集与仍持有旧符号的全败播种面。
         *
         * @internal 同一文件可有多条编译条目（不同摘要）。一条成功、一条失
         *           败时，文件留在 ok_entries，不进 all_failed_fids，避免失
         *           败条目整文件清除成功条目刚重建的符号。全部存活条目都失
         *           败且仍有旧符号的文件进 prune_seed_fids 以播种前向闭包。
         *           符号判死不在此逐条目比对，也不在此收集近似末日集：确死
         *           集统一在提交前新鲜度复核之后经 reconcile_certain_dead_ 产
         *           生。
         */
        [[nodiscard]]
        auto collect_survivors_(
            const std::vector<MainPlan>& plans,
            const std::map<std::pair<std::string, std::string>, std::size_t>&
                                         dedup,
            const std::vector<StaleTu>&  jobs,
            const std::vector<TuResult>& results) const -> SurvivorSets
        {
            SurvivorSets out;
            for (std::size_t i = 0; i < jobs.size(); ++i)
            {
                if (jobs[i].fid == 0)
                {
                    continue;
                }
                if (results[i].failure.empty())
                {
                    out.ok_entries.insert(jobs[i].fid);
                }
                else
                {
                    out.failed_entries.insert(jobs[i].fid);
                }
            }
            for (std::size_t i = 0; i < plans.size(); ++i)
            {
                const MainPlan& p = plans[i];
                if (dedup.at(std::pair{p.cmd->file, p.digest}) != i
                    || p.fid == 0 || p.parse)
                {
                    continue; // 重复条目 / 无行 / 已由 job 统计
                }
                if (p.missing || p.failure_skip != nullptr)
                {
                    out.failed_entries.insert(p.fid);
                }
                else
                {
                    out.ok_entries.insert(p.fid); // 历史 Ok，本次 fresh
                }
            }
            for (const cg::db::FileId fid : out.failed_entries)
            {
                if (!out.ok_entries.contains(fid))
                {
                    out.all_failed_fids.insert(fid);
                }
            }
            for (const cg::db::FileId fid : out.all_failed_fids)
            {
                if (!cg::db::file_symbol_keys(store_, fid).empty())
                {
                    out.prune_seed_fids.insert(fid);
                }
            }
            return out;
        }

        /**
         * @brief 文件在本批新提取并集里是否携带非空符号载荷。
         *
         * @internal 全败文件若被其他成功 TU 包含并写入了符号，提交段的全败
         *           清除会跳过它而不撤票；对账的必然撤票清单用同一判据排除
         *           这类文件，保证对账与提交段口径一致。
         */
        [[nodiscard]]
        auto file_carries_fresh_payload_(
            const std::unordered_map<cg::db::FileId, cg::util::StringSet>&
                           fresh_union,
            cg::db::FileId fid) const -> bool
        {
            if (fb_.fb_active_)
            {
                const auto it = fb_.fb_fresh_union_.find(fid);
                return it != fb_.fb_fresh_union_.end() && !it->second.empty();
            }
            const auto it = fresh_union.find(fid);
            return it != fresh_union.end() && !it->second.empty();
        }

        /**
         * @brief 统一判死对账：装配本批新提取并集与必然撤票清单，经唯一判死
         *        规则产出确死集。
         *
         * @internal 对账域是本批成功作业的主文件（哪怕一个自己的符号都没发
         *           射）、本批新提取覆盖到的文件（含分析阶段产出的 lambda 符
         *           号），并上本运行必然撤票清单涉及的文件（抹除文件、盘缺主
         *           文件、全败无载荷文件、摘要退役主文件）。域内一个本批没人
         *           交出来的行，当且仅当给它投过票的每一条条目要么是本批成功
         *           的条目、要么是本运行必然撤票的条目，才收入确死集。必然撤
         *           票清单直接接计划层算好的 retirements 与 erased 以及最新
         *           all_failed_fids，与提交段共用同一份数据来源。本对账跑在
         *           第二遍解析与提交前新鲜度复核之后，第二遍补解析的观察者与
         *           复核重跑的结果均已在成功条目与新提取并集里，真死的键不会
         *           因观察者迟到而漏判，也不会因复核重跑而使用过时的删除名
         *           单。
         */
        [[nodiscard]]
        auto reconcile_certain_dead_(
            const std::vector<StaleTu>&               jobs,
            const std::vector<TuResult>&              results,
            const detail::PathLookup&                 fid_of,
            const std::unordered_set<cg::db::FileId>& erased,
            const std::unordered_set<cg::db::FileId>& all_failed_fids,
            const PlannedRetirements& retirements) -> detail::CertainDeadSymbols
        {
            std::unordered_map<cg::db::FileId, cg::util::StringSet> fresh_union;
            if (!fb_.fb_active_)
            {
                for (std::size_t i = 0; i < jobs.size(); ++i)
                {
                    if (!results[i].failure.empty())
                    {
                        continue;
                    }
                    if (jobs[i].fid != 0)
                    {
                        // 主文件进对账域：空集也是合法的发射面。
                        fresh_union[jobs[i].fid];
                    }
                    for (const cg::extract::SymbolRec& s :
                         results[i].ex.symbols)
                    {
                        const cg::db::FileId f = fid_of(s.file);
                        if (f != 0)
                        {
                            fresh_union[f].insert(s.unique_key);
                        }
                    }
                    for (const cg::analysis::LambdaSymRec& l :
                         results[i].analysis.lambda_symbols)
                    {
                        const bool in_roots =
                            detail::path_in_roots(l.file, collect_opt_.roots);
                        const cg::db::FileId f =
                            in_roots ? fid_of(l.file) : jobs[i].fid;
                        if (f != 0)
                        {
                            fresh_union[f].insert(l.key);
                        }
                    }
                }
            }
            else
            {
                for (const detail::WaveFlush::FlushLedgerTu& lt :
                     fb_.fb_ledger_)
                {
                    if (lt.fid != 0)
                    {
                        // 主文件进对账域：空集也是合法的发射面。
                        fb_.fb_fresh_union_[lt.fid];
                    }
                }
                for (const detail::WaveFlush::FlushLamSlot& ls : fb_.fb_lams_)
                {
                    const bool in_roots =
                        detail::path_in_roots(ls.rec.file, collect_opt_.roots);
                    const cg::db::FileId f = in_roots
                                                 ? fid_of(ls.rec.file)
                                                 : fb_.fb_ledger_[ls.tu].fid;
                    if (f != 0)
                    {
                        fb_.fb_fresh_union_[f].insert(
                            fb_.intern_fb_key_(ls.rec.key));
                    }
                }
            }

            detail::CertainVoters certain;
            certain.ok_entries.reserve(jobs.size());
            for (std::size_t i = 0; i < jobs.size(); ++i)
            {
                if (jobs[i].fid != 0 && results[i].failure.empty())
                {
                    certain.ok_entries.emplace_back(
                        jobs[i].fid,
                        jobs[i].digest);
                }
            }
            std::ranges::sort(certain.ok_entries);
            certain.ok_entries.erase(
                std::unique(
                    certain.ok_entries.begin(),
                    certain.ok_entries.end()),
                certain.ok_entries.end());
            certain.retired_entries = retirements.retired_fingerprints;
            certain.retracted_files.insert(erased.begin(), erased.end());
            certain.retracted_files.insert(
                retirements.missing_main_fids.begin(),
                retirements.missing_main_fids.end());
            for (const cg::db::FileId fid : all_failed_fids)
            {
                if (!file_carries_fresh_payload_(fresh_union, fid))
                {
                    certain.retracted_files.insert(fid);
                }
            }

            std::vector<cg::db::FileId> reconcile_files =
                fb_.fb_active_ ? std::ranges::to<std::vector<cg::db::FileId>>(
                                     std::views::keys(fb_.fb_fresh_union_))
                               : std::ranges::to<std::vector<cg::db::FileId>>(
                                     std::views::keys(fresh_union));
            reconcile_files.insert(
                reconcile_files.end(),
                certain.retracted_files.begin(),
                certain.retracted_files.end());
            for (const auto& [fid, digest] : retirements.retired_fingerprints)
            {
                static_cast<void>(digest);
                reconcile_files.push_back(fid);
            }
            std::ranges::sort(reconcile_files);
            reconcile_files.erase(
                std::unique(reconcile_files.begin(), reconcile_files.end()),
                reconcile_files.end());

            detail::CertainDeadSymbols dead =
                detail::CertainDeadSymbols::reconcile(
                    store_,
                    reconcile_files,
                    [&](cg::db::FileId f, const std::string& key)
                    { return fb_.fresh_union_has_(fresh_union, f, key); },
                    certain);

            if (cg::util::cstd::get_env("CCG_DEBUG_PURGE").has_value())
            {
                try
                {
                    std::println(
                        std::cerr,
                        "PURGE covering_doom domain={} doomed={}",
                        reconcile_files.size(),
                        dead.size());
                }
                catch (...)
                {
                }
            }
            return dead;
        }

        /**
         * @brief 三锚删除：从确死集收集需在派发装载前显式删除的符号行。
         *
         * @internal 参数类型限定为 CertainDeadSymbols，其中的每一行都已经由
         *           唯一判死规则确认没有任何活着的投票者。三锚收集：
         *           1. Extends 实参锚：确死符号的继承出边目标若也在确死集内，
         *              收进删除名单（如 CRTP 基类实例行挂在未编辑模板定义文件
         *              上）；
         *           2. Specializes 反向锚：确死主模板的 specializes 入边源若也
         *              在确死集内，收进删除名单；
         *           3. 父符号锚：确死父符号的全部子行（孙行随 parent_id 外键
         *              级联消失）。
         *           锚是速判通道，票数归零是渐进通道，两者互补。dispatch 开启
         *           时三锚并集去重并把键名落增量捕获名单。
         */
        [[nodiscard]]
        auto collect_dead_symbol_rows_(const detail::CertainDeadSymbols& dead)
            -> std::vector<cg::db::SymId>
        {
            std::vector<cg::db::SymId> dead_symbol_rows;
            for (const cg::db::SymId id : dead)
            {
                const auto row = store_.symbol_row(id);
                if (!row.has_value())
                {
                    continue;
                }
                for (const cg::db::EdgeRow& e :
                     store_.edges_of_raw(id, true, cg::db::EdgeType::Extends))
                {
                    if (dead.contains(e.dst))
                    {
                        dead_symbol_rows.push_back(e.dst);
                    }
                }
                if (row->flags & cg::db::sym_flags::is_template)
                {
                    for (const cg::db::EdgeRow& e : store_.edges_of_raw(
                             id,
                             false,
                             cg::db::EdgeType::Specializes))
                    {
                        if (dead.contains(e.src))
                        {
                            dead_symbol_rows.push_back(e.src);
                        }
                    }
                }
                const auto one = std::array{id};
                for (const cg::db::SymId child :
                     cg::db::child_symbols(store_, one))
                {
                    dead_symbol_rows.push_back(child);
                }
            }
            if (opt_.dispatch)
            {
                // 三锚并集去重（收集面天然重叠；键名单随之去重）。
                std::ranges::sort(dead_symbol_rows);
                dead_symbol_rows.erase(
                    std::unique(
                        dead_symbol_rows.begin(),
                        dead_symbol_rows.end()),
                    dead_symbol_rows.end());
                for (const cg::db::SymId id : dead_symbol_rows)
                {
                    const auto row = store_.symbol_row(id);
                    if (row.has_value())
                    {
                        incr_.incr_doomed_keys_.push_back(row->unique_key);
                        incr_.incr_doomed_names_.push_back(row->name);
                    }
                }
            }
            if (const auto v = cg::util::cstd::get_env("CCG_DEBUG_PURGE");
                v.has_value() && !dead_symbol_rows.empty())
            {
                try
                {
                    std::println(
                        std::cerr,
                        "PURGE dead_row_erase count={} (Extends bases of "
                        "batch-dead symbols)",
                        dead_symbol_rows.size());
                }
                catch (...)
                {
                }
            }
            return dead_symbol_rows;
        }
    };
} // namespace cg::graph
