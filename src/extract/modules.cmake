# 抽取层（cg.extract）的模块单元
ccg_add_dir_modules(cg_core "${CMAKE_CURRENT_LIST_DIR}"
    extract.model.ixx
    extract.visitor.ixx
    extract.visitor.common.ixx
    extract.visitor.base.ixx
    extract.visitor.emit.ixx
    extract.ixx)
