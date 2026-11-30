/**
 * @module cg.clang.bmi.cache
 *
 * @brief 自建流水线的缓存段（SelfBuildCache）：身份键与目录布局、
 * 先前清单装载、标准库产物构建、清单写回与孤儿清扫。
 */
export module cg.clang.bmi.cache;

import std;
import cg.util;
import cg.clang.capi;
import cg.clang.driver;
import cg.clang.bmi.model;
import cg.clang.bmi.manifest;
import cg.clang.bmi.toolchain;
import cg.clang.bmi.build;
import cg.clang.bmi.route;
import cg.clang.bmi.plan;

export namespace cg::clang
{

    namespace detail
    {

        /**
         * @brief 自建流水线的缓存段：身份键与目录布局、先前清单装载、
         * 标准库产物构建、清单写回与孤儿清扫。
         *
         * @internal 构造即定下缓存身份与目录布局；随后的成员函数按流程
         * 顺序逐个调用：先前清单装载、标准库产物构建（在依赖图构造之后）、
         * 清单写回与孤儿清扫（全部合成之后）。
         */
        class SelfBuildCache
        {
        public:
            SelfBuildCache(
                const SelfBuildOptions& opt,
                const SelfBuildRoute&   route,
                const DriverInfo&       info,
                const SelfBuildEngine&  engine,
                const SelfBuildScan&    scan,
                SelfBuildResult&        out);

            /// 先前清单装载：整目录清空、条目索引、清单头改写。
            void load_prior_manifest(
                const SelfBuildOptions& opt,
                const SelfBuildRoute&   route,
                const SelfBuildEngine&  engine,
                SelfBuildResult&        out);

            /// 构建或复用 std 与 std.compat 的模块产物，产出可用性与失败文本。
            void build_std_pcm(
                const SelfBuildOptions& opt,
                const SelfBuildRoute&   route,
                const DriverInfo&       info,
                const SelfBuildEngine&  engine,
                const SelfBuildScan&    scan,
                SelfBuildResult&        out);

            /// 清单写回与孤儿清扫：结转、乐观合并、排序原子写、孤儿回收。
            void write_back_manifest(
                const SelfBuildOptions& opt,
                SelfBuildResult&        out);

            /**
             * @brief 引擎驱动器自述三元组（-print-target-triple 首行；探询
             * 失败或空输出收敛为空串）。
             *
             * @internal 身份键的平台段与解析向量的 --target 同源于这一次探
             * 询：分开各探一次既多派生一个进程，也允许身份轴声称的体系与
             * 烤进 pcm 的 ABI 互漂。驱动器可随引擎在静止期切换，故按趟求值
             * （与消费视图的缓存形态一致），不做进程级静态缓存。
             */
            std::string driver_triple;
            /// 规范生产者 flag 向量哈希：命名本趟 pcm 子目录。
            std::string config_key;
            /// 引擎版本哈希的前 16 位：引擎目录名。
            std::string engine_key;
            /// 平台族的缓存根（配置目录下的 bmi-self-`<platform>`）。
            std::string bmi_root;
            /// 引擎目录（清单所在；写进结果对象的 cache_dir）。
            std::string engine_dir;
            /// 本趟配置键目录（pcm 落盘处）。
            std::string config_dir;
            /// 本趟写出的清单（引擎、引擎键、配置键、工具集与条目）。
            BmiManifest manifest;
            /// 先前清单的条目，按身份键（名字加命令摘要）索引。
            cg::util::StringMap<BmiEntry> prior;
            /// std 模块产物是否可用。
            bool std_available = false;
            /// std 模块产物不可用时的失败文本。
            std::string std_failure;
        };

        /**
         * @brief 探询引擎驱动器自述的目标三元组（-print-target-triple 首行）。
         *
         * @internal 探询失败或空输出收敛为空串；行尾的回车与空格剥掉。
         */
        [[nodiscard]]
        auto probe_driver_triple(const std::string& driver) -> std::string
        {
            const detail::ProcResult r =
                detail::run_tool(driver, {"-print-target-triple"});
            std::string triple =
                r.started && r.exit_code == 0
                    ? std::string{std::string_view{r.out}.substr(
                          0,
                          r.out.find('\n'))}
                    : std::string{};
            while (!triple.empty()
                   && (triple.back() == '\r' || triple.back() == ' '))
            {
                triple.pop_back();
            }
            return triple;
        }

        /**
         * @brief 身份键的平台段：原始三元组的消毒视图（目录名语境不允许
         * 其它字符，空探询收敛为 "unknown"）。
         */
        [[nodiscard]]
        auto platform_segment_of(const std::string& driver_triple)
            -> std::string
        {
            std::string safe;
            for (const char c : driver_triple)
            {
                const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                                || (c >= '0' && c <= '9') || c == '.'
                                || c == '_' || c == '-';
                safe += ok ? c : '_';
            }
            return safe.empty() ? std::string{"unknown"} : safe;
        }

        // ccg-out-param: 流水线各阶段共用的结果台账，构造段记下缓存目录
        SelfBuildCache::SelfBuildCache(
            const SelfBuildOptions& opt,
            const SelfBuildRoute&   route,
            const DriverInfo&       info,
            const SelfBuildEngine&  engine,
            const SelfBuildScan&    scan,
            SelfBuildResult&        out)
        {
            namespace fs = std::filesystem;
            driver_triple = detail::probe_driver_triple(info.driver);
            const std::string platform =
                detail::platform_segment_of(driver_triple);
            const std::string std_hash =
                route.std_source_resolved.std_path.empty()
                    ? std::string{"-"}
                    : detail::hash_source(route.std_source_resolved.std_path);
            config_key = detail::hash_text(
                std::format(
                    "mode={}\nconfig={}\nstd={}\ntriple={}\ntoolset={}\n"
                    "stdlib={}:{}:{}\nwiring={}\ncompat={}\nlangopts={}",
                    route.db ? "db" : "self",
                    opt.db_config_label,
                    opt.std_value,
                    platform,
                    route.std_source_resolved.toolset_id,
                    route.std_source_resolved.stdlib_impl,
                    route.std_source_resolved.std_path,
                    std_hash,
                    [&]
                    {
                        std::string joined;
                        for (const std::string& w :
                             route.std_source_resolved.wiring)
                        {
                            joined += w + ",";
                        }
                        return joined;
                    }(),
                    route.std_source_resolved.compat_path.empty()
                        ? std::string{"-"}
                        : std::format(
                              "{}:{}",
                              route.std_source_resolved.compat_path,
                              detail::hash_source(
                                  route.std_source_resolved.compat_path)),
                    [&]
                    {
                        if (opt.langopt_axes.empty())
                        {
                            return std::string{"-"};
                        }
                        std::string joined;
                        for (const std::string& axis : opt.langopt_axes)
                        {
                            joined += axis + ",";
                        }
                        return joined;
                    }()));
            engine_key = detail::hash_text(engine.version).substr(0, 16);

            bmi_root = cg::util::norm_path(
                (scan.ccg_cfg / std::format("bmi-self-{}", platform))
                    .lexically_normal()
                    .generic_string());
            engine_dir = cg::util::norm_path((fs::path{bmi_root} / engine_key)
                                                 .lexically_normal()
                                                 .generic_string());
            config_dir = cg::util::norm_path((fs::path{engine_dir} / config_key)
                                                 .lexically_normal()
                                                 .generic_string());
            out.cache_dir = engine_dir;
        }

        void SelfBuildCache::load_prior_manifest(
            const SelfBuildOptions& opt,
            const SelfBuildRoute&   route,
            const SelfBuildEngine&  engine,
            SelfBuildResult&        out)
        {
            namespace fs = std::filesystem;
            {
                std::optional<BmiManifest> previous;
                std::error_code            ec;
                const fs::path p = fs::path{engine_dir} / "manifest.json";
                if (fs::is_regular_file(p, ec))
                {
                    if (const auto manifest_text =
                            cg::util::read_text_file(p.string()))
                    {
                        previous = detail::manifest_from_json(*manifest_text);
                    }
                }
                manifest = previous.value_or(BmiManifest{});
                if (previous.has_value() && previous->engine != engine.version
                    && !opt.dry_run)
                {
                    const std::string was = previous->engine;
                    detail::wipe_engine_cache_dir(
                        engine_dir,
                        out,
                        manifest,
                        "was built by a different engine");
                    out.notes.back() += std::format(" (was '{}')", was);
                    previous.reset();
                }
                if (!opt.dry_run)
                {
                    std::error_code dex;
                    if (fs::is_directory(fs::path{engine_dir}, dex))
                    {
                        std::error_code sc;
                        for (const fs::directory_entry& e :
                             fs::directory_iterator(engine_dir, sc))
                        {
                            std::error_code   isc;
                            const std::string name =
                                e.path().filename().generic_string();
                            // 原子替换的唯一 tmp 也是常规文件：它不是旧扁平
                            // 布局的证据，并发写者更不能因此触发整目录清空。
                            if (e.is_regular_file(isc)
                                && name != "manifest.json"
                                && !name.ends_with(".tmp"))
                            {
                                detail::wipe_engine_cache_dir(
                                    engine_dir,
                                    out,
                                    manifest,
                                    "pre-rework flat-pcm cache layout "
                                    "detected");
                                break;
                            }
                        }
                    }
                }
            }
            for (BmiEntry& e : manifest.entries)
            {
                prior.emplace(
                    detail::bmi_entry_key(e.name, e.command),
                    std::move(e));
            }
            manifest.entries.clear();
            manifest.engine = engine.version;
            manifest.engine_key = engine_key;
            manifest.config_key = config_key;
            manifest.toolset_id = route.std_source_resolved.toolset_id;
        }

        void SelfBuildCache::build_std_pcm(
            const SelfBuildOptions& opt,
            const SelfBuildRoute&   route,
            const DriverInfo&       info,
            const SelfBuildEngine&  engine,
            const SelfBuildScan&    scan,
            SelfBuildResult&        out)
        {
            namespace fs = std::filesystem;
            if (route.std_source_resolved.stdlib_impl == "msvc-stl"
                && !route.std_source_resolved.note.empty())
            {
                std_failure = std::format(
                    "std-bmi-build-failed: {} - TUs importing std degrade to "
                    "tier-1 (imports still recorded from the P1689 scan)",
                    route.std_source_resolved.note);
                out.notes.push_back(std_failure);
            }
            else if (route.std_source_resolved.stdlib_impl.empty())
            {
                std_failure = std::format(
                    "std-bmi-build-failed: {} - TUs importing std degrade to "
                    "tier-1",
                    route.std_source_resolved.note);
                out.notes.push_back(std_failure);
            }
            else if (opt.dry_run)
            {
                std_available = true;
            }
            else
            {
                detail::ensure_cache_dir(bmi_root);
                detail::ensure_cache_dir(engine_dir);
                detail::ensure_cache_dir(config_dir);
                // 姊妹引擎目录只在显式 --force/--full 且超过宽限期时回收：
                // 增量/update 绝不删除其它引擎（及其下的配置目录）的缓存。
                // 别的引擎的 pcm 本引擎从不读取，留下的代价只是磁盘；而并发
                // 的另一配置可能正靠它工作。
                if (opt.force)
                {
                    std::error_code ec;
                    for (const fs::directory_entry& e :
                         fs::directory_iterator(bmi_root, ec))
                    {
                        std::error_code lec;
                        if (!e.is_directory(lec)
                            || e.path().filename().generic_string()
                                   == engine_key)
                        {
                            continue;
                        }
                        std::error_code tec;
                        const auto mtime = fs::last_write_time(e.path(), tec);
                        if (tec
                            || fs::file_time_type::clock::now() - mtime
                                   <= std::chrono::hours{1})
                        {
                            continue;
                        }
                        fs::remove_all(e.path(), ec);
                    }
                }
                const detail::StdBuildCtx std_ctx{
                    opt,
                    route.std_source_resolved,
                    info.driver,
                    config_dir,
                    engine_dir,
                    scan.shared_ccg_root,
                    engine_key,
                    engine.version,
                    route.cl_std,
                    opt.langopt_axes,
                    prior,
                    route.dialect_cl};
                detail::StdBuildIo std_io{manifest, out, std::string{}};
                const auto         t0 = std::chrono::steady_clock::now();
                const std::string  std_pcm = detail::build_std_module(
                    std_ctx,
                    std_io,
                    "std",
                    route.std_source_resolved.std_path,
                    "");
                std_available = !std_pcm.empty();
                if (std_available)
                {
                    const double seconds =
                        std::chrono::duration<double>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
                    const std::int64_t bytes = detail::artifact_size(std_pcm);
                    out.notes.push_back(
                        std::format(
                            "std BMI {} in {:.1f}s ({} MB, stdlib {}, cache "
                            "{})",
                            out.reused > 0 ? "reused" : "built",
                            seconds,
                            bytes / (1024 * 1024),
                            route.std_source_resolved.stdlib_impl,
                            engine_dir));
                    if (!route.std_source_resolved.compat_path.empty())
                    {
                        detail::build_std_module(
                            std_ctx,
                            std_io,
                            "std.compat",
                            route.std_source_resolved.compat_path,
                            std_pcm);
                    }
                }
                else
                {
                    std_failure = std::format(
                        "std-bmi-build-failed: building the std module BMI "
                        "from '{}' failed ({}) - TUs importing std degrade to "
                        "tier-1 (imports still recorded from the P1689 scan)",
                        route.std_source_resolved.std_path,
                        std_io.std_error.empty() ? "no output"
                                                 : std_io.std_error);
                    out.notes.push_back(std_failure);
                }
            }
        }

        void SelfBuildCache::write_back_manifest(
            const SelfBuildOptions& opt,
            SelfBuildResult&        out)
        {
            namespace fs = std::filesystem;
            if (!opt.dry_run)
            {
                const fs::path manifest_path{
                    fs::path{engine_dir} / "manifest.json"};
                // 宽限期：只有显式 --force/--full 且产物 mtime 超过 1 小时才
                // 允许删除。增量/update 从不删除任何缓存产物。
                constexpr std::chrono::hours grace{1};
                // pcm 拼写为
                // "`<config_key>`/`<module>`.pcm"；首段不是本趟配置键
                // 即兄弟配置的产物——即便 --force/--full 也不回收。
                cg::util::StringSet live;
                for (const BmiEntry& e : manifest.entries)
                {
                    live.insert(detail::bmi_entry_key(e.name, e.command));
                }
                cg::util::StringSet dropped;
                for (auto& [key, entry] : prior)
                {
                    if (live.contains(key))
                    {
                        continue; // 本趟已写出的版本
                    }
                    // 默认结转所有未参与本趟的条目（含兄弟配置与历史条目）：
                    // 增量运行绝不删除其它配置目录，且旧条目仍是引用集的一
                    // 部分，不会被清扫当作孤儿。
                    if (opt.force
                        && !detail::entry_of_other_config(config_key, entry)
                        && detail::mtime_older_than_grace(
                            detail::entry_artifact(engine_dir, entry),
                            grace))
                    {
                        dropped.insert(key);
                        ++out.purged;
                        continue;
                    }
                    manifest.entries.push_back(entry);
                    live.insert(key);
                }
                // 乐观合并：构建期间另一个进程可能已原子替换了清单。重读并
                // 并入本进程不知道的条目（绝不复活本趟显式丢弃的键），使
                // 2/3 并发写者不丢彼此的配置条目。最终一次原子替换保证读者
                // 永远看到合法 JSON。
                {
                    std::error_code sec;
                    if (fs::is_regular_file(manifest_path, sec))
                    {
                        if (const auto disk_text = cg::util::read_text_file(
                                manifest_path.string()))
                        {
                            if (const auto disk =
                                    detail::manifest_from_json(*disk_text);
                                disk.has_value()
                                && disk->engine == manifest.engine)
                            {
                                // 本趟已写出的条目不在 skip 集里——并集按身份
                                // 键去重；只有显式丢弃的键被排除。
                                cg::util::StringSet skip;
                                for (const std::string& key : dropped)
                                {
                                    skip.insert(key);
                                }
                                (void)detail::merge_manifest_entries(
                                    manifest,
                                    *disk,
                                    skip);
                            }
                        }
                    }
                }
                // 清单条目按 (name, command) 全序排序后落盘：层内并行只改变任
                // 务完成序，不改变条目集合——排序使清单跨并行度、跨运行形态
                // 逐字节稳定（条目查找全部走身份键，本无顺序语义；结转与乐观
                // 合并段同样参与排序，多次运行幂等）。
                std::ranges::sort(
                    manifest.entries,
                    [](const BmiEntry& a, const BmiEntry& b)
                    {
                        if (a.name != b.name)
                        {
                            return a.name < b.name;
                        }
                        return a.command < b.command;
                    });
                if (!manifest.entries.empty() || fs::exists(manifest_path))
                {
                    const std::string text = detail::manifest_to_json(manifest);
                    if (!cg::util::platform::atomic_write_file(
                            manifest_path,
                            text))
                    {
                        out.notes.push_back(
                            "BMI manifest write failed (the previous manifest "
                            "was kept; this run's cache entries are not "
                            "recorded)");
                    }
                }
                // 孤儿清扫：只允许显式 --force/--full；目标必须超过 1 小时
                // 宽限，且不在重新读取的完整清单（含兄弟配置）引用集中。
                // 清单读不回时整段跳过——没有完整引用集就无法证明任何文件
                // 是孤儿，宁可留盘也不误删别的配置。
                cg::util::StringSet referenced;
                bool                have_disk_manifest = false;
                {
                    for (const BmiEntry& e : manifest.entries)
                    {
                        detail::note_referenced_artifact(
                            referenced,
                            engine_dir,
                            e);
                    }
                    // 重新读取落盘的完整清单（并发写者可能刚并入新条目）。
                    std::error_code sec;
                    if (fs::is_regular_file(manifest_path, sec))
                    {
                        if (const auto disk_text = cg::util::read_text_file(
                                manifest_path.string()))
                        {
                            if (const auto disk =
                                    detail::manifest_from_json(*disk_text);
                                disk.has_value()
                                && disk->engine == manifest.engine)
                            {
                                for (const BmiEntry& e : disk->entries)
                                {
                                    detail::note_referenced_artifact(
                                        referenced,
                                        engine_dir,
                                        e);
                                }
                                have_disk_manifest = true;
                            }
                        }
                    }
                }
                if (opt.force && have_disk_manifest)
                {
                    std::vector<fs::path> dirs;
                    std::error_code       rec;
                    for (const fs::directory_entry& e :
                         fs::recursive_directory_iterator(engine_dir, rec))
                    {
                        std::error_code fec;
                        if (e.is_regular_file(fec))
                        {
                            const std::string name =
                                e.path().filename().generic_string();
                            if (name == "manifest.json"
                                || name.ends_with(".tmp"))
                            {
                                continue;
                            }
                            const std::string abs = cg::util::norm_path(
                                e.path().lexically_normal().generic_string());
                            if (referenced.contains(abs)
                                || !detail::mtime_older_than_grace(
                                    e.path(),
                                    grace))
                            {
                                continue;
                            }
                            std::error_code rm;
                            fs::remove(e.path(), rm);
                        }
                        else if (e.is_directory(fec))
                        {
                            dirs.push_back(e.path());
                        }
                    }
                    std::ranges::sort(
                        dirs,
                        [](const fs::path& a, const fs::path& b)
                        { return a.native().size() > b.native().size(); });
                    for (const fs::path& dir : dirs)
                    {
                        std::error_code dec;
                        if (!fs::is_empty(dir, dec) || dec
                            || !detail::mtime_older_than_grace(dir, grace))
                        {
                            continue;
                        }
                        std::error_code rm;
                        fs::remove(dir, rm);
                    }
                }
            }
        }

    } // namespace detail
} // namespace cg::clang
