/**
 * @module cg.clang.bmi.build
 *
 * @brief 接口 BMI 的构建：标准库模块产物（捐赠、复用、编译交换）、
 * 扫描旗标基座与整批扫描、层内构建任务、缓存目录维护、
 * 模块归属冲突的点名。
 */
export module cg.clang.bmi.build;

import std;
import cg.util;
import cg.clang.capi;
import cg.clang.driver;
import cg.clang.compile_db;
import cg.clang.bmi.model;
import cg.clang.bmi.manifest;
import cg.clang.bmi.toolchain;
import cg.clang.bmi.scan;

export namespace cg::clang
{

    /**
     * @brief 判定错误文本是否为模块归属冲突诊断（同一声明在一处附着于
     *        命名模块、在另一处附着于 global module 的重复声明）。
     *
     * clang 的三条拼写（"declaration of 'X' in the global module follows
     * declaration in module N"、"… in module M follows declaration in the
     * global module"、"… in module M follows declaration in module N"）共享
     * "follows declaration in" 尾巴，且必然点名 global module 或两个命名
     * 模块之一。检测按子串锚各自独立查找（折行安全：诊断在终端列宽处
     * 断行时锚仍齐）。
     *
     * 典型工程形状：接口生成头经 `export { #include ... }` 与全局片段两路
     * 包含同一接口名（或两份生成头各出一份声明），命名模块侧与 global
     * module 侧各得一次声明——MSVC 的模块实现宽容此形状、真实构建通过，
     * clang 拒绝。归属选择是工程侧导出面决策，索引器不代为改写，只点名
     * 诊断（见 module_attachment_conflict_failure）。
     */
    [[nodiscard]]
    inline auto is_module_attachment_conflict(std::string_view text) -> bool
    {
        return text.find("follows declaration in") != std::string_view::npos
               && (text.find("in the global module") != std::string_view::npos
                   || text.find("in module ") != std::string_view::npos);
    }

    /**
     * @brief 模块归属冲突的点名失败文本：编译器诊断首行 + 两条工程侧
     *        修法（导出面决策留给工程自身）。
     *
     * @param first_line 编译器诊断（回显到首行足够定位；完整拼写已由
     *                  is_module_attachment_conflict 在全文上判定）。
     * @param module_name 可得的模块名：BMI 自建侧已知、传入点名；消费侧
     *                    诊断自带模块名、传空则文本不重复点名。
     */
    [[nodiscard]]
    inline auto module_attachment_conflict_failure(
        std::string_view first_line,
        std::string_view module_name) -> std::string
    {
        // 嵌套 format 调用先落局部变量：直接作为外层 format 的参数会让
        // MSVC 对外层格式串的编译期校验失手（C7595 非常量表达式）。
        const std::string named =
            module_name.empty() ? std::string{}
                                : std::format("module '{}' vs ", module_name);
        return std::format(
            "module-attachment-conflict: {} - one declaration reached two "
            "module attachments ({}the global module and a named module; "
            "MSVC tolerates this shape, clang rejects it); project-side "
            "options: (a) move the offending generated header includes into "
            "the `module;` global fragment and re-export just the needed "
            "names with `export using`, or (b) include each generated "
            "header exactly once inside the purview (drop the "
            "`export {{ #include ... }}` / interface-definition double "
            "include)",
            first_line,
            named);
    }

    namespace detail
    {

        /**
         * @brief std 系模块的 pcm 落点：配置目录下以模块名命名的 .pcm。
         */
        [[nodiscard]]
        auto std_pcm_path(
            const std::string& config_dir,
            std::string_view   module) -> std::string
        {
            namespace fs = std::filesystem;
            return cg::util::norm_path(
                (fs::path{config_dir} / std::format("{}.pcm", module))
                    .lexically_normal()
                    .generic_string());
        }

        /**
         * @brief 从兄弟配置目录寻找同生产者的 std pcm 捐赠。
         *
         * @internal 跨配置 std 捐赠：布局改版后每个配置目录各有自己的引
         * 擎目录与台账，本清单 miss 的 std pcm 从兄弟配置目录扫描同一生产
         * 者产出（同源路径 + 同内容哈希 + 同命令摘要 = 同 pcm 字节）拷贝
         * 重定位，绝不共享句柄——33MB 级 std 不因布局改版退化为每配置重
         * 编。命中条件与清单内捐赠同等保守。
         *
         * @return 命中返回路径与尺寸；未命中返回空路径。
         */
        [[nodiscard]]
        auto cross_config_donor(
            const std::string& ccg_config_dir,
            const std::string& shared_ccg_root,
            const std::string& engine_key,
            const std::string& engine_version,
            std::string_view   module,
            const std::string& command,
            const std::string& source,
            const std::string& source_hash) -> DonorPcm
        {
            namespace fs = std::filesystem;
            if (ccg_config_dir.empty())
            {
                return {};
            }
            std::error_code lec;
            for (const fs::directory_entry& sibling :
                 fs::directory_iterator(fs::path{shared_ccg_root}, lec))
            {
                std::error_code sec;
                if (!sibling.is_directory(sec))
                {
                    continue;
                }
                std::error_code bec;
                for (const fs::directory_entry& bmi_dir :
                     fs::directory_iterator(sibling.path(), bec))
                {
                    std::error_code dec;
                    if (!bmi_dir.is_directory(dec))
                    {
                        continue;
                    }
                    if (!bmi_dir.path().filename().generic_string().starts_with(
                            "bmi-self-"))
                    {
                        continue;
                    }
                    const fs::path donor_engine = bmi_dir.path() / engine_key;
                    const fs::path donor_manifest =
                        donor_engine / "manifest.json";
                    std::error_code mec;
                    if (!fs::is_regular_file(donor_manifest, mec))
                    {
                        continue;
                    }
                    const auto donor_text =
                        cg::util::read_text_file(donor_manifest.string());
                    if (!donor_text.has_value())
                    {
                        continue;
                    }
                    const auto other = manifest_from_json(*donor_text);
                    if (!other.has_value() || other->engine != engine_version)
                    {
                        continue;
                    }
                    for (const BmiEntry& e : other->entries)
                    {
                        if (e.name != module || !e.std_module
                            || e.command != command || e.source != source
                            || e.hash != source_hash || e.pcm.empty()
                            || e.pcm_size <= 0)
                        {
                            continue;
                        }
                        const fs::path  donor = donor_engine / fs::path{e.pcm};
                        std::error_code cec;
                        if (fs::is_regular_file(donor, cec)
                            && artifact_size(
                                   donor.lexically_normal().generic_string())
                                   == e.pcm_size)
                        {
                            return DonorPcm{
                                donor.lexically_normal().generic_string(),
                                e.pcm_size};
                        }
                    }
                }
            }
            return {};
        }

        /**
         * @brief 合成 std 系模块的生产 argv（方言形态由 ctx 决定）。
         *
         * @internal 参数向量不含引擎可执行路径：run_tool 的首参（进程可执
         * 行栏）已携带它，run_process 又把它拼成命令行首 token
         * （"exe" + 参数）——参数向量里再带一份，引擎 .exe 路径就会
         * 在命令行出现两遍，第二份是真实存在的文件，被 clang 当作额外
         * 输入。std 路径的合成 argv 无 /TP，clang-cl 把 .exe 归为 linker
         * input 只出警告，此前侥幸成功；这与接口路径（/TP 把它强制成
         * C++ 输入，双输入 + -clang:-o 即 cannot specify -o when
         * generating multiple output files，参数逃逸真凶）是同源的结构
         * 问题，一并根除。
         */
        [[nodiscard]]
        auto synthesize_argv(
            const StdBuildCtx& ctx,
            const std::string& source,
            const std::string& feed_std_pcm) -> std::vector<std::string>
        {
            std::vector<std::string> argv;
            if (ctx.dialect_cl)
            {
                argv.emplace_back("--driver-mode=cl");
                argv.emplace_back("/EHsc");
                argv.emplace_back(ctx.cl_std);
                argv.emplace_back("-Wno-include-angled-in-module-purview");
            }
            else
            {
                argv.emplace_back(std::format("-std={}", ctx.opt.std_value));
                for (const std::string& axis : ctx.langopt_axes)
                {
                    argv.push_back(axis);
                }
            }
            argv.emplace_back("-Wno-reserved-module-identifier");
            if (!feed_std_pcm.empty())
            {
                argv.emplace_back(
                    std::format("-fmodule-file=std={}", feed_std_pcm));
            }
            argv.emplace_back("-x");
            argv.emplace_back("c++-module");
            argv.emplace_back("--precompile-reduced-bmi");
            if (ctx.dialect_cl)
            {
                for (const std::string& dir : ctx.std_source.wiring)
                {
                    argv.emplace_back("-imsvc");
                    argv.push_back(dir);
                }
            }
            else
            {
                for (const std::string& w : ctx.std_source.wiring)
                {
                    argv.push_back(w);
                }
            }
            argv.push_back(source);
            return argv;
        }

        /**
         * @brief 上一轮清单命中时的复用：盘上 pcm 完好则直接复用；半截
         *        则从本清单记录的旧位置拷回恢复。
         *
         * @internal 0 字节/半截/尺寸不符：同轮失效（丢缓存），先试同
         * 清单的 donor，仍不可用则落回本地重建。
         *
         * @return 成功返回 pcm 路径；未命中或不可复用返回空串。
         */
        [[nodiscard]]
        auto try_reuse_prior(
            const StdBuildCtx& ctx,
            StdBuildIo&        io,
            const std::string& pcm,
            const std::string& command,
            const BmiEntry*    entry_prior,
            const SourceCheck& check) -> std::string
        {
            namespace fs = std::filesystem;
            if (!ctx.opt.force && check.matches_prior && entry_prior != nullptr
                && entry_prior->command == command)
            {
                const std::int64_t cached =
                    cached_pcm_size(pcm, entry_prior->pcm_size);
                if (cached > 0)
                {
                    BmiEntry entry = *entry_prior;
                    entry.mtime = check.stat.mtime;
                    entry.size = check.stat.size;
                    entry.pcm = pcm_rel(ctx.engine_dir, pcm);
                    entry.pcm_size = cached;
                    entry.config = ctx.opt.db_config_label;
                    io.manifest.entries.push_back(std::move(entry));
                    ++io.out.reused;
                    return pcm;
                }
                if (entry_prior != nullptr && !entry_prior->pcm.empty())
                {
                    const fs::path donor =
                        fs::path{ctx.engine_dir} / fs::path{entry_prior->pcm};
                    if (copy_donor_verified(
                            donor.lexically_normal().generic_string(),
                            pcm,
                            entry_prior->pcm_size))
                    {
                        BmiEntry entry = *entry_prior;
                        entry.mtime = check.stat.mtime;
                        entry.size = check.stat.size;
                        entry.pcm = pcm_rel(ctx.engine_dir, pcm);
                        entry.pcm_size = entry_prior->pcm_size;
                        entry.config = ctx.opt.db_config_label;
                        io.manifest.entries.push_back(std::move(entry));
                        ++io.out.reused;
                        return pcm;
                    }
                }
            }
            return std::string{};
        }

        /**
         * @brief 登记一条 std 系模块的清单条目并计数（成功出口的公共步）。
         *
         * @internal 捐赠与本地编译两个出口的条目字段面同构（std 条目的
         *           requires_names 恒空），仅 pcm 尺寸来源与计数器不同。
         */
        void register_std_entry(
            const StdBuildCtx& ctx,
            StdBuildIo&        io,
            std::string_view   module,
            const std::string& source,
            const std::string& pcm,
            const std::string& command,
            const SourceCheck& check,
            std::int64_t       pcm_size,
            bool               reused)
        {
            BmiEntry entry;
            entry.name = std::string{module};
            entry.source = source;
            entry.hash = check.hash;
            entry.mtime = check.stat.mtime;
            entry.size = check.stat.size;
            entry.command = command;
            entry.pcm = pcm_rel(ctx.engine_dir, pcm);
            entry.pcm_size = pcm_size;
            entry.std_module = true;
            entry.config = ctx.opt.db_config_label;
            io.manifest.entries.push_back(std::move(entry));
            if (reused)
            {
                ++io.out.reused;
            }
            else
            {
                ++io.out.built;
            }
        }

        /**
         * @brief 跨配置捐赠：本配置清单 miss（首跑）时从兄弟配置目录拷贝
         *        同一生产者产出，30+ MB 的 std 接口不重编。
         *
         * @internal donor 记录尺寸必须 >0，复制后目标尺寸必须与之一致。
         *
         * @return 捐赠成功返回 pcm 路径；无可捐赠返回空串。
         */
        [[nodiscard]]
        auto try_donor_copy(
            const StdBuildCtx& ctx,
            StdBuildIo&        io,
            std::string_view   module,
            const std::string& source,
            const std::string& pcm,
            const std::string& command,
            const SourceCheck& check) -> std::string
        {
            if (!ctx.opt.force)
            {
                const DonorPcm donor = cross_config_donor(
                    ctx.opt.ccg_config_dir,
                    ctx.shared_ccg_root,
                    ctx.engine_key,
                    ctx.engine_version,
                    module,
                    command,
                    source,
                    check.hash);
                if (!donor.path.empty()
                    && copy_donor_verified(donor.path, pcm, donor.size))
                {
                    register_std_entry(
                        ctx,
                        io,
                        module,
                        source,
                        pcm,
                        command,
                        check,
                        donor.size,
                        /*reused=*/true);
                    return pcm;
                }
            }
            return std::string{};
        }

        /**
         * @brief 本地编译产出 std pcm：产出先落唯一 tmp，exit 0 且
         *        size>0 才原子替换正式名。
         *
         * @internal 失败删 tmp、旧 pcm 原样保留；失败细节（exit 码与输出
         * 首行）整体赋给 io.std_error。
         *
         * @return 成功返回 pcm 路径；失败返回空串。
         */
        [[nodiscard]]
        auto compile_and_swap(
            const StdBuildCtx&       ctx,
            StdBuildIo&              io,
            std::string_view         module,
            const std::string&       source,
            const std::string&       pcm,
            std::vector<std::string> argv,
            const std::string&       command,
            const SourceCheck&       check) -> std::string
        {
            namespace fs = std::filesystem;
            const fs::path pcm_tmp_path =
                cg::util::platform::unique_temp_path(fs::path{pcm});
            const std::string pcm_tmp = pcm_tmp_path.generic_string();
            if (ctx.dialect_cl)
            {
                argv.emplace_back("-clang:-o");
                argv.push_back(std::format("-clang:{}", pcm_tmp));
            }
            else
            {
                argv.emplace_back("-o");
                argv.push_back(pcm_tmp);
            }
            const ProcResult   r = run_tool(ctx.driver, argv);
            const std::int64_t produced =
                r.started && r.exit_code == 0 ? artifact_size(pcm_tmp) : 0;
            if (produced > 0
                && cg::util::platform::atomic_replace(
                    pcm_tmp_path,
                    fs::path{pcm}))
            {
                register_std_entry(
                    ctx,
                    io,
                    module,
                    source,
                    pcm,
                    command,
                    check,
                    produced,
                    /*reused=*/false);
                return pcm;
            }
            cg::util::platform::remove_file(pcm_tmp_path);
            io.std_error =
                produced == 0 && r.started && r.exit_code == 0
                    ? std::string{"output missing or empty"}
                    : std::format(
                          "exit {}",
                          r.exit_code == -1 && !r.started ? -1 : r.exit_code);
            if (!r.err.empty())
            {
                io.std_error += "; " + first_line_of(r.err);
            }
            else if (!r.out.empty())
            {
                io.std_error += "; " + first_line_of(r.out);
            }
            return std::string{};
        }

        /**
         * @brief 构建或复用一个 std 系模块（std/std.compat）的 BMI。
         *
         * 尝试次序：上一轮清单命中复用（半截产物先经同清单 donor 恢复）
         * → 跨配置捐赠 → 本地编译。命令摘要是 canonical 串（argv 逐项 +
         * 换行连接）的哈希、即缓存身份——argv 的拼装顺序就是其语义。三
         * 个成功出口各登记一条清单条目并计数；失败细节写入 io.std_error
         * 并返回空串（std.compat 的返回值可弃——其可用性由盘上产物判
         * 定）。
         */
        auto build_std_module(
            const StdBuildCtx& ctx,
            StdBuildIo&        io,
            std::string_view   module,
            const std::string& source,
            const std::string& feed_std_pcm) -> std::string
        {
            const std::string pcm = std_pcm_path(ctx.config_dir, module);
            const std::vector<std::string> argv =
                synthesize_argv(ctx, source, feed_std_pcm);
            std::string canonical;
            for (const std::string& a : argv)
            {
                canonical += a + "\n";
            }
            const std::string command = hash_text(canonical);
            const auto        it = ctx.prior.find(
                bmi_entry_key(module, std::string_view{command}));
            const BmiEntry* entry_prior =
                it == ctx.prior.end() ? nullptr : &it->second;
            const SourceCheck check = check_source(source, entry_prior);
            const std::string reused =
                try_reuse_prior(ctx, io, pcm, command, entry_prior, check);
            if (!reused.empty())
            {
                return reused;
            }
            const std::string donated =
                try_donor_copy(ctx, io, module, source, pcm, command, check);
            if (!donated.empty())
            {
                return donated;
            }
            return compile_and_swap(
                ctx,
                io,
                module,
                source,
                pcm,
                argv,
                command,
                check);
        }

        /** @brief gnu 方言扫描基座：fallback argv + 可选 -I 工程根。 */
        [[nodiscard]]
        inline auto gnu_base_argv(const std::string& root)
            -> std::vector<std::string>
        {
            std::vector<std::string> argv = fallback_argv();
            if (!root.empty())
            {
                argv.emplace_back("-I");
                argv.push_back(root);
            }
            return argv;
        }

        /**
         * @brief cl 方言扫描基座：driver-mode、/EHsc、/std、pin 目录与 /D。
         *
         * @param pin_dirs 钉扎目录（msvc-stl 无布线时为记录 include 切片，
         *                 其余情形为 std 源布线）。
         */
        [[nodiscard]]
        inline auto cl_base_argv_of(
            const std::string&              cl_std,
            const std::vector<std::string>& pin_dirs,
            const std::vector<std::string>& cl_defines,
            const std::string&              root) -> std::vector<std::string>
        {
            std::vector<std::string> argv{"--driver-mode=cl", "/EHsc", cl_std};
            for (const std::string& dir : pin_dirs)
            {
                argv.emplace_back("-imsvc");
                argv.push_back(dir);
            }
            for (const std::string& define : cl_defines)
            {
                argv.emplace_back("/D");
                argv.push_back(define);
            }
            if (!root.empty())
            {
                argv.emplace_back("-I");
                argv.push_back(root);
            }
            return argv;
        }

        /**
         * @brief 单个翻译单元的扫描旗标。
         *
         * db 路线优先记录 argv（剥离 MSVC 模块开关后）；无记录权威的
         * 单元按方言取基座，gnu 兜底再叠 -std 与语言选项轴。
         */
        [[nodiscard]]
        inline auto unit_scan_flags_of(
            const ScanFlagsBase&                        base,
            const cg::util::StringMap<MsvcModuleStrip>& stripped,
            const std::string& file) -> std::vector<std::string>
        {
            if (base.db)
            {
                if (const auto it = stripped.find(file); it != stripped.end())
                {
                    return it->second.argv;
                }
                if (base.cl)
                {
                    return base.cl_base; // 无记录权威的 cl 单元：合成兜底
                }
                std::vector<std::string> flags;
                flags.emplace_back(std::format("-std={}", base.std_value));
                for (const std::string& axis : base.langopt_axes)
                {
                    flags.push_back(axis);
                }
                for (const std::string& a : base.gnu_base)
                {
                    if (!a.starts_with("-std="))
                    {
                        flags.push_back(a);
                    }
                }
                return flags;
            }
            if (base.cl)
            {
                return base.cl_base;
            }
            return base.gnu_base;
        }

        /**
         * @brief 一批翻译单元的 P1689 扫描（逐文件旗标展开后共享发射体）。
         *
         * @param unified_flags 非空时全部文件共用该旗标（db 记录 argv）；
         *                      空时逐文件走 unit_scan_flags_of 组装。
         */
        [[nodiscard]]
        inline auto scan_unit_batch(
            const ScanFlagsBase&                        base,
            const cg::util::StringMap<MsvcModuleStrip>& stripped,
            const std::string&                          argv0,
            const std::string&                          scan_deps,
            const std::vector<std::string>&             files,
            bool                                        module_units_batch,
            const std::vector<std::string>*             unified_flags = nullptr)
            -> P1689Scan
        {
            std::vector<std::vector<std::string>> per_file;
            per_file.reserve(files.size());
            for (const std::string& file : files)
            {
                per_file.push_back(
                    unified_flags != nullptr
                        ? *unified_flags
                        : unit_scan_flags_of(base, stripped, file));
            }
            return run_p1689_scan(
                base.root,
                argv0,
                scan_deps,
                files,
                module_units_batch,
                per_file);
        }

        /**
         * @brief 层内单个 BMI 构建任务（每任务一个 clang 子进程）。
         *
         * @internal 源身份在任务体内、构建动作前一刻取——排队与调度延迟
         * 不拉长 stat 与编译器读源之间的观测窗口。异常收编为该节点的失败
         * 记名（工人线程里未捕获的 C++ 异常会终止整个进程）。
         */
        inline void run_layer_build_task(
            const std::vector<LayerPrep>&       preps,
            std::vector<LayerOutcome>&          outcomes,
            const cg::util::StringMap<BmiNode>& nodes,
            const std::string&                  driver,
            const std::string&                  engine_dir,
            const std::string&                  db_config_label,
            bool                                dialect_cl,
            std::size_t                         idx)
        {
            namespace fs = std::filesystem;
            const LayerPrep& prep = preps[idx];
            LayerOutcome&    slot = outcomes[idx];
            try
            {
                const BmiNode&    node = nodes.at(prep.name);
                const SourceCheck check =
                    check_source(node.source, prep.prior_entry);
                std::vector<std::string> argv = prep.argv;
                argv.push_back(node.source);
                // 唯一 tmp → 校验 size>0 → 原子替换；失败保留旧 pcm。
                const fs::path pcm_tmp_path =
                    cg::util::platform::unique_temp_path(fs::path{prep.pcm});
                const std::string pcm_tmp = pcm_tmp_path.generic_string();
                if (dialect_cl)
                {
                    argv.emplace_back("-clang:-o");
                    argv.push_back(std::format("-clang:{}", pcm_tmp));
                }
                else
                {
                    argv.emplace_back("-o");
                    argv.push_back(pcm_tmp);
                }
                const ProcResult   r = run_tool(driver, argv);
                const std::int64_t produced =
                    r.started && r.exit_code == 0 ? artifact_size(pcm_tmp) : 0;
                if (produced > 0
                    && cg::util::platform::atomic_replace(
                        pcm_tmp_path,
                        fs::path{prep.pcm}))
                {
                    BmiEntry entry;
                    entry.name = prep.name;
                    entry.source = node.source;
                    entry.hash = check.hash;
                    entry.mtime = check.stat.mtime;
                    entry.size = check.stat.size;
                    entry.command = prep.command;
                    entry.requires_names = node.direct;
                    entry.pcm = pcm_rel(engine_dir, prep.pcm);
                    entry.pcm_size = produced;
                    entry.config = db_config_label;
                    slot.entry = std::move(entry);
                    return;
                }
                cg::util::platform::remove_file(pcm_tmp_path);
                const std::string why =
                    r.started && r.exit_code == 0
                        ? (produced == 0
                               ? std::string{"output missing or empty"}
                               : std::string{"atomic replace failed"})
                        : (r.started ? std::format("exit {}", r.exit_code)
                                     : std::string{"spawn failed"});
                // 归属冲突（MSVC 宽容、clang 拒绝的生成头两路包含形状）
                // 升格为专属类并携带工程侧修法；判定在全文 stderr 上做
                // （该诊断按终端列宽折行，首行未必带齐锚），其余保持
                // module-build-failed 口径。
                slot.failure =
                    cg::clang::is_module_attachment_conflict(r.err)
                        ? cg::clang::module_attachment_conflict_failure(
                              first_line_of(r.err),
                              prep.name)
                        : std::format(
                              "module-build-failed: building the interface "
                              "BMI for '{}' from '{}' failed ({}{}) - the "
                              "TU and its dependents degrade to tier-1",
                              prep.name,
                              node.source,
                              why,
                              r.err.empty() ? std::string{}
                                            : "; " + first_line_of(r.err));
            }
            catch (const std::exception& e)
            {
                slot.failure = std::format(
                    "module-build-failed: building the interface BMI for "
                    "'{}' failed (internal error: {}) - the TU and its "
                    "dependents degrade to tier-1",
                    prep.name,
                    e.what());
            }
            catch (...)
            {
                slot.failure = std::format(
                    "module-build-failed: building the interface BMI for "
                    "'{}' failed (internal error: unknown) - the TU and "
                    "its dependents degrade to tier-1",
                    prep.name);
            }
        }

        /** @brief 缓存目录不存在则建（尽力请求 NTFS 压缩）。 */
        inline void ensure_cache_dir(const std::string& dir)
        {
            namespace fs = std::filesystem;
            std::error_code ec;
            if (fs::is_directory(fs::path{dir}, ec))
            {
                return;
            }
            fs::create_directories(fs::path{dir}, ec);
            cg::util::platform::enable_dir_compression(dir);
        }

        /** @brief 目标 mtime 是否早于宽限界（读不到时保守认为未过期）。 */
        [[nodiscard]]
        inline auto mtime_older_than_grace(
            const std::filesystem::path& p,
            std::chrono::hours           grace) -> bool
        {
            std::error_code ec;
            const auto      mtime = std::filesystem::last_write_time(p, ec);
            if (ec)
            {
                return false;
            }
            return std::filesystem::file_time_type::clock::now() - mtime
                   > grace;
        }

        /** @brief 台账条目的产物绝对路径（pcm 字段相对引擎目录）。 */
        [[nodiscard]]
        inline auto entry_artifact(
            const std::string& engine_dir,
            const BmiEntry&    e) -> std::filesystem::path
        {
            return std::filesystem::path{engine_dir}
                   / std::filesystem::path{e.pcm};
        }

        /** @brief 条目是否属于兄弟配置（pcm 首段不是本趟配置键）。 */
        [[nodiscard]]
        inline auto entry_of_other_config(
            const std::string& config_key,
            const BmiEntry&    e) -> bool
        {
            const std::size_t slash = e.pcm.find('/');
            return slash != std::string::npos
                   && e.pcm.substr(0, slash) != config_key;
        }

        /** @brief 条目产物路径的规范绝对形记进引用集（孤儿清扫豁免面）。 */
        inline void note_referenced_artifact(
            cg::util::StringSet& referenced,
            const std::string&   engine_dir,
            const BmiEntry&      e)
        {
            namespace fs = std::filesystem;
            referenced.insert(
                cg::util::norm_path(entry_artifact(engine_dir, e)
                                        .lexically_normal()
                                        .generic_string()));
        }

        /** @brief 清空引擎缓存目录并把清空事实记进结果与清单。 */
        inline void wipe_engine_cache_dir(
            const std::string& engine_dir,
            SelfBuildResult&   out,
            BmiManifest&       manifest,
            const char*        why)
        {
            namespace fs = std::filesystem;
            std::error_code rm;
            for (const fs::directory_entry& e :
                 fs::directory_iterator(engine_dir, rm))
            {
                fs::remove_all(e.path(), rm);
            }
            out.purged += manifest.entries.size();
            out.notes.push_back(
                std::format("BMI cache wiped ({}) - full rebuild", why));
            manifest = BmiManifest{};
        }

        /**
         * @brief cl 方言经典解析的合成兜底 argv。
         *
         * @param recipe_b true 时改用 gnu 拼写向量（--target 同源）。
         */
        [[nodiscard]]
        inline auto cl_parse_argv_of(
            bool                            recipe_b,
            const std::string&              cl_std,
            const std::string&              gnu_twin_std,
            const std::string&              cl_target,
            const std::vector<std::string>& wiring,
            const std::vector<std::string>& cl_defines,
            const std::string&              root) -> std::vector<std::string>
        {
            std::vector<std::string> argv;
            if (!recipe_b)
            {
                argv = {
                    "--driver-mode=cl",
                    "/EHsc",
                    cl_std,
                    "-Xclang",
                    "-fexternc-nounwind",
                    "-fstack-protector-strong",
                    "-fms-compatibility",
                    std::format("--target={}", cl_target)};
                for (const std::string& dir : wiring)
                {
                    argv.emplace_back("-imsvc");
                    argv.push_back(dir);
                }
                for (const std::string& define : cl_defines)
                {
                    argv.emplace_back("/D");
                    argv.push_back(define);
                }
            }
            else
            {
                argv = {
                    std::format("-std={}", gnu_twin_std),
                    std::format("--target={}", cl_target),
                    "-fms-compatibility",
                    "-Xclang",
                    "-fexternc-nounwind",
                    "-fstack-protector-strong"};
                for (const std::string& dir : wiring)
                {
                    argv.emplace_back("-isystem");
                    argv.push_back(dir);
                }
                for (const std::string& define : cl_defines)
                {
                    argv.emplace_back("-D");
                    argv.push_back(define);
                }
            }
            if (!root.empty())
            {
                argv.emplace_back("-I");
                argv.push_back(root);
            }
            return argv;
        }

        /**
         * @brief 诊断面：发往扫描器的完整 argv 单行拼写（打印即取证）。
         *
         * @param argv0 扫描命令首 token（驱动器或垫片）。
         */
        [[nodiscard]]
        inline auto describe_scan_argv(
            const std::string&              argv0,
            const std::vector<std::string>& flags,
            bool                            module_units_batch,
            const std::string&              file) -> std::string
        {
            std::string line = argv0;
            for (const std::string& a : flags)
            {
                line += " " + a;
            }
            if (module_units_batch)
            {
                line += " -x c++-module";
            }
            // -o <输入路径> 与发射体的归属回显注入保持一致。
            line += " -o " + file;
            line += " " + file;
            return line;
        }

    } // namespace detail
} // namespace cg::clang
