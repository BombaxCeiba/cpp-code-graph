/**
 * @module cg.analysis.propagate.load
 *
 * @brief 类型集传播上下文继承链的装载层：类 RunCtxLoad 放快照恢复尝试、
 *        变量名登记、引用归并、槽记录装填与 hints 行流装载。
 *
 * @internal 继承 cg.analysis.propagate.types；只被 run 按装载段序调用，
 *           行流里经继承链调用族层的派生闭包。
 */
export module cg.analysis.propagate.load;

import std;
import cg.util;
import cg.db.schema;
import cg.db.typeset;
import cg.db.store;
import cg.db.query.stats;
import cg.analysis.model;
import cg.analysis.snapshot;
import cg.analysis.propagate.symbits;
import cg.analysis.propagate.slots;
import cg.analysis.propagate.types;

export namespace cg::analysis
{

    namespace propagate_detail
    {

        /**
         * @brief 类型集传播上下文的装载层：快照恢复、变量名登记、槽记录装填、
         *        hints 行流装载与装载收尾的 oracle 收敛。
         */
        struct RunCtxLoad : public RunCtxTypes
        {
            using RunCtxTypes::RunCtxTypes;

            /**
             * @brief 槽侧快照恢复尝试（读侧）与 var 域初始化。
             *
             * @internal 成功则得到映射成功的只读视图包：槽记录、区段、静
             *           态类型、源文件、文本都直接指进映射，hints 只重读脏
             *           文件行；失败回退既有全表读（零分叉）。资格与增量资
             *           格正交：非增量批不尝试（全量重算无热装载可省），
             *           hierarchy_changed 的批不尝试。
             */
            void try_restore_snapshot()
            {
                // miss 原因（"off" = 未装配请求）。
                std::string snap_miss = "off";
                const auto  t_snap0 = std::chrono::steady_clock::now();
                if (plan != nullptr && plan->snap_request != nullptr)
                {
                    if (plan->active && !plan->hierarchy_changed)
                    {
                        snap = snap::SnapshotImage::open(
                            *plan->snap_request,
                            SLOT_VER,
                            cg::db::all_fingerprints(store),
                            snap_miss);
                    }
                    else
                    {
                        snap_miss = plan->active ? "hierarchy" : "inactive";
                    }
                }
                const auto t_snap1 = std::chrono::steady_clock::now();
                if (plan != nullptr)
                {
                    plan->snap_hit = snap.has_value();
                    plan->snap_miss_reason = snap_miss;
                    plan->snap_restore_us =
                        std::chrono::duration_cast<std::chrono::microseconds>(
                            t_snap1 - t_snap0)
                            .count();
                    plan->snap_dirty_files =
                        snap.has_value() ? snap->dirty_files().size() : 0;
                }
                // 重建面以调用方的脏文件集为准：快照的指纹键对称差只比
                // （文件编号、命令摘要）键是否在集合中，只捕获新增文件、
                // 抹除文件与编译命令摘要变化；既有文件内容改动（以及因包
                // 含或模块依赖被连累重解析的文件）主文件键不变、线索行
                // 已删旧插新，须由调用方经脏文件集传入。绕过索引器直接改
                // 线索表的调用方同样须把改动文件填入脏文件集，否则快照不
                // 会感知。两处判定（重读哪些文件的行、保留哪些槽）都读这
                // 个并集。
                if (snap.has_value())
                {
                    rebuild_dirty = snap->dirty_files();
                    rebuild_dirty.insert(dirty_fids.begin(), dirty_fids.end());
                }
                // 返回槽名预热：返回槽名可能不出现在任何槽行，域里先登记
                // 它的编号（字符串表里没有就当场驻留）。
                ret_var_id = intern_var(return_slot);
            }

            /**
             * @brief 按编号登记变量名，返回指向登记表键的稳定文本视图。
             *
             * @internal 哈希表的节点不搬移，键里的串整轮有效；名字已在域
             *           里时不重复登记。
             */
            [[nodiscard]]
            auto intern_var_text(std::string_view name, cg::db::StrId id)
                -> std::string_view
            {
                if (const auto it = var_of.find(name); it != var_of.end())
                {
                    return std::string_view{it->first};
                }
                return std::string_view{
                    var_of.emplace(std::string{name}, id).first->first};
            }

            /**
             * @brief 把按槽排好序的引用归并进扁平数组：同槽的值排序去重后
             *        接在数组尾，区段的位置与长度经 set_ref 写回该槽的记
             *        录，归并完清空引用表。
             */
            template <class Refs, class Flat, class SetRef>
            void flatten_into(Refs& refs, Flat& flat, SetRef set_ref)
            {
                std::size_t i = 0;
                while (i < refs.size())
                {
                    const std::uint32_t slot = refs[i].first;
                    const std::uint32_t off =
                        static_cast<std::uint32_t>(flat.size());
                    using Value = std::decay_t<decltype(refs[i].second)>;
                    std::vector<Value> vals;
                    while (i < refs.size() && refs[i].first == slot)
                    {
                        vals.push_back(refs[i].second);
                        ++i;
                    }
                    std::ranges::sort(vals);
                    vals.erase(
                        std::unique(vals.begin(), vals.end()),
                        vals.end());
                    flat.insert(flat.end(), vals.begin(), vals.end());
                    set_ref(
                        slots[slot],
                        off,
                        static_cast<std::uint32_t>(vals.size()));
                }
                refs.clear();
                refs.shrink_to_fit();
            }

            /**
             * @brief 行流结束后把收集的源文件与静态类型引用归并进扁平数
             *        组，给行流新建的槽填记录里的区段引用（各自去重）。
             */
            void flatten_slot_refs()
            {
                const auto by_slot = [](const auto& a, const auto& b)
                { return a.first < b.first; };
                std::ranges::stable_sort(file_refs, by_slot);
                std::ranges::stable_sort(static_refs, by_slot);
                flatten_into(
                    file_refs,
                    files_flat,
                    [](HintSlot& s, std::uint32_t off, std::uint32_t len)
                    {
                        s.rec.files_off = off;
                        s.rec.files_len = len;
                    });
                flatten_into(
                    static_refs,
                    statics_flat,
                    [](HintSlot& s, std::uint32_t off, std::uint32_t len)
                    {
                        s.rec.statics_off = off;
                        s.rec.statics_len = len;
                    });
            }

            /** @brief 快照记录的源文件是否与重建脏文件集相交（相交即整槽
             *        剔除重建；只在快照命中时调用）。 */
            [[nodiscard]]
            auto touches_rebuild_dirty(const snap::SlotRec& s) const -> bool
            {
                return std::ranges::any_of(
                    snap->files_of(s),
                    [&](cg::db::FileId f)
                    { return rebuild_dirty.contains(f); });
            }

            /**
             * @brief 快照保留槽装填 + 脏文件行集装配（miss 则全表读）。
             *
             * @internal 半脏规则：槽源文件与重建脏文件集相交即整槽剔除重
             *           建，重建行集扩到该槽全部源文件；重建脏文件集 = 快
             *           照指纹键对称差（只比键是否在集合中）∪ 调用方的脏
             *           文件集（并入点在快照恢复处），owner 符号已从当前符
             *           号域消失的槽同样剔除。
             */
            void load_hint_rows()
            {
                // 上一轮槽的变量名先登记进 var 域：只由被删行支撑的槽本轮
                // 不再产生任何行，名字不在当前行集里；失槽判定仍按上一轮
                // 槽编号查名字域，这里补登记，避免消失槽因缺名漏判。
                if (plan != nullptr && plan->prev_slots != nullptr)
                {
                    for (const cg::db::SlotId& old : *plan->prev_slots)
                    {
                        if (old.var == 0)
                        {
                            continue;
                        }
                        (void)intern_var_text(
                            store.str_view_of(old.var),
                            old.var);
                    }
                }
                // ---- 快照保留槽装填 + 脏文件行集装配。半脏规则：槽源文件与
                // 重建脏文件集相交即整槽剔除重建，重建行集扩到该槽全部源文
                // 件（槽行可跨文件，只重读脏半边会缺行错算）；owner 符号已
                // 从当前符号域消失的槽同样剔除（SQL 重建路径同样建不出该
                // 槽）。装填只做整块拷贝与必要的指针修正：记录平凡拷贝、
                // 区段与扁平数组原样、文本段整块装入文本区，属主经符号投
                // 影换成规范行号与文本视图，变量名按编号批量取一次。----
                if (snap.has_value())
                {
                    const snap::SnapshotImage&           img = *snap;
                    const std::span<const snap::SlotRec> recs = img.slots();
                    std::unordered_set<cg::db::FileId>   reread = rebuild_dirty;
                    for (const snap::SlotRec& s : recs)
                    {
                        if (touches_rebuild_dirty(s))
                        {
                            const std::span<const cg::db::FileId> fs =
                                img.files_of(s);
                            reread.insert(fs.begin(), fs.end());
                        }
                    }
                    hint_rows = store.load_type_hints_analysis_files(
                        std::vector<cg::db::FileId>{
                            reread.begin(),
                            reread.end()});
                    // 保留槽的转型声称行补装：声称填充是 finalize 的单向注
                    // 入（不是传播边），增量闭包把保留槽复位到初始值重算后，
                    // 缓冲没有注入源就会整槽丢失（与全量重建分叉）。全量表
                    // 读路径天然覆盖；快照路径只重读脏文件侧，干净文件的声
                    // 称行在此补入（文件在重读集内的已随文件投影装载，不重
                    // 复）；这些行只可能命中保留槽——新行必在脏文件，其槽已
                    // 整槽剔除重建，行随重读集装载。
                    for (const cg::db::TypeHintRow& crow :
                         store.load_type_hints_of_source(
                             static_cast<std::int64_t>(HintSource::CastTarget)))
                    {
                        if (!reread.contains(crow.file_id))
                        {
                            hint_rows.push_back(crow);
                        }
                    }
                    // 整块拷贝：区段、静态类型、源文件、文本。记录里的引用
                    // 以这些数组的首地址为基准，一个都不用改。
                    arena.buf.assign(img.arena().begin(), img.arena().end());
                    arena.pinned = arena.buf.size();
                    statics_flat.assign(
                        img.statics().begin(),
                        img.statics().end());
                    files_flat.assign(img.files().begin(), img.files().end());
                    text.load(img.text());
                    {
                        std::vector<cg::db::StrId> var_ids;
                        var_ids.reserve(recs.size());
                        for (const snap::SlotRec& s : recs)
                        {
                            var_ids.push_back(s.var_id);
                        }
                        store.adopt_strings(var_ids);
                    }
                    slots.reserve(recs.size() + hint_rows.size());
                    slot_of.reserve(recs.size() * 2);
                    pending_types.reserve(recs.size() + hint_rows.size());
                    slot_cast_claims.reserve(recs.size() + hint_rows.size());
                    slot_row_dirty.reserve(recs.size() + hint_rows.size());
                    constexpr std::uint32_t SNAP_DROP =
                        std::numeric_limits<std::uint32_t>::max();
                    std::vector<std::uint32_t> new_of_snap(
                        recs.size(),
                        SNAP_DROP);
                    std::size_t kept = 0;
                    for (std::size_t si = 0; si < recs.size(); ++si)
                    {
                        const snap::SlotRec& s = recs[si];
                        bool                 keep = !touches_rebuild_dirty(s);
                        if (keep)
                        {
                            // owner 规范化：快照存的是唯一键的字符串表编号
                            // （符号行 id 在文件重写后不稳定，规范 id 随投
                            // 影首见序漂移），按编号经当前符号域重解析。
                            const auto oid = canon_of_key_id.find(s.owner_id);
                            if (oid == canon_of_key_id.end())
                            {
                                keep = false; // 符号已删：与全量装载（行被 FK
                                              // 级联删除后建不出槽）行为一致
                            }
                            else
                            {
                                HintSlot slot;
                                slot.rec = s;
                                slot.owner_id = oid->second;
                                slot.owner_key =
                                    lookup.key_view_of(oid->second);
                                slot.var_name = intern_var_text(
                                    store.str_view_of(s.var_id),
                                    s.var_id);
                                slot.related_var =
                                    text.at(s.relvar_off, s.relvar_len);
                                slot.related_key =
                                    text.at(s.relkey_off, s.relkey_len);
                                slot.reason =
                                    text.at(s.reason_off, s.reason_len);
                                slot.type_off = s.init_off;
                                slot.type_len = s.init_len;
                                slot.confidence = static_cast<Confidence>(
                                    std::clamp(s.init_conf, 0, 3));
                                slot.source = source_of(s.init_src);
                                slot.has_warm = true;
                                slots.push_back(std::move(slot));
                                // 保留槽的初始集已在快照区段里（oracle 已跑
                                // 形态），无字符串暂存。
                                pending_types.emplace_back();
                                slot_cast_claims.emplace_back();
                                slot_row_dirty.push_back(0);
                                new_of_snap[si] = static_cast<std::uint32_t>(
                                    slots.size() - 1);
                                slot_of.emplace(
                                    SlotKey{oid->second, s.var_id},
                                    slots.size() - 1);
                                ++kept;
                            }
                        }
                        if (!keep)
                        {
                            // 被剔除的记录：行流若重建出同一编号的槽，由它
                            // 采纳上一轮结果；没人重建的就是消失的槽。
                            dropped_by_id.emplace(
                                cg::db::SlotId{s.owner_id, s.var_id},
                                static_cast<std::uint32_t>(si));
                        }
                    }
                    if (plan != nullptr)
                    {
                        plan->snap_rebuilt_slots = recs.size() - kept;
                    }
                    snap_retained = slots.size();
                    // 行级别名边：剔除槽的边丢弃（其槽经行流重建时重新收
                    // 集——重建行集已含该槽全部行）；文本引用原样可用。
                    pending_row_alias.reserve(img.row_alias().size());
                    for (const snap::RowAliasRec& a : img.row_alias())
                    {
                        if (new_of_snap[a.slot] != SNAP_DROP)
                        {
                            pending_row_alias.emplace_back(
                                static_cast<std::size_t>(new_of_snap[a.slot]),
                                text.at(a.rel_off, a.rel_len));
                        }
                    }
                }
                else
                {
                    hint_rows = store.load_type_hints_analysis();
                    var_of.reserve(hint_rows.size() + 16);
                    // 全量装载的容量预留：槽与逐槽并行数组按行数上界预留
                    // （行流合并使槽数 <= 行数；快照分支在上文已按保留槽
                    // + 重读行双份预留）。
                    slot_row_dirty.reserve(hint_rows.size());
                }
            }

            /**
             * @brief hints 行流装载（槽构建/合并）与装载收尾的 oracle 收敛。
             */
            void stream_hint_rows()
            {
                for (const cg::db::TypeHintRow& row : hint_rows)
                {
                    if (row.var_name == address_taken_slot)
                    {
                        continue; // &method
                                  // 取址证据行：仅供查询簇消费，不建传播槽
                    }
                    if (row.source == static_cast<int>(HintSource::External)
                        || row.var_name == external_slot)
                    {
                        // 外部边界 RTA 行：接口级可达集，站点级直用严禁——
                        // 双护栏之二（其一是 '`#external`'
                        // 槽名永不匹配接收者/实参
                        // 变量名）；不建传播槽，消费方是 dispatch 的展示面与
                        // cli 标注（全量读表，不走槽）。
                        continue;
                    }
                    const std::string_view owner =
                        lookup.key_view_of(row.owner_id);
                    if (owner.empty())
                    {
                        continue;
                    }
                    const SlotKey skey{
                        canon_of_id.at(row.owner_id),
                        row.var_id};
                    auto [it, fresh] = slot_of.try_emplace(skey, slots.size());
                    if (fresh)
                    {
                        HintSlot slot;
                        slot.owner_key = owner;
                        slot.var_name =
                            intern_var_text(row.var_name, row.var_id);
                        slot.owner_id = skey.owner;
                        slot.rec.owner_id = lookup.key_id_of(row.owner_id);
                        slot.rec.var_id = row.var_id;
                        slot.rec.param_index = row.param_index;
                        slot.related_var = text.add(row.related_var);
                        slot.related_key = text.add(row.related_key);
                        slot.reason = text.add(row.fallback_reason);
                        slot.confidence = static_cast<Confidence>(
                            std::clamp(row.confidence, 0, 3));
                        slot.source = source_of(row.source);
                        // 对应一条被剔除的快照记录：采纳它的上一轮结果（源
                        // 槽漂移检查与覆盖检查要用），记录从此算重建成功。
                        const cg::db::SlotId sid{
                            slot.rec.owner_id,
                            slot.rec.var_id};
                        if (const auto dit = dropped_by_id.find(sid);
                            dit != dropped_by_id.end())
                        {
                            const snap::SlotRec& old =
                                snap->slots()[dit->second];
                            slot.rec.warm_off = old.warm_off;
                            slot.rec.warm_len = old.warm_len;
                            slot.rec.warm_conf = old.warm_conf;
                            slot.rec.warm_src = old.warm_src;
                            slot.rec.wreason_off = old.wreason_off;
                            slot.rec.wreason_len = old.wreason_len;
                            slot.rec.warm_flags = old.warm_flags;
                            slot.rec.alias_owner = old.alias_owner;
                            slot.rec.alias_var = old.alias_var;
                            slot.rec.ret_owner = old.ret_owner;
                            slot.rec.ret_var = old.ret_var;
                            slot.has_warm = true;
                            dropped_by_id.erase(dit);
                        }
                        slots.push_back(std::move(slot));
                        pending_types.emplace_back();
                        slot_cast_claims.emplace_back();
                        slot_row_dirty.push_back(0);
                    }
                    // 保留槽的转型声称行是行流跳过的唯一例外：闭包卷入的
                    // 保留槽被复位到初始值重算后，声称缓冲必须有注入源（全
                    // 量路径行流天然装载）；其余行仍跳过（初始态已在快照，
                    // 重复应用会重复登记行级别名边）。保留槽的声称行只入缓
                    // 冲：文件清单/脏标记不动（快照的槽文件面已含声称行文
                    // 件，重复登记污染观测面）。
                    const bool retained = !fresh && from_snap(it->second);
                    if (retained
                        && row.source
                               != static_cast<int>(HintSource::CastTarget))
                    {
                        continue; // 保留槽：初始态已在快照，行流不重复应用
                    }
                    if (!retained)
                    {
                        file_refs.emplace_back(
                            static_cast<std::uint32_t>(it->second),
                            row.file_id);
                        if (incr_candidate && dirty_fids.contains(row.file_id))
                        {
                            slot_row_dirty[it->second] = 1;
                        }
                    }
                    if (row.source == static_cast<int>(HintSource::CastTarget))
                    {
                        // 转型声称行：只入缓冲——不发
                        // 传播边、不吸收槽标签（置信度/来源/reason 不动），
                        // 终态空槽判定在 finalize_hints；脏标记与文件清单
                        // 照常（声称行所在文件重写时槽必须进脏闭包重建）。
                        // 缓冲面 = 声称面 ∪ 派生闭包（运行时类型 ∈ 面内任
                        // 一记录；接口声称展开成实现族并集，与 qi iid 锁/
                        // 出参族的展开语义同款，闭包位图沿
                        // derived_closure_bits 的既有缓存与特化折算）——在
                        // 缓冲期展开使闭包串随缓冲进入本轮类型表
                        // （finalize 期动态扩域会破坏快照域一致性）。巨族声
                        // 称（如 IDasBase 全库实现族）按根去重缓存物化面，
                        // 千行同根不再逐行重算。
                        std::vector<std::string>& claims =
                            slot_cast_claims[it->second];
                        for (const std::string& t :
                             type_table.texts_sorted(row.type_ids))
                        {
                            cg::util::push_unique(claims, t);
                            auto fit = claim_face_of.find(t);
                            if (fit == claim_face_of.end())
                            {
                                std::vector<std::string> face;
                                derived_closure_bits(t)->each_set(
                                    [&](std::int64_t id)
                                    {
                                        const std::string derived =
                                            lookup.key_of(id);
                                        if (!derived.empty())
                                        {
                                            face.push_back(derived);
                                        }
                                    });
                                std::ranges::sort(face);
                                face.erase(
                                    std::unique(face.begin(), face.end()),
                                    face.end());
                                fit = claim_face_of.emplace(t, std::move(face))
                                          .first;
                            }
                            for (const std::string& d : fit->second)
                            {
                                cg::util::push_unique(claims, d);
                            }
                        }
                        continue;
                    }
                    HintSlot&                 slot = slots[it->second];
                    std::vector<std::string>& pending =
                        pending_types[it->second];
                    // 派生闭包种子行（槽终态含闭包展开值的增量重建标记）：
                    // out_param_this（QI this 写回）与 qi iid 锁两形态（接口
                    // 级类型入槽、装载期展开成实现族并集）。
                    if ((row.source
                             == static_cast<int>(HintSource::OutParamFlow)
                         && row.fallback_reason == "out_param_this")
                        || row.fallback_reason == "qi_iid_lock"
                        || row.fallback_reason == "qi_iid_ret")
                    {
                        slot.set_derived_seed();
                    }
                    if (row.source
                        == static_cast<int>(HintSource::OutParamFlow))
                    {
                        slot.set_outparam_flow();
                    }
                    // 行级多源边收集（OutParamFlow 写回行 + FieldFlow
                    // 壳字段写行）： related_var 指向 RHS 变量。槽级
                    // related_var 单值会让多写回源
                    // （多写点/多函数写同一出参或字段）只有装载序第一条建边，
                    // 其余源的并集被吞（参考
                    // 语料实测：出参槽/字段槽只留先到值）。行级解析
                    // 与消费在槽索引建立之后（见 row_alias_of 构建段）。
                    if ((row.source
                             == static_cast<int>(HintSource::OutParamFlow)
                         || row.source
                                == static_cast<int>(HintSource::FieldFlow))
                        && !row.related_var.empty())
                    {
                        pending_row_alias.emplace_back(
                            it->second,
                            text.add(row.related_var));
                    }
                    if (row.source == static_cast<int>(HintSource::Declared))
                    {
                        for (const cg::db::TypeId id : row.type_ids)
                        {
                            static_refs.emplace_back(
                                static_cast<std::uint32_t>(it->second),
                                id);
                        }
                    }
                    else
                    {
                        const std::vector<std::string> parsed =
                            type_table.texts_sorted(row.type_ids);
                        for (const std::string& t : parsed)
                        {
                            pending.push_back(t);
                        }
                        // 派生闭包展开行：接口级类型（QI this 写回 / iid 锁
                        // 的出参槽与 As 结果槽）展开成实现族并集——实现族
                        // 恰一时决议端收敛唯一、多于一站 may（qi_iid_lock /
                        // qi_iid_ret 与 out_param_this 同一并集物化路径）。
                        // qi 两形态的展开熔断：真库（687 TU 全量）实测该物
                        // 化路径在写库段触发未定位的段错误（exit 139，五次
                        // 复现；隔离实验三角定位到展开物化本身——发射关/
                        // 仅 face 行/展开关三种形态全部成功，仅展开开崩溃；
                        // 接口闭包规模实测最大 25，非规模因素），按"拿不准
                        // 的形态宁可不开闸"纪律整体禁用至根因定位：接口键
                        // 原样入槽、face 声明面裁剪照常生效，iid 锁的收敛
                        // 收益（qi 展开与 As 调用形态的射程）暂缓。
                        constexpr bool QI_EXPANSION_FUSED = true;
                        bool           qi_expand = !QI_EXPANSION_FUSED;
                        if (((row.source
                                  == static_cast<int>(HintSource::OutParamFlow)
                              && row.fallback_reason == "out_param_this")
                             || row.fallback_reason == "qi_iid_ret"
                             || row.fallback_reason == "qi_iid_lock")
                            && qi_expand)
                        {
                            // 行级并集：parsed
                            // 各类型的后代闭包位图按位或，一次物 化（id 升序 ->
                            // key_of 过滤空键）——与逐类型逐后代追
                            // 加等价（终集合相同，pending 之后统一
                            // sort+unique）。
                            SymBits row_bits;
                            for (const std::string& t : parsed)
                            {
                                row_bits.or_with(*derived_closure_bits(t));
                            }
                            row_bits.each_set(
                                [&](std::int64_t id)
                                {
                                    const std::string derived =
                                        lookup.key_of(id);
                                    if (!derived.empty())
                                    {
                                        pending.push_back(std::move(derived));
                                    }
                                });
                        }
                    }
                    if (slot.related_var.empty())
                    {
                        slot.related_var = text.add(row.related_var);
                    }
                    if (slot.related_key.empty())
                    {
                        slot.related_key = text.add(row.related_key);
                    }
                    if (row.param_index >= 0)
                    {
                        slot.rec.param_index = row.param_index;
                    }
                    if (static_cast<Confidence>(
                            std::clamp(row.confidence, 0, 3))
                        < slot.confidence)
                    {
                        slot.confidence = static_cast<Confidence>(
                            std::clamp(row.confidence, 0, 3));
                        slot.source = source_of(row.source);
                        slot.reason = text.add(row.fallback_reason);
                    }
                }
                flatten_slot_refs();
                for (std::size_t i = 0; i < slots.size(); ++i)
                {
                    HintSlot&                 slot = slots[i];
                    std::vector<std::string>& types = pending_types[i];
                    std::ranges::sort(types);
                    types.erase(
                        std::unique(types.begin(), types.end()),
                        types.end());
                    if (!types.empty())
                    {
                        TypeHintRec probe;
                        probe.owner_key = slot.owner_key;
                        probe.var_name = slot.var_name;
                        probe.type_keys = types;
                        probe.static_types =
                            type_table.texts_sorted(static_ids_of(slot));
                        probe.source = slot.source;
                        probe.confidence = slot.confidence;
                        types = oracle.points_to(probe);
                    }
                }
                t_hints = std::chrono::steady_clock::now();
            }
        };
    } // namespace propagate_detail

} // namespace cg::analysis
