/**
 * @module cg.analysis.propagate.family
 *
 * @brief 类型集传播上下文继承链的族层：类 RunCtxFamily 放派生闭包位图、
 *        虚族成员与同位置形参槽的查询、族边静态面裁剪。
 *
 * @internal 继承 cg.analysis.propagate.base；装载、预解析、不动点各层经
 *           继承链调用这里的成员函数。
 */
export module cg.analysis.propagate.family;

import std;
import cg.db.schema;
import cg.db.typeset;
import cg.db.query.members;
import cg.analysis.propagate.symbits;
import cg.analysis.propagate.slots;
import cg.analysis.propagate.base;

export namespace cg::analysis
{

    namespace propagate_detail
    {

        /**
         * @brief 类型集传播上下文的族层：extends 派生闭包、overrides 虚族成员
         *        与形参槽查询、族边的静态面裁剪。
         */
        struct RunCtxFamily : public RunCtxBase
        {
            using RunCtxBase::RunCtxBase;

            /**
             * @brief QI this 证据类型的派生闭包位图（extends
             * 向下取后代，带缓存）。
             */
            [[nodiscard]]
            const SymBits* derived_closure_bits(std::string_view key)
            {
                constexpr std::size_t MAX_CLOSURE_NODES = 256;
                constexpr int         MAX_CLOSURE_DEPTH = 16;
                // QI this 证据的派生闭包（extends 边向下取后代记录）。动态类型
                // ∈ {所在类及其派生}：collect 只发 [所在类]
                // 单键（under-近似），此处 展开后成 over-近似（sound
                // 方向）。截断只少不多：缺候选 = 保守
                // 漏报，不会引入家族外假目标（dispatch 侧家族交拦截面不变）。
                //
                // 位图缓存形态：extends 下行图一次读入内存（首个派生行触发惰性
                // 初始化——语料无该形态行时零成本）；每根的后代闭包按符号 id
                // 位图
                // 化并缓存，行的多类型闭包先按位或合成并集再一次物化。集合与逐
                // 节点 SQL 形态恒等：BFS 同层全展开（同层邻居全部入集），第 d
                // 层 结束时的已见集仅由图结构决定，与邻接序/SQL
                // 行序无关；节点/深度
                // 上限的检查在层间，截断点的已见集同样与序无关。物化改 id 升序
                // 输出（SQL 形态是层序）——消费点装载后统一 sort+unique，终集合
                // 相同即等价。根自身不入集（SQL 形态 out 只含展开的后代）。
                //
                // 特化折算（CRTP 模板基形态）：采集把模板基的 extends 边记在
                // 主模板行上，特化行（实现类 `class Impl : Base<Impl>` 的直
                // 接基）无 extends 出边——只走 extends 边的后代闭包对 IDL 生
                // 成模式结构性失明（闭包只剩跨语言壳，永不含真实现，实测全体
                // 特化行 specializes 边齐全）。特化行实例化主模板、继承其全
                // 部 extends 基类，把 specializes 反向边（主模板 -> 特化行）
                // 并入下行邻接后，闭包按
                // 基类 -> 主模板 -> 特化行 -> 实现类折算出真实现（over-近
                // 似，sound 方向：面变宽只放宽裁剪与披露，不引入新误连）。
                // 空位图单例（根解析 miss 的返回值）保持函数内 static：模块
                // 接口单元里 namespace 域 inline const（动态初始化）变量不发射
                // 定义，跨模块消费方链接 LNK2001（探针实测，勿再上提）。
                static const SymBits EMPTY_BITS{};
                const auto           root = lookup.by_key(key);
                if (!root.has_value())
                {
                    return &EMPTY_BITS;
                }
                if (const auto cached = derived_bits_of.find(*root);
                    cached != derived_bits_of.end())
                {
                    return &cached->second;
                }
                if (!extends_down.has_value())
                {
                    std::unordered_map<std::int64_t, std::vector<std::int64_t>>
                        down;
                    for (const cg::db::EdgeRow& e : cg::db::edges_of_type(
                             store,
                             cg::db::EdgeType::Extends))
                    {
                        down[e.dst].push_back(e.src); // 基类 -> 派生
                    }
                    for (const cg::db::EdgeRow& e : cg::db::edges_of_type(
                             store,
                             cg::db::EdgeType::Specializes))
                    {
                        // 主模板 -> 特化行（结构派生同构，见上方折算说明）。
                        down[e.dst].push_back(e.src);
                    }
                    for (auto& [id, adj] : down)
                    {
                        std::ranges::sort(adj); // 确定性（集合已证与序无关）
                    }
                    extends_down.emplace(std::move(down));
                }
                SymBits                          bits;
                std::unordered_set<std::int64_t> seen{*root};
                std::vector<std::int64_t>        frontier{*root};
                for (int d = 0; d < MAX_CLOSURE_DEPTH && !frontier.empty()
                                && seen.size() <= MAX_CLOSURE_NODES;
                     ++d)
                {
                    std::vector<std::int64_t> next;
                    for (const std::int64_t cur : frontier)
                    {
                        const auto it = extends_down->find(cur);
                        if (it == extends_down->end())
                        {
                            continue;
                        }
                        for (const std::int64_t derived : it->second)
                        {
                            if (!seen.insert(derived).second)
                            {
                                continue;
                            }
                            next.push_back(derived);
                        }
                    }
                    frontier = std::move(next);
                }
                for (const std::int64_t id : seen)
                {
                    if (id != *root)
                    {
                        bits.set(id);
                    }
                }
                return &derived_bits_of.emplace(*root, std::move(bits))
                            .first->second;
            }

            /** @brief 邻接表的每个节点列表排序（确定性）。 */
            template <typename Table>
            static void sort_adj(Table& table)
            {
                for (auto& [id, adj] : table)
                {
                    std::ranges::sort(adj);
                }
            }

            /**
             * @brief 方法的覆盖族成员（自身 + overrides 双向传递闭包）。
             *
             * @internal 与 dispatch 端 Hierarchy::override_family 同语义：
             *           虚调用的被调方法解析到接口/基类声明时，写回证据在
             *           各 override 实现的形参槽上——族并集沿 overrides 边
             *           取全体成员，绝不顺调用链跨函数取值（误连边界）。
             *           逐方法记忆化；成员按规范 id 升序输出（确定性）。
             */
            [[nodiscard]]
            const std::vector<std::int64_t>* virtual_family_members(
                std::int64_t canon)
            {
                if (const auto cached = virtual_family_of.find(canon);
                    cached != virtual_family_of.end())
                {
                    return &cached->second;
                }
                if (!overrides_adj.has_value())
                {
                    std::unordered_map<std::int64_t, std::vector<std::int64_t>>
                        fwd; // override 方法 -> 被覆盖的基方法
                    std::unordered_map<std::int64_t, std::vector<std::int64_t>>
                        bwd; // 基方法 -> override
                    for (const cg::db::EdgeRow& e : cg::db::edges_of_type(
                             store,
                             cg::db::EdgeType::Overrides))
                    {
                        const auto s = canon_of_id.find(e.src);
                        const auto d = canon_of_id.find(e.dst);
                        if (s == canon_of_id.end() || d == canon_of_id.end())
                        {
                            continue; // 边端符号已删（悬空键）——宁漏勿错
                        }
                        fwd[s->second].push_back(d->second);
                        bwd[d->second].push_back(s->second);
                    }
                    sort_adj(fwd);
                    sort_adj(bwd);
                    overrides_adj.emplace(std::move(fwd), std::move(bwd));
                }
                std::vector<std::int64_t>        family{canon};
                std::unordered_set<std::int64_t> seen{canon};
                std::vector<std::int64_t>        frontier{canon};
                while (!frontier.empty())
                {
                    // 新成员只入 next：范围 for 迭代 frontier 期间对同一
                    // vector 做 push_back 属未定义行为（重分配使缓存的
                    // 结束迭代器悬空），且逐轮换防才能展开多级链的全
                    // 闭包——与 derived_closure_bits 的分层 BFS 同范式。
                    std::vector<std::int64_t> next;
                    for (const std::int64_t cur : frontier)
                    {
                        for (const auto* table :
                             {&overrides_adj->first, &overrides_adj->second})
                        {
                            const auto it = table->find(cur);
                            if (it == table->end())
                            {
                                continue;
                            }
                            for (const std::int64_t other : it->second)
                            {
                                if (!seen.insert(other).second)
                                {
                                    continue;
                                }
                                family.push_back(other);
                                next.push_back(other);
                            }
                        }
                    }
                    frontier = std::move(next);
                }
                std::ranges::sort(family);
                return &virtual_family_of.emplace(canon, std::move(family))
                            .first->second;
            }

            /**
             * @brief 虚族并集的 pi 对位形参槽（族内全部有体成员槽）。
             *
             * @internal 直连槽无写回行时的回退查询源：族成员的 override
             *           实现形参序与声明一致（C++ 覆写契约），同位置槽直查
             *           param_of；槽存在即有体（形参数据行只在函数体采集时
             *           发射），无体声明成员与库外实现天然无槽不收录。成
             *           员自身的写回行不是门槛——转发出参形态（体内无
             *           `*pp=` 直写、指针转发给工厂/静态 Create）的实现类
             *           槽终态里有转发链带来的真类型，may 并集不区分证据
             *           的获取路径（旧门槛把这类真实现挡在族并集外，真类
             *           型只能靠污染并集捎带到达——污染被静态面裁剪后站点
             *           即饿死）。空槽成员照常收录：投递段按源槽空集跳过，
             *           与无行成员零差别。逐 (方法 × 形参位) 记忆化。
             */
            [[nodiscard]]
            const std::vector<std::uint32_t>* virtual_family_param_slots(
                std::int64_t  canon,
                cg::db::StrId pv)
            {
                const SlotKey key{canon, pv};
                if (const auto cached = virtual_family_params_of.find(key);
                    cached != virtual_family_params_of.end())
                {
                    return &cached->second;
                }
                std::vector<std::uint32_t>       member_slots;
                const std::vector<std::int64_t>& family =
                    *virtual_family_members(canon);
                for (const std::int64_t member : family)
                {
                    if (member == canon)
                    {
                        continue; // 自身槽即直连槽，直连判定已失败
                    }
                    const auto it = param_of.find(SlotKey{member, pv});
                    if (it == param_of.end())
                    {
                        continue;
                    }
                    member_slots.push_back(
                        static_cast<std::uint32_t>(it->second));
                }
                std::ranges::sort(member_slots); // 确定性（param_of 值唯一）
                return &virtual_family_params_of
                            .emplace(key, std::move(member_slots))
                            .first->second;
            }

            /**
             * @brief 虚族扇投的 pi 对位形参槽（族内全部有体成员）。
             *
             * @internal 实参→形参流直连失败（被调解析到接口/基类声明，
             *           声明无函数体无槽）时的扇投目标集：族成员的
             *           override 实现形参序与声明一致（C++ 覆写契约），
             *           同位置槽直查 param_of；槽存在即有函数体（形参数
             *           据行只在函数体采集时发射），无体声明成员天然无槽
             *           不投。与写回族查询（virtual_family_param_slots）的门槛
             *           差异：入参方向只要能投证据就投，不要求写回行。
             *           逐 (方法 × 形参位) 记忆化。
             */
            [[nodiscard]]
            const std::vector<std::uint32_t>* virtual_family_body_param_slots(
                std::int64_t  canon,
                cg::db::StrId pv)
            {
                const SlotKey key{canon, pv};
                if (const auto cached = virtual_family_body_params_of.find(key);
                    cached != virtual_family_body_params_of.end())
                {
                    return &cached->second;
                }
                std::vector<std::uint32_t>       member_slots;
                const std::vector<std::int64_t>& family =
                    *virtual_family_members(canon);
                for (const std::int64_t member : family)
                {
                    if (member == canon)
                    {
                        continue; // 自身槽即直连槽，直连判定已失败
                    }
                    if (lookup.is_pure_virtual_symbol(member))
                    {
                        // 纯虚声明成员（多级链的中间层）的形参行照常发射
                        // 但槽是传播死胡同——扇投只进有体实现。
                        continue;
                    }
                    const auto it = param_of.find(SlotKey{member, pv});
                    if (it == param_of.end())
                    {
                        continue;
                    }
                    member_slots.push_back(
                        static_cast<std::uint32_t>(it->second));
                }
                std::ranges::sort(member_slots); // 确定性（param_of 值唯一）
                return &virtual_family_body_params_of
                            .emplace(key, std::move(member_slots))
                            .first->second;
            }

            /** @brief 族并集批类型对目标槽静态面的判定三态（面惰性构建，
             *        三态见嵌套类型 FamilyFace）。 */
            [[nodiscard]]
            FamilyFace family_face_of(std::uint32_t dst, std::int32_t type_id)
            {
                FamilyClip& c = slot_family_clip[dst];
                if (!c.init)
                {
                    c.init = true;
                    const std::span<const cg::db::TypeId> statics =
                        static_ids_of(slots[dst]);
                    if (!statics.empty())
                    {
                        bool    resolvable = true;
                        bool    face_any = false;
                        SymBits bits;
                        // 静态类型编号就是唯一键的字符串表编号：按编号直
                        // 查规范符号 id（查不到 = 键不在符号域）。
                        for (const cg::db::TypeId tid : statics)
                        {
                            const auto kit = canon_of_key_id.find(tid);
                            if (kit == canon_of_key_id.end())
                            {
                                // 键不在符号域 = 证明界立不起来，整体不裁
                                // （保守保持 may）。
                                resolvable = false;
                                break;
                            }
                            const auto sid = kit->second;
                            if (lookup.is_template_symbol(sid))
                            {
                                // 模板记录（壳主模板）不是出参位的语义类
                                // 型面——其语义面是模板实参 T（采集侧已把
                                // 壳 pointee 实参键追加进静态面）：壳键自
                                // 身跳过、由实参键立界，壳槽的族并集投递
                                // 不再无界扩散；纯壳面（无实参键，旧库/
                                // 剥不出实参）剥壳后为空，按空面整体不裁。
                                continue;
                            }
                            bits.set(sid); // 闭包不含根，自身补位
                            bits.or_with(
                                *derived_closure_bits(type_table.text_of(tid)));
                            face_any = true;
                        }
                        if (resolvable && face_any)
                        {
                            c.clip = true;
                            c.allowed = std::move(bits);
                        }
                    }
                }
                // 类型编号就是唯一键的字符串表编号：按编号直查规范符号
                // id（类型键不是符号的唯一键时查不到，与按键串查同义）。
                const auto kit = canon_of_key_id.find(type_id);
                if (kit == canon_of_key_id.end())
                {
                    return FamilyFace::kUnresolvable;
                }
                const auto sid = kit->second;
                if (!c.clip)
                {
                    return FamilyFace::kAllowed;
                }
                return c.allowed.test(sid) ? FamilyFace::kAllowed
                                           : FamilyFace::kClipped;
            }

            /**
             * @brief 族并集批按目标槽静态面过滤（结果落
             *        family_clip_scratch，空 = 零投递）。
             *
             * @internal 面内类型进结果，面外（可解析）类型另存：批内有
             *           任一面内类型时只交面内那部分（与它们在批内的先后
             *           无关——批按编号升序，面内面外的先后不固定）。
             *           guard=true（扇投通道，批=实参证据并集）时全批面
             *           外整体不裁——allowed 面是闭包近似，缺边形态（模
             *           板特化基等未折算面）会把真实现整批判界外，零投
             *           递饿死唯一决议比 may 漏投代价高（宁漏勿饿的对称
             *           守卫，与"解析失败整体不裁"同一方向）；guard=false
             *           （写回通道）保持严格裁剪——写回边按族成员逐边
             *           投递、批是成员单类型集，逐边启用守卫会使任何界
             *           外成员类型都整边放行，裁剪退化为不裁（静态面保
             *           证的唯一决议被 may 并集稀释），写回侧的饿死形态
             *           由闭包折算（specializes 反向边）根治。全批不可
             *           解析时照旧零投递。
             */
            void family_clip_batch(
                std::uint32_t                 dst,
                std::span<const std::int32_t> batch,
                bool                          guard);
        };

        inline void RunCtxFamily::family_clip_batch(
            std::uint32_t                 dst,
            std::span<const std::int32_t> batch,
            bool                          guard)
        {
            family_clip_scratch.clear();
            family_offface_scratch.clear();
            for (const std::int32_t t : batch)
            {
                switch (family_face_of(dst, t))
                {
                case FamilyFace::kAllowed:
                    family_clip_scratch.push_back(t);
                    break;
                case FamilyFace::kClipped:
                    family_offface_scratch.push_back(t);
                    break;
                case FamilyFace::kUnresolvable:
                    break; // 决议端无法消费——不投递
                }
            }
            if (family_clip_scratch.empty() && guard)
            {
                family_clip_scratch.swap(family_offface_scratch);
            }
        }
    } // namespace propagate_detail

} // namespace cg::analysis
