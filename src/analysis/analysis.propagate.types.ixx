/**
 * @module cg.analysis.propagate.types
 *
 * @brief 类型集传播上下文继承链的类型表层：类 RunCtxTypes 放类型编号的
 *        登记、类型集投递、增量 warm 行的装载与采纳、本轮类型表的构建
 *        与封表。
 *
 * @internal 继承 cg.analysis.propagate.sites；不动点与收尾层经继承链调用
 *           这里的成员函数（add_types 在不动点循环里是热路径）。
 */
export module cg.analysis.propagate.types;

import std;
import cg.db.schema;
import cg.db.typeset;
import cg.db.store;
import cg.analysis.model;
import cg.analysis.snapshot;
import cg.analysis.propagate.slots;
import cg.analysis.propagate.sites;

export namespace cg::analysis
{

    namespace propagate_detail
    {

        /**
         * @brief 类型集传播上下文的类型表层：类型编号登记、类型集投递、warm 行
         *        装载与采纳、类型表构建。
         */
        struct RunCtxTypes : public RunCtxSites
        {
            using RunCtxSites::RunCtxSites;

            /**
             * @brief 把线索行里出现的类型编号登记进本轮类型表。
             *
             * @internal 类型编号是字符串表编号，文本向字符串表取：每个不
             *           同的编号只查一次。行流装载要把类型集当文本用（静态
             *           类型面、oracle、派生闭包都按类型键文本工作），所
             *           以这一步在行流之前。
             */
            void load_type_texts()
            {
                for (const cg::db::TypeHintRow& row : hint_rows)
                {
                    for (const cg::db::TypeId id : row.type_ids)
                    {
                        register_type(id);
                    }
                }
            }

            /** @brief 登记一个类型编号（已在表里是空操作）。 */
            void register_type(cg::db::TypeId id)
            {
                if (!type_table.has(id))
                {
                    type_table.add(
                        id,
                        store.str_of(static_cast<cg::db::StrId>(id)));
                }
            }

            /**
             * @brief 类型集投递（保序并集 +
             * 置信度取低者；命中既有区段零追加）。
             *
             * @return 是否发生变更（新增类型或置信度下探/标签改写）。
             */
            [[nodiscard]]
            bool add_types(
                HintSlot&                     slot,
                std::span<const std::int32_t> types,
                Confidence                    conf,
                HintSource                    source,
                std::string_view              reason);

            /**
             * @brief 增量 warm start：装载上次提交段的槽终态。
             *
             * @internal 三来源优先级：驻留（同进程，免任何读）> 快照（跨进程
             *           的只读镜像）> 全表读；ver 失配或槽存在而 warm 空表时
             *           整体降级全量。上一轮结果最终都落在每条槽的记录里
             *           （快照路径随记录平凡拷贝而来；另两条路径在
             *           adopt_warm_into_records 里装进去），此后闭包、收尾
             *           与写回比较都只读记录。
             */
            void load_warm_start()
            {
                if (incr_candidate && !plan->degraded)
                {
                    if (plan->warm_preloaded != nullptr)
                    {
                        for (const auto& [key, row] : *plan->warm_preloaded)
                        {
                            (void)key;
                            if (row.ver != SLOT_VER)
                            {
                                plan->degraded = true;
                                plan->degrade_reason = "slot-ver";
                                break;
                            }
                        }
                        if (!plan->degraded)
                        {
                            warm = plan->warm_preloaded;
                            plan->warm_loaded = warm;
                        }
                    }
                    else if (snap.has_value())
                    {
                        // 快照路径：上一轮结果已经在每条槽记录里（保留槽
                        // 的记录平凡拷贝而来，重建槽采纳被剔除记录的结果），
                        // 不物化成 SQL 形态的行集。
                        plan->warm_from_snap = true;
                        if (snap->slots().empty() && !slots.empty())
                        {
                            plan->degraded = true;
                            plan->degrade_reason = "warm-empty";
                        }
                    }
                    else
                    {
                        for (cg::db::AnalysisSlotRow& row :
                             store.all_analysis_slots())
                        {
                            if (row.ver != SLOT_VER)
                            {
                                plan->degraded = true;
                                plan->degrade_reason = "slot-ver";
                                break;
                            }
                            plan->warm.emplace(row.id, std::move(row));
                        }
                        if (!plan->degraded)
                        {
                            warm = &plan->warm;
                            plan->warm_loaded = warm;
                        }
                    }
                    if (!plan->degraded && warm != nullptr && warm->empty()
                        && !slots.empty())
                    {
                        plan->degraded = true;
                        plan->degrade_reason = "warm-empty";
                    }
                }
                // 没有增量计划（全量重算）时没有行集，warm 为空。
                if (warm != nullptr && !plan->degraded && !plan->warm_from_snap)
                {
                    adopt_warm_into_records();
                }
                t_warm = std::chrono::steady_clock::now();
            }

            /**
             * @brief 把行集里的上一轮结果装进每条槽的记录（驻留与整表读两
             *        条路径）。
             *
             * @internal 类型集经区段驻留落 arena（相同的集合共享一段），
             *           原因文本进文本区；行集里没有的槽保持"没有上一轮
             *           结果"。
             */
            void adopt_warm_into_records()
            {
                for (HintSlot& slot : slots)
                {
                    const auto wit = warm->find(
                        cg::db::SlotId{slot.rec.owner_id, slot.rec.var_id});
                    if (wit == warm->end())
                    {
                        continue;
                    }
                    const cg::db::AnalysisSlotRow& row = wit->second;
                    const auto [off, len] = arena.append_dedup(row.type_ids);
                    slot.rec.warm_off = off;
                    slot.rec.warm_len = len;
                    slot.rec.warm_conf = row.confidence;
                    slot.rec.warm_src = row.source;
                    const auto [roff, rlen] = text.ref(text.add(row.reason));
                    slot.rec.wreason_off = roff;
                    slot.rec.wreason_len = rlen;
                    slot.rec.warm_flags =
                        row.truncated ? snap::warm_flags::truncated : 0U;
                    slot.rec.alias_owner = row.alias_src.owner;
                    slot.rec.alias_var = row.alias_src.var;
                    slot.rec.ret_owner = row.ret_src.owner;
                    slot.rec.ret_var = row.ret_src.var;
                    slot.has_warm = true;
                }
            }

            /**
             * @brief 登记一个类型键文本，返回它的类型编号。
             *
             * @internal 已在本轮类型表里的文本直接取编号；不在的向字符串
             *           表要编号（字符串表里也没有就当场驻留——编号按入库
             *           先后分配，此后稳定）。
             */
            [[nodiscard]]
            cg::db::TypeId register_type_text(std::string_view type_text)
            {
                if (const auto found = type_table.id_of(type_text))
                {
                    return *found;
                }
                const cg::db::TypeId id = store.type_id_of(type_text);
                type_table.add(id, type_text);
                return id;
            }

            /** @brief 一组类型键文本的编号数组（升序、去重）。 */
            [[nodiscard]]
            std::vector<cg::db::TypeId> ids_of_texts(
                const std::vector<std::string>& texts)
            {
                std::vector<cg::db::TypeId> ids;
                ids.reserve(texts.size());
                for (const std::string& type_text : texts)
                {
                    ids.push_back(register_type_text(type_text));
                }
                std::ranges::sort(ids);
                ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
                return ids;
            }

            /**
             * @brief 类型集落 arena 与实参批，并封本轮类型表。
             *
             * @internal 字符串形态的初始集在这里经类型表换成编号，落
             *           arena 区段；实参静态批同步换成编号副本（仅已解析
             *           站点参与传播）；转型声称缓冲的串登记进表（终态空
             *           槽填充要编号）。arena 里已有的编号（快照前缀、驻
             *           留行集采纳的上一轮结果）是同一个字符串表的编号，
             *           原样可用，只把缺的文本补进表；保留槽的区段按记录
             *           登记进驻留表。封表后自检：arena 里每个编号都在表
             *           里（不在就是登记漏了，按编号反查会得到空文本，直
             *           接报错，不带着错数据往下走）。
             */
            void build_type_order()
            {
                for (const std::int32_t v : arena.buf)
                {
                    register_type(v);
                }
                for (std::size_t i = 0; i < slots.size(); ++i)
                {
                    if (from_snap(i))
                    {
                        arena.register_segment(
                            slots[i].rec.init_off,
                            slots[i].rec.init_len);
                        arena.register_segment(
                            slots[i].rec.warm_off,
                            slots[i].rec.warm_len);
                        continue; // 保留槽：初始区段已在 arena
                    }
                    if (slots[i].has_warm
                        && slots[i].rec.warm_off < arena.pinned)
                    {
                        // 重建槽采纳的被剔除记录的结果：区段在快照前缀里。
                        arena.register_segment(
                            slots[i].rec.warm_off,
                            slots[i].rec.warm_len);
                    }
                    // 初始槽区段经驻留落 arena：同集槽共享区段（区段级
                    // 驻留的收益主体——非空类型集重复度高），arena 体积
                    // 按 distinct 集合计。
                    const std::vector<cg::db::TypeId> ids =
                        ids_of_texts(pending_types[i]);
                    const auto [off, len] = arena.append_dedup(ids);
                    slots[i].type_off = off;
                    slots[i].type_len = len;
                    slots[i].rec.init_off = off;
                    slots[i].rec.init_len = len;
                }
                pending_types.clear();
                pending_types.shrink_to_fit();
                for (const cg::db::TypeId id : statics_flat)
                {
                    register_type(id);
                }
                // 转型声称串登记进表（终态空槽填充需要编号）。
                for (const std::vector<std::string>& claims : slot_cast_claims)
                {
                    for (const std::string& claim : claims)
                    {
                        static_cast<void>(register_type_text(claim));
                    }
                }
                // 实参静态批的编号副本（仅被调用者已解析的站点参与传播）。
                arg_ids.resize(sites.size());
                for (std::size_t j = 0; j < sites.size(); ++j)
                {
                    if (!sites[j].callee_id.has_value())
                    {
                        continue;
                    }
                    arg_ids[j].reserve(sites[j].arg_types.size());
                    for (const std::vector<std::string>& row :
                         sites[j].arg_types)
                    {
                        arg_ids[j].push_back(ids_of_texts(row));
                    }
                }
                type_table.seal();
                for (const std::int32_t id : arena.buf)
                {
                    if (!type_table.has(id))
                    {
                        throw std::runtime_error(
                            "cg.analysis.propagate: type id missing from "
                            "the per-round type table");
                    }
                }
            }
        };

        inline bool RunCtxTypes::add_types(
            HintSlot&                     slot,
            std::span<const std::int32_t> types,
            Confidence                    conf,
            HintSource                    source,
            std::string_view              reason)
        {
            // 并集语义（与 binary_search miss + push_back + sort + unique
            // 等价）：先数批中不在现集的元素，有新增才把并集双指针归并到
            // 暂存（保序去重，空串 id 写入侧跳过），经区段驻留落 arena
            // （命中同内容既有区段直接复用）；零新增不写入（区段不动）。
            std::size_t n_new = 0;
            {
                const std::span<const std::int32_t> cur =
                    arena.view(slot.type_off, slot.type_len);
                for (const std::int32_t t : types)
                {
                    if (t == cg::db::empty_type_id)
                    {
                        continue; // 空串 id：批内参与计数，写入侧跳过
                    }
                    if (!std::ranges::binary_search(cur, t))
                    {
                        ++n_new;
                    }
                }
            }
            bool changed = false;
            if (n_new > 0)
            {
                const std::span<const std::int32_t> cur =
                    arena.view(slot.type_off, slot.type_len);
                merge_scratch.clear();
                merge_scratch.reserve(cur.size() + n_new);
                const std::int32_t*       p = cur.data();
                const std::int32_t* const p_end = p + cur.size();
                const std::int32_t*       q = types.data();
                const std::int32_t* const q_end = q + types.size();
                while (p != p_end || q != q_end)
                {
                    if (q != q_end && *q == cg::db::empty_type_id)
                    {
                        ++q;
                        continue;
                    }
                    const bool has_p = p != p_end;
                    const bool has_q = q != q_end;
                    if (has_q && (!has_p || *q < *p))
                    {
                        merge_scratch.push_back(*q++);
                    }
                    else if (has_p)
                    {
                        merge_scratch.push_back(*p++);
                        if (has_q && *q == merge_scratch.back())
                        {
                            ++q; // 两集同值：取现集一份，批侧跳过
                        }
                    }
                    else
                    {
                        break; // 双尽（仅剩空 id 批元素）：计数已排除
                    }
                }
                const auto [off, len] = arena.append_dedup(
                    std::span<const std::int32_t>{
                        merge_scratch.data(),
                        merge_scratch.size()});
                slot.type_off = off;
                slot.type_len = len;
                changed = true;
            }
            if (!types.empty() && conf < slot.confidence)
            {
                slot.confidence = conf;
                slot.source = source;
                slot.reason = text.add(reason);
                changed = true;
            }
            return changed;
        }
    } // namespace propagate_detail

} // namespace cg::analysis
