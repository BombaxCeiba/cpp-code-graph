/**
 * @module cg.graph.traverse.dispatchidx
 *
 * @brief 走查域的边类型常量与派发证据装载：DispatchIndex
 * 及其行/键/目标/证据结构。
 */
export module cg.graph.traverse.dispatchidx;

import std;
import cg.util;
import cg.db;
import cg.graph.traverse.model;

export namespace cg::graph
{

    namespace detail
    {

        /** @internal 边类型集合一律静态数组：绝不用悬垂初始化列表上的临时
         * span。 */
        inline constexpr cg::db::EdgeType CALLS_TYPES[] = {
            cg::db::EdgeType::Calls};
        inline constexpr cg::db::EdgeType IMPACT_TYPES[] = {
            cg::db::EdgeType::Calls,
            cg::db::EdgeType::Extends,
            cg::db::EdgeType::Uses};
        inline constexpr cg::db::EdgeType OVERRIDE_TYPES[] = {
            cg::db::EdgeType::Overrides};
        inline constexpr cg::db::EdgeType USES_TYPES[] = {
            cg::db::EdgeType::Uses};
        inline constexpr cg::db::EdgeType CHANGES_UP_TYPES[] = {
            cg::db::EdgeType::Calls,
            cg::db::EdgeType::Extends,
            cg::db::EdgeType::Uses};
        /**
         * @internal Additive 旧模式（诊断退路）的类型集：静态边与
         * virtual_dispatch 并存；默认 Precise 走按站点的独立路径。
         */
        inline constexpr cg::db::EdgeType DISPATCH_TYPES[] = {
            cg::db::EdgeType::Calls,
            cg::db::EdgeType::VirtualDispatch};
        inline constexpr cg::db::EdgeType IMPACT_DISPATCH_TYPES[] = {
            cg::db::EdgeType::Calls,
            cg::db::EdgeType::Extends,
            cg::db::EdgeType::Uses,
            cg::db::EdgeType::VirtualDispatch};

        /** @internal 继承链上溯深度上限（与 analysis.dispatch
         * 的祖先距离一致）。 */
        inline constexpr int OVERRIDE_ANCESTOR_LIMIT = 16;

        /**
         * @internal 延迟收敛：库级派发滞后文件数（meta dispatch_stale）。
         * DispatchIndex 构造点与不构造索引、直接从库读 vd 边的路径
         * （Additive 模式）都经本函数取同一标注。
         */
        [[nodiscard]]
        inline auto dispatch_stale_count(cg::db::GraphStore& store)
            -> std::int64_t
        {
            return cg::util::parse_bounded(store.meta("dispatch_stale"), 0);
        }

        /** @internal 查询侧读取的一条 virtual_dispatch 或 indirect_calls 边。
         */
        struct DispatchEdgeRow
        {
            cg::db::SymId  src = 0;
            cg::db::SymId  dst = 0;
            cg::db::FileId site_file = 0;
            int            site_line = 0;
            double         confidence = 0.0;
            std::uint32_t  attrs = 0;
            std::int64_t   occurrences = 1;
        };

        /** @internal 调用点键：caller + 文件 + 行（edges 表无 column）。 */
        struct DispatchSiteKey
        {
            cg::db::SymId  caller = 0;
            cg::db::FileId file = 0;
            int            line = 0;
            auto           operator<=>(const DispatchSiteKey&) const = default;
        };

        /** @internal 某调用点上的一个正面派发目标。 */
        struct DispatchTargetRef
        {
            cg::db::SymId target = 0;
            double        confidence = 0.0;
            std::uint32_t attrs = 0;
        };

        /** @internal 某调用点上的派发证据汇总。 */
        struct DispatchSiteEvidence
        {
            std::vector<DispatchTargetRef> positive; // confidence > floor
        };

        /**
         * @brief 查询侧派发证据索引：一次扫描全部 virtual_dispatch 边，并
         *        装载 indirect_calls 边。
         *
         * @internal
         * - 调用点键 `(caller, file, line)` 用于“该调用点有没有证据”与静态
         *   CALLS 边的替换判定；
         * - 按目标/来源的索引用于把正面派发边作为一等调用关系加入 BFS；
         * - 间接调用边按来源/终点另建索引；精确档与候选档严格按属性位
         *   （indirect_exact/indirect_candidate）区分，不按把握数值猜；
         * - `ancestors` 缓存 override 祖先闭包（派生 -> 基，深度上限 16），
         *   供方向性实现集 `impl_set` 判定。纯虚成员不算实现。
         *
         * 低于置信下限（含 0.0 家族标记）的边不进入 positive——Fallback 模式
         * 只按站点有无 positive 证据做状态标注，绝不改变归属集合。
         */
        class DispatchIndex
        {
        public:
            explicit DispatchIndex(cg::db::GraphStore& store) : store_(&store)
            {
                // 延迟收敛的诚实性闸（设计评审修正）：构造点即感知滞后，
                // 消费方（BFS/trace/hook 注入/CLI 渲染）都从这里读标注，
                // 绝不静默吃旧派发数据。meta 缺席/非法 = 0（与已收敛同义）。
                stale_files_ = dispatch_stale_count(store);
                for (const cg::db::EdgeRow& e : cg::db::edges_of_type(
                         store,
                         cg::db::EdgeType::VirtualDispatch))
                {
                    const std::size_t idx = edges_.size();
                    edges_.push_back(
                        {.src = e.src,
                         .dst = e.dst,
                         .site_file = e.site_file,
                         .site_line = e.site_line,
                         .confidence = e.confidence,
                         .attrs = e.attrs});
                    by_src_[e.src].push_back(idx);
                    by_dst_[e.dst].push_back(idx);
                    DispatchSiteEvidence& ev = sites_[{
                        .caller = e.src,
                        .file = e.site_file,
                        .line = e.site_line}];
                    if (e.confidence >= kDispatchConfidenceFloor)
                    {
                        ev.positive.push_back(
                            {.target = e.dst,
                             .confidence = e.confidence,
                             .attrs = e.attrs});
                    }
                }
                for (const cg::db::EdgeRow& e : cg::db::edges_of_type(
                         store,
                         cg::db::EdgeType::IndirectCalls))
                {
                    if (indirect_tier_of(e.attrs) == IndirectTier::None)
                    {
                        continue;
                    }
                    const std::size_t idx = indirect_edges_.size();
                    indirect_edges_.push_back(
                        {.src = e.src,
                         .dst = e.dst,
                         .site_file = e.site_file,
                         .site_line = e.site_line,
                         .confidence = e.confidence,
                         .attrs = e.attrs,
                         .occurrences = e.occurrences});
                    indirect_by_src_[e.src].push_back(idx);
                    indirect_by_dst_[e.dst].push_back(idx);
                }
                for (auto& [key, ev] : sites_)
                {
                    std::ranges::sort(
                        ev.positive,
                        [](const DispatchTargetRef& a,
                           const DispatchTargetRef& b)
                        {
                            if (a.target != b.target)
                            {
                                return a.target < b.target;
                            }
                            return a.confidence > b.confidence;
                        });
                }
                sort_all_slots_(edges_, by_src_, /*by_dst=*/true);
                sort_all_slots_(edges_, by_dst_, /*by_dst=*/false);
                sort_all_slots_(
                    indirect_edges_,
                    indirect_by_src_,
                    /*by_dst=*/true);
                sort_all_slots_(
                    indirect_edges_,
                    indirect_by_dst_,
                    /*by_dst=*/false);
            }

            [[nodiscard]]
            auto evidence_at(
                cg::db::SymId  caller,
                cg::db::FileId file,
                int            line) const -> const DispatchSiteEvidence&
            {
                static const DispatchSiteEvidence EMPTY{};
                const auto                        it =
                    sites_.find({.caller = caller, .file = file, .line = line});
                return it == sites_.end() ? EMPTY : it->second;
            }

            [[nodiscard]]
            auto outgoing(cg::db::SymId src) const
                -> std::span<const std::size_t>
            {
                return lookup(by_src_, src);
            }

            [[nodiscard]]
            auto incoming(cg::db::SymId dst) const
                -> std::span<const std::size_t>
            {
                return lookup(by_dst_, dst);
            }

            [[nodiscard]]
            auto edge(std::size_t idx) const -> const DispatchEdgeRow&
            {
                return edges_[idx];
            }

            [[nodiscard]]
            auto indirect_outgoing(cg::db::SymId src) const
                -> std::span<const std::size_t>
            {
                return lookup(indirect_by_src_, src);
            }

            [[nodiscard]]
            auto indirect_incoming(cg::db::SymId dst) const
                -> std::span<const std::size_t>
            {
                return lookup(indirect_by_dst_, dst);
            }

            [[nodiscard]]
            auto indirect_edge(std::size_t idx) const -> const DispatchEdgeRow&
            {
                return indirect_edges_[idx];
            }

            /**
             * @brief 派发数据滞后于索引的文件数（延迟收敛；>0 = 本索引
             *        吃到的是编辑前派发事实，消费方必须标注）。
             */
            [[nodiscard]]
            auto stale_files() const -> std::int64_t
            {
                return stale_files_;
            }

            /** @brief 纯虚符号没有可执行实现。 */
            [[nodiscard]]
            auto is_pure(cg::db::SymId id) const -> bool
            {
                if (const auto it = pure_.find(id); it != pure_.end())
                {
                    return it->second;
                }
                bool pure = false;
                if (const auto row = cg::db::get_symbol(*store_, id))
                {
                    pure =
                        (row->flags & cg::db::sym_flags::is_pure_virtual) != 0;
                }
                pure_.emplace(id, pure);
                return pure;
            }

            /**
             * @brief T 的传递 override 祖先（派生 -> 基；不含 T 自身）。
             */
            [[nodiscard]]
            auto ancestors(cg::db::SymId id) const
                -> const std::unordered_set<cg::db::SymId>&
            {
                if (const auto it = ancestors_.find(id); it != ancestors_.end())
                {
                    return it->second;
                }
                std::unordered_set<cg::db::SymId> out;
                std::vector<cg::db::SymId>        frontier{id};
                for (int depth = 0;
                     depth < OVERRIDE_ANCESTOR_LIMIT && !frontier.empty();
                     ++depth)
                {
                    std::vector<cg::db::SymId> next;
                    // 整层 overrides 出边一批 IN 查询（逐节点版折叠）；
                    // 结果是集合，无顺序依赖。
                    const std::vector<cg::db::EdgeAggBySym> rows =
                        cg::db::edges_from_batch(
                            *store_,
                            frontier,
                            OVERRIDE_TYPES);
                    for (const cg::db::SymId cur : frontier)
                    {
                        const auto [begin, end] = std::ranges::equal_range(
                            rows,
                            cur,
                            {},
                            &cg::db::EdgeAggBySym::self);
                        for (const auto& hit :
                             std::ranges::subrange{begin, end})
                        {
                            const cg::db::EdgeAggRow& e = hit.row;
                            if (e.other != id && out.insert(e.other).second)
                            {
                                next.push_back(e.other);
                            }
                        }
                    }
                    frontier = std::move(next);
                }
                return ancestors_.emplace(id, std::move(out)).first->second;
            }

            /**
             * @brief candidate ∈ impl_set(owner) ⇔ candidate == owner
             * 且非纯虚， 或 owner 在 candidate 的 override 祖先链上。
             */
            [[nodiscard]]
            auto in_impl_set(cg::db::SymId owner, cg::db::SymId candidate) const
                -> bool
            {
                if (candidate == owner)
                {
                    return !is_pure(owner);
                }
                return ancestors(candidate).contains(owner);
            }

            /**
             * @brief 该静态 CALLS 边是否被同一调用点上的正面派发证据替换。
             *
             * 守卫：CALLS 边必须标记为虚调用，且证据目标至少有一个属于
             * `impl_set(CALLS.dst)`——同一行的非虚调用或另一家族的调用不被误删。
             */
            [[nodiscard]]
            auto suppresses_calls(const cg::db::EdgeRow& e) const -> bool
            {
                if (e.type != cg::db::EdgeType::Calls)
                {
                    return false;
                }
                if ((e.attrs & cg::db::edge_attrs::dispatch_virtual) == 0)
                {
                    return false;
                }
                for (const DispatchTargetRef& t :
                     evidence_at(e.src, e.site_file, e.site_line).positive)
                {
                    if (in_impl_set(e.dst, t.target))
                    {
                        return true;
                    }
                }
                return false;
            }

        private:
            [[nodiscard]]
            static auto lookup(
                const std::map<cg::db::SymId, std::vector<std::size_t>>& index,
                cg::db::SymId id) -> std::span<const std::size_t>
            {
                const auto it = index.find(id);
                if (it == index.end())
                {
                    return {};
                }
                return std::span<const std::size_t>{it->second};
            }

            /**
             * @brief 就地排序一组边槽：首键 by_dst ? dst : src，置信度降序，
             *        站点（文件，行）作次键与末键。
             */
            template <class Rows>
            static void sort_edge_slots_(
                const Rows&               rows,
                std::vector<std::size_t>& list,
                bool                      by_dst)
            {
                std::ranges::sort(
                    list,
                    [&rows, by_dst](std::size_t a, std::size_t b)
                    {
                        const DispatchEdgeRow& x = rows[a];
                        const DispatchEdgeRow& y = rows[b];
                        const cg::db::SymId    kx = by_dst ? x.dst : x.src;
                        const cg::db::SymId    ky = by_dst ? y.dst : y.src;
                        if (kx != ky)
                        {
                            return kx < ky;
                        }
                        if (x.confidence != y.confidence)
                        {
                            return x.confidence > y.confidence;
                        }
                        if (x.site_file != y.site_file)
                        {
                            return x.site_file < y.site_file;
                        }
                        return x.site_line < y.site_line;
                    });
            }

            /** @brief 对一张按符号分桶的索引表逐桶排序。 */
            template <class Rows>
            static void sort_all_slots_(
                const Rows&                                        rows,
                std::map<cg::db::SymId, std::vector<std::size_t>>& index,
                bool                                               by_dst)
            {
                for (auto& [id, list] : index)
                {
                    (void)id;
                    sort_edge_slots_(rows, list, by_dst);
                }
            }

            cg::db::GraphStore*                               store_;
            std::vector<DispatchEdgeRow>                      edges_;
            std::vector<DispatchEdgeRow>                      indirect_edges_;
            std::map<DispatchSiteKey, DispatchSiteEvidence>   sites_;
            std::map<cg::db::SymId, std::vector<std::size_t>> by_src_;
            std::map<cg::db::SymId, std::vector<std::size_t>> by_dst_;
            std::map<cg::db::SymId, std::vector<std::size_t>> indirect_by_src_;
            std::map<cg::db::SymId, std::vector<std::size_t>> indirect_by_dst_;
            /** @brief 构造时读到的 dispatch_stale meta（滞后文件数）。 */
            std::int64_t stale_files_ = 0;
            mutable std::map<cg::db::SymId, std::unordered_set<cg::db::SymId>>
                                                  ancestors_;
            mutable std::map<cg::db::SymId, bool> pure_;
        };

        /** @internal 状态优先级：证明 > 直接静态 > 家族估算。 */
        [[nodiscard]]
        inline auto status_rank(DispatchStatus s) -> int
        {
            switch (s)
            {
            case DispatchStatus::Inferred:
                return 0;
            case DispatchStatus::None:
                return 1;
            case DispatchStatus::FamilyEstimate:
                return 2;
            }
            return 3;
        }

        /** @internal 同深度内对同一对端的一条候选关系。 */
        struct WalkContribution
        {
            cg::db::SymId    other = 0;
            cg::db::EdgeType via = cg::db::EdgeType::Calls;
            cg::db::SymId    via_id = 0; // 展开来源（当前 frontier 符号）
            cg::db::SymId    origin = 0; // 链途经的种子
            std::int64_t     occurrences = 0;
            DispatchStatus   status = DispatchStatus::None;
            double           confidence = 1.0;
            double           dispatch_confidence = 0.0;
            std::uint32_t    attrs = 0;
            bool             has_dispatch = false;
            DispatchSource   dispatch_source = DispatchSource::None;
            IndirectTier     indirect_tier = IndirectTier::None;
            std::optional<cg::db::FileId> inst_site_file{};
            int                           inst_site_line = 0;
        };

        /**
         * @brief 合并优先级：候选档间接链路最低，其次家族估算、静态、
         *        正面推断。
         */
        [[nodiscard]]
        inline auto contribution_rank(const WalkContribution& c) -> int
        {
            if (c.indirect_tier == IndirectTier::Candidate)
            {
                return 3;
            }
            return status_rank(c.status);
        }

        /**
         * @brief 给来自候选档间接链路的贡献或跳盖上候选标记。
         *
         * 候选链条目只做回退模式下的降档披露：状态降为 None、不参与归属
         * 与风险计算，证据把握沿链取最小；走查贡献另外清掉虚派发标记。
         */
        template <class C>
        [[nodiscard]]
        inline auto mark_candidate_chain(
            C      c,
            bool   cur_candidate,
            double cur_candidate_confidence) -> C
        {
            if (!cur_candidate && c.indirect_tier != IndirectTier::Candidate)
            {
                return c;
            }
            const double base = c.dispatch_confidence > 0.0
                                    ? c.dispatch_confidence
                                    : c.confidence;
            c.indirect_tier = IndirectTier::Candidate;
            c.status = DispatchStatus::None;
            if constexpr (requires { c.has_dispatch; })
            {
                c.has_dispatch = false;
            }
            c.dispatch_confidence =
                cur_candidate ? std::min(cur_candidate_confidence, base) : base;
            return c;
        }

        /**
         * @brief 取出当前展开节点的候选链路状态：是否位于候选链路及其
         *        链路把握。
         *
         * @internal 节点未记录（种子或非候选条目）时返回 {false, 0.0}。
         */
        template <class NodeMap>
        [[nodiscard]]
        inline auto candidate_link_state(const NodeMap& nodes, cg::db::SymId id)
            -> std::pair<bool, double>
        {
            const auto it = nodes.find(id);
            if (it == nodes.end()
                || it->second.indirect_tier != IndirectTier::Candidate)
            {
                return {false, 0.0};
            }
            return {true, it->second.dispatch_confidence};
        }

        /** @internal 同状态候选的显式决胜：置信度、展开来源、边型。 */
        [[nodiscard]]
        inline auto contribution_preferred(
            const WalkContribution& a,
            const WalkContribution& b) -> bool
        {
            if (a.confidence != b.confidence)
            {
                return a.confidence > b.confidence;
            }
            if (a.via_id != b.via_id)
            {
                return a.via_id < b.via_id;
            }
            return static_cast<int>(a.via) < static_cast<int>(b.via);
        }

        /** @internal 保留同对端更早出现的精确实例站点坐标。 */
        [[nodiscard]]
        inline auto earlier_inst_site(
            std::optional<cg::db::FileId> af,
            int                           al,
            std::optional<cg::db::FileId> bf,
            int bl) -> std::pair<std::optional<cg::db::FileId>, int>
        {
            if (!af.has_value())
            {
                return {bf, bl};
            }
            if (!bf.has_value())
            {
                return {af, al};
            }
            if (std::pair{*bf, bl} < std::pair{*af, al})
            {
                return {bf, bl};
            }
            return {af, al};
        }

        /** @internal 把候选并入当前深度的最佳关系表。 */
        inline void consider_contribution(
            std::map<cg::db::SymId, WalkContribution>& best,
            WalkContribution                           c)
        {
            const auto it = best.find(c.other);
            if (it == best.end())
            {
                best.emplace(c.other, c);
                return;
            }
            WalkContribution& cur = it->second;
            const int         c_rank = contribution_rank(c);
            const int         cur_rank = contribution_rank(cur);
            if (c_rank < cur_rank)
            {
                cur = c;
                return;
            }
            if (c_rank == cur_rank)
            {
                const std::int64_t total = cur.occurrences + c.occurrences;
                const auto [sf, sl] = earlier_inst_site(
                    cur.inst_site_file,
                    cur.inst_site_line,
                    c.inst_site_file,
                    c.inst_site_line);
                if (contribution_preferred(c, cur))
                {
                    cur = c;
                }
                cur.occurrences = total;
                cur.inst_site_file = sf;
                cur.inst_site_line = sl;
            }
        }

        /**
         * @brief 把一条贡献按当前展开节点的候选链路标记后并入最佳关系表。
         */
        inline void consider_walk(
            std::map<cg::db::SymId, WalkContribution>& best,
            WalkContribution                           c,
            bool                                       cur_candidate,
            double                                     cur_candidate_confidence)
        {
            consider_contribution(
                best,
                mark_candidate_chain(
                    c,
                    cur_candidate,
                    cur_candidate_confidence));
        }

        /**
         * @brief 由一条可见的间接调用边构造关系贡献（尚未盖候选链路标记）。
         *
         * @internal other 是关系对端，via_id 是展开来源符号，origin 是链
         *           途经的种子。
         */
        [[nodiscard]]
        inline auto indirect_contribution(
            const DispatchEdgeRow& d,
            IndirectTier           tier,
            cg::db::SymId          other,
            cg::db::SymId          via_id,
            cg::db::SymId          origin) -> WalkContribution
        {
            return {
                .other = other,
                .via = cg::db::EdgeType::IndirectCalls,
                .via_id = via_id,
                .origin = origin,
                .occurrences = d.occurrences,
                .status = indirect_dispatch_status(tier),
                .confidence = d.confidence,
                .dispatch_confidence =
                    indirect_evidence_confidence(tier, d.confidence),
                .attrs = d.attrs,
                .dispatch_source = DispatchSource::IndirectCalls,
                .indirect_tier = tier};
        }

        /**
         * @brief 把当前符号的间接调用边并入最佳关系表。
         *
         * 精确档始终作为推断调用关系；候选档只在回退模式按候选降档披露。
         */
        inline void contribute_indirect(
            std::map<cg::db::SymId, WalkContribution>& best,
            const DispatchIndex&                       dispatch,
            cg::db::SymId                              cur,
            cg::db::SymId                              cur_origin,
            bool                                       outgoing,
            DispatchMode                               mode,
            bool                                       cur_candidate,
            double                                     cur_candidate_confidence)
        {
            const std::span<const std::size_t> list =
                outgoing ? dispatch.indirect_outgoing(cur)
                         : dispatch.indirect_incoming(cur);
            for (const std::size_t idx : list)
            {
                const DispatchEdgeRow& d = dispatch.indirect_edge(idx);
                const IndirectTier tier = visible_indirect_tier(d.attrs, mode);
                if (tier == IndirectTier::None)
                {
                    continue;
                }
                consider_walk(
                    best,
                    indirect_contribution(
                        d,
                        tier,
                        outgoing ? d.dst : d.src,
                        cur,
                        cur_origin),
                    cur_candidate,
                    cur_candidate_confidence);
            }
        }

        /** @internal 寻路前沿的一条候选跳。 */
        struct TraceCandidate
        {
            cg::db::SymId    dst = 0;
            cg::db::EdgeType via = cg::db::EdgeType::Calls;
            DispatchStatus   status = DispatchStatus::None;
            double           confidence = 1.0;
            cg::db::FileId   site_file = 0;
            int              site_line = 0;
            bool             dispatch_first = false;
            DispatchSource   dispatch_source = DispatchSource::None;
            IndirectTier     indirect_tier = IndirectTier::None;
            double           dispatch_confidence = 0.0;
        };

        /** @internal 把候选跳记录成逐跳结果。 */
        [[nodiscard]]
        inline auto trace_hop_for(const TraceCandidate& c) -> TraceHop
        {
            return {
                .id = c.dst,
                .via = c.via,
                .dispatch_status = c.status,
                .confidence = c.confidence,
                .site_file = c.site_file,
                .site_line = c.site_line,
                .dispatch_source = c.dispatch_source,
                .indirect_tier = c.indirect_tier,
                .dispatch_confidence = c.dispatch_confidence};
        }

        /** @internal 精确寻路的搜索状态：已访问集合、前驱与逐跳记录。 */
        struct TraceSearch
        {
            std::unordered_map<cg::db::SymId, cg::db::SymId> parent;
            std::unordered_map<cg::db::SymId, TraceHop>      parent_hop;
            std::unordered_set<cg::db::SymId>                visited;
            std::vector<cg::db::SymId>                       next;

            explicit TraceSearch(cg::db::SymId from) : visited{from} {}

            /**
             * @brief 接受一条候选跳：登记前驱与逐跳记录，非目标则加入下一层。
             *
             * @param cur 展开来源符号。
             * @param c   候选跳（已盖候选链路标记）。
             * @param to  寻路目标符号。
             * @return 该跳是否被接受且命中目标。
             */
            [[nodiscard]]
            auto accept(
                cg::db::SymId         cur,
                const TraceCandidate& c,
                cg::db::SymId         to) -> bool
            {
                if (visited.contains(c.dst))
                {
                    return false;
                }
                visited.insert(c.dst);
                parent.emplace(c.dst, cur);
                parent_hop.emplace(c.dst, trace_hop_for(c));
                if (c.dst == to)
                {
                    return true;
                }
                next.push_back(c.dst);
                return false;
            }
        };

        /** @brief 候选跳排序：派发推断优先，其余按目标与站点。 */
        [[nodiscard]]
        inline auto trace_candidate_less(
            const TraceCandidate& a,
            const TraceCandidate& b) -> bool
        {
            if (a.dispatch_first != b.dispatch_first)
            {
                return a.dispatch_first;
            }
            if (a.dst != b.dst)
            {
                return a.dst < b.dst;
            }
            if (a.site_file != b.site_file)
            {
                return a.site_file < b.site_file;
            }
            return a.site_line < b.site_line;
        }

        /**
         * @brief 精确寻路：静态调用、正面虚派发与间接调用边作为一跳。
         *
         * 候选档间接边只在回退模式降档披露，并沿链传播候选标记；同深度
         * 先处理非候选跳，确保已确认路径不被候选路径抢占。
         */
        [[nodiscard]]
        inline auto trace_precise(
            cg::db::GraphStore& store,
            cg::db::SymId       from,
            cg::db::SymId       to,
            int                 depth,
            DispatchMode        mode) -> TraceResult
        {
            TraceResult out;
            out.dispatch_mode = mode;
            DispatchIndex dispatch{store};
            out.dispatch_stale_files = dispatch.stale_files();
            TraceSearch                search{from};
            std::vector<cg::db::SymId> frontier{from};
            bool                       found = false;
            for (int d = 0; d < depth && !frontier.empty() && !found; ++d)
            {
                search.next.clear();
                std::vector<std::pair<cg::db::SymId, TraceCandidate>> deferred;
                // 整层静态 CALLS 边一批 IN 查询（逐节点版折叠）。
                const std::vector<cg::db::EdgeRowBySym> calls_rows =
                    cg::db::edges_of_batch(
                        store,
                        frontier,
                        /*outgoing=*/true,
                        cg::db::EdgeType::Calls);
                for (const cg::db::SymId cur : frontier)
                {
                    const auto [cur_candidate, cur_candidate_confidence] =
                        candidate_link_state(search.parent_hop, cur);
                    std::vector<TraceCandidate> candidates;
                    for (const std::size_t idx : dispatch.outgoing(cur))
                    {
                        const DispatchEdgeRow& e = dispatch.edge(idx);
                        if (e.confidence < kDispatchConfidenceFloor)
                        {
                            continue;
                        }
                        candidates.push_back(
                            {.dst = e.dst,
                             .via = cg::db::EdgeType::VirtualDispatch,
                             .status = DispatchStatus::Inferred,
                             .confidence = e.confidence,
                             .site_file = e.site_file,
                             .site_line = e.site_line,
                             .dispatch_first = true,
                             .dispatch_source = DispatchSource::VirtualDispatch,
                             .dispatch_confidence = e.confidence});
                    }
                    for (const std::size_t idx :
                         dispatch.indirect_outgoing(cur))
                    {
                        const DispatchEdgeRow& e = dispatch.indirect_edge(idx);
                        const IndirectTier     tier =
                            visible_indirect_tier(e.attrs, mode);
                        if (tier == IndirectTier::None)
                        {
                            continue;
                        }
                        candidates.push_back(
                            {.dst = e.dst,
                             .via = cg::db::EdgeType::IndirectCalls,
                             .status = indirect_dispatch_status(tier),
                             .confidence = e.confidence,
                             .site_file = e.site_file,
                             .site_line = e.site_line,
                             .dispatch_first = tier == IndirectTier::Exact,
                             .dispatch_source = DispatchSource::IndirectCalls,
                             .indirect_tier = tier,
                             .dispatch_confidence =
                                 indirect_evidence_confidence(
                                     tier,
                                     e.confidence)});
                    }
                    {
                        const auto [begin, end] = std::ranges::equal_range(
                            calls_rows,
                            cur,
                            {},
                            &cg::db::EdgeRowBySym::self);
                        for (const auto& hit :
                             std::ranges::subrange{begin, end})
                        {
                            const cg::db::EdgeRow& e = hit.row;
                            if (dispatch.suppresses_calls(e))
                            {
                                continue;
                            }
                            candidates.push_back(
                                {.dst = e.dst,
                                 .via = cg::db::EdgeType::Calls,
                                 .status = DispatchStatus::None,
                                 .confidence = e.confidence,
                                 .site_file = e.site_file,
                                 .site_line = e.site_line});
                        }
                    }
                    std::ranges::sort(candidates, &trace_candidate_less);
                    for (TraceCandidate c : candidates)
                    {
                        c = mark_candidate_chain(
                            c,
                            cur_candidate,
                            cur_candidate_confidence);
                        if (c.indirect_tier == IndirectTier::Candidate)
                        {
                            deferred.emplace_back(cur, std::move(c));
                            continue;
                        }
                        if (search.accept(cur, c, to))
                        {
                            found = true;
                            break;
                        }
                    }
                    if (found)
                    {
                        break;
                    }
                }
                if (!found)
                {
                    for (const auto& [cur, c] : deferred)
                    {
                        if (search.accept(cur, c, to))
                        {
                            found = true;
                            break;
                        }
                    }
                }
                frontier = std::move(search.next);
            }
            if (!found)
            {
                out.truncated = !frontier.empty();
                return out;
            }
            for (cg::db::SymId cur = to;; cur = search.parent.at(cur))
            {
                out.chain.push_back(cur);
                if (cur == from)
                {
                    break;
                }
            }
            std::ranges::reverse(out.chain);
            out.hops.reserve(out.chain.size());
            out.hops.push_back({.id = from});
            for (std::size_t i = 1; i < out.chain.size(); ++i)
            {
                out.hops.push_back(search.parent_hop.at(out.chain[i]));
            }
            out.found = true;
            out.truncated = false;
            return out;
        }

    } // namespace detail
} // namespace cg::graph
