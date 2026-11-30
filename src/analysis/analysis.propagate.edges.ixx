/**
 * @module cg.analysis.propagate.edges
 *
 * @brief 类型集传播上下文继承链的预解析层：类 RunCtxEdges 放传播边的静态
 *        预解析（别名源、形参目标、写回边、返回消费边各解析一次）与
 *        别名引用到源槽的解析。
 *
 * @internal 继承 cg.analysis.propagate.snapshot；只被 run 调用，经继承链
 *           调用族层与站点层的成员函数。
 */
export module cg.analysis.propagate.edges;

import std;
import cg.analysis.model;
import cg.analysis.propagate.model;
import cg.analysis.propagate.slots;
import cg.analysis.propagate.base;
import cg.analysis.propagate.snapshot;

export namespace cg::analysis
{

    namespace propagate_detail
    {

        /**
         * @brief 类型集传播上下文的预解析层：传播边的静态预解析与别名源槽解析。
         */
        struct RunCtxEdges : public RunCtxSnapshot
        {
            using RunCtxSnapshot::RunCtxSnapshot;

            /**
             * @brief
             * 传播边静态预解析：别名源/形参目标/写回边/返回消费边各解析一次。
             *
             * @internal 行级多源边在此解析成 (dst, src) 并入 l1_deps 扇出；
             *           增量专用的喂料站点表与 owner 槽表仅候选时填充。
             */
            void preresolve_edges()
            {
                // ---- 传播边静态预解析：槽/站点集合在传播期不变，别名源、形参
                // 目标、写回边、返回消费边各解析一次（全扫版每轮重复解析）。
                // ----
                // 别名引用（related_var）到源槽的解析：@elem/@fld/@gvar/@fnv
                // 前缀按
                // 编码携带的域（字段槽按声明记录域、容器元素槽按局部函数域
                // 或声明记录域、全局变量槽按变量记录域、函数域变量槽按写函数
                // 域），裸名
                // 按 owner
                // 域。槽级别名（单值）与行级多源边（写回/壳字段写行）共用。
                site_args.resize(sites.size());
                site_wb.resize(sites.size());
                slot_family_fed.assign(slots.size(), 0);
                slot_family_pf_fed.assign(slots.size(), 0);
                slot_family_clip.assign(slots.size(), FamilyClip{});
                l1_deps.resize(slots.size());
                a_src_sites.resize(slots.size());
                b_param_sites.resize(slots.size());
                c_consumers.resize(slots.size());
                // 增量专用：形参槽 ->
                // 喂它的站点（闭包槽复位后必须由这些站点 重新供料）与 owner ->
                // 槽列表（翻档旧目标定位）。仅候选时填充。
                a_target_sites.resize(slots.size());
                l1_src_of.resize(slots.size());
                c_src_of.resize(slots.size());
                for (std::size_t i = 0; i < slots.size(); ++i)
                {
                    l1_src_of[i] = alias_src_of(slots[i]);
                    if (l1_src_of[i].has_value())
                    {
                        l1_deps[*l1_src_of[i]].push_back(
                            static_cast<std::uint32_t>(i));
                    }
                    if (!slots[i].related_key.empty())
                    {
                        if (const auto src = find_slot(
                                related_owner_key(slots[i].related_key),
                                std::string{return_slot});
                            src.has_value())
                        {
                            c_src_of[i] = src;
                            c_consumers[*src].push_back(
                                static_cast<std::uint32_t>(i));
                        }
                    }
                    if (incr_candidate)
                    {
                        slots_of_owner
                            .try_emplace(std::string{slots[i].owner_key})
                            .first->second.push_back(
                                static_cast<std::uint32_t>(i));
                    }
                }
                // 行级多源边解析（收集点见装载循环）：写回行/壳字段写行的每条
                // related_var 独立解析成 (dst, src) 边，排序去重后登记进
                // row_alias_of（dst 视角的源列表）与 l1_deps（src
                // 视角的依赖扇出， fan_out 直接复用）。并集语义经函数内阶段的
                // add_types 天然成立； 置信度取低者也是 add_types 既有语义（新
                // conf 低于现值才改写标签
                // ——宁降档不吞值）。槽级单值边（alias_src_of，装载序第一条）与
                // 行级边重复时 add_types 幂等去重。解析失败（源槽不存在——RHS 无
                // 证据行是常态）不建边，但记 row_alias_dead 供增量种子判定（见
                // 行级死边的删失传播见证）。
                row_alias_of.resize(slots.size());
                row_alias_dead_rel.resize(slots.size());
                {
                    std::vector<std::pair<std::size_t, std::size_t>> edges;
                    for (const auto& [dst, rel] : pending_row_alias)
                    {
                        if (const auto src =
                                resolve_alias_slot(slots[dst].owner_key, rel);
                            src.has_value())
                        {
                            edges.emplace_back(dst, *src);
                        }
                        else if (row_alias_dead_rel[dst].empty())
                        {
                            row_alias_dead_rel[dst] = rel;
                        }
                    }
                    std::ranges::sort(edges);
                    edges.erase(
                        std::unique(edges.begin(), edges.end()),
                        edges.end());
                    for (const auto& [dst, src] : edges)
                    {
                        row_alias_of[dst].push_back(
                            static_cast<std::uint32_t>(src));
                        l1_deps[src].push_back(static_cast<std::uint32_t>(dst));
                    }
                }
                pending_row_alias.clear();
                pending_row_alias.shrink_to_fit();
                for (std::size_t j = 0; j < sites.size(); ++j)
                {
                    const PropagatedSite& site = sites[j];
                    if (!site.callee_id.has_value())
                    {
                        continue;
                    }
                    const std::int64_t callee_canon =
                        canon_of_id.at(*site.callee_id);
                    for (std::size_t i = 0; i < site.arg_types.size(); ++i)
                    {
                        ArgFlow f;
                        f.arg = static_cast<std::uint32_t>(i);
                        // 形参槽查找走整数键：序号 -> "#p{n}" 域 id（miss
                        // 即无该形参 槽），宿主用被调用者规范
                        // id——判据与键串拼接形态等价。
                        const auto pv = param_var_of.find(static_cast<int>(i));
                        const auto target =
                            pv != param_var_of.end()
                                ? param_of.find(
                                      SlotKey{callee_canon, pv->second})
                                : param_of.end();
                        if (target != param_of.end()
                            && !lookup.is_pure_virtual_symbol(callee_canon))
                        {
                            f.target = target->second;
                            if (incr_candidate)
                            {
                                a_target_sites[f.target].push_back(
                                    static_cast<std::uint32_t>(j));
                            }
                        }
                        else if (site.is_virtual && pv != param_var_of.end())
                        {
                            // 入参虚族扇投：被调解析到接口/基类声明（纯虚
                            // 声明无函数体——其形参数据行照常发射但槽是传
                            // 播死胡同，直连判定视同失败；非纯虚的无体声明
                            // 本就无槽）时，实参的类型证据沿 overrides 边
                            // 扇投进族内每个有体 override 的同位置形参槽
                            // ——may 语义超集（该 override 未必被此调用点
                            // 派发到），档位与静态面裁剪交投递点，绝不提
                            // 档。直连命中的站点不扇投：接收者已可唯一定
                            // 位时并集只稀释决议唯一性。非虚目标（被调唯一
                            // 无需族）与全库无 #p{i} 槽（pv miss）不开阀；
                            // 被调键串未解析的站点整站跳过（无声明锚点，
                            // 族无从取）。
                            for (const std::uint32_t dst :
                                 *virtual_family_body_param_slots(
                                     callee_canon,
                                     pv->second))
                            {
                                f.family_targets.push_back(dst);
                                ++family_pf_edges;
                                if (incr_candidate)
                                {
                                    a_target_sites[dst].push_back(
                                        static_cast<std::uint32_t>(j));
                                }
                            }
                        }
                        if (const auto s = arg_slot_of(site, i); s.has_value())
                        {
                            f.arg_slot = *s;
                        }
                        // 实参是项目内调用（set(make())）：走被调用者的返回槽，
                        // 绝不把声明返回类型当动态证据。
                        if (i < site.arg_call_keys.size()
                            && !site.arg_call_keys[i].empty())
                        {
                            const std::string owner =
                                related_owner_key(site.arg_call_keys[i]);
                            if (const auto s =
                                    find_slot(owner, std::string{return_slot});
                                s.has_value())
                            {
                                f.ret_slot = *s;
                            }
                        }
                        if (f.arg_slot != NPOS)
                        {
                            a_src_sites[f.arg_slot].push_back(
                                static_cast<std::uint32_t>(j));
                        }
                        if (f.ret_slot != NPOS)
                        {
                            a_src_sites[f.ret_slot].push_back(
                                static_cast<std::uint32_t>(j));
                        }
                        site_args[j].push_back(f);
                    }
                    // 出参写回边（取址实参，修正版触发）：直连触发 = callee
                    // #p{i} 槽存在 OutParamFlow 行（红线：行存在性是唯一
                    // 库内/外门槛，库外实现天然无行）且实参变量/字段域可解析
                    // （&x / 裸字段 / X.Put() 取址槽三形态由 collect 记入
                    // arg_vars）。虚调用的直连槽常解析到接口/基类声明——声明
                    // 无函数体天然无行，此时回退到虚族并集：沿 overrides 边
                    // 取实现族全部有体成员的同位置槽为源槽并集回传（成员自身
                    // 写回行不是门槛——转发出参形态的真实现靠槽终态贡献真类
                    // 型；族成员只取自己的 #p{i} 槽，绝不顺调用链跨函数取
                    // 值）；族并集是 may 语义超集，多类型交决议端既有
                    // family/nearest 护栏消费，决不在此提档。直连成功的站点
                    // 不叠加族边（接收者已可直连定位时并集只稀释决议唯一
                    // 性）。
                    for (std::size_t i = 0; i < site.arg_vars.size(); ++i)
                    {
                        const auto dst = arg_slot_of(site, i);
                        if (!dst.has_value())
                        {
                            continue;
                        }
                        const auto pv = param_var_of.find(static_cast<int>(i));
                        const auto target =
                            pv != param_var_of.end()
                                ? param_of.find(
                                      SlotKey{callee_canon, pv->second})
                                : param_of.end();
                        if (target != param_of.end()
                            && slots[target->second].has_outparam_flow())
                        {
                            site_wb[j].push_back(
                                WbEdge{
                                    static_cast<std::uint32_t>(target->second),
                                    static_cast<std::uint32_t>(*dst),
                                    false});
                            b_param_sites[target->second].push_back(
                                static_cast<std::uint32_t>(j));
                            continue;
                        }
                        if (!site.is_virtual || pv == param_var_of.end())
                        {
                            continue; // 非虚目标唯一无需族；全库无 #p{i} 槽
                        }
                        for (const std::uint32_t src :
                             *virtual_family_param_slots(
                                 callee_canon,
                                 pv->second))
                        {
                            site_wb[j].push_back(
                                WbEdge{
                                    src,
                                    static_cast<std::uint32_t>(*dst),
                                    true});
                            b_param_sites[src].push_back(
                                static_cast<std::uint32_t>(j));
                            ++family_wb_edges;
                        }
                    }
                }
            }

            /**
             * @brief 别名引用（related_var）到源槽的解析。
             *
             * @internal @elem/@fld/@gvar/@fnv 前缀按编码携带的域，裸名按
             *           owner 域；槽级别名（单值）与行级多源边共用。
             */
            [[nodiscard]]
            std::optional<std::size_t> resolve_alias_slot(
                std::string_view owner,
                std::string_view rel)
            {
                if (rel.empty())
                {
                    return std::nullopt;
                }
                if (rel.starts_with(container_elem_slot_prefix))
                {
                    const auto elem = decode_container_elem_slot(rel);
                    if (elem.has_value())
                    {
                        return find_slot(
                            elem->first.empty() ? owner : elem->first,
                            elem->second);
                    }
                }
                else if (rel.starts_with(field_slot_prefix))
                {
                    const auto field = decode_field_slot(rel);
                    if (field.has_value())
                    {
                        return find_slot(field->first, field->second);
                    }
                }
                else if (rel.starts_with(global_slot_prefix))
                {
                    // 全局变量槽引用（@gvar|<variable||name|file>|`<名>`）
                    // ——按最后 '|' 切分，边界语义与前缀槽解码单点统一。
                    const auto global = decode_global_slot(rel);
                    if (global.has_value())
                    {
                        return find_slot(global->first, global->second);
                    }
                }
                else if (rel.starts_with(fn_var_slot_prefix))
                {
                    // 函数域变量槽引用（@fnv|<fn unique_key>|`<名>`）——壳
                    // 字段写侧穿透的跨域别名源（写函数的形参/局部），同款经
                    // 前缀槽解码单点。
                    const auto fn_var = decode_fn_var_slot(rel);
                    if (fn_var.has_value())
                    {
                        return find_slot(fn_var->first, fn_var->second);
                    }
                }
                else
                {
                    return find_slot(owner, rel);
                }
                return std::nullopt;
            }

            /** @brief 槽级别名源槽（related_var 单值形态）。 */
            [[nodiscard]]
            std::optional<std::size_t> alias_src_of(const HintSlot& slot)
            {
                return resolve_alias_slot(slot.owner_key, slot.related_var);
            }
        };
    } // namespace propagate_detail

} // namespace cg::analysis
