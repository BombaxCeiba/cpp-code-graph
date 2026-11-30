/**
 * @module cg.clang.pch.plan.ledger
 *
 * @brief 影子规划的台账段（PchLedger）：缓存身份与目录、先前清单装载、
 * 清单写回与孤儿清扫。
 */
export module cg.clang.pch.plan.ledger;

import std;
import cg.util;
import cg.clang.driver;
import cg.clang.bmi;
import cg.clang.pch.model;
import cg.clang.pch.paths;
import cg.clang.pch.inject;
import cg.clang.pch.manifest;

export namespace cg::clang
{

    namespace detail
    {

        /**
         * @brief 影子规划的台账段：缓存身份、先前清单、存活槽位与清单写回。
         *
         * @internal 构造即定下缓存身份与目录（驱动器、引擎版本、影子缓存
         * 根），并装载盘上清单：引擎变化时整目录作废，其余条目按槽位键
         * 索引成先前条目。影子规划段逐个生产者查先前条目判定复用，并把
         * 新条目与存活槽位登记回本对象；全部规划结束后由调用方调用
         * sweep 写回清单并清扫孤儿。
         */
        class PchLedger
        {
        public:
            explicit PchLedger(const PchOptions& opt);

            /// 清单写回与孤儿清扫：结转、乐观合并、原子写、过期孤儿回收。
            void sweep(const PchOptions& opt);

            /// 本趟的规划级备注，按产生次序排列。
            std::vector<std::string> notes;
            /// 引擎身份键：影子缓存根的目录名。
            std::string engine_key;
            /// 引擎版本（版本、驱动器、状态三行）；与清单不符即整目录作废。
            std::string engine_version;
            /// 影子缓存根 `<config>`/pch/`<engine_key>`/；无配置目录时为空。
            std::string engine_dir;
            /// 盘上清单的路径；没有缓存根时为空。
            std::string manifest_path;
            /// 先前清单的条目（含本趟新登记的），按槽位键索引。
            cg::util::StringMap<detail::PchEntry> prior;
            /// 本趟被引用（复用、受赠或新建）的槽位键。
            cg::util::StringSet live_slots;
        };

        PchLedger::PchLedger(const PchOptions& opt)
        {
            namespace fs = std::filesystem;
            // 影子缓存根：`<config>`/pch/`<engine_key>`/
            const DriverInfo& dinfo = driver_info();
            if (dinfo.driver.empty())
            {
                notes.push_back(
                    "pch: no clang driver found - text fallback "
                    "(a shadow PCH must be built "
                    "with the engine's own driver)");
            }
            const detail::EngineIdentity ident = detail::engine_identity();
            engine_key = ident.key;
            engine_version =
                ident.version + "\n" + ident.driver + "\n" + ident.stat;
            if (!opt.ccg_config_dir.empty())
            {
                engine_dir = cg::util::norm_path(
                    (fs::path{opt.ccg_config_dir} / "pch" / engine_key)
                        .lexically_normal()
                        .generic_string());
            }
            detail::PchManifest manifest;
            manifest_path = engine_dir.empty()
                                ? std::string{}
                                : cg::util::norm_path(
                                      (fs::path{engine_dir} / "manifest.json")
                                          .lexically_normal()
                                          .generic_string());
            if (!manifest_path.empty())
            {
                if (const auto text = detail::read_text(manifest_path))
                {
                    if (auto parsed = detail::pch_manifest_from_json(*text);
                        parsed.has_value())
                    {
                        manifest = std::move(*parsed);
                        if (manifest.engine != engine_version)
                        {
                            // 引擎变化 = 世界观变化：整目录作废。
                            notes.push_back(
                                "pch: engine changed - shadow cache wiped");
                            if (!opt.dry_run)
                            {
                                std::error_code ec;
                                for (const fs::directory_entry& e :
                                     fs::directory_iterator(engine_dir, ec))
                                {
                                    fs::remove_all(e.path(), ec);
                                }
                            }
                            manifest = detail::PchManifest{};
                        }
                    }
                }
            }
            manifest.engine = engine_version;
            manifest.engine_key = engine_key;

            for (detail::PchEntry& e : manifest.entries)
            {
                prior.insert_or_assign(e.slot_key, e);
            }
        }

        void PchLedger::sweep(const PchOptions& opt)
        {
            namespace fs = std::filesystem;
            if (!manifest_path.empty() && !opt.dry_run)
            {
                // 宽限期：只有显式 --force/--full（opt.purge）且目标 mtime
                // 超过 1 小时才允许删除；增量/update 从不删缓存产物。
                constexpr std::chrono::hours grace{1};
                detail::PchManifest          next;
                next.engine = engine_version;
                next.engine_key = engine_key;
                cg::util::StringSet dropped;
                for (const auto& [slot, entry] : prior)
                {
                    if (live_slots.contains(slot))
                    {
                        next.entries.push_back(entry);
                        continue;
                    }
                    if (!opt.purge)
                    {
                        // 增量：结转所有旧条目，不删除任何目录。
                        next.entries.push_back(entry);
                        continue;
                    }
                    const fs::path slot_dir =
                        fs::path{engine_dir} / std::string{slot};
                    if (detail::mtime_older_than_grace(slot_dir, grace))
                    {
                        dropped.insert(slot);
                    }
                    else
                    {
                        next.entries.push_back(entry);
                    }
                }
                cg::util::StringSet present;
                for (const detail::PchEntry& e : next.entries)
                {
                    present.insert(e.slot_key);
                }
                // 乐观合并：并发规划器可能刚写入了它自己的 slot 条目；重读
                // 盘上清单并入未知条目，绝不复活本趟显式丢弃的 slot。
                if (const auto text = detail::read_text(manifest_path))
                {
                    if (const auto disk = detail::pch_manifest_from_json(*text);
                        disk.has_value() && disk->engine == engine_version)
                    {
                        for (detail::PchEntry e : disk->entries)
                        {
                            if (present.contains(e.slot_key)
                                || dropped.contains(e.slot_key))
                            {
                                continue;
                            }
                            present.insert(e.slot_key);
                            next.entries.push_back(std::move(e));
                        }
                    }
                }
                if (detail::create_dir(engine_dir))
                {
                    const std::string text = detail::pch_manifest_to_json(next);
                    if (!cg::util::platform::atomic_write_file(
                            fs::path{manifest_path},
                            text))
                    {
                        notes.push_back(
                            "pch: manifest write failed (the previous manifest "
                            "was kept)");
                    }
                }
                if (opt.purge)
                {
                    // 引用集来自重新读取的完整清单（写入后的盘上版本），
                    // 目标必须超过宽限期才删除。清单读不回时不做任何回收：
                    // 没有完整引用集就无法证明某个 slot 是孤儿。
                    cg::util::StringSet survivors;
                    bool                have_disk_manifest = false;
                    if (const auto text = detail::read_text(manifest_path))
                    {
                        if (const auto disk =
                                detail::pch_manifest_from_json(*text);
                            disk.has_value() && disk->engine == engine_version)
                        {
                            for (const detail::PchEntry& e : disk->entries)
                            {
                                survivors.insert(e.slot_key);
                            }
                            have_disk_manifest = true;
                        }
                    }
                    for (const detail::PchEntry& e : next.entries)
                    {
                        survivors.insert(e.slot_key);
                    }
                    if (have_disk_manifest)
                    {
                        std::error_code ec;
                        for (const fs::directory_entry& e :
                             fs::directory_iterator(engine_dir, ec))
                        {
                            std::error_code isec;
                            if (!e.is_directory(isec))
                            {
                                continue;
                            }
                            const std::string slot =
                                e.path().filename().generic_string();
                            if (survivors.contains(slot)
                                || !detail::mtime_older_than_grace(
                                    e.path(),
                                    grace))
                            {
                                continue;
                            }
                            fs::remove_all(e.path(), ec);
                        }
                    }
                }
            }
        }

    } // namespace detail
} // namespace cg::clang
