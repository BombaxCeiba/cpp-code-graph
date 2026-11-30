/**
 * @module cg.cli.hook.changes
 *
 * @brief 钩子家族的变更集合：库定位、`ccg changes` 的进程内直连与入队兜底。
 */
export module cg.cli.hook.changes;

import std;
import cg.util;
import cg.db.schema;
import cg.db.store;
import cg.db.query.lookup;
import cg.db.query.members;
import cg.db.query.stats;
import cg.graph.traverse.model;
import cg.graph.traverse.changes;
import cg.cli.parse.model;
import cg.cli.render.base;
import cg.cli.layout;
import cg.cli.hook.symbol;

export namespace cg::cli
{
    namespace detail
    {
        namespace fs = std::filesystem;

        /** @brief `ccg changes` 的进程内直连结果（文件级回退与 digest
         * 的数据源）。 */
        struct HookChanges
        {
            /** @brief 喂入文件在库内（unknown 之外的状态；deleted/present
             * 同计）。 */
            bool any_known = false;
            /** @brief 首个已知文件的库内规范路径（未被索引时为空）。 */
            std::string  canonical;
            std::int64_t direct = 0;
            std::int64_t transitive = 0;
            std::int64_t fan_in = 0;
            /** @brief
             * 渲染层同款风险阶梯名（LOW/MEDIUM/HIGH/CRITICAL/UNKNOWN）。 */
            std::string risk;
            /** @brief 一个消费者：行物化失败时 qualified_name 为空（调用方跳过
             *         展示但保留计数——旧 JSON 的同类行没有 qualified_name
             * 字段）。 */
            struct Consumer
            {
                std::string  qualified_name;
                std::string  file;
                std::int64_t line = 0;
            };
            std::vector<Consumer> consumers; // 与 changes 的消费者序一致
        };

        /** @brief 按 id 去重地把文件行加入 matches。 */
        void push_unique_file_row(
            std::vector<cg::db::FileRow>& matches,
            const cg::db::FileRow&        f)
        {
            if (std::ranges::find(matches, f.id, &cg::db::FileRow::id)
                == matches.end())
            {
                matches.push_back(f);
            }
        }

        /**
         * @brief 把喂入路径解析到 files 行（与 cli.commands resolve_input_path
         * 的 判据逐字一致）。
         *
         * @internal 钩子模块不能反向 import
         * commands（分层无环），此处是那份实现 的镜像：精确文本 ->
         * 大小写不敏感全路径（唯一命中）-> 唯一的 '/' 边界
         * 后缀命中；歧义或未匹配返回空。
         */
        [[nodiscard]]
        auto resolve_hook_input_file(
            cg::db::GraphStore& store,
            std::string_view    normalized) -> std::optional<cg::db::FileRow>
        {
            if (auto row = store.find_file(normalized))
            {
                return row;
            }
            const std::string want = cg::util::path_compare_key(normalized);
            const std::vector<cg::db::FileRow> files = cg::db::all_files(store);

            std::optional<cg::db::FileRow> hit;
            bool                           ambiguous = false;
            for (const cg::db::FileRow& f : files)
            {
                if (cg::util::path_compare_key(f.path) == want)
                {
                    if (hit.has_value())
                    {
                        ambiguous = true;
                    }
                    else
                    {
                        hit = f;
                    }
                }
            }
            if (hit.has_value() && !ambiguous)
            {
                return hit;
            }

            std::vector<cg::db::FileRow> matches;
            for (std::size_t i = want.find('/'); i != std::string::npos;
                 i = want.find('/', i + 1))
            {
                const std::string suffix = want.substr(i + 1);
                if (suffix.empty())
                {
                    continue;
                }
                for (const cg::db::FileRow& f : files)
                {
                    const std::string have = cg::util::path_compare_key(f.path);
                    if (have == suffix
                        || (have.size() > suffix.size()
                            && have.ends_with(suffix)
                            && have[have.size() - suffix.size() - 1] == '/'))
                    {
                        push_unique_file_row(matches, f);
                    }
                }
            }
            if (matches.size() == 1)
            {
                return matches.front();
            }
            return std::nullopt;
        }

        /** @brief 与 `normalize_update_files` 同规则的路径去重键。 */
        [[nodiscard]]
        inline auto normalize_hook_path(const std::string& file) -> std::string
        {
            std::error_code ec;
            fs::path        abs = fs::absolute(fs::path{file}, ec);
            if (ec)
            {
                abs = fs::path{file};
            }
            return cg::util::norm_path(abs.lexically_normal().generic_string());
        }

        /**
         * @brief `ccg changes <file> --depth 1` 的进程内直连。
         *
         * @internal 复刻 run_changes 的单文件路径：规范化 -> 喂入路径解析 ->
         * 文件全部符号作种子 -> cg::graph::changes（深度 1、派发默认
         * Precise）。 旧子进程还带 deleted/present 状态（fs::exists
         * 探测）——两个消费方都 只区分 unknown
         * 与否，该探测对注入输出不可观测，直连版不再做。
         * 会话失效或查询抛出返回空（对应旧“changes 查询失败/超时”分支）。
         */
        [[nodiscard]]
        auto hook_changes(HookQueryDb& db, const std::string& file)
            -> std::optional<HookChanges>
        {
            if (!db.alive)
            {
                return std::nullopt;
            }
            try
            {
                const std::string          norm = normalize_hook_path(file);
                HookChanges                out;
                std::vector<cg::db::SymId> seeds;
                if (const auto row = resolve_hook_input_file(*db.store, norm))
                {
                    out.any_known = true;
                    out.canonical = row->path;
                    for (const cg::db::SymbolRow& s :
                         cg::db::symbols_of_file(*db.store, row->id))
                    {
                        seeds.push_back(s.id);
                    }
                }
                if (!out.any_known)
                {
                    return out; // 未被索引：调用方的“本文件未被索引”分支
                }
                const cg::graph::ChangesResult result = cg::graph::changes(
                    *db.store,
                    seeds,
                    /*depth=*/1,
                    cg::graph::DispatchMode::Precise);
                out.direct = result.direct;
                out.transitive = result.transitive;
                out.fan_in = result.fan_in;
                out.risk = std::string{render::risk_name(result.risk)};
                out.consumers.reserve(result.consumers.size());
                for (const cg::graph::ChangesEntry& e : result.consumers)
                {
                    HookChanges::Consumer consumer;
                    if (const auto sym = cg::db::get_symbol(*db.store, e.id))
                    {
                        consumer.qualified_name = sym->qualified_name;
                        consumer.file = sym->file;
                        consumer.line = sym->line;
                    }
                    out.consumers.push_back(std::move(consumer));
                }
                return out;
            }
            catch (const std::exception&)
            {
                db.alive = false;
                return std::nullopt;
            }
        }

        /**
         * @brief 处理器共用的库定位：安静走布局发现（CCG_DB > -o/.ccg 发现；
         *        单配置自动选中），失败静默——钩子绝不可使它观察的工具调用失败。
         *
         * @internal 子进程参数经解析出的 `<文件夹>`/`<配置>` 显式转发（裁量 d：
         * posttooluse 的 update 定位与 SessionStart 注入同贯发现规则）。
         */
        [[nodiscard]]
        auto hook_resolved_db(const Invocation& inv)
            -> std::optional<LayoutChoice>
        {
            const auto choice = layout::try_resolve_query_layout(inv);
            if (!choice.has_value())
            {
                return std::nullopt;
            }
            std::error_code ec;
            if (!fs::is_regular_file(fs::path{choice->db}, ec))
            {
                return std::nullopt;
            }
            return choice;
        }

        /**
         * @brief `ccg update` 子进程连孵化都失败时的兜底：直接写
         * pending_updates。
         *
         * @internal
         * 一旦派生失败，`ccg update` 便无法替我们入队；直接在库的协调队列里
         * 插一行，让下一次任何更新者（后续 hook 事件、Stop 钩子的 --drain）
         * 收敛它。路径规范化与 run_update 完全一致（绝对化 + 词典序规范化）。
         * 所有失败静默：这是错误路径上的尽力而为，钩子绝不可让工具调用失败。
         *
         * @return 已写入（或该路径本来就在队列中）时为 true。
         */
        [[nodiscard]]
        auto enqueue_pending_direct(
            const Invocation&  inv,
            const std::string& file) -> bool
        {
            const auto choice = hook_resolved_db(inv);
            if (!choice.has_value())
            {
                return false;
            }
            try
            {
                cg::db::GraphStore store{choice->db};
                store.set_busy_timeout_ms(5000);
                const std::string norm = normalize_hook_path(file);
                store.enqueue_pending(std::vector<std::string>{norm});
                return true;
            }
            catch (const std::exception&)
            {
                return false;
            }
        }

        /**
         * @brief gtest 宏展开出的测试符号（用例夹具 record / TestBody）。
         *
         * @internal `TEST(Suite, Name)` 在图上表现为 `Suite_Name_Test` 记录，
         * 其名字一定以 `_Test` 结尾；这类符号图内没有外部消费者是构造使然，
         * 注入应把它作为预期事实陈述，而不是套用通用“无消费者”免责声明。
         */
        [[nodiscard]]
        auto looks_like_test_symbol(const FileSymbol& symbol) -> bool
        {
            const std::string_view name =
                symbol.name.empty() ? std::string_view{symbol.qualified_name}
                                    : std::string_view{symbol.name};
            return name.ends_with("_Test") || name.ends_with("_Test::TestBody")
                   || name.find("_Test::") != std::string_view::npos;
        }
    } // namespace detail
} // namespace cg::cli
