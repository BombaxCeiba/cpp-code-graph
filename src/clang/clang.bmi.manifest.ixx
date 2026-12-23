/**
 * @module cg.clang.bmi.manifest
 *
 * @brief BMI 清单与产物校验：条目与清单的 JSON 读写、先前清单的合并、
 * 源文件状态与内容哈希、pcm 头部与尺寸校验、捐赠复制、
 * 缓存失效与构建配置签名。
 */
export module cg.clang.bmi.manifest;

import std;
import cg.util;
import cg.clang.driver;
import cg.clang.loader;
import cg.clang.compile_db;
import cg.clang.bmi.model;

export namespace cg::clang
{

    namespace detail
    {

        [[nodiscard]]
        auto hash_text(std::string_view text) -> std::string
        {
            return cg::util::sha256_hex(std::as_bytes(std::span{text}));
        }

        /**
         * @brief pcm 的清单拼写：相对引擎目录的通用形式（重整布局下的
         * "`<config_key>`/`<module>`.pcm"）。
         */
        [[nodiscard]]
        auto pcm_rel(const std::string& engine_dir, const std::string& pcm)
            -> std::string
        {
            const std::filesystem::path rel =
                std::filesystem::path{pcm}.lexically_relative(
                    std::filesystem::path{engine_dir});
            return rel.generic_string();
        }

        /**
         * @brief 模块名的 pcm 文件名。
         *
         * @internal [A-Za-z0-9._-] 之外的字符变 '_'，且拼写被改动时追加短名
         * 哈希——"demo:core" 与字面的 "demo_core" 绝不相撞。
         */
        [[nodiscard]]
        auto sanitize_pcm_name(std::string_view name) -> std::string
        {
            std::string out;
            out.reserve(name.size());
            bool changed = false;
            for (const char c : name)
            {
                const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                                || (c >= '0' && c <= '9') || c == '.'
                                || c == '_' || c == '-';
                out += ok ? c : '_';
                changed = changed || !ok;
            }
            if (changed)
            {
                out += '-';
                out += hash_text(name).substr(0, 8);
            }
            return out;
        }

        [[nodiscard]]
        auto manifest_to_json(const BmiManifest& m) -> std::string
        {
            namespace json = cg::util::json;
            json::Object root;
            root.set("engine", m.engine);
            root.set("engine_key", m.engine_key);
            root.set("config_key", m.config_key);
            root.set("toolset", m.toolset_id);
            json::Array entries;
            for (const BmiEntry& e : m.entries)
            {
                json::Object o;
                o.set("name", e.name);
                o.set("source", e.source);
                o.set("hash", e.hash);
                o.set("mtime", e.mtime);
                o.set("size", e.size);
                o.set("command", e.command);
                json::Array reqs;
                for (const std::string& r : e.requires_names)
                {
                    reqs.add(r);
                }
                o.set("requires", std::move(reqs));
                o.set("pcm", e.pcm);
                o.set("pcm_size", e.pcm_size);
                o.set("std", e.std_module);
                o.set("config", e.config);
                entries.add(std::move(o));
            }
            root.set("entries", std::move(entries));
            return json::stringify(std::move(root));
        }

        /** @brief JSON 对象成员若为字符串则读出，否则空串。 */
        [[nodiscard]]
        inline auto json_string_of(
            const cg::util::json::ValueView& entry,
            std::string_view                 key) -> std::string
        {
            const auto v = entry.get(key);
            return v && v->is_string() ? std::string{*v->as_string()}
                                       : std::string{};
        }

        [[nodiscard]]
        auto manifest_from_json(const std::string& text)
            -> std::optional<BmiManifest>
        {
            namespace json = cg::util::json;
            BmiManifest out;
            try
            {
                const json::Document doc = json::Document::parse(text);
                const auto           root = doc.root();
                if (!root.is_object())
                {
                    return std::nullopt;
                }
                out.engine = json_string_of(root, "engine");
                out.engine_key = json_string_of(root, "engine_key");
                out.config_key = json_string_of(root, "config_key");
                out.toolset_id = json_string_of(root, "toolset");
                const auto entries = root.get("entries");
                if (!entries || !entries->is_array())
                {
                    return std::nullopt;
                }
                for (std::size_t i = 0; i < entries->size(); ++i)
                {
                    const auto e = entries->at(i);
                    if (!e || !e->is_object())
                    {
                        continue;
                    }
                    BmiEntry entry;
                    entry.name = json_string_of(*e, "name");
                    entry.source = json_string_of(*e, "source");
                    entry.hash = json_string_of(*e, "hash");
                    entry.command = json_string_of(*e, "command");
                    entry.pcm = json_string_of(*e, "pcm");
                    if (const auto v = e->get("mtime"); v && v->is_number())
                    {
                        entry.mtime = *v->as_int();
                    }
                    if (const auto v = e->get("size"); v && v->is_number())
                    {
                        entry.size = *v->as_int();
                    }
                    if (const auto v = e->get("pcm_size"); v && v->is_number())
                    {
                        entry.pcm_size = *v->as_int();
                    }
                    if (const auto v = e->get("std"); v && v->is_bool())
                    {
                        entry.std_module = *v->as_bool();
                    }
                    entry.config = json_string_of(*e, "config");
                    if (const auto reqs = e->get("requires");
                        reqs && reqs->is_array())
                    {
                        for (std::size_t j = 0; j < reqs->size(); ++j)
                        {
                            if (const auto rv = reqs->at(j);
                                rv && rv->is_string())
                            {
                                entry.requires_names.emplace_back(
                                    *rv->as_string());
                            }
                        }
                    }
                    if (!entry.name.empty() && !entry.pcm.empty())
                    {
                        out.entries.push_back(std::move(entry));
                    }
                }
            }
            catch (const std::exception&)
            {
                return std::nullopt;
            }
            return out;
        }

        /**
         * @brief 驱动器旁的 clang-scan-deps（与解析引擎同一安装），再 PATH。
         */
        [[nodiscard]]
        auto find_scan_deps(const std::string& driver) -> std::string
        {
            namespace fs = std::filesystem;
            constexpr auto tool = cg::util::platform::executable_name("clang-scan-deps");
            const auto* name = tool.data();
            std::error_code ec;
            namespace plat = cg::util::platform;
            const fs::path beside = tool_directory(driver) / name;
            if (fs::is_regular_file(beside, ec))
            {
                return engine::detail::normalized(beside);
            }
            if (const auto env = engine::path_environment("PATH"); !env.empty())
            {
                std::stringstream env_stream{env};
                std::string       entry;
                while (std::getline(env_stream, entry, engine::path_list_separator))
                {
                    if (entry.empty())
                    {
                        continue;
                    }
                    const fs::path candidate =
                        plat::fs_path_from_utf8(entry) / name;
                    if (fs::is_regular_file(candidate, ec))
                    {
                        return engine::detail::normalized(candidate);
                    }
                }
            }
            return {};
        }

        [[nodiscard]]
        auto stat_source(const std::string& path) -> BmiStat
        {
            const cg::util::platform::FileMeta meta{
                cg::util::platform::file_meta(std::filesystem::path{path})};
            if (!meta.ok)
            {
                return {};
            }
            return {
                .ok = true,
                .mtime = meta.mtime_ticks,
                .size = meta.size_bytes};
        }

        [[nodiscard]]
        auto hash_source(const std::string& path) -> std::string
        {
            try
            {
                return cg::util::sha256_file_hex(path);
            }
            catch (const std::exception&)
            {
                return {};
            }
        }

        [[nodiscard]]
        auto check_source(const std::string& path, const BmiEntry* prior)
            -> SourceCheck
        {
            SourceCheck out;
            out.stat = stat_source(path);
            if (!out.stat.ok)
            {
                return out;
            }
            const bool stat_hit =
                prior != nullptr && prior->mtime == out.stat.mtime
                && prior->size == out.stat.size && !prior->hash.empty();
            if (stat_hit)
            {
                out.hash = prior->hash;
                out.matches_prior = true;
                return out;
            }
            out.hash = hash_source(path);
            out.matches_prior = prior != nullptr && !out.hash.empty()
                                && prior->hash == out.hash;
            return out;
        }

        /** @brief 清单条目的身份键：模块名 + 规范生产命令摘要。 */
        [[nodiscard]]
        inline auto bmi_entry_key(
            std::string_view name,
            std::string_view command) -> std::string
        {
            return std::format("{}\n{}", name, command);
        }

        /**
         * @brief 把 disk 中 target 尚不知道的条目并入 target（并集，不覆盖）。
         *
         * @param target 并集的目标清单（只增不覆盖的一方）。
         * @param disk 盘上读回的清单（并集的另一方）。
         * @param skip_keys 显式丢弃的条目键（如本趟失效/清扫的条目），绝不
         *        因并发写者仍在盘上而复活。
         * @return 实际并入的条目数。
         *
         * @internal 无锁清单的“不丢其它配置条目”核心：写者在原子替换前
         * 重读盘上清单并做并集，2/3 并发写者不会互相抹掉对方的配置条目。
         */
        [[nodiscard]]
        inline auto merge_manifest_entries(
            BmiManifest&               target,
            const BmiManifest&         disk,
            const cg::util::StringSet& skip_keys = {}) -> std::size_t
        {
            cg::util::StringSet keys;
            keys.reserve(target.entries.size());
            for (const BmiEntry& e : target.entries)
            {
                keys.insert(bmi_entry_key(e.name, e.command));
            }
            std::size_t merged = 0;
            for (const BmiEntry& e : disk.entries)
            {
                const std::string key = bmi_entry_key(e.name, e.command);
                if (skip_keys.contains(key) || !keys.insert(key).second)
                {
                    continue;
                }
                target.entries.push_back(e);
                ++merged;
            }
            return merged;
        }

        /**
         * @brief pcm 头部可加载性校验：clang AST/PCM 魔数 "CPCH"。
         *
         * @internal 尺寸校验挡住 0 字节与半截产物，但挡不住“尺寸恰好相同、
         * 头部已被覆盖”的损坏（磁盘坏道、被外部工具改写）。这种 pcm 会被
         * 判定可复用并在下游以 bmi-config-mismatch 逐 TU 失败，而清单条目
         * 在批次结束前仍然合法——首轮必然降级。复用/捐赠判定加读 4 字节
         * 魔数，使损坏在解析前就等同缺失，自建在同一轮内重建，无需第二次
         * 运行才收敛。
         */
        [[nodiscard]]
        auto pcm_header_ok(const std::string& pcm) -> bool
        {
            std::ifstream in{std::filesystem::path{pcm}, std::ios::binary};
            if (!in)
            {
                return false;
            }
            char magic[4]{};
            in.read(magic, sizeof(magic));
            return in.gcount() == static_cast<std::streamsize>(sizeof(magic))
                   && std::string_view{magic, sizeof(magic)} == "CPCH";
        }

        /**
         * @brief 复用前的 pcm 盘上校验。
         *
         * @return 实际字节数（>0）当文件是常规文件、非空、头部魔数可加载、
         *         且与清单记录的 pcm_size 完全一致；否则 -1（不可复用/保守
         *         重建）。
         *
         * @internal 旧清单没有 pcm_size（0）时一律保守重建——不迁移、不猜
         * 尺寸。这是 0 字节/半截/头部损坏 pcm 不再被永久复用的关键门。
         */
        [[nodiscard]]
        auto cached_pcm_size(const std::string& pcm, std::int64_t recorded)
            -> std::int64_t
        {
            namespace fs = std::filesystem;
            if (recorded <= 0)
            {
                return -1;
            }
            const cg::util::platform::FileMeta meta{
                cg::util::platform::file_meta(fs::path{pcm})};
            if (!meta.ok || meta.size_bytes == 0)
            {
                return -1;
            }
            const auto value = meta.size_bytes;
            if (value != recorded || !pcm_header_ok(pcm))
            {
                return -1;
            }
            return value;
        }

        /** @brief 产物字节数；缺失/空/读不到均为 0（长路径感知）。 */
        [[nodiscard]]
        auto artifact_size(const std::string& path) -> std::int64_t
        {
            const cg::util::platform::FileMeta meta{
                cg::util::platform::file_meta(std::filesystem::path{path})};
            return meta.ok ? meta.size_bytes : 0;
        }

        /**
         * @brief donor 复制 + 目标尺寸复核。
         *
         * @internal donor 记录尺寸必须 >0（旧清单/空文件一律不捐）。复制后
         * stat 目标并与 donor 值比对，且头部魔数必须可加载；任一不符即删除
         * 目标并返回 false，调用方落回本地重建——绝不留下半截、错尺寸或
         * 头部损坏的缓存。
         */
        [[nodiscard]]
        auto copy_donor_verified(
            const std::string& donor,
            const std::string& target,
            std::int64_t       donor_size) -> bool
        {
            namespace fs = std::filesystem;
            if (donor_size <= 0)
            {
                return false;
            }
            std::error_code dir_ec;
            fs::create_directories(fs::path{target}.parent_path(), dir_ec);
            // 先复制到唯一 tmp，复核尺寸后才原子替换目标：并发读者绝不
            // 看到半截 donor 副本；不符时删 tmp，旧目标原样保留。
            const fs::path tmp =
                cg::util::platform::unique_temp_path(fs::path{target});
            std::error_code copy_ec;
            fs::copy_file(
                fs::path{donor},
                tmp,
                fs::copy_options::overwrite_existing,
                copy_ec);
            if (copy_ec)
            {
                cg::util::platform::remove_file(tmp);
                return false;
            }
            if (artifact_size(tmp.generic_string()) != donor_size
                || !pcm_header_ok(tmp.generic_string()))
            {
                cg::util::platform::remove_file(tmp);
                return false;
            }
            if (!cg::util::platform::atomic_replace(tmp, fs::path{target}))
            {
                cg::util::platform::remove_file(tmp);
                return false;
            }
            return true;
        }

        /** @brief CMake 布局 ".dir/" 后的首个路径段（配置名）；无此段时无值。
         */
        [[nodiscard]]
        inline auto segment_after_dir_marker(std::string_view path)
            -> std::optional<std::string>
        {
            const std::size_t at = path.find(".dir/");
            if (at == std::string_view::npos)
            {
                return std::nullopt;
            }
            const std::size_t begin = at + 5;
            const std::size_t slash = path.find('/', begin);
            if (slash == std::string_view::npos || slash == begin)
            {
                return std::nullopt;
            }
            return std::string{path.substr(begin, slash - begin)};
        }

    } // namespace detail

    /**
     * @brief 一条记录条目的构建配置签名：其记录 .modmap 响应文件路径中
     * ".dir/" 后的路径段。
     *
     * （CMake 的逐目标逐配置布局，如 "…/<target>.dir/Release/util/
     * util.ixx.obj.modmap" -> "Release"；无此段的布局为 ""。）
     *
     * @internal 编译数据库路线按此签名给无投喂条目分组，使每个配置的
     * BMI 变体各居其所（每配置一趟自建；变体的权威——记录 argv——各不
     * 相同）。任何稳定的逐配置判别式都行；一个配置就是 CMake 布局中的
     * 一个目录名。
     */
    [[nodiscard]]
    auto db_config_signature(const CompileCommand& cc) -> std::string
    {
        if (!cc.module_map.empty())
        {
            return detail::segment_after_dir_marker(cc.module_map)
                .value_or(std::string{});
        }
        // 经典条目（无 modmap）：同一 ".dir/`<段>`/" 判别式施于全部 argv 记号
        // （CMake 的 -o 目标路径同按 .dir/`<配置>`/ 布局）。单配置生成器
        // ".dir/" 后是源子路径的噪声，由调用方（拆分判定）以"同文件跨签名
        // 重复出现"的判别式滤除。
        for (const std::string& token : cc.argv)
        {
            if (const auto seg = detail::segment_after_dir_marker(token))
            {
                return *seg;
            }
        }
        return {};
    }

    /**
     * @brief 让指定的缓存 pcm 失效：原子重写清单并删除产物。
     *
     * @param pcm_paths 盘上 pcm 的绝对路径（调用方从失败的 feed 收集）。
     * @return 从清单中移除的条目数（产物删除是尽力而为）。
     *
     * @internal 打破“坏缓存永不收敛”：下游解析点名 bmi-config-mismatch /
     * module-bmi-missing 后，把对应条目从清单里原子移除并删掉 pcm，
     * 下一次自建/增量运行会把它当缺失重建。无锁：重读-修改-原子替换；
     * 并发写者最多丢一次重建，不会产生非法 JSON。引擎目录由路径推导
     * （`.../bmi-self-`<platform>`/`<engine_key>`/`<config_key>`/x.pcm`），
     * 找不到该布局的路径直接跳过（不是本缓存的产物）。
     */
    [[nodiscard]]
    auto invalidate_cached_bmi_artifacts(
        const std::vector<std::string>& pcm_paths) -> std::size_t
    {
        namespace fs = std::filesystem;
        // engine_dir -> 目标 pcm 的规范化绝对路径
        std::map<std::string, std::vector<std::string>> groups;
        for (const std::string& raw : pcm_paths)
        {
            const std::string path = cg::util::norm_path(
                fs::path{raw}.lexically_normal().generic_string());
            const fs::path p{path};
            const fs::path config_dir = p.parent_path();
            const fs::path engine_dir = config_dir.parent_path();
            if (engine_dir.empty() || config_dir.parent_path() == config_dir)
            {
                continue;
            }
            // 布局：.../bmi-self-`<platform>`/`<engine_key>`/
            // `<config_key>`/x.pcm
            const std::string cache_family =
                engine_dir.parent_path().filename().generic_string();
            if (cache_family.empty()
                || cache_family.find("bmi-self-") == std::string::npos)
            {
                continue; // 不是 BMI 自建缓存的产物
            }
            groups[cg::util::norm_path(
                       engine_dir.lexically_normal().generic_string())]
                .push_back(path);
        }
        std::size_t removed_entries = 0;
        for (const auto& [engine_dir, targets] : groups)
        {
            const fs::path manifest_path{
                fs::path{engine_dir} / "manifest.json"};
            cg::util::StringSet target_set(targets.begin(), targets.end());
            std::error_code     read_ec;
            BmiManifest         manifest;
            bool                have_manifest = false;
            if (fs::is_regular_file(manifest_path, read_ec))
            {
                if (const auto manifest_text =
                        cg::util::read_text_file(manifest_path.string()))
                {
                    if (auto parsed =
                            detail::manifest_from_json(*manifest_text);
                        parsed.has_value())
                    {
                        manifest = std::move(*parsed);
                        have_manifest = true;
                    }
                }
            }
            if (have_manifest)
            {
                const std::size_t before = manifest.entries.size();
                std::erase_if(
                    manifest.entries,
                    [&](const BmiEntry& e)
                    {
                        const std::string abs = cg::util::norm_path(
                            (fs::path{engine_dir} / fs::path{e.pcm})
                                .lexically_normal()
                                .generic_string());
                        return target_set.contains(abs);
                    });
                removed_entries += before - manifest.entries.size();
                if (manifest.entries.size() != before)
                {
                    // 乐观合并：重读盘上清单并入并发写者的新增条目
                    // （被失效的键绝不复活）。读文本的 helper 返回即销毁
                    // 句柄——Windows 上未以 FILE_SHARE_DELETE 打开的句柄会
                    // 挡住随后的 atomic_replace，写前不留句柄。
                    cg::util::StringSet keys;
                    for (const BmiEntry& e : manifest.entries)
                    {
                        keys.insert(std::format("{}\n{}", e.name, e.command));
                    }
                    if (const auto disk_text =
                            cg::util::read_text_file(manifest_path.string());
                        disk_text.has_value())
                    {
                        if (const auto disk =
                                detail::manifest_from_json(*disk_text);
                            disk.has_value())
                        {
                            for (const BmiEntry& e : disk->entries)
                            {
                                const std::string abs = cg::util::norm_path(
                                    (fs::path{engine_dir} / fs::path{e.pcm})
                                        .lexically_normal()
                                        .generic_string());
                                if (target_set.contains(abs))
                                {
                                    continue;
                                }
                                const std::string key =
                                    std::format("{}\n{}", e.name, e.command);
                                if (keys.insert(key).second)
                                {
                                    manifest.entries.push_back(e);
                                }
                            }
                        }
                    }
                    (void)cg::util::platform::atomic_write_file(
                        manifest_path,
                        detail::manifest_to_json(manifest));
                }
            }
            // 先重写清单再删产物：即使重写失败，缺失的 pcm 也会让下一次
            // 运行的尺寸校验判为不可复用而重建。
            for (const std::string& target : targets)
            {
                std::error_code rm;
                fs::remove(fs::path{target}, rm);
            }
        }
        return removed_entries;
    }

} // namespace cg::clang
