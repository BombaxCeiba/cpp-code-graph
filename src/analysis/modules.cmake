# 分析层（cg.analysis）的模块单元
ccg_add_dir_modules(${_ccg_target} "${CMAKE_CURRENT_LIST_DIR}"
    # 动态派发分析（自 schema v8 起）。依赖栅栏：analysis 可以
    # import db/clang；graph/cli 可以 import analysis；反向绝不。
    analysis.model.ixx
    analysis.points_to.ixx
    analysis.collect.ixx
    analysis.collect.common.ixx
    analysis.collect.base.ixx
    analysis.collect.cursor.ixx
    analysis.collect.shape.ixx
    analysis.collect.resolve.ixx
    analysis.collect.types.ixx
    analysis.collect.decls.ixx
    analysis.collect.receiver.ixx
    analysis.collect.hint.ixx
    analysis.collect.evidence.ixx
    analysis.collect.flow.ixx
    analysis.collect.callsite.ixx
    analysis.snapshot.ixx
    analysis.typeorder.ixx
    analysis.propagate.ixx
    analysis.propagate.model.ixx
    analysis.propagate.symbits.ixx
    analysis.propagate.slots.ixx
    analysis.propagate.symbollookup.ixx
    analysis.propagate.base.ixx
    analysis.propagate.family.ixx
    analysis.propagate.sites.ixx
    analysis.propagate.types.ixx
    analysis.propagate.load.ixx
    analysis.propagate.snapshot.ixx
    analysis.propagate.edges.ixx
    analysis.propagate.closure.ixx
    analysis.propagate.fixedpoint.ixx
    analysis.propagate.finalize.ixx
    analysis.dispatch.graph.ixx
    analysis.dispatch.context.ixx
    analysis.dispatch.statics.ixx
    analysis.dispatch.dynamics.ixx
    analysis.dispatch.ixx
    analysis.external.ixx
    analysis.ixx)
