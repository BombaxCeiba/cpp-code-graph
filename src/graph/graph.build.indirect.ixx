/**
 * @module cg.graph.build.indirect
 *
 * @brief 派发提交的上下文与间接调用边发射：按键找符号、按路径找文件
 *        编号的解析，实例桥与槽消费两路的 indirect 边。
 *
 * @internal cg.graph.build 再导出本单元，细节命名空间的
 *           名字对导入方照旧可见。
 */
export module cg.graph.build.indirect;

import std;
import cg.util;
import cg.db;
import cg.analysis;
import cg.graph.build.model;
import cg.graph.build.files;
import cg.graph.build.keepalive;

export namespace cg::graph
{
    namespace detail
    {
        /**
         * @brief 全局传播固定点 + dispatch 解析 +
         * 写回的提交段序列（唯一实现）。
         *
         * @internal 两个入口共用：普通索引/update 批（Indexer::run 的提交事务
         * 内，阶段 A/B 行已就位）与收敛批（converge_dispatch，编辑批延迟
         * 后的独立触发——延迟收敛就是又一个 update 批次）。环境差异经 ctx
         * 携带的数据区分：ukey->SymId 与 path->FileId 解析（批内先查内存
         * 映射、收敛批直接查库）、心跳（批内是提交事务内的租约心跳；收敛
         * 批调用方在长计算开始前续约，与 update 路径既有批纪律一致，批内
         * 无心跳状态即为空操作）。序列与 meta 契约
         * （analysis_erase/rta/propagate/dispatch/writeback 五计时键 +
         * rounds/work_items/external_rta/budget_exhausted）不变。尾部清
         * dispatch_stale 双键：全量重算完成后派发数据与已提交行必然一致。
         */
        struct DispatchCommitCtx
        {
            cg::db::GraphStore*             store = nullptr;
            const std::vector<std::string>* roots = nullptr;
            IndexSummary*                   sum = nullptr;
            /**
             * @brief 库文件路径（跨提交驻留的库身份键）。
             * @internal 空串（内存库等）禁用驻留——无文件身份的库每次全表读。
             */
            std::string db_path;
            // ---- 按键找符号、按路径找文件编号、心跳三件事的数据：批内
            // 填前一组，收敛批填后一组，另一组保持空指针。----
            /** @brief 批内：阶段 A 的键投影（unique_key -> sym_id，先查它
             * 并做活性预检，未命中查库；解析不到 = nullopt，该边跳过）；
             * 收敛批为空指针，直接查库。 */
            const cg::util::StringViewMap<cg::db::SymId>* batch_key_id =
                nullptr;
            /** @brief 批内：写侧文件注册表与两张快照映射（站点文件路径 ->
             * file_id 走写侧单点 file_id_of）；收敛批三者皆空。 */
            FileIdCtx*                            reg = nullptr;
            cg::util::StringMap<cg::db::FileRow>* row_by_path = nullptr;
            cg::util::StringMap<cg::db::FileRow>* fold_row = nullptr;
            /** @brief 收敛批：站点文件路径 -> file_id 的快查表（未命中直接
             * 登记新行）；批内为空指针。 */
            const cg::util::StringMap<cg::db::FileId>* converge_file_ids =
                nullptr;
            /** @brief 事务内心跳状态（可空：无协调心跳的入口为空操作）。 */
            LeaseBeat* beat = nullptr;
            // ---- 增量输入：批内捕获（编辑批的 store 阶段就地收集）；
            // 延迟批落盘的 meta 捕获（dispatch_prev_*）在 dispatch_commit 内
            // 与这里取并集。----
            /** @brief 本批脏文件（重写/新增/失败/缺失；收敛批由 stale meta
             * 解析）。 */
            const std::unordered_set<cg::db::FileId>* dirty_files = nullptr;
            /** @brief 脏文件被删站点行的旧槽（槽的稳定编号：属主唯一键编号
             *          加变量名编号；被删行下游）。 */
            const std::vector<cg::db::SlotId>* prev_slots = nullptr;
            /** @brief 脏文件被删站点行的旧被调用者键（评审红线）。 */
            const std::vector<std::string>* prev_callees = nullptr;
            /** @brief 脏文件已删除符号的 unique_key。 */
            const std::vector<std::string>* doomed_keys = nullptr;
            /** @brief 脏文件已删除符号的非限定名（`fn` 消费者保守匹配）。 */
            const std::vector<std::string>* doomed_names = nullptr;
            /**
             * @brief 名字桶真触发（复核闸放行）的升级腿。
             *
             * @internal 与 hierarchy/external 变化同一既有升级开关：置位
             *           则 dispatch 全站点决议重做+派发边整类清空重写。
             *           延迟批经 meta `dispatch_name_escalation` 跨批传
             *           递（编辑批落盘、收敛批读到即消费清除）。
             */
            bool name_escalation = false;
        };

        /** @brief unique_key -> sym_id 的预解析投影（循环内免逐键查库）。 */
        using KeyIdMap = cg::util::StringMap<cg::db::SymId>;

        /**
         * @brief 分析载荷的 owner 符号解析（键投影直查 + 活性预检 +
         *        库查兜底）。
         *
         * @internal key_id 键型即 string_view：零拷贝直查。key_id 在
         *           符号发射段填充，其行随后可能被逐文件 purge 的
         *           doomed 删除（源不再发射该符号、全败清除误伤等）；
         *           owner 行缺席即丢弃引用它的派生行（线索/站点/契约
         *           边），与边发射的 known_symbol_ids 预检同一防线语义
         *           （实测事故先例）。库查分支天然只返回当下存活的行。
         *           key_id 可空：没有阶段 A 键投影的入口直接查库。
         */
        [[nodiscard]]
        inline auto owner_id_of(
            cg::db::GraphStore&                           store,
            const cg::util::StringViewMap<cg::db::SymId>* key_id,
            std::string_view key) -> std::optional<cg::db::SymId>
        {
            if (key_id != nullptr)
            {
                if (const auto it = key_id->find(key); it != key_id->end())
                {
                    return store.symbol_exists(it->second)
                               ? std::optional<cg::db::SymId>{it->second}
                               : std::nullopt;
                }
            }
            return cg::db::symbol_id_by_key(store, key);
        }

        /**
         * @brief 键预解析查找：快查投影优先，miss 兜底原查询
         *        （owner_id_of，批内带阶段 A 键投影，收敛批直接查库）。
         *
         * @internal id_of_key 可空（调用方未物化投影时直走原查询）；
         *           键皆来自库内符号，投影命中时零库访问，兜底保留原
         *           查询以保守等价。
         */
        [[nodiscard]]
        inline auto owner_of_key(
            const DispatchCommitCtx& ctx,
            const KeyIdMap*          id_of_key,
            std::string_view         key) -> std::optional<cg::db::SymId>
        {
            if (id_of_key != nullptr)
            {
                if (const auto it = id_of_key->find(key);
                    it != id_of_key->end())
                {
                    return it->second;
                }
            }
            return owner_id_of(*ctx.store, ctx.batch_key_id, key);
        }

        /**
         * @brief 站点文件路径 -> file_id：批内走写侧单点（注册表缓存、
         *        折叠重拼、新行登记），收敛批查快查表、未命中直接登记新行
         *        （语义与批内一致）。
         */
        [[nodiscard]]
        inline auto file_of_path(
            const DispatchCommitCtx& ctx,
            const std::string&       path) -> cg::db::FileId
        {
            if (ctx.reg != nullptr)
            {
                return file_id_of(
                    *ctx.store,
                    *ctx.reg,
                    *ctx.row_by_path,
                    *ctx.fold_row,
                    path);
            }
            if (const auto it = ctx.converge_file_ids->find(path);
                it != ctx.converge_file_ids->end())
            {
                return it->second;
            }
            return ctx.store->upsert_file(path);
        }

        /**
         * @brief indirect_calls 边发射（exact/candidate 两档）。
         *
         * @internal exact（目标集唯一）置信 0.8、indirect_exact 属性；
         *           candidate（有界多目标每目标一条，GCC speculative
         *           同构）置信 0.7、indirect_candidate 属性。
         */
        inline void emit_indirect_edge(
            cg::db::GraphStore& store,
            cg::db::SymId       src,
            cg::db::SymId       dst,
            cg::db::FileId      file,
            int                 line,
            bool                exact)
        {
            store.upsert_edge(
                {.src = src,
                 .dst = dst,
                 .type = cg::db::EdgeType::IndirectCalls,
                 .site_file = file,
                 .site_line = line,
                 .attrs = exact ? cg::db::edge_attrs::indirect_exact
                                : cg::db::edge_attrs::indirect_candidate,
                 .confidence = exact ? 0.8 : 0.7,
                 .occurrences = 1});
        }

        /**
         * @brief 级联解析转发占位的真实目标集。
         *
         * @internal 转发占位 "ext#`<host>`#`<param>`" 的真实目标集 = 该
         *           (host,param) 上全部条目目标（可能再嵌 ext#——不动
         *           点到收敛；深度 16 + 访问集防环，环上目标集为空 =
         *           宁漏勿猜）。
         */
        /**
         * @brief 外部占位键（ext#`<host_usr>`#`<i>`）解析入栈。
         *
         * @internal host_usr 可含 '#'，取最后一个 '#' 前的整段；序号段
         *           必须是十进制整数。按完整键去重（环防护），首次见
         *           到才把 (host#param, 0) 压入遍历栈。
         */
        inline void push_bridge_ext(
            const std::string&                        tk,
            cg::util::StringSet&                      seen,
            std::vector<std::pair<std::string, int>>& stack)
        {
            const std::size_t h = tk.rfind('#');
            if (h == std::string::npos || h <= 4)
            {
                return;
            }
            const std::string host = tk.substr(4, h - 4);
            int               pi = -1;
            if (std::from_chars(tk.data() + h + 1, tk.data() + tk.size(), pi).ec
                != std::errc{})
            {
                return;
            }
            if (!seen.insert(tk).second)
            {
                return;
            }
            stack.emplace_back(std::format("{}#{}", host, pi), 0);
        }

        inline void resolve_bridge_targets(
            const cg::util::StringMap<
                std::vector<const cg::db::ExternalParamArgRow*>>& by_param,
            const std::string&                                    key,
            std::vector<std::string>&                             out_targets)
        {
            std::vector<std::pair<std::string, int>> stack;
            cg::util::StringSet                      seen;
            push_bridge_ext(key, seen, stack);
            for (int iter = 0; iter < 16 && !stack.empty(); ++iter)
            {
                auto [pk, depth] = stack.back();
                stack.pop_back();
                const auto it = by_param.find(pk);
                if (it == by_param.end())
                {
                    continue;
                }
                if (depth >= 16)
                {
                    continue;
                }
                for (const auto* a : it->second)
                {
                    if (a->target_key.starts_with("ext#"))
                    {
                        push_bridge_ext(a->target_key, seen, stack);
                    }
                    else if (!a->target_key.empty())
                    {
                        out_targets.push_back(a->target_key);
                    }
                }
            }
        }

        /**
         * @brief 路一：实例桥（external_param_args × external_invokes）
         *        的 indirect 边发射。
         *
         * @internal 界外目标文件回查表：invs 每条都可能需要目标符号的
         *           所在文件做 edges.site_file 的第三级 fallback——表只
         *           建一次，循环外物化（调用方已物化符号投影时直接复
         *           用，免第二次全表扫描）。
         */
        inline void commit_instance_bridge(
            const DispatchCommitCtx&             ctx,
            cg::db::GraphStore&                  store,
            const KeyIdMap*                      id_of_key,
            const std::vector<cg::db::IndexRow>* rows)
        {
            const std::vector<cg::db::ExternalParamArgRow> args =
                store.all_external_param_args();
            const std::vector<cg::db::ExternalInvokeRow> invs =
                store.all_external_invokes();
            cg::util::StringMap<std::vector<const cg::db::ExternalParamArgRow*>>
                by_param;
            for (const auto& a : args)
            {
                by_param[std::format("{}#{}", a.host_usr, a.param_index)]
                    .push_back(&a);
            }
            std::vector<cg::db::IndexRow> owned_rows;
            if (rows == nullptr)
            {
                owned_rows = cg::db::all_symbol_index_rows(store);
                rows = &owned_rows;
            }
            std::unordered_map<cg::db::SymId, cg::db::FileId> sym_file;
            for (const cg::db::IndexRow& row : *rows)
            {
                sym_file.try_emplace(row.id, row.file_id);
            }
            for (const auto& inv : invs)
            {
                const auto it = by_param.find(
                    std::format("{}#{}", inv.host_usr, inv.param_index));
                if (it == by_param.end())
                {
                    continue;
                }
                // 展开转发占位后的（调用点, 目标）对：占位解析出的目标
                // 继承首个直传调用点（链头发起者）作为 src。
                struct ResolvedEdge
                {
                    std::string    caller_key;
                    std::string    target_key;
                    cg::db::FileId site_file = 0;
                    int            site_line = 0;
                };
                std::vector<ResolvedEdge> edges;
                for (const auto* a : it->second)
                {
                    if (a->target_key.starts_with("ext#"))
                    {
                        std::vector<std::string> sub;
                        resolve_bridge_targets(by_param, a->target_key, sub);
                        // 沿转发链向上回溯到链头的直传 caller（占位可能
                        // 多层嵌套：每层占位指向的 (host,param) 条目里
                        // caller_key 非空者即该层的直传头）。
                        struct Head
                        {
                            std::string    caller;
                            cg::db::FileId file = 0;
                            int            line = 0;
                        };
                        std::vector<Head> heads;
                        std::string       cur = a->target_key;
                        for (int up = 0; up < 16 && cur.starts_with("ext#");
                             ++up)
                        {
                            const std::size_t h = cur.rfind('#');
                            if (h == std::string::npos || h <= 4)
                            {
                                break;
                            }
                            const std::string host = cur.substr(4, h - 4);
                            int               pi = -1;
                            if (std::from_chars(
                                    cur.data() + h + 1,
                                    cur.data() + cur.size(),
                                    pi)
                                    .ec
                                != std::errc{})
                            {
                                break;
                            }
                            const auto hit =
                                by_param.find(std::format("{}#{}", host, pi));
                            if (hit == by_param.end())
                            {
                                break;
                            }
                            std::string next;
                            bool        found_head = false;
                            for (const auto* hd : hit->second)
                            {
                                if (!hd->caller_key.empty())
                                {
                                    heads.push_back(
                                        {hd->caller_key,
                                         static_cast<cg::db::FileId>(
                                             hd->file_id),
                                         hd->line});
                                    found_head = true;
                                }
                                else if (
                                    hd->target_key.starts_with("ext#")
                                    && next.empty())
                                {
                                    next = hd->target_key;
                                }
                            }
                            if (found_head || next.empty())
                            {
                                break;
                            }
                            cur = next;
                        }
                        for (const std::string& t : sub)
                        {
                            for (const Head& head : heads)
                            {
                                edges.push_back(
                                    {head.caller,
                                     t,
                                     head.file != 0
                                         ? head.file
                                         : static_cast<cg::db::FileId>(
                                               a->file_id),
                                     head.line != 0 ? head.line : a->line});
                            }
                        }
                    }
                    else if (!a->caller_key.empty())
                    {
                        edges.push_back(
                            {a->caller_key,
                             a->target_key,
                             static_cast<cg::db::FileId>(a->file_id),
                             a->line});
                    }
                }
                std::vector<std::string> distinct;
                for (const auto& e : edges)
                {
                    distinct.push_back(e.target_key);
                }
                std::ranges::sort(distinct);
                distinct.erase(
                    std::unique(distinct.begin(), distinct.end()),
                    distinct.end());
                const bool unique_target = distinct.size() == 1;
                // 界外字段槽场景 heads 可空（make_op 类调用点实参无
                // 函数目标、无直传 head）→ site_file 与 inv.file_id 双 0，
                // edges.site_file 的 FK 不收 0（实测同族）——第三级
                // fallback：挂目标符号的 file（界外 lambda 已挂靠 TU 主
                // 文件，界内目标即自身文件）；查表 sym_file（循环外建）。
                for (const auto& e : edges)
                {
                    const auto src = owner_of_key(ctx, id_of_key, e.caller_key);
                    const auto dst = owner_of_key(ctx, id_of_key, e.target_key);
                    if (!src.has_value() || !dst.has_value())
                    {
                        continue;
                    }
                    // 站点取用户调用点（param_arg 的 file/line）：语义比
                    // 界外 invoke 位更好（边指向用户写的注册行），且
                    // edges.site_file 的 FK 在界外头无行、inv.file_id=0 会
                    // 违规——实测 4 行。
                    cg::db::FileId f =
                        e.site_file != 0
                            ? e.site_file
                            : static_cast<cg::db::FileId>(inv.file_id);
                    if (f == 0)
                    {
                        const auto fit = sym_file.find(*dst);
                        if (fit != sym_file.end() && fit->second != 0)
                        {
                            f = fit->second;
                        }
                        else
                        {
                            // dst 亦无界内锚（不该发生：lambda 挂靠保证非
                            // 0）——宁漏勿猜，弃边不炸库。
                            continue;
                        }
                    }
                    emit_indirect_edge(
                        store,
                        *src,
                        *dst,
                        f,
                        e.site_line != 0 ? e.site_line : inv.line,
                        unique_target);
                }
            }
        }

        /**
         * @brief 路二/三：间接站点消费（形参直配 + 槽）的 indirect 边
         *        发射。
         *
         * @internal 槽索引（内存终态；只留含函数/方法目标的槽）；形参
         *           直配数据源：按【被调者】索引的 arg_targets（"调用
         *           runner 的人传了什么"：key=runner 的 sym_id）。
         */
        inline void commit_slot_indirects(
            const DispatchCommitCtx&              ctx,
            cg::db::GraphStore&                   store,
            const cg::analysis::PropagationState& state,
            const KeyIdMap*                       id_of_key)
        {
            cg::util::StringMap<std::vector<std::string>> slot_types;
            for (const cg::analysis::PropagatedHint& h : state.hints)
            {
                bool has_fn = false;
                for (const std::string& k : h.types)
                {
                    if (k.starts_with("function|") || k.starts_with("method|"))
                    {
                        has_fn = true;
                        break;
                    }
                }
                if (!has_fn)
                {
                    continue;
                }
                slot_types.emplace(
                    cg::util::compose_key(h.owner_key, h.var_name),
                    h.types);
            }
            std::unordered_map<
                cg::db::SymId,
                std::vector<std::vector<std::string>>>
                callee_targets;
            for (auto& [cid, json] : cg::db::arg_target_rows(store))
            {
                callee_targets[cid].push_back(
                    cg::analysis::parse_string_array(json));
            }
            for (const cg::db::IndirectSiteRow& site :
                 cg::db::indirect_site_rows(store))
            {
                if (ctx.beat != nullptr)
                {
                    lease_beat(store, *ctx.beat);
                }
                std::vector<std::string> targets;
                if (site.callee_param >= 0)
                {
                    // 形参直配：该函数所有调用点的第 N 实参目标并集。
                    const auto it = callee_targets.find(site.caller_id);
                    if (it != callee_targets.end())
                    {
                        for (const std::vector<std::string>& args : it->second)
                        {
                            if (static_cast<std::size_t>(site.callee_param)
                                < args.size())
                            {
                                const std::string& t =
                                    args[static_cast<std::size_t>(
                                        site.callee_param)];
                                if (!t.empty())
                                {
                                    targets.push_back(t);
                                }
                            }
                        }
                    }
                }
                else
                {
                    // 槽消费：字段槽（receiver_owner_key）优先，否则局部
                    // 变量槽（caller_key）。类型集里的 function|/method|
                    // 键即目标。
                    const std::string owner = !site.receiver_owner_key.empty()
                                                  ? site.receiver_owner_key
                                                  : site.caller_key;
                    const auto        it = slot_types.find(
                        cg::util::compose_key(owner, site.callee_expr));
                    if (it != slot_types.end())
                    {
                        for (const std::string& k : it->second)
                        {
                            if (k.starts_with("function|")
                                || k.starts_with("method|"))
                            {
                                targets.push_back(k);
                            }
                        }
                    }
                }
                if (targets.empty())
                {
                    continue;
                }
                std::ranges::sort(targets);
                targets.erase(
                    std::unique(targets.begin(), targets.end()),
                    targets.end());
                (void)cg::analysis::slot_target_cap_truncate(targets);
                const bool exact = targets.size() == 1;
                for (const std::string& t : targets)
                {
                    const auto dst = owner_of_key(ctx, id_of_key, t);
                    if (!dst.has_value())
                    {
                        continue;
                    }
                    emit_indirect_edge(
                        store,
                        site.caller_id,
                        *dst,
                        site.file_id,
                        site.line,
                        exact);
                }
            }
        }

        /**
         * @brief indirect_calls 边的整库重算
         * （消费分流：实例桥/形参直配/槽）。
         *
         * @internal 三路 join 发 type=9 边，先清后发（正确性优先；边量=间接
         *           点×小目标集）。分辨率两档：exact（目标集唯一）/candidate
         *           （有界多目标每目标一条，GCC speculative 同构）；置信自定
         *           档 0.8/0.7（经验初值）。追不出的站点保留 indirect
         *           降级行（fallback_reason 已在），不硬连——宁漏勿猜。
         */
        inline void indirect_commit(
            const DispatchCommitCtx&              ctx,
            const cg::analysis::PropagationState& state,
            const std::vector<cg::db::IndexRow>*  rows,
            const KeyIdMap*                       id_of_key)
        {
            cg::db::GraphStore& store = *ctx.store;
            store.erase_edges_of_type(cg::db::EdgeType::IndirectCalls);
            commit_instance_bridge(ctx, store, id_of_key, rows);
            commit_slot_indirects(ctx, store, state, id_of_key);
        }
    } // namespace detail
} // namespace cg::graph
