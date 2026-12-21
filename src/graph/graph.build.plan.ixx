/**
 * @module cg.graph.build.plan
 *
 * @brief 索引器的计划层：重置运行状态、装载库快照、逐条目新鲜度
 *        计划、文件图与 import 反向图、内容脏扫描、头级缓存与波式分解
 *        的公共输入及实例化、产出条目的标准版本。
 *
 * @internal 继承链的一层：继承 cg.graph.build.base，对外只有
 *           cg.graph.build 的 Indexer。
 */
export module cg.graph.build.plan;

import std;
import cg.util;
import cg.util.cstd;
import cg.db.schema;
import cg.db.store;
import cg.db.query.stats;
import cg.clang.compile_db.model;
import cg.clang.bmi.scan;
import cg.extract.visitor.common;
import cg.graph.build.model;
import cg.graph.build.files;
import cg.graph.build.digest;
import cg.graph.build.diagnostics;
import cg.graph.build.base;

export namespace cg::graph
{
    /**
     * @brief 索引器的计划层：重置运行状态、装载库快照、逐条目新鲜度
     *        计划、文件图与 import 反向图、内容脏扫描、头级缓存与波式分解
     *        的公共输入及实例化、产出条目的标准版本。
     */
    class IndexerPlan : public IndexerBase
    {
    public:
        using IndexerBase::IndexerBase;

    protected:
        /**
         * @brief 运行态复位与提取选项的拼写教授。
         *
         * @internal 头级缓存与指令门槛状态逐运行复位（引擎复用时上一批
         *           的缓存实例/合并集/摘要载荷不得泄漏进本批）。引擎身
         *           份与根集摘要只算一次：失败条目的跳过判定与模块失败
         *           分类器共用它们。教授的拼写 = 每个主文件的祖先目录加
         *           运行的根，按折叠前缀首见、最长在前（run 头注释的教
         *           授纪律）。
         */
        auto reset_run_state_(
            const std::vector<cg::clang::CompileCommand>& commands)
            -> RunIdentity
        {
            hc_.headcache_.reset();
            hc_.head_closure_of_.clear();
            hc_.bump_feed_.clear();
            hc_.c1_digest_writes_.clear();
            cg::extract::ExtractOptions extract_opt;
            extract_opt.roots = opt_.roots;
            {
                cg::util::StringMap<bool> taught;
                for (const std::string& root : opt_.roots)
                {
                    detail::teach_spelling(root, taught, extract_opt.spellings);
                }
                for (const cg::clang::CompileCommand& cmd : commands)
                {
                    const std::string& f = cmd.file;
                    for (std::size_t end = f.find('/');
                         end != std::string::npos;
                         end = f.find('/', end + 1))
                    {
                        detail::teach_spelling(
                            f.substr(0, end + 1),
                            taught,
                            extract_opt.spellings);
                    }
                }
                std::ranges::sort(
                    extract_opt.spellings,
                    // NOLINTNEXTLINE(clang-analyzer-cplusplus.Move)
                    // 误报：分析器对 libc++ ranges::sort
                    // 内部交换的移动模型污染了比较器元素；此处没有任何从 a 或 b
                    // 的移动
                    [](const std::string& a, const std::string& b)
                    {
                        if (a.size() != b.size())
                        {
                            return a.size() > b.size();
                        }
                        return a < b; // NOLINT(clang-analyzer-cplusplus.Move)
                    });
            }
            collect_opt_.roots = extract_opt.roots;
            collect_opt_.spellings = extract_opt.spellings;
            extract_opt_ = std::move(extract_opt);
            return RunIdentity{
                .engine_token = detail::engine_token_now(),
                .roots_digest = detail::roots_digest_of(opt_.roots)};
        }

        /**
         * @brief 库快照装载：文件行、折叠视图、指纹、失败记录、包含图、
         *        漂移行、根集折叠键一次读齐。
         *
         * @internal 大小写漂移只作身份回退，不再是全量强制的理由：
         *           Windows 上仅大小写不同的拼写（数据库行由包含图以
         *           另一拼写建立时很常见）指同一物理文件，行 id 已足以
         *           复用全部既有状态，内容新鲜度仍由 stat/哈希与种子裁
         *           决。曾把任何一条漂移条目升级为 force_all——一次单文
         *           件 ccg update 因此重解析整个语料（实测达数百 TU、耗
         *           时以百秒计），远超 PostToolUse 超时。真正无法就地治
         *           愈的只有折叠复行残骸（folded_damage），那仍由
         *           heal_folded_duplicate_files 触发全量。
         */
        auto load_run_snapshot_(
            const std::vector<cg::clang::CompileCommand>& commands,
            bool folded_damage) -> RunSnapshot
        {
            RunSnapshot snap;
            snap.existing_files = cg::db::all_files(store_);
            bool folded_dups = folded_damage;
            for (const cg::db::FileRow& fr : snap.existing_files)
            {
                snap.row_by_path.emplace(fr.path, fr);
                if (!snap.fold_row
                         .emplace(cg::util::path_compare_key(fr.path), fr)
                         .second)
                {
                    folded_dups = true;
                }
            }
            for (cg::db::FingerprintRow& fp : cg::db::all_fingerprints(store_))
            {
                snap.fp_by_file[fp.file_id].push_back(std::move(fp));
            }
            // 失败条目按 (file, cmd_digest) 键控快照：与指纹并列，供 pass 1
            // 逐条目判定"重试还是跳过"。vector 在快照后不再改动，plan 里
            // 保存的指针因此始终有效。
            for (cg::db::FailureRow& failure : cg::db::all_failures(store_))
            {
                snap.fail_by_file[failure.file_id].push_back(
                    std::move(failure));
            }
            snap.include_links = cg::db::all_includes(store_);

            for (const cg::clang::CompileCommand& cmd : commands)
            {
                if (snap.row_by_path.contains(cmd.file))
                {
                    continue;
                }
                const auto it =
                    snap.fold_row.find(cg::util::path_compare_key(cmd.file));
                if (it != snap.fold_row.end()
                    && detail::same_file_spelling(it->second.path, cmd.file))
                {
                    snap.drift_row.emplace(cmd.file, it->second);
                }
            }
            // 大小写漂移只作身份回退，不再是全量强制的理由（Windows 上仅
            // 大小写不同的拼写指同一物理文件，行 id 已足以复用全部既有
            // 状态，内容新鲜度仍由 stat/哈希与种子判定）。
            snap.force_all = opt_.force || folded_dups;
            for (const std::string& s : opt_.seed_files)
            {
                snap.seed_fold.insert(cg::util::path_compare_key(s));
            }
            return snap;
        }

        /**
         * @brief pass 1 计划构造与计数：逐编译数据库条目判定新鲜度并
         *        计 missing/fresh/stale/failed/skipped。
         *
         * @internal 历史失败 TU 的"是否重试"完全由 failures 表逐
         *           (file, digest) 判定（plan_entry_）：世界状态不变就跳
         *           过，点名它的种子仍然强制重试。旧的"事件驱动不重试
         *           任何失败 TU"是粗粒度的——它无法区分"同一文件另一条
         *           成功的编译条目"，而那正是参考语料 244s/679 TU 波次的
         *           来源。重复编译条目共享第一次的计划与唯一一次解析：
         *           计数只由首条目贡献，否则 fresh/stale/skipped 会把同
         *           一 job 数两次（参考语料实测 63 vs 62）。盘缺 TU 的诚
         *           实文案与 failed 计数在此落行。
         */
        auto plan_batch_entries_(
            const std::vector<cg::clang::CompileCommand>& commands,
            const RunSnapshot&                            snap,
            const std::string&                            engine_token,
            const std::string&                            roots_digest,
            IndexSummary&                                 sum) -> BatchPlans
        {
            BatchPlans out;
            sum.mode = opt_.force || snap.existing_files.empty()
                           ? "full"
                           : "incremental";
            syms_.sym_index_.load(store_);
            out.plans.reserve(commands.size());

            for (const cg::clang::CompileCommand& cmd : commands)
            {
                MainPlan p;
                p.cmd = &cmd;
                p.digest = detail::parse_digest(cmd);
                const auto key = std::pair{cmd.file, p.digest};
                if (const auto it = out.dedup.find(key); it != out.dedup.end())
                {
                    out.plans.push_back(std::move(p));
                    continue;
                }
                out.dedup.emplace(key, out.plans.size());
                out.plans.push_back(plan_entry_(
                    cmd,
                    std::move(p),
                    snap.row_by_path,
                    snap.drift_row,
                    snap.fp_by_file,
                    snap.fail_by_file,
                    snap.force_all,
                    snap.seed_fold,
                    engine_token,
                    roots_digest));
            }

            for (std::size_t i = 0; i < out.plans.size(); ++i)
            {
                const auto key =
                    std::pair{out.plans[i].cmd->file, out.plans[i].digest};
                const std::size_t first_index = out.dedup.at(key);
                if (first_index != i)
                {
                    continue; // 重复条目由首条目计数（见函数说明）
                }
                const MainPlan& first = out.plans[first_index];
                if (first.missing)
                {
                    ++sum.failed;
                    // 盘缺 TU 的诚实文案：它不进解析批次（无 worker 行）、
                    // failures 表也不落行（盘缺绝不携带失败记录——文件
                    // 重新出现必须重试），不补这行就只剩无出处的
                    // failed 计数。带上预设降级原因首行（如有）：cdb 列
                    // 了、磁盘上没了的模块 TU 其 self-build-unavailable
                    // 文案（含扫描器 stderr 首行）由此才可见。
                    std::println(
                        std::cerr,
                        "  missing TU (skipped, counted as failed): "
                        "{}{}",
                        first.cmd->file,
                        first.cmd->preordained_failure.empty()
                            ? std::string{}
                            : std::format(
                                  " [{}]",
                                  cg::clang::detail::first_line_of(
                                      first.cmd->preordained_failure)));
                }
                else if (first.parse)
                {
                    if (first.fid == 0)
                    {
                        ++sum.fresh;
                    }
                    else
                    {
                        ++sum.stale;
                    }
                }
                else if (first.failure_skip != nullptr)
                {
                    // 历史失败、世界状态未变：仍如实计入 failed（不是
                    // skipped——这些 TU 本次没有产出），只是不重试。
                    ++sum.failed;
                }
                else
                {
                    ++sum.skipped;
                }
            }
            return out;
        }

        /**
         * @brief 计划层退役与盘缺清单：按运行前快照与本批计划条目算出全部
         *        不再存活的指纹、失败记录与盘缺主文件，供对账与提交段共用。
         *
         * @internal 仅需检查已有文件行（p.fid != 0）：新主文件在快照前的
         *           fp_by_file 与 fail_by_file 里必然不存在。盘缺主文件保留
         *           其 main_fids 身份（不回落到非主文件空摘要）而不写入任何
         *           存活摘要，其旧主指纹与失败记录自然落入退役清单。
         */
        [[nodiscard]]
        auto plan_retirements_(
            const std::vector<MainPlan>& plans,
            const std::map<std::pair<std::string, std::string>, std::size_t>&
                               dedup,
            const RunSnapshot& snap) const -> PlannedRetirements
        {
            PlannedRetirements                 out;
            std::unordered_set<cg::db::FileId> main_fids;
            std::unordered_map<cg::db::FileId, std::vector<std::string>>
                live_digests;
            for (std::size_t i = 0; i < plans.size(); ++i)
            {
                const MainPlan& p = plans[i];
                if (dedup.at(std::pair{p.cmd->file, p.digest}) != i
                    || p.fid == 0)
                {
                    continue;
                }
                main_fids.insert(p.fid);
                if (p.missing)
                {
                    out.missing_main_fids.insert(p.fid);
                }
                else
                {
                    live_digests[p.fid].push_back(p.digest);
                }
            }
            for (const cg::db::FileRow& fr : snap.existing_files)
            {
                if (!main_fids.contains(fr.id))
                {
                    live_digests[fr.id].emplace_back("");
                }
            }
            for (const auto& [fid, rows] : snap.fp_by_file)
            {
                const auto keep = live_digests.find(fid);
                for (const cg::db::FingerprintRow& fp : rows)
                {
                    if (keep == live_digests.end()
                        || std::ranges::find(keep->second, fp.cmd_digest)
                               == keep->second.end())
                    {
                        out.retired_fingerprints.emplace_back(
                            fid,
                            fp.cmd_digest);
                    }
                }
            }
            std::ranges::sort(out.retired_fingerprints);
            out.retired_fingerprints.erase(
                std::unique(
                    out.retired_fingerprints.begin(),
                    out.retired_fingerprints.end()),
                out.retired_fingerprints.end());
            for (const auto& [fid, rows] : snap.fail_by_file)
            {
                const auto keep = live_digests.find(fid);
                for (const cg::db::FailureRow& failure : rows)
                {
                    if (keep == live_digests.end()
                        || std::ranges::find(keep->second, failure.cmd_digest)
                               == keep->second.end())
                    {
                        out.retired_failures.emplace_back(
                            fid,
                            failure.cmd_digest);
                    }
                }
            }
            std::ranges::sort(out.retired_failures);
            out.retired_failures.erase(
                std::unique(
                    out.retired_failures.begin(),
                    out.retired_failures.end()),
                out.retired_failures.end());
            return out;
        }

        auto build_file_graph_(
            const std::vector<MainPlan>&                  plans,
            const std::vector<cg::clang::CompileCommand>& commands,
            const RunSnapshot&                            snap,
            const detail::PathLookup&                     fid_of) -> FileGraph
        {
            FileGraph g;
            for (const cg::clang::CompileCommand& cmd : commands)
            {
                g.main_paths.insert(cmd.file);
            }
            for (const MainPlan& p : plans)
            {
                if (p.fid != 0)
                {
                    g.main_file_ids.insert(p.fid);
                }
            }
            for (const cg::db::FileRow& fr : snap.existing_files)
            {
                g.resolver.add(fr.path, fr.id);
                g.path_of.emplace(fr.id, fr.path);
            }
            for (const cg::db::IncludeLink& link : snap.include_links)
            {
                const auto it = g.path_of.find(link.includer);
                if (it == g.path_of.end())
                {
                    continue;
                }
                for (const cg::db::FileId target :
                     g.resolver.resolve(link.target, it->second))
                {
                    g.rev[target].push_back(link.includer);
                }
            }
            for (const auto& [fid, rows] : snap.fail_by_file)
            {
                for (const cg::db::FailureRow& failure : rows)
                {
                    for (const std::string_view dep :
                         detail::dep_paths(failure.deps_json))
                    {
                        const cg::db::FileId dep_id = fid_of(std::string{dep});
                        if (dep_id != 0)
                        {
                            g.rev[dep_id].push_back(fid);
                        }
                    }
                }
            }
            return g;
        }

        /**
         * @brief import 边并入反向图：import 是 modules 时代的包含——
         *        "解析范围=包含闭包"在 modules 语料上的正确读法是
         *        #include ∪ import。
         *
         * @internal 编辑模块接口（改导出面/删类型）后，import 它的消费
         *           TU 在 #include 图上与接口无任何边，不补这层边它们
         *           就不进闭包、不重解析，提取产物就地过期（增量库≠全
         *           量库）——向构建系统的依赖级联看齐：BMI 一变，全部
         *           import 消费者重编。模块名 → 接口文件的映射由命令面
         *           两跳拼出（库内不持久化模块归属，两条既有机制——
         *           CXXModules.json 的 BmiMap 与自建链的 P1689 provides
         *           ——都活在路由层，到不了这里；而每条命令都携带两跳的
         *           原材料）：模块名 --（任一条目的 module_feeds 投喂）
         *           --> pcm 绝对路径；pcm --（接口单元自己的
         *           module_output 产出）--> 接口源文件。边取两路并集：
         *           imports 表的书写 import 行（含降级 TU 的行 0 扫描
         *           行）；命令的投喂面（module_feeds 是解析真正消费过的
         *           BMI 集合，与构建系统的依赖清单同宽——它还覆盖无书
         *           写 import 的模块实现单元）。映射缺失（外部预建 BMI
         *           如 std、产出条目不在本编译库）的模块名跳过并计数，
         *           绝不崩：多解析一只 TU 是代价，漏解析一只 TU 是正确
         *           性缺口，宁可前者。
         */
        void build_import_reverse_graph_(
            const std::vector<cg::clang::CompileCommand>&    commands,
            const detail::PathLookup&                        fid_of,
            std::unordered_map<cg::db::FileId, std::vector<cg::db::FileId>>&
                rev)
        {
            cg::util::StringMap<std::string> interface_of_pcm;
            // 名字 → pcm 集合：同名多 pcm（外部投喂与库内自建并存、多配
            // 置同名异源）时任一 pcm 命中产出条目即成边——按名首写胜出会
            // 让命令序在先的外部条目遮蔽库内自建 pcm，整模块的 import 边
            // 静默转 unmapped（消费者不进闭包、增量库≠全量库）。
            cg::util::StringMap<cg::util::StringSet> pcms_of_module;
            for (const cg::clang::CompileCommand& cmd : commands)
            {
                if (!cmd.module_output.empty())
                {
                    interface_of_pcm.emplace(cmd.module_output, cmd.file);
                }
                for (const cg::clang::ModuleFeed& feed : cmd.module_feeds)
                {
                    pcms_of_module[feed.name].insert(feed.pcm);
                }
            }
            detail::ImportEdgeStats import_st;
            // 消费者无文件行（cmd.file 拼写与 files 表行不齐）的跳过计数
            // （合法形态计数，使命令拼写漂移导致的边丢失可观测）。
            std::int64_t import_skip_no_consumer_row = 0;
            for (const cg::db::ImportLink& link : cg::db::all_imports(store_))
            {
                detail::add_import_edge(
                    link.module_name,
                    link.file,
                    pcms_of_module,
                    interface_of_pcm,
                    fid_of,
                    rev,
                    import_st);
            }
            for (const cg::clang::CompileCommand& cmd : commands)
            {
                const cg::db::FileId consumer = fid_of(cmd.file);
                if (consumer == 0)
                {
                    // fresh 主文件：无既有行可过期，本就要解析；但拼写漂
                    // 移（cmd.file ≠ files 表行）的既有文件也落此处——计
                    // 数使其可观测。
                    ++import_skip_no_consumer_row;
                    continue;
                }
                for (const cg::clang::ModuleFeed& feed : cmd.module_feeds)
                {
                    detail::add_import_edge(
                        feed.name,
                        consumer,
                        pcms_of_module,
                        interface_of_pcm,
                        fid_of,
                        rev,
                        import_st);
                }
            }
            if (cg::util::cstd::get_env("CCG_DEBUG_DIAGS").has_value()
                && (!pcms_of_module.empty() || import_st.unmapped > 0))
            {
                try
                {
                    std::println(
                        std::cerr,
                        "IMPORT-CLOSURE modules={} interfaces={} edges={} "
                        "unmapped={} unmapped-unfed-name={} "
                        "unmapped-fed-no-iface={} unmapped-header-unit={} "
                        "edge-skip-no-iface-row={} "
                        "edge-skip-no-consumer-row={}",
                        pcms_of_module.size(),
                        interface_of_pcm.size(),
                        import_st.edges,
                        import_st.unmapped,
                        import_st.unmapped_unfed_name,
                        import_st.unmapped_fed_no_iface,
                        import_st.unmapped_header_unit,
                        import_st.skip_no_iface_row,
                        import_skip_no_consumer_row);
                }
                catch (...)
                {
                }
            }
        }

        /** @brief 路径是否被外部种子点名（按折叠键比对）。 */
        [[nodiscard]]
        static auto seeded_path_(const RunSnapshot& snap, std::string_view path)
            -> bool
        {
            return !snap.seed_fold.empty()
                   && snap.seed_fold.contains(cg::util::path_compare_key(path));
        }

        /**
         * @brief 内容变脏的写回三件套：脏集入册 + 新哈希 + 指纹刷新行。
         */
        static void note_content_dirty_(
            ContentScan&            out,
            const cg::db::FileRow&  fr,
            const detail::FileStat& st,
            const std::string&      h)
        {
            out.content_dirty.insert(fr.id);
            out.hash_writes[fr.id] = h;
            out.fp_writes.push_back(
                {.file_id = fr.id,
                 .mtime_ns = st.mtime_ns,
                 .size = st.size,
                 .cmd_digest = ""});
        }

        /** @brief stat 变而内容同：只补指纹刷新行（下一运行走快路径）。 */
        static void note_fingerprint_refresh_(
            ContentScan&            out,
            const cg::db::FileRow&  fr,
            const detail::FileStat& st)
        {
            out.fp_writes.push_back(
                {.file_id = fr.id,
                 .mtime_ns = st.mtime_ns,
                 .size = st.size,
                 .cmd_digest = ""});
        }

        /**
         * @brief pass 1b：非主文件的新鲜度扫描——内容脏集、抹除集与
         *        指纹/哈希写回载荷。
         *
         * @internal 无人包含的 cpp 源与 stat 落空的文件进抹除集（缺失
         *           主文件 + 已删文件）；被种子点名的文件无条件按内容
         *           脏处理。指纹身份 mtime+size：stat 变而内容同的只刷
         *           新指纹（下一运行走快路径），内容变了的记哈希写回。
         *           paranoid 档无条件哈希确认。
         */
        auto scan_content_dirty_(const RunSnapshot& snap, const FileGraph& g)
            -> ContentScan
        {
            ContentScan out;
            for (const cg::db::FileRow& fr : snap.existing_files)
            {
                if (g.main_paths.contains(fr.path)
                    || g.main_file_ids.contains(fr.id))
                {
                    continue;
                }
                const bool included_somewhere = g.rev.contains(fr.id);
                if (cg::util::is_cpp_source_file(fr.path)
                    && !included_somewhere)
                {
                    out.erased.insert(fr.id);
                    continue;
                }
                const detail::FileStat st = detail::stat_file(fr.path);
                if (!st.ok)
                {
                    out.erased.insert(fr.id);
                    continue;
                }
                if (seeded_path_(snap, fr.path))
                {
                    note_content_dirty_(
                        out,
                        fr,
                        st,
                        detail::hash_file(fr.path));
                    continue;
                }
                const cg::db::FingerprintRow* fp = nullptr;
                if (const auto fp_it = snap.fp_by_file.find(fr.id);
                    fp_it != snap.fp_by_file.end())
                {
                    for (const cg::db::FingerprintRow& cand : fp_it->second)
                    {
                        if (cand.cmd_digest.empty())
                        {
                            fp = &cand;
                            break;
                        }
                    }
                }
                if (fr.status != cg::util::ParseStatus::Ok || fp == nullptr)
                {
                    note_content_dirty_(
                        out,
                        fr,
                        st,
                        detail::hash_file(fr.path));
                    continue;
                }
                if (opt_.paranoid)
                {
                    const std::string h = detail::hash_file(fr.path);
                    if (fr.content_hash.has_value() && *fr.content_hash == h)
                    {
                        if (fp->mtime_ns != st.mtime_ns || fp->size != st.size)
                        {
                            note_fingerprint_refresh_(out, fr, st);
                        }
                    }
                    else
                    {
                        note_content_dirty_(out, fr, st, h);
                    }
                }
                else if (fp->mtime_ns == st.mtime_ns && fp->size == st.size)
                {
                }
                else
                {
                    const std::string h = detail::hash_file(fr.path);
                    if (fr.content_hash.has_value() && *fr.content_hash == h)
                    {
                        note_fingerprint_refresh_(out, fr, st);
                    }
                    else
                    {
                        note_content_dirty_(out, fr, st, h);
                    }
                }
            }
            return out;
        }

        /**
         * @brief 头级缓存与指令门槛的公共输入：包含图前向边与指令摘要
         *        扫描。
         *
         * @internal 前向边（includer -> 解析目标）提前构建：下方闭包摘要
         *           （缓存键输入）与第二遍解析（配置变更域）的包含差量
         *           共用。指令哈希门槛（门控半）：内容真变脏的文件按窄
         *           版指令摘要分流「普通改动/指令改动」（三变体样本误杀
         *           0 的窄版为产品接线变体；Rider 结构集对 define 值改动
         *           敏感——保守判异只损收益不损正确性）。本批只观测不改
         *           行为：计数进摘要与 meta，摘要基线落 file_instr_digest
         *           供后续运行比对。基线缺席的非脏文件顺带补扫（全语料
         *           一次 0.237s 实测口径）。
         */
        auto prepare_headcache_inputs_(
            const RunSnapshot&                        snap,
            const FileGraph&                          g,
            const std::unordered_set<cg::db::FileId>& content_dirty,
            IndexSummary&                             sum)
            -> std::unordered_map<cg::db::FileId, std::vector<cg::db::FileId>>
        {
            std::unordered_map<cg::db::FileId, std::vector<cg::db::FileId>> fwd;
            for (const cg::db::IncludeLink& link : snap.include_links)
            {
                const auto it = g.path_of.find(link.includer);
                if (it == g.path_of.end())
                {
                    continue;
                }
                for (const cg::db::FileId target :
                     g.resolver.resolve(link.target, it->second))
                {
                    fwd[link.includer].push_back(target);
                }
            }

            const bool c1_debug =
                cg::util::cstd::get_env("CCG_DEBUG_C1").has_value();
            const auto old_digests = store_.file_instr_digest_all();
            // 内容变脏的既有文件：分类 + 基线更新。
            for (const cg::db::FileId fid : content_dirty)
            {
                const auto pit = g.path_of.find(fid);
                if (pit == g.path_of.end())
                {
                    continue;
                }
                const bool is_main = g.main_paths.contains(pit->second)
                                     || g.main_file_ids.contains(fid);
                const auto fresh =
                    hc_.scan_instr_digest_(fid, pit->second, is_main, c1_debug);
                if (!fresh.has_value())
                {
                    continue;
                }
                const auto  oit = old_digests.find(fid);
                const char* cls = "normal";
                if (oit == old_digests.end())
                {
                    cls = "first-seen";
                    ++sum.c1_first_seen;
                }
                else if (oit->second.d_narrow != fresh->narrow)
                {
                    cls = "instr";
                    ++sum.c1_instr_changes;
                }
                else
                {
                    ++sum.c1_normal_changes;
                }
                if (c1_debug)
                {
                    try
                    {
                        std::println(
                            std::cerr,
                            "C1 dirty file='{}' class={} main={}",
                            pit->second,
                            cls,
                            is_main ? 1 : 0);
                    }
                    catch (...)
                    {
                    }
                }
            }
            // 基线补种：无行的既有非主文件（首跑全量在此一次扫齐）。
            for (const cg::db::FileRow& fr : snap.existing_files)
            {
                if (content_dirty.contains(fr.id) || old_digests.contains(fr.id)
                    || g.main_paths.contains(fr.path)
                    || g.main_file_ids.contains(fr.id))
                {
                    continue;
                }
                hc_.scan_instr_digest_(fr.id, fr.path, false, c1_debug);
            }
            return fwd;
        }

        /**
         * @brief 头级缓存实例化：闭包摘要（缓存键）与主文件锚哈希面。
         *
         * @internal 闭包摘要：每个既有文件在其联合包含图前向闭包（含
         *           自身）上的「路径 × 内容哈希」并集摘要。本运行的新
         *           哈希（hash_writes）即时叠加；无哈希的文件以哨兵 '?'
         *           入摘要——闭包内出现未知内容即键失配（miss）。主文件
         *           锚哈希面：每个去重条目的主文件内容哈希（重解析者用
         *           计划算好的新哈希，未动者回退库存哈希——库存哈希在提
         *           交段保证覆盖每个被跟踪文件）。无哈希（新条目）不参
         *           与缓存。
         */
        void instantiate_headcache_(
            const RunSnapshot&           snap,
            const FileGraph&             g,
            const std::vector<MainPlan>& plans,
            const std::map<std::pair<std::string, std::string>, std::size_t>&
                                                                   dedup,
            const std::unordered_map<cg::db::FileId, std::string>& hash_writes,
            const std::
                unordered_map<cg::db::FileId, std::vector<cg::db::FileId>>& fwd,
            const std::string& engine_token,
            const std::string& roots_digest,
            IndexSummary&      sum)
        {
            std::unordered_map<cg::db::FileId, std::string> hash_now;
            hash_now.reserve(snap.existing_files.size() * 2);
            for (const cg::db::FileRow& fr : snap.existing_files)
            {
                hash_now.emplace(
                    fr.id,
                    fr.content_hash.has_value() ? *fr.content_hash
                                                : std::string{"?"});
            }
            for (const auto& [fid, h] : hash_writes)
            {
                hash_now[fid] = h;
            }
            for (const cg::db::FileRow& fr : snap.existing_files)
            {
                std::vector<std::pair<std::string, const std::string*>> parts;
                std::unordered_set<cg::db::FileId> seen{fr.id};
                std::vector<cg::db::FileId>        queue{fr.id};
                while (!queue.empty())
                {
                    const cg::db::FileId f = queue.back();
                    queue.pop_back();
                    const auto hit = hash_now.find(f);
                    parts.emplace_back(
                        g.path_of.at(f),
                        hit != hash_now.end() ? &hit->second : nullptr);
                    if (const auto fit = fwd.find(f); fit != fwd.end())
                    {
                        for (const cg::db::FileId t : fit->second)
                        {
                            if (seen.insert(t).second)
                            {
                                queue.push_back(t);
                            }
                        }
                    }
                }
                std::ranges::sort(
                    parts,
                    [](const auto& a, const auto& b)
                    { return a.first < b.first; });
                std::string buf;
                for (const auto& [p, h] : parts)
                {
                    buf += p;
                    buf += '\t';
                    buf += h != nullptr ? *h : std::string{"?"};
                    buf += '\n';
                }
                hc_.head_closure_of_.emplace(
                    fr.path,
                    cg::util::sha256_hex(std::as_bytes(std::span{buf})));
            }
            hc_.headcache_.emplace(
                engine_token + "#" + roots_digest,
                &hc_.head_closure_of_);
            hc_.headcache_->load(store_, g.path_of);
            for (std::size_t i = 0; i < plans.size(); ++i)
            {
                const auto key = std::pair{plans[i].cmd->file, plans[i].digest};
                if (dedup.at(key) != i)
                {
                    continue;
                }
                if (!plans[i].hash.empty())
                {
                    hc_.hc_main_hash_of_[plans[i].cmd->file] = plans[i].hash;
                }
                else if (plans[i].fid != 0)
                {
                    const auto rit = snap.row_by_path.find(plans[i].cmd->file);
                    if (rit != snap.row_by_path.end()
                        && rit->second.content_hash.has_value())
                    {
                        hc_.hc_main_hash_of_[plans[i].cmd->file] =
                            *rit->second.content_hash;
                    }
                }
            }
            sum.headcache_enabled = 1;
            if (cg::util::cstd::get_env("CCG_DEBUG_C1").has_value())
            {
                try
                {
                    std::println(
                        std::cerr,
                        "HEADCACHE enabled files_with_closure={}",
                        hc_.head_closure_of_.size());
                }
                catch (...)
                {
                }
            }
        }

        /**
         * @brief 波式分解开关读取与头级缓存实例化。
         *
         * @internal 波式分解：解析期逐波拆解+即时释放——成功 TU 的
         *           符号/边进全局去重槽，分析载荷与包含差原料进账
         *           本，原始载荷即刻归还；一切库写入仍在提交事务
         *           （波内零库写，kill 重做窗口天然干净）。开关
         *           CCG_WAVE_SIZE（0=关=现状单趟）。
         *           头级缓存启用判定（宁可 miss 的总闸）：默认关、
         *           CCG_HEADCACHE=1 显式开——沙盒实测（启用判定口
         *           径：687TU 语料热库两轮）命中率 0.5%（远低于 40%
         *           线）且回放轮出现 1 个空键符号漂移（__print@stdexec
         *           头，根因未诊断完），宁漏勿错：回放路径在语料尺度
         *           证明等价之前不进默认路径。fb 波式分解在开时同样
         *           禁用（记录面会被搬空）。
         */
        void prepare_wave_and_headcache_(
            const RunSnapshot&     snap,
            const FileGraph&       graph,
            std::vector<MainPlan>& plans,
            const std::map<std::pair<std::string, std::string>, std::size_t>&
                                                             dedup,
            std::unordered_map<cg::db::FileId, std::string>& hash_writes,
            const std::
                unordered_map<cg::db::FileId, std::vector<cg::db::FileId>>& fwd,
            const std::string& engine_token,
            const std::string& roots_digest,
            IndexSummary&      sum)
        {
            fb_.fb_wave_size_ = cg::util::parse_bounded(
                cg::util::cstd::get_env("CCG_WAVE_SIZE"),
                0);
            fb_.fb_active_ = fb_.fb_wave_size_ > 0;
            const bool headcache_on = cg::util::cstd::get_env("CCG_HEADCACHE")
                                          == std::optional<std::string>{"1"}
                                      && !fb_.fb_active_;
            if (headcache_on)
            {
                instantiate_headcache_(
                    snap,
                    graph,
                    plans,
                    dedup,
                    hash_writes,
                    fwd,
                    engine_token,
                    roots_digest,
                    sum);
            }
        }

        /**
         * @brief 模块生产者的标准版本映射（module_output 路径 → std）。
         */
        [[nodiscard]]
        cg::util::StringMap<std::string> collect_producer_std_of_(
            const std::vector<cg::clang::CompileCommand>& commands)
        {
            cg::util::StringMap<std::string> out;
            for (const cg::clang::CompileCommand& cmd : commands)
            {
                if (!cmd.module_output.empty())
                {
                    out.emplace(
                        cmd.module_output,
                        detail::std_of_argv(cmd.argv));
                }
            }
            return out;
        }

        /**
         * @brief pass 1 的单条目新鲜度分类：在已填 cmd/digest 的计划上
         *        补齐 fid/stat/parse/missing/hash/failure_skip。
         *
         * @internal 决策链逐层早退：盘缺 → 强制/播种/新条目/不可指纹
         * （一律重试）→ 失败记录世界比对 → 历史正常条目的 stat 快路径
         * 与哈希确认。调用方保证去重先于本函数（重复条目不付 stat 代价）。
         */
        [[nodiscard]]
        MainPlan plan_entry_(
            const cg::clang::CompileCommand&            cmd,
            MainPlan                                    p,
            const cg::util::StringMap<cg::db::FileRow>& row_by_path,
            const cg::util::StringMap<cg::db::FileRow>& drift_row,
            const std::unordered_map<
                cg::db::FileId,
                std::vector<cg::db::FingerprintRow>>& fp_by_file,
            const std::unordered_map<
                cg::db::FileId,
                std::vector<cg::db::FailureRow>>& fail_by_file,
            bool                                  force_all,
            const cg::util::StringSet&            seed_fold,
            const std::string&                    engine_token,
            const std::string&                    roots_digest) const
        {
            const auto             row_it = row_by_path.find(cmd.file);
            const cg::db::FileRow* row =
                row_it == row_by_path.end() ? nullptr : &row_it->second;
            // 漂移条目：精确拼写未命中但折叠到同一物理文件（Windows
            // 上仅大小写不同）。行 id 就是身份：复用既有行，不因拼写
            // 差异触发重解析——内容新鲜度仍由 stat/哈希与种子判定。
            if (row == nullptr)
            {
                if (const auto drift_it = drift_row.find(cmd.file);
                    drift_it != drift_row.end())
                {
                    row = &drift_it->second;
                }
            }
            if (row != nullptr)
            {
                p.fid = row->id;
            }
            p.st = detail::stat_file(cmd.file);
            if (!p.st.ok)
            {
                p.missing = true;
                return p;
            }
            const cg::db::FingerprintRow* fp_row = nullptr;
            if (row != nullptr)
            {
                const auto fp_it = fp_by_file.find(row->id);
                if (fp_it != fp_by_file.end())
                {
                    for (const cg::db::FingerprintRow& cand : fp_it->second)
                    {
                        if (cand.cmd_digest == p.digest)
                        {
                            fp_row = &cand;
                            break;
                        }
                    }
                }
            }

            // 逐条目的失败判定：force/种子/无行/无指纹一律重试；
            // 其余情况只有在该条目没有失败记录、或失败记录里的世界
            // 状态（引擎/feed/根集/内容/依赖闭包）变了、或瞬时类退避
            // 到期时才重试。绝不能再用 files.parse_status != Ok 做判定
            // ——整文件状态是汇总，一条失败条目会因此污染同文件另一条
            // 成功条目，重试失败后经符号末日把整语料拉进重解析。
            const bool seeded =
                !seed_fold.empty()
                && seed_fold.contains(cg::util::path_compare_key(cmd.file));
            if (force_all || seeded || row == nullptr || fp_row == nullptr)
            {
                p.parse = true;
            }
            else
            {
                const cg::db::FailureRow* failure = nullptr;
                if (const auto fit = fail_by_file.find(row->id);
                    fit != fail_by_file.end())
                {
                    for (const cg::db::FailureRow& cand : fit->second)
                    {
                        if (cand.cmd_digest == p.digest)
                        {
                            failure = &cand;
                            break;
                        }
                    }
                }
                if (failure == nullptr)
                {
                    // 无失败记录：该条目历史上是 Ok，走正常新鲜度。
                    if (opt_.paranoid)
                    {
                        p.hash = detail::hash_file(cmd.file);
                        p.parse = !row->content_hash.has_value()
                                  || *row->content_hash != p.hash;
                    }
                    else if (
                        fp_row->mtime_ns == p.st.mtime_ns
                        && fp_row->size == p.st.size)
                    {
                        // stat 快路径：身份未变，世界未动。
                    }
                    else
                    {
                        p.hash = detail::hash_file(cmd.file);
                        if (!row->content_hash.has_value()
                            || *row->content_hash != p.hash)
                        {
                            p.parse = true;
                        }
                    }
                }
                else if (
                    failure->engine_token != engine_token
                    || failure->roots_digest != roots_digest
                    || failure->feed_digest != detail::feed_digest_of(cmd)
                    || detail::deps_changed(failure->deps_json))
                {
                    p.parse = true; // 世界变了
                }
                else
                {
                    // 主文件 "touch 不触发、改内容才触发"：stat 变化后
                    // 用 content_hash 复核，字节未变即视为世界未变（
                    // checkout/branch switch 的 mtime 抖动同理）。依赖
                    // 闭包另按 deps_changed 的 stat 身份判定，见上。
                    const bool content_same =
                        (failure->mtime_ns == p.st.mtime_ns
                         && failure->size == p.st.size)
                        || (!failure->content_hash.empty() &&
                            [&]
                            {
                                p.hash = detail::hash_file(cmd.file);
                                return !p.hash.empty()
                                       && p.hash == failure->content_hash;
                            }());
                    if (!content_same)
                    {
                        p.parse = true;
                    }
                    else if (
                        detail::is_transient_failure_class(
                            failure->failure_class)
                        && cg::util::cstd::epoch_ms() >= failure->retry_after)
                    {
                        p.parse = true; // 瞬时失败退避到期
                    }
                    else
                    {
                        p.failure_skip = failure;
                    }
                }
            }
            if (p.parse && p.hash.empty())
            {
                p.hash = detail::hash_file(cmd.file);
            }
            return p;
        }
    };
} // namespace cg::graph
