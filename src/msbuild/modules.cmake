# MSBuild 层（cg.msbuild）的模块单元
ccg_add_dir_modules(${_ccg_target} "${CMAKE_CURRENT_LIST_DIR}"
    msbuild.ixx
    translate.ixx
    msbuild.tables.ixx
    wrap.ixx
    pipeline.configs.ixx
    pipeline.registry.ixx
    pipeline.wraplog.ixx
    pipeline.extractargs.ixx
    pipeline.hostfind.ixx
    pipeline.treestate.ixx
    pipeline.outputs.ixx
    pipeline.extract.ixx
    pipeline.ixx
    eval.model.ixx
    eval.host.ixx
    eval.ixx
    compose.model.ixx
    compose.fields.ixx
    compose.invocations.ixx
    compose.ixx)
