/**
 * @module cg.graph.build.dispatchcommit
 *
 * @brief 派发提交序列：增量输入装载、边界摘要、固定点与派发解析、
 *        清除与写回、槽终态落库、快照序列化与落盘。
 *
 * @internal cg.graph.build 再导出本单元，细节命名空间的
 *           名字对导入方照旧可见。
 */
export module cg.graph.build.dispatchcommit;

import std;
import cg.util;
import cg.util.platform;
import cg.db.schema;
import cg.db.store;
import cg.db.query.members;
import cg.db.query.stats;
import cg.analysis.model;
import cg.analysis.points_to;
import cg.analysis.snapshot;
import cg.analysis.propagate;
import cg.analysis.dispatch;
import cg.analysis.external;
import cg.graph.incrcapture;
import cg.graph.build.model;
import cg.graph.build.files;
import cg.graph.build.digest;
import cg.graph.build.keepalive;
import cg.graph.build.indirect;

export namespace cg::graph
{
    namespace detail
    {
        /**
         * @brief analysis_slots 终态的跨提交驻留（同进程连续提交段间的 warm
         *        装载免全表读）。
         *
         * @internal 持有权随 update_claim 租约：claim 快照活着且持有者与库身份
         *           都连续时命中（同一 update 持有者的连续编辑批），快照持有
         *           者变化（失效/被夺/新持有者）即弃。analysis_slots 的写入方
         *           唯一是本提交段（整表清空/逐行 upsert/逐键删除三口），驻留
         *           在每次写回后按本批终态同步，下一批的 warm 装载与全表读恒
         *           等。并发写库被 claim 协议互斥（提交事务持写锁，偷 claim 的
         *           BEGIN IMMEDIATE 被 busy 挡死）；协议外的直写属越权场景，
         *           与既有 warm 持久化信任同级。进程级单例：分析提交段单线程，
         *           驻留随进程结束消亡。
         */
        struct AnalysisSlotsResidency
        {
            bool               inited = false;
            std::string        db_path;
            std::string        holder;
            cg::db::SlotRowMap rows;
        };

        /**
         * @brief dispatch_commit 的提交后输出（调用方在事务提交成功后消费）。
         *
         * @internal 快照字节在事务内序列化并算出整体哈希，哈希与字节数随
         *           写回同一事务进库；落盘必须等 tx.commit() 成功——先库后
         *           快照，崩溃窗口全安全（库提交快照未写则下一批哈希对不
         *           上自弃）。空字节 = 本批无快照可写（内存库/装配失败，
         *           库里的哈希键已清除）。
         */
        struct DispatchCommitOut
        {
            std::string           snapshot_bytes;
            std::filesystem::path snapshot_path;
        };

        /**
         * @brief meta 键的按行读取（空行跳过；键缺席产出空表）。
         *
         * dispatch 的四张 meta 行表（prev_slots/prev_callees/doomed_keys/
         * doomed_names）与延迟批落盘的 dispatch_stale_files 全走这里——同一
         * 拆行循环昔日四处内联，改一处忘三处的镜像缺口。
         */
        [[nodiscard]]
        inline auto read_meta_lines(cg::db::GraphStore& store, const char* key)
            -> std::vector<std::string>
        {
            std::vector<std::string> out;
            const auto               raw = store.meta(key);
            if (!raw.has_value())
            {
                return out;
            }
            for (const std::string_view line : cg::util::split(*raw, '\n'))
            {
                if (!line.empty())
                {
                    out.emplace_back(line);
                }
            }
            return out;
        }

        /**
         * @brief 抹除集上的 purge 是否会删真包含行。
         *
         * @internal 文件在快照 old_includes 里有非空目标集才会因 purge
         *           产生行删除；常驻失败 TU 的包含行在失败当时已清空，
         *           purge 是幂等空操作。
         */
        [[nodiscard]]
        inline auto purge_deletes_includes(
            const std::unordered_map<cg::db::FileId, std::vector<std::string>>&
                                                      old_includes,
            const std::unordered_set<cg::db::FileId>& fids) -> bool
        {
            for (const cg::db::FileId fid : fids)
            {
                if (const auto it = old_includes.find(fid);
                    it != old_includes.end() && !it->second.empty())
                {
                    return true; // purge 将删真包含行
                }
            }
            return false; // 全部幂等空操作：无行删除
        }

        /**
         * @brief 延迟批的文件级脏标记：撤该文件站点上的 vd 边，并把
         *        路径并入脏集 meta 素材。
         *
         * @internal 路径缺席（文件行已抹）时只撤边——脏路径集跨批累积
         *           （dispatch_stale_files meta 与既有内容取并）。
         */
        inline void mark_dispatch_dirty(
            cg::db::GraphStore&                                    store,
            cg::db::FileId                                         f,
            const std::unordered_map<cg::db::FileId, std::string>& path_of,
            cg::util::StringSet&                                   dirty_paths)
        {
            store.erase_vd_edges_of_file(f);
            if (const auto it = path_of.find(f); it != path_of.end())
            {
                dirty_paths.insert(it->second);
            }
        }

        /**
         * @brief 增量捕获行集写回内核：新行与既有 meta 内容取并后排序
         *        落盘。
         *
         * @internal std::set 排序使多批延迟编辑的累积结果与写入顺序无
         *           关；既有内容按换行切分（空行跳过），收敛批消费后
         *           清空。
         */
        inline void merge_meta_lines(
            cg::db::GraphStore&   store,
            const char*           key,
            std::set<std::string> merged)
        {
            if (const auto prev = store.meta(key); prev.has_value())
            {
                std::size_t start = 0;
                while (start <= prev->size())
                {
                    const std::size_t      end = prev->find('\n', start);
                    const std::string_view line(
                        prev->data() + start,
                        (end == std::string::npos ? prev->size() : end)
                            - start);
                    if (!line.empty())
                    {
                        merged.insert(std::string{line});
                    }
                    if (end == std::string::npos)
                    {
                        break;
                    }
                    start = end + 1;
                }
            }
            std::string packed;
            for (const std::string& line : merged)
            {
                if (!packed.empty())
                {
                    packed.push_back('\n');
                }
                packed += line;
            }
            store.set_meta(key, packed);
        }

        /**
         * @brief 槽的增量捕获落盘：每行是"属主编号、0x1f、变量名编号"两
         *        个十进制数（槽的稳定编号；批与批之间传递的临时清单，
         *        不是事实来源，所以不为了它反查文本）。
         */
        inline void persist_meta_lines(
            cg::db::GraphStore&             store,
            const char*                     key,
            std::span<const cg::db::SlotId> extra)
        {
            std::set<std::string> merged;
            for (const cg::db::SlotId& slot : extra)
            {
                merged.insert(detail::slot_id_line(slot));
            }
            merge_meta_lines(store, key, std::move(merged));
        }

        /** @brief 纯行序列的增量捕获落盘（同槽编号重载的直通行集）。 */
        inline void persist_meta_lines(
            cg::db::GraphStore&          store,
            const char*                  key,
            std::span<const std::string> extra)
        {
            std::set<std::string> merged(extra.begin(), extra.end());
            merge_meta_lines(store, key, std::move(merged));
        }

        /**
         * @brief dispatch 提交段的增量输入（ctx 批内捕获 ∪ 延迟批
         *        meta 捕获）与边集变化检测。
         */
        struct DispatchInputs
        {
            /** @brief 本批脏文件（重写/新增/失败/缺失）。 */
            std::unordered_set<cg::db::FileId> dirty_fids;
            /** @brief 脏文件被删站点行的旧槽（槽的稳定编号）。 */
            std::vector<cg::db::SlotId> prev_slots;
            /** @brief 脏文件被删站点行的旧被调用者键。 */
            std::vector<std::string> prev_callees;
            /** @brief 脏文件已删除符号的 unique_key。 */
            std::vector<std::string> doomed_keys;
            /** @brief 脏文件已删除符号的非限定名。 */
            std::vector<std::string> doomed_names;
            /** @brief 当前 extends/overrides/specializes 边集摘要。 */
            std::string hier_digest;
            /** @brief 边集摘要与上次提交比对有变（家族结构变化）。 */
            bool hierarchy_changed = false;
        };

        /**
         * @brief 增量输入装配：meta 捕获（延迟批累积）与边变化检测。
         *
         * @internal 边变化检测是升级制的前提：extends/overrides/
         *           specializes 边集摘要与上次提交比对——变了则家族结
         *           构变化，dispatch 全站点升级。dispatch_prev_slots
         *           行是槽的稳定编号（两个十进制数，见 parse_slot_id_line）。
         *           延迟批落盘的 dispatch_stale_files 按只读路径表映为文
         *           件编号并入 dirty_fids（已抹除的文件路径查不到即跳过，
         *           绝不新建文件行）。
         */
        [[nodiscard]]
        inline auto load_dispatch_inputs(
            cg::db::GraphStore&      store,
            const DispatchCommitCtx& ctx) -> DispatchInputs
        {
            DispatchInputs in;
            if (ctx.dirty_files != nullptr)
            {
                in.dirty_fids.insert(
                    ctx.dirty_files->begin(),
                    ctx.dirty_files->end());
            }
            const std::vector<std::string> stale_paths =
                read_meta_lines(store, "dispatch_stale_files");
            if (!stale_paths.empty())
            {
                if (ctx.row_by_path != nullptr && ctx.fold_row != nullptr)
                {
                    const PathLookup lookup{
                        .exact = ctx.row_by_path,
                        .folded = ctx.fold_row};
                    for (const std::string& path : stale_paths)
                    {
                        if (const cg::db::FileId fid = lookup(path); fid != 0)
                        {
                            in.dirty_fids.insert(fid);
                        }
                    }
                }
                else if (ctx.converge_file_ids != nullptr)
                {
                    for (const std::string& path : stale_paths)
                    {
                        if (const auto it = ctx.converge_file_ids->find(path);
                            it != ctx.converge_file_ids->end())
                        {
                            in.dirty_fids.insert(it->second);
                        }
                    }
                }
            }
            if (ctx.prev_slots != nullptr)
            {
                in.prev_slots = *ctx.prev_slots;
            }
            if (ctx.prev_callees != nullptr)
            {
                in.prev_callees = *ctx.prev_callees;
            }
            if (ctx.doomed_keys != nullptr)
            {
                in.doomed_keys = *ctx.doomed_keys;
            }
            if (ctx.doomed_names != nullptr)
            {
                in.doomed_names = *ctx.doomed_names;
            }
            for (const std::string& line :
                 read_meta_lines(store, "dispatch_prev_slots"))
            {
                if (const auto id = detail::parse_slot_id_line(line);
                    id.has_value())
                {
                    in.prev_slots.push_back(*id);
                }
            }
            for (const std::string& key :
                 read_meta_lines(store, "dispatch_prev_callees"))
            {
                in.prev_callees.push_back(key);
            }
            for (const std::string& key :
                 read_meta_lines(store, "dispatch_doomed_keys"))
            {
                in.doomed_keys.push_back(key);
            }
            for (const std::string& name :
                 read_meta_lines(store, "dispatch_doomed_names"))
            {
                in.doomed_names.push_back(name);
            }
            in.hier_digest = hierarchy_digest(store);
            if (const auto prev = store.meta("analysis_hierarchy_digest");
                prev.has_value() && *prev != in.hier_digest)
            {
                in.hierarchy_changed = true;
            }
            return in;
        }

        /** @brief 外部边界 RTA 的行集摘要结果。 */
        struct BoundaryDigest
        {
            /** @brief 当前 `#external` 行集摘要。 */
            std::string digest;
            /** @brief 行集摘要与上次提交比对有变。 */
            bool changed = false;
        };

        /**
         * @brief 外部边界 RTA（root set 线）扫描与耗时落盘。
         *
         * @internal 扫 SWIG .i/注册表/dlopen 边界并落 `#external` 行，
         *           必须在 propagate 读入 type_hints 之前——propagate
         *           按契约跳过 source=External 行，dispatch 从表内消
         *           费 R(I)（候选排序+标注，严禁站点级直用）。
         */
        [[nodiscard]]
        inline auto run_boundary_rta(
            cg::db::GraphStore& store,
            IndexSummary&       sum) -> BoundaryDigest
        {
            const auto t_rta0 = std::chrono::steady_clock::now();
            sum.external_rta_hints = cg::analysis::run_external_rta(store);
            const auto t_rta1 = std::chrono::steady_clock::now();
            store.set_meta(
                "analysis_rta_us",
                std::to_string(
                    static_cast<std::int64_t>(phase_us(t_rta0, t_rta1))));
            BoundaryDigest out;
            out.digest = external_digest(store);
            if (const auto prev = store.meta("analysis_external_digest");
                prev.has_value() && *prev != out.digest)
            {
                out.changed = true;
            }
            return out;
        }

        /**
         * @brief 传播段分段归因落盘（微秒）与装载细分。
         *
         * @internal 装载/预解析/增量闭包/四阶段/终态物化，外加装载段
         *           六分细分（符号投影/hints 槽构建/sites 行流/槽索引
         *           构建/warm 装载/类型 intern）与四阶段合计——各细分
         *           键与性能件收益落点一一对应（sites 行流对装载列裁
         *           剪、槽构建与索引段对槽键整数化、intern 段对类型集
         *           arena 化）。
         */
        inline void record_propagate_attribution(
            cg::db::GraphStore&                   store,
            const cg::analysis::PropagationState& state)
        {
            for (const auto& [key, us] :
                 std::initializer_list<std::pair<const char*, std::int64_t>>{
                     {"analysis_prop_load_us", state.load_us},
                     {"analysis_prop_resolve_us", state.resolve_us},
                     {"analysis_prop_closure_us", state.closure_us},
                     {"analysis_prop_arg_param_us", state.arg_param_us},
                     {"analysis_prop_param_fanout_us", state.param_fanout_us},
                     {"analysis_prop_writeback_us", state.writeback_us},
                     {"analysis_prop_return_flow_us", state.return_flow_us},
                     {"analysis_prop_finalize_us", state.finalize_us},
                     {"analysis_prop_load_symbols_us", state.load_symbols_us},
                     {"analysis_prop_load_hints_us", state.load_hints_us},
                     {"analysis_prop_load_sites_us", state.load_sites_us},
                     {"analysis_prop_slot_index_us", state.slot_index_us},
                     {"analysis_prop_warm_us", state.warm_us},
                     {"analysis_prop_intern_us", state.intern_us},
                     {"analysis_prop_family_wb_edges",
                      static_cast<std::int64_t>(state.family_wb_edges)},
                     {"analysis_prop_family_pf_edges",
                      static_cast<std::int64_t>(state.family_pf_edges)},
                     // 族边双数字披露：*_edges 是预解析段的通道对数（静
                     // 态面裁剪后零投递的对也计入），*_fed_slots 是实际
                     // 收到族投递的槽数——两者相差一个量级时以槽数为实
                     // 际投递规模口径。
                     {"analysis_prop_family_wb_slots",
                      static_cast<std::int64_t>(state.family_wb_fed_slots)},
                     {"analysis_prop_family_pf_slots",
                      static_cast<std::int64_t>(state.family_pf_fed_slots)},
                     {"analysis_prop_loops_us",
                      state.arg_param_us + state.param_fanout_us
                          + state.writeback_us + state.return_flow_us}})
            {
                store.set_meta(key, std::to_string(us));
            }
        }

        /**
         * @brief 派发边清除与传播段摘要落盘。
         *
         * @internal 派发边清除的删除半边：全量或升级（重解析了全部站
         *           点）= 整类清空（既有形态；upsert 冲突会 bump 计数，
         *           未删先插会让 occurrences 翻倍）；纯增量 = 脏文件整
         *           文件清（行号漂移的旧边无站点可指）+ 受影响干净站
         *           点按 (caller, file, line) 三元组清。清除在写回前
         *           ——分析段只读 extends/overrides，vd 边的读取方不
         *           在本段。
         */
        inline void settle_dispatch_erase(
            cg::db::GraphStore&                       store,
            IndexSummary&                             sum,
            const DispatchCommitCtx&                  ctx,
            const cg::analysis::PropagationState&     state,
            const cg::analysis::DispatchResult&       dispatch,
            const std::unordered_set<cg::db::FileId>& dirty_fids,
            const KeyIdMap&                           id_of_key,
            bool                                      escalation)
        {
            const auto t_erase0 = std::chrono::steady_clock::now();
            if (escalation)
            {
                store.erase_edges_of_type(cg::db::EdgeType::VirtualDispatch);
            }
            else
            {
                for (const cg::db::FileId fid : dirty_fids)
                {
                    store.erase_vd_edges_of_file(fid);
                }
                for (std::size_t j = 0; j < state.sites.size(); ++j)
                {
                    if (state.site_affected.empty() || !state.site_affected[j])
                    {
                        continue;
                    }
                    const auto caller = owner_of_key(
                        ctx,
                        &id_of_key,
                        state.sites[j].caller_key);
                    if (!caller.has_value())
                    {
                        continue; // 调用者符号已删：其边随 FK 级联消失
                    }
                    store.erase_vd_edges_of_site(
                        *caller,
                        file_of_path(ctx, state.sites[j].file),
                        state.sites[j].line);
                }
            }
            const auto t_erase1 = std::chrono::steady_clock::now();
            store.set_meta(
                "analysis_erase_us",
                std::to_string(
                    static_cast<std::int64_t>(phase_us(t_erase0, t_erase1))));
            sum.analysis_budget_exhausted =
                sum.analysis_budget_exhausted || state.budget_exhausted;
            sum.analysis_rounds += state.rounds;
            sum.analysis_work_items += state.work_items;
            sum.dispatch_fallback_sites = dispatch.fallback_sites;
            // 持久化最近一次运行的可观测值，供 `ccg stats` 读取。
            store.set_meta(
                "analysis_rounds",
                std::to_string(sum.analysis_rounds));
            store.set_meta(
                "analysis_work_items",
                std::to_string(sum.analysis_work_items));
            store.set_meta(
                "analysis_external_rta",
                std::to_string(sum.external_rta_hints));
            store.set_meta(
                "analysis_budget_exhausted",
                sum.analysis_budget_exhausted ? "1" : "0");
        }

        /**
         * @brief 站点行写回 diff 化与派发边 upsert。
         *
         * @internal 写回 diff 化：refresh_call_site 覆写 10 列，行现值
         *           （装载快照）与解析结果逐列相等时跳过 UPDATE——值
         *           基判定，与"无条件写同值"语义等价；增量批里绝大多
         *           数站点输入未变，直收跳过。dispatch_edges = 库内当
         *           前 vd 边总数（全量/增量同口径；update 的引擎批+收
         *           敛批合并语义（+=）在两形态下都成立）。
         */
        inline void write_back_dispatch_diff(
            cg::db::GraphStore&                   store,
            IndexSummary&                         sum,
            const DispatchCommitCtx&              ctx,
            const cg::analysis::PropagationState& state,
            const cg::analysis::DispatchResult&   dispatch,
            const KeyIdMap&                       id_of_key)
        {
            std::unordered_map<std::int64_t, const cg::db::CallSiteRow*>
                prior_of;
            prior_of.reserve(state.source_sites.size() * 2);
            for (const cg::db::CallSiteRow& prior : state.source_sites)
            {
                prior_of.emplace(prior.id, &prior);
            }
            for (const cg::analysis::ResolvedCallSite& site : dispatch.sites)
            {
                if (ctx.beat != nullptr)
                {
                    lease_beat(store, *ctx.beat);
                }
                cg::db::CallSiteRow row;
                row.id = site.site_id;
                row.callee_id = site.callee_id;
                row.method_id = site.method_id;
                row.method_key = site.method_key;
                row.static_type_id = site.static_type_id;
                row.receiver_types =
                    cg::analysis::json_string_array(site.receiver_types);
                row.callee_resolved = site.callee_resolved;
                row.resolved = site.resolved;
                row.confidence = static_cast<int>(site.confidence);
                row.candidates = cg::analysis::candidates_json(site.candidates);
                row.fallback_reason = site.fallback_reason;
                if (const auto it = prior_of.find(row.id); it != prior_of.end())
                {
                    const cg::db::CallSiteRow& p = *it->second;
                    if (p.callee_id == row.callee_id
                        && p.method_id == row.method_id
                        && p.method_key == row.method_key
                        && p.static_type_id == row.static_type_id
                        && p.receiver_types == row.receiver_types
                        && p.callee_resolved == row.callee_resolved
                        && p.resolved == row.resolved
                        && p.confidence == row.confidence
                        && p.candidates == row.candidates
                        && p.fallback_reason == row.fallback_reason)
                    {
                        continue;
                    }
                }
                store.refresh_call_site(row);
            }
            for (const cg::analysis::DispatchEdgeRec& edge : dispatch.edges)
            {
                if (ctx.beat != nullptr)
                {
                    lease_beat(store, *ctx.beat);
                }
                const auto src = owner_of_key(ctx, &id_of_key, edge.caller_key);
                const auto dst = owner_of_key(ctx, &id_of_key, edge.target_key);
                if (!src.has_value() || !dst.has_value())
                {
                    continue;
                }
                store.upsert_edge(
                    {.src = *src,
                     .dst = *dst,
                     .type = cg::db::EdgeType::VirtualDispatch,
                     .site_file = file_of_path(ctx, edge.site_file),
                     .site_line = edge.site_line,
                     .attrs = edge.attrs,
                     .confidence = edge.confidence,
                     .occurrences = 1});
            }
            sum.dispatch_edges = cg::db::count_edges_of_type(
                store,
                cg::db::EdgeType::VirtualDispatch);
        }

        /**
         * @brief 槽终态落库（增量路径）与跨提交驻留接管。
         *
         * @internal 降级 = 整表重写；增量 = 值基 diff（写变化行 + 删消
         *           失行）。行里全是编号：键是槽的稳定编号，类型集是类
         *           型编号数组（存储层编码成字节块）；比较在传播收尾做
         *           完（PropagatedHint::unchanged，基准是槽记录里的上一
         *           轮结果），这里只按标记免写。驻留与整表读两条路径的
         *           权威行集 = plan.warm_loaded（驻留命中时是驻留，否则
         *           是装载的 warm），消失槽按"行集里有、本批结果里没有"
         *           删；快照路径没有行集，消失槽按 plan.snap_vanished 删。
         *           全量/降级形态不读它们。驻留接管：claim 活着且库身份
         *           有效即由本批终态接管（写回是新终态的唯一权威）；否
         *           则弃驻留（下一批全表读）。快照形态不接管——驻留协议
         *           以 SQL 行形态为唯一语汇，跨批由快照路径自持。
         */
        inline void persist_slot_terminal(
            cg::db::GraphStore&                   store,
            AnalysisSlotsResidency&               residency,
            const cg::db::ClaimSnapshot&          claim_snap,
            bool                                  residency_hit,
            const DispatchCommitCtx&              ctx,
            const cg::analysis::PropagationState& state,
            const cg::analysis::IncrementalPlan&  plan)
        {
            const cg::db::SlotRowMap* warm_rows = plan.warm_loaded;
            const bool residency_sync = !ctx.db_path.empty() && claim_snap.live
                                        && !claim_snap.holder.empty()
                                        && !plan.warm_from_snap;
            if (residency_sync)
            {
                residency.db_path = ctx.db_path;
                residency.holder = claim_snap.holder;
                residency.inited = true;
                if (!state.incremental)
                {
                    residency.rows.clear();
                }
                else if (!residency_hit && warm_rows != nullptr)
                {
                    // 首建：以本批装载的权威行集为基线（写回循环在其上
                    // 按终态增量更新）。
                    residency.rows = *warm_rows;
                }
            }
            else
            {
                residency.inited = false;
                residency.rows.clear();
                residency.db_path.clear();
                residency.holder.clear();
            }
            if (!state.incremental)
            {
                store.erase_analysis_slots_all();
            }
            std::unordered_set<cg::db::SlotId, cg::db::SlotIdHash> live_slots;
            if (state.incremental)
            {
                live_slots.reserve(state.hints.size() * 2);
            }
            for (const cg::analysis::PropagatedHint& h : state.hints)
            {
                bool write = true;
                if (state.incremental)
                {
                    live_slots.insert(h.id);
                    if (h.from_warm)
                    {
                        // warm 原值直通（未进脏闭包）：各载荷列与既有行恒等
                        // （论证见 PropagatedHint::from_warm），跳过逐列
                        // 比对。驻留保持基线行（首建基线/上一批终态即该
                        // 原值）。
                        continue;
                    }
                    if (h.unchanged)
                    {
                        // 各载荷列与上一轮结果逐列相等（比较在传播收尾做，
                        // 基准是槽记录里的上一轮结果）：库行不动，驻留同样
                        // 保持基线行。
                        write = false;
                    }
                }
                if (write)
                {
                    const cg::db::AnalysisSlotWrite slot{
                        .id = h.id,
                        .type_ids = h.type_ids,
                        .confidence = static_cast<int>(h.confidence),
                        .source = static_cast<int>(h.source),
                        .reason = h.reason,
                        .truncated = h.truncated_here,
                        .ver = cg::analysis::analysis_slots_ver,
                        .alias_src = h.alias_src,
                        .ret_src = h.ret_src};
                    store.upsert_analysis_slot(slot);
                    if (residency_sync)
                    {
                        // 驻留行与整表读的行同形。
                        residency.rows[slot.id] =
                            cg::db::to_analysis_slot_row(slot);
                    }
                }
            }
            if (plan.warm_from_snap)
            {
                // 快照路径：上一轮结果在槽记录里，没有行集可扫；被剔除且
                // 没被重建的记录就是消失的槽。
                for (const cg::db::SlotId& id : plan.snap_vanished)
                {
                    store.erase_analysis_slot(id);
                }
            }
            else if (state.incremental && warm_rows != nullptr)
            {
                for (const auto& [key, row] : *warm_rows)
                {
                    (void)row;
                    if (live_slots.contains(key))
                    {
                        continue;
                    }
                    store.erase_analysis_slot(key);
                    if (residency_sync)
                    {
                        residency.rows.erase(key);
                    }
                }
            }
        }

        /**
         * @brief 快照序列化与整体哈希（事务内；落盘等调用方提交成功后）。
         *
         * @internal 指纹基线取本批提交后的全表指纹；哈希是带种子的 xxh3，
         *           种子取自当前程序的身份串，哈希与字节数随写回同一事务
         *           进库；序列化失败必须在同一事务里清除哈希键（只跳过不
         *           写等于把旧文件当成这一代的结果接受）。观测键：恢复
         *           hit/miss 原因、恢复墙钟、指纹脏文件数、剔除重建槽数、
         *           序列化体积。空字节 = 本批无快照可写（内存库/装配失
         *           败）。
         */
        [[nodiscard]]
        inline auto serialize_dispatch_snapshot(
            cg::db::GraphStore&                       store,
            const cg::analysis::IncrementalPlan&      plan,
            cg::analysis::snap::SnapshotData&         snap_data,
            const cg::analysis::snap::RestoreRequest& snap_request,
            bool snap_file_ok) -> DispatchCommitOut
        {
            DispatchCommitOut out;
            if (!snap_file_ok)
            {
                return out;
            }
            snap_data.fingerprints = cg::db::all_fingerprints(store);
            store.set_meta(
                "analysis_snap_state",
                plan.snap_hit ? "hit" : ("miss:" + plan.snap_miss_reason));
            store.set_meta(
                "analysis_snap_restore_us",
                std::to_string(plan.snap_restore_us));
            store.set_meta(
                "analysis_snap_dirty_files",
                std::to_string(
                    static_cast<std::int64_t>(plan.snap_dirty_files)));
            store.set_meta(
                "analysis_snap_rebuilt_slots",
                std::to_string(
                    static_cast<std::int64_t>(plan.snap_rebuilt_slots)));
            const std::string identity = cg::analysis::snap::program_identity(
                static_cast<std::uint32_t>(cg::analysis::analysis_slots_ver));
            out.snapshot_bytes =
                cg::analysis::snap::serialize(snap_data, identity);
            if (!out.snapshot_bytes.empty())
            {
                out.snapshot_path = snap_request.path;
                const std::uint64_t hash = cg::analysis::snap::file_hash(
                    std::as_bytes(std::span{out.snapshot_bytes}),
                    identity);
                store.set_meta("analysis_snapshot_hash", std::to_string(hash));
                store.set_meta(
                    "analysis_snap_bytes",
                    std::to_string(
                        static_cast<std::int64_t>(out.snapshot_bytes.size())));
            }
            else
            {
                store.set_meta("analysis_snap_state", "serialize-failed");
                store.erase_meta("analysis_snap_bytes");
                store.erase_meta("analysis_snapshot_hash");
            }
            return out;
        }

        /**
         * @brief 提交成功后把快照落盘（临时文件加原子替换），并把结果记
         *        进库（另起的小事务）。
         *
         * @internal 写失败只丢加速：库里的哈希是新值、文件还是旧的，下
         *           一轮对不上号走冷启动。落盘结果记 analysis_snap_write_state
         *           （ok 或 write-failed；只记最后一次完成的落盘尝试，
         *           落盘中途被杀时仍是上一轮的值），耗时记
         *           analysis_snap_write_us。
         */
        inline void persist_dispatch_snapshot(
            cg::db::GraphStore&      store,
            const DispatchCommitOut& commit_out)
        {
            if (commit_out.snapshot_bytes.empty())
            {
                return;
            }
            const auto t_snapw0 = std::chrono::steady_clock::now();
            const bool written = cg::util::platform::atomic_write_file(
                commit_out.snapshot_path,
                std::string_view{commit_out.snapshot_bytes});
            store.set_meta(
                "analysis_snap_write_state",
                written ? "ok" : "write-failed");
            store.set_meta(
                "analysis_snap_write_us",
                std::to_string(
                    static_cast<std::int64_t>(
                        std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - t_snapw0)
                            .count())));
        }

        /** @brief 当前的声明快照（取不到时按空快照处理，驻留判定自然不命中）。
         */
        [[nodiscard]]
        inline auto claim_snapshot_or_empty(cg::db::GraphStore& store)
            -> cg::db::ClaimSnapshot
        {
            try
            {
                return store.claim_snapshot();
            }
            catch (const std::exception&)
            {
                return cg::db::ClaimSnapshot{};
            }
        }

        inline auto dispatch_commit(const DispatchCommitCtx& ctx)
            -> DispatchCommitOut
        {
            cg::db::GraphStore& store = *ctx.store;
            IndexSummary&       sum = *ctx.sum;
            // 进入固定点/派发解析前最后心跳：这两步是提交段里最长的连续计算
            // 段，其内部无法插入心跳点，靠这里的续约 + 自适应初始租约（盖过
            // 2x 实测提交段）覆盖。
            if (ctx.beat != nullptr)
            {
                lease_beat(store, *ctx.beat);
            }
            // 驻留取用校验（协议见 AnalysisSlotsResidency）：提交事务已持写锁，
            // 此刻的 claim 快照即本批全程有效的持有者身份。
            static AnalysisSlotsResidency slots_residency;
            const cg::db::ClaimSnapshot   claim_snap =
                claim_snapshot_or_empty(store);
            const bool residency_hit =
                !ctx.db_path.empty() && claim_snap.live
                && !claim_snap.holder.empty() && slots_residency.inited
                && slots_residency.db_path == ctx.db_path
                && slots_residency.holder == claim_snap.holder;
            const DispatchInputs in = load_dispatch_inputs(store, ctx);
            const BoundaryDigest boundary = run_boundary_rta(store, sum);
            // 符号投影只读一次、propagate 与 dispatch 共用（分析期不写符号
            // 表，两个阶段各读一遍是纯粹的重复成本）。
            const std::vector<cg::db::IndexRow> analysis_rows =
                cg::db::all_symbol_index_rows(store);
            // 键预解析：投影一次成 map，提交段循环内（边写回 2 键/条、间接
            // 发射 1-2 键/条、受影响站点 1 键/个）的键查询零库访问——逐键
            // 查库在大库是提交段的常数税。键皆来自库内符号，map 必中；兜底
            // 保留原查询以保守等价。
            KeyIdMap id_of_key;
            id_of_key.reserve(analysis_rows.size() * 2);
            for (const cg::db::IndexRow& row : analysis_rows)
            {
                id_of_key.emplace(row.unique_key, row.id);
            }
            const auto t_prop0 = std::chrono::steady_clock::now();
            const cg::analysis::StubTypeOracle oracle;
            // 增量计划恒装配（资格失败在 run 内部降级，全量路径零分叉）。
            cg::analysis::IncrementalPlan plan;
            plan.active = true;
            plan.dirty_files = &in.dirty_fids;
            plan.prev_callee_keys = &in.prev_callees;
            plan.prev_slots = &in.prev_slots;
            plan.doomed_keys = &in.doomed_keys;
            plan.doomed_names = &in.doomed_names;
            plan.hierarchy_changed = in.hierarchy_changed;
            if (residency_hit)
            {
                // 驻留命中：warm 装载直接采用驻留行集（恒等论证见
                // AnalysisSlotsResidency），免 analysis_slots 全表读。
                plan.warm_preloaded = &slots_residency.rows;
            }
            // ---- 槽侧快照装配：文件库恒开（读侧资格在 run 内部逐项校验，
            // hierarchy_changed 批不尝试恢复；写侧任何成功提交的批都拍快照，
            // 包括降级/全量——终态一律正确）。读侧：库里没有哈希键就不装
            // 恢复请求，连文件都不打开。----
            cg::analysis::snap::SnapshotData   snap_data;
            cg::analysis::snap::RestoreRequest snap_request;
            const bool                         snap_file_ok =
                !ctx.db_path.empty() && ctx.db_path != ":memory:";
            if (snap_file_ok)
            {
                snap_request.path =
                    cg::analysis::snap::snapshot_path(ctx.db_path);
                // 顺手清扫上次崩溃留下的临时文件（提交之后、改名之前）。
                cg::analysis::snap::sweep_temp_files(snap_request.path);
                const auto hash = store.meta("analysis_snapshot_hash");
                const auto bytes = store.meta("analysis_snap_bytes");
                if (hash.has_value() && bytes.has_value())
                {
                    // meta 值由本工具写（to_string 形态）；strtoull 容忍外部
                    // 篡改的非数字串（解析为 0 → 哈希失配自弃，不抛异常打断
                    // 提交段）。
                    snap_request.expected_hash =
                        std::strtoull(hash->c_str(), nullptr, 10);
                    snap_request.expected_bytes =
                        std::strtoull(bytes->c_str(), nullptr, 10);
                    plan.snap_request = &snap_request;
                }
                plan.snap_dump = &snap_data;
            }
            const cg::analysis::PropagationState state =
                cg::analysis::run(store, oracle, &analysis_rows, &plan);
            const auto t_prop1 = std::chrono::steady_clock::now();
            store.set_meta(
                "analysis_propagate_us",
                std::to_string(
                    static_cast<std::int64_t>(phase_us(t_prop0, t_prop1))));
            record_propagate_attribution(store, state);
            const auto t_disp0 = std::chrono::steady_clock::now();
            // dispatch 升级判定：传播增量态降级（槽表版本失配或暖启动表空）、
            // 继承/覆盖边集变化、`#external` 行集变化时任一虚站点的候选/
            // 标记都可能变——全站点重解析（家族级缓存在 resolve 内部消化
            // 接口头的巨族形态）。
            const bool escalation =
                !state.incremental || in.hierarchy_changed || boundary.changed;
            if (escalation)
            {
                ++sum.dispatch_escalations;
            }
            const cg::analysis::DispatchResult dispatch =
                cg::analysis::resolve(store, state, &analysis_rows, escalation);
            const auto t_disp1 = std::chrono::steady_clock::now();
            store.set_meta(
                "analysis_dispatch_us",
                std::to_string(
                    static_cast<std::int64_t>(phase_us(t_disp0, t_disp1))));
            const auto t_wb0 = std::chrono::steady_clock::now();
            settle_dispatch_erase(
                store,
                sum,
                ctx,
                state,
                dispatch,
                in.dirty_fids,
                id_of_key,
                escalation);
            write_back_dispatch_diff(
                store,
                sum,
                ctx,
                state,
                dispatch,
                id_of_key);
            persist_slot_terminal(
                store,
                slots_residency,
                claim_snap,
                residency_hit,
                ctx,
                state,
                plan);
            const auto t_wb1 = std::chrono::steady_clock::now();
            store.set_meta(
                "analysis_writeback_us",
                std::to_string(
                    static_cast<std::int64_t>(phase_us(t_wb0, t_wb1))));
            // 摘要与增量可观测值落盘；延迟标注与捕获 meta 一并清空（全量重算
            // 或增量收敛都把派发数据带回与已提交行一致）。
            store.set_meta("analysis_hierarchy_digest", in.hier_digest);
            store.set_meta("analysis_external_digest", boundary.digest);
            store.set_meta(
                "analysis_incremental",
                state.incremental ? "1" : "0");
            if (plan.degraded)
            {
                store.set_meta(
                    "analysis_degrade_reason",
                    plan.degrade_reason.substr(0, 200));
            }
            else
            {
                store.erase_meta("analysis_degrade_reason");
            }
            store.set_meta(
                "analysis_closure",
                std::to_string(static_cast<std::int64_t>(plan.closure)));
            store.erase_meta("dispatch_stale");
            store.erase_meta("dispatch_stale_files");
            store.erase_meta("dispatch_prev_slots");
            store.erase_meta("dispatch_prev_callees");
            store.erase_meta("dispatch_doomed_keys");
            store.erase_meta("dispatch_doomed_names");
            // ---- indirect_calls 与 callback_reg 消费
            // （槽终态写回后跑，槽索引用内存终态；回调注册边统一在派发
            //   提交段整类清除后按平台、被调用、被存储、被转交及其转发
            //   闭包来源重发）----
            const auto               t_ind0 = std::chrono::steady_clock::now();
            const SlotIndirectResult indirect_result =
                indirect_commit(ctx, state, &analysis_rows, &id_of_key);
            callback_reg_commit(
                ctx,
                &id_of_key,
                indirect_result,
                analysis_rows);
            const auto t_ind1 = std::chrono::steady_clock::now();
            store.set_meta(
                "analysis_indirect_us",
                std::to_string(
                    static_cast<std::int64_t>(phase_us(t_ind0, t_ind1))));
            return serialize_dispatch_snapshot(
                store,
                plan,
                snap_data,
                snap_request,
                snap_file_ok);
        }
    } // namespace detail
} // namespace cg::graph
