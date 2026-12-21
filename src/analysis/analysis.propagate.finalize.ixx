/**
 * @module cg.analysis.propagate.finalize
 *
 * @brief 类型集传播上下文继承链的收尾层：类 RunCtxFinalize 放槽终态物化
 *        （置信度收口与回写载荷列）与站点终态（五桶分类、接收者动态
 *        类型、增量受影响掩码）。
 *
 * @internal 继承 cg.analysis.propagate.fixedpoint；只被 run 调用，经继承链
 *           调用站点层与类型表层的成员函数。
 */
export module cg.analysis.propagate.finalize;

import std;
import cg.util;
import cg.db.typeset;
import cg.analysis.model;
import cg.analysis.snapshot;
import cg.analysis.propagate.model;
import cg.analysis.propagate.slots;
import cg.analysis.propagate.fixedpoint;

export namespace cg::analysis
{

    namespace propagate_detail
    {

        /**
         * @brief 类型集传播上下文的收尾层：槽终态物化与站点终态。
         */
        struct RunCtxFinalize : public RunCtxFixedpoint
        {
            using RunCtxFixedpoint::RunCtxFixedpoint;

            /**
             * @brief 槽终态物化：置信度收口（多候选 cap low/无类型 fallback）
             *        与 PropagatedHint 写回的各载荷列。
             */
            void finalize_hints()
            {
                // 转型声称填充：接收者指针来源未知的
                // reinterpret_cast/static_cast/C 样式转型，其目标类型是程序
                // 员的类型声称，直接接受为槽的类型证据——但仅当传播终态该槽
                // 动态集为空（工厂/直连/入参扇投等更强证据在场时声称弃用，
                // 有证据站点行为不变）。缓冲面已在装载期展开为声称面 ∪ 派生
                // 闭包；此处经 oracle 过滤后，界外根键（符号域解析失败，入
                // 动态集只会制造 key miss 阻断收敛）剔除再入集。填充不建传
                // 播边（声称只在槽本位生效），槽标签如实改写为声称来源
                // （reason=cast_target）；多声称并集多候选时由既有 cap-to-low
                // 纪律接管。
                for (std::size_t i = 0; i < slots.size(); ++i)
                {
                    if (slot_cast_claims.empty() || slot_cast_claims[i].empty()
                        || slots[i].type_len != 0)
                    {
                        continue;
                    }
                    TypeHintRec probe;
                    probe.owner_key = slots[i].owner_key;
                    probe.var_name = slots[i].var_name;
                    probe.type_keys = slot_cast_claims[i];
                    probe.static_types =
                        type_table.texts_sorted(static_ids_of(slots[i]));
                    probe.source = HintSource::CastTarget;
                    probe.confidence = Confidence::Low;
                    std::vector<std::string> claimed = oracle.points_to(probe);
                    std::erase_if(
                        claimed,
                        [this](const std::string& t)
                        { return !lookup.by_key(t).has_value(); });
                    if (claimed.empty())
                    {
                        continue;
                    }
                    const std::vector<cg::db::TypeId> ids =
                        ids_of_texts(claimed);
                    if (add_types(
                            slots[i],
                            ids,
                            Confidence::Low,
                            HintSource::CastTarget,
                            source_name(HintSource::CastTarget)))
                    {
                        // 类型集全部来自声称：标签与置信如实归位（别名行
                        // 的 Medium 空流不构成证据，不得顶替声称披露）。
                        slots[i].confidence = Confidence::Low;
                        slots[i].source = HintSource::CastTarget;
                        slots[i].reason = text.add(
                            std::string_view{
                                source_name(HintSource::CastTarget)});
                    }
                }
                // 每个槽的最终置信度：多候选一律 cap 到 low；无类型 =
                // fallback。
                for (std::size_t i = 0; i < slots.size(); ++i)
                {
                    HintSlot& slot = slots[i];
                    if (slot_family_fed[i] != 0)
                    {
                        ++family_wb_fed_slots;
                    }
                    if (slot_family_pf_fed[i] != 0)
                    {
                        ++family_pf_fed_slots;
                    }
                    if (slot.type_len == 0)
                    {
                        slot.confidence = Confidence::Fallback;
                    }
                    else if (slot.type_len > 1)
                    {
                        slot.confidence = Confidence::Low;
                    }
                    if (slot_family_fed[i] != 0
                        && slot.reason.find("out_param_family")
                               == std::string_view::npos)
                    {
                        // 族并集投递的披露后缀（槽标签档位语义不动）：类型构
                        // 成里有族并集来源时在 reason 记名，空槽直赋避免前导
                        // 分号。
                        slot.reason = text.add(
                            slot.reason.empty()
                                ? std::string{"out_param_family"}
                                : std::string{slot.reason}
                                      + ";out_param_family");
                    }
                    if (slot_family_pf_fed[i] != 0
                        && slot.reason.find("param_flow_family")
                               == std::string_view::npos)
                    {
                        // 入参族扇投的披露后缀（与出参族并集分记）：类型构
                        // 成里有扇投来源时在 reason 记名，语义同上。
                        slot.reason = text.add(
                            slot.reason.empty()
                                ? std::string{"param_flow_family"}
                                : std::string{slot.reason}
                                      + ";param_flow_family");
                    }
                    PropagatedHint h;
                    h.owner_key = slot.owner_key;
                    h.var_name = slot.var_name;
                    h.id = slot_id_of(slot);
                    const std::span<const std::int32_t> seg =
                        arena.view(slot.type_off, slot.type_len);
                    h.type_ids.assign(seg.begin(), seg.end());
                    h.types = type_table.texts_sorted(h.type_ids);
                    h.from_warm = incr_applied && !slot_in_closure[i];
                    h.static_types =
                        type_table.texts_sorted(static_ids_of(slot));
                    h.confidence = slot.confidence;
                    h.source = slot.source;
                    h.reason = slot.reason;
                    h.truncated_here = slot.truncated_here;
                    h.alias_src = slot_id_of(l1_src_of[i]);
                    h.ret_src = slot_id_of(c_src_of[i]);
                    // 写回比较的基准：槽记录里的上一轮结果（只读）。逐列相
                    // 等即可免写；没有上一轮结果的槽恒为假。
                    h.unchanged =
                        slot.has_warm
                        && std::ranges::equal(
                            seg,
                            arena.view(slot.rec.warm_off, slot.rec.warm_len))
                        && slot.rec.warm_conf
                               == static_cast<int>(slot.confidence)
                        && slot.rec.warm_src == static_cast<int>(slot.source)
                        && text.at(slot.rec.wreason_off, slot.rec.wreason_len)
                               == slot.reason
                        && ((slot.rec.warm_flags & snap::warm_flags::truncated)
                            != 0)
                               == slot.truncated_here
                        && slot.rec.alias_id() == h.alias_src
                        && slot.rec.ret_id() == h.ret_src;
                    out.hints.push_back(std::move(h));
                }
                // 快照路径：被剔除且没被行流重建的记录就是消失的槽。
                if (plan != nullptr && plan->warm_from_snap)
                {
                    plan->snap_vanished.reserve(dropped_by_id.size());
                    for (const auto& [id, idx] : dropped_by_id)
                    {
                        (void)idx;
                        plan->snap_vanished.push_back(id);
                    }
                }
            }

            /**
             * @brief 站点终态：五桶分类/接收者动态类型解析/增量受影响掩码。
             *
             * @internal 掩码按 (caller, file, line) 三元组扩张（边删除以三
             *           元组为键，同行多站点必须一起重解析）。
             */
            void finalize_sites()
            {
                // 增量受影响站点（dispatch 掩码）：脏/扇入/源漂移站点 +
                // 接收者槽 在闭包内的站点；按 (caller, file, line)
                // 三元组扩张——边删除以三 元组为键，同行多站点必须一起重解析。
                std::vector<char> affected(sites.size(), 0);
                for (std::size_t j = 0; j < sites.size(); ++j)
                {
                    if (!incr_applied)
                    {
                        affected[j] = 1;
                        continue;
                    }
                    if (site_due[j])
                    {
                        affected[j] = 1;
                    }
                }

                for (std::size_t j = 0; j < sites.size(); ++j)
                {
                    PropagatedSite& site = sites[j];
                    // 站点五桶分类（附加视图，消费方与桶序等价性见
                    // PropagationState::site_buckets）：判据经 classify_site
                    // 单点， 与 dispatch 的现场分桶兜底同源，桶内下标升序。
                    out.site_buckets[classify_site(site)].push_back(
                        static_cast<std::uint32_t>(j));
                    site.evidence = Confidence::Fallback;
                    HintSource receiver_source = HintSource::Declared;
                    if (!site.receiver_name.empty())
                    {
                        std::optional<std::size_t> src;
                        // obj.field：字段线索以声明该字段的记录为所有者。
                        if (!site.receiver_owner_key.empty())
                        {
                            src = find_slot(
                                site.receiver_owner_key,
                                site.receiver_name);
                        }
                        if (!src.has_value())
                        {
                            src =
                                find_slot(site.caller_key, site.receiver_name);
                        }
                        // this->field：字段线索以记录为所有者。
                        if (!src.has_value() && site.receiver_is_this
                            && !site.caller_owner_key.empty())
                        {
                            src = find_slot(
                                site.caller_owner_key,
                                site.receiver_name);
                        }
                        if (src.has_value())
                        {
                            const std::span<const std::int32_t> seg =
                                arena.view(
                                    slots[*src].type_off,
                                    slots[*src].type_len);
                            site.dynamic_types = type_table.texts_sorted(seg);
                            site.evidence = slots[*src].confidence;
                            site.reason = slots[*src].reason;
                            receiver_source = slots[*src].source;
                            site.slot_type_truncated =
                                slots[*src].truncated_here;
                            if (incr_applied && slot_in_closure[*src])
                            {
                                affected[j] = 1; // 接收者槽在脏闭包内
                            }
                        }
                    }
                    if (site.dynamic_types.size() > 1)
                    {
                        // 多类型槽按来源给出具体原因，绝不一律写成
                        // param_flow_multiple。
                        site.evidence = Confidence::Low;
                        site.reason =
                            multiple_reason(receiver_source, site.reason);
                    }
                    out.sites.push_back(std::move(site));
                }
                if (incr_applied)
                {
                    // (caller, file, line)
                    // 三元组扩张：边删除按三元组整组清空，同行
                    // 的未受影响站点必须一并重解析以重发自己的边。
                    cg::util::StringMap<std::vector<std::size_t>> by_triple;
                    by_triple.reserve(sites.size() * 2);
                    for (std::size_t j = 0; j < sites.size(); ++j)
                    {
                        by_triple[std::format(
                                      "{}\x1f{}\x1f{}",
                                      sites[j].caller_key,
                                      sites[j].file_id,
                                      sites[j].line)]
                            .push_back(j);
                    }
                    std::vector<std::size_t> pending;
                    for (std::size_t j = 0; j < sites.size(); ++j)
                    {
                        if (affected[j])
                        {
                            pending.push_back(j);
                        }
                    }
                    for (const std::size_t j : pending)
                    {
                        for (const std::size_t sibling : by_triple[std::format(
                                 "{}\x1f{}\x1f{}",
                                 sites[j].caller_key,
                                 sites[j].file_id,
                                 sites[j].line)])
                        {
                            affected[sibling] = 1;
                        }
                    }
                    out.site_affected = std::move(affected);
                }
                out.source_sites = std::move(site_rows);
            }
        };
    } // namespace propagate_detail

} // namespace cg::analysis
