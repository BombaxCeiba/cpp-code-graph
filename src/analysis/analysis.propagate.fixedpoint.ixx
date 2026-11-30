/**
 * @module cg.analysis.propagate.fixedpoint
 *
 * @brief 类型集传播上下文继承链的不动点层：类 RunCtxFixedpoint 放脏队列
 *        不动点的主循环、四个传播阶段、变更扇出与轮间的区段分代压缩。
 *
 * @internal 继承 cg.analysis.propagate.closure；只被 run 调用，经继承链
 *           调用族层与类型表层的成员函数（add_types、family_clip_batch 在
 *           循环里是热路径）。
 */
export module cg.analysis.propagate.fixedpoint;

import std;
import cg.analysis.model;
import cg.analysis.typeorder;
import cg.analysis.propagate.slots;
import cg.analysis.propagate.closure;

export namespace cg::analysis
{

    namespace propagate_detail
    {

        /**
         * @brief 类型集传播上下文的不动点层：脏队列不动点的主循环与四个传播
         *        阶段。
         */
        struct RunCtxFixedpoint : public RunCtxClosure
        {
            using RunCtxClosure::RunCtxClosure;

            /**
             * @brief 一个传播阶段本轮的产出：是否发生变更与工作量。
             *
             * @internal 主循环按阶段累加成轮级的 changed 与 work；各阶段
             *           函数自己记自己的一份，段体与拆分前一致。
             */
            struct PhaseTally
            {
                bool         changed = false;
                std::int64_t work = 0;
            };

            /**
             * @brief 槽 s 变更（新增类型 / 置信度下探 / 截断标记首置）时
             *        的下游扇出。
             *
             * @internal cur/pos 描述当前执行的阶段与扫描位（同阶段同轮的
             *           位置规则）：变更扇出落在当前扫描位之后的项本轮处
             *           理、之前的下一轮处理。
             */
            void fan_out(std::size_t s, Phase cur, std::size_t pos)
            {
                for (const std::uint32_t d : l1_deps[s])
                {
                    (cur == Phase::kArgParam && d > pos
                         ? due.arg_param_due[d]
                         : due.arg_param_next[d]) = 1;
                }
                for (const std::uint32_t j : a_src_sites[s])
                {
                    (cur == Phase::kParamFanout && j > pos
                         ? due.param_fanout_due[j]
                         : due.param_fanout_next[j]) = 1;
                }
                for (const std::uint32_t j : b_param_sites[s])
                {
                    (cur == Phase::kWriteback && j > pos
                         ? due.writeback_due[j]
                         : due.writeback_next[j]) = 1;
                }
                for (const std::uint32_t d : c_consumers[s])
                {
                    (cur == Phase::kReturnFlow && d > pos
                         ? due.return_flow_due[d]
                         : due.return_flow_next[d]) = 1;
                }
            }

            /**
             * @brief
             * 不动点开头的队列初始化：四阶段队列位面全部清零，并按增量是否
             *         成立填初始待处理集。
             */
            void init_due_queues()
            {
                // 不动点的四阶段队列位面全部清零（槽位面与槽下标对齐，
                // 站点位面与站点下标对齐）。
                due.arg_param_due.assign(slots.size(), 0);
                due.arg_param_next.assign(slots.size(), 0);
                due.param_fanout_due.assign(sites.size(), 0);
                due.param_fanout_next.assign(sites.size(), 0);
                due.writeback_due.assign(sites.size(), 0);
                due.writeback_next.assign(sites.size(), 0);
                due.return_flow_due.assign(slots.size(), 0);
                due.return_flow_next.assign(slots.size(), 0);
                // 增量成立时 due 集 = 闭包（槽）∪
                // 直配站点；否则全量形态（有源槽/
                // 已解析站点全部入队）——被跳过的访问是可证明 no-op 的既有论证在
                // warm 回填后同样成立（闭包外槽的输入与其旧终态一致）。
                incr_applied =
                    incr_candidate && plan != nullptr && !plan->degraded;
                if (incr_applied)
                {
                    for (std::size_t i = 0; i < slots.size(); ++i)
                    {
                        if (slot_in_closure[i])
                        {
                            if (l1_src_of[i].has_value()
                                || !row_alias_of[i].empty())
                            {
                                due.arg_param_due[i] = 1;
                            }
                            if (c_src_of[i].has_value())
                            {
                                due.return_flow_due[i] = 1;
                            }
                        }
                    }
                    for (std::size_t j = 0; j < sites.size(); ++j)
                    {
                        if (site_due[j] && sites[j].callee_id.has_value())
                        {
                            due.param_fanout_due[j] = 1;
                            if (!sites[j].arg_vars.empty())
                            {
                                due.writeback_due[j] = 1;
                            }
                        }
                    }
                }
                else
                {
                    for (std::size_t i = 0; i < slots.size(); ++i)
                    {
                        if (l1_src_of[i].has_value()
                            || !row_alias_of[i].empty())
                        {
                            due.arg_param_due[i] = 1;
                        }
                        if (c_src_of[i].has_value())
                        {
                            due.return_flow_due[i] = 1;
                        }
                    }
                    for (std::size_t j = 0; j < sites.size(); ++j)
                    {
                        if (sites[j].callee_id.has_value())
                        {
                            due.param_fanout_due[j] = 1;
                            if (!sites[j].arg_vars.empty())
                            {
                                due.writeback_due[j] = 1;
                            }
                        }
                    }
                }
            }

            /**
             * @brief 函数内阶段：同函数别名/拷贝。
             *
             * @return 本轮的变更标记与工作量。
             */
            [[nodiscard]]
            auto phase_arg_param(int max_types) -> PhaseTally
            {
                for (std::size_t i = 0; i < slots.size(); ++i)
                {
                    due.arg_param_due[i] |= due.arg_param_next[i];
                    due.arg_param_next[i] = 0;
                }
                bool         changed = false;
                std::int64_t work = 0;
                for (std::size_t i = 0; i < slots.size(); ++i)
                {
                    if (!due.arg_param_due[i])
                    {
                        continue;
                    }
                    due.arg_param_due[i] = 0;
                    HintSlot& slot = slots[i];
                    // 源列表：槽级别名（单值）+
                    // 行级多源边（写回/壳字段写行，
                    // 并集口径）。逐源拷贝并集；截断、taint 传染对每个源
                    // 同款处理；任一源带来新类型或首置截断标记即扇出。
                    std::vector<std::size_t> sources;
                    if (l1_src_of[i].has_value())
                    {
                        sources.push_back(*l1_src_of[i]);
                    }
                    for (const std::uint32_t s : row_alias_of[i])
                    {
                        sources.push_back(s);
                    }
                    bool       touched = false;
                    const bool taint_before = slot.truncated_here;
                    for (const std::size_t src : sources)
                    {
                        std::span<const std::int32_t> types = arena.view(
                            slots[src].type_off,
                            slots[src].type_len);
                        std::vector<std::int32_t> cap;
                        // 截断留字典序名次靠前的（名次见本轮类型表）；
                        // 源槽区段按编号升序，所以先按名次挑再排回
                        // 升序（后面的并集归并要求升序）。
                        if (types.size() > static_cast<std::size_t>(max_types))
                        {
                            cap = typeorder::truncate_by_rank(
                                type_table,
                                types,
                                static_cast<std::size_t>(max_types));
                            types = cap;
                            out.budget_exhausted = true;
                            slot.truncated_here = true;
                        }
                        // taint 传染：源槽不完整则拷贝结果同样不完整（#ret
                        // 经 此路径从被 return 的局部变量槽继承标记）。
                        slot.truncated_here |= slots[src].truncated_here;
                        const bool did = add_types(
                            slot,
                            types,
                            Confidence::Medium,
                            HintSource::LocalCopy,
                            "local_assignment_single");
                        changed |= did;
                        touched |= did;
                        ++work;
                    }
                    if (touched || (!taint_before && slot.truncated_here))
                    {
                        fan_out(i, Phase::kArgParam, i);
                    }
                }
                return {changed, work};
            }

            /**
             * @brief 实参 -> 形参阶段（含虚族扇投）。
             *
             * @return 本轮的变更标记与工作量。
             */
            [[nodiscard]]
            auto phase_param_fanout(int max_types) -> PhaseTally
            {
                for (std::size_t j = 0; j < sites.size(); ++j)
                {
                    due.param_fanout_due[j] |= due.param_fanout_next[j];
                    due.param_fanout_next[j] = 0;
                }
                bool         changed = false;
                std::int64_t work = 0;
                for (std::size_t j = 0; j < sites.size(); ++j)
                {
                    if (!due.param_fanout_due[j])
                    {
                        continue;
                    }
                    due.param_fanout_due[j] = 0;
                    for (const ArgFlow& f : site_args[j])
                    {
                        std::span<const std::int32_t> batch;
                        // 实际采用的槽源是否携带截断标记（传染用）。
                        bool source_tainted = false;
                        if (!arg_ids[j][f.arg].empty())
                        {
                            batch = arg_ids[j][f.arg];
                        }
                        else
                        {
                            if (f.arg_slot != NPOS)
                            {
                                batch = arena.view(
                                    slots[f.arg_slot].type_off,
                                    slots[f.arg_slot].type_len);
                                source_tainted =
                                    slots[f.arg_slot].truncated_here;
                            }
                            if (batch.empty() && f.ret_slot != NPOS)
                            {
                                batch = arena.view(
                                    slots[f.ret_slot].type_off,
                                    slots[f.ret_slot].type_len);
                                source_tainted =
                                    slots[f.ret_slot].truncated_here;
                            }
                        }
                        if (batch.empty())
                        {
                            continue;
                        }
                        bool                      types_truncated = false;
                        std::vector<std::int32_t> cap;
                        // 截断留字典序名次靠前的，挑完排回编号升序。
                        if (batch.size() > static_cast<std::size_t>(max_types))
                        {
                            cap = typeorder::truncate_by_rank(
                                type_table,
                                batch,
                                static_cast<std::size_t>(max_types));
                            batch = cap;
                            out.budget_exhausted = true;
                            types_truncated = true;
                        }
                        if (f.target == NPOS)
                        {
                            if (f.family_targets.empty())
                            {
                                continue;
                            }
                            // 虚族扇投投递（边构建见预解析段）：与直连
                            // 共享同一实参批（直收类型/实参变量槽/返回
                            // 槽三落点与截断、taint 传染同款），may 语
                            // 义 Low 档不提档（档位语义对齐
                            // param_flow_multiple 的多候选档）；批按各
                            // 目标槽的静态声明面裁剪（构建与缓存见
                            // family_face_of/family_clip_batch）——形
                            // 参声明类型是编译期硬约束，静态界面外的
                            // 类型对该 override 是不可能收到的假证
                            // 据，宁漏不投；面是闭包近似，全批面外
                            // 时整体不裁（对称守卫，防闭包缺边饿死真
                            // 决议）。全批不可解析的目标零投递（通道
                            // 在、证据不在——不置 fed 标记）。
                            // 多个目标槽逐个投递：第一次投递可能让 arena
                            // 扩容搬家，批若指向 arena 就悬空了，先拷成
                            // 稳定的一份再逐个裁剪投递。
                            if (f.family_targets.size() > 1)
                            {
                                fanout_batch.assign(batch.begin(), batch.end());
                                batch = fanout_batch;
                            }
                            for (const std::uint32_t dst : f.family_targets)
                            {
                                family_clip_batch(dst, batch, true);
                                if (family_clip_scratch.empty())
                                {
                                    continue;
                                }
                                slot_family_pf_fed[dst] = 1;
                                HintSlot&  dst_slot = slots[dst];
                                const bool taint_before =
                                    dst_slot.truncated_here;
                                dst_slot.truncated_here |=
                                    types_truncated || source_tainted;
                                const bool did = add_types(
                                    dst_slot,
                                    family_clip_scratch,
                                    Confidence::Low,
                                    HintSource::ParamFlow,
                                    "param_flow_family");
                                changed |= did;
                                ++work;
                                if (did
                                    || (!taint_before
                                        && dst_slot.truncated_here))
                                {
                                    fan_out(dst, Phase::kParamFanout, j);
                                }
                            }
                            continue;
                        }
                        // 截断与 taint 都落到目标形参槽：直收实参
                        // （site.arg_types）无槽载体，只能靠此截断点覆盖；
                        // 槽源实参按实际采用的源（caller 槽或返回槽）传染。
                        HintSlot&  target_slot = slots[f.target];
                        const bool taint_before = target_slot.truncated_here;
                        target_slot.truncated_here |=
                            types_truncated || source_tainted;
                        const Confidence  conf = batch.size() > 1
                                                     ? Confidence::Low
                                                     : Confidence::Medium;
                        const std::string reason = batch.size() > 1
                                                       ? "param_flow_multiple"
                                                       : "param_flow_single";
                        const bool        did = add_types(
                            target_slot,
                            batch,
                            conf,
                            HintSource::ParamFlow,
                            reason);
                        changed |= did;
                        ++work;
                        if (did
                            || (!taint_before && target_slot.truncated_here))
                        {
                            fan_out(f.target, Phase::kParamFanout, j);
                        }
                    }
                }
                return {changed, work};
            }

            /**
             * @brief 出参写回阶段。
             *
             * @return 本轮的变更标记与工作量。
             */
            [[nodiscard]]
            auto phase_writeback() -> PhaseTally
            {
                // 出参写回阶段：写回 ->
                // 调用方实参槽。写回槽内容（并集）回填给实参 槽：单类型
                // Medium（救活 0.7 档的证据来源），多类型由收尾 cap
                // Low。参数按值传指针仍同指向物，回填语义一致；递归自传
                // （f(p) 里再 f(p)）经 add_types 去重自然不动点。
                // 形参形状闸不在此重复：OutParamFlow 行本身就来自 `*pp =
                // e` 或壳 Set 写 穿，行存在即证明该形参被写穿。
                for (std::size_t j = 0; j < sites.size(); ++j)
                {
                    due.writeback_due[j] |= due.writeback_next[j];
                    due.writeback_next[j] = 0;
                }
                bool         changed = false;
                std::int64_t work = 0;
                for (std::size_t j = 0; j < sites.size(); ++j)
                {
                    if (!due.writeback_due[j])
                    {
                        continue;
                    }
                    due.writeback_due[j] = 0;
                    for (const WbEdge& wb : site_wb[j])
                    {
                        const HintSlot& src_slot = slots[wb.param];
                        if (src_slot.type_len == 0)
                        {
                            continue;
                        }
                        // 族并集批按实参槽静态声明面裁剪（构建与缓存见
                        // family_face_of/family_clip_batch）：巨族 may 集
                        // 里静态可证界外的类型不投递，防稀释唯一决议；
                        // 面是闭包近似，全批面外时整体不裁（对称守
                        // 卫，防闭包缺边饿死真决议）；全批不可解析则
                        // 本边零投递（通道在、证据不在——不置 fed 标记）。
                        std::span<const std::int32_t> batch =
                            arena.view(src_slot.type_off, src_slot.type_len);
                        if (wb.family)
                        {
                            family_clip_batch(wb.dst, batch, false);
                            if (family_clip_scratch.empty())
                            {
                                continue;
                            }
                            batch = family_clip_scratch;
                            slot_family_fed[wb.dst] = 1;
                        }
                        // 直接传源槽区段（免拷贝）：add_types 把 arena
                        // 内批换算 成下标形态，追加扩容后重取；dst==param
                        // 自回填时批区段 与现集区段重合，自并集新增数为 0
                        // 恒 no-op——与旧形态 "先拷贝 guard"等价且更省。
                        // 族并集边不升 Medium：直连行才是 0.7 档证据来
                        // 源，族并集是 may 超集，档位交决议端收敛护栏。
                        const bool taint_before = slots[wb.dst].truncated_here;
                        slots[wb.dst].truncated_here |= src_slot.truncated_here;
                        const bool did = add_types(
                            slots[wb.dst],
                            batch,
                            wb.family ? Confidence::Low : Confidence::Medium,
                            HintSource::OutParamFlow,
                            wb.family ? "out_param_family" : "out_param_flow");
                        changed |= did;
                        ++work;
                        if (did
                            || (!taint_before && slots[wb.dst].truncated_here))
                        {
                            fan_out(wb.dst, Phase::kWriteback, j);
                        }
                    }
                }
                return {changed, work};
            }

            /**
             * @brief 返回值 -> 调用点阶段。
             *
             * @return 本轮的变更标记与工作量。
             */
            [[nodiscard]]
            auto phase_return_flow() -> PhaseTally
            {
                for (std::size_t i = 0; i < slots.size(); ++i)
                {
                    due.return_flow_due[i] |= due.return_flow_next[i];
                    due.return_flow_next[i] = 0;
                }
                bool         changed = false;
                std::int64_t work = 0;
                for (std::size_t i = 0; i < slots.size(); ++i)
                {
                    if (!due.return_flow_due[i])
                    {
                        continue;
                    }
                    due.return_flow_due[i] = 0;
                    const std::size_t src = *c_src_of[i];
                    // 该路径不截断（全量直传），但源返回槽不完整时目标
                    // 槽同样不完整。
                    const bool taint_before = slots[i].truncated_here;
                    slots[i].truncated_here |= slots[src].truncated_here;
                    const bool did = add_types(
                        slots[i],
                        arena.view(slots[src].type_off, slots[src].type_len),
                        Confidence::Medium,
                        HintSource::ReturnFlow,
                        "return_flow");
                    changed |= did;
                    ++work;
                    if (did || (!taint_before && slots[i].truncated_here))
                    {
                        fan_out(i, Phase::kReturnFlow, i);
                    }
                }
                return {changed, work};
            }

            /**
             * @brief 类型集区段的分代压缩（轮与轮之间）。
             */
            void compact_arena()
            {
                // 分代压缩：追加写留下的死区段过半时重建 arena——每槽活区段
                // 经驻留追加到新仓（同集槽共享区段，压缩后体积 = distinct
                // 集合
                // 计），旧仓与旧驻留表整体作废。区段内容不变仅位置变，一切语
                // 义只读区段内容，压缩等价；压缩点在轮与轮之间，无存活区段视
                // 图引用 arena。
                std::size_t live = 0;
                for (const HintSlot& s : slots)
                {
                    live += s.type_len;
                }
                if (live * 2 < arena.buf.size())
                {
                    TypeArena compact;
                    compact.buf.reserve(arena.buf.size() / 2);
                    // 快照前缀原样保留：记录里的初始集与上一轮结果
                    // 区段都指向前缀，整理后引用不必改；前缀里的活
                    // 区段按记录重新登记，后续并集仍能复用它们。
                    compact.buf.assign(
                        arena.buf.begin(),
                        arena.buf.begin()
                            + static_cast<std::ptrdiff_t>(arena.pinned));
                    compact.pinned = arena.pinned;
                    for (HintSlot& s : slots)
                    {
                        if (s.rec.init_off >= arena.pinned)
                        {
                            const auto [off, len] = compact.append_dedup(
                                arena.view(s.rec.init_off, s.rec.init_len));
                            s.rec.init_off = off;
                            s.rec.init_len = len;
                        }
                        if (s.rec.warm_off >= arena.pinned)
                        {
                            const auto [off, len] = compact.append_dedup(
                                arena.view(s.rec.warm_off, s.rec.warm_len));
                            s.rec.warm_off = off;
                            s.rec.warm_len = len;
                        }
                        compact.register_segment(
                            s.rec.init_off,
                            s.rec.init_len);
                        compact.register_segment(
                            s.rec.warm_off,
                            s.rec.warm_len);
                        if (s.type_off < arena.pinned)
                        {
                            continue;
                        }
                        const auto [off, len] = compact.append_dedup(
                            arena.view(s.type_off, s.type_len));
                        s.type_off = off;
                        s.type_len = len;
                    }
                    arena = std::move(compact);
                }
            }

            /**
             * @brief semi-naive 脏队列不动点（Datalog semi-naive 求值同型）。
             *
             * @internal 四阶段（函数内别名 / 实参→形参 / 出参写回 /
             *           返回值→调用点）保持全扫版的轮内阶段顺序与扫描
             *           顺序，只跳过“自上次处理后输入无变化”的项；同轮同
             *           阶段的就地可见性用位置规则复刻。轮间做分代压缩。
             */
            void run_fixed_point()
            {
                // ---- semi-naive 脏队列（Datalog semi-naive 求值同型）：四阶段
                // （函数内别名 / 实参→形参 / 出参写回 /
                // 返回值→调用点）
                // 保持全扫版的轮内阶段顺序与扫描顺序，只跳过"自上次处理后输入
                // 无变化"的项——被跳过的访问是可证明的 no-op（批内容未变时
                // add_types 必 false、置信度只降不升）。同轮同阶段的就地可见性
                // 用位置规则复刻：变更扇出落在当前扫描位之后的项本轮处理、之前
                // 的下一轮处理，与全扫版逐槽逐站点的串行语义等价。 ----
                constexpr int          MAX_TYPES = 32;
                constexpr int          MAX_ROUNDS = 256;
                constexpr std::int64_t MAX_WORK = 2'000'000;
                std::int64_t           work = 0;
                auto t_return_flow_0 = std::chrono::steady_clock::now();
                init_due_queues();
                out.incremental = incr_applied;
                for (int round = 0; round < MAX_ROUNDS; ++round)
                {
                    ++out.rounds;
                    bool changed = false;
                    // 上一轮返回值→调用点阶段尾段（含循环退出判定前的收尾扫描）
                    // 在此累计。
                    out.return_flow_us +=
                        std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - t_return_flow_0)
                            .count();
                    const auto t_arg_param_0 = std::chrono::steady_clock::now();
                    const PhaseTally arg_param = phase_arg_param(MAX_TYPES);
                    changed |= arg_param.changed;
                    work += arg_param.work;
                    out.arg_param_us +=
                        std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - t_arg_param_0)
                            .count();
                    const auto t_param_fanout_0 =
                        std::chrono::steady_clock::now();
                    const PhaseTally param_fanout =
                        phase_param_fanout(MAX_TYPES);
                    changed |= param_fanout.changed;
                    work += param_fanout.work;
                    out.param_fanout_us +=
                        std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - t_param_fanout_0)
                            .count();
                    const auto t_writeback_0 = std::chrono::steady_clock::now();
                    const PhaseTally writeback = phase_writeback();
                    changed |= writeback.changed;
                    work += writeback.work;
                    out.writeback_us +=
                        std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - t_writeback_0)
                            .count();
                    t_return_flow_0 = std::chrono::steady_clock::now();
                    const PhaseTally return_flow = phase_return_flow();
                    changed |= return_flow.changed;
                    work += return_flow.work;
                    out.work_items = work;
                    compact_arena();
                    if (!changed)
                    {
                        break;
                    }
                    if (work > MAX_WORK)
                    {
                        out.budget_exhausted = true;
                        break;
                    }
                    if (round + 1 == MAX_ROUNDS)
                    {
                        out.budget_exhausted = true;
                    }
                }
                out.return_flow_us +=
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - t_return_flow_0)
                        .count();
            }
        };
    } // namespace propagate_detail

} // namespace cg::analysis
