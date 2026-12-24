/**
 * @module cg.graph.build.indirect
 *
 * @brief 派发提交的上下文与派生边发射：按键找符号、按路径找文件编号的解析，
 *        实例桥与槽消费两路的 indirect 边，回调形参模式与转发闭包，以及回调
 *        注册边连同回调交付事实的发射。
 *
 * @internal cg.graph.build 再导出本单元，细节命名空间的
 *           名字对导入方照旧可见。
 */
export module cg.graph.build.indirect;

import std;
import cg.util;
import cg.db.schema;
import cg.db.schema.side;
import cg.db.store;
import cg.db.query.lookup;
import cg.db.query.stats;
import cg.db.query.dumpkeys;
import cg.analysis.model;
import cg.analysis.propagate.model;
import cg.analysis.propagate.symbollookup;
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

        /** @brief 体内形参被调的函数符号 -> 被调形参序号集合（升序去重）。 */
        using CalledParamMap =
            std::unordered_map<cg::db::SymId, std::vector<int>>;

        /** @brief 类型键是否为函数/方法目标键。 */
        [[nodiscard]]
        inline auto is_function_target_key(std::string_view key) -> bool
        {
            return key.starts_with("function|") || key.starts_with("method|");
        }

        /**
         * @brief 槽终态里的函数目标索引：键为（属主键、变量名）拼接，
         *        值为只含函数/方法目标键的槽类型集。
         */
        struct SlotTargetIndex
        {
            cg::util::StringMap<std::vector<std::string>> by_slot;

            /** @brief 按传播终态重建索引（只收含函数/方法目标键的槽）。 */
            void build(const cg::analysis::PropagationState& state)
            {
                for (const cg::analysis::PropagatedHint& h : state.hints)
                {
                    std::vector<std::string> fn_keys;
                    for (const std::string& key : h.types)
                    {
                        if (is_function_target_key(key))
                        {
                            fn_keys.push_back(key);
                        }
                    }
                    if (fn_keys.empty())
                    {
                        continue;
                    }
                    by_slot.emplace(
                        cg::util::compose_key(h.owner_key, h.var_name),
                        std::move(fn_keys));
                }
            }

            /**
             * @brief 读出指定槽终态里的函数/方法目标键。
             *
             * @internal 间接调用边与回调连接共用这一份槽读取；索引构建时
             *           已丢弃非函数/方法类型键。
             */
            [[nodiscard]]
            auto targets(std::string_view owner, std::string_view var) const
                -> std::vector<std::string>
            {
                const auto it = by_slot.find(cg::util::compose_key(owner, var));
                if (it == by_slot.end())
                {
                    return {};
                }
                return it->second;
            }
        };

        /**
         * @brief 槽消费路的产出：体内形参被调集合与槽终态目标索引。
         *
         * @internal 供同次派发提交的回调连接复用，免重读间接站点投影与重
         *           建槽索引。
         */
        struct SlotIndirectResult
        {
            CalledParamMap  called_params;
            SlotTargetIndex slot_index;
        };

        /**
         * @brief 路二/三：间接站点消费（形参直配 + 槽）的 indirect 边
         *        发射，并顺带收集体内形参被调的（函数, 形参序号）集合与
         *        槽目标索引。
         *
         * @internal 槽索引（内存终态；只留含函数/方法目标的槽）；形参
         *           直配数据源：按【被调者】索引的 arg_targets（"调用
         *           runner 的人传了什么"：key=runner 的 sym_id）。返回值
         *           供同次派发提交的回调连接复用。
         */
        inline auto commit_slot_indirects(
            const DispatchCommitCtx&              ctx,
            cg::db::GraphStore&                   store,
            const cg::analysis::PropagationState& state,
            const KeyIdMap* id_of_key) -> SlotIndirectResult
        {
            SlotIndirectResult result;
            result.slot_index.build(state);
            SlotTargetIndex& slot_index = result.slot_index;
            std::unordered_map<
                cg::db::SymId,
                std::vector<std::vector<std::string>>>
                callee_targets;
            for (auto& [cid, json] : cg::db::arg_target_rows(store))
            {
                callee_targets[cid].push_back(
                    cg::analysis::parse_string_array(json));
            }
            CalledParamMap& called_params = result.called_params;
            const std::vector<cg::db::IndirectSiteRow> sites =
                cg::db::indirect_site_rows(store);
            for (const cg::db::IndirectSiteRow& site : sites)
            {
                if (site.callee_param >= 0)
                {
                    called_params[site.caller_id].push_back(site.callee_param);
                }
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
                    const std::vector<std::string> slot_targets =
                        slot_index.targets(owner, site.callee_expr);
                    targets.insert(
                        targets.end(),
                        slot_targets.begin(),
                        slot_targets.end());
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
            for (auto& [owner, ordinals] : called_params)
            {
                std::ranges::sort(ordinals);
                ordinals.erase(
                    std::unique(ordinals.begin(), ordinals.end()),
                    ordinals.end());
            }
            return result;
        }

        /** @brief 回调注册边的自然键：（起点, 终点, 站点文件, 站点行）。 */
        using CallbackEdgeKey =
            std::tuple<cg::db::SymId, cg::db::SymId, cg::db::FileId, int>;

        /** @brief 回调注册边按键聚合器：自然键 -> 来源位并集。 */
        using CallbackEdgeCollector = std::map<CallbackEdgeKey, std::uint32_t>;

        /**
         * @brief 把来源位并入一条回调注册边的收集记录。
         *
         * @param edges      收集器（整批结果）。
         * @param key        边的自然键。
         * @param source_bit 来源位（callback_source_* 之一或并集）。
         */
        inline void merge_callback_edge(
            CallbackEdgeCollector& edges,
            const CallbackEdgeKey& key,
            std::uint32_t          source_bit)
        {
            std::uint32_t& attrs = edges[key];
            attrs = cg::db::merge_edge_attrs(
                cg::db::EdgeType::CallbackReg,
                attrs,
                source_bit);
        }

        /**
         * @brief 解析回调目标键，并把来源位并入一条回调注册边的收集记录。
         *
         * @internal 目标键为空、来源位为零或解析不到时不记边。
         *
         * @param ctx        派发提交上下文（库与键投影）。
         * @param id_of_key 键预解析投影（可空）。
         * @param edges      收集器（整批结果）。
         * @param src        调用者/交付者符号编号。
         * @param target_key 回调目标函数键文本。
         * @param site_file  调用站点文件编号。
         * @param site_line  站点行号。
         * @param source_bit 来源位（callback_source_* 之一或并集）。
         * @return 目标符号编号；没记边时无值。
         */
        [[nodiscard]]
        inline auto add_callback_reg_edge(
            const DispatchCommitCtx& ctx,
            const KeyIdMap*          id_of_key,
            CallbackEdgeCollector&   edges,
            cg::db::SymId            src,
            const std::string&       target_key,
            cg::db::FileId           site_file,
            int                      site_line,
            std::uint32_t            source_bit) -> std::optional<cg::db::SymId>
        {
            if (target_key.empty() || source_bit == 0)
            {
                return std::nullopt;
            }
            const auto dst = owner_of_key(ctx, id_of_key, target_key);
            if (!dst.has_value())
            {
                return std::nullopt;
            }
            merge_callback_edge(
                edges,
                std::make_tuple(src, *dst, site_file, site_line),
                source_bit);
            return dst;
        }

        /**
         * @brief 记一条回调交付事实，并把它的来源位并入同一自然键的回调注册边。
         *
         * @param ctx         派发提交上下文（库与键投影）。
         * @param id_of_key  键预解析投影（可空）。
         * @param edges       边收集器（整批结果）。
         * @param facts       交付事实收集器（整批结果）。
         * @param src         调用者/交付者符号编号。
         * @param target_key  回调目标函数键文本。
         * @param site_file   调用站点文件编号。
         * @param site_line   站点行号。
         * @param site_col    调用站点列号。
         * @param callee_id   接收方函数符号编号（回调形参所属的函数）。
         * @param param_index 回调形参位。
         * @param inst_usr    事实主体：空串是接收方函数的通用主体，非空是实例。
         * @param source_bits 该主体在该调用点实际生效的来源位。
         */
        inline void add_callback_handoff(
            const DispatchCommitCtx&                   ctx,
            const KeyIdMap*                            id_of_key,
            CallbackEdgeCollector&                     edges,
            std::vector<cg::db::CallbackHandoffWrite>& facts,
            cg::db::SymId                              src,
            const std::string&                         target_key,
            cg::db::FileId                             site_file,
            int                                        site_line,
            int                                        site_col,
            cg::db::SymId                              callee_id,
            int                                        param_index,
            std::string_view                           inst_usr,
            std::uint32_t                              source_bits)
        {
            const auto dst = add_callback_reg_edge(
                ctx,
                id_of_key,
                edges,
                src,
                target_key,
                site_file,
                site_line,
                source_bits);
            if (!dst.has_value())
            {
                return;
            }
            facts.push_back(
                {.src_id = src,
                 .dst_id = *dst,
                 .site_file_id = site_file,
                 .site_line = site_line,
                 .site_col = site_col,
                 .callee_id = callee_id,
                 .param_index = param_index,
                 .inst_usr = inst_usr,
                 .source_bits = source_bits});
        }

        /** @brief 一个函数实例下各形参位的来源位集合。 */
        using ParamModeBits = std::map<int, std::uint32_t>;

        /** @brief 一个函数符号下按实例编号分组的形参来源位表；空串是全部
         *         实例共用的父节点。 */
        using InstanceModeMap = std::map<std::string, ParamModeBits>;

        /**
         * @brief 回调形参来源位表：函数符号 -> 实例编号 -> 形参位 -> 来源位
         *        集合。事实主体是（函数符号，实例编号），非模板函数与模板
         *        模式体记在空实例节点上。
         */
        using CallbackParamModes =
            std::unordered_map<cg::db::SymId, InstanceModeMap>;

        /** @brief 一个事实主体节点：实例编号与它自己收集到的形参来源位表。 */
        struct SubjectNode
        {
            std::string_view     inst_usr;
            const ParamModeBits* own_bits = nullptr;
        };

        /**
         * @brief 事实主体的枚举规则（唯一来源）：通用主体（空实例，非模板函数
         *        或模板模式体，全部实例的父节点）始终是一个节点，给定的每个
         *        实例编号各是另一个节点；表里没有位的主体不成节点。
         *
         * @internal 调用点的节点是通用主体加它实际调用的全部实例；一个事实
         *           主体的节点是通用主体加它自己。边发射与反向闭包的目标判定
         *           都从这一份枚举取节点。
         */
        [[nodiscard]]
        inline auto subject_nodes(
            const InstanceModeMap&       fn_modes,
            std::span<const std::string> inst_usrs) -> std::vector<SubjectNode>
        {
            std::vector<SubjectNode> out;
            if (const auto parent = fn_modes.find(std::string{});
                parent != fn_modes.end())
            {
                out.push_back({parent->first, &parent->second});
            }
            for (const std::string& inst_usr : inst_usrs)
            {
                if (const auto instance = fn_modes.find(inst_usr);
                    instance != fn_modes.end())
                {
                    out.push_back({instance->first, &instance->second});
                }
            }
            return out;
        }

        /** @brief 一组事实主体节点的来源位之并（形参位 -> 来源位）。 */
        [[nodiscard]]
        inline auto modes_of_subject_nodes(std::span<const SubjectNode> nodes)
            -> ParamModeBits
        {
            ParamModeBits out;
            for (const SubjectNode& node : nodes)
            {
                for (const auto& [param, bits] : *node.own_bits)
                {
                    out[param] |= bits;
                }
            }
            return out;
        }

        /**
         * @brief 读取一个事实主体（函数符号，实例编号）的生效形参位表。
         *
         * @internal 由主体枚举推出：事实主体的节点是通用主体加它自己，所以
         *           实例的位是通用位并上实例自己的位；实例编号为空时只有通用
         *           主体一个节点。
         */
        [[nodiscard]]
        inline auto read_subject_param_modes(
            const InstanceModeMap& fn_modes,
            const std::string&     inst_usr) -> ParamModeBits
        {
            const std::span<const std::string> inst_usrs =
                inst_usr.empty() ? std::span<const std::string>{}
                                 : std::span<const std::string>{&inst_usr, 1};
            return modes_of_subject_nodes(subject_nodes(fn_modes, inst_usrs));
        }

        /**
         * @brief 模板实例调用点映射键：（调用者、被调主模板、站点文件、行、
         *        列）。
         */
        using CallSiteInstanceKey =
            std::tuple<cg::db::SymId, cg::db::SymId, cg::db::FileId, int, int>;

        /** @brief 调用点模板实例映射：调用点键 -> 实际调用的实例编号集合。 */
        using CallSiteInstanceMap =
            std::map<CallSiteInstanceKey, std::vector<std::string>>;

        /**
         * @brief 从 template_inst_calls 投影建立调用点实例映射。
         *
         * @internal 投影已按调用点键与实例编号升序去重，同一调用点的实例
         *           编号依次追加即可；供边发射按调用点实际实例枚举事实主体
         *           节点。
         */
        [[nodiscard]]
        inline auto build_call_site_instance_map(cg::db::GraphStore& store)
            -> CallSiteInstanceMap
        {
            CallSiteInstanceMap out;
            for (const cg::db::TemplateInstCallSiteRow& row :
                 cg::db::template_inst_call_sites(store))
            {
                out[{row.caller_id,
                     row.callee_id,
                     row.site_file_id,
                     row.site_line,
                     row.site_col}]
                    .push_back(row.inst_usr);
            }
            return out;
        }

        /**
         * @brief 把实参槽锚点解析到槽终态里的函数目标键。
         *
         * @internal 槽引用解码与回落走共享助手（见 decode_slot_reference），
         *           这里只经共享槽索引读目标。
         */
        [[nodiscard]]
        inline auto anchor_slot_targets(
            const SlotTargetIndex& slot_index,
            std::string_view       caller_key,
            std::string_view       anchor) -> std::vector<std::string>
        {
            const auto ref =
                cg::analysis::decode_slot_reference(anchor, caller_key);
            if (!ref.has_value())
            {
                return {};
            }
            return slot_index.targets(ref->first, ref->second);
        }

        /**
         * @brief 把实参的返回槽描述符解析到被调函数返回槽里的函数目标键。
         *
         * @param slot_index 共享槽目标索引。
         * @param lookup     符号解析索引（方法描述符两层级联解析复用）。
         * @param ret_key    实参调用返回槽描述符（@fn 形态）。
         */
        [[nodiscard]]
        inline auto return_slot_targets(
            const SlotTargetIndex&                              slot_index,
            const cg::analysis::propagate_detail::SymbolLookup& lookup,
            std::string_view ret_key) -> std::vector<std::string>
        {
            if (!ret_key.starts_with("@fn|"))
            {
                return {};
            }
            cg::analysis::Confidence conf = cg::analysis::Confidence::Fallback;
            const cg::analysis::MethodRef ref =
                cg::analysis::decode_method_ref(ret_key);
            const auto callee = lookup.resolve(ref, conf);
            if (!callee.has_value())
            {
                return {};
            }
            const std::string_view owner = lookup.key_view_of(*callee);
            if (owner.empty())
            {
                return {};
            }
            return slot_index.targets(owner, cg::analysis::return_slot);
        }

        /**
         * @brief 解析一个调用点某形参位的实参回调目标键。
         *
         * @internal 优先级：直接目标键（arg_targets）→ 实参槽锚点
         *           （arg_vars，经共享槽索引）→ 返回槽（arg_call_keys，
         *           被调函数返回槽）；结果排序去重。调用点一对一解析，
         *           不取被调函数所有调用点的目标并集，也不走槽目标封顶。
         */
        [[nodiscard]]
        inline auto argument_target_keys(
            const SlotTargetIndex&                              slot_index,
            const cg::analysis::propagate_detail::SymbolLookup& lookup,
            std::string_view                                    caller_key,
            const std::vector<std::string>&                     direct,
            const std::vector<std::string>&                     vars,
            const std::vector<std::string>&                     call_keys,
            const int ordinal) -> std::vector<std::string>
        {
            std::vector<std::string> targets;
            if (ordinal < 0)
            {
                return targets;
            }
            const std::size_t idx = static_cast<std::size_t>(ordinal);
            if (idx < direct.size() && !direct[idx].empty())
            {
                targets.push_back(direct[idx]);
            }
            else
            {
                if (idx < vars.size() && !vars[idx].empty())
                {
                    targets =
                        anchor_slot_targets(slot_index, caller_key, vars[idx]);
                }
                if (targets.empty() && idx < call_keys.size()
                    && !call_keys[idx].empty())
                {
                    targets =
                        return_slot_targets(slot_index, lookup, call_keys[idx]);
                }
            }
            std::ranges::sort(targets);
            targets.erase(
                std::unique(targets.begin(), targets.end()),
                targets.end());
            return targets;
        }

        /**
         * @brief 合并“形参被调用”“形参被存储”“形参被转交”三类行为事实，
         *        并对转交关系按（函数符号，实例编号，形参位）节点求反向闭包。
         *
         * @internal 基事实：call_sites.callee_param 的 called 记到空实例
         *           父节点；证据表的 stored 与 forwarded 按行上的 inst_usr
         *           记到对应实例主体。目标未解析的显式可调用形参转交直接
         *           算作回调形参。已解析转交形成目标节点（目标符号，
         *           related_inst_usr，related_param）到来源节点（owner_id，
         *           inst_usr，param_index）的反向边；目标形参按主体读取规则
         *           被认定为回调形参时，来源节点获得 forwarded 位：空实例
         *           来源加到父节点，非空实例只加到该实例节点。父节点获得位
         *           时同一函数全部实例的目标关系一并满足；不同条目、不同
         *           实例的证据全部参与并集，同一条反向边重复出现时去重。
         */
        [[nodiscard]]
        inline auto compute_callback_param_modes(
            const DispatchCommitCtx&                             ctx,
            const KeyIdMap*                                      id_of_key,
            const CalledParamMap&                                called_params,
            const std::vector<cg::db::CallbackParamEvidenceRow>& evidence)
            -> CallbackParamModes
        {
            using ParamNode = std::tuple<cg::db::SymId, std::string, int>;
            using TargetSources = std::map<std::string, std::set<ParamNode>>;
            CallbackParamModes                                     modes;
            std::map<std::pair<cg::db::SymId, int>, TargetSources> reverse;
            for (const auto& [owner, ordinals] : called_params)
            {
                for (const int ordinal : ordinals)
                {
                    if (ordinal >= 0)
                    {
                        modes[owner][std::string{}][ordinal] |=
                            cg::db::edge_attrs::callback_source_called;
                    }
                }
            }
            for (const cg::db::CallbackParamEvidenceRow& row : evidence)
            {
                if (row.param_index < 0)
                {
                    continue;
                }
                const std::uint32_t source_bit =
                    cg::db::callback_source_bit_of_mode(row.mode);
                if (source_bit == 0)
                {
                    continue;
                }
                if (row.mode == cg::db::callback_param_mode_stored)
                {
                    modes[row.owner_id][row.inst_usr][row.param_index] |=
                        source_bit;
                    continue;
                }
                if (row.related_key.empty() || row.related_param < 0)
                {
                    modes[row.owner_id][row.inst_usr][row.param_index] |=
                        source_bit;
                    continue;
                }
                const auto target =
                    owner_of_key(ctx, id_of_key, row.related_key);
                if (target.has_value())
                {
                    reverse[{*target, row.related_param}][row.related_inst_usr]
                        .insert({row.owner_id, row.inst_usr, row.param_index});
                }
            }

            std::queue<ParamNode> work;
            for (const auto& [owner, fn_modes] : modes)
            {
                for (const auto& [inst_usr, by_param] : fn_modes)
                {
                    for (const auto& [param, bits] : by_param)
                    {
                        if (bits != 0)
                        {
                            work.push({owner, inst_usr, param});
                        }
                    }
                }
            }
            while (!work.empty())
            {
                const ParamNode cur = work.front();
                work.pop();
                const cg::db::SymId owner = std::get<0>(cur);
                const int           param = std::get<2>(cur);
                const auto          target_it = reverse.find({owner, param});
                if (target_it == reverse.end())
                {
                    continue;
                }
                for (const auto& [target_inst, sources] : target_it->second)
                {
                    const ParamModeBits target_modes =
                        read_subject_param_modes(modes.at(owner), target_inst);
                    const auto target_bits = target_modes.find(param);
                    if (target_bits == target_modes.end()
                        || target_bits->second == 0)
                    {
                        continue;
                    }
                    for (const ParamNode& src : sources)
                    {
                        const auto& [src_owner, src_inst, src_param] = src;
                        std::uint32_t& bits =
                            modes[src_owner][src_inst][src_param];
                        if ((bits
                             & cg::db::edge_attrs::callback_source_forwarded)
                            != 0)
                        {
                            continue;
                        }
                        const bool was_zero = bits == 0;
                        bits |= cg::db::edge_attrs::callback_source_forwarded;
                        if (was_zero)
                        {
                            work.push(src);
                        }
                    }
                }
            }
            return modes;
        }

        /**
         * @brief 第 8 种边的统一发射：整类清除后按平台名单来源与行为归纳
         *        （被调用、被存储、被转交及其转发闭包）重新生成，同键按位
         *        或来源位；行为来源的边是回调交付事实的行粒度投影。
         *
         * @internal 每次派发提交都先整类清除再重算，故 occurrences 恒为 1，
         *           不随重索引增长。平台来源按 call_sites 的被调名、被调是否
         *           声明在界外与回调位实参目标键生成，只记边：平台接口是被
         *           调名字在平台名单里且声明在界外的调用点，项目内的同名函数
         *           不出平台位。行为来源先由 called、存储/转交证据与转发反向
         *           闭包求出每个函数各实例的回调形参位与模式位，再对每个调用
         *           点按主体枚举取生效节点（通用主体加它实际调用的模板实例），
         *           逐形参位解析实参目标（直接目标键或槽锚点、返回槽解析
         *           结果），对每个位非零的（节点、形参位、目标）写一行交付
         *           事实；边由事实按（起点、目标、文件、行）折叠、来源位按位
         *           或得到，事实与边在同一趟里先清后写。不走槽目标集封顶
         *           并集。
         */
        inline void callback_reg_commit(
            const DispatchCommitCtx&             ctx,
            const KeyIdMap*                      id_of_key,
            const SlotIndirectResult&            indirect_result,
            const std::vector<cg::db::IndexRow>& analysis_rows)
        {
            cg::db::GraphStore&      store = *ctx.store;
            const CallbackParamModes modes = compute_callback_param_modes(
                ctx,
                id_of_key,
                indirect_result.called_params,
                store.all_callback_param_evidence());
            const CallSiteInstanceMap call_instances =
                build_call_site_instance_map(store);
            CallbackEdgeCollector                              edges;
            std::vector<cg::db::CallbackHandoffWrite>          facts;
            const cg::analysis::propagate_detail::SymbolLookup lookup{
                analysis_rows};
            for (const cg::db::CallArgSiteRow& row :
                 cg::db::call_arg_site_rows(store))
            {
                if (ctx.beat != nullptr)
                {
                    lease_beat(store, *ctx.beat);
                }
                const int platform_slot = cg::analysis::platform_callback_slot(
                    row.callee_name,
                    row.callee_external);
                const auto mode_it = row.callee_id.has_value()
                                         ? modes.find(*row.callee_id)
                                         : modes.end();
                if (platform_slot <= 0 && mode_it == modes.end())
                {
                    continue;
                }
                const std::vector<std::string> direct =
                    cg::analysis::parse_string_array(row.arg_targets);
                if (platform_slot > 0)
                {
                    // 平台名单来源只记边：事实本来就在 call_sites 的被调名、
                    // 被调是否界外与实参目标里。
                    const std::size_t idx =
                        static_cast<std::size_t>(platform_slot - 1);
                    if (idx < direct.size() && !direct[idx].empty())
                    {
                        (void)add_callback_reg_edge(
                            ctx,
                            id_of_key,
                            edges,
                            row.caller_id,
                            direct[idx],
                            row.file_id,
                            row.line,
                            cg::db::edge_attrs::callback_source_platform);
                    }
                }
                if (mode_it == modes.end())
                {
                    continue;
                }
                std::span<const std::string> inst_usrs;
                if (const auto inst_it = call_instances.find(
                        {row.caller_id,
                         *row.callee_id,
                         row.file_id,
                         row.line,
                         row.col});
                    inst_it != call_instances.end())
                {
                    inst_usrs = inst_it->second;
                }
                const std::vector<SubjectNode> nodes =
                    subject_nodes(mode_it->second, inst_usrs);
                const ParamModeBits effective = modes_of_subject_nodes(nodes);
                if (effective.empty())
                {
                    continue;
                }
                const std::vector<std::string> vars =
                    cg::analysis::parse_string_array(row.arg_vars);
                const std::vector<std::string> call_keys =
                    cg::analysis::parse_string_array(row.arg_call_keys);
                const std::string_view caller_key =
                    lookup.key_view_of(row.caller_id);
                for (const int ordinal : std::views::keys(effective))
                {
                    const std::vector<std::string> targets =
                        argument_target_keys(
                            indirect_result.slot_index,
                            lookup,
                            caller_key,
                            direct,
                            vars,
                            call_keys,
                            ordinal);
                    for (const SubjectNode& node : nodes)
                    {
                        const auto own = node.own_bits->find(ordinal);
                        if (own == node.own_bits->end())
                        {
                            continue;
                        }
                        for (const std::string& target : targets)
                        {
                            add_callback_handoff(
                                ctx,
                                id_of_key,
                                edges,
                                facts,
                                row.caller_id,
                                target,
                                row.file_id,
                                row.line,
                                row.col,
                                *row.callee_id,
                                ordinal,
                                node.inst_usr,
                                own->second);
                        }
                    }
                }
            }
            store.replace_callback_handoff_sites(facts);
            store.erase_edges_of_type(cg::db::EdgeType::CallbackReg);
            for (const auto& [key, attrs] : edges)
            {
                const auto& [src, dst, site_file, site_line] = key;
                store.upsert_edge(
                    {.src = src,
                     .dst = dst,
                     .type = cg::db::EdgeType::CallbackReg,
                     .site_file = site_file,
                     .site_line = site_line,
                     .attrs = attrs,
                     .confidence = 0.7,
                     .occurrences = 1});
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
        inline auto indirect_commit(
            const DispatchCommitCtx&              ctx,
            const cg::analysis::PropagationState& state,
            const std::vector<cg::db::IndexRow>*  rows,
            const KeyIdMap* id_of_key) -> SlotIndirectResult
        {
            cg::db::GraphStore& store = *ctx.store;
            store.erase_edges_of_type(cg::db::EdgeType::IndirectCalls);
            commit_instance_bridge(ctx, store, id_of_key, rows);
            return commit_slot_indirects(ctx, store, state, id_of_key);
        }
    } // namespace detail
} // namespace cg::graph
