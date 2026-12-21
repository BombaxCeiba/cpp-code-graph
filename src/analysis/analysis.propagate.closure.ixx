/**
 * @module cg.analysis.propagate.closure
 *
 * @brief 类型集传播上下文继承链的闭包层：类 RunCtxClosure 放增量路径的
 *        种子构造、脏闭包搜索与闭包外槽的上一轮结果回填。
 *
 * @internal 继承 cg.analysis.propagate.edges；只被 run 调用，经继承链调用
 *           链头的小函数。
 */
export module cg.analysis.propagate.closure;

import std;
import cg.util;
import cg.db.schema;
import cg.analysis.model;
import cg.analysis.snapshot;
import cg.analysis.propagate.model;
import cg.analysis.propagate.slots;
import cg.analysis.propagate.edges;

export namespace cg::analysis
{

    namespace propagate_detail
    {

        /**
         * @brief 类型集传播上下文的闭包层：增量种子构造、脏闭包与 warm 回填。
         */
        struct RunCtxClosure : public RunCtxEdges
        {
            using RunCtxEdges::RunCtxEdges;

            /**
             * @brief 增量闭包各段之间传递的中间量：三档种子计数、被删符号
             *        名集、站点解析翻转标记。
             *
             * @internal 只在 build_incremental_closure 一次调用期间存活：
             *           种子段装填与累加，分类段、闭包段读取；不落成上下文
             *           的数据成员，批与批之间不残留。
             */
            struct ClosureSeeds
            {
                /** @brief 行或属主在脏文件的槽数。 */
                std::size_t n_r1 = 0;
                /** @brief 被删行下游的槽数（捕获的旧槽键、旧被调用者的槽）。 */
                std::size_t n_r4 = 0;
                /** @brief 死边有删除根源、或源槽编号漂移的槽数。 */
                std::size_t n_r5 = 0;
                /** @brief 被删符号的非限定名集（`fn` 消费者的保守匹配面）。 */
                cg::util::StringViewSet doomed_name_set;
                /** @brief 站点解析翻转标记（本次解析键与行内旧键不同；
                 *        与站点下标对齐）。 */
                std::vector<char> site_flip;
            };

            /** @brief 把槽标进脏闭包（种子）。 */
            void seed_slot(std::size_t i) { slot_in_closure[i] = 1; }

            /** @brief 脏闭包搜索：槽不在闭包里就并进去并入队（已在闭包
             *        里则不动）。 */
            void visit_slot(std::uint32_t d)
            {
                if (!slot_in_closure[d])
                {
                    slot_in_closure[d] = 1;
                    ++closure_visited;
                    closure_bfs.emplace_back(false, d);
                }
            }

            /**
             * @brief 脏闭包搜索：站点入队。
             *
             * @internal 站点还没 due 时置 due，propagates 为真就标成要展
             *           开目标的一类并入队；已经 due 的站点被升级成要展
             *           开的一类时补入队，以便展开它的目标。
             */
            void visit_site(std::uint32_t j, bool propagates)
            {
                if (!site_due[j])
                {
                    site_due[j] = 1;
                    if (propagates)
                    {
                        site_propagates[j] = 1;
                    }
                    ++closure_visited;
                    closure_bfs.emplace_back(true, j);
                }
                else if (propagates && !site_propagates[j])
                {
                    site_propagates[j] = 1;
                    closure_bfs.emplace_back(true, j);
                }
            }

            /**
             * @brief 增量种子判定：一对（属主键，变量名）是否有"删除根源"。
             *
             * @internal 属主在被删符号键集或旧被调用者键集里，或者这一对
             *           命中被删行涉及的旧槽集。保守集：源槽/源符号的消失
             *           有删除根源（被删符号键或名、被删行捕获）——历史投
             *           递可能只送了重复类型却降过置信度/改写过原因，不能
             *           用"类型集相等"证明无害，必须种子。
             */
            [[nodiscard]]
            bool doomed_pair(std::string_view owner, std::string_view var)
            {
                if (seed_doomed_keys.contains(owner)
                    || seed_prev_callees.contains(owner))
                {
                    return true;
                }
                const auto oid = canon_of_key(owner);
                const auto vit = var_of.find(var);
                return oid.has_value() && vit != var_of.end()
                       && prev_slot_set.contains(SlotKey{*oid, vit->second});
            }

            /**
             * @brief 装填增量种子的输入集合：旧被调用者键、旧槽键（换算成内存
             *         键）、被删键与被删名。
             */
            void load_seed_sets(ClosureSeeds& seeds)
            {
                if (plan->prev_callee_keys != nullptr)
                {
                    seed_prev_callees.insert(
                        plan->prev_callee_keys->begin(),
                        plan->prev_callee_keys->end());
                }
                // 旧槽键集合走整数键：旧槽键是稳定编号（属主的唯一键
                // 编号加变量名编号），属主按编号换成规范符号行号，变量
                // 名编号就是内存里的变量名编号。属主解析失败的旧键直
                // 接丢弃——失败意味着该宿主已无任何存活槽；变量名不在
                // var 域的旧键拼出来的键对任何槽键恒不等（与字符串形态
                // "拼出来也永不等于任何槽键"同义）。
                if (plan->prev_slots != nullptr)
                {
                    for (const cg::db::SlotId& old : *plan->prev_slots)
                    {
                        const auto oid = canon_of_key_id.find(old.owner);
                        if (oid != canon_of_key_id.end())
                        {
                            prev_slot_set.insert(SlotKey{oid->second, old.var});
                        }
                    }
                }
                if (plan->doomed_keys != nullptr)
                {
                    seed_doomed_keys.insert(
                        plan->doomed_keys->begin(),
                        plan->doomed_keys->end());
                }
                if (plan->doomed_names != nullptr)
                {
                    seeds.doomed_name_set.insert(
                        plan->doomed_names->begin(),
                        plan->doomed_names->end());
                }
            }

            /**
             * @brief 死边（别名源或返回源槽消失）是否有删除根源：属主在被删符号
             *         键集或旧被调用者键集里，或这一对命中被删行涉及的旧槽集，
             *         或源符号在脏文件。
             */
            [[nodiscard]]
            bool dead_edge_doomed(
                const HintSlot&     slot,
                std::size_t         i,
                const ClosureSeeds& seeds)
            {
                // 死边判定用
                // rel：槽级别名（单值）优先，否则行级死边
                // （写回/壳字段写行的 related_var
                // 解析失败——多源口径
                // 下槽级可能活着而某条行级边已死，删失传播按那条
                // rel 判 D 根源）。
                const std::string_view alias_rel = !slot.related_var.empty()
                                                       ? slot.related_var
                                                       : row_alias_dead_rel[i];
                const bool             dead_alias =
                    (!slot.related_var.empty() && !l1_src_of[i].has_value())
                    || (slot.related_var.empty()
                        && !row_alias_dead_rel[i].empty());
                const bool dead_ret =
                    !slot.related_key.empty() && !c_src_of[i].has_value();
                if (dead_alias || dead_ret)
                {
                    bool d_rooted = false;
                    if (dead_ret)
                    {
                        if (slot.related_key.starts_with("@fn|"))
                        {
                            const MethodRef ref =
                                decode_method_ref(slot.related_key);
                            d_rooted = seeds.doomed_name_set.contains(
                                std::string_view{ref.name});
                            if (!d_rooted)
                            {
                                Confidence conf = Confidence::Fallback;
                                if (const auto id = lookup.resolve(ref, conf);
                                    id.has_value())
                                {
                                    if (const auto ff = lookup.file_of(*id);
                                        ff.has_value()
                                        && dirty_fids.contains(*ff))
                                    {
                                        d_rooted = true;
                                    }
                                }
                            }
                        }
                        else
                        {
                            d_rooted = seed_doomed_keys.contains(
                                           std::string_view{slot.related_key})
                                       || seed_prev_callees.contains(
                                           std::string_view{slot.related_key});
                            if (!d_rooted)
                            {
                                if (const auto id =
                                        lookup.by_key(slot.related_key);
                                    id.has_value())
                                {
                                    if (const auto ff = lookup.file_of(*id);
                                        ff.has_value()
                                        && dirty_fids.contains(*ff))
                                    {
                                        d_rooted = true;
                                    }
                                }
                            }
                        }
                    }
                    else if (alias_rel.starts_with(field_slot_prefix))
                    {
                        const auto fld = decode_field_slot(alias_rel);
                        if (fld.has_value())
                        {
                            d_rooted = doomed_pair(fld->first, fld->second);
                            if (!d_rooted)
                            {
                                if (const auto id = lookup.by_key(fld->first);
                                    id.has_value())
                                {
                                    if (const auto ff = lookup.file_of(*id);
                                        ff.has_value()
                                        && dirty_fids.contains(*ff))
                                    {
                                        d_rooted = true;
                                    }
                                }
                            }
                        }
                    }
                    else if (alias_rel.starts_with(container_elem_slot_prefix))
                    {
                        const auto elem = decode_container_elem_slot(alias_rel);
                        if (elem.has_value())
                        {
                            d_rooted = doomed_pair(
                                elem->first.empty()
                                    ? std::string_view{slot.owner_key}
                                    : std::string_view{elem->first},
                                elem->second);
                        }
                    }
                    else if (alias_rel.starts_with(fn_var_slot_prefix))
                    {
                        // @fnv 别名源的 D
                        // 根源（写函数被删/其行被
                        // 捕获/写函数在脏文件）——与 @fld
                        // 分支同构，解码
                        // 经前缀槽单点（边界语义统一）。
                        if (const auto fn_var = decode_fn_var_slot(alias_rel);
                            fn_var.has_value())
                        {
                            const std::string_view fkey = fn_var->first;
                            d_rooted = seed_doomed_keys.contains(fkey)
                                       || seed_prev_callees.contains(fkey)
                                       || doomed_pair(fkey, fn_var->second);
                            if (!d_rooted)
                            {
                                if (const auto id = lookup.by_key(fkey);
                                    id.has_value())
                                {
                                    if (const auto ff = lookup.file_of(*id);
                                        ff.has_value()
                                        && dirty_fids.contains(*ff))
                                    {
                                        d_rooted = true;
                                    }
                                }
                            }
                        }
                    }
                    return d_rooted;
                }
                return false;
            }

            /**
             * @brief 槽种子循环（非脏槽必须有 warm
             * 行，否则不可重建）：行或属主在脏
             *         文件、被删行下游、死边有删除根源、源槽漂移的槽进闭包。
             */
            void seed_slots(ClosureSeeds& seeds)
            {
                // 槽种子 + 覆盖检查（非脏槽必须有 warm 行，否则不可重建）。
                for (std::size_t i = 0; i < slots.size() && !plan->degraded;
                     ++i)
                {
                    const HintSlot&      slot = slots[i];
                    const cg::db::SlotId key = slot_id_of(slot);
                    bool                 seeded = false;
                    // 行在脏文件，或 owner
                    // 符号在脏文件（重写即输入变化）。
                    if (slot_row_dirty[i])
                    {
                        seeded = true;
                        ++seeds.n_r1;
                    }
                    else if (
                        const auto oid = lookup.by_key(slot.owner_key);
                        oid.has_value())
                    {
                        if (const auto of = lookup.file_of(*oid);
                            of.has_value() && dirty_fids.contains(*of))
                        {
                            seeded = true;
                            ++seeds.n_r1;
                        }
                    }
                    // 被删行下游（捕获的旧槽键 / 旧被调用者的全部槽）。
                    if (!seeded
                        && (prev_slot_set.contains(slot_key_of(slot))
                            || seed_prev_callees.contains(
                                std::string_view{slot.owner_key})))
                    {
                        seeded = true;
                        ++seeds.n_r4;
                    }
                    // 旧边见证。死边（别名/返回源槽消失）只看 D 根源——
                    // 源符号/源行干净（槽本就不存在：外部函数、值返回函数无
                    // #ret 槽、从未有证据的字段）=
                    // 两次运行同样死，从未投递， 出局；源在
                    // D（被删符号键/名、被删行捕获、脏文件重写后
                    // 槽可能消失）=
                    // 边曾可能投递过类型或降过置信度，保守种子。 src
                    // 键漂移（含无源变有源）无法便宜证明无害，恒为种子。
                    if (!seeded)
                    {
                        if (dead_edge_doomed(slot, i, seeds))
                        {
                            seeded = true;
                            ++seeds.n_r5;
                        }
                    }
                    if (!seeded)
                    {
                        if (!slots[i].has_warm)
                        {
                            if (!slot_row_dirty[i])
                            {
                                plan->degraded = true; // 覆盖缺口：整体降级
                                plan->degrade_reason = std::format(
                                    "warm-coverage:{}\x1f{}",
                                    key.owner,
                                    key.var);
                            }
                            seeded = true; // 新槽（行必在 D）：按种子重算
                        }
                        else
                        {
                            // 源槽漂移检查：上次运行记下的源槽编号与这次
                            // 解析出的源槽编号比较（全 0 表示没有源）。
                            const snap::SlotRec& rec = slots[i].rec;
                            if (rec.alias_id() != slot_id_of(l1_src_of[i])
                                || rec.ret_id() != slot_id_of(c_src_of[i]))
                            {
                                seeded = true;
                                ++seeds.n_r5;
                            }
                        }
                    }
                    // 层级变化：out_param_this 的派生闭包在装载期按 extends
                    // 展开。
                    if (!seeded && plan->hierarchy_changed
                        && slots[i].derived_seed())
                    {
                        seeded = true;
                    }
                    if (seeded)
                    {
                        seed_slot(i);
                    }
                }
            }

            /**
             * @brief 站点分类：输入变化的站点（类
             * A）展开目标进闭包；仅复位槽的再供料 站点（类 B）只处理不展开。
             */
            void classify_sites(ClosureSeeds& seeds)
            {
                // 站点分类（输入变化 = 类 A，闭包内传播；仅复位槽的再供料 =
                // 类 B，due
                // 但不传播——馈料站点的其余目标输入未变，处理是可证 明
                // no-op，不并入闭包，否则热点形参槽的反向可达把闭包炸成整
                // 个调用图）：
                // - 类 A：行在脏文件 / 解析翻转（本次解析键 ≠
                // 行内旧键文本——
                //   callee_key 无 FK，被调用者删除也存活，跨文件扇入
                //   形态同样覆盖） / 实参源漂移（@fld 字段槽或 @fn
                //   返回槽解析失败 = 旧边消失）。
                site_propagates.assign(sites.size(), 0);
                seeds.site_flip.assign(sites.size(), 0);
                for (std::size_t j = 0; j < sites.size(); ++j)
                {
                    if (site_row_dirty[j])
                    {
                        site_due[j] = 1;
                        site_propagates[j] = 1;
                        continue;
                    }
                    const PropagatedSite& site = sites[j];
                    if (!site_row_callee_key[j].empty()
                        && site.callee_key != site_row_callee_key[j])
                    {
                        seeds.site_flip[j] = 1; // 解析翻转：新旧目标都要进闭包
                    }
                    if (seeds.site_flip[j])
                    {
                        site_due[j] = 1;
                        site_propagates[j] = 1;
                    }
                    for (const ArgFlow& f : site_args[j])
                    {
                        if (f.arg < site.arg_vars.size()
                            && site.arg_vars[f.arg].starts_with(
                                field_slot_prefix)
                            && f.arg_slot == NPOS)
                        {
                            // @fld 实参：字段槽消失须有 D
                            // 根源（被删记录/被删行）
                            // 才是漂移；从未有过槽的字段（值语义，无证据行）是
                            // 常态，不是漂移。
                            const auto fld =
                                decode_field_slot(site.arg_vars[f.arg]);
                            if (fld.has_value()
                                && doomed_pair(fld->first, fld->second))
                            {
                                site_due[j] = 1;
                                site_propagates[j] = 1;
                                break;
                            }
                        }
                        if (f.arg < site.arg_call_keys.size()
                            && !site.arg_call_keys[f.arg].empty()
                            && f.ret_slot == NPOS)
                        {
                            // @fn
                            // 实参：被调用函数返回槽缺失分两类——值返回函数
                            // 从无 #ret 槽（常态，非漂移）与曾有后消失（D
                            // 根源： 被删函数名命中 / 其 #ret 行被捕获 /
                            // 函数在脏文件）。
                            const MethodRef ref =
                                decode_method_ref(site.arg_call_keys[f.arg]);
                            bool vanished = seeds.doomed_name_set.contains(
                                std::string_view{ref.name});
                            if (!vanished)
                            {
                                Confidence conf = Confidence::Fallback;
                                if (const auto id = lookup.resolve(ref, conf);
                                    id.has_value())
                                {
                                    // "#ret 曾存在"判定走整数键（宿主规范
                                    // id × 返回槽域
                                    // id），与键串拼接形态同义。
                                    const auto cit = canon_of_id.find(*id);
                                    vanished =
                                        cit != canon_of_id.end()
                                        && prev_slot_set.contains(
                                            SlotKey{cit->second, ret_var_id});
                                    if (!vanished)
                                    {
                                        if (const auto ff = lookup.file_of(*id);
                                            ff.has_value()
                                            && dirty_fids.contains(*ff))
                                        {
                                            vanished = true;
                                        }
                                    }
                                }
                            }
                            if (vanished)
                            {
                                site_due[j] = 1;
                                site_propagates[j] = 1;
                                break;
                            }
                        }
                    }
                }
            }

            /**
             * @brief 站点驱动的槽种子：类 A
             * 站点的实参槽与形参落点、写回目标、翻转
             *         旧被调用者（仍存活）的全部槽。
             */
            void seed_site_targets(const ClosureSeeds& seeds)
            {
                // 站点驱动的槽种子：类 A
                // 站点的实参槽与形参落点、写回目标、翻
                // 转旧被调用者（仍存活）的全部槽。
                for (std::size_t j = 0; j < sites.size() && !plan->degraded;
                     ++j)
                {
                    if (!site_due[j] || !site_propagates[j])
                    {
                        continue;
                    }
                    for (const ArgFlow& f : site_args[j])
                    {
                        if (f.target != NPOS)
                        {
                            seed_slot(f.target);
                        }
                        for (const std::uint32_t dst : f.family_targets)
                        {
                            seed_slot(dst);
                        }
                        if (f.arg_slot != NPOS)
                        {
                            seed_slot(f.arg_slot);
                        }
                    }
                    for (const WbEdge& wb : site_wb[j])
                    {
                        seed_slot(wb.dst);
                    }
                    if (seeds.site_flip[j] && !site_row_callee_key[j].empty())
                    {
                        if (const auto it =
                                slots_of_owner.find(site_row_callee_key[j]);
                            it != slots_of_owner.end())
                        {
                            for (const std::uint32_t i : it->second)
                            {
                                seed_slot(i);
                            }
                        }
                    }
                }
            }

            /**
             * @brief
             * 闭包广度优先搜索（槽/站点交替出队，馈料站点不展开），预算超限
             *         降级全量。
             */
            void expand_closure(const ClosureSeeds& seeds)
            {
                // 闭包
                // BFS（槽/站点交替出队；馈料站点不展开），预算超限降级全量。

                // bfs 条目：(槽, 下标) / (站点, 下标)；site_propagates
                // 区分 类 A（展开目标）与类 B（只处理，不展开）。
                closure_bfs.clear();
                closure_visited = 0;
                for (std::size_t i = 0; i < slots.size(); ++i)
                {
                    if (slot_in_closure[i])
                    {
                        closure_bfs.emplace_back(false, i);
                        ++closure_visited;
                    }
                }
                for (std::size_t j = 0; j < sites.size(); ++j)
                {
                    if (site_due[j])
                    {
                        closure_bfs.emplace_back(true, j);
                        ++closure_visited;
                    }
                }
                std::size_t qi = 0;
                while (qi < closure_bfs.size())
                {
                    if (closure_visited > plan->closure_budget)
                    {
                        plan->degraded = true;
                        std::size_t seed_slots = 0;
                        std::size_t due_a = 0;
                        for (std::size_t i = 0; i < slots.size(); ++i)
                        {
                            seed_slots += slot_in_closure[i];
                        }
                        for (std::size_t k = 0; k < sites.size(); ++k)
                        {
                            due_a += site_due[k] && site_propagates[k];
                        }
                        plan->degrade_reason = std::format(
                            "closure-budget visited={} seeds={} classA={} "
                            "r1={} r4={} r5={}",
                            closure_visited,
                            seed_slots,
                            due_a,
                            seeds.n_r1,
                            seeds.n_r4,
                            seeds.n_r5);
                        break;
                    }
                    const auto [is_site, idx] = closure_bfs[qi++];
                    if (is_site)
                    {
                        if (!site_propagates[idx])
                        {
                            continue; // 类 B 馈料站点：再供料，不传播
                        }
                        for (const ArgFlow& f : site_args[idx])
                        {
                            if (f.target != NPOS)
                            {
                                visit_slot(f.target);
                            }
                            for (const std::uint32_t dst : f.family_targets)
                            {
                                visit_slot(dst);
                            }
                        }
                        for (const WbEdge& wb : site_wb[idx])
                        {
                            visit_slot(wb.dst);
                        }
                    }
                    else
                    {
                        for (const std::uint32_t d : l1_deps[idx])
                        {
                            visit_slot(d);
                        }
                        for (const std::uint32_t d : c_consumers[idx])
                        {
                            visit_slot(d);
                        }
                        for (const std::uint32_t j : a_src_sites[idx])
                        {
                            visit_site(j, true);
                        }
                        for (const std::uint32_t j : b_param_sites[idx])
                        {
                            visit_site(j, true);
                        }
                        for (const std::uint32_t j : a_target_sites[idx])
                        {
                            visit_site(j, false);
                        }
                    }
                }
            }

            /**
             * @brief
             * 覆盖复核与闭包外槽的上一轮结果回填（先校验后改写，任何降级决不
             *         发生在已改写之后）。
             */
            void backfill_warm_outside_closure()
            {
                // 回填分两遍：先校验后改写——任何降级决不发生在已改写
                // 之后（全量模式绝不能带着 warm 残值跑：add_types
                // 只增，
                // 高于初始值的起点会固定在错误上界）。种子循环已对未
                // 种子槽做过同一校验，这里按闭包终态复核。
                bool covered = true;
                for (std::size_t i = 0; i < slots.size(); ++i)
                {
                    if (!slot_in_closure[i] && !slots[i].has_warm)
                    {
                        covered = false;
                        break;
                    }
                }
                if (!covered)
                {
                    plan->degraded = true;
                    plan->degrade_reason = "apply-coverage";
                }
                else
                {
                    // 闭包外槽：本轮值直接取记录里的上一轮结果（只
                    // 读，记录本身不动）。
                    for (std::size_t i = 0; i < slots.size(); ++i)
                    {
                        if (slot_in_closure[i] || !slots[i].has_warm)
                        {
                            continue;
                        }
                        HintSlot&            slot = slots[i];
                        const snap::SlotRec& rec = slot.rec;
                        slot.type_off = rec.warm_off;
                        slot.type_len = rec.warm_len;
                        slot.confidence = static_cast<Confidence>(
                            std::clamp(rec.warm_conf, 0, 3));
                        slot.source = source_of(rec.warm_src);
                        slot.reason = text.at(rec.wreason_off, rec.wreason_len);
                        slot.truncated_here =
                            (rec.warm_flags & snap::warm_flags::truncated) != 0;
                    }
                }
            }

            /**
             * @brief 增量路径：种子构造 + 脏闭包 + warm 回填。
             *
             * @internal 种子四类（脏文件槽/脏站点与跨文件扇入落点/被删行
             *           下游/旧边 src 键漂移见证）；闭包 = 种子沿新图前向可
             *           达，闭包槽复位重算、闭包外槽沿用 warm 终态；预算超
             *           限只置 degraded，下方初始化退回全量形态。
             */
            void build_incremental_closure()
            {
                // ---- 增量路径：种子构造 + 脏闭包 + warm
                // 回填。种子四类：脏文件槽（行/owner 在
                // D）、脏站点与跨文件扇
                // 入站点的实参槽/形参落点、被删行下游（capture
                // 的旧槽键/旧被调用者 键/doomed 键 + 持久化 src
                // 键漂移见证）。闭包 = 种子沿新图前向可达（槽→别名/消费/
                // 站点源/喂料站点，站点→形参目标/写回目标）；
                // 闭包槽复位到初始值重算（删失只能靠复位传播），闭包外槽沿用
                // warm 终态。预算超限只置
                // degraded——下方初始化退回全量形态。----
                slot_in_closure.assign(slots.size(), 0);
                site_due.assign(sites.size(), 0);
                if (incr_candidate && !plan->degraded)
                {
                    ClosureSeeds seeds;
                    load_seed_sets(seeds);
                    seed_slots(seeds);
                    classify_sites(seeds);
                    seed_site_targets(seeds);
                    if (!plan->degraded)
                    {
                        expand_closure(seeds);
                        if (!plan->degraded)
                        {
                            plan->closure = closure_visited;
                            backfill_warm_outside_closure();
                        }
                    }
                }
            }
        };
    } // namespace propagate_detail

} // namespace cg::analysis
