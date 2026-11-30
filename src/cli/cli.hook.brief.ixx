/**
 * @module cg.cli.hook.brief
 *
 * @brief 钩子家族的查询意图简报与生成物根：搜索前钩子用的简报结构、
 *        生成物目录的收集与判定。
 */
export module cg.cli.hook.brief;

import std;
import cg.util;
import cg.db.schema;
import cg.cli.layout;
import cg.cli.hook.text;

export namespace cg::cli
{
    namespace detail
    {
        namespace fs = std::filesystem;
        namespace json = cg::util::json;

        /** @brief 同名集合里一个符号的轻量行（一条 SQL 拿齐渲染与排序要的域）。
         */
        struct PreToolUseBrief
        {
            cg::db::SymId      id = 0;
            cg::db::SymbolKind kind = cg::db::SymbolKind::Record;
            std::string        unique_key;
            std::string        name;
            std::string        file; // 库内规范化路径
            int                line = 0;
        };

        /**
         * @brief unique_key（kind|parent|name|path|phash[|const]）的父链段。
         */
        [[nodiscard]]
        auto key_parent_chain(std::string_view unique_key) -> std::string_view
        {
            const std::size_t first = unique_key.find('|');
            if (first == std::string_view::npos)
            {
                return {};
            }
            const std::size_t second = unique_key.find('|', first + 1);
            return unique_key.substr(first + 1, second - first - 1);
        }

        /** @brief 限定名 = 父链 + "::" + 名（与索引侧 unique_key 的拼法一致）。
         */
        [[nodiscard]]
        auto qualified_of(const PreToolUseBrief& brief) -> std::string
        {
            const std::string_view parent = key_parent_chain(brief.unique_key);
            return parent.empty() ? brief.name
                                  : std::format("{}::{}", parent, brief.name);
        }

        /**
         * @brief 生成物路径判定的名字兜底（同名排序里"手写在前"的口径
         *        之一）。
         *
         * @internal 实验库的 in_handwritten 是 core/、include/core/
         * 前缀白名单；通用化后取其补集近似：build/ 与 _deps/
         * 之下的文件视为生成物/三方。主判定 is_generated 优先用编译数据
         * 库 directory 推导的根集合；本兜底在推导不可用时独立生效，
         * 推导守卫也以它豁免已知三方目录（见 collect_generated_roots）。
         */
        [[nodiscard]]
        auto is_generated_path(std::string_view normalized_path) -> bool
        {
            const std::string p = cg::util::to_forward_slashes(normalized_path);
            return p.starts_with("build/") || p.starts_with("_deps/")
                   || p.contains("/build/") || p.contains("/_deps/");
        }

        /** @brief 生成物根集合：编译数据库 directory 推导出的构建目录
         *         前缀（路径比较键形态、以 '/' 收尾）。
         *
         * @internal keys 为空表示推导不可用（无索引档案、档案未记录
         * 编译数据库、文件缺失或畸形），消费方回退名字兜底——钩子语境
         * 里一切失败都静默退到既有行为。
         */
        struct GeneratedRoots
        {
            std::vector<std::string> keys;
        };

        /** @brief 从 JSON 对象视图取字符串字段的值（缺失/非字符串为空）。 */
        [[nodiscard]]
        auto string_field(const json::ValueView& entry, std::string_view key)
            -> std::optional<std::string>
        {
            if (const auto v = entry.get(key); v.has_value() && v->is_string())
            {
                if (const auto s = v->as_string(); s.has_value())
                {
                    return std::string{*s};
                }
            }
            return std::nullopt;
        }

        /**
         * @brief 从配置目录的索引档案读编译数据库，收集其条目
         *        "directory" 字段并筛出可当生成物根的子集。
         *
         * @internal 档案记录的路径是索引这份库时实际生效的语料，与库内
         * 文件严格配套，比现场重扫目录更真实。守卫：某 directory 之下
         * 存在主源文件（条目 "file"，按其 directory 解析为绝对路径）且
         * 该文件不被名字兜底命中时，说明该 directory 是源码目录而非
         * 纯构建目录（MSBuild 适配器记 cl 的工作目录、源码树内构建
         * 均属此类），否决之；build/_deps 之下的三方源码被兜底豁免，
         * 不会连坐否决 ninja 场景的构建根。畸形条目（缺 directory 或
         * file）只放弃自身参与。任何异常静默返回空。
         */
        [[nodiscard]]
        auto collect_generated_roots(const std::string& config_dir)
            -> GeneratedRoots
        {
            const auto profile = layout::load_profile(config_dir);
            if (!profile.has_value() || profile->compile_commands.empty())
            {
                return {};
            }
            // 档案记录的路径可能保持索引时的相对拼写：按产出文件夹
            // （配置目录的父目录）解析一次；解析结果不存在时保留原样，
            // 交由进程工作目录兜底——都读不到即回退。
            std::string cdb_file = profile->compile_commands;
            const bool  cdb_absolute =
                cdb_file.size() >= 2
                && ((std::isalpha(static_cast<unsigned char>(cdb_file.front()))
                     && cdb_file[1] == ':')
                    || cdb_file.front() == '/' || cdb_file.front() == '\\');
            if (!cdb_absolute)
            {
                const std::string by_root = cg::util::norm_path(
                    (fs::path{config_dir}.parent_path() / fs::path{cdb_file})
                        .lexically_normal()
                        .generic_string());
                std::error_code ec;
                if (fs::is_regular_file(fs::path{by_root}, ec))
                {
                    cdb_file = std::move(by_root);
                }
            }
            const auto text = cg::util::read_text_file(cdb_file);
            if (!text.has_value())
            {
                return {};
            }
            try
            {
                const json::Document  doc = json::Document::parse(*text);
                const json::ValueView arr = doc.root();
                if (!arr.is_array())
                {
                    return {};
                }
                const fs::path cdb_dir = fs::path{cdb_file}.parent_path();
                std::vector<std::string> dir_keys;  // 候选（可能被否决）
                std::vector<std::string> file_keys; // 守卫材料（比较键形态）
                for (std::size_t i = 0; i < arr.size(); ++i)
                {
                    const auto entry_view = arr.at(i);
                    if (!entry_view || !entry_view->is_object())
                    {
                        continue;
                    }
                    const json::ValueView            entry = *entry_view;
                    const std::optional<std::string> dir =
                        string_field(entry, "directory");
                    if (!dir.has_value() || dir->empty())
                    {
                        continue;
                    }
                    // 相对 directory 按数据库文件所在目录解析；绝对
                    // 拼接时右侧整体替换，两种形态一次到位。拼接只用
                    // 原始串，规范化输出绝不再喂给文件系统拼接。
                    const fs::path dir_abs =
                        (cdb_dir / fs::path{*dir}).lexically_normal();
                    std::string dir_key = path_compare_key(
                        cg::util::norm_path(dir_abs.generic_string()));
                    while (!dir_key.empty() && dir_key.back() == '/')
                    {
                        dir_key.pop_back();
                    }
                    if (dir_key.empty())
                    {
                        continue;
                    }
                    dir_key += '/';
                    if (std::ranges::find(dir_keys, dir_key) == dir_keys.end())
                    {
                        dir_keys.push_back(dir_key);
                    }
                    const std::optional<std::string> file =
                        string_field(entry, "file");
                    if (!file.has_value() || file->empty())
                    {
                        continue;
                    }
                    file_keys.push_back(path_compare_key(
                        cg::util::norm_path((dir_abs / fs::path{*file})
                                                .lexically_normal()
                                                .generic_string())));
                }
                GeneratedRoots out;
                for (const std::string& dir_key : dir_keys)
                {
                    const bool vetoed = std::ranges::any_of(
                        file_keys,
                        [&dir_key](const std::string& file_key)
                        {
                            return file_key.starts_with(dir_key)
                                   && !is_generated_path(file_key);
                        });
                    if (!vetoed)
                    {
                        out.keys.push_back(dir_key);
                    }
                }
                return out;
            }
            catch (const std::exception&)
            {
                return {};
            }
        }

        /**
         * @brief 生成物判定主口径：名字兜底命中，或路径落进任一推导根
         *        前缀。
         *
         * @param normalized_path 库内规范化路径。
         * @param roots           collect_generated_roots 的推导结果（可空，
         *                        空时等价于名字兜底）。
         */
        [[nodiscard]]
        auto is_generated(
            std::string_view      normalized_path,
            const GeneratedRoots& roots) -> bool
        {
            if (is_generated_path(normalized_path))
            {
                return true;
            }
            if (roots.keys.empty())
            {
                return false;
            }
            const std::string key = path_compare_key(normalized_path);
            for (const std::string& dir_key : roots.keys)
            {
                if (key.starts_with(dir_key))
                {
                    return true;
                }
            }
            return false;
        }
    } // namespace detail
} // namespace cg::cli
