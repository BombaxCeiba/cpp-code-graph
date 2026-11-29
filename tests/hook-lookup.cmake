# 搜索前钩子"启动器加工进程"的脚本闸门。
#
# 从 tests/CMakeLists.txt INCLUDE 进来 -> 注册 ccg_hook_lookup
# ctest。经 `cmake -P hook-lookup.cmake <ccg.exe> <源码目录>
# <工作目录>` 运行。
#
# 本闸门用被测的 ccg.exe 加 Python 自带的数据库模块，对着主库旁边
# 那个可以随时丢弃的钩子库（ccg-hook.db）里的正则查询记录表造现场：
# 晚到的记录与原地查询逐字节相同（含汉字、引号、换行的模式）、认领
# 恰好一次、已退出的工作进程立刻放弃、等待上限的三种取法、钩子库被
# 占或结构版本号更新或文件损坏时的回退、工作进程的预算确实交了下去、
# 两条老化的边界、插件清单与安装结果对照。要手工往库里写行的用例都
# 在这里；端到端脚本（tests/e2e.cmake）里那一段只跑纯命令行的流程。
# 夹具源（tests/fixtures/sample1/）随仓库分发；主库与钩子库都不入
# 库——每个用例把夹具拷进工作目录自己的沙盒、用被测 ccg.exe 现场索
# 引。公共件（沙盒、跑钩子、读写钩子库、取已退出的进程号）经显式的
# 模块搜索路径从 tests/hook_journal.py 借用。
# 索引失败是一等仓库测试的失败（Python 脚本以非零退出，这里
# FATAL_ERROR，不做缺席 SKIP）；唯一 SKIP 是没有 Python 解释器。

if(NOT CMAKE_SCRIPT_MODE_FILE)
    add_test(NAME ccg_hook_lookup
             COMMAND ${CMAKE_COMMAND} -P
                     "${CMAKE_CURRENT_SOURCE_DIR}/hook-lookup.cmake"
                     $<TARGET_FILE:ccg>
                     "${CMAKE_SOURCE_DIR}"
                     "${CMAKE_CURRENT_BINARY_DIR}/hook-lookup-work")
    ccg_test_path_mods(_hook_lookup_mods)
    set_tests_properties(ccg_hook_lookup PROPERTIES
        ENVIRONMENT_MODIFICATION "${_hook_lookup_mods}"
        TIMEOUT 600)
    return()
endif()

if(NOT DEFINED CMAKE_ARGV5)
    message(FATAL_ERROR
        "hook-lookup.cmake: expected <ccg.exe> <source-dir> <work-dir>")
endif()
set(exe  "${CMAKE_ARGV3}")
set(src  "${CMAKE_ARGV4}")
set(work "${CMAKE_ARGV5}")

# 夹具源与插件清单都是仓库内相对路径：缺任一即仓库损坏，响亮失败
# 而非跳过。
set(fixture        "${src}/tests/fixtures/sample1")
set(plugin_manifest "${src}/publish/.claude/plugin/hooks/hooks.json")
if(NOT EXISTS "${fixture}/compile_commands.json")
    message(FATAL_ERROR
        "hook-lookup.cmake: fixture sources missing: ${fixture}")
endif()
if(NOT EXISTS "${plugin_manifest}")
    message(FATAL_ERROR
        "hook-lookup.cmake: plugin hook manifest missing: ${plugin_manifest}")
endif()

find_package(Python3 COMPONENTS Interpreter QUIET)
if(NOT Python3_EXECUTABLE)
    message(STATUS "SKIP ccg_hook_lookup: no Python3 interpreter found")
    return()
endif()

# 工作目录每次从头来（构建树产物，绝不入库）：Python 脚本给每个
# 用例在自己的子目录里搭沙盒并现场索引，跑完自己删；有失败时留
# 着现场并在输出里点名。
file(REMOVE_RECURSE "${work}")
file(MAKE_DIRECTORY "${work}")

execute_process(
    COMMAND "${Python3_EXECUTABLE}" -I -B -X utf8
            "${src}/tests/hook_lookup.py"
            all "${exe}" "${src}" "${work}"
    RESULT_VARIABLE rc
    OUTPUT_VARIABLE out
    ERROR_VARIABLE err
    OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_STRIP_TRAILING_WHITESPACE)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR
        "hook-lookup failed (rc=${rc}):\n${out}\n${err}")
endif()
message(STATUS "${out}")
