/**
 * @module cg.graph.build.survivors
 *
 * @brief 索引器的幸存者层：存活判定、新鲜文件对账与并集、终态复核、
 *        名字桶升级。
 *
 * @internal 继承链的一层：继承 cg.graph.build.closure，对外只有
 *           cg.graph.build 的 Indexer。
 */
export module cg.graph.build.survivors;

import std;
import cg.util;
import cg.util.cstd;
import cg.db;
import cg.extract;
import cg.graph.waveflush;
import cg.graph.build.files;
import cg.graph.build.closure;

export namespace cg::graph
{
    /**
     * @brief 索引器的幸存者层：存活判定、新鲜文件对账与并集、终态复核、
     *        名字桶升级。
     */
    class IndexerSurvivors : public IndexerClosure
    {
    public:
        using IndexerClosure::IndexerClosure;

    protected:
        /**
         * @brief 幸存者判定与符号末日收集：按"文件存在任一存活 Ok 条目"
         *        分账 ok/failed，收集末日集与全败/播种面。
         *
         * @internal 同一文件可有多条编译条目（不同摘要）。一条成功、一
         *           条失败时，失败条目不得退役成功条目刚重建的符号：那
         *           会把符号末日经边站点扩散到整语料（参考语料实测 11
         *           个失败条目 → 61179 个符号 → 679 TU）。成功 job 的键
         *           缺席末日（波式=账本 keep 集 intern 化判定，幂等回
         *           查）；失败且无存活 Ok 条目的文件整体末日。全部存活
         *           条目都失败、但仍有旧符号的文件（成功条目已移出编译
         *           库）整体清除并播种闭包——参考语料那 3 个"一条成功一
         *           条失败"的文件不满足此条件（ok_entries 非空），因此
         *           不会触发级联。级联子（父末日带子）在此收口。
         */
        auto collect_survivors_(
            const std::vector<MainPlan>& plans,
            const std::map<std::pair<std::string, std::string>, std::size_t>&
                                                      dedup,
            const std::vector<StaleTu>&               jobs,
            const std::vector<TuResult>&              results,
            const std::unordered_set<cg::db::FileId>& erased) -> SurvivorSets
        {
            SurvivorSets out;
            for (const cg::db::FileId f : erased)
            {
                doom_symbols_of_file_(out.doomed, f);
            }
            for (const MainPlan& p : plans)
            {
                if (p.missing && p.fid != 0)
                {
                    doom_symbols_of_file_(out.doomed, p.fid);
                }
            }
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
                if (p.missing)
                {
                    out.failed_entries.insert(p.fid);
                }
                else if (p.failure_skip != nullptr)
                {
                    out.failed_entries.insert(p.fid);
                }
                else
                {
                    out.ok_entries.insert(p.fid); // 历史 Ok，本次 fresh
                }
            }
            for (std::size_t i = 0; i < jobs.size(); ++i)
            {
                if (results[i].failure.empty())
                {
                    // 波式分解：keep 集已 intern 化进账本（升序唯一键
                    // 号），与现状的串集合同判定（幂等回查）。
                    if (fb_.fb_active_)
                    {
                        // 账本按 job 序追加，游标同序推进。
                        while (fb_.fb_keep_cursor_ < fb_.fb_ledger_.size()
                               && fb_.fb_ledger_[fb_.fb_keep_cursor_].job < i)
                        {
                            ++fb_.fb_keep_cursor_;
                        }
                        if (fb_.fb_keep_cursor_ < fb_.fb_ledger_.size()
                            && fb_.fb_ledger_[fb_.fb_keep_cursor_].job == i)
                        {
                            const detail::WaveFlush::FlushLedgerTu& lt =
                                fb_.fb_ledger_[fb_.fb_keep_cursor_];
                            for (const cg::db::FileSymbolKey& k :
                                 cg::db::file_symbol_keys(store_, lt.fid))
                            {
                                const std::string& key = store_.str_of(k.key);
                                const auto kit = fb_.fb_key_intern_.find(
                                    std::string_view{key});
                                const bool emitted =
                                    kit != fb_.fb_key_intern_.end()
                                    && std::binary_search(
                                        lt.keep_keys.begin(),
                                        lt.keep_keys.end(),
                                        kit->second);
                                if (!emitted)
                                {
                                    out.doomed.insert(k.id);
                                }
                            }
                            continue;
                        }
                    }
                    cg::util::StringSet fresh;
                    for (const cg::extract::SymbolRec& s :
                         results[i].ex.symbols)
                    {
                        fresh.insert(s.unique_key);
                    }
                    for (const cg::db::FileSymbolKey& k :
                         cg::db::file_symbol_keys(store_, jobs[i].fid))
                    {
                        if (!fresh.contains(store_.str_of(k.key)))
                        {
                            out.doomed.insert(k.id);
                        }
                    }
                    continue;
                }
                const cg::db::FileId fid = jobs[i].fid;
                if (fid != 0 && !out.ok_entries.contains(fid))
                {
                    doom_symbols_of_file_(out.doomed, fid);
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
                bool has_symbols = false;
                for (const cg::db::FileSymbolKey& k :
                     cg::db::file_symbol_keys(store_, fid))
                {
                    has_symbols = true;
                    out.doomed.insert(k.id);
                }
                if (has_symbols)
                {
                    out.prune_seed_fids.insert(fid);
                }
            }
            detail::cascade_doomed_children(
                store_,
                out.doomed,
                std::vector<cg::db::SymId>{
                    out.doomed.begin(),
                    out.doomed.end()});
            if (const auto v = cg::util::cstd::get_env("CCG_DEBUG_PURGE");
                v.has_value())
            {
                try
                {
                    std::println(
                        std::cerr,
                        "PURGE doomed_after_cascade={} parse_jobs={}",
                        out.doomed.size(),
                        jobs.size());
                }
                catch (...)
                {
                }
            }
            return out;
        }

        /**
         * @brief 单文件对账：库内键集减 fresh 并集，缺席键按两档口径判
         *        死入册。
         *
         * @internal 文件在重写集内（观察它的每个翻译单元都在本批解析，
         *           require_unanimous 为假）时，键缺席并集即是死亡证据；
         *           文件在重写集外（require_unanimous 为真）时，缺席键
         *           只有给它投票的条目全体是本批成功条目才是死亡证据
         *           （与重写集内文件的缺席判死同构）——只要有一个批外
         *           投票条目，它就没有重新提取、仍可能发射该键，缺席可
         *           能是伪前提，不收死（差集撤票与归零删行仍走票通道）。
         *           新死者收进 stale 供级联 frontier（同文件级联保留）。
         */
        void reconcile_fresh_file_(
            const std::unordered_map<cg::db::FileId, cg::util::StringSet>&
                           fresh_union,
            cg::db::FileId f,
            bool           require_unanimous,
            const std::vector<std::pair<cg::db::FileId, std::string>>&
                                               batch_ok_entries,
            std::unordered_set<cg::db::SymId>& doomed,
            std::vector<cg::db::SymId>&        stale)
        {
            for (const cg::db::FileSymbolKey& k :
                 cg::db::file_symbol_keys(store_, f))
            {
                if (fb_.fresh_union_has_(fresh_union, f, store_.str_of(k.key)))
                {
                    continue;
                }
                if (require_unanimous
                    && !voters_all_in_batch_(k.id, batch_ok_entries))
                {
                    continue;
                }
                if (doomed.insert(k.id).second)
                {
                    stale.push_back(k.id);
                }
            }
        }

        /**
         * @brief 符号的全部投票条目是否都是本批成功条目。
         *
         * @internal 条目身份用（主文件编号，命令摘要）这对值与排好序
         *           的本批成功条目集二分比对，不拼成字符串。
         */
        [[nodiscard]]
        auto voters_all_in_batch_(
            cg::db::SymId id,
            const std::vector<std::pair<cg::db::FileId, std::string>>&
                batch_ok_entries) -> bool
        {
            for (const std::pair<cg::db::FileId, std::string>& voter :
                 store_.voters_of_symbol(id))
            {
                if (!std::binary_search(
                        batch_ok_entries.begin(),
                        batch_ok_entries.end(),
                        voter))
                {
                    return false;
                }
            }
            return true;
        }

        /**
         * @brief 覆盖末日对账域收死：fresh 提取并集覆盖的文件上判键失
         *        配，重写集内缺席即死，重写集外须投票条目全体本批成功。
         *
         * @internal fresh 提取并集按文件分组（fb 分解下为成员槽
         *           fb_.fb_fresh_union_，已 intern 化——分解期身份回查同为只
         *           读单点 fid_of，经 intern 号判定同一成员关系）。对账
         *           域是并集覆盖的全部文件，判死分两档：文件在重写集
         *           reached 内（观察它的每个翻译单元都在本批解析），键
         *           缺席并集即是死亡证据；文件在重写集外，缺席键只有给
         *           它投票的条目全是本批成功条目（条目身份是主文件编号
         *           与命令摘要这对值，经贡献表反查）才是死亡证据——有
         *           一个批外投票条目，缺席就是伪前提（伪死的代价不止多
         *           算警报：被判死的行被退役，解析跳过它、边换落点，差
         *           集撤票撤走它在本批条目上的票；旧机制靠第二遍全库重
         *           解析把误判死者捞回，曾把 66 颗种子滚成 56392 个死
         *           者、卷入 761 个文件）。未重解析文件本身不在并集里，
         *           天然不对账。两档共用同一条文件循环，判死规则只写一
         *           遍。跨文件扩散（死者社会关系经边站点/定义文件引新
         *           文件入域）整体删除——跨文件影响由分析层全站点重做
         *           兜住；同文件级联（级联子：父键死子键失配）保留。
         */
        void settle_fresh_union_(
            const std::vector<StaleTu>&               jobs,
            const std::vector<TuResult>&              results,
            const detail::PathLookup&                 fid_of,
            const std::unordered_set<cg::db::FileId>& reached,
            std::unordered_set<cg::db::SymId>&        doomed)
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
                    for (const cg::extract::SymbolRec& s :
                         results[i].ex.symbols)
                    {
                        const cg::db::FileId f = fid_of(s.file);
                        if (f != 0)
                        {
                            fresh_union[f].insert(s.unique_key);
                        }
                    }
                }
            }
            std::size_t domain_files = 0;
            {
                // 本批成功条目的身份集（主文件编号，命令摘要）：批外投
                // 票条目没有重新提取、仍可能发射缺席键，它投过票的键不
                // 能凭本批缺席判死。
                std::vector<std::pair<cg::db::FileId, std::string>>
                    batch_ok_entries;
                batch_ok_entries.reserve(jobs.size());
                for (std::size_t i = 0; i < jobs.size(); ++i)
                {
                    if (jobs[i].fid != 0 && results[i].failure.empty())
                    {
                        batch_ok_entries.emplace_back(
                            jobs[i].fid,
                            jobs[i].digest);
                    }
                }
                std::ranges::sort(batch_ok_entries);
                batch_ok_entries.erase(
                    std::unique(
                        batch_ok_entries.begin(),
                        batch_ok_entries.end()),
                    batch_ok_entries.end());
                const std::vector<cg::db::FileId> reconcile_files =
                    fb_.fb_active_
                        ? std::ranges::to<std::vector<cg::db::FileId>>(
                              std::views::keys(fb_.fb_fresh_union_))
                        : std::ranges::to<std::vector<cg::db::FileId>>(
                              std::views::keys(fresh_union));
                domain_files = reconcile_files.size();
                std::vector<cg::db::SymId> stale;
                for (const cg::db::FileId f : reconcile_files)
                {
                    reconcile_fresh_file_(
                        fresh_union,
                        f,
                        !reached.contains(f),
                        batch_ok_entries,
                        doomed,
                        stale);
                }
                detail::cascade_doomed_children(
                    store_,
                    doomed,
                    std::move(stale));
            }
            if (cg::util::cstd::get_env("CCG_DEBUG_PURGE").has_value())
            {
                try
                {
                    std::println(
                        std::cerr,
                        "PURGE covering_doom domain={} doomed={}",
                        domain_files,
                        doomed.size());
                }
                catch (...)
                {
                }
            }
        }

        /**
         * @brief 单符号的终态存活判定（三档）。
         *
         * @internal ① 本运行编辑过的文件（内容脏非主文件 + 重解析的既有
         *           主文件）或抹除文件：wave-1 新提取键集精确比对；
         *           ② 未编辑文件上的模板实例位符号（is_template）：注册
         *           点在使用处、实体挂在模板定义——模板定义文件变了他
         *           就死，快捷通道对它不成立，退到键集精确比对；
         *           ③ 未编辑文件上的非模板符号：文件在重写集内 = 观察
         *           者全重解析 = 完整重建同一符号集（键必回来）。
         */
        [[nodiscard]]
        auto terminal_survives_(
            const TerminalReview&                     review,
            const std::unordered_set<cg::db::FileId>& erased,
            cg::db::SymId                             id,
            cg::db::FileId                            fid,
            std::uint32_t                             flags) const -> bool
        {
            const bool edited =
                review.edited_fids.contains(fid) || erased.contains(fid);
            const bool instance_like =
                (flags & cg::db::sym_flags::is_template) != 0;
            if (!edited && !instance_like)
            {
                return review.rewrite_will.contains(fid);
            }
            for (const cg::db::FileSymbolKey& k :
                 cg::db::file_symbol_keys(store_, fid))
            {
                if (k.id == id
                    && (review.successful_tu_fresh_keys.contains(
                            store_.str_of(k.key))
                        || review.failed_entry_revived_keys.contains(
                            store_.str_of(k.key))))
                {
                    return true;
                }
            }
            return false;
        }

        /**
         * @brief 终态复核闸：装配存活判定数据面并跑名字桶真触发探测。
         *
         * @internal 数据面：首遍全部成功 TU 的新提取键集（本批已解析者
         *           的事实；fb 分解下符号已搬进全局槽，keep 集在账本，
         *           intern 号 → 字符串；fb 槽集是去重并集直接全收——多
         *           收只让复核偏保守否决，绝不放行假命中）。失败/跳过
         *           条目的历史键复活集：重试失败与 failure_skip 的条目
         *           本批没有新提取面，但其旧票按增量契约默认有效——名
         *           字可能还在（修复依赖后键会回来）；终态判定只看成
         *           功键集会把上批发射过的键判成缺席死亡（"父被伪
         *           死"），锚随即绕过票数直删名字还在的行。保守方向：
         *           失败者上批投过票的键视为 survives，行留票数渐进通
         *           道判定（条目真退役/全败时票被整撤，归零照删）。
         *           重写集取 reached ∪ seeds：第二遍（配置变更域）种子
         *           只进 seeds、其观察者闭包在探测之后才拉满——但「种
         *           子文件的观察者即将全部重解析」在判定时点已经注定，
         *           终态语义不变。
         *
         *           doomed 是判死域不是删除域：部分覆盖头键在行清除面
         *           之外的伪死者仍计入 purge_lifts 的候选面（结构上删不
         *           到它们的行）——警报按保守面解读：多算警报、不多删
         *           行，最坏代价是一次多余的全站点分析重算（保守方向）。
         *           名字桶真触发（复核闸放行）→ 分析层升级（层级正交
         *           化）：解析范围=包含闭包∪配置变更，分析层判定无权把
         *           文件塞进解析范围。警报的消费是置分析层升级开关：
         *           commit 段 dispatch 走全站点决议重做+派发边整类清空
         *           重写（既有 escalation 机制）。
         */
        auto run_terminal_review_(
            const std::vector<MainPlan>& plans,
            const std::map<std::pair<std::string, std::string>, std::size_t>&
                                                      dedup,
            const std::vector<StaleTu>&               jobs,
            const std::vector<TuResult>&              results,
            const std::unordered_set<cg::db::FileId>& content_dirty,
            const std::unordered_set<cg::db::FileId>& reached,
            const std::vector<cg::db::FileId>&        seeds,
            const std::unordered_set<cg::db::FileId>& erased,
            std::unordered_set<cg::db::SymId>&        doomed) -> TerminalReview
        {
            TerminalReview review;
            if (fb_.fb_active_)
            {
                for (const auto& [key, idx] : fb_.fb_key_intern_)
                {
                    (void)idx;
                    review.successful_tu_fresh_keys.insert(key);
                }
            }
            else
            {
                for (std::size_t i = 0; i < jobs.size(); ++i)
                {
                    if (results[i].failure.empty())
                    {
                        for (const cg::extract::SymbolRec& s :
                             results[i].ex.symbols)
                        {
                            review.successful_tu_fresh_keys.insert(
                                s.unique_key);
                        }
                    }
                }
            }
            {
                std::vector<std::pair<cg::db::FileId, std::string_view>>
                    revive_entries;
                for (std::size_t i = 0; i < jobs.size(); ++i)
                {
                    if (!results[i].failure.empty() && jobs[i].fid != 0)
                    {
                        revive_entries.emplace_back(
                            jobs[i].fid,
                            jobs[i].digest);
                    }
                }
                for (std::size_t i = 0; i < plans.size(); ++i)
                {
                    const MainPlan& p = plans[i];
                    if (dedup.at(std::pair{p.cmd->file, p.digest}) == i
                        && p.fid != 0 && p.failure_skip != nullptr)
                    {
                        revive_entries.emplace_back(p.fid, p.digest);
                    }
                }
                for (const auto& [fid, digest] : revive_entries)
                {
                    for (const cg::db::SymId sid :
                         store_.contributions_of_entry(fid, digest))
                    {
                        const auto row = store_.symbol_row(sid);
                        if (row.has_value())
                        {
                            review.failed_entry_revived_keys.insert(
                                row->unique_key);
                        }
                    }
                }
            }
            review.edited_fids = content_dirty;
            for (std::size_t i = 0; i < plans.size(); ++i)
            {
                const auto key = std::pair{plans[i].cmd->file, plans[i].digest};
                if (dedup.at(key) == i && plans[i].parse && !plans[i].missing
                    && plans[i].fid != 0)
                {
                    review.edited_fids.insert(plans[i].fid);
                }
            }
            review.rewrite_will = reached;
            review.rewrite_will.insert(seeds.begin(), seeds.end());
            review.name_lift_escalation =
                syms_.sym_index_.purge_lifts_name_ambiguity(
                    doomed,
                    [this, &review, &erased](
                        cg::db::SymId  id,
                        cg::db::FileId fid,
                        std::uint32_t  flags)
                    {
                        return terminal_survives_(
                            review,
                            erased,
                            id,
                            fid,
                            flags);
                    });
            return review;
        }

        /**
         * @brief 三锚删除：死实参实例行的显式删除集收集（层级正交化的
         *        行清除半边）。
         *
         * @internal 以批内确死符号为模板实参的实例行（如 StaleStrategy
         *           死后挂在未编辑模板定义文件上的 StrategyBase<
         *           StaleStrategy> 基类实例）挂在其定义文件上——定义文
         *           件未编辑不在行清除面（重写集 purge），旧机制靠全塞
         *           重解析把它们带进 purge 面，该链已删。锚点用死符号的
         *           Extends 出边目标（CRTP 基类子句的精确库内事实）：实
         *           参类型不存在 ⟹ 任何 TU（含批外观察者）的新提取都不
         *           再产出该实例键，静态真死、不依赖观察者完备。终态第
         *           二档对未编辑文件实例行的键集缺席判定会误杀注册点在
         *           批外 TU 的活实例（dup-entry 实测），宏条件键同理
         *           （fanin 实测），均不采用。
         *
         *           锚面（"键拼写内嵌死名 ⟹ 静态真死"判据的三锚，只认
         *           批内编辑/抹除文件上终态确死的键）：Extends 实参锚；
         *           Specializes 反向锚——确死主模板 P 的 specializes 入
         *           边 src=实例行，实例行的键内嵌主模板拼写（特化保留拼
         *           写），而发射实例的 TU 必含模板定义（不可见编不出实
         *           例化点），P 名死 ⟹ 无 TU 能再产出任何 P<...> 键，
         *           doomed.contains 门槛与 Extends 锚同构（批外实例行可
         *           能还有活票，交给票数渐进通道）；父符号锚——确死父符
         *           号的全部子行，子键的 scope 内嵌父名，发射子的 TU 必
         *           见父完整定义、必发射父（同文件子已被 purge 键失配/
         *           归零覆盖，重复收集由 erase_symbols 幂等吸收；孙行随
         *           parent_id FK 级联消失）。引用方向（uses 入边 src、
         *           type_alias 目标等）不产生删行：引用行的键不含被引用
         *           名——删边留行（级联清边由 FK 承载）。锚=速判通道，
         *           票数归零是渐进通道，两者共存互补。dispatch 开启时三
         *           锚并集去重并把键名落增量捕获名单。
         */
        auto escalate_name_buckets_(
            const TerminalReview&                     review,
            const std::unordered_set<cg::db::FileId>& erased,
            const std::unordered_set<cg::db::SymId>&  doomed)
            -> std::vector<cg::db::SymId>
        {
            std::vector<cg::db::SymId> dead_symbol_rows;
            for (const cg::db::SymId id : doomed)
            {
                const auto row = store_.symbol_row(id);
                if (!row.has_value())
                {
                    continue;
                }
                const bool edited = review.edited_fids.contains(row->file_id)
                                    || erased.contains(row->file_id);
                if (!edited
                    || terminal_survives_(
                        review,
                        erased,
                        id,
                        row->file_id,
                        row->flags))
                {
                    continue; // 只认批内编辑/抹除文件上终态确死的键
                }
                for (const cg::db::EdgeRow& e :
                     store_.edges_of_raw(id, true, cg::db::EdgeType::Extends))
                {
                    if (doomed.contains(e.dst))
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
                        if (doomed.contains(e.src))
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
