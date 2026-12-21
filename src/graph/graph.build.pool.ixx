/**
 * @module cg.graph.build.pool
 *
 * @brief 索引器的解析池层：解析池驱动、池任务与单次解析尝试、诊断
 *        分类、坏缓存失效、运行注记聚合、头级缓存记账、波末与符号拆
 *        解、解析期租约心跳的启停与测试钩子。
 *
 * @internal 继承链的一层：继承 cg.graph.build.plan，对外只有
 *           cg.graph.build 的 Indexer。
 */
export module cg.graph.build.pool;

import std;
import cg.util;
import cg.util.cstd;
import cg.util.platform;
import cg.db.schema;
import cg.clang.capi.model;
import cg.clang.compile_db.model;
import cg.clang.tu.argv;
import cg.clang.tu.parse;
import cg.clang.bmi.manifest;
import cg.clang.pch.manifest;
import cg.extract.model;
import cg.extract.visitor;
import cg.analysis.model;
import cg.analysis.collect;
import cg.graph.headcache;
import cg.graph.waveflush;
import cg.graph.build.model;
import cg.graph.build.files;
import cg.graph.build.digest;
import cg.graph.build.diagnostics;
import cg.graph.build.keepalive;
import cg.graph.build.plan;

export namespace cg::graph
{
    /**
     * @brief 索引器的解析池层：解析池驱动、池任务与单次解析尝试、诊断
     *        分类、坏缓存失效、运行注记聚合、头级缓存记账、波末与符号拆
     *        解、解析期租约心跳的启停与测试钩子。
     */
    class IndexerPool : public IndexerPlan
    {
    public:
        using IndexerPlan::IndexerPlan;

    protected:
        /**
         * @brief 波末拆解：把一波成功 TU 的解析产物搬进驻留槽，原始载荷
         *        即刻归还。
         *
         * @internal 波内零库写（kill 重做窗口天然干净），新行登记属提交
         *           事务、路径身份只读。波尾做工作集软裁剪——拆解与释放
         *           刚把本波尸体页变垃圾，此刻是物理内存的天然最低点，
         *           把"已释放未归还"的堆高水位页还回操作系统；每波恰一
         *           次，禁在波峰或 TU 粒度调用（会把活数据一并踢出，热页
         *           软缺页重填白付代价）。裁剪耗时计入 flush 计时段。
         */
        void flush_wave_frame_(
            std::size_t                 a,
            std::size_t                 b,
            const std::vector<StaleTu>& jobs,
            std::vector<TuResult>&      results,
            const detail::PathLookup&   fid_of)
        {
            const auto t_fw0 = std::chrono::steady_clock::now();
            // 裁剪打点的"前"值：拆解释放之前的工作集水位。
            const double ws_before_mb = cg::util::platform::working_set_mb();
            for (std::size_t t = a; t < b; ++t)
            {
                if (!results[t].failure.empty())
                {
                    continue; // 失败 TU 不进槽（失败串与计时留在 TuResult）
                }
                cg::extract::TuExtract& ex = results[t].ex;
                fb_.fb_ledger_.emplace_back();
                detail::WaveFlush::FlushLedgerTu& lt = fb_.fb_ledger_.back();
                lt.job = t;
                lt.cmd = jobs[t].cmd;
                lt.fid = jobs[t].fid;
                lt.digest = jobs[t].digest;
                lt.analysis = std::move(results[t].analysis);
                lt.includes = std::move(ex.includes);
                lt.imports = std::move(ex.imports);
                lt.unresolved_calls = std::move(ex.unresolved_calls);
                lt.inst_evidence = std::move(ex.inst_evidence);
                lt.inst_seen = std::move(ex.inst_seen);
                lt.inst_call_sites = std::move(ex.inst_call_sites);
                lt.keep_keys.reserve(ex.symbols.size());
                decompose_symbols_(ex, lt, fid_of);
                const std::uint32_t tu_idx =
                    static_cast<std::uint32_t>(fb_.fb_ledger_.size() - 1);
                fb_.decompose_edges_(ex, lt, tu_idx);
                fb_.decompose_analysis_(lt, tu_idx);
                // 即时释放：重型原始载荷归还。
                std::vector<cg::analysis::TypeHintRec>().swap(
                    lt.analysis.hints);
                std::vector<cg::analysis::CallSiteRec>().swap(
                    lt.analysis.call_sites);
                std::vector<cg::analysis::LambdaSymRec>().swap(
                    lt.analysis.lambda_symbols);
                std::vector<cg::extract::SymbolRec>().swap(ex.symbols);
                std::vector<cg::extract::EdgeRec>().swap(ex.edges);
                std::vector<std::string>().swap(ex.errors);
            }
            ++fb_.fb_waves_;
            cg::util::platform::trim_working_set();
            const double ws_after_mb = cg::util::platform::working_set_mb();
            fb_.t_flush_us_ += std::chrono::duration<double>(
                                   std::chrono::steady_clock::now() - t_fw0)
                                   .count()
                               * 1e6;
            if (opt_.progress)
            {
                // 无裁剪协同的平台（working_set_mb 恒 -1）隐藏打点。
                const std::string ws_field = ws_before_mb >= 0.0
                                                 ? std::format(
                                                       " ws {:.0f}->{:.0f}MB",
                                                       ws_before_mb,
                                                       ws_after_mb)
                                                 : std::string{};
                std::println(
                    std::cerr,
                    "  flush-wave #{}: TUs [{},{}), sym slots {}, edge slots "
                    "{}, lam/hint/site slots {}/{}/{}, ledger TUs {},{} "
                    "total {:.0f}us",
                    fb_.fb_waves_,
                    a,
                    b,
                    fb_.fb_syms_.size(),
                    fb_.fb_edges_.size(),
                    fb_.fb_lams_.size(),
                    fb_.fb_hints_.size(),
                    fb_.fb_sites_.size(),
                    fb_.fb_ledger_.size(),
                    ws_field,
                    fb_.t_flush_us_);
            }
        }

        /**
         * @brief 单 TU 符号两遍搬移：第一遍只读记账，第二遍末次载荷进槽。
         *
         * @internal 两遍分离的不变式：末次载荷先记账后搬移——父别名视图
         *           指向本 TU 更早的符号串，逐槽搬移会使其失效，次序颠倒
         *           即父别名视图悬垂。第一遍维护槽序（首现建槽定 SymId
         *           分配序）、解析父别名并把 keep/def 集 intern 进账本
         *           （含 fresh 并集登记）；第二遍整体搬移后对
         *           keep_keys/def_paths 排序去重（下游判定吃升序唯一号）。
         */
        void decompose_symbols_(
            cg::extract::TuExtract&           ex,
            detail::WaveFlush::FlushLedgerTu& lt,
            const detail::PathLookup&         fid_of)
        {
            const bool tu_is_cxx =
                lt.cmd != nullptr
                && cg::clang::is_cxx_command(lt.cmd->file, lt.cmd->argv);
            std::unordered_map<std::size_t, std::pair<std::size_t, std::string>>
                last_upd;
            {
                cg::util::StringMap<std::string_view> record_key;
                for (std::size_t i = 0; i < ex.symbols.size(); ++i)
                {
                    const cg::extract::SymbolRec& s = ex.symbols[i];
                    std::string                   parent_key;
                    if (!s.parent.empty())
                    {
                        const std::string alias = parent_alias_of(s);
                        if (!alias.empty())
                        {
                            if (const auto it = record_key.find(alias);
                                it != record_key.end())
                            {
                                parent_key = it->second; // 拷贝出视图
                            }
                        }
                    }
                    const auto [it, fresh] = fb_.fb_sym_of_.try_emplace(
                        s.unique_key,
                        static_cast<std::uint32_t>(fb_.fb_syms_.size()));
                    if (fresh)
                    {
                        fb_.fb_syms_.emplace_back();
                    }
                    const auto [uit, ufirst] = last_upd.try_emplace(it->second);
                    static_cast<void>(ufirst); // 首插与更新同途
                    uit->second.first = i;
                    uit->second.second = std::move(parent_key);
                    if (s.kind == cg::extract::SymKind::Record
                        || s.kind == cg::extract::SymKind::Enumeration)
                    {
                        record_key.insert_or_assign(
                            record_alias(s),
                            s.unique_key);
                    }
                    lt.keep_keys.push_back(fb_.intern_fb_key_(s.unique_key));
                    lt.def_paths.push_back(fb_.intern_fb_path_(s.file));
                    if (const cg::db::FileId f = fid_of(s.file); f != 0)
                    {
                        fb_.fb_fresh_union_[f].insert(lt.keep_keys.back());
                    }
                }
            }
            // 第二遍（搬移）：载荷进槽；已有来自 C++ 的载荷时，C 翻译单元
            // 不覆写，保持显示拼写与编译数据库顺序无关。
            for (auto& [slot_idx, upd] : last_upd)
            {
                detail::WaveFlush::FlushSymSlot& slot = fb_.fb_syms_[slot_idx];
                if (tu_is_cxx || !slot.from_cxx)
                {
                    slot.rec = std::move(ex.symbols[upd.first]);
                    slot.parent_key = std::move(upd.second);
                    slot.from_cxx = tu_is_cxx;
                }
            }
            std::ranges::sort(lt.keep_keys);
            lt.keep_keys.erase(
                std::unique(lt.keep_keys.begin(), lt.keep_keys.end()),
                lt.keep_keys.end());
            std::ranges::sort(lt.def_paths);
            lt.def_paths.erase(
                std::unique(lt.def_paths.begin(), lt.def_paths.end()),
                lt.def_paths.end());
        }

        /**
         * @brief 陈旧 TU 的解析池编排：按波投池解析，波末拆解释放，收尾
         *        聚合计时与观测计数。
         *
         * @internal 波切分守批不切文件纪律（同主文件的相邻 TU 并入同
         *           波）；关波式分解时单段整趟。每工人一份 Index/
         *           PathCaseCache 槽（工人号 1 起 → 槽号 wid-1，工人线程
         *           生命周期内跨任务复用，槽由各工人独占读写、无锁）。
         *           progress_wid/progress_body 是 thread_local 的任务体 →
         *           完成回调传话对（两者在同一工人线程上先后被池调用）
         *           ——保持 thread_local 存储期、只在调用链上传引用，上
         *           提为类成员会引入数据竞争。pool_a/pool_b 供池闭包取
         *           段基（pool::run 同步执行，值在段内不变）。复跑按
         *           result_base_ 基线只跑尾部。
         */
        void run_parse_pool_(
            const std::vector<StaleTu>&             jobs,
            std::vector<TuResult>&                  results,
            IndexSummary&                           sum,
            const std::string&                      engine_token,
            const cg::util::StringMap<std::string>& producer_std_of,
            const detail::PathLookup&               fid_of)
        {
            if (jobs.empty() || results.size() != jobs.size())
            {
                return;
            }
            const int worker_n =
                cg::util::pool::resolve_worker_count(opt_.jobs, jobs.size());
            const std::size_t worker_count = static_cast<std::size_t>(worker_n);

            const std::size_t first = result_base_;
            const std::size_t total = jobs.size() - first;
            PoolCounters      counters;

            if (opt_.progress)
            {
                std::println(
                    std::cerr,
                    "  parsing {} stale TUs on {} workers (mode: {})",
                    total,
                    worker_count,
                    sum.mode);
            }

            // 调试输出与进度行的共同互斥：解析尝试内部的调试打印与
            // 完成回调的进度行经同一把锁串行，两路输出不会交错。
            std::mutex                                     stderr_mx;
            std::vector<std::unique_ptr<cg::clang::Index>> index_slots(
                worker_count);
            std::vector<std::unique_ptr<cg::util::PathCaseCache>> cache_slots(
                worker_count);
            thread_local int         progress_wid = 0;
            thread_local std::string progress_body;

            std::size_t pool_a = first;
            std::size_t pool_b = jobs.size();
            std::size_t wave_no = 0;
            for (std::size_t w0 = first; w0 < jobs.size();)
            {
                std::size_t w1 =
                    fb_.fb_active_
                        ? std::min(
                              w0 + static_cast<std::size_t>(fb_.fb_wave_size_),
                              jobs.size())
                        : jobs.size();
                while (w1 < jobs.size()
                       && jobs[w1].cmd->file == jobs[w1 - 1].cmd->file)
                {
                    ++w1;
                }
                pool_a = w0;
                pool_b = w1;
                ++wave_no;
                if (opt_.progress && fb_.fb_active_)
                {
                    std::println(
                        std::cerr,
                        "  wave {}: TUs [{},{})",
                        wave_no,
                        w0,
                        w1);
                }
                cg::util::pool::run({
                    .count = pool_b - pool_a,
                    .requested = worker_n,
                    .before =
                        [&](std::size_t a, std::size_t b)
                    {
                        return jobs[pool_a + a].size != jobs[pool_a + b].size
                                   ? jobs[pool_a + a].size
                                         > jobs[pool_a + b].size
                                   : a < b;
                    },
                    .task =
                        [&, this](std::size_t i, int wid)
                    {
                        // 槽号解引用与转发：工人号独占语义在此可见。
                        parse_pool_task_(
                            index_slots[static_cast<std::size_t>(wid - 1)],
                            cache_slots[static_cast<std::size_t>(wid - 1)],
                            pool_a + i,
                            wid,
                            jobs,
                            results,
                            engine_token,
                            producer_std_of,
                            counters,
                            stderr_mx,
                            progress_wid,
                            progress_body);
                    },
                    .on_done =
                        [&](std::size_t done)
                    {
                        if (!opt_.progress)
                        {
                            return;
                        }
                        try
                        {
                            const std::scoped_lock lock{stderr_mx};
                            std::println(
                                std::cerr,
                                "  [w{} {}/{}]{} {}",
                                progress_wid,
                                done,
                                pool_b - pool_a,
                                wave_no != 0 && fb_.fb_active_
                                    ? std::format(" wv{}", wave_no)
                                    : std::string{},
                                progress_body);
                        }
                        catch (...)
                        {
                        }
                    },
                });
                if (fb_.fb_active_)
                {
                    flush_wave_frame_(w0, w1, jobs, results, fid_of);
                }
                w0 = w1;
            }

            for (std::size_t i = first; i < results.size(); ++i)
            {
                timing_.t_parse_us_ += results[i].parse_us;
                timing_.t_visit_us_ += results[i].visit_us;
                timing_.t_collect_us_ += results[i].analysis_us;
                if (results[i].failure.empty())
                {
                    sum.inst_bodies_seen += results[i].ex.inst_bodies_seen;
                    sum.inst_bodies_truncated +=
                        results[i].ex.inst_bodies_truncated;
                    sum.external_dropped += results[i].ex.external_dropped;
                }
            }
            aggregate_run_notes_(jobs, results, first, counters, sum);
            invalidate_bad_caches_(jobs, results, first);
            record_headcache_(jobs, results, first);
            result_base_ = results.size();
        }

        /**
         * @brief 单个陈旧 TU 的工人侧解析：惰性建本工人槽位，影子 PCH
         *        重试梯上完整重放，失败分账并拼进度行主体。
         *
         * @internal 重试阶梯：记录 argv → PCH 文本回退；档位只向后走，
         *           触发条件各自守卫（无隐式旗标注入：忠实重放，失败如
         *           实记名）。单次尝试的完整重放（校验 → parse → 分类 →
         *           守卫化 extract/analysis）在 parse_attempt_。影子跳的
         *           错误级诊断条数区分触发形态：>0 = 影子 PCH 装载成功、
         *           TU 自身诊断失败；0 = 影子装载本身失败（无诊断 NULL-TU
         *           或 AST 读异常）。文本回退（规划即回退或影子失败后
         *           重试）的两种结局分账：解析成功 = 回退救回；仍失败 =
         *           pch-fallback-failed 具名类（不再与纯 pch-unusable 混
         *           计），原因写进失败文本（→ failures 表与
         *           files.last_error）。-v 逐 TU 成功行带 PCH 判定原因、
         *           改写、消毒与良性错误注记（失败行不携带良性注记）。
         *           进度行主体（完成序号由池的完成回调补上）经线程局部
         *           递给完成回调，在池互斥下打印。
         *
         * @param index_slot 本工人独占的 Index 槽（首任务惰性建）。
         * @param cache_slot 本工人独占的路径大小写缓存槽（同上）。
         * @param job_i jobs 内的绝对下标（段基由调用方加好）。
         * @param progress_wid thread_local 传话对的工人号槽（引用传入，
         *                    存储期保持在调用方）。
         * @param progress_body thread_local 传话对的行主体槽（同上）。
         */
        // ccg-out-param: 并发解析池的工作线程共享槽位（thread_local 传话对）
        void parse_pool_task_(
            std::unique_ptr<cg::clang::Index>&        index_slot,
            std::unique_ptr<cg::util::PathCaseCache>& cache_slot,
            std::size_t                               job_i,
            int                                       wid,
            const std::vector<StaleTu>&               jobs,
            std::vector<TuResult>&                    results,
            const std::string&                        engine_token,
            const cg::util::StringMap<std::string>&   producer_std_of,
            PoolCounters&                             counters,
            std::mutex&                               stderr_mx,
            int&                                      progress_wid,
            std::string&                              progress_body)
        {
            if (!index_slot)
            {
                index_slot = std::make_unique<cg::clang::Index>();
            }
            if (!cache_slot)
            {
                cache_slot = std::make_unique<cg::util::PathCaseCache>();
            }
            const cg::clang::Index&  index = *index_slot;
            cg::util::PathCaseCache& case_cache = *cache_slot;
            const StaleTu&           tu = jobs[job_i];
            TuResult&                out = results[job_i];
            // 影子 PCH 加载失败（PCH/宏/LangOpts 硬失败）时，重试规划器
            // 预先算好的文本回退 argv；成功则不把 TU 计入失败。只有真正
            // 尝试过解析才重试。
            const bool pch_shadow =
                tu.cmd->pch.status == cg::clang::PchUse::Status::shadow
                && !tu.cmd->pch_fallback_argv.empty();
            enum class RetryStage
            {
                recorded,
                text_fallback
            };
            RetryStage  stage = RetryStage::recorded;
            bool        used_pch_fallback = false;
            std::size_t shadow_diag_errors = 0;
            TuResult    state{};
            for (;;)
            {
                const std::vector<std::string>& argv =
                    stage == RetryStage::recorded ? tu.cmd->argv
                                                  : tu.cmd->pch_fallback_argv;
                state.failure.clear();
                state.ex = {};
                const AttemptOut attempt = parse_attempt_(
                    index,
                    tu,
                    argv,
                    engine_token,
                    producer_std_of,
                    case_cache,
                    stderr_mx,
                    counters,
                    std::move(state));
                state = std::move(attempt.result);
                if (stage == RetryStage::recorded)
                {
                    shadow_diag_errors = attempt.error_count;
                }
                if (stage == RetryStage::recorded && pch_shadow
                    && attempt.did_parse && !state.failure.empty())
                {
                    used_pch_fallback = true;
                    stage = RetryStage::text_fallback;
                    continue; // 影子 PCH 失败：同轮文本回退重试
                }
                break;
            }
            out = std::move(state);
            const bool fallback_path =
                tu.cmd->pch.status == cg::clang::PchUse::Status::text_fallback
                || used_pch_fallback;
            if (out.failure.empty())
            {
                if (fallback_path)
                {
                    ++counters.pch_fallback_ok;
                }
            }
            else if (fallback_path)
            {
                ++counters.pch_fallback_failed;
                out.failure =
                    std::format("pch-fallback-failed: {}", out.failure);
                if (tu.cmd->pch.status
                        == cg::clang::PchUse::Status::text_fallback
                    && !tu.cmd->pch.note.empty())
                {
                    out.failure += std::format(" [pch: {}]", tu.cmd->pch.note);
                }
                else if (used_pch_fallback)
                {
                    out.failure +=
                        shadow_diag_errors > 0
                            ? std::format(
                                  " [pch: shadow attempt had {} "
                                  "diagnostic error(s) and the "
                                  "text fallback also failed]",
                                  shadow_diag_errors)
                            : std::string{" [pch: shadow PCH load failed "
                                          "and the text fallback also "
                                          "failed]"};
                }
            }
            else if (
                !out.failure.empty()
                && tu.cmd->pch.status
                       == cg::clang::PchUse::Status::replay_degraded
                && !tu.cmd->pch.note.empty())
            {
                out.failure += std::format(" [pch: {}]", tu.cmd->pch.note);
            }
            // -v 逐 TU 成功行带上 PCH 判定原因（文本回退/被拒/构建失
            // 败）；失败行的原因已在失败文本里。
            const std::string pch_suffix =
                out.failure.empty()
                        && tu.cmd->pch.status != cg::clang::PchUse::Status::none
                        && !tu.cmd->pch.note.empty()
                        && tu.cmd->pch.status
                               != cg::clang::PchUse::Status::shadow
                    ? std::format(" [pch: {}]", tu.cmd->pch.note)
                    : std::string{};
            // -v 逐 TU 行注记被改写的 TU（改写细节 + 重解析结局）
            const std::string fixit_suffix = out.dialect_fixit_note.empty()
                                                 ? std::string{}
                                                 : std::format(
                                                       " [dialect fixit: {}]",
                                                       out.dialect_fixit_note);
            const std::string scrub_suffix = out.encoding_scrub_note.empty()
                                                 ? std::string{}
                                                 : std::format(
                                                       " [encoding scrub: {}]",
                                                       out.encoding_scrub_note);
            // -v 成功行注记"报错但 AST 完好"的良性索引 TU（失败行不携
            // 带——失败 TU 不写良性注记）。
            const std::string benign_suffix = out.benign_error_note.empty()
                                                  ? std::string{}
                                                  : std::format(
                                                        " [benign errors: {}]",
                                                        out.benign_error_note);
            progress_wid = wid;
            if (opt_.progress)
            {
                progress_body = !out.failure.empty()
                                    ? std::format(
                                          "{} (failed: {}){}{}{}",
                                          tu.cmd->file,
                                          out.failure,
                                          pch_suffix,
                                          fixit_suffix,
                                          scrub_suffix)
                                    : std::format(
                                          "{} ({} symbols, {} edges; parse "
                                          "{:.0f}us visit {:.0f}us){}{}{}{}",
                                          tu.cmd->file,
                                          out.ex.symbols.size(),
                                          out.ex.edges.size(),
                                          out.parse_us,
                                          out.visit_us,
                                          pch_suffix,
                                          fixit_suffix,
                                          scrub_suffix,
                                          benign_suffix);
            }
        }

        /**
         * @brief 池结果的观测计数装载与逐 TU 注记聚合。
         *
         * @internal 诊断驱动改写、编码消毒、良性错误的运行口径聚合（与
         *           文本回退同款）：计数两种结局，注记每个被改写/消毒/
         *           良性索引的 TU（池分多波调用时计数累加、注记按波追
         *           加）。文本回退总数恒等式（运行口径）：总数 = 回退解
         *           析成功 + 回退仍失败——两个口径并到同一行会打架，运
         *           行真相以本恒等式为准，不由调用方覆盖为规划器的计划
         *           数。
         */
        void aggregate_run_notes_(
            const std::vector<StaleTu>&  jobs,
            const std::vector<TuResult>& results,
            std::size_t                  first,
            const PoolCounters&          counters,
            IndexSummary&                sum)
        {
            sum.pch_fallback_ok = counters.pch_fallback_ok.load();
            sum.pch_fallback_failed = counters.pch_fallback_failed.load();
            sum.dialect_fixit_tus += counters.dialect_fixit_ok.load();
            sum.dialect_fixit_failed_tus +=
                counters.dialect_fixit_failed.load();
            for (std::size_t i = first; i < results.size(); ++i)
            {
                if (!results[i].dialect_fixit_note.empty()
                    && jobs[i].cmd != nullptr)
                {
                    sum.dialect_fixit_notes.push_back(
                        std::format(
                            "{}: {}",
                            jobs[i].cmd->file,
                            results[i].dialect_fixit_note));
                }
            }
            sum.encoding_scrub_tus += counters.encoding_scrub_ok.load();
            sum.encoding_scrub_failed_tus +=
                counters.encoding_scrub_failed.load();
            for (std::size_t i = first; i < results.size(); ++i)
            {
                if (!results[i].encoding_scrub_note.empty()
                    && jobs[i].cmd != nullptr)
                {
                    sum.encoding_scrub_notes.push_back(
                        std::format(
                            "{}: {}",
                            jobs[i].cmd->file,
                            results[i].encoding_scrub_note));
                }
            }
            sum.benign_errored_tus += counters.benign_errored_ok.load();
            for (std::size_t i = first; i < results.size(); ++i)
            {
                if (!results[i].benign_error_note.empty()
                    && jobs[i].cmd != nullptr)
                {
                    sum.benign_error_notes.push_back(
                        std::format(
                            "{}: {}",
                            jobs[i].cmd->file,
                            results[i].benign_error_note));
                }
            }
            sum.pch_fallbacks = sum.pch_fallback_ok + sum.pch_fallback_failed;
        }

        /**
         * @brief 失败类点名的清单缓存产物失效。
         *
         * @internal 失败类点名缓存产物时，批次结束后原子移除对应清单
         *           条目并删除产物；下一次运行看到缺失/尺寸不符即重
         *           建，打破"坏缓存永不收敛"。同轮内 PCH 已有影子 →
         *           文本回退重试；BMI 的产物重建属于下一轮规划。删除
         *           边界红线：只失效本引擎自建缓存（bmi-self- 前缀）；
         *           构建树的记录 BMI 不是 ccg 的产物，删了会破坏用户
         *           构建。
         */
        void invalidate_bad_caches_(
            const std::vector<StaleTu>&  jobs,
            const std::vector<TuResult>& results,
            std::size_t                  first)
        {
            std::vector<std::string> bad_bmi;
            std::vector<std::string> bad_pch;
            for (std::size_t i = first; i < results.size(); ++i)
            {
                const std::string& failure = results[i].failure;
                if (failure.empty())
                {
                    continue;
                }
                const std::string_view cls = detail::failure_class_of(failure);
                if (cls == "pch-unusable" || cls == "pch-fallback-failed")
                {
                    if (!jobs[i].cmd->pch.shadow_path.empty())
                    {
                        bad_pch.push_back(jobs[i].cmd->pch.shadow_path);
                    }
                    continue;
                }
                if (cls != "bmi-config-mismatch" && cls != "module-bmi-missing")
                {
                    continue;
                }
                for (const cg::clang::ModuleFeed& feed :
                     jobs[i].cmd->module_feeds)
                {
                    if (feed.pcm.find("bmi-self-") != std::string::npos)
                    {
                        bad_bmi.push_back(feed.pcm);
                    }
                }
            }
            std::ranges::sort(bad_bmi);
            {
                auto [keep, last] = std::ranges::unique(bad_bmi);
                bad_bmi.erase(keep, last);
            }
            std::ranges::sort(bad_pch);
            {
                auto [keep, last] = std::ranges::unique(bad_pch);
                bad_pch.erase(keep, last);
            }
            if (!bad_bmi.empty())
            {
                static_cast<void>(
                    cg::clang::invalidate_cached_bmi_artifacts(bad_bmi));
            }
            if (!bad_pch.empty())
            {
                static_cast<void>(
                    cg::clang::invalidate_cached_pch_artifacts(bad_pch));
            }
        }

        /**
         * @brief 头级缓存记录面：本批全部成功 TU 的非主分区落账。
         *
         * @internal fb 分解与缓存互斥已在上游挡掉；记录只在波间（无在
         *           飞走查）进行。
         */
        void record_headcache_(
            const std::vector<StaleTu>&  jobs,
            const std::vector<TuResult>& results,
            std::size_t                  first)
        {
            if (!hc_.headcache_)
            {
                return;
            }
            for (std::size_t i = first; i < jobs.size(); ++i)
            {
                if (results[i].failure.empty())
                {
                    const auto hit =
                        hc_.hc_main_hash_of_.find(jobs[i].cmd->file);
                    if (hit != hc_.hc_main_hash_of_.end())
                    {
                        hc_.headcache_->record(
                            jobs[i].digest,
                            jobs[i].cmd->file,
                            hit->second,
                            results[i].ex);
                    }
                }
            }
        }

        /**
         * @brief 解析期租约心跳的启用判定与构造。
         *
         * @internal caller-held（index 接管后的主批与清队追轮、update 的
         *           引擎批）时，解析段整个只读窗口的租约由伴随线程周期
         *           续租；提交段拿写锁前由 commit_batch 停掉它（事务内
         *           心跳接管续租职责）。非 caller-held（老排队形态：解
         *           析期声明尚不属于本进程）、干跑、内存库不启用。
         *           CCG_TEST_PARSE_KEEPALIVE=0 供测试钉住"禁用即复现病根"
         *           的对照臂。
         */
        auto start_parse_lease_() -> std::optional<detail::ParseLeaseKeepalive>
        {
            if (!opt_.caller_holder.empty() && !opt_.dry_run
                && opt_.db_path != ":memory:"
                && cg::util::cstd::get_env("CCG_TEST_PARSE_KEEPALIVE")
                       != std::optional<std::string>{"0"})
            {
                const std::int64_t keepalive_lease_ms =
                    opt_.caller_lease_ms > 0 ? opt_.caller_lease_ms
                                             : cg::db::default_update_lease_ms;
                const std::int64_t keepalive_period_ms =
                    std::clamp<std::int64_t>(
                        keepalive_lease_ms / 4,
                        1'000,
                        60'000);
                // ParseLeaseKeepalive 删除拷贝与移动（jthread 成员），
                // 返回语句原地构造进调用方的 optional 对象。
                return std::optional<detail::ParseLeaseKeepalive>{
                    std::in_place,
                    opt_.db_path,
                    opt_.caller_holder,
                    keepalive_lease_ms,
                    keepalive_period_ms};
            }
            return std::nullopt;
        }

        /**
         * @brief 解析段起点的测试注入：把解析段拉长到指定毫秒。
         *
         * @internal 生产零开销：无变量即什么都不做。配短租约
         *           （CCG_TEST_TAKEOVER_LEASE_MS）复现"解析段远超租约
         *           时长"的现场；睡眠前落 marker（内容=持有者记号），
         *           供外部轮询"解析段已开始、租约已在手"。
         */
        void hold_parse_for_test_()
        {
            if (const long long hold_ms = cg::util::parse_bounded(
                    cg::util::cstd::get_env("CCG_TEST_PARSE_HOLD_MS"),
                    0);
                hold_ms > 0)
            {
                if (const auto marker =
                        cg::util::cstd::get_env("CCG_TEST_PARSE_CLAIM_MARKER"))
                {
                    std::ofstream out{
                        *marker,
                        std::ios::binary | std::ios::trunc};
                    if (out)
                    {
                        out << opt_.caller_holder << "\n";
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{hold_ms});
            }
        }

        /**
         * @brief 把一次 parse 的错误诊断分类为失败文本。
         *
         * @internal 分类链（每层早退）：模块诊断具名类 → 方言诊断具名类
         *           → "file not found" 补包含目录计数 → 原样首条诊断。
         */
        [[nodiscard]]
        static auto classify_diag_failure_(
            const cg::clang::ParsedTu&       parsed,
            const cg::clang::CompileCommand& cmd,
            const std::vector<std::string>&  argv) -> std::string
        {
            std::string       failure = parsed.errors.front().spelling;
            const std::string classified = detail::classify_module_diag_failure(
                parsed.errors.front().spelling,
                parsed.errors.size(),
                cmd);
            if (!classified.empty())
            {
                return classified;
            }
            const std::string dialect = detail::classify_dialect_diag_failure(
                parsed.errors.front().spelling,
                cmd);
            if (!dialect.empty())
            {
                return dialect;
            }
            if (failure.find("file not found") != std::string::npos)
            {
                failure += std::format(
                    " ({} include dirs fed)",
                    detail::include_dir_count(argv));
            }
            return failure;
        }

        /**
         * @brief 解析一个 TU 的一次尝试（池任务体的单体）。
         *
         * @internal 重试阶梯的档位由调用方选 argv 后整体重入本函数；此处
         *           只做一次忠实重放：preordained/喂给校验 → parse →
         *           诊断分类 → 守卫化 extract/analysis。任何失败只写进
         *           result.failure，绝不抛出（异常就地收编为失败文本）。
         *           carry 按值传入承载上一轮的观测字段残留（failure 与
         *           ex 之外的字段未重写时沿用其值）。
         */
        auto parse_attempt_(
            const cg::clang::Index&                 index,
            const StaleTu&                          tu,
            const std::vector<std::string>&         argv,
            const std::string&                      engine_token,
            const cg::util::StringMap<std::string>& producer_std_of,
            cg::util::PathCaseCache&                case_cache,
            std::mutex&                             stderr_mx,
            PoolCounters&                           counters,
            TuResult                                carry) -> AttemptOut
        {
            TuResult    out = std::move(carry);
            bool        did_parse = false;
            std::size_t attempt_errors = 0;
            // 调试开关进程内求值一次（每个 TU 的每次尝试都经过这里）；
            // 改环境变量需重启进程才生效。
            static const bool debug_argv =
                cg::util::cstd::get_env("CCG_DEBUG_ARGV").has_value();
            static const bool debug_diags =
                cg::util::cstd::get_env("CCG_DEBUG_DIAGS").has_value();
            try
            {
                out.failure =
                    !tu.cmd->preordained_failure.empty()
                        ? tu.cmd->preordained_failure
                        : detail::validate_bmi_feeds(*tu.cmd, engine_token);
                if (debug_argv)
                {
                    const std::scoped_lock lock{stderr_mx};
                    std::print(std::cerr, "ARGV {}:", tu.cmd->file);
                    for (const std::string& a : tu.cmd->argv)
                    {
                        std::print(std::cerr, " [{}]", a);
                    }
                    std::println(std::cerr);
                }
                if (out.failure.empty())
                {
                    const auto t_parse0 = std::chrono::steady_clock::now();
                    did_parse = true;
                    const cg::clang::ParsedTu parsed = cg::clang::parse(
                        index,
                        tu.cmd->file,
                        argv,
                        cg::clang::is_module_tu(*tu.cmd)
                            && !tu.cmd->overlay.demodule,
                        &tu.cmd->overlay,
                        tu.cmd->pch.status
                            == cg::clang::PchUse::Status::replay_degraded);
                    const auto t_visit0 = std::chrono::steady_clock::now();
                    out.parse_us = detail::phase_us(t_parse0, t_visit0);
                    // 诊断驱动的内存源码改写（cl 方言宽松特化，
                    // 编译器 FixIt 给点、不落盘、一次重解析）：
                    // 注记被改写的 TU，两种结局原子分账。
                    if (parsed.dialect_fixit_applied)
                    {
                        if (parsed.errors.empty())
                        {
                            ++counters.dialect_fixit_ok;
                        }
                        else
                        {
                            ++counters.dialect_fixit_failed;
                        }
                        out.dialect_fixit_note = std::format(
                            "{} fixit edit(s) in {} file(s), "
                            "reparse {}",
                            parsed.dialect_fixit_edits,
                            parsed.dialect_fixit_files.size(),
                            parsed.errors.empty() ? "ok" : "still failed");
                    }
                    // 编码消毒（ANSI 码页坏字节转义、不落盘、
                    // 一次重解析）：同款注记与两种结局分账。
                    if (parsed.encoding_scrub_applied)
                    {
                        if (parsed.errors.empty())
                        {
                            ++counters.encoding_scrub_ok;
                        }
                        else
                        {
                            ++counters.encoding_scrub_failed;
                        }
                        out.encoding_scrub_note = std::format(
                            "{} encoding unit(s) in {} file(s), "
                            "reparse {}",
                            parsed.encoding_scrub_edits,
                            parsed.encoding_scrub_files.size(),
                            parsed.errors.empty() ? "ok" : "still failed");
                    }
                    if (!parsed.tu.valid())
                    {
                        out.failure = std::format(
                            "engine-no-tu: the parse engine "
                            "reported a completed parse of '{}' "
                            "but produced no translation unit "
                            "(defensive contract: a NULL TU is "
                            "never dereferenced); re-index with "
                            "another engine version if this "
                            "persists",
                            tu.cmd->file);
                    }
                    else if (
                        !parsed.errors.empty()
                        && !detail::all_errors_benign(parsed.errors))
                    {
                        attempt_errors = parsed.errors.size();
                        out.failure =
                            classify_diag_failure_(parsed, *tu.cmd, argv);
                        // 模块 TU
                        // 的失败依赖快照补给：诊断定位的文件（含头文件）
                        // 冻结进失败记录的 deps_json——修复它们即可把该 TU 拉回
                        // 重试，无需 --force。主文件自身已有
                        // stat/内容哈希盯守， 跳过不记。
                        if (cg::clang::is_module_tu(*tu.cmd))
                        {
                            cg::util::StringSet blamed;
                            for (const cg::clang::Diagnostic& d : parsed.errors)
                            {
                                if (d.location.file.empty())
                                {
                                    continue;
                                }
                                const std::string blamed_file =
                                    cg::util::norm_path(d.location.file);
                                if (blamed_file != tu.cmd->file
                                    && blamed.insert(blamed_file).second)
                                {
                                    out.failure_files.push_back(
                                        std::move(blamed_file));
                                }
                            }
                        }
                        if (debug_diags)
                        {
                            const std::scoped_lock lock{stderr_mx};
                            for (const cg::clang::Diagnostic& d : parsed.errors)
                            {
                                std::println(
                                    std::cerr,
                                    "  DIAG {}",
                                    d.spelling);
                            }
                        }
                    }
                    else
                    {
                        // 进入此分支的 Error 级诊断（若有）已全部命中良性
                        // 白名单（TU 有效 + AST 完好）：TU 按成功索引。注记
                        // 与计数在走查成功后写下——走查崩溃判
                        // engine-visit-crash 失败，良性计数绝不含失败 TU。
                        const bool benign_errored = !parsed.errors.empty();
                        // 头缓存查询桥：模块 TU 与 PCH 条目不参与（pcm/PCH
                        // 字节不在任何内容哈希内——宁可 miss）。变体键 =
                        // 本 TU 的 parse_digest（argv 已剥主文件 token，
                        // 同旗标 TU 共享）。
                        std::optional<headcache::HeadCache::Bridge> hc_bridge;
                        if (hc_.headcache_ && !cg::clang::is_module_tu(*tu.cmd)
                            && tu.cmd->pch.identity.empty())
                        {
                            const auto hit =
                                hc_.hc_main_hash_of_.find(tu.cmd->file);
                            if (hit != hc_.hc_main_hash_of_.end())
                            {
                                hc_bridge.emplace(hc_.headcache_->bridge_for(
                                    tu.digest,
                                    tu.cmd->file,
                                    hit->second));
                            }
                        }
                        const bool visited = cg::util::guard::run_guarded(
                            [&]
                            {
                                out.ex = cg::extract::extract(
                                    parsed,
                                    extract_opt_,
                                    case_cache,
                                    hc_bridge.has_value() ? &*hc_bridge
                                                          : nullptr);
                            });
                        if (visited)
                        {
                            out.visit_us = detail::phase_us(
                                t_visit0,
                                std::chrono::steady_clock::now());
                            if (benign_errored)
                            {
                                ++counters.benign_errored_ok;
                                out.benign_error_note = std::format(
                                    "ignored {} benign error(s) [{}]: {}",
                                    parsed.errors.size(),
                                    detail::benign_error_family_summary(
                                        parsed.errors),
                                    parsed.errors.front().spelling);
                            }
                            // 第二次定向走查：analysis 只依赖
                            // cg.clang/cg.util；崩溃只丢本 TU 的
                            // 分析数据，绝不影响已成功的 TuExtract。
                            const auto t_collect0 =
                                std::chrono::steady_clock::now();
                            const bool analyzed = cg::util::guard::run_guarded(
                                [&]
                                {
                                    out.analysis = cg::analysis::collect(
                                        parsed,
                                        collect_opt_,
                                        case_cache);
                                });
                            out.analysis_us = detail::phase_us(
                                t_collect0,
                                std::chrono::steady_clock::now());
                            if (!analyzed)
                            {
                                out.analysis = {};
                                out.analysis_failed = true;
                            }
                        }
                        else
                        {
                            out.ex = {};
                            out.failure = std::format(
                                "engine-visit-crash: the parse "
                                "engine faulted while walking the "
                                "AST of '{}' (a crash inside "
                                "libclang's cursor traversal - not "
                                "ccg state); the TU is skipped and "
                                "the index run continues - "
                                "re-index with another engine "
                                "version if this persists",
                                tu.cmd->file);
                        }
                    }
                }
            }
            catch (const cg::clang::ParseError& pe)
            {
                if (pe.code() == cg::clang::ParseErrc::Crashed)
                {
                    out.failure = "stale-cascade-crash: libclang recovered "
                                  "from a process crash mid-parse "
                                  "(CXError_Crashed) - a stale downstream BMI "
                                  "referencing removed declarations is the "
                                  "known cause (measured); "
                                  "rebuild the module BMIs";
                }
                else if (pe.code() == cg::clang::ParseErrc::AstReadError)
                {
                    const std::string classified =
                        detail::classify_ast_read_error(
                            *tu.cmd,
                            engine_token,
                            producer_std_of);
                    out.failure = classified.empty() ? std::string{pe.what()}
                                                     : classified;
                }
                else
                {
                    out.failure = pe.what();
                }
                if (tu.cmd->module_feeds.empty()
                    && detail::classifies_as_feed_absent(*tu.cmd))
                {
                    out.failure = std::format(
                        "module-feeds-absent: '{}' authors an "
                        "import but its recorded command carries "
                        "no -fmodule-file feeds (unbuilt "
                        "configuration, or a stripped/missing "
                        ".modmap) - build that configuration or "
                        "index the built one",
                        tu.cmd->file);
                }
            }
            catch (const std::exception& e)
            {
                out.failure = e.what();
            }
            AttemptOut res;
            res.did_parse = did_parse;
            res.result = std::move(out);
            res.error_count = attempt_errors;
            return res;
        }
    };
} // namespace cg::graph
