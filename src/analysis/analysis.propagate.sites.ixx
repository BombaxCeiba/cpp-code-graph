/**
 * @module cg.analysis.propagate.sites
 *
 * @brief 类型集传播上下文继承链的站点层：类 RunCtxSites 放站点行装载、
 *        槽索引与形参槽索引的构建、站点实参到槽的解析。
 *
 * @internal 继承 cg.analysis.propagate.family；预解析与收尾层经继承链
 *           调用这里的成员函数。
 */
export module cg.analysis.propagate.sites;

import std;
import cg.util;
import cg.db.schema;
import cg.db.store;
import cg.db.query.stats;
import cg.db.query.dumpkeys;
import cg.analysis.model;
import cg.analysis.propagate.model;
import cg.analysis.propagate.slots;
import cg.analysis.propagate.family;

export namespace cg::analysis
{

    namespace propagate_detail
    {

        /**
         * @brief 类型集传播上下文的站点层：站点域与槽索引的构建，站点实参槽
         *        与关联键宿主的解析。
         */
        struct RunCtxSites : public RunCtxFamily
        {
            using RunCtxFamily::RunCtxFamily;

            /**
             * @brief 装载站点行与增量输入标记，构建派生闭包机制与符号规范域。
             */
            void init_symbol_domain()
            {
                // 装载走列裁剪投影（sites 去 callee_usr/expr/param 与
                // arg_targets 四列——固定点与写回比对均不消费）。hints
                // 的列裁剪形态按装载路
                // 径二选一：快照恢复成功时只重读脏文件行（含半脏槽的干净半边
                // 文件），其余槽侧状态全部从快照的只读镜像装载；任何失败回退
                // 全表读。
                site_rows = store.load_call_sites_analysis();
                // 增量输入：脏文件集 + 装载期并行标记（与 slots/sites
                // 下标对齐）。
                if (plan != nullptr && plan->active
                    && plan->dirty_files != nullptr)
                {
                    dirty_fids.insert(
                        plan->dirty_files->begin(),
                        plan->dirty_files->end());
                }
                incr_candidate = plan != nullptr && plan->active;
                // 槽键整数化的三个域（等价性见 SlotKey）：key_to_canon 把
                // unique_key 映到规范 id（键是 string_view，指向 shared_rows
                // 行内串——行集在 run 全程稳定），canon_of_id 把任意符号 id
                // 映到同键规范 id（同键多符号首见收敛，与字符串键形态的
                // 合并行为一致），canon_of_key_id 把唯一键的字符串表编号映
                // 到规范 id（类型编号与槽属主编号就是唯一键编号，免取文
                // 本）；var_of 是 var 域（槽装载期封闭；"#ret" 预热——返回
                // 槽名可能不出现在任何槽行）。
                key_to_canon.reserve(shared_rows->size() * 2);
                canon_of_id.reserve(shared_rows->size() * 2);
                canon_of_key_id.reserve(shared_rows->size() * 2);
                for (const cg::db::IndexRow& row : *shared_rows)
                {
                    const auto [kit, kfresh] = key_to_canon.try_emplace(
                        std::string_view{row.unique_key},
                        row.id);
                    canon_of_id.emplace(row.id, kit->second);
                    canon_of_key_id.try_emplace(row.key_id, kit->second);
                }
            }

            /** @brief call_sites 行装载成站点（callee 解析与行内旧键见证）。 */
            void build_sites()
            {
                sites.reserve(site_rows.size());
                // 非空实参目标键：只取目标非空调用点的小投影，按站点编号
                // 并入 arg_types 作为形参槽的类型集元素；不改装载列裁剪，
                // 也不回写调用点行。
                std::unordered_map<std::int64_t, std::string> target_args;
                {
                    const std::vector<cg::db::CallArgTargetRow> rows =
                        cg::db::call_arg_target_rows(store);
                    target_args.reserve(rows.size());
                    for (const cg::db::CallArgTargetRow& r : rows)
                    {
                        target_args.emplace(r.site_id, r.arg_targets);
                    }
                }
                // 文件路径整表一次物化：逐站点单键查询在万级站点上是每行一条
                // SQL 的重复成本；files
                // 表在分析期只读，映射与逐行查询结果一致。
                const std::unordered_map<cg::db::FileId, std::string>
                    file_paths = cg::db::file_path_map(store);
                // 与 sites 对齐的行内旧值（翻转见证）：callee_key
                // 是文本列，无
                // FK，被调用者符号被删/被改键后仍保留上次收敛写入的旧键——解析
                // 翻转（新键 ≠ 旧键）即扇入站点的判据。
                for (const cg::db::CallSiteRow& row : site_rows)
                {
                    const std::string caller = lookup.key_of(row.caller_id);
                    if (caller.empty())
                    {
                        continue;
                    }
                    PropagatedSite site;
                    site.site_id = row.id;
                    site.caller_key = caller;
                    site.caller_owner_key = lookup.owner_key_of(row.caller_id);
                    site.is_virtual = row.is_virtual;
                    site.qualified = row.qualified;
                    site.indirect = row.indirect;
                    site.receiver_name = row.receiver_name;
                    site.receiver_is_this = row.receiver_is_this;
                    site.receiver_owner_key = row.receiver_owner_key;
                    site.file_id = row.file_id;
                    if (const auto fit = file_paths.find(row.file_id);
                        fit != file_paths.end())
                    {
                        site.file = fit->second;
                    }
                    site.line = row.line;
                    // 静态判证面只认 parse 专写的声明列：receiver_types 是
                    // dispatch 写回的静态∪动态并集（披露面），读它会把上轮
                    // 动态类型混进静态根集，接收者可达收窄/封口判定整族失强
                    // （同名库二次全量重算边数膨胀的根因）。
                    site.static_types = parse_string_array(row.receiver_static);
                    site.arg_types = parse_string_array_2d(row.arg_types);
                    if (const auto tit = target_args.find(row.id);
                        tit != target_args.end())
                    {
                        const std::vector<std::string> targets =
                            parse_string_array(tit->second);
                        if (site.arg_types.size() < targets.size())
                        {
                            site.arg_types.resize(targets.size());
                        }
                        for (std::size_t i = 0; i < targets.size(); ++i)
                        {
                            if (targets[i].empty())
                            {
                                continue;
                            }
                            cg::util::push_unique(
                                site.arg_types[i],
                                targets[i]);
                        }
                    }
                    site.arg_vars = parse_string_array(row.arg_vars);
                    // 全局变量实参的 @gvar 域编码统一成 @fld 描述符形式：
                    // 传播侧站点分类与实参槽解析共用 @fld 的属主域分支，
                    // 库内原始列保持 @gvar 文本不变。
                    for (std::string& var : site.arg_vars)
                    {
                        if (!var.starts_with(global_slot_prefix))
                        {
                            continue;
                        }
                        if (const auto global = decode_global_slot(var);
                            global.has_value())
                        {
                            var = encode_field_slot(
                                global->first,
                                global->second);
                        }
                    }
                    site.arg_call_keys = parse_string_array(row.arg_call_keys);
                    site.callee.name = row.callee_name;
                    site.callee.ns = row.callee_ns;
                    site.callee.parent = row.callee_parent;
                    site.callee.sig_hash = row.callee_sig;
                    site.callee.const_method = row.callee_const;
                    site.callee_key = row.callee_key;
                    site.from_template_instance = !row.callee_key.empty();
                    Confidence res = Confidence::Fallback;
                    if (!row.callee_key.empty())
                    {
                        if (const auto exact = lookup.by_key(row.callee_key);
                            exact.has_value())
                        {
                            site.callee_id = exact;
                            site.callee_key = row.callee_key;
                            res = Confidence::High;
                        }
                    }
                    // 加载系 API 名单命中（collect 侧界外放行的 Win32/POSIX
                    // 加载器 站点，或 TU
                    // 内前置声明的同形态）：按名解析一律短路——界外 callee
                    // 本无库内符号，短路防 API 名撞库内同名定义产生假 calls
                    // 边（宁漏勿猜）；站点证据价值在 external 配对，不在边。
                    // 平台回调名单同样短路，但只对被调声明在界外的站点
                    // （callee_external）：声明在界内的名单名字按项目内函数
                    // 处理，交给行为归纳。
                    const bool listed_in_project =
                        !row.callee_external
                        && callback_param_slot(site.callee.name) != 0;
                    if (!site.callee_id.has_value() && !site.callee.name.empty()
                        && !is_dlopen_api(site.callee.name)
                        && platform_callback_slot(
                               site.callee.name,
                               row.callee_external)
                               == 0)
                    {
                        site.callee_id = lookup.resolve(site.callee, res);
                        // 界内的名单名字只认精确档。项目内自己前置声明、库里
                        // 没有定义的名单接口不在符号表里，按键与精确档都找不
                        // 到它；命名空间尾一档不看签名，会把它认成同一命名空
                        // 间里另一个签名的同名函数，连出错误的回调边与交付
                        // 事实。
                        if (listed_in_project && site.callee_id.has_value()
                            && res != Confidence::High)
                        {
                            site.callee_id.reset();
                            res = Confidence::Fallback;
                        }
                        if (site.callee_id.has_value())
                        {
                            site.callee_key = lookup.key_of(*site.callee_id);
                        }
                    }
                    site.callee_resolved = site.callee_id.has_value();
                    site.resolution = res;
                    if (site.is_virtual && site.callee_id.has_value())
                    {
                        site.method_id = site.callee_id;
                        site.method_key = site.callee_key;
                    }
                    site_row_dirty.push_back(
                        incr_candidate && dirty_fids.contains(row.file_id) ? 1
                                                                           : 0);
                    site_row_callee_key.push_back(row.callee_key);
                    sites.push_back(std::move(site));
                }
                t_sites = std::chrono::steady_clock::now();
            }

            /** @brief 形参槽/槽索引构建（整数键域，等价性见 SlotKey 注释）。 */
            void build_slot_index()
            {
                // 形参槽：owner + param_index -> 槽下标；返回槽：owner ->
                // 槽下标。 别名注册与槽 source 解耦：param_index 只有 ParamFlow
                // 行携带（写回 行恒 -1），OutParamFlow 行置信更低时会覆盖槽的
                // source 标签，但形 参身份由序号证明，#p{i} 寻址不受影响（取址
                // 实参依赖此别名触达写回槽）。 形参序号 -> "#p{n}" 的 var 域
                // id（与 param_of 的键值同步注册）：
                // 站点实参解析按序号直查，替代逐实参格式化串构造。
                for (std::size_t i = 0; i < slots.size(); ++i)
                {
                    const HintSlot& slot = slots[i];
                    if (slot.rec.param_index >= 0)
                    {
                        const cg::db::StrId pv = intern_var(
                            std::format("#p{}", slot.rec.param_index));
                        param_var_of.try_emplace(slot.rec.param_index, pv);
                        param_of.emplace(SlotKey{slot.owner_id, pv}, i);
                    }
                }
                for (std::size_t i = 0; i < slots.size(); ++i)
                {
                    slot_index.emplace(
                        SlotKey{slots[i].owner_id, slots[i].rec.var_id},
                        i);
                }
                // add_types 的归并暂存（arena 外的稳定缓冲，跨投递复用容量）：
                // 归并输出不落 arena，append_dedup
                // 命中既有区段时零追加——批/现集 区段即使与 arena
                // 内部重合也只在归并期间被读，追加扩容不影响
                // scratch，旧形态的自环下标换算防护因此不再需要。
                t_slotidx = std::chrono::steady_clock::now();
            }

            /**
             * @brief related 键的宿主规范化（返回槽宿主/@fn 解析，其余原样）。
             */
            [[nodiscard]]
            std::string related_owner_key(std::string_view related);

            /**
             * @brief 站点实参槽解析（裸名在调用方域，@fld
             * 按编码属主域，全局变量实参已在装载期规范成同形）。
             */
            [[nodiscard]]
            std::optional<std::size_t> arg_slot_of(
                const PropagatedSite& site,
                std::size_t           i);
        };

        inline std::string RunCtxSites::related_owner_key(
            std::string_view related)
        {
            if (related.empty())
            {
                return std::string{related};
            }
            // "related 即返回槽宿主" 判定走整数键（owner 解析 + #ret 域
            // id）： 键串解析失败 = 无此宿主 = 无该返回槽，与字符串
            // contains 同义。
            const auto rid = canon_of_key(related);
            if (rid.has_value()
                && slot_index.contains(SlotKey{*rid, ret_var_id}))
            {
                return std::string{related};
            }
            if (related.starts_with("@fn|"))
            {
                Confidence conf = Confidence::Fallback;
                if (const auto id =
                        lookup.resolve(decode_method_ref(related), conf);
                    id.has_value())
                {
                    return lookup.key_of(*id);
                }
            }
            return std::string{related};
        }

        inline std::optional<std::size_t> RunCtxSites::arg_slot_of(
            const PropagatedSite& site,
            std::size_t           i)
        {
            // 实参槽解析：裸变量名在调用方函数域；@fld
            // 描述符 按声明记录域（字段实参与取址槽接收者同一路径，全局
            // 变量实参在装载期已规范为 @fld 编码）。
            if (i >= site.arg_vars.size() || site.arg_vars[i].empty())
            {
                return std::nullopt;
            }
            const std::string& v = site.arg_vars[i];
            if (v.starts_with(field_slot_prefix))
            {
                const auto field = decode_field_slot(v);
                if (!field.has_value())
                {
                    return std::nullopt;
                }
                return find_slot(field->first, field->second);
            }
            return find_slot(site.caller_key, v);
        }
    } // namespace propagate_detail

} // namespace cg::analysis
