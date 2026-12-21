/**
 * @module cg.analysis.propagate
 *
 * @brief 类型集传播：函数内（别名/拷贝/返回槽）与全局固定点
 *        （跨函数、跨 TU 的实参 -> 形参、返回值 -> 调用点）。
 *
 * @internal 输入是 db 中持久化的 type_hints/call_sites（schema v10）；
 * 输出是纯内存的传播状态（每调用点的接收者动态类型集 + 每个线索的
 * 最终类型集），由 analysis.dispatch 消费。依赖方向：analysis →
 * db/model。固定点带迭代上限与确定性顺序；触顶如实标记
 * budget_exhausted，绝不静默截断成一个猜测。MAX_TYPES 的类型集
 * 截断另有槽级 truncated_here 观测并随拷贝路径传染（定义与边界见
 * propagate_detail::HintSlot）。
 *
 * 求值形态（semi-naive）：类型集是类型编号数组——编号是类型键文本在
 * 字符串表里的编号（按入库先后分配，稳定不变），数组按编号升序；排序、
 * 去重与集合并集都在编号上进行。"留字典序名次靠前的"截断规则与对外
 * 的文本输出顺序靠每轮在内存里排出来的名次（见 cg.analysis.typeorder），
 * 名次不进数据库也不进任何缓存。槽的稳定身份是属主唯一键的编号加变量
 * 名的编号（cg::db::SlotId）：写库、写快照、查上一轮结果都用它；内存
 * 里判等仍用符号行号加变量名编号（SlotKey）。轮内四阶段（函数内别名 /
 * 实参→形参 / 出参写回 / 返回值→调用点）保持全扫版的阶段与扫描顺序，
 * 用脏队列只处理"自上次处理后输入有变化"的槽/站点；被跳过的访问是可
 * 证明的 no-op，固定点与全扫版一致。
 *
 * 单元家族：本单元是外壳，最上层的 RunCtx 与入口 run 留在这里；再导出
 * 模型（propagate.model）、批量位运算（propagate.symbits）、槽记录类型
 * （propagate.slots）、符号索引（propagate.symbollookup）四个叶子单元与
 * 上下文继承链的十个单元（链头 RunCtxBase 与族、站点、类型表、装载、
 * 快照、预解析、闭包、不动点、收尾九层）。继承链每层一个接口单元并继承
 * 下一层，数据成员与嵌套类型在链头，成员函数照原样分在各层。
 */
export module cg.analysis.propagate;

import std;
import cg.db.store;
import cg.db.query.stats;
import cg.analysis.model;

export import cg.analysis.propagate.model;
export import cg.analysis.propagate.symbits;
export import cg.analysis.propagate.slots;
export import cg.analysis.propagate.symbollookup;
export import cg.analysis.propagate.base;
export import cg.analysis.propagate.family;
export import cg.analysis.propagate.sites;
export import cg.analysis.propagate.types;
export import cg.analysis.propagate.load;
export import cg.analysis.propagate.snapshot;
export import cg.analysis.propagate.edges;
export import cg.analysis.propagate.closure;
export import cg.analysis.propagate.fixedpoint;
export import cg.analysis.propagate.finalize;

export namespace cg::analysis
{

    namespace propagate_detail
    {

        /** @brief 两个时刻之间经过的微秒数。 */
        inline auto seg_us(
            std::chrono::steady_clock::time_point t0,
            std::chrono::steady_clock::time_point t1) -> std::int64_t
        {
            return std::chrono::duration_cast<std::chrono::microseconds>(
                       t1 - t0)
                .count();
        }

        /**
         * @brief run() 的共享上下文的最上层：继承收尾层，整条继承链的成员
         *        都经它可达；构造函数透传自链头。
         */
        struct RunCtx : public RunCtxFinalize
        {
            using RunCtxFinalize::RunCtxFinalize;
        };

    } // namespace propagate_detail

    /**
     * @brief 装载线索行与调用点行，跑函数内与全局固定点传播（线索行在
     *        快照命中时只重读脏文件的行，其余取自快照的只读镜像）。
     *
     * @param store 当前连接（同一事务内可见本批已写入的 hints/call_sites
     *              与阶段 B 已写入的 overrides/extends 边）。
     * @param oracle 类型 oracle 接缝（当前 stub）。
     * @param shared_rows 预载的符号投影（与 dispatch::resolve 共用一次
     *                    all_symbol_index_rows 全表读；分析期不写符号表，
     *                    两个阶段各读一遍是重复成本）。nullptr 时自行读取。
     * @param plan 增量计划（nullptr / active=false = 全量路径）。
     *             增量 = 上一轮结果做 warm start（三个来源按优先级：
     *             驻留、快照、整表读 analysis_slots）+ 脏闭包（种子 = 脏
     *             文件槽/脏站点实参槽/跨文件扇入实参槽/被删行下游）重
     *             算；任何资格失败只置 plan->degraded，执行与全量路径
     *             零分叉。等价性论证：传播规则在排序类型集的单调（并
     *             置 + 置信度只降）半格上收敛到唯一最小不动点，闭包外
     *             槽的全部入边（含按持久化 src 键与捕获见证复原的旧边）
     *             均不受任何种子影响，warm 值即新系统不动点值。
     */
    [[nodiscard]]
    inline auto run(
        cg::db::GraphStore&                  store,
        const TypeOracle&                    oracle,
        const std::vector<cg::db::IndexRow>* shared_rows = nullptr,
        IncrementalPlan*                     plan = nullptr) -> PropagationState

    {
        using namespace propagate_detail;
        const auto t_load0 = std::chrono::steady_clock::now();
        std::vector<cg::db::IndexRow> owned_rows;
        if (shared_rows == nullptr)
        {
            owned_rows = cg::db::all_symbol_index_rows(store);
            shared_rows = &owned_rows;
        }
        const SymbolLookup lookup{*shared_rows};
        RunCtx             ctx{store, oracle, shared_rows, plan, lookup};
        ctx.t_symbols = std::chrono::steady_clock::now();
        ctx.init_symbol_domain();
        ctx.try_restore_snapshot();
        ctx.load_hint_rows();
        ctx.load_type_texts();
        ctx.stream_hint_rows();
        ctx.build_sites();
        ctx.build_slot_index();
        ctx.load_warm_start();
        ctx.build_type_order();
        ctx.capture_snapshot_initial();
        // 装载段结束：映射里的数据已全部在堆数组里，此后写新快照之前映
        // 射必然已解除。
        ctx.snap.reset();
        ctx.t_load1 = std::chrono::steady_clock::now();
        ctx.out.load_us = std::chrono::duration_cast<std::chrono::microseconds>(
                              ctx.t_load1 - t_load0)
                              .count();
        // 装载段六分计时（共用同一终点，六段之和严格等于 load_us）。
        ctx.out.load_symbols_us = seg_us(t_load0, ctx.t_symbols);
        ctx.out.load_hints_us = seg_us(ctx.t_symbols, ctx.t_hints);
        ctx.out.load_sites_us = seg_us(ctx.t_hints, ctx.t_sites);
        ctx.out.slot_index_us = seg_us(ctx.t_sites, ctx.t_slotidx);
        ctx.out.warm_us = seg_us(ctx.t_slotidx, ctx.t_warm);
        ctx.out.intern_us = seg_us(ctx.t_warm, ctx.t_load1);
        const auto t_resolve0 = std::chrono::steady_clock::now();
        ctx.preresolve_edges();
        ctx.out.resolve_us =
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - t_resolve0)
                .count();
        const auto t_closure0 = std::chrono::steady_clock::now();
        ctx.build_incremental_closure();
        ctx.out.closure_us =
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - t_closure0)
                .count();
        ctx.run_fixed_point();
        ctx.t_final0 = std::chrono::steady_clock::now();
        ctx.finalize_hints();
        ctx.capture_snapshot_final();
        ctx.finalize_sites();
        ctx.out.family_wb_edges = ctx.family_wb_edges;
        ctx.out.family_pf_edges = ctx.family_pf_edges;
        ctx.out.family_wb_fed_slots = ctx.family_wb_fed_slots;
        ctx.out.family_pf_fed_slots = ctx.family_pf_fed_slots;
        ctx.out.finalize_us =
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - ctx.t_final0)
                .count();
        return std::move(ctx.out);
    }

} // namespace cg::analysis
