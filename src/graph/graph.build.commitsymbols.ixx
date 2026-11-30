/**
 * @module cg.graph.build.commitsymbols
 *
 * @brief 索引器的符号提交层：阶段 A 符号批量去重写入、名字面投票、
 *        失败与幽灵实参清除、指纹结算。
 *
 * @internal 继承链的一层：继承 cg.graph.build.commitlease，对外只有
 *           cg.graph.build 的 Indexer。
 */
export module cg.graph.build.commitsymbols;

import std;
import cg.util;
import cg.db;
import cg.extract;
import cg.graph.waveflush;
import cg.graph.symledger;
import cg.graph.build.model;
import cg.graph.build.files;
import cg.graph.build.commitlease;

export namespace cg::graph
{
    /**
     * @brief 索引器的符号提交层：阶段 A 符号批量去重写入、名字面投票、
     *        失败与幽灵实参清除、指纹结算。
     */
    class IndexerCommitSymbols : public IndexerCommitLease
    {
    public:
        using IndexerCommitLease::IndexerCommitLease;

    protected:
        /**
         * @brief 阶段 A 批量去重：逐 TU 发射的同一个 unique_key 收敛为
         *        一次 upsert。
         *
         * @internal 插入序取首次出现（sym_id 与串行运行一致），列载荷取
         *           最后一次发射（与现有 upsert 的末次 refresh 等价）。
         *           头文件声明被每个 TU 重复发射，参考语料实测
         *           1,257,879 次发射对应 71,430 个唯一键。波式分解：槽
         *           已在波末建好（首现序=SymId 分配序，末次载荷已搬移进
         *           槽），发射体与现状逐字段同构；key_id 的视图指向槽内
         *           串（fb_.fb_syms_ 发射期冻结，视图稳定）。
         */
        auto upsert_symbols_phase_a_(
            CommitState& st,
            BatchViews&  views,
            FileIdCtx&   reg,
            LeaseBeat&   beat) -> PhaseAOut
        {
            std::vector<RunTu>& batch = views.batch;
            PhaseAOut           out;
            out.key_id.reserve(
                fb_.fb_active_ ? fb_.fb_syms_.size() : batch.size());
            if (!fb_.fb_active_)
            {
                // 本 TU 的 record 别名 -> unique_key。pre-order 保证父记录
                // 先于成员出现；映射是 TU 局部的，避免不同文件的同名
                // scope 串父。
                struct SymSlot
                {
                    std::size_t      first_tu = 0;
                    std::size_t      first_sym = 0;
                    std::size_t      last_tu = 0;
                    std::size_t      last_sym = 0;
                    std::string_view parent_key; // 末次载荷的父记录键
                };
                std::vector<SymSlot>                 slots;
                cg::util::StringViewMap<std::size_t> slot_of;
                for (std::size_t t = 0; t < batch.size(); ++t)
                {
                    lease_beat_(beat);
                    cg::util::StringMap<std::string_view>      record_key;
                    const std::vector<cg::extract::SymbolRec>& symbols =
                        batch[t].ex.symbols;
                    for (std::size_t i = 0; i < symbols.size(); ++i)
                    {
                        const cg::extract::SymbolRec& s = symbols[i];
                        std::string_view              parent_key;
                        if (!s.parent.empty())
                        {
                            const std::string alias = parent_alias_of(s);
                            if (!alias.empty())
                            {
                                if (const auto it = record_key.find(alias);
                                    it != record_key.end())
                                {
                                    parent_key = it->second;
                                }
                            }
                        }
                        const auto [it, fresh] =
                            slot_of.try_emplace(s.unique_key, slots.size());
                        if (fresh)
                        {
                            slots.push_back(
                                SymSlot{
                                    .first_tu = t,
                                    .first_sym = i,
                                    .last_tu = t,
                                    .last_sym = i,
                                    .parent_key = parent_key});
                        }
                        else
                        {
                            SymSlot& slot = slots[it->second];
                            slot.last_tu = t;
                            slot.last_sym = i;
                            slot.parent_key = parent_key;
                        }
                        if (s.kind == cg::extract::SymKind::Record
                            || s.kind == cg::extract::SymKind::Enumeration)
                        {
                            record_key.insert_or_assign(
                                record_alias(s),
                                s.unique_key);
                        }
                    }
                }
                for (const SymSlot& slot : slots)
                {
                    lease_beat_(beat);
                    const cg::extract::SymbolRec& s =
                        batch[slot.last_tu].ex.symbols[slot.last_sym];
                    const cg::db::FileId sfile = file_id_of_(reg, st, s.file);
                    out.symbol_sink_files.insert(sfile);
                    const bool fn_like = function_like(s.kind);
                    // 同一符号的签名哈希在 upsert 与索引条目两处使用，只算
                    // 一次（util 单点实现，逐位不变）。
                    const std::optional<std::int64_t> sig =
                        fn_like
                            ? std::optional<std::int64_t>{cg::util::sig_hash_of(
                                  s.param_types)}
                            : std::nullopt;
                    const std::string param_json =
                        cg::extract::json_string_array(s.param_types);
                    std::optional<cg::db::SymId> parent_id;
                    if (!slot.parent_key.empty())
                    {
                        if (const auto it = out.key_id.find(slot.parent_key);
                            it != out.key_id.end())
                        {
                            parent_id = it->second;
                        }
                    }
                    const cg::db::SymId id = store_.upsert_symbol(
                        {.unique_key = s.unique_key,
                         .kind = detail::to_db_kind(s.kind),
                         .name = s.name,
                         .ns = s.ns,
                         .sig_hash = sig,
                         .file_id = sfile,
                         .line = s.line,
                         .col = s.col,
                         .parent_id = parent_id,
                         .flags = s.flags,
                         .param_types =
                             fn_like
                                 ? std::optional<std::string_view>{param_json}
                                 : std::nullopt,
                         .template_params =
                             s.template_params.empty()
                                 ? std::nullopt
                                 : std::optional<std::string_view>{
                                       cg::extract::json_string_array(
                                           s.template_params)}});
                    out.key_id.emplace(s.unique_key, id);
                    out.fresh_keys[sfile].push_back(
                        store_.intern(s.unique_key));

                    detail::SymbolIndex::Entry entry;
                    entry.id = id;
                    entry.kind = detail::to_db_kind(s.kind);
                    entry.name = s.name;
                    entry.ns = s.ns;
                    entry.parent = s.parent;
                    entry.sig_hash = sig;
                    entry.const_method =
                        (s.flags & cg::extract::sym_flags::is_const) != 0;
                    entry.flags = s.flags;
                    entry.file_id = sfile;
                    syms_.sym_index_.upsert_entry(
                        s.unique_key,
                        std::move(entry));
                }
            }
            else
            {
                for (detail::WaveFlush::FlushSymSlot& slot : fb_.fb_syms_)
                {
                    lease_beat_(beat);
                    const cg::extract::SymbolRec& s = slot.rec;
                    const cg::db::FileId sfile = file_id_of_(reg, st, s.file);
                    out.symbol_sink_files.insert(sfile);
                    const bool fn_like = function_like(s.kind);
                    const std::optional<std::int64_t> sig =
                        fn_like
                            ? std::optional<std::int64_t>{cg::util::sig_hash_of(
                                  s.param_types)}
                            : std::nullopt;
                    const std::string param_json =
                        cg::extract::json_string_array(s.param_types);
                    std::optional<cg::db::SymId> parent_id;
                    if (!slot.parent_key.empty())
                    {
                        if (const auto it = out.key_id.find(
                                std::string_view{slot.parent_key});
                            it != out.key_id.end())
                        {
                            parent_id = it->second;
                        }
                    }
                    const cg::db::SymId id = store_.upsert_symbol(
                        {.unique_key = s.unique_key,
                         .kind = detail::to_db_kind(s.kind),
                         .name = s.name,
                         .ns = s.ns,
                         .sig_hash = sig,
                         .file_id = sfile,
                         .line = s.line,
                         .col = s.col,
                         .parent_id = parent_id,
                         .flags = s.flags,
                         .param_types =
                             fn_like
                                 ? std::optional<std::string_view>{param_json}
                                 : std::nullopt,
                         .template_params =
                             s.template_params.empty()
                                 ? std::nullopt
                                 : std::optional<std::string_view>{
                                       cg::extract::json_string_array(
                                           s.template_params)}});
                    out.key_id.emplace(std::string_view{s.unique_key}, id);
                    out.fresh_keys[sfile].push_back(
                        store_.intern(s.unique_key));

                    detail::SymbolIndex::Entry entry;
                    entry.id = id;
                    entry.kind = detail::to_db_kind(s.kind);
                    entry.name = s.name;
                    entry.ns = s.ns;
                    entry.parent = s.parent;
                    entry.sig_hash = sig;
                    entry.const_method =
                        (s.flags & cg::extract::sym_flags::is_const) != 0;
                    entry.flags = s.flags;
                    entry.file_id = sfile;
                    syms_.sym_index_.upsert_entry(
                        s.unique_key,
                        std::move(entry));
                }
            }
            return out;
        }

        /**
         * @brief 符号面投票与新鲜键预填：本批每个条目发射的定义级名字
         *        各投一票；包含/导入的目标文件并入新鲜键集，重写与新
         *        登记文件随即整文件清除。
         *
         * @internal 投票面与阶段 A 的 upsert 面一致（key_id 已建满）；
         *           fresh_keys 经 operator[] 预填会建出空条目，空向量
         *           不代表任何发射载荷（全败清除的防线输入）。
         */
        void vote_symbol_faces_(
            CommitState& st,
            BatchViews&  views,
            PhaseAOut&   phase_a,
            FileIdCtx&   reg,
            LeaseBeat&   beat)
        {
            std::vector<EntryVotes>&            entry_votes = views.entry_votes;
            std::vector<RunTu>&                 batch = views.batch;
            std::vector<TuView>&                tu_views = views.tu_views;
            std::unordered_set<cg::db::FileId>& rewrite = views.rewrite;
            cg::util::StringViewMap<cg::db::SymId>& key_id = phase_a.key_id;
            std::unordered_map<cg::db::FileId, std::vector<cg::db::StrId>>&
                fresh_keys = phase_a.fresh_keys;
            for (std::size_t t = 0; t < entry_votes.size(); ++t)
            {
                lease_beat_(beat);
                std::unordered_set<cg::db::SymId>& v = entry_votes.at(t).votes;
                if (!fb_.fb_active_)
                {
                    for (const cg::extract::SymbolRec& s : batch[t].ex.symbols)
                    {
                        if (const auto it = key_id.find(s.unique_key);
                            it != key_id.end())
                        {
                            v.insert(it->second);
                        }
                    }
                }
                else
                {
                    // 波式分解：本 TU 的发射键集在账本（intern 号）。
                    for (const std::uint32_t kid : fb_.fb_ledger_[t].keep_keys)
                    {
                        const std::string& key = *fb_.fb_key_list_[kid];
                        if (const auto it = key_id.find(std::string_view{key});
                            it != key_id.end())
                        {
                            v.insert(it->second);
                        }
                    }
                }
            }

            for (const TuView& tu : tu_views)
            {
                for (const cg::extract::IncludeRec& inc : *tu.includes)
                {
                    fresh_keys[file_id_of_(reg, st, inc.file)];
                }
                for (const cg::extract::ImportRec& im : *tu.imports)
                {
                    fresh_keys[file_id_of_(reg, st, im.file)];
                }
            }
            for (const auto& [file, keys] : fresh_keys)
            {
                lease_beat_(beat);
                if (rewrite.contains(file) || reg.new_files.contains(file))
                {
                    incr_.capture_analysis_purge_(
                        store_,
                        opt_.dispatch,
                        file,
                        keys);
                    store_.purge_file(file);
                }
            }
        }

        /**
         * @brief 全败清除与死实参行删除：全部存活条目都失败的文件整体
         *        清除，终态确证真死的键行显式删除（dispatch 装载之前）。
         *
         * @internal 全败清除的主要目标是"成功条目已被移出编译库、只剩
         *           失败条目"的残留符号；失败条目的站点/包含行在失败
         *           当时就已清除，且 all_failed_fids 已排除任何拥有存
         *           活 Ok 条目的文件。防线（外键提交失败事故）：
         *           all_failed_fids 是计划段按当时已知的成败统计算出的
         *           集合，而本 run 的重试翻绿（良性白名单等）发生在解
         *           析之后——统计口径一旦没跟上，这里会把手握本 run 成
         *           功发射载荷（符号/线索/站点）的文件整体清除，随后
         *           的线索发射引用被删 owner 即以外键失败拖垮整个提交
         *           事务。以提交段的事内事实做最终判定：本 run 产出了
         *           载荷的文件绝不全败清除。载荷身份按发射事实取两路
         *           并集——成功 TU 的主文件（波式=账本 fid、关波=成功
         *           job 的 fid），以及 fresh_keys 里键向量非空的文件
         *           （头文件定义经包含者发射：该文件自身条目可能全败，
         *           但其符号行是本 run 刚写入的活载荷，清它同样等于删
         *           本 run 的产出）。死实参实例行删除：决议表按存量行
         *           构建，幽灵行在场会污染候选计数（实测多发候选边）；
         *           此处删行让全站点/增量决议都与干净库一致。引用方随
         *           外键级联清理（边/线索/站点/子成员 CASCADE，
         *           callee/method/static_type 置空）。
         */
        void purge_failed_and_ghost_args_(
            CommitState& st,
            BatchViews&  views,
            PhaseAOut&   phase_a,
            LeaseBeat&   beat)
        {
            std::vector<StaleTu>&               jobs = st.jobs;
            std::vector<TuResult>&              results = st.results;
            std::unordered_set<cg::db::FileId>& all_failed_fids =
                st.all_failed_fids;
            std::unordered_set<cg::db::SymId>& retracted_votes =
                views.retracted_votes;
            std::unordered_map<cg::db::FileId, std::vector<cg::db::StrId>>&
                                               fresh_keys = phase_a.fresh_keys;
            std::unordered_set<cg::db::FileId> emitted_fids;
            if (fb_.fb_active_)
            {
                emitted_fids.reserve(fb_.fb_ledger_.size());
                for (const detail::WaveFlush::FlushLedgerTu& lt :
                     fb_.fb_ledger_)
                {
                    if (lt.fid != 0)
                    {
                        emitted_fids.insert(lt.fid);
                    }
                }
            }
            else
            {
                emitted_fids.reserve(jobs.size());
                for (std::size_t i = 0; i < jobs.size(); ++i)
                {
                    if (results[i].failure.empty() && jobs[i].fid != 0)
                    {
                        emitted_fids.insert(jobs[i].fid);
                    }
                }
            }
            for (const auto& [file, keys] : fresh_keys)
            {
                // 只认非空键向量：包含/导入差循环也会经 operator[]
                // 建出空条目，空向量不代表任何发射载荷。
                if (!keys.empty())
                {
                    emitted_fids.insert(file);
                }
            }
            std::size_t kept_emitted_files = 0;
            for (const cg::db::FileId fid : all_failed_fids)
            {
                if (emitted_fids.contains(fid))
                {
                    // 本 run 有成功载荷：绝不全败清除。计数并注记——
                    // 该拦截本就是计划段统计口径缺口的兜底，可观测的
                    // 命中数是缺口再现时的第一手线索。
                    ++kept_emitted_files;
                    continue;
                }
                // 全败条目终态死亡：整文件撤票（该文件的条目此后不再
                // 存在），受影响符号进归零仲裁候选。
                retract_votes_into_(
                    store_.retract_file_contributions(fid),
                    retracted_votes);
                incr_.capture_analysis_purge_(
                    store_,
                    opt_.dispatch,
                    fid,
                    std::span<const cg::db::StrId>{});
                store_.purge_file(fid);
            }
            if (kept_emitted_files > 0)
            {
                std::println(
                    std::cerr,
                    "ccg: note: {} all-failed file row{} carried "
                    "this-run payload - purge skipped",
                    kept_emitted_files,
                    kept_emitted_files == 1 ? "" : "s");
            }

            if (!st.dead_symbol_rows.empty())
            {
                store_.erase_symbols(st.dead_symbol_rows);
            }
        }

        /**
         * @brief 指纹三路写（计划条目/新鲜度扫描/注册表补齐）与退役
         *        修剪（指纹与失败记录的条目寿命收口）。
         *
         * @internal 条目退役：命令摘要不再存在的条目整撤其贡献票
         *           （与指纹同寿命），受影响符号进归零仲裁候选。失败
         *           记录与指纹同寿命：命令变了、条目删了、文件不再是
         *           翻译单元 main——对应的失败记录必须退役，否则残留
         *           的"世界状态"会让一条已不存在的编译条目永远跳过。
         */
        void settle_fingerprints_(
            CommitState& st,
            BatchViews&  views,
            FileIdCtx&   reg,
            LeaseBeat&   beat)
        {
            std::vector<MainPlan>& plans = st.plans;
            const std::map<std::pair<std::string, std::string>, std::size_t>&
                                                dedup = st.dedup;
            const std::vector<cg::db::FileRow>& existing_files =
                st.existing_files;
            const cg::util::StringSet& main_paths = st.main_paths;
            const std::vector<cg::db::FingerprintRow>& fp_writes = st.fp_writes;
            const std::unordered_map<
                cg::db::FileId,
                std::vector<cg::db::FingerprintRow>>& fp_by_file =
                st.fp_by_file;
            const std::unordered_map<
                cg::db::FileId,
                std::vector<cg::db::FailureRow>>& fail_by_file =
                st.fail_by_file;
            std::unordered_set<cg::db::SymId>& retracted_votes =
                views.retracted_votes;
            for (std::size_t i = 0; i < plans.size(); ++i)
            {
                lease_beat_(beat);
                const MainPlan& p = plans[i];
                if (p.missing
                    || dedup.at(std::pair{p.cmd->file, p.digest}) != i)
                {
                    continue;
                }
                const cg::db::FileId fid =
                    p.fid != 0 ? p.fid : file_id_of_(reg, st, p.cmd->file);
                store_.set_fingerprint(
                    {.file_id = fid,
                     .mtime_ns = p.st.mtime_ns,
                     .size = p.st.size,
                     .cmd_digest = p.digest});
            }
            for (const cg::db::FingerprintRow& fp : fp_writes)
            {
                store_.set_fingerprint(fp);
            }
            for (const auto& [path, id] : reg.file_ids)
            {
                lease_beat_(beat);
                if (fp_by_file.contains(id) || main_paths.contains(path))
                {
                    continue;
                }
                const detail::FileStat st = detail::stat_file(path);
                if (st.ok)
                {
                    store_.set_fingerprint(
                        {.file_id = id,
                         .mtime_ns = st.mtime_ns,
                         .size = st.size,
                         .cmd_digest = ""});
                }
            }

            {
                std::unordered_set<cg::db::FileId> main_fids;
                std::unordered_map<cg::db::FileId, std::vector<std::string>>
                    live_digests;
                for (std::size_t i = 0; i < plans.size(); ++i)
                {
                    const MainPlan& p = plans[i];
                    if (dedup.at(std::pair{p.cmd->file, p.digest}) != i)
                    {
                        continue;
                    }
                    const cg::db::FileId fid =
                        p.fid != 0 ? p.fid : file_id_of_(reg, st, p.cmd->file);
                    main_fids.insert(fid);
                    if (!p.missing)
                    {
                        live_digests[fid].push_back(p.digest);
                    }
                }
                for (const cg::db::FileRow& fr : existing_files)
                {
                    if (!main_fids.contains(fr.id))
                    {
                        live_digests[fr.id].emplace_back("");
                    }
                }
                for (const auto& [fid, rows] : fp_by_file)
                {
                    const auto keep = live_digests.find(fid);
                    for (const cg::db::FingerprintRow& fp : rows)
                    {
                        if (keep == live_digests.end()
                            || std::ranges::find(keep->second, fp.cmd_digest)
                                   == keep->second.end())
                        {
                            store_.erase_fingerprint(fid, fp.cmd_digest);
                            // 条目退役：命令摘要不再存在的条目整撤其
                            // 贡献票（与指纹同寿命），受影响符号进归
                            // 零仲裁候选。
                            retract_votes_into_(
                                store_.retract_entry_contributions(
                                    fid,
                                    fp.cmd_digest),
                                retracted_votes);
                        }
                    }
                }
                for (const auto& [fid, rows] : fail_by_file)
                {
                    const auto keep = live_digests.find(fid);
                    for (const cg::db::FailureRow& failure : rows)
                    {
                        if (keep == live_digests.end()
                            || std::ranges::find(
                                   keep->second,
                                   failure.cmd_digest)
                                   == keep->second.end())
                        {
                            store_.erase_failure(fid, failure.cmd_digest);
                        }
                    }
                }
            }
        }

        [[nodiscard]]
        static auto function_like(cg::extract::SymKind k) -> bool
        {
            switch (k)
            {
            case cg::extract::SymKind::Function:
            case cg::extract::SymKind::Method:
            case cg::extract::SymKind::Constructor:
            case cg::extract::SymKind::Destructor:
                return true;
            default:
                return false;
            }
        }
    };
} // namespace cg::graph
