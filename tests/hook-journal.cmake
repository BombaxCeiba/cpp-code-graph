# 钩子库的脚本闸门。
#
# 从 tests/CMakeLists.txt INCLUDE 进来 -> 注册 ccg_hook_journal
# ctest。经 `cmake -P hook-journal.cmake <ccg.exe> <源码目录>
# <工作目录>` 运行。
#
# 本闸门用被测的 ccg.exe 加 Python 自带的数据库模块，对着主库
# 旁边那个可以随时丢弃的钩子库（ccg-hook.db）造现场：先按金标
# 清单重放十六项（注入文本逐字节不变），再跑要手工往库里写行
# 的端到端用例——八个用户输入入口同时起、三个读文件载体同时
# 起、提交进行到一半被杀、
# 认领之后发出之前进程中止、老化、投递计数、见到旧版积压目录
# 就删、坏库由写路径重建、结构版本号的新旧、写锁被占超过忙等
# 待、让路判定、入口之后写入的带标记的行。造现场只用被测的可
# 执行文件、负载与既有的测试注入，不往生产路径里加测试专用入
# 口。
# 夹具源（tests/fixtures/sample1/）与金标清单
#（tests/fixtures/hook-journal/golden.json）随仓库分发；主库与钩子
# 库都不入库——每个用例把夹具拷进工作目录自己的沙盒、用被测
# ccg.exe 现场索引，钩子的工作目录是沙盒的源码目录，展示路径因
# 此相对化，换机零漂移。
# 入口脚本是 tests/hook_journal_cases.py（用例与用例清单）；公共件
# 与金标重放在 tests/hook_journal.py，金标清单里不出现任何本机
# 路径。
# 索引失败是一等仓库测试的失败（Python 脚本以非零退出，这里
# FATAL_ERROR，不做缺席 SKIP）；唯一 SKIP 是没有 Python 解释器。

if(NOT CMAKE_SCRIPT_MODE_FILE)
    add_test(NAME ccg_hook_journal
             COMMAND ${CMAKE_COMMAND} -P
                     "${CMAKE_CURRENT_SOURCE_DIR}/hook-journal.cmake"
                     $<TARGET_FILE:ccg>
                     "${CMAKE_SOURCE_DIR}"
                     "${CMAKE_CURRENT_BINARY_DIR}/hook-journal-work")
    ccg_test_path_mods(_hook_journal_mods)
    set_tests_properties(ccg_hook_journal PROPERTIES
        ENVIRONMENT_MODIFICATION "${_hook_journal_mods}"
        TIMEOUT 600)
    return()
endif()

if(NOT DEFINED CMAKE_ARGV5)
    message(FATAL_ERROR
        "hook-journal.cmake: expected <ccg.exe> <source-dir> <work-dir>")
endif()
set(exe  "${CMAKE_ARGV3}")
set(src  "${CMAKE_ARGV4}")
set(work "${CMAKE_ARGV5}")

# 夹具源与金标清单都是仓库内相对路径：缺任一即仓库损坏，响亮失
# 败而非跳过。
set(manifest "${src}/tests/fixtures/hook-journal/golden.json")
set(fixture  "${src}/tests/fixtures/sample1")
if(NOT EXISTS "${manifest}")
    message(FATAL_ERROR
        "hook-journal.cmake: golden manifest missing: ${manifest}")
endif()
if(NOT EXISTS "${fixture}/compile_commands.json")
    message(FATAL_ERROR
        "hook-journal.cmake: fixture sources missing: ${fixture}")
endif()

find_package(Python3 COMPONENTS Interpreter QUIET)
if(NOT Python3_EXECUTABLE)
    message(STATUS "SKIP ccg_hook_journal: no Python3 interpreter found")
    return()
endif()

# 工作目录每次从头来（构建树产物，绝不入库）：Python 脚本给每个
# 用例在自己的子目录里搭沙盒并现场索引，跑完自己删；有失败时留
# 着现场并在输出里点名。
file(REMOVE_RECURSE "${work}")
file(MAKE_DIRECTORY "${work}")

execute_process(
    COMMAND "${Python3_EXECUTABLE}" -I -B -X utf8
            "${src}/tests/hook_journal_cases.py"
            all "${exe}" "${src}" "${work}"
    RESULT_VARIABLE rc
    OUTPUT_VARIABLE out
    ERROR_VARIABLE err
    OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_STRIP_TRAILING_WHITESPACE)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR
        "hook-journal failed (rc=${rc}):\n${out}\n${err}")
endif()
message(STATUS "${out}")
