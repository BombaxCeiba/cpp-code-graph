/**
 * @module cg.clang.bmi.route
 *
 * @brief 自建流水线的路由段（SelfBuildRoute）：方言与标准库源的判定。
 */
export module cg.clang.bmi.route;

import std;
import cg.util;
import cg.clang.driver;
import cg.clang.bmi.model;
import cg.clang.bmi.toolchain;
import cg.clang.bmi.switches;

export namespace cg::clang
{

    namespace detail
    {

        /**
         * @brief 自建流水线的路由段：方言与标准库源的判定结果。
         *
         * @internal 构造即跑完方言路由：cl 模式钉住的 include 切片、/std
         * 拼写、std 模块源解析、gnu 方言数据库路线对 msvc-stl 的诚实降级、
         * 生产与解析方言。后面的扫描、缓存、依赖图、合成各段按常量引用
         * 读取。
         */
        class SelfBuildRoute
        {
        public:
            explicit SelfBuildRoute(const SelfBuildOptions& opt);

            /// cl 方言路由：进来的编译命令以 cl 模式记录。
            bool cl = false;
            /// cl 方言钉住的 include 根：记录的 cl 命令目录（为空时取驱动器
            /// 报告）的 MSVC 工具链切片，经 -imsvc 钉住。
            std::vector<std::string> cl_dirs;
            /// cl 拼写的语言轴（/std:c++20 或 /std:c++latest）。
            std::string cl_std;
            /// 与 cl_std 孪生的 gnu 拼写（配方 B 的解析向量用）。
            std::string gnu_twin_std;
            /// 路由后的 std 模块源（gnu 方言数据库路线撞上 msvc-stl 时清空）。
            StdModuleSource std_source_resolved;
            /// 编译数据库路线（记录 argv 是旗标权威）。
            bool db = false;
            /// 生产与解析走 cl 方言：cl 路由，或 msvc-stl 标准库。
            bool dialect_cl = false;
        };

        /**
         * @brief cl 方言钉住的 include 目录切片：取记录的 cl 命令目录，记录
         * 为空时回落驱动器自身报告的 include 列表；非 cl 方言为空。
         */
        [[nodiscard]]
        auto cl_route_dirs_of(const SelfBuildOptions& opt)
            -> std::vector<std::string>
        {
            if (!opt.cl_mode)
            {
                return std::vector<std::string>{};
            }
            return detail::msvc_include_slice(
                opt.cl_include_dirs.empty() ? driver_info().cxx_include_dirs
                                            : opt.cl_include_dirs);
        }

        SelfBuildRoute::SelfBuildRoute(const SelfBuildOptions& opt)
        {
            cl = opt.cl_mode;
            cl_dirs = detail::cl_route_dirs_of(opt);
            std::tie(cl_std, gnu_twin_std) = detail::cl_std_of(opt.std_value);
            std_source_resolved =
                detail::resolve_std_source_for_plan(opt, cl, cl_dirs);
            db = opt.db_mode;
            // gnu 方言 db 路线的记录命令是 gnu 拼写，绝不与 clang-cl 方言的
            // msvc-stl std 生产混轴；cl 方言 db 路线（cl cdb 的记录 argv 权威）
            // 的记录命令本身就是 cl 拼写——方言一致，msvc-stl 供应链照常保留。
            if (db && !cl && std_source_resolved.stdlib_impl == "msvc-stl")
            {
                std_source_resolved = StdModuleSource{};
                std_source_resolved.note =
                    "the engine's std implementation (msvc-stl) produces "
                    "std.pcm only in the clang-cl dialect, but the db route "
                    "replays gnu-dialect commands - dialects are never mixed";
            }
            dialect_cl = cl || std_source_resolved.stdlib_impl == "msvc-stl";
        }

    } // namespace detail
} // namespace cg::clang
