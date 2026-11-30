/**
 * @module cg.clang.pch.plan.shadows
 *
 * @brief 影子规划的影子段：逐个被引用的生产者判定复用、跨配置复制或本地
 * 构建，得出影子使用结论（PchShadowPlan、PchShadows）。
 */
export module cg.clang.pch.plan.shadows;

import std;
import cg.util;
import cg.util.cstd;
import cg.clang.driver;
import cg.clang.bmi;
import cg.clang.pch.model;
import cg.clang.pch.paths;
import cg.clang.pch.sidecar;
import cg.clang.pch.incdirs;
import cg.clang.pch.depfile;
import cg.clang.pch.manifest;
import cg.clang.pch.plan.discovery;
import cg.clang.pch.plan.ledger;

export namespace cg::clang
{

    namespace detail
    {

        /**
         * @brief 一个生产者的影子使用结论。
         */
        struct ShadowUse
        {
            std::string path;
            std::string identity;
            std::string note;
            bool        ok = false;
        };

        /**
         * @brief 一个生产者的影子规划：输入收集、身份键、复用判定、跨配置
         * 复制、本地构建，得出这个生产者的影子使用结论。
         *
         * @internal 一个对象只规划一个生产者（影子规划段在循环体内新建），
         * 构造即跑完全部判定。各阶段之间的中间量（包含目录、闭包种子、
         * 生产者摘要、槽位键、闭包、影子路径）是本类的值成员；台账按引用
         * 收：复用判定要读先前条目，新建与受赠要登记新条目和存活槽位。
         */
        class PchShadowPlan
        {
        public:
            PchShadowPlan(
                const PchOptions&          opt,
                PchLedger&                 ledger,
                const detail::ProducerRec& rec);

            /// 收集包含目录与闭包种子（强制包含、生产者输入、伞头）。
            void collect_inputs(const detail::ProducerRec& rec);

            /// 定下生产者摘要、槽位键、闭包与影子路径。
            void derive_identity(
                const detail::ProducerRec& rec,
                const PchLedger&           ledger);

            /// 本地台账命中且影子字节未变即复用；复用时返回 true。
            [[nodiscard]]
            auto try_reuse(const PchOptions& opt, PchLedger& ledger) -> bool;

            /// 从兄弟配置复制同一生产者的影子，逐文件复核闭包与字节；复制
            /// 成功时返回 true，失败则落回本地构建。
            [[nodiscard]]
            auto try_donor(
                const PchOptions&          opt,
                PchLedger&                 ledger,
                const detail::ProducerRec& rec) -> bool;

            /// 本地构建影子（干跑时只记账），据构建期发射的依赖定下身份键。
            void build(
                const PchOptions&          opt,
                PchLedger&                 ledger,
                const detail::ProducerRec& rec);

            /// 本生产者的影子使用结论。
            ShadowUse use;
            /// 重放预处理的包含搜索目录（按方言的真实顺序）。
            std::vector<std::string> inc_dirs;
            /// 闭包种子：强制包含、生产者输入与解析到的伞头。
            std::vector<std::string> seeds;
            /// 生产者摘要。
            std::string pd;
            /// 槽位键：槽位目录名。
            std::string slot_key;
            /// 本趟采用的依赖集（文件与字节哈希）。
            std::vector<std::pair<std::string, std::string>> closure_files;
            /// 依赖集是否取自台账（先前条目或 donor 记录）。
            bool closure_from_ledger = false;
            /// 依赖集哈希。
            std::string closure_hash;
            /// 身份键：槽位键与依赖集哈希的派生。
            std::string pch_key;
            /// 槽位缓存目录。
            std::string slot_dir;
            /// 正式影子路径。
            std::string shadow;
            /// 本生产者计入的本地构建数（0 或 1，含干跑）。
            std::size_t built_count = 0;
            /// 本生产者计入的复用数（0 或 1，含受赠）。
            std::size_t reused_count = 0;
            /// 本生产者计入的受赠数（0 或 1）。
            std::size_t donated_count = 0;
            /// 本生产者产生的逐 TU 备注。
            std::vector<std::string> tu_notes;
        };

        /**
         * @brief 影子规划段：对每个被引用的生产者跑一遍影子规划，汇总影子
         * 使用结论、计数与逐 TU 备注。
         */
        class PchShadows
        {
        public:
            /// 逐个被引用的生产者跑影子规划（查台账、登记台账）。
            void plan_all(
                const PchDiscovery& discovery,
                PchLedger&          ledger,
                const PchOptions&   opt);

            /// 生产者键 → 影子使用结论。
            cg::util::StringMap<ShadowUse> shadows;
            /// 本地构建出的影子数（含干跑）。
            std::size_t built = 0;
            /// 复用的影子数（本地台账命中与跨配置受赠）。
            std::size_t reused = 0;
            /// 其中从兄弟配置复制来的影子数。
            std::size_t donated = 0;
            /// 影子规划段产生的逐 TU 备注。
            std::vector<std::string> tu_notes;
        };

        PchShadowPlan::PchShadowPlan(
            const PchOptions&          opt,
            PchLedger&                 ledger,
            const detail::ProducerRec& rec)
        {
            if (driver_info().driver.empty() || ledger.engine_dir.empty())
            {
                use.note = "pch-producer-missing: no engine driver/cache dir";
                return;
            }
            collect_inputs(rec);
            derive_identity(rec, ledger);
            if (try_reuse(opt, ledger))
            {
                return;
            }
            if (try_donor(opt, ledger, rec))
            {
                return;
            }
            build(opt, ledger, rec);
        }

        void PchShadowPlan::collect_inputs(const detail::ProducerRec& rec)
        {
            if (rec.cl_mode)
            {
                // cl 方言真实顺序（实测）：
                //   /I → CPATH → resource dir → -imsvc → INCLUDE
                // 自包含 argv（`/X` + 全量 -imsvc）下资源目录之外的一切
                // 环境/自动探测都必须关掉：闭包只用 argv 目录 + resource。
                const detail::IncludeDirsByKind kinds =
                    detail::include_dirs_by_kind(rec.argv, rec.directory);
                detail::append_include_dirs(inc_dirs, kinds.normal);
                const bool self_contained =
                    detail::is_self_contained_cl(rec.argv);
                if (!self_contained)
                {
                    detail::append_include_dirs(
                        inc_dirs,
                        detail::cpath_include_dirs(rec.cxx, rec.directory));
                }
                const std::string resource = detail::resource_include_dir();
                if (!resource.empty())
                {
                    inc_dirs.push_back(resource);
                }
                detail::append_include_dirs(inc_dirs, kinds.imsvc);
                if (!self_contained)
                {
                    detail::append_include_dirs(
                        inc_dirs,
                        detail::include_env_dirs(rec.directory));
                    // 自动探测链是回放的最后一层兜底；resource 已在前面，
                    // 去重使其不会重复。
                    detail::append_include_dirs(
                        inc_dirs,
                        cg::clang::driver_include_dirs(rec.cxx, true));
                }
            }
            else
            {
                inc_dirs = detail::include_dirs_of(rec.argv, rec.directory);
                // GNU 链：命令行 → CPATH/语言变量 → 驱动器默认（libc++）。
                detail::append_include_dirs(
                    inc_dirs,
                    detail::cpath_include_dirs(rec.cxx, rec.directory));
                detail::append_include_dirs(
                    inc_dirs,
                    cg::clang::driver_include_dirs(rec.cxx, false));
            }
            seeds = rec.forced;
            if (!rec.input.empty())
            {
                seeds.push_back(rec.input);
            }
            if (!rec.umbrella.empty())
            {
                // 伞头先按记录目录解析；MSBuild 记录的伞头常是裸名，回退到
                // 记录的 include 搜索目录。
                std::string umbrella_path =
                    detail::resolve_from(rec.umbrella, rec.directory);
                if (!detail::is_file(umbrella_path))
                {
                    for (const std::string& dir : inc_dirs)
                    {
                        const std::string candidate =
                            detail::resolve_from(rec.umbrella, dir);
                        if (detail::is_file(candidate))
                        {
                            umbrella_path = candidate;
                            break;
                        }
                    }
                }
                if (detail::is_file(umbrella_path))
                {
                    seeds.push_back(std::move(umbrella_path));
                }
            }
        }

        void PchShadowPlan::derive_identity(
            const detail::ProducerRec& rec,
            const PchLedger&           ledger)
        {
            namespace fs = std::filesystem;
            pd = detail::producer_digest(rec);
            slot_key = detail::hash_text(
                           std::format(
                               "pch-v3\n{}\n{}\n{}",
                               ledger.engine_key,
                               rec.cl_mode ? "cl" : "gnu",
                               pd))
                           .substr(0, 16);
            // 依赖集（缓存闭包）来自上一轮影子构建的 clang 真实解析：台账
            // 闭包逐文件字节重哈希（读不到即失配），全部一致 pch_key 才可
            // 能匹配。首跑/台账缺失走构建路径——构建运行附带依赖发射（同一
            // 遍预处理：宏 #include、搜索路径与大小写由真编译器按构建语义
            // 消解）。
            if (const auto pit = ledger.prior.find(slot_key);
                pit != ledger.prior.end() && !pit->second.closure.empty())
            {
                closure_from_ledger = true;
                closure_files.reserve(pit->second.closure.size());
                for (const auto& dep : pit->second.closure)
                {
                    closure_files.emplace_back(
                        dep.first,
                        cg::clang::detail::hash_source(dep.first));
                }
            }
            closure_hash = detail::sha_of_list(closure_files);
            pch_key = detail::hash_text(
                          std::format(
                              "pch-id-v3\n{}\n{}\ndpr=1",
                              slot_key,
                              closure_hash))
                          .substr(0, 32);
            slot_dir =
                cg::util::norm_path((fs::path{ledger.engine_dir} / slot_key)
                                        .lexically_normal()
                                        .generic_string());
            shadow = cg::util::norm_path((fs::path{slot_dir} / "shadow.pch")
                                             .lexically_normal()
                                             .generic_string());
        }

        auto PchShadowPlan::try_reuse(const PchOptions& opt, PchLedger& ledger)
            -> bool
        {
            namespace fs = std::filesystem;
            std::error_code fsec;
            const auto      fsize = fs::file_size(fs::path{shadow}, fsec);
            bool            reuse = false;
            std::string     current_hash;
            if (!opt.force && closure_from_ledger && !fsec && fsize > 0)
            {
                if (const auto it = ledger.prior.find(slot_key);
                    it != ledger.prior.end() && it->second.pch_key == pch_key
                    && it->second.closure_hash == closure_hash
                    && it->second.pch_size == static_cast<std::int64_t>(fsize)
                    && !it->second.pch_hash.empty())
                {
                    // 同路径内容替换（构建系统的 PCH 被外部改写）必须失配：
                    // 字节哈希是身份，mtime 不是。
                    current_hash = cg::clang::detail::hash_source(shadow);
                    if (!current_hash.empty()
                        && current_hash == it->second.pch_hash)
                    {
                        reuse = true;
                    }
                }
            }
            if (reuse)
            {
                use.ok = true;
                use.path = shadow;
                // 身份只认字节哈希：内容相同的重建（mtime 变化）不得让
                // 全部消费者 TU 变 stale。
                use.identity = detail::hash_text(
                                   std::format(
                                       "{}|{}|{}",
                                       ledger.engine_key,
                                       pch_key,
                                       current_hash))
                                   .substr(0, 32);
                ++reused_count;
                ledger.live_slots.insert(slot_key);
                return true;
            }
            return false;
        }

        auto PchShadowPlan::try_donor(
            const PchOptions&          opt,
            PchLedger&                 ledger,
            const detail::ProducerRec& rec) -> bool
        {
            namespace fs = std::filesystem;
            // 跨配置 donor：本配置台账 miss（首跑）时从兄弟配置复制同一
            // 生产者产出，避免重复构建。donor 记录自带闭包——逐文件在本盘
            // 重哈希全部通过才采用（依赖集漂移即弃用，落回本地构建）。
            std::optional<detail::DonorHit> donor;
            bool                            donor_adopted = false;
            if (!opt.force && !opt.dry_run)
            {
                donor = detail::find_cross_config_donor(
                    opt,
                    ledger.engine_key,
                    ledger.engine_version,
                    slot_key);
            }
            if (donor.has_value())
            {
                std::vector<std::pair<std::string, std::string>> adopted;
                adopted.reserve(donor->entry.closure.size());
                bool deps_ok = true;
                for (const auto& dep : donor->entry.closure)
                {
                    const std::string h =
                        cg::clang::detail::hash_source(dep.first);
                    if (h.empty() || h != dep.second)
                    {
                        deps_ok = false;
                        break;
                    }
                    adopted.emplace_back(dep.first, h);
                }
                if (deps_ok)
                {
                    closure_files = std::move(adopted);
                    closure_from_ledger = true;
                    closure_hash = detail::sha_of_list(closure_files);
                    pch_key = detail::hash_text(
                                  std::format(
                                      "pch-id-v3\n{}\n{}\ndpr=1",
                                      slot_key,
                                      closure_hash))
                                  .substr(0, 32);
                    donor_adopted = true;
                }
            }
            if (donor_adopted)
            {
                if (!detail::create_dir(slot_dir))
                {
                    use.note =
                        "pch-build-failed: cannot create cache directory";
                    return true;
                }
                // 复制到唯一 tmp，校验尺寸/哈希后才原子替换正式影子：
                // 半截 donor 副本绝不落到正式名上。
                const fs::path donor_tmp =
                    cg::util::platform::unique_temp_path(fs::path{shadow});
                std::error_code cec;
                fs::copy_file(
                    fs::path{donor->path},
                    donor_tmp,
                    fs::copy_options::overwrite_existing,
                    cec);
                if (!cec)
                {
                    const auto stat = cg::clang::detail::stat_source(
                        donor_tmp.generic_string());
                    const std::string copied_hash =
                        cg::clang::detail::hash_source(
                            donor_tmp.generic_string());
                    // 复制后尺寸必须与 donor 台账一致；有哈希则复核。
                    const bool size_ok = stat.ok && stat.size > 0
                                         && stat.size == donor->entry.pch_size;
                    const bool hash_ok =
                        !copied_hash.empty()
                        && copied_hash == donor->entry.pch_hash;
                    if (size_ok && hash_ok
                        && cg::util::platform::atomic_replace(
                            donor_tmp,
                            fs::path{shadow}))
                    {
                        detail::PchEntry entry = donor->entry;
                        entry.producer_file = rec.display_key;
                        entry.producer_input = rec.input;
                        entry.producer_cwd = rec.directory;
                        entry.producer_digest = pd;
                        entry.dialect = rec.cl_mode ? "cl" : "gnu";
                        // 记录 donor 来源，台账可审计跨配置复制。
                        entry.donor = donor->path;
                        entry.pch_size = stat.size;
                        // 复制后按本地字节重算，台账永远描述本配置盘上的影子。
                        entry.pch_hash = copied_hash;
                        entry.pch_key = pch_key;
                        ledger.prior.insert_or_assign(slot_key, entry);
                        ledger.live_slots.insert(slot_key);
                        use.ok = true;
                        use.path = shadow;
                        use.identity = detail::hash_text(
                                           std::format(
                                               "{}|{}|{}",
                                               ledger.engine_key,
                                               pch_key,
                                               entry.pch_hash))
                                           .substr(0, 32);
                        ++reused_count;
                        ++donated_count;
                        tu_notes.push_back(
                            std::format(
                                "{}: pch-donor: shadow copied from {}",
                                rec.input,
                                donor->path));
                        return true;
                    }
                    // donor 字节不符/替换失败：删 tmp，落回本地重建
                    // （正式影子从未被触碰）。
                    cg::util::platform::remove_file(donor_tmp);
                }
                // 复制失败：落回本地构建，不把失败写进台账。
            }
            return false;
        }

        void PchShadowPlan::build(
            const PchOptions&          opt,
            PchLedger&                 ledger,
            const detail::ProducerRec& rec)
        {
            namespace fs = std::filesystem;
            if (opt.dry_run)
            {
                use.ok = true;
                use.path = shadow;
                use.identity = "dry:" + pch_key;
                ++built_count;
                ledger.live_slots.insert(slot_key);
                return;
            }
            if (!detail::create_dir(slot_dir))
            {
                use.note = "pch-build-failed: cannot create cache directory";
                return;
            }
            // 影子也先写唯一 tmp，exit 0 且尺寸 >0 才原子替换正式名：
            // 失败时旧影子原样保留，绝不出现半截缓存。
            const fs::path shadow_tmp_path =
                cg::util::platform::unique_temp_path(fs::path{shadow});
            const std::string shadow_tmp = shadow_tmp_path.generic_string();
            std::vector<std::string> replay =
                detail::replay_argv(rec, shadow_tmp, slot_dir);
            // 依赖发射：与影子构建同一遍预处理（宏 #include、搜索路径、
            // 大小写由真编译器消解）。cl 方言走 /showIncludes 的 stdout；
            // gnu 方言走 -MD -MF，依赖文件落在 slot 缓存目录（过渡产物）。
            std::string dep_make;
            if (rec.cl_mode)
            {
                replay.emplace_back("/showIncludes");
            }
            else
            {
                dep_make = (fs::path{slot_dir} / "deps.d").generic_string();
                replay.emplace_back("-MD");
                replay.emplace_back("-MF");
                replay.emplace_back(dep_make);
            }
            if (cg::util::cstd::get_env("CCG_PCH_DEBUG").has_value())
            {
                std::print(std::cerr, "PCH-REPLAY {}:", rec.input);
                for (const std::string& a : replay)
                {
                    std::print(std::cerr, " [{}]", a);
                }
                std::println(std::cerr);
            }
            const std::vector<std::string> replay_args{
                replay.begin() + 1,
                replay.end()};
            const cg::clang::detail::ProcResult proc =
                cg::clang::detail::run_tool(
                    replay.front(),
                    replay_args,
                    rec.directory);
            std::error_code sec;
            std::int64_t    produced_size = 0;
            if (proc.started && proc.exit_code == 0
                && fs::is_regular_file(shadow_tmp_path, sec))
            {
                const auto size = fs::file_size(shadow_tmp_path, sec);
                if (!sec)
                {
                    produced_size = static_cast<std::int64_t>(size);
                }
            }
            const bool built = produced_size > 0
                               && cg::util::platform::atomic_replace(
                                   shadow_tmp_path,
                                   fs::path{shadow});
            if (!built)
            {
                cg::util::platform::remove_file(shadow_tmp_path);
                use.note = std::format(
                    "pch-build-failed: {}",
                    proc.started ? detail::first_line_of(
                                       proc.err.empty() ? proc.out : proc.err)
                                 : std::string{"driver did not start"});
                if (use.note.ends_with(": "))
                {
                    use.note += "unknown error";
                }
                return;
            }
            const auto stat = cg::clang::detail::stat_source(shadow);
            // 构建期发射的依赖清单 → 真实闭包（种子 + 全部被包含文件，
            // 大小写折叠去重、逐文件字节哈希），并据此重定身份键。
            std::vector<std::string> emitted_deps;
            if (rec.cl_mode)
            {
                emitted_deps = detail::parse_show_includes(proc.out);
            }
            else if (!dep_make.empty())
            {
                if (const auto dep_text = detail::read_text(dep_make))
                {
                    emitted_deps = detail::parse_make_depfile(*dep_text);
                }
                cg::util::platform::remove_file(
                    fs::path{dep_make}); // 过渡产物，不留缓存目录
            }
            detail::PchEntry entry;
            entry.slot_key = slot_key;
            entry.producer_file = rec.display_key;
            entry.producer_input = rec.input;
            entry.producer_cwd = rec.directory;
            entry.producer_digest = pd;
            entry.dialect = rec.cl_mode ? "cl" : "gnu";
            entry.closure = detail::assemble_closure(seeds, emitted_deps);
            entry.closure_hash = detail::sha_of_list(entry.closure);
            pch_key = detail::hash_text(
                          std::format(
                              "pch-id-v3\n{}\n{}\ndpr=1",
                              slot_key,
                              entry.closure_hash))
                          .substr(0, 32);
            entry.pch_key = pch_key;
            entry.donor.clear();
            entry.pch_size = stat.ok ? stat.size : 0;
            entry.pch_hash = cg::clang::detail::hash_source(shadow);
            ledger.prior.insert_or_assign(slot_key, entry);
            ledger.live_slots.insert(slot_key);
            use.ok = true;
            use.path = shadow;
            use.identity = detail::hash_text(
                               std::format(
                                   "{}|{}|{}",
                                   ledger.engine_key,
                                   pch_key,
                                   entry.pch_hash))
                               .substr(0, 32);
            ++built_count;
        }

        void PchShadows::plan_all(
            const PchDiscovery& discovery,
            PchLedger&          ledger,
            const PchOptions&   opt)
        {
            for (const auto& [key, rec] : discovery.producers)
            {
                if (!discovery.referenced.contains(key))
                {
                    continue;
                }
                PchShadowPlan plan(opt, ledger, rec);
                shadows.emplace(key, std::move(plan.use));
                built += plan.built_count;
                reused += plan.reused_count;
                donated += plan.donated_count;
                tu_notes.insert(
                    tu_notes.end(),
                    std::make_move_iterator(plan.tu_notes.begin()),
                    std::make_move_iterator(plan.tu_notes.end()));
            }
        }

    } // namespace detail
} // namespace cg::clang
