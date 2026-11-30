/**
 * @module cg.graph.build.files
 *
 * @brief 文件系统与路径身份：stat 与内容哈希、根内判定、同文件拼写
 *        判定、折叠重复的治愈、末日子项级联、路径拼写教学、只读与写
 *        侧的路径身份查找、import 反向图接边、干跑模拟的身份发放。
 *
 * @internal cg.graph.build 再导出本单元，细节命名空间的
 *           名字对导入方照旧可见。
 */
export module cg.graph.build.files;

import std;
import cg.util;
import cg.db;
import cg.clang;

export namespace cg::graph
{
    namespace detail
    {
        /**
         * @brief 一个文件的 stat() 身份：构建系统快路径的数据。
         *
         * @internal
         * mtime 存为 std::chrono::file_clock 原生时长自纪元起的原始滴答计数
         * ——一个不透明的、单调可比较的身份，既避开异域 file_clock 纪元的
         * int64 纳秒溢出，也不依赖 to_utc/to_sys 的可用性；该值只与同一平台
         * 写下的指纹比较。
         */
        struct FileStat
        {
            bool         ok = false;
            std::int64_t mtime_ns = 0;
            std::int64_t size = 0;
        };

        [[nodiscard]]
        inline auto stat_file(const std::string& path) -> FileStat
        {
            namespace fs = std::filesystem;
            std::error_code ec;
            const fs::path  p{path};
            const auto      mtime = fs::last_write_time(p, ec);
            if (ec)
            {
                return {};
            }
            const auto size = fs::file_size(p, ec);
            if (ec)
            {
                return {};
            }
            const std::int64_t ticks = mtime.time_since_epoch().count();
            return {
                .ok = true,
                .mtime_ns = ticks,
                .size = static_cast<std::int64_t>(size)};
        }

        /**
         * @brief 文件字节的 sha256；不可读时返回空串。
         *
         * 调用方把空串视为内容不可验证，从而强制走重解析路径。
         */
        [[nodiscard]]
        inline auto hash_file(const std::string& path) -> std::string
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

        /**
         * @brief 判定路径是否落在任一根之内（等于根，或以根加目录分隔符
         *        开头）。
         *
         * @internal 与 cg.extract/cg.analysis 的 under_roots 同语义——根集
         * 过滤是收录身份的承重判定，界内界外的结论必须出自单点；空根不
         * 参与判定，根自身计入。
         */
        [[nodiscard]]
        inline auto path_in_roots(
            std::string_view                path,
            const std::vector<std::string>& roots) -> bool
        {
            for (const std::string& root : roots)
            {
                if (root.empty())
                {
                    continue;
                }
                if (path == root
                    || (path.starts_with(root)
                        && (root.back() == '/' || path[root.size()] == '/')))
                {
                    return true;
                }
            }
            return false;
        }

        /**
         * @brief 判定两个路径拼写是否指同一文件。
         *
         * 两者都存在时由 fs::equivalent 裁定（不区分大小写的文件系统把拼写
         * 折叠为同一文件；POSIX 保持真正不同的文件分离，那些绝不合并）。
         * 存储的拼写已不存在意味着文件在盘上被改拼写了（目录改成不同大小写），
         * 折叠候选是其唯一可能的继任者——一侧已消失，fs::equivalent 无法
         * 作出该判定。
         */
        [[nodiscard]]
        inline auto same_file_spelling(
            const std::string& stored,
            const std::string& incoming) -> bool
        {
            namespace fs = std::filesystem;
            std::error_code ec;
            if (!fs::exists(fs::path{stored}, ec) || ec)
            {
                return true;
            }
            const bool same =
                fs::equivalent(fs::path{stored}, fs::path{incoming}, ec);
            return !ec && same;
        }

        /**
         * @brief 清除折叠到保留行（最小 id 胜出）之上的多余 files 行。
         *
         * @return 有折叠复行被清除时返回被 CASCADE 清票的符号集（先读后
         *         删；归零仲裁候选，交给提交段记账块并集——票数通道的
         *         受影响集纪律与显式撤票同款），空值 = 无复行。
         *
         * @internal
         * 折叠复行是早期大小写漂移运行留下的残骸（一个文件的两种拼写，各带
         * 一份重复的头子图）。包含解析器不区分大小写地匹配，两种拼写永远
         * 双双可达，连 --full 都无法治愈——只有显式合并可以。配对先经
         * same_file_spelling 验证：仅大小写不同的真正独立文件（POSIX）不是
         * 复行，原样保留。库中带伤（行被删除）时返回非空，告知调用方重解析
         * 一切，使幸存行从新提取重写。删除 files 行时外键级联清除其符号/
         * 站点/包含/指纹行。
         */
        inline auto heal_folded_duplicate_files(cg::db::GraphStore& store)
            -> std::optional<std::vector<cg::db::SymId>>
        {
            const std::vector<cg::db::FileRow> files = cg::db::all_files(store);
            cg::util::StringMap<cg::db::FileRow> first;
            std::vector<cg::db::FileId>          losers;
            for (const cg::db::FileRow& fr : files)
            {
                const std::string key = cg::util::path_compare_key(fr.path);
                const auto        it = first.find(key);
                if (it == first.end())
                {
                    first.emplace(key, fr);
                    continue;
                }
                if (same_file_spelling(it->second.path, fr.path))
                {
                    losers.push_back(fr.id);
                }
            }
            if (losers.empty())
            {
                return std::nullopt;
            }
            std::vector<cg::db::SymId> healed_affected;
            auto                       tx = store.begin_tx();
            for (const cg::db::FileId fid : losers)
            {
                // 受影响集先于删除物化（票行随后随文件行 CASCADE 消失，
                // 删除后读不到）。
                for (const cg::db::SymId sid : store.contributions_of_file(fid))
                {
                    healed_affected.push_back(sid);
                }
                // 删除纪律（先删引用方再删被引用方）：先显式清掉该行的符号/
                // 站点/包含/边等引用行，files 行最后删——不依赖外键 CASCADE
                // 兜底，与提交段 purge_file→erase_file 的既有顺序一致。
                store.purge_file(fid);
                store.erase_file(fid);
            }
            tx.commit();
            return healed_affected;
        }

        /**
         * @brief 把符号末日集向子成员级联至不动点。
         *
         * @return 本次新并入 doomed 的 id（覆盖末日的 grown 增量即用此
         *         返回值）。
         *
         * @internal 增量驱动：首轮以调用方给入的全部 id 起查，其后每轮只
         * 把上一轮新并入者交给 child_symbols，直到一轮无新增——每个 id
         * 恰好进一次查询，不再有不动点确认轮的全量重查。级联期间库对本
         * 进程不变，增量闭包与逐轮全量展开严格同集。
         */
        inline auto cascade_doomed_children(
            cg::db::GraphStore&                store,
            std::unordered_set<cg::db::SymId>& doomed,
            std::vector<cg::db::SymId> frontier) -> std::vector<cg::db::SymId>
        {
            std::vector<cg::db::SymId> new_kids;
            while (!frontier.empty())
            {
                const std::vector<cg::db::SymId> kids =
                    cg::db::child_symbols(store, frontier);
                frontier.clear();
                for (const cg::db::SymId id : kids)
                {
                    if (doomed.insert(id).second)
                    {
                        frontier.push_back(id);
                        new_kids.push_back(id);
                    }
                }
            }
            return new_kids;
        }

        /**
         * @brief 目录拼写教授（首见登记）。
         *
         * @internal 空串/根盘符跳过；按折叠键去重，首次见到才入拼写表
         *           （教授纪律：按折叠前缀首见、最长在前由调用方排序）。
         */
        inline void teach_spelling(
            const std::string&         dir,
            cg::util::StringMap<bool>& taught,
            std::vector<std::string>&  spellings)
        {
            if (dir.empty() || dir == "/" || dir.ends_with(":/"))
            {
                return;
            }
            if (taught.emplace(cg::util::path_compare_key(dir), true).second)
            {
                spellings.push_back(dir);
            }
        }

        /**
         * @brief 只读路径身份查找：run 库快照两张表的视图。
         *
         * @internal 精确拼写先查 exact，未命中按小写折叠键查 folded 并经
         *           same_file_spelling 验证，两轮皆空返回哨兵 0。新行登记
         *           属提交事务的写侧（file_id_of），读取侧绝不 upsert_file
         *           ——失败依赖反向边、波式分解、fresh 并集与干跑模拟共用
         *           同一折叠纪律，杜绝大小写判定各自漂移。
         */
        struct PathLookup
        {
            /** @brief 精确拼写 → 行（键为库内拼写原样）。 */
            const cg::util::StringMap<cg::db::FileRow>* exact = nullptr;
            /** @brief 小写折叠键 → 行（键由 path_compare_key 产生）。 */
            const cg::util::StringMap<cg::db::FileRow>* folded = nullptr;

            /** @brief 路径 → 文件行 id；无行或折叠拼写不符时为 0。 */
            [[nodiscard]]
            auto operator()(const std::string& path) const -> cg::db::FileId
            {
                if (const auto it = exact->find(path); it != exact->end())
                {
                    return it->second.id;
                }
                if (const auto it = folded->find(cg::util::ascii_lower(path));
                    it != folded->end()
                    && same_file_spelling(it->second.path, path))
                {
                    return it->second.id;
                }
                return cg::db::FileId{0};
            }
        };

        /** @brief 提交段的文件行注册表（路径 → id 的写侧缓存状态）。 */
        struct FileIdCtx
        {
            cg::util::StringMap<cg::db::FileId> file_ids;
            std::unordered_set<cg::db::FileId>  new_files; // 首次索引运行
            /** @brief 快路径输入：大小写漂移折叠重拼次数（重拼改变
             *         IncludeResolver 注册表里的路径，既有包含行的解析
             *         可能漂移——在场不可跳过）。 */
            std::size_t fold_renames = 0;
        };

        /**
         * @brief 写侧路径身份单点：新行登记属提交事务（读侧见
         *        PathLookup）。
         *
         * @internal 精确命中直取；未命中按折叠键复用既有行并重拼存储
         *           拼写（set_file_path + 两张表同步改写）；再未命中登
         *           记新行（upsert_file）并入 new_files。两张快照映射是
         *           可写的：登记与重拼同步回填。
         */
        inline auto file_id_of(
            cg::db::GraphStore&                   store,
            FileIdCtx&                            reg,
            cg::util::StringMap<cg::db::FileRow>& row_by_path,
            cg::util::StringMap<cg::db::FileRow>& fold_row,
            const std::string&                    path) -> cg::db::FileId
        {
            if (const auto it = reg.file_ids.find(path);
                it != reg.file_ids.end())
            {
                return it->second;
            }
            cg::db::FileId id = 0;
            const auto     row = row_by_path.find(path);
            if (row != row_by_path.end())
            {
                id = row->second.id;
            }
            else
            {
                const auto fold = fold_row.find(cg::util::ascii_lower(path));
                if (fold != fold_row.end()
                    && same_file_spelling(fold->second.path, path))
                {
                    id = fold->second.id;
                    ++reg.fold_renames;
                    store.set_file_path(id, path);
                    row_by_path.erase(fold->second.path);
                    cg::db::FileRow renamed;
                    renamed.id = id;
                    renamed.path = path;
                    fold->second = renamed;
                    row_by_path.emplace(path, std::move(renamed));
                }
                else
                {
                    id = store.upsert_file(path);
                    reg.new_files.insert(id);
                    cg::db::FileRow fresh_row;
                    fresh_row.id = id;
                    fresh_row.path = path;
                    row_by_path.emplace(path, std::move(fresh_row));
                    fold_row.try_emplace(
                        cg::util::ascii_lower(path),
                        row_by_path.at(path));
                }
            }
            reg.file_ids.emplace(path, id);
            return id;
        }

        /**
         * @brief import 反向图的接边计数面（unmapped 分列之和恒等于
         *        unmapped，诊断面）。
         *
         * @internal 名字无投喂 = std/外部预建（正确跳过）；有投喂但无
         *           产出条目 = pcm 的生产者不在本编译库（外部预建投
         *           喂）；头单元拼写 = 头路径名字形态（其闭包由
         *           #include 面承载，接边处恒为噪音）。
         */
        struct ImportEdgeStats
        {
            std::int64_t edges = 0;
            std::int64_t unmapped = 0;
            std::int64_t unmapped_unfed_name = 0;
            std::int64_t unmapped_fed_no_iface = 0;
            std::int64_t unmapped_header_unit = 0;
            /** @brief 接口行不存在（fresh 主文件）或自指的跳过数。 */
            std::int64_t skip_no_iface_row = 0;
        };

        /**
         * @brief import 反向图接边：模块名经投喂集与产出条目解析到接口
         *        文件行，边记为 interface → consumer。
         *
         * @internal 集内多个 pcm 都命中产出条目时取字典序最小的接口
         *           路径：集合迭代序不定，边的目标必须跨运行确定。映
         *           射缺失（外部预建 BMI 如 std、产出条目不在本编译库）
         *           的模块名跳过并计数，绝不崩：多解析一只 TU 是代价，
         *           漏解析一只 TU 是正确性缺口，宁可前者。
         */
        inline void add_import_edge(
            const std::string&                              module_name,
            cg::db::FileId                                  consumer,
            const cg::util::StringMap<cg::util::StringSet>& pcms_of_module,
            const cg::util::StringMap<std::string>&         interface_of_pcm,
            const PathLookup&                               fid_of,
            std::unordered_map<cg::db::FileId, std::vector<cg::db::FileId>>&
                             rev,
            ImportEdgeStats& st)
        {
            const auto feed_it = pcms_of_module.find(module_name);
            if (feed_it == pcms_of_module.end())
            {
                ++st.unmapped;
                if (cg::clang::detail::looks_like_header_unit(module_name))
                {
                    ++st.unmapped_header_unit;
                }
                else
                {
                    ++st.unmapped_unfed_name;
                }
                return;
            }
            const std::string* iface = nullptr;
            for (const std::string& pcm : feed_it->second)
            {
                if (const auto iface_it = interface_of_pcm.find(pcm);
                    iface_it != interface_of_pcm.end()
                    && (iface == nullptr || iface_it->second < *iface))
                {
                    iface = &iface_it->second;
                }
            }
            if (iface == nullptr)
            {
                ++st.unmapped;
                ++st.unmapped_fed_no_iface;
                return;
            }
            const cg::db::FileId target = fid_of(*iface);
            if (target == 0 || target == consumer)
            {
                // 接口行尚不存在（fresh 主文件，本就要解析）或自指
                // （不该出现的形态）：不入边。
                ++st.skip_no_iface_row;
                return;
            }
            rev[target].push_back(consumer);
            ++st.edges;
        }

        /**
         * @brief 干跑模拟的路径身份发放器。
         *
         * @internal 库内身份走只读单点 PathLookup 复用；库外路径发放
         *           新的负模拟 id（干跑不落库），同路径稳定复用。
         */
        struct SimIdIssuer
        {
            cg::util::StringMap<cg::db::FileId> ids;
            cg::db::FileId                      next = -1;

            /** @brief 路径 → 模拟 id（库内身份复用，库外发放新负 id）。 */
            [[nodiscard]]
            auto of(const std::string& path, const PathLookup& fid_of)
                -> cg::db::FileId
            {
                if (const auto it = ids.find(path); it != ids.end())
                {
                    return it->second;
                }
                cg::db::FileId id = fid_of(path);
                if (id == 0)
                {
                    id = next--;
                }
                ids.emplace(path, id);
                return id;
            }
        };
    } // namespace detail
} // namespace cg::graph
