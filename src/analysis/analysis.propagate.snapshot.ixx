/**
 * @module cg.analysis.propagate.snapshot
 *
 * @brief 类型集传播上下文继承链的快照层：类 RunCtxSnapshot 放快照记录的
 *        次序、装载收尾与收尾后的两次快照合成、合成文本段的去重。
 *
 * @internal 继承 cg.analysis.propagate.load；只被 run 调用（装载收尾一次、
 *           收尾一次），不调其他阶段层的成员函数。
 */
export module cg.analysis.propagate.snapshot;

import std;
import cg.db.schema;
import cg.db.typeset;
import cg.analysis.snapshot;
import cg.analysis.propagate.model;
import cg.analysis.propagate.slots;
import cg.analysis.propagate.load;

export namespace cg::analysis
{

    namespace propagate_detail
    {

        /**
         * @brief 类型集传播上下文的快照层：快照记录次序、装载收尾与收尾后的
         *        两次快照合成。
         */
        struct RunCtxSnapshot : public RunCtxLoad
        {
            using RunCtxLoad::RunCtxLoad;

            /**
             * @brief 快照记录的先后：属主的规范行号小的在前，相同再看变
             *        量名文本。
             *
             * @internal 与线索表的读出次序是同一个规则：线索表按属主行
             *           号、变量名文本读出，槽排在它第一条线索行的位置，
             *           而属主的规范行号就是那条线索行记的属主行号（同一
             *           唯一键只有一个符号行时恒成立）。同一属主下变量名
             *           必不相同，这两个键给全部槽定出全序。
             */
            [[nodiscard]]
            auto snapshot_record_less(std::size_t a, std::size_t b) const
                -> bool
            {
                const HintSlot& left = slots[a];
                const HintSlot& right = slots[b];
                return left.owner_id != right.owner_id
                           ? left.owner_id < right.owner_id
                           : left.var_name < right.var_name;
            }

            /**
             * @brief 快照合成（写侧，装载收尾时）：身份与初始值。
             *
             * @internal 每槽一条记录，按 snapshot_record_less 的次序排：身份
             *           与初始值取自槽的记录，区段经驻留落进合成用的 arena
             *           （相同集合共享一段，没有死区），文本去重拼进合成用
             *           的文本段；静态类型与源文件按记录次序拼成扁平数组；
             *           行级别名边在预解析清空之前拍下，按它指向的记录位置
             *           排好。上一轮结果字段留给收尾后的那次合成。指纹基
             *           线与序列化由调用方在提交事务内补齐，落盘在事务提
             *           交成功之后。
             */
            void capture_snapshot_initial()
            {
                if (plan == nullptr || plan->snap_dump == nullptr)
                {
                    return;
                }
                snap::SnapshotData& sd = *plan->snap_dump;
                compose_arena = TypeArena{};
                compose_text.clear();
                compose_text_refs.clear();
                compose_order.resize(slots.size());
                bool ordered = true;
                for (std::size_t k = 0; k < compose_order.size(); ++k)
                {
                    compose_order[k] = static_cast<std::uint32_t>(k);
                    if (k > 0 && snapshot_record_less(k, k - 1))
                    {
                        ordered = false;
                    }
                }
                if (!ordered)
                {
                    std::sort(
                        compose_order.begin(),
                        compose_order.end(),
                        [this](std::uint32_t a, std::uint32_t b)
                        { return snapshot_record_less(a, b); });
                }
                sd.slots.assign(slots.size(), snap::SlotRec{});
                sd.statics.clear();
                sd.files.clear();
                sd.row_alias.clear();
                for (std::size_t k = 0; k < compose_order.size(); ++k)
                {
                    const HintSlot& slot = slots[compose_order[k]];
                    snap::SlotRec&  r = sd.slots[k];
                    r = slot.rec;
                    const auto [ioff, ilen] = compose_arena.append_dedup(
                        arena.view(slot.rec.init_off, slot.rec.init_len));
                    r.init_off = ioff;
                    r.init_len = ilen;
                    r.init_conf = static_cast<int>(slot.confidence);
                    r.init_src = static_cast<int>(slot.source);
                    r.warm_off = 0;
                    r.warm_len = 0;
                    r.warm_conf = 0;
                    r.warm_src = 0;
                    r.wreason_off = 0;
                    r.wreason_len = 0;
                    r.warm_flags = 0;
                    r.reserved = 0;
                    r.alias_owner = 0;
                    r.alias_var = 0;
                    r.ret_owner = 0;
                    r.ret_var = 0;
                    const auto reason = compose_text_ref(slot.reason);
                    r.reason_off = reason.first;
                    r.reason_len = reason.second;
                    const auto relvar = compose_text_ref(slot.related_var);
                    r.relvar_off = relvar.first;
                    r.relvar_len = relvar.second;
                    const auto relkey = compose_text_ref(slot.related_key);
                    r.relkey_off = relkey.first;
                    r.relkey_len = relkey.second;
                    const std::span<const cg::db::TypeId> ids =
                        static_ids_of(slot);
                    r.statics_off =
                        static_cast<std::uint32_t>(sd.statics.size());
                    sd.statics.insert(sd.statics.end(), ids.begin(), ids.end());
                    r.statics_len = static_cast<std::uint32_t>(ids.size());
                    const std::span<const cg::db::FileId> fspan =
                        files_of(slot);
                    // 源文件编号直接追加进扁平数组，在刚追加的尾段上就地
                    // 排序去重，不为每个槽另建临时数组。
                    r.files_off = static_cast<std::uint32_t>(sd.files.size());
                    sd.files.insert(sd.files.end(), fspan.begin(), fspan.end());
                    const auto tail_begin =
                        sd.files.begin()
                        + static_cast<std::ptrdiff_t>(r.files_off);
                    std::ranges::sort(tail_begin, sd.files.end());
                    sd.files.erase(
                        std::unique(tail_begin, sd.files.end()),
                        sd.files.end());
                    r.files_len = static_cast<std::uint32_t>(sd.files.size())
                                  - r.files_off;
                }
                // 行级别名边：槽换成它在文件里的记录位置，再按位置与文本
                // 排好，边的先后也只由内容决定。
                std::vector<std::pair<std::uint32_t, std::string_view>> aliases;
                aliases.reserve(pending_row_alias.size());
                if (!pending_row_alias.empty())
                {
                    std::vector<std::uint32_t> record_of(compose_order.size());
                    for (std::size_t k = 0; k < compose_order.size(); ++k)
                    {
                        record_of[compose_order[k]] =
                            static_cast<std::uint32_t>(k);
                    }
                    for (const auto& [slot, rel] : pending_row_alias)
                    {
                        aliases.emplace_back(record_of[slot], rel);
                    }
                    std::ranges::sort(aliases);
                }
                sd.row_alias.reserve(aliases.size());
                for (const auto& [record_at, rel] : aliases)
                {
                    snap::RowAliasRec a;
                    a.slot = record_at;
                    const auto ref = compose_text_ref(rel);
                    a.rel_off = ref.first;
                    a.rel_len = ref.second;
                    sd.row_alias.push_back(a);
                }
            }

            /** @brief 合成文本段：同一段文本只拼一次，返回它的引用。 */
            [[nodiscard]]
            auto compose_text_ref(std::string_view s)
                -> std::pair<std::uint32_t, std::uint32_t>
            {
                if (const auto it = compose_text_refs.find(s);
                    it != compose_text_refs.end())
                {
                    return it->second;
                }
                const std::pair<std::uint32_t, std::uint32_t> ref{
                    static_cast<std::uint32_t>(compose_text.size()),
                    static_cast<std::uint32_t>(s.size())};
                compose_text.append(s);
                compose_text_refs.emplace(std::string{s}, ref);
                return ref;
            }

            /**
             * @brief 快照合成（写侧，收尾后）：本轮值成为新的上一轮结果。
             *
             * @internal 与装载收尾那次合成走同一个遍历次序（传播不增删
             *           槽）：终态区段经驻留落进同一个合成 arena，标量与
             *           原因取本轮值，别名源与返回源取 PropagatedHint 的稳
             *           定编号；合成产物的区段数组与文本段在此交给快照数
             *           据。落盘由调用方在事务提交成功后完成（先库后快
             *           照）。
             */
            void capture_snapshot_final()
            {
                if (plan == nullptr || plan->snap_dump == nullptr
                    || plan->snap_dump->slots.size() != slots.size()
                    || compose_order.size() != slots.size())
                {
                    return;
                }
                snap::SnapshotData& sd = *plan->snap_dump;
                for (std::size_t k = 0; k < compose_order.size(); ++k)
                {
                    const std::size_t     i = compose_order[k];
                    const HintSlot&       slot = slots[i];
                    const PropagatedHint& h = out.hints[i];
                    snap::SlotRec&        r = sd.slots[k];
                    const auto [woff, wlen] = compose_arena.append_dedup(
                        arena.view(slot.type_off, slot.type_len));
                    r.warm_off = woff;
                    r.warm_len = wlen;
                    r.warm_conf = static_cast<int>(h.confidence);
                    r.warm_src = static_cast<int>(h.source);
                    const auto wreason = compose_text_ref(h.reason);
                    r.wreason_off = wreason.first;
                    r.wreason_len = wreason.second;
                    r.warm_flags =
                        h.truncated_here ? snap::warm_flags::truncated : 0U;
                    r.alias_owner = h.alias_src.owner;
                    r.alias_var = h.alias_src.var;
                    r.ret_owner = h.ret_src.owner;
                    r.ret_var = h.ret_src.var;
                }
                sd.arena = std::move(compose_arena.buf);
                sd.text = std::move(compose_text);
                compose_text_refs.clear();
            }
        };
    } // namespace propagate_detail

} // namespace cg::analysis
