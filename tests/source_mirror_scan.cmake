# 源码镜像闸门（文本契约）：三条只看源文本的约定，漂移即以
# 文件名+行号报失败（退出为致命）。
#
#  1. 存储层链头 GraphStoreBase 的三个数据成员按连接（impl_）、
#     驻留器（interner_）、文件路径缓存（file_path_cache_）的次序声明
#     （析构次序反之），且访问段不变：interner_ 私有，另两个受保护。
#  2. 进程环境块全局变量 environ 的自声明只允许出现在
#     cg.util.platform.environment（其余平台单元的正文不读它）。
#  3. 游标种类判定 is_record_kind / is_scope_kind 只在游标门面单元
#     cg.clang.capi.cursor 定义一份；单字符折叠比较 fold_eq 已由
#     cg.util.ascii_iequals 取代，src 下零出现。
#
# 运行：cmake -P source_mirror_scan.cmake <source-root>

if(NOT DEFINED CMAKE_ARGV3)
    message(FATAL_ERROR "source_mirror_scan.cmake: expected <source-root>")
endif()
set(root "${CMAKE_ARGV3}")
cmake_path(ABSOLUTE_PATH root NORMALIZE)

# 违规行直接以文本累加（不用表：源码行里的分号会把表元素拆断）。
set(_violations "")

# 词边界命中：标识符前后都不是 [A-Za-z0-9_]。行首尾各补一个空格当边界，
# 这样不必依赖正则锚点。
function(word_in_line line word out_var)
    set(_padded " ${line} ")
    if(_padded MATCHES "[^A-Za-z0-9_]${word}[^A-Za-z0-9_]")
        set(${out_var} TRUE PARENT_SCOPE)
    else()
        set(${out_var} FALSE PARENT_SCOPE)
    endif()
endfunction()

# 整文件读成一行一个元素的表：先转义行内分号（否则被当成表分隔符把
# 一行拆成多段、行号虚高），去回车，再按换行拆表。
function(read_lines path out_var)
    file(READ "${path}" _content)
    string(REPLACE "\r" "" _content "${_content}")
    string(REPLACE ";" "\\;" _content "${_content}")
    string(REPLACE "\n" ";" _content "${_content}")
    set(${out_var} "${_content}" PARENT_SCOPE)
endfunction()

# ---- 规则 1：链头数据成员的声明次序与访问段 ----------------------------
set(_base_rel "src/db/db.store.base.ixx")
set(_base "${root}/${_base_rel}")
if(NOT EXISTS "${_base}")
    message(FATAL_ERROR "source_mirror_scan: missing ${_base_rel}")
endif()
read_lines("${_base}" _base_lines)
set(_line_no 0)
set(_access "")
set(_impl_line 0)
set(_interner_line 0)
set(_interner_access "")
set(_cache_line 0)
set(_cache_access "")
foreach(_line IN LISTS _base_lines)
    math(EXPR _line_no "${_line_no} + 1")
    if(_line MATCHES "^[ \t]*(public|protected|private):")
        set(_access "${CMAKE_MATCH_1}")
    endif()
    if(_line MATCHES "std::unique_ptr<Impl> impl_;")
        set(_impl_line "${_line_no}")
    elseif(_line MATCHES "cg::util::Interner interner_;")
        set(_interner_line "${_line_no}")
        set(_interner_access "${_access}")
    elseif(_line MATCHES "std::unordered_map<FileId, std::string> file_path_cache_;")
        set(_cache_line "${_line_no}")
        set(_cache_access "${_access}")
    endif()
endforeach()
if(NOT _impl_line LESS _interner_line OR NOT _interner_line LESS _cache_line)
    string(APPEND _violations
        "  ${_base_rel}:${_interner_line}: GraphStoreBase data members must be"
        " declared impl_ (line ${_impl_line}) -> interner_ (line ${_interner_line})"
        " -> file_path_cache_ (line ${_cache_line}); destruction runs in reverse\n")
endif()
if(NOT _interner_access STREQUAL "private")
    string(APPEND _violations
        "  ${_base_rel}:${_interner_line}: interner_ must sit in a private section"
        " (nearest access specifier: '${_interner_access}')\n")
endif()
if(NOT _cache_access STREQUAL "protected")
    string(APPEND _violations
        "  ${_base_rel}:${_cache_line}: file_path_cache_ must sit in a protected"
        " section (nearest access specifier: '${_cache_access}')\n")
endif()

# ---- 规则 2 与 3：src 下逐单元按行扫 ----------------------------------
file(GLOB_RECURSE _src_units
    "${root}/src/*.ixx" "${root}/src/*.cpp" "${root}/src/*.h")
list(LENGTH _src_units _src_unit_count)
set(_environ_home "src/util/util.platform.environment.ixx")
set(_predicates_home "src/clang/clang.capi.cursor.ixx")
foreach(_f IN LISTS _src_units)
    cmake_path(RELATIVE_PATH _f BASE_DIRECTORY "${root}" OUTPUT_VARIABLE _rel)
    read_lines("${_f}" _lines)
    set(_line_no 0)
    foreach(_line IN LISTS _lines)
        math(EXPR _line_no "${_line_no} + 1")
        word_in_line("${_line}" "environ" _hit)
        if(_hit AND NOT _rel STREQUAL "${_environ_home}")
            string(APPEND _violations
                "  ${_rel}:${_line_no}: environ may only be declared in"
                " ${_environ_home}: ${_line}\n")
        endif()
        word_in_line("${_line}" "fold_eq" _hit)
        if(_hit)
            string(APPEND _violations
                "  ${_rel}:${_line_no}: fold_eq is gone, compare with"
                " cg::util::ascii_iequals: ${_line}\n")
        endif()
        if(_line MATCHES "inline auto is_record_kind\\("
           OR _line MATCHES "inline auto is_scope_kind\\(")
            if(NOT _rel STREQUAL "${_predicates_home}")
                string(APPEND _violations
                    "  ${_rel}:${_line_no}: cursor kind predicates live only in"
                    " ${_predicates_home}: ${_line}\n")
            endif()
        endif()
    endforeach()
endforeach()

if(_violations)
    message(FATAL_ERROR
        "ccg_source_mirror_scan: source-text contracts violated:\n"
        "${_violations}")
endif()
message(STATUS "ccg_source_mirror_scan: ${_src_unit_count} units clean")
