/**
 * @module cg.cli.msbuild.channel
 *
 * @brief `ccg msbuild` 的通道段：求值与构建两条通道的产物，
 *        记录通道的沙箱泄漏扫描。
 *
 * @internal 全部代码用到只在 Windows 分支定义的名字，整体包在条件编译里。
 */
export module cg.cli.msbuild.channel;

#if defined(_WIN32)
import std;
import cg.util;
import cg.util.cstd;
import cg.msbuild;
import cg.cli.parse.model;
import cg.cli.msbuild.setup;

namespace
{
    /**
     * @brief 让 std::format 一族在本单元的第一次实例化落在这段常量的初始化上。
     *
     * @internal clang 23.1.5 配 libc++ 时，本单元去掉这段常量，前端就在实例化
     *           std::format 一族的格式串检查模板（basic_format_string 的
     *           构造函数与 __handles_）时访问违例：崩在函数体里第一次调用
     *           std::format 的位置，发布配置下重编两次结果相同；带上这段常量
     *           就通过。哪些单元会触发，规律没有查清，这里只记实测到的事实。
     *
     *           这段常量抢在一切使用之前，把 std::format 一族在本单元的
     *           第一次实例化固定成一次最简单的直接使用。升级 clang 之后可以
     *           去掉试编，不崩就删。
     */
    [[maybe_unused]]
    inline const std::string FORMAT_WARMUP_TEXT =
        std::format("{} {} {} {} {}", "a", std::string("b"), 1, 2.5, 'c');
} // namespace

export namespace cg::cli
{

    namespace detail
    {
        namespace fs = std::filesystem;

        /**
         * @brief 通道产物：两条通道之一产出的编译器调用清单，连同求值计数、
         *        待写回的刷新快照、构建通道的捕获日志。
         */
        class ChannelOutput
        {
        public:
            std::vector<cg::msbuild::ClInvocation> invocations;
            std::size_t                            eval_project_total = 0;
            std::size_t                            eval_project_failed = 0;
            // 刷新快照（内容哈希快照门）：求值分支在会话成功后构建，真
            // 正落盘在配置循环尾部（cdb 写出、索引尾、注册表条目全
            // 部成功之后）——失败保旧同步保快照，任何中途失败/异常
            // 都不会带着新快照留下旧语料。
            std::optional<cg::msbuild::eval::RefreshSnapshot> pending_snapshot;
            cg::msbuild::WrapLog capture; // 构建通道填充；求值恒空
            // 金丝雀的输入面：构建通道在调用清单被搬走之前采下的、参数里
            // 字面声明的输出路径（只有记录通道采）。
            std::vector<std::string> declared_outputs;

            /**
             * @brief 求值通道（默认通道）：发现链推导、会话求值、组装器合成
             *        调用清单。
             *
             * @return 本配置是否中止（发现链推不出来、通道级失败或全工程
             *         失败）。
             * @internal 求值以会话回显覆写逐工程的参与位（`active_cfg`、
             *           `in_build`），所以以可写引用接收工具链，但不保存它。
             */
            [[nodiscard]]
            auto run_evaluate(
                const Invocation&                  inv,
                const std::string&                 input,
                const std::string&                 stem,
                const cg::msbuild::ConfigPlatform& cp,
                Toolchain&                         toolchain) -> bool;

            /**
             * @brief 构建通道（记录与真编）：日志修剪、沙箱与桩目录、包装提取、
             *        失败归类、读包装日志。
             *
             * @return 本配置是否中止（记录模式下非预期类的非零退出）。
             */
            [[nodiscard]]
            auto run_build(
                const Invocation&                  inv,
                const std::string&                 input,
                const std::string&                 stem,
                const cg::msbuild::ConfigPlatform& cp,
                const ConfigPaths&                 paths,
                const Toolchain&                   toolchain,
                cg::msbuild::ExtractMode           mode,
                bool                               full_build,
                bool                               record_run) -> bool;
        };

        auto ChannelOutput::run_evaluate(
            const Invocation&                  inv,
            const std::string&                 input,
            const std::string&                 stem,
            const cg::msbuild::ConfigPlatform& cp,
            Toolchain&                         toolchain) -> bool
        {
            // —— 求值分支（默认通道）：发现链推导 → 会话驱动 →
            // 组装器合成 argv。沙箱/桩/捕获日志/泄漏扫描全部不
            // 出现：不跑构建、不桩化工具，这正是快的来源。——
            const std::optional<cg::msbuild::eval::EvalRequest> eval_request =
                cg::msbuild::eval::build_evaluate_request(
                    toolchain.msbuild_exe,
                    input,
                    cp.configuration,
                    cp.platform);
            if (!eval_request.has_value())
            {
                // 发现链不可推导（VS 根回推 / VCTargetsPath 探测 /
                // 版本段形态任一失败）：指引性报错（VCTargetsPath
                // 失败时列出候选目录，探测失败的第一现场可读）
                // + 失败保旧——--record 是用户显式取对照臂的动作，
                // 绝不自动换通道。
                const std::string vs_root =
                    cg::msbuild::eval::vs_root_of(toolchain.msbuild_exe);
                std::string hint;
                if (vs_root.empty())
                {
                    hint = std::format(
                        "cannot derive the VS installation root "
                        "from {} (path-shape walk and the vswhere "
                        "-property installationPath fallback both "
                        "failed)",
                        toolchain.msbuild_exe);
                }
                else if (cg::msbuild::eval::vc_targets_dir_of(vs_root).empty())
                {
                    std::string     candidates;
                    std::error_code list_ec;
                    const fs::path vc_root =
                        cg::util::platform::fs_path_from_utf8(vs_root)
                        / "MSBuild" / "Microsoft" / "VC";
                    for (const fs::directory_entry& d :
                         fs::directory_iterator(vc_root, list_ec))
                    {
                        const std::string name = cg::util::platform::fs_path_to_utf8(
                            d.path().filename());
                        if (name.size() < 2
                            || (name[0] != 'v' && name[0] != 'V'))
                        {
                            continue;
                        }
                        std::error_code props_ec;
                        if (!candidates.empty())
                        {
                            candidates += ' ';
                        }
                        candidates += name;
                        candidates += fs::is_regular_file(
                                          d.path()
                                              / "Microsoft.Cpp."
                                                "Default.props",
                                          props_ec)
                                          ? "(props-ok)"
                                          : "(incomplete)";
                    }
                    hint = std::format(
                        "no VC targets directory under "
                        "{}/MSBuild/Microsoft/VC/ carries both "
                        "Microsoft.Cpp.Default.props and "
                        "Microsoft.Cpp.Common.props (candidates: "
                        "{})",
                        vs_root,
                        candidates.empty() ? std::string{"<none found>"}
                                           : candidates);
                }
                else
                {
                    hint = std::format(
                        "cannot derive VisualStudioVersion from "
                        "the VS root layout {}",
                        vs_root);
                }
                std::println(
                    std::cerr,
                    "ccg msbuild: project refresh aborted; database "
                    "keeps the previous corpus (evaluation inputs "
                    "not derivable for {}: {} - evaluate is the "
                    "default channel; rerun with --record for the "
                    "wrapped-build capture)",
                    stem,
                    hint);
                return true;
            }
            if (inv.verbose)
            {
                std::println(std::cerr, "  vs root {}", eval_request->vs_root);
                std::println(
                    std::cerr,
                    "  vc targets {} (VS {})",
                    eval_request->vc_targets,
                    eval_request->vs_version);
            }
            const cg::msbuild::eval::EvalOutcome outcome =
                cg::msbuild::eval::evaluate(*eval_request);
            eval_project_total = outcome.projects.size();
            eval_project_failed = outcome.failed_projects;
            // 工程级披露先于中止判定（通道级失败时已收到的工程
            // 产物同样如实披露）：部分失败逐条 stderr；缺
            // import 的降级求值 note 行。
            for (const cg::msbuild::eval::EvalProjectOut& ep : outcome.projects)
            {
                if (!ep.error.empty())
                {
                    std::println(
                        std::cerr,
                        "ccg msbuild: eval project failure: {} ({})",
                        ep.name,
                        ep.error);
                }
                if (ep.degraded_missing_imports)
                {
                    std::println(
                        std::cerr,
                        "ccg msbuild: note: evaluated with missing "
                        "imports ignored: {}",
                        ep.name);
                }
            }
            if (!outcome.completed
                || (outcome.ok_projects == 0 && outcome.failed_projects > 0))
            {
                // 通道级失败（垫片/CLR 不可用、错误码/看门狗
                // 超时/坏事件行——error 携带装载诊断链）与全工程
                // 失败（求值面整体不可信）同处置：失败保旧——
                // 本配置 cdb 不写、库一行不动、注册表条目不更新，
                // 退出 1 让联动触发方保留队列行；绝不静默换通道。
                std::println(
                    std::cerr,
                    "ccg msbuild: project refresh aborted; database "
                    "keeps the previous corpus (evaluation failed "
                    "for {}: {})",
                    stem,
                    outcome.error.empty()
                        ? std::string{"every member project failed to "
                                      "evaluate"}
                        : outcome.error);
                return true;
            }
            cg::msbuild::compose::ComposeDiary compose_diary;
            invocations = cg::msbuild::compose::compose_invocations(
                outcome.projects,
                toolchain.project_cls,
                cg::msbuild::compose::ComposeOptions{},
                &compose_diary);
            // 注册表披露的参与位与组装器过滤字面同源：求值通道以
            // 会话回显覆写逐工程 active_cfg/in_build（compose 的
            // build_in_solution 过滤即消费这同一份 EvalProjectOut；
            // 构建通道沿用 resolve_project_cls 的现场解析）。
            for (cg::msbuild::ProjectCl& pc : toolchain.project_cls)
            {
                const auto echo = std::ranges::find(
                    outcome.projects,
                    pc.project,
                    &cg::msbuild::eval::EvalProjectOut::name);
                if (echo == outcome.projects.end())
                {
                    continue;
                }
                pc.active_cfg =
                    echo->active_platform.empty()
                        ? echo->active_cfg
                        : echo->active_cfg + "|" + echo->active_platform;
                pc.in_build = echo->build_in_solution;
            }
            // 输入身份快照（哈希门的写侧素材）：文件哈希此刻与
            // 求值所见同源；写回在本配置整轮成功之后。
            pending_snapshot = cg::msbuild::eval::build_refresh_snapshot(
                toolchain.msbuild_exe,
                toolchain.primary_cl,
                *eval_request,
                outcome.projects);
            if (inv.verbose)
            {
                for (const std::string& note : compose_diary.notes)
                {
                    std::println(std::cerr, "ccg msbuild: {}", note);
                }
                if (outcome.mismatches > 0)
                {
                    std::println(
                        std::cerr,
                        "ccg msbuild: note: eval self-check "
                        "mismatches {} of {} field checks",
                        outcome.mismatches,
                        outcome.tu_field_checks);
                }
            }
            // 冷检出存在性披露（仅披露不拦截）：生成的模块单元是
            // 工程清单的显式 ClCompile 条目，求值照常看见；文件
            // 缺失时索引侧 per-TU 失败才是权威判定，这里只提前
            // 让人看懂（暖机检出零触发）。路径经宽形态中转——窄串
            // 在 Windows 下按代码页误读非 ASCII 路径（夹具语料含
            // ü 名目录）。
            std::size_t missing_sources = 0;
            for (const cg::msbuild::ClInvocation& ci : invocations)
            {
                if (ci.argv_utf8.empty())
                {
                    continue;
                }
                std::error_code src_ec;
                const fs::path src =
                    cg::util::platform::fs_path_from_utf8(ci.argv_utf8.back());
                if (!fs::is_regular_file(src, src_ec))
                {
                    ++missing_sources;
                }
            }
            if (missing_sources > 0)
            {
                std::println(
                    std::cerr,
                    "ccg msbuild: note: evaluated {} TUs, {} "
                    "sources missing on disk (cold checkout? build "
                    "once so generators produce them)",
                    invocations.size(),
                    missing_sources);
            }
            // INCLUDE 同源披露：求值通道直读本进程 INCLUDE
            // （与组装器同一次直读）。开发者提示符之外的 shell 里
            // 它为空——记录通道的 wrap 捕获拿到的则是 MSBuild 子
            // 进程内 VS 初始化过的完整 INCLUDE，两通道在冷 shell
            // 下并不同源（实测：空环境父进程 + 记录通道捕获九条系
            // 统 include 目录）。空值不拦截：cdb 照常产出，缺的是
            // -imsvc 物化面，索引侧按 per-TU 失败如实呈现；此处只
            // 给出可行动的修复路径。
            if (cg::util::cstd::get_env("INCLUDE").value_or("").empty())
            {
                std::println(
                    std::cerr,
                    "ccg msbuild: note: INCLUDE is empty in this "
                    "process - the composed commands carry no "
                    "-imsvc system include materialization (the "
                    "wrapped build captures a VS-initialized "
                    "INCLUDE); run ccg from a VS developer prompt "
                    "or export INCLUDE");
            }
            return false;
        }

        auto ChannelOutput::run_build(
            const Invocation&                  inv,
            const std::string&                 input,
            const std::string&                 stem,
            const cg::msbuild::ConfigPlatform& cp,
            const ConfigPaths&                 paths,
            const Toolchain&                   toolchain,
            cg::msbuild::ExtractMode           mode,
            bool                               full_build,
            bool                               record_run) -> bool
        {
            // 构建通道（record/full-build）既有段照旧：日志修剪是
            // wrap 捕获的工作区维护。
            cg::msbuild::detail::prune_capture_logs(paths.cdb_dir);

            // 记录模式准备：清掉上一轮沙箱、建桩目录（真实树快照已在
            // 工具链发现前采下；沙箱与桩目录都在泄漏扫描的排除面
            // 内）。
            if (record_run)
            {
                std::error_code rm_ec;
                fs::remove_all(fs::path{paths.sandbox_root}, rm_ec);
                cg::msbuild::detail::make_stub_tool_dir(paths.stub_tool_dir);
            }

            cg::msbuild::ExtractParams p;
            p.msbuild = toolchain.msbuild_exe;
            p.input = input;
            p.configuration = cp.configuration;
            p.platform = cp.platform;
            p.real_cl = toolchain.primary_cl;
            p.log_path = paths.log;
            p.cl_tool_exe = cg::msbuild::detail::current_exe_name();
            p.cl_tool_path = cg::msbuild::detail::current_exe_dir();
            p.extra_args = inv.msbuild_args;
            p.mode = mode;
            p.stub_tool_dir = paths.stub_tool_dir;
            p.int_dir = paths.int_dir;
            p.out_dir = paths.out_dir;
            p.cl_map = toolchain.cl_map;
            const cg::msbuild::ExtractRunResult extract =
                cg::msbuild::run_extract(p);
            const int msbuild_exit = extract.exit_code;
            if (msbuild_exit != 0)
            {
                // 构建后步骤失败归类（tee 捕获的构建输出供判形）：
                // MSB3073/exec 类（VCEnd/PostBuildEvent 找不到要复制
                // 的产物）在记录模式属预期——替身零写盘，下游产物根本
                // 不存在，复制/校验步骤必然失败；编译命令捕获不受影
                // 响。退出码语义不变，仅提示归类。
                const std::string build_text =
                    cg::util::ascii_lower(extract.out + "\n" + extract.err);
                const bool exec_failure =
                    build_text.find("msb3073") != std::string::npos
                    || (build_text.find("exited with code") != std::string::npos
                        && (build_text.find("postbuildevent")
                                != std::string::npos
                            || build_text.find("vcend") != std::string::npos));
                if (exec_failure)
                {
                    if (!full_build)
                    {
                        std::println(
                            std::cerr,
                            "ccg msbuild: note: MSBuild exited {} for "
                            "{} on post-build step failures (MSB3073/"
                            "exec class: VCEnd/PostBuildEvent copy or "
                            "verify steps found their products missing "
                            "- record-mode stubs write none; expected) "
                            "- the captured compile commands are still "
                            "translated and indexed",
                            msbuild_exit,
                            stem);
                    }
                    else
                    {
                        std::println(
                            std::cerr,
                            "ccg msbuild: MSBuild exited {} for {} - "
                            "captured invocations are still translated "
                            "and indexed",
                            msbuild_exit,
                            stem);
                    }
                }
                else if (!full_build && !inv.msbuild_allow_failure)
                {
                    // --allow-failure：用户明示接受非零退出码（部署断
                    // 言/测试工程兜底检查等对沙盒不友好的自定义
                    // Target 是典型场景——编译命令捕获不受影响，捕获
                    // 数据可信）。失败保旧（联动契约，MSBuild 管线
                    // 规格）——仅记录模式：非 exec 类失败 = 项目评估/
                    // 编排层坏了（坏 XML、缺 import、 MSBuild 自身崩
                    // 溃），记录模式桩零写盘、本不该有构建期失败，此
                    // 时捕获内容不可信。放弃本配置的语料刷新——不写新
                    // cdb、库一行不动、注册表条目不更新；上一个完整好
                    // 态永远是库的当前态，绝无半库。退出码带 1 让联动
                    // 触发方把队列行保留到下一次事件重试。
                    std::println(
                        std::cerr,
                        "ccg msbuild: project refresh aborted; "
                        "database keeps the previous corpus (MSBuild "
                        "exited {} for {} - not an expected exec-class "
                        "failure)",
                        msbuild_exit,
                        stem);
                    return true;
                }
                else
                {
                    // --full-build 保持历史诚实契约：编译失败类（如
                    // #error TU）下 wrapper 已在转发前记录了完整调用
                    // 面，捕获可信，仍翻译已捕获内容（完整性门）。
                    // --allow-failure 走同一通 道，但额外回显
                    // MSBuild 原始输出（tee 的 stdout/stderr 后段）供
                    // 排查非编译类失败的具体原因。
                    std::println(
                        std::cerr,
                        "ccg msbuild: MSBuild exited {} for {} - "
                        "captured invocations are still translated "
                        "and indexed",
                        msbuild_exit,
                        stem);
                    if (inv.msbuild_allow_failure)
                    {
                        std::println(
                            std::cerr,
                            "ccg msbuild: --allow-failure: showing "
                            "MSBuild raw output (last 80 lines):");
                        const std::string combined =
                            extract.out + "\n" + extract.err;
                        std::size_t start = 0;
                        if (const std::size_t total =
                                std::ranges::count(combined, '\n');
                            total > 80)
                        {
                            std::size_t seen = 0;
                            for (std::size_t i = combined.size(); i > 0; --i)
                            {
                                if (combined[i - 1] == '\n')
                                {
                                    ++seen;
                                    if (seen == 80)
                                    {
                                        start = i;
                                        break;
                                    }
                                }
                            }
                        }
                        std::println(
                            std::cerr,
                            "{}",
                            std::string_view{combined}.substr(start));
                    }
                }
            }

            // 本运行 token 过滤：prune 删旧库是主路径，token 过滤是
            // 纵深防御（prune 失败时上一轮的行绝不混进本次翻译）。
            capture = cg::msbuild::read_wrap_log(
                paths.log,
                cg::msbuild::detail::capture_token_of_log_path(paths.log));
            for (const std::string& err : capture.errors)
            {
                std::println(
                    std::cerr,
                    "ccg msbuild: wrap capture error: {}",
                    err);
            }

            // 金丝雀的输入面要在调用清单被搬走之前采下：泄漏扫描
            // 在后面才跑，那时 capture.invocations 已经空了。
            if (record_run)
            {
                declared_outputs =
                    cg::msbuild::capture_declared_outputs(capture);
            }
            invocations = std::move(capture.invocations);
            return false;
        }

        /**
         * @brief 沙箱泄漏扫描：跑前的真实树快照与运行窗口起点（构造时采下），
         *        扫描后的泄漏与生成器产物清单。
         */
        class LeakScan
        {
        public:
            std::vector<cg::msbuild::TreeFileState> tree_before;
            std::filesystem::file_time_type         run_start{};
            std::vector<std::string>                sandbox_leaks;
            std::vector<std::string>                generator_products;

            /** @brief 只在记录通道采基准；必须在工具链发现之前构造。 */
            LeakScan(
                const std::string& root,
                const std::string& layout_root,
                bool               record_run);

            /**
             * @brief 记录通道的沙箱泄漏扫描：树差集、改写面、金丝雀扩面与汇总
             *        打印。
             *
             * @internal 只在记录通道有意义（`record_run` 为假时什么都不做）。
             */
            void scan(
                const std::string&   root,
                const std::string&   layout_root,
                const std::string&   input,
                bool                 record_run,
                const ConfigPaths&   paths,
                const ChannelOutput& channel);

            /** @brief 跑前快照里没有、跑后快照里有的相对路径。 */
            [[nodiscard]]
            auto fresh_files(
                const std::vector<cg::msbuild::TreeFileState>& tree_after) const
                -> std::vector<std::string>;

            /** @brief 已报泄漏路径的绝对拼写（小写、正斜杠），供金丝雀去重。 */
            [[nodiscard]]
            auto lowered_leak_paths(const std::string& root) const
                -> std::vector<std::string>;
        };

        LeakScan::LeakScan(
            const std::string& root,
            const std::string& layout_root,
            bool               record_run)
        {
            // 泄漏判定的基准尽早落锚（cl 解析的 MSBuild -getProperty 逐工程
            // 询问要数秒，快照若在其后就有一段"启动窗口盲区"——窗口内落进
            // 真实树的文件两边快照都在，新增/改写判定都看不见）。快照与金
            // 丝雀窗口起点都放询问之前：进程启动后任何时刻写进真实树的产
            // 物都在判定窗口内。
            if (record_run)
            {
                tree_before = cg::msbuild::snapshot_tree_states(
                    root,
                    {root + "/.ccg", layout_root});
                run_start = std::filesystem::file_time_type::clock::now();
            }
        }

        auto LeakScan::fresh_files(
            const std::vector<cg::msbuild::TreeFileState>& tree_after) const
            -> std::vector<std::string>
        {
            std::vector<std::string> after;
            for (const cg::msbuild::TreeFileState& s : tree_after)
            {
                after.push_back(s.rel);
            }
            std::vector<std::string> before;
            for (const cg::msbuild::TreeFileState& s : tree_before)
            {
                before.push_back(s.rel);
            }
            return cg::msbuild::new_files_since(before, after);
        }

        auto LeakScan::lowered_leak_paths(const std::string& root) const
            -> std::vector<std::string>
        {
            std::vector<std::string> out;
            for (const std::string& l : sandbox_leaks)
            {
                out.push_back(
                    cg::util::ascii_lower(
                        cg::util::to_forward_slashes(root + "/" + l)));
            }
            return out;
        }

        void LeakScan::scan(
            const std::string&   root,
            const std::string&   layout_root,
            const std::string&   input,
            bool                 record_run,
            const ConfigPaths&   paths,
            const ChannelOutput& channel)
        {
            // 沙箱泄漏扫描（仅记录通道——求值不建沙箱、full-build 产物
            // 落真树均不扫）：真实树新增/被改写的构建产物 → 具名
            // sandbox-leak 警告，摘要与 JSON 都如实标注，绝不静默。生成
            // 器正常产物（MIDL 的 tlb/生成头、CustomBuild 生成物）降级为
            // info 级汇总行——记录模式生成器真跑、产物按工程声明落真树，
            // 不是泄漏（真实 MSBuild 工程语料实测 164 条全为生成器正常
            // 产物）。改写形态覆盖"构建后步骤把产物复制到工程树既有文
            // 件"（新增 diff 抓不到）。
            std::vector<std::string> generated_sources;

            if (record_run)
            {
                const std::vector<cg::msbuild::TreeFileState> tree_after =
                    cg::msbuild::snapshot_tree_states(
                        root,
                        {root + "/.ccg", layout_root});

                const std::vector<std::string> fresh = fresh_files(tree_after);
                const std::vector<std::string> declared =
                    cg::msbuild::generator_declared_source_outputs(input);
                const cg::msbuild::SandboxDiff diff =
                    cg::msbuild::classify_new_tree_files(root, fresh, declared);
                sandbox_leaks = diff.leaks;
                generated_sources = diff.generated_sources;
                generator_products = diff.generator_products;
                // 改写面：声明过的生成器源码输出被重新生成属正常（真跑的
                // 生成器），其余既有文件的改写计为泄漏（与新增面同白名单）。
                const std::vector<std::string> overwritten =
                    cg::msbuild::overwritten_files_between(
                        tree_before,
                        tree_after);
                if (!overwritten.empty())
                {
                    const cg::msbuild::SandboxDiff rewrite_diff =
                        cg::msbuild::classify_new_tree_files(
                            root,
                            overwritten,
                            declared);
                    sandbox_leaks.insert(
                        sandbox_leaks.end(),
                        rewrite_diff.leaks.begin(),
                        rewrite_diff.leaks.end());
                    generator_products.insert(
                        generator_products.end(),
                        rewrite_diff.generator_products.begin(),
                        rewrite_diff.generator_products.end());
                }
                for (const std::string& leak : sandbox_leaks)
                {
                    std::println(
                        std::cerr,
                        "ccg msbuild: sandbox-leak: {} (new or "
                        "overwritten build product in the project "
                        "tree outside {})",
                        leak,
                        paths.sandbox_root);
                }
                // 金丝雀扩面：argv 声明的输出路径落在沙盒与 .ccg 之外时，
                // 树差集看不见（根外硬编码输出静默逃逸实测）；树内路径与跑
                // 前快照比对，树外路径退回运行窗口判定。no-op 语义下替身
                // 零写盘，理论零触发——它只负责把"零写盘被破坏"叫出来。

                const std::vector<std::string> reported_lower =
                    lowered_leak_paths(root);
                const std::vector<std::string> canary =
                    cg::msbuild::scan_declared_output_leaks(
                        channel.declared_outputs,
                        tree_before,
                        root,
                        {paths.sandbox_root, layout_root, root + "/.ccg"},
                        run_start,
                        reported_lower);
                for (const std::string& leak : canary)
                {
                    std::println(
                        std::cerr,
                        "ccg msbuild: sandbox-leak: {} (new or "
                        "overwritten build product outside {} at a "
                        "captured-argv output path)",
                        leak,
                        paths.sandbox_root);
                }
                sandbox_leaks.insert(
                    sandbox_leaks.end(),
                    canary.begin(),
                    canary.end());
                for (const std::string& gen : generated_sources)
                {
                    std::println(
                        std::cerr,
                        "ccg msbuild: note: generated source in the "
                        "project tree (declared CustomBuild output): "
                        "{}",
                        gen);
                }
                // 生成器正常产物的 info 级汇总行：落在沙盒外但属生成器正
                // 常产物（MIDL 的 tlb/生成头、CustomBuild 生成物）——不逐
                // 条刷屏，一条汇总如实报数；真意外写入仍逐条报 leak。
                if (!generator_products.empty())
                {
                    std::println(
                        std::cerr,
                        "ccg msbuild: note: out-of-sandbox generator "
                        "products: {} (expected)",
                        generator_products.size());
                }
            }
        }

    } // namespace detail

} // namespace cg::cli
#endif // defined(_WIN32)
