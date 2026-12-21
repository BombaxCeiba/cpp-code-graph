/**
 * @module cg.graph.build.digest
 *
 * @brief 指令摘要与依赖变更判定：编译命令摘要、标准版本、引擎记号、
 *        重试退避、根集与投喂摘要、依赖编码与变更、不可达文件、层级
 *        与外部摘要、忙锁台阶。
 *
 * @internal cg.graph.build 再导出本单元，细节命名空间的
 *           名字对导入方照旧可见。
 */
export module cg.graph.build.digest;

import std;
import cg.util;
import cg.db.schema;
import cg.db.typeset;
import cg.db.store;
import cg.db.query.members;
import cg.clang.capi.api;
import cg.clang.driver;
import cg.clang.compile_db.model;
import cg.analysis.model;
import cg.graph.traverse.include;
import cg.graph.build.files;

export namespace cg::graph
{
    namespace detail
    {
        /**
         * @brief 规范化编译命令摘要。
         *
         * @internal
         * 重放 argv 已经规范化（编译器记号已丢弃、响应文件已展开、包含路径
         * 已绝对化并规范化），故带长度前缀的拼接再 sha256 即编译数据库逐
         * 条目的稳定指纹——这是 compile_commands.json 的结构化差异比对，
         * 能挺过 cmake 任意条目顺序的再生成，并逮住 Release 库换掉 Debug
         * 库的情况。
         */
        [[nodiscard]]
        inline auto argv_digest(std::span<const std::string> argv)
            -> std::string
        {
            std::string buf;
            for (const std::string& tok : argv)
            {
                buf += std::to_string(tok.size());
                buf.push_back(':');
                buf += tok;
                buf.push_back('\n');
            }
            return cg::util::sha256_hex(std::as_bytes(std::span{buf}));
        }

        /**
         * @brief 异常消息是否是 SQLite busy/locked 形态。
         *
         * @internal 拿写锁退避重试的判据：BEGIN IMMEDIATE 排在并发批次
         *           后面时忙超时以该消息失败，属常态而非错误。
         */
        [[nodiscard]]
        inline auto is_busy_lock_error(const std::exception& e) -> bool
        {
            const std::string_view msg = e.what();
            return msg.find("database is locked") != std::string_view::npos;
        }

        /** @brief 快败连败计数的步进结果。 */
        struct BusyStreakStep
        {
            /** @brief 步进后的连败计数（快败记一次，慢败清零）。 */
            int streak = 0;
            /** @brief 连败已达两次：本连接持旧读快照的保险丝——重试
             *         永远无法治愈。 */
            bool fuse = false;
        };

        /**
         * @brief 快败连败计数步进：忙失败耗时短于 5s 记一次连败，否则
         *        清零。
         */
        [[nodiscard]]
        inline auto fast_busy_streak_step(
            int                       streak,
            std::chrono::milliseconds spent) -> BusyStreakStep
        {
            const int next = spent < std::chrono::seconds{5} ? streak + 1 : 0;
            return {.streak = next, .fuse = next >= 2};
        }

        /**
         * @brief 条目主文件路径 → 既有文件行 id（精确拼写先查、漂移行
         *        次查）。
         *
         * @internal 两轮皆空返回 0（新文件或拼写漂移超出漂移表）。
         */
        [[nodiscard]]
        inline auto entry_main_fid(
            const cg::util::StringMap<cg::db::FileRow>& row_by_path,
            const cg::util::StringMap<cg::db::FileRow>& drift_row,
            const std::string&                          path) -> cg::db::FileId
        {
            if (const auto it = row_by_path.find(path); it != row_by_path.end())
            {
                return it->second.id;
            }
            if (const auto it = drift_row.find(path); it != drift_row.end())
            {
                return it->second.id;
            }
            return cg::db::FileId{0};
        }

        /**
         * @brief 新鲜度检查所键控的逐条目解析身份：重放 argv 摘要，模块 TU
         *        另加模块覆盖层纪元标记。
         *
         * @internal
         * 导出置空覆盖层（把导出命名空间抹成空白再解析的模块 TU 方案）
         * 在不改变 argv 与文件内容的前提下改变模块 TU 解析的提取结果，故
         * 覆盖层之前的指纹必须恰好失配一次——把纪元折进摘要，使既有数据库
         * 以一次全量模块 TU 重解析完成升级，而不是永远静默保留空的导出
         * 命名空间行。覆盖层语义再次改变时递增该标记。
         */
        [[nodiscard]]
        inline auto parse_digest(const cg::clang::CompileCommand& cmd)
            -> std::string
        {
            std::string buf = argv_digest(cmd.argv);
            if (cg::clang::is_module_tu(cmd))
            {
                buf += "#module-export-overlay:1";
            }
            // 无 PCH 的条目一个字节都不加（零变化门禁）；涉及 PCH 的条目把
            // 规划身份折进来——影子重建/替换/引擎切换必然失配并触发重解析。
            if (!cmd.pch.identity.empty())
            {
                buf += "#pch:" + cmd.pch.identity;
            }
            return cg::util::sha256_hex(std::as_bytes(std::span{buf}));
        }

        /**
         * @brief 一条重放 argv 喂进的包含目录数。
         *
         * GNU 拼写（-I/-isystem/-iquote/-idirafter/-imsvc，独立或联合 -I）
         * 与 cl 拼写（/I、/external:I，独立或联合）都计入。它是包含缺失
         * 解析失败的诚实后缀（"'x.h' file not found (N include dirs fed)"）：
         * 错误或过短的搜索清单就此直接暴露在失败文本里，而不再像被静默
         * 丢弃的包含路径（msbuild 的 INCLUDE 分类缺陷在此前读起来像个谜）。
         *
         * @internal -FI 是强制文件而非目录，不计入。
         */
        [[nodiscard]]
        inline auto include_dir_count(std::span<const std::string> argv)
            -> std::size_t
        {
            std::size_t count = 0;
            for (std::size_t i = 0; i < argv.size(); ++i)
            {
                const std::string& a = argv[i];
                if (a == "-I" || a == "-isystem" || a == "-iquote"
                    || a == "-idirafter" || a == "-imsvc" || a == "/I"
                    || a == "/external:I")
                {
                    ++count;
                    if (i + 1 < argv.size())
                    {
                        ++i; // 分写形式：该值 token 不是 flag，须一并跳过
                    }
                    continue;
                }
                if ((a.starts_with("-I") && a.size() > 2)
                    || (a.starts_with("/I") && a.size() > 2)
                    || (a.starts_with("/external:I") && a.size() > 12))
                {
                    ++count; // 连写形式：flag 与值在同一 token
                }
            }
            return count;
        }

        /**
         * @brief 重放 argv 携带的 -std 值（无则空串；最后一个生效，即驱动器
         *        规则）。
         */
        [[nodiscard]]
        inline auto std_of_argv(std::span<const std::string> argv)
            -> std::string
        {
            std::string found;
            for (std::size_t i = 0; i < argv.size(); ++i)
            {
                if (argv[i] == "-std" && i + 1 < argv.size())
                {
                    found = argv[++i];
                }
                else if (argv[i].starts_with("-std="))
                {
                    found = argv[i].substr(5);
                }
                else if (argv[i].starts_with("/std:"))
                {
                    found = argv[i].substr(5);
                }
            }
            return found;
        }

        /**
         * @brief 当前已加载引擎的版本记号；引擎尚未加载/不可用时为空串。
         *
         * @internal
         * 首次解析前（索引器自己的工人池还没构造第一个 Index）进程内可能
         * 尚无引擎；失败记录写入发生在池运行之后，因此那里能取到真实记号。
         * 空串是"未知"，与另一侧比较时按不相等处理会把失败条目重试一次。
         */
        [[nodiscard]]
        inline auto engine_token_now() -> std::string
        {
            try
            {
                return cg::clang::clang_version_token(
                    cg::clang::libclang_version());
            }
            catch (const std::exception&)
            {
                return {};
            }
        }

        /** @brief 瞬时失败的指数退避：60s·2^(attempts-1)，封顶 30min。 */
        [[nodiscard]]
        inline auto retry_delay_ms(std::int64_t attempts) -> std::int64_t
        {
            const std::int64_t shift =
                std::clamp<std::int64_t>(attempts - 1, 0, 5);
            constexpr std::int64_t cap = 30 * 60 * 1000;
            return std::min<std::int64_t>((60 * 1000) << shift, cap);
        }

        /**
         * @brief 抽取根集摘要：roots 影响 under_roots 过滤，进而影响符号集。
         *
         * @internal 逐元素"长度前缀+冒号+内容+换行"再 sha256 的帧法与
         * argv_digest 完全同一，直接转发——编码规则只有单点可动，存量库
         * 的摘要值逐字节不变。
         */
        [[nodiscard]]
        inline auto roots_digest_of(const std::vector<std::string>& roots)
            -> std::string
        {
            return argv_digest(roots);
        }

        /**
         * @brief 模块 feed 代际摘要：有序 (name, pcm 路径, pcm stat) + 生产者
         *        编译器版本 + module_output 身份。
         *
         * @internal
         * 任一 BMI 重建、消失或生产者版本变化都会改变本摘要，从而让上一次
         * 失败的模块 TU 重试；parse_digest 已含 module-overlay 纪元，无需
         * 重复。
         */
        [[nodiscard]]
        inline auto feed_digest_of(const cg::clang::CompileCommand& cmd)
            -> std::string
        {
            std::string buf;
            for (const cg::clang::ModuleFeed& feed : cmd.module_feeds)
            {
                buf += feed.name;
                buf.push_back('\0');
                buf += cg::util::norm_path(feed.pcm);
                buf.push_back('\0');
                const FileStat st = stat_file(feed.pcm);
                buf += std::to_string(st.mtime_ns);
                buf.push_back(':');
                buf += std::to_string(st.size);
                buf.push_back('\n');
            }
            buf += cg::clang::compiler_version(cmd.compiler, cmd.directory);
            buf.push_back('\0');
            buf += cmd.module_output;
            return cg::util::sha256_hex(std::as_bytes(std::span{buf}));
        }

        /**
         * @brief 追加一条失败依赖记录：`path\tmtime\tsize\n`（size=-1 表示失败
         *        时该依赖不在盘上）。
         */
        inline void encode_dep(
            std::string&     out,
            std::string_view path,
            const FileStat&  st)
        {
            out += path;
            out.push_back('\t');
            out += std::to_string(st.ok ? st.mtime_ns : -1);
            out.push_back('\t');
            out += std::to_string(st.ok ? st.size : -1);
            out.push_back('\n');
        }

        /**
         * @brief 失败记录的依赖闭包是否发生变化（任一条目的 stat 身份/存在性
         *        改变即真）。
         *
         * @internal 失败 TU 的 includes 行在失败时已被清除，不能靠 includes
         * 表传播；deps_json 是失败瞬间快照的闭包路径与 stat 身份。缺失条目
         * 以 -1 记录：依赖重新出现（例如被修好的头文件）也必须触发重试。
         */
        [[nodiscard]]
        inline auto deps_changed(std::string_view deps_json) -> bool
        {
            while (!deps_json.empty())
            {
                const std::size_t      nl = deps_json.find('\n');
                const std::string_view line = deps_json.substr(
                    0,
                    nl == std::string_view::npos ? deps_json.size() : nl);
                if (!line.empty())
                {
                    const std::size_t t1 = line.find('\t');
                    const std::size_t t2 = t1 == std::string_view::npos
                                               ? std::string_view::npos
                                               : line.find('\t', t1 + 1);
                    if (t1 == std::string_view::npos
                        || t2 == std::string_view::npos)
                    {
                        return true; // 损坏记录：宁可重试
                    }
                    const std::string path{line.substr(0, t1)};
                    std::int64_t      mtime = 0;
                    const auto mtime_text = line.substr(t1 + 1, t2 - t1 - 1);
                    const auto size_text = line.substr(t2 + 1);
                    const auto parsed = std::from_chars(
                        mtime_text.data(),
                        mtime_text.data() + mtime_text.size(),
                        mtime);
                    std::int64_t parsed_size = 0;
                    const auto   parsed2 = std::from_chars(
                        size_text.data(),
                        size_text.data() + size_text.size(),
                        parsed_size);
                    if (parsed.ec != std::errc{} || parsed2.ec != std::errc{})
                    {
                        return true;
                    }
                    const FileStat st = stat_file(path);
                    if (!st.ok)
                    {
                        if (mtime != -1)
                        {
                            return true; // 依赖消失了
                        }
                    }
                    else if (
                        mtime == -1 || st.mtime_ns != mtime
                        || st.size != parsed_size)
                    {
                        return true; // 依赖出现或身份变了
                    }
                }
                if (nl == std::string_view::npos)
                {
                    break;
                }
                deps_json.remove_prefix(nl + 1);
            }
            return false;
        }

        /** @brief deps_json 中的依赖路径（每行第一个制表符之前）。 */
        [[nodiscard]]
        inline auto dep_paths(std::string_view deps_json)
            -> std::vector<std::string_view>
        {
            std::vector<std::string_view> out;
            while (!deps_json.empty())
            {
                const std::size_t      nl = deps_json.find('\n');
                const std::string_view line = deps_json.substr(
                    0,
                    nl == std::string_view::npos ? deps_json.size() : nl);
                const std::size_t tab = line.find('\t');
                if (tab != std::string_view::npos && tab != 0)
                {
                    out.push_back(line.substr(0, tab));
                }
                if (nl == std::string_view::npos)
                {
                    break;
                }
                deps_json.remove_prefix(nl + 1);
            }
            return out;
        }

        /**
         * @brief 合并失败记录的依赖闭包：本次快照优先，旧闭包中本次未出现的
         *        路径保留，并按当前 stat 重新编码。
         *
         * @internal 失败 TU 的 includes 行在失败瞬间被清除，因此同一
         * (file_id, cmd_digest) 第二次及以后的失败通常算不出闭包（fresh 为
         * 空）。若直接覆盖，"之后修复被依赖的头文件"将永远无法把该 TU 拉进
         * reached——失败记录退化成永久失败。故：空快照保留旧路径集合；有新增
         * 则取并集（同一路径以本次记录为准）。保留的旧路径按当前 stat 重新
         * 编码：本次重试正是"依赖已变"的结果，记录必须前进到这次失败时的
         * 世界状态，否则旧 stat 会永久失配、让该 TU 每次运行都重试。
         */
        [[nodiscard]]
        inline auto merge_deps(std::string_view prior, std::string_view fresh)
            -> std::string
        {
            if (prior.empty())
            {
                return std::string{fresh};
            }
            std::string             out;
            cg::util::StringViewSet paths;
            if (!fresh.empty())
            {
                while (!fresh.empty())
                {
                    const std::size_t      nl = fresh.find('\n');
                    const std::string_view line = fresh.substr(
                        0,
                        nl == std::string_view::npos ? fresh.size() : nl);
                    const std::size_t tab = line.find('\t');
                    if (tab != std::string_view::npos && tab != 0
                        && paths.insert(line.substr(0, tab)).second)
                    {
                        out.append(line);
                        out.push_back('\n');
                    }
                    if (nl == std::string_view::npos)
                    {
                        break;
                    }
                    fresh.remove_prefix(nl + 1);
                }
            }
            for (const std::string_view path : dep_paths(prior))
            {
                if (!paths.insert(path).second)
                {
                    continue;
                }
                const std::string dep{path};
                encode_dep(out, dep, stat_file(dep));
            }
            return out;
        }

        /**
         * @brief 孤儿清扫的决策核：给定状态上经包含图无任何编译数据库主文件
         *        可达的每个文件。
         *
         * @internal
         * 由已提交清扫（批次后在事务内回读行）与干跑计划（快照加本运行提取
         * 模拟同一状态）共享，使计划的 purgedFiles 计数按构造等于已提交值，
         * 而非依赖一份会漂移的平行重实现。包含者行不在状态内的链接直接跳过。
         */
        [[nodiscard]]
        inline auto unreachable_files(
            const std::vector<std::pair<cg::db::FileId, std::string>>& files,
            const std::vector<std::pair<cg::db::FileId, std::string>>& links,
            const std::vector<cg::db::FileId>&                         roots)
            -> std::unordered_set<cg::db::FileId>
        {
            IncludeResolver                                 current;
            std::unordered_map<cg::db::FileId, std::string> paths;
            for (const auto& [id, path] : files)
            {
                current.add(path, id);
                paths.emplace(id, path);
            }
            std::unordered_map<cg::db::FileId, std::vector<cg::db::FileId>> fwd;
            for (const auto& [includer, target] : links)
            {
                const auto it = paths.find(includer);
                if (it == paths.end())
                {
                    continue;
                }
                for (const cg::db::FileId f :
                     current.resolve(target, it->second))
                {
                    fwd[includer].push_back(f);
                }
            }
            std::unordered_set<cg::db::FileId> reachable{
                roots.begin(),
                roots.end()};
            std::vector<cg::db::FileId> queue{roots.begin(), roots.end()};
            while (!queue.empty())
            {
                const cg::db::FileId f = queue.back();
                queue.pop_back();
                if (const auto it = fwd.find(f); it != fwd.end())
                {
                    for (const cg::db::FileId t : it->second)
                    {
                        if (reachable.insert(t).second)
                        {
                            queue.push_back(t);
                        }
                    }
                }
            }
            std::unordered_set<cg::db::FileId> out;
            for (const auto& [id, path] : files)
            {
                if (!reachable.contains(id))
                {
                    out.insert(id);
                }
            }
            return out;
        }

        /**
         * @brief extends/overrides/specializes 边集摘要（边变化检测的依据）。
         *
         * @internal (src, dst, type) 全序拼接后 sha256：任何一条继承/覆盖/特
         *           化边的增删都翻转摘要。dispatch 家族缓存只在运行内，库内
         *           无从按家族增量——摘要翻转即"家族结构变化"的诚实下界，
         *           触发全站点升级（接口头巨族由 resolve 的家族级缓存消化）。
         *           Specializes 必须在列：dispatch 的 spec_fwd_/spec_down_ 折
         *           算与 propagate 的派生槽都消费特化边，净特化变化而无
         *           extends/overrides 净变化的批若摘要不翻转，会静默保留按
         *           旧折算结构算出的过期派发边（spec-digest-flip 夹具锁死）。
         */
        [[nodiscard]]
        inline auto hierarchy_digest(cg::db::GraphStore& store) -> std::string
        {
            std::vector<std::string> parts;
            for (const cg::db::EdgeType type :
                 {cg::db::EdgeType::Extends,
                  cg::db::EdgeType::Overrides,
                  cg::db::EdgeType::Specializes})
            {
                for (const cg::db::EdgeRow& e :
                     cg::db::edges_of_type(store, type))
                {
                    parts.push_back(
                        std::format(
                            "{}|{}|{}",
                            e.src,
                            e.dst,
                            static_cast<int>(e.type)));
                }
            }
            std::ranges::sort(parts);
            std::string joined;
            for (const std::string& p : parts)
            {
                joined += p;
                joined.push_back('\n');
            }
            return cg::util::sha256_hex(std::as_bytes(std::span{joined}));
        }

        /**
         * @brief `#external` 行集摘要：RTA 输出变化时 dispatch 的候选排序/标注
         *        全局重排，与层级摘要同一升级判据。
         *
         * @internal 每行拼属主符号行号与类型编号数组（库里存的就是这两个，
         *           编号稳定，同一份输出摘要不变）。
         */
        [[nodiscard]]
        inline auto external_digest(cg::db::GraphStore& store) -> std::string
        {
            std::vector<std::string> parts;
            for (const cg::db::TypeHintRow& row :
                 store.load_type_hints_of_source(
                     static_cast<std::int64_t>(
                         cg::analysis::HintSource::External)))
            {
                std::string ids;
                for (const cg::db::TypeId id : row.type_ids)
                {
                    ids += std::to_string(id);
                    ids.push_back(',');
                }
                parts.push_back(std::format("{}|{}", row.owner_id, ids));
            }
            std::ranges::sort(parts);
            std::string joined;
            for (const std::string& p : parts)
            {
                joined += p;
                joined.push_back('\n');
            }
            return cg::util::sha256_hex(std::as_bytes(std::span{joined}));
        }
    } // namespace detail
} // namespace cg::graph
