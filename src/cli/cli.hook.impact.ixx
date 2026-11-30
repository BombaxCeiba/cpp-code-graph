/**
 * @module cg.cli.hook.impact
 *
 * @brief 钩子家族的影响面：符号的上游影响面（进程内直连查询）与消费者的排序、
 *        描述。
 */
export module cg.cli.hook.impact;

import std;
import cg.db.schema;
import cg.db.query.lookup;
import cg.graph.traverse.model;
import cg.graph.traverse.queries;
import cg.cli.parse.opts;
import cg.cli.hook.text;
import cg.cli.hook.childproc;
import cg.cli.hook.symbol;

export namespace cg::cli
{
    namespace detail
    {
        /** @brief 符号级影响面的注入所需字段。 */
        struct ImpactInfo
        {
            bool ok = false;
            // 是否真的派生过 impact 查询。false 表示因预算/背景更新未查询，
            // 与"查询了但解析失败"必须区分：前者不能写成"无法精确解析"。
            bool attempted = false;
            // 失败原因：子进程失败 / 目标无法解析（歧义）/ 名字落到别的重载。
            std::string  reason;
            std::int64_t impacted = 0;
            std::int64_t direct = 0;
            std::int64_t transitive = 0;
            std::int64_t fan_in = 0;
            bool         truncated = false;
            std::int64_t family_size = 1;
            // 延迟收敛：impact JSON 顶层的 dispatchStaleFiles（派发数据滞
            // 后文件数；0 = 已收敛）。>0 时虚派发计数是编辑前事实，注入必须
            // 标注（注入路径绝不静默吃旧派发数据）。
            std::int64_t            dispatch_stale = 0;
            std::vector<FileSymbol> direct_symbols;
        };

        /** @brief 按直接消费者计的风险阶梯（与引擎的 score 公式同阈值）。
         * 权重 3 与三档阈值 120/30/8 由单一实验语料的实测分布反推而来，
         * 写死为默认档位。 */
        [[nodiscard]]
        auto direct_risk_name(std::int64_t direct, std::int64_t fan_in)
            -> std::string_view
        {
            if (direct == 0)
            {
                return "无";
            }
            const std::int64_t score = 3 * direct + fan_in;
            if (score > 120)
            {
                return "CRITICAL";
            }
            if (score > 30)
            {
                return "HIGH";
            }
            if (score > 8)
            {
                return "MEDIUM";
            }
            return "LOW";
        }

        /**
         * @brief impact 目标的唯一解析（与 cli.commands resolve_unique_target
         * 的 判据逐字一致）。
         *
         * @internal 去掉的是 CLI 的错误打印与建议——那是旧子进程的 stdout，钩子
         * 从未见过（错误 JSON 无 target 字段，旧解析路径落进“目标无法解析”文
         * 案）。层 1 精确子集恰一即用、多个即歧义；其余层唯一命中才用。
         */
        [[nodiscard]]
        auto resolve_impact_target(
            const cg::db::FindResult& found,
            std::string_view          name) -> std::optional<cg::db::SymbolRow>
        {
            if (found.tier == 0)
            {
                return std::nullopt;
            }
            if (found.tier == 1)
            {
                std::vector<cg::db::SymbolRow> exact;
                for (const cg::db::SymbolRow& m : found.matches)
                {
                    if (m.name == name || m.qualified_name == name
                        || m.unique_key == name)
                    {
                        exact.push_back(m);
                    }
                }
                if (exact.size() > 1)
                {
                    return std::nullopt;
                }
                if (exact.size() == 1)
                {
                    return exact.front();
                }
            }
            if (found.matches.size() > 1)
            {
                return std::nullopt;
            }
            return found.matches.front();
        }

        /** @brief impact 查询让位时的结论（已尝试、超时语义）。 */
        [[nodiscard]]
        auto impact_gave_up() -> ImpactInfo
        {
            ImpactInfo failed;
            failed.attempted = true;
            failed.reason = "impact 查询超时";
            return failed;
        }

        /**
         * @brief 对定位到的符号算上游影响面（深度 3，只列直接层）——进程内直连。
         *
         * @internal 与旧 `ccg impact --file --kind --direction up --depth 3
         * --json` 子进程的语义逐字对齐：限定名 + 文件过滤 + kind
         * 过滤做唯一目标解析， 目标 uid
         * 必须与查询到的一致（不一致说明名字解析落到了别的重载上，
         * 宁可不报也不报错人）；merge_family=false 对应旧 `--no-merge`——虚方法
         * 的默认视图会把整个覆盖族的调用方并进来，但纯注释编辑问的是本符号
         * 自身的影响面。计数字段与 byDepth 深度 1 消费者的取值同 impact_json 的
         * 写出口径；truncated 恒 false——旧 JSON 的 truncated 是 --top
         * 截断标志， 钩子从不传 --top。查询抛出（忙/损坏）按旧“超时”文案让位。
         */
        [[nodiscard]]
        auto symbol_impact(
            HookQueryDb&              db,
            const FileSymbol&         symbol,
            bool                      merge_family = true,
            std::chrono::milliseconds margin = HOOK_IMPACT_TIMEOUT)
            -> ImpactInfo
        {
            // 计算前的最后一道闸：调用方通常已经算过余量，这里再确认一次，
            // 任何路径都不能在截止之后才动手。attempted=false 让注入如实写
            // "未查询"而不是"无法精确解析"。
            if (hook_deadline_reached(margin))
            {
                return ImpactInfo{};
            }
            if (!db.alive)
            {
                return impact_gave_up();
            }
            try
            {
                cg::db::SymbolFilter filter;
                filter.file_substring = symbol.file;
                filter.kind = parse_kind(symbol.kind);
                const cg::db::FindResult found = cg::db::find_symbols(
                    *db.store,
                    symbol.qualified_name,
                    filter,
                    /*merge_lower_tiers=*/false);
                const auto target =
                    resolve_impact_target(found, symbol.qualified_name);
                if (!target.has_value())
                {
                    ImpactInfo failed;
                    failed.attempted = true;
                    failed.reason = "目标无法解析：同名重载/歧义";
                    return failed;
                }
                if (target->id != symbol.uid)
                {
                    ImpactInfo failed;
                    failed.attempted = true;
                    failed.reason = "名字解析到其它重载：uid 不一致";
                    return failed;
                }
                const cg::graph::ImpactResult result = cg::graph::impact(
                    *db.store,
                    target->id,
                    cg::graph::Direction::Up,
                    /*depth=*/3,
                    merge_family,
                    cg::graph::DispatchMode::Precise);
                ImpactInfo out;
                out.attempted = true;
                out.ok = true;
                out.impacted = result.impacted;
                out.direct = result.direct;
                out.transitive = result.transitive;
                out.fan_in = result.fan_in;
                out.truncated = false;
                out.family_size = 1;
                if (result.family.size() > 1)
                {
                    // 旧 JSON 的 family 数组只收可物化成员；同口径计数。
                    std::int64_t family = 0;
                    for (const cg::db::SymId member : result.family)
                    {
                        if (cg::db::get_symbol(*db.store, member).has_value())
                        {
                            ++family;
                        }
                    }
                    out.family_size = family;
                }
                out.dispatch_stale = result.dispatch_stale_files;
                for (const cg::graph::ImpactLevel& level : result.by_depth)
                {
                    if (level.depth != 1)
                    {
                        continue;
                    }
                    for (const cg::db::SymId id : level.ids)
                    {
                        if (const auto row = cg::db::get_symbol(*db.store, id))
                        {
                            out.direct_symbols.push_back(file_symbol_of(*row));
                        }
                    }
                }
                return out;
            }
            catch (const std::exception&)
            {
                db.alive = false;
                return impact_gave_up();
            }
        }

        /** @brief 直接消费者的相关性分层：同文件 > 项目源码 > 测试 >
         * 框架/生成物。 */
        [[nodiscard]]
        auto consumer_rank(const FileSymbol& s, const std::string& edited_file)
            -> int
        {
            if (path_compare_key(s.file) == path_compare_key(edited_file))
            {
                return 0;
            }
            const std::string key = path_compare_key(s.file);
            if (key.find("gtest") != std::string::npos
                || key.find("googletest") != std::string::npos
                || key.find("3rdparty") != std::string::npos
                || key.find("_autogen") != std::string::npos)
            {
                return 3;
            }
            if (key.find("/tests/") != std::string::npos
                || key.find("test.") != std::string::npos
                || key.find("_test.") != std::string::npos)
            {
                return 2;
            }
            return 1;
        }

        /**
         * @brief 把 gtest 宏展开出的夹具名还原成可读的“套件::用例”。
         *
         * @internal TEST(Suite, Name) 展开为 `Suite_Name_Test::TestBody`。这类
         * 限定名的识别信息全在前缀，`clip_qualified` 保留尾部的策略会把同一
         * 夹具下的所有用例都折叠成 `…::TestBody`，多个消费者因此无法区分。
         */
        [[nodiscard]]
        auto readable_symbol_name(std::string_view name) -> std::string
        {
            static constexpr std::string_view TEST_BODY = "::TestBody";
            if (name.size() <= TEST_BODY.size() || !name.ends_with(TEST_BODY))
            {
                return std::string{name};
            }
            std::string_view stem =
                name.substr(0, name.size() - TEST_BODY.size());
            if (!stem.ends_with("_Test"))
            {
                return std::string{name};
            }
            stem.remove_suffix(5);
            // Suite_TestName；套件名本身以 _Test 结尾，故以最右的 "_Test_"
            // 为界。
            const std::size_t boundary = stem.rfind("_Test_");
            if (boundary != std::string_view::npos
                && boundary + 6 < stem.size())
            {
                return std::format(
                    "{}::{}",
                    stem.substr(0, boundary + 5),
                    stem.substr(boundary + 6));
            }
            // TEST(Suite, Name) 的套件名只有 "Test" 结尾而没有下划线（例如
            // MyGraphE2ETest）：展开名里只会出现 "Test_" 这个分界。分界必须
            // 不在开头，避免把套件名本身为 "Test_*" 的少数情况拆错。
            const std::size_t loose = stem.rfind("Test_");
            if (loose != std::string_view::npos && loose > 0
                && loose + 5 < stem.size())
            {
                return std::format(
                    "{}::{}",
                    stem.substr(0, loose + 4),
                    stem.substr(loose + 5));
            }
            return std::string{stem};
        }

        /**
         * @brief 注入里的符号名裁剪：gtest
         * 展开名保留套件前缀，其它按限定名折叠。
         *
         * @internal `readable_symbol_name` 还原出的 `Suite::Case` 里，套件名与
         * 用例名共同承担识别作用；`clip_qualified` 的"尾部更重要"规则会把
         * 套件整段折掉（`…::Case`），同一套件下的消费者于是又无法区分。
         * 普通限定名继续沿用尾部优先。
         */
        [[nodiscard]]
        auto clip_display_symbol(std::string_view name, std::size_t max)
            -> std::string
        {
            const std::string readable = readable_symbol_name(name);
            if (readable != name)
            {
                // 套件名与用例名都要保留：只留头部会把同一夹具下的用例
                // 折叠成同一个前缀。
                return clip_middle(readable, max);
            }
            return clip_qualified(readable, max);
        }

        /** @brief 注入里的一条消费者：限定名 + 定义位置。 */
        [[nodiscard]]
        auto describe_symbol(const FileSymbol& s) -> std::string
        {
            const std::string_view full =
                s.qualified_name.empty() ? std::string_view{s.name}
                                         : std::string_view{s.qualified_name};
            std::string out = clip_display_symbol(full, 96);
            if (s.file.empty() || s.line <= 0)
            {
                return out;
            }
            out += std::format(
                "（定义于 {}:{}）",
                clip(basename_of(s.file), 56),
                s.line);
            return out;
        }

        /**
         * @brief 就地按相关性排序消费者（注入与摘要两条呈现路径共用）。
         *
         * @internal 键序两级：先 consumer_rank 升序（同文件 > 项目源码 >
         *           测试 > 框架/生成物），平手再按限定名字典序。PostToolUse
         *           注入与摘要积压必须同口径，否则同一批消费者在两条路径
         *           的先后互相矛盾，故收在此单点。
         */
        void sort_consumers(
            std::vector<FileSymbol>& consumers,
            const std::string&       edited_file)
        {
            std::ranges::sort(
                consumers,
                [&](const FileSymbol& a, const FileSymbol& b)
                {
                    const int ra = consumer_rank(a, edited_file);
                    const int rb = consumer_rank(b, edited_file);
                    if (ra != rb)
                    {
                        return ra < rb;
                    }
                    return a.qualified_name < b.qualified_name;
                });
        }

        /** @brief 按相关性排序后把最相关的前 max_shown 个消费者追加到注入行。
         */
        void append_consumers(
            std::string&            line,
            std::vector<FileSymbol> consumers,
            const std::string&      edited_file,
            std::size_t             max_shown,
            std::string_view        prefix = "；最相关: ")
        {
            sort_consumers(consumers, edited_file);
            line += prefix;
            std::size_t              shown = 0;
            std::vector<std::string> seen;
            for (const FileSymbol& consumer : consumers)
            {
                if (std::ranges::find(seen, consumer.qualified_name)
                    != seen.end())
                {
                    continue;
                }
                seen.push_back(consumer.qualified_name);
                if (shown != 0)
                {
                    line += "、";
                }
                line += describe_symbol(consumer);
                if (++shown >= max_shown)
                {
                    break;
                }
            }
        }
    } // namespace detail
} // namespace cg::cli
