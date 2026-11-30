/**
 * @module cg.cli.hook.inject
 *
 * @brief 钩子家族的注入文本渲染：五行模板、候选清单、多词清单，
 *        连同注入预算常量、环境开关与 UTF-8 原语。
 *
 * @internal 渲染结果的行序与措辞是逐字节契约，改动前先看各渲染函数的说明。
 */
export module cg.cli.hook.inject;

import std;
import cg.util;
import cg.cli.render.disclose;
import cg.cli.hook.lookup;

namespace
{
    /**
     * @brief 让 std::format 一族在本单元的第一次实例化落在这段常量的初始化上。
     *
     * @internal clang 23.1.5 配 libc++ 时，本单元去掉这段常量，前端就在实例化
     *           std::format 一族的格式串检查模板（basic_format_string 的
     *           构造函数与 __handles_）时访问违例：崩在渲染调用者的函数体里
     *           第一次调用 std::format 的位置，发布配置下重编三次结果相同；
     *           带上这段常量重编两次都通过。哪些单元会触发，规律没有查清，
     *           这里只记实测到的事实。
     *
     *           这段常量抢在一切使用之前，把 std::format 一族在本单元的
     *           第一次实例化固定成一次最简单的直接使用。升级 clang 之后可以
     *           去掉试编，不崩就删。
     */
    [[maybe_unused]]
    inline const std::string FORMAT_WARMUP_TEXT =
        std::format("{} {} {} {} {}", "a", std::string("b"), 1, 2.5, 'c');
} // namespace

export namespace cg::cli
{
    namespace detail
    {
        // ------------------------------------------------- Grep
        // 期注入 -- 注入规格（已锁定）：注入格式为
        // 五行口径： 身份行（限定名 + 参数表 + 种类 + 父链）/ 定义坐标 /
        // 同名消歧 top3 / 调用者 top3（零调用者走措辞
        // v2，后缀按同名可调用数分支）/ 派发置信
        // 分档。有值才注入（无命中零输出），文本预算 1400 字节（超预算走规格
        // 的四级降级梯）。渲染器是纯函数：事实结构与字节锁测试共用同一入口。
        //
        // 目标选择（已定稿）：把剥装饰后的 pattern 当选择器在符号表
        // 上执行——唯一命中（裸名恰一个 / 限定链唯一）才定调五行；多命中（裸
        // 名撞多个同名、重载族）信息不足，注入候选清单（对照评测显示清单式
        // 提示优于错定调，也优于无注入）；零命中静默；交替 | 是
        // 多意图探索不定调；Grep 带 path 时先按定义位置预筛候选（可能把多命
        // 中塌缩成唯一 → 转五行）。

        /** @brief 注入文本的字节预算（规格 budget_bytes；降级梯的判定线）。 */
        inline constexpr std::size_t PTU_INJECTION_BUDGET = 1400;

        /** @brief 注入文本是否已超预算（降级梯各档的公共判据）。 */
        [[nodiscard]]
        auto over_injection_budget(std::string_view text) -> bool
        {
            return text.size() > PTU_INJECTION_BUDGET;
        }

        /** @brief 交替拆分与多 pattern 合并的分支数上限（超限整体静默）。 */
        inline constexpr std::size_t PTU_ALTERNATION_MAX_BRANCHES = 8;

        /** @brief 列名上限：合计命中不超过它时列清单，超过时只报披露
         *         （多词路径报计数披露行，受限正则路径报分级信封）。 */
        inline constexpr std::size_t PTU_LOOKUP_HITS_MAX = 5;

        /** @brief 受限正则路径接受的 pattern 字节长度上限（长度护栏）。 */
        inline constexpr std::size_t PTU_REGEX_PATTERN_MAX = 64;

        /** @brief 受限正则路径（CCG_PRETOOLUSE_REGEX）的内部默认开关值。
         *
         * 环境变量未设置或取值不是 "1"/"0" 时回落到这里。定版为启用：
         * 正则路径开启与关闭的两组对照验证均无回归——命中
         * 质量、影响分、真值、噪声四个子项上均无塌陷，正则全表扫描
         * 实测延迟也远低于截止余量，故默认放行；需要保守行为的环境
         * 仍可用 "0" 显式关闭。
         */
        inline constexpr bool PTU_REGEX_DEFAULT_ENABLED = true;

        /** @brief 受限正则路径第二层（CCG_PRETOOLUSE_REGEX_PARTIAL）的
         *         内部默认开关值。
         *
         * 环境变量未设置或取值不是 "1"/"0" 时回落到这里。默认启用：第
         * 二层只在第一层零命中后付费，并由空串试探闸、步数上限与截止
         * 探针三重限流；需要回到单层行为的环境可用 "0" 显式关闭。
         */
        inline constexpr bool PTU_REGEX_PARTIAL_DEFAULT_ENABLED = true;

        /**
         * @brief PreToolUse 受限正则路径的运行期开关（环境变量
         *        CCG_PRETOOLUSE_REGEX）。
         *
         * 取值 "1" 启用、"0" 禁用；未设置或任何其它值（含空串、垃圾值）
         * 回落内部默认 PTU_REGEX_DEFAULT_ENABLED。解析在首次调用时完成并
         * 经函数局部 static 固化（C++ magic static，线程安全）——钩子每个
         * 工具事件新起一个进程，但单事件内该判定出现在判定树的多个分支
         * 上，首次之后的重复调用必须是纯内存读、零系统调用。开关只闸正
         * 则路径；交替拆分与多 pattern 并查不经此开关。
         */
        [[nodiscard]]
        auto pretooluse_regex_enabled() -> bool
        {
            static const bool ENABLED = lookup::env_switch_enabled(
                "CCG_PRETOOLUSE_REGEX",
                PTU_REGEX_DEFAULT_ENABLED);
            return ENABLED;
        }

        /**
         * @brief 受限正则路径第二层（部分匹配）的运行期开关（环境变量
         *        CCG_PRETOOLUSE_REGEX_PARTIAL）。
         *
         * 取值与缓存方式同 pretooluse_regex_enabled。只在受限正则路径
         * 第一层零命中处起作用，决定是否做第二层的部分匹配重扫；关掉
         * 即回到只做全匹配的单层行为。它不闸正则路径本身——那条由
         * CCG_PRETOOLUSE_REGEX 管。
         */
        [[nodiscard]]
        auto pretooluse_regex_partial_enabled() -> bool
        {
            static const bool ENABLED = lookup::env_switch_enabled(
                "CCG_PRETOOLUSE_REGEX_PARTIAL",
                PTU_REGEX_PARTIAL_DEFAULT_ENABLED);
            return ENABLED;
        }

        /**
         * @brief UTF-8 码点数（预算与 Python 侧字符数口径对齐时使用）。
         */
        [[nodiscard]]
        auto utf8_length(std::string_view text) -> std::size_t
        {
            std::size_t n = 0;
            for (std::size_t i = 0; i < text.size();)
            {
                i += cg::util::utf8_seq_len(text[i]);
                ++n;
            }
            return n;
        }

        /**
         * @brief 保留前 `max_chars` 个码点的字节前缀（不切断多字节序列）。
         */
        [[nodiscard]]
        auto utf8_prefix(std::string_view text, std::size_t max_chars)
            -> std::string_view
        {
            std::size_t n = 0;
            std::size_t bytes = 0;
            for (std::size_t i = 0; i < text.size() && n < max_chars;)
            {
                const std::size_t len = cg::util::utf8_seq_len(text[i]);
                if (i + len > text.size())
                {
                    break; // 尾部残缺序列：停在其起点
                }
                i += len;
                bytes = i;
                ++n;
            }
            return text.substr(0, bytes);
        }

        /** @brief 六类 ASCII 空白（空格/制表/换行/回车/换页/纵表）。 */
        [[nodiscard]]
        auto is_ascii_space(char c) -> bool
        {
            return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'
                   || c == '\v';
        }

        /** @brief 整串是否全为 ASCII 空白（空串视为全空白）。 */
        [[nodiscard]]
        auto all_spaces(std::string_view s) -> bool
        {
            return std::ranges::all_of(
                s,
                [](char c) { return is_ascii_space(c); });
        }

        /**
         * @brief 规格的 shorten：去首尾空白，超长截到 limit-1 码点再加省略号。
         */
        [[nodiscard]]
        auto shorten_cp(std::string_view text, std::size_t limit) -> std::string
        {
            while (!text.empty() && is_ascii_space(text.front()))
            {
                text.remove_prefix(1);
            }
            while (!text.empty() && is_ascii_space(text.back()))
            {
                text.remove_suffix(1);
            }
            if (utf8_length(text) <= limit)
            {
                return std::string{text};
            }
            return std::string{utf8_prefix(text, limit - 1)} + "…";
        }

        /**
         * @brief 限定名尾部 `keep` 段（规格的 short_qual；段数不足时原样）。
         */
        [[nodiscard]]
        auto short_qual(std::string_view qname, std::size_t keep) -> std::string
        {
            const std::vector<std::string_view> segs =
                cg::util::split_qualified(qname);
            if (segs.size() <= keep)
            {
                return std::string{qname};
            }
            return cg::util::join(
                std::span<const std::string_view>{segs}.last(keep),
                "::");
        }

        /** @brief 渲染事实：同名消歧行的一个他者（已按展示序排好）。 */
        struct InjectionSameName
        {
            std::string qualified;
            std::string rel_file;
            int         line = 0;
        };

        /** @brief 渲染事实：一个调用者（occ 已聚合，first_* 已是最高频站点）。
         */
        struct InjectionCaller
        {
            std::string  qualified;
            std::string  first_rel_file;
            int          first_line = 0;
            std::int64_t occ = 0;
        };

        /** @brief 渲染事实：一个派发实现候选（display_source 为目标限定名或原始
         *         key 文本；loc 为 "rel:line" 或 "?"；confidence 原样字符串）。
         */
        struct InjectionCandidate
        {
            std::string display_source;
            std::string loc;
            std::string confidence;
            std::string reason;
            int         rank = 1;
        };

        /** @brief 渲染事实：派发档（候选已按置信降序稳定排好）。 */
        struct InjectionDispatch
        {
            bool                            present = false;
            int                             sites = 0;
            int                             resolved = 0;
            std::vector<InjectionCandidate> candidates;
        };

        /** @brief 五行注入渲染的全部事实（收集与渲染解耦，测试直喂本结构）。 */
        struct InjectionFacts
        {
            std::string                    name;
            std::string                    kind;
            std::string                    qualified;
            std::string                    parent;
            std::vector<std::string>       params;
            std::string                    rel_file;
            int                            line = 0;
            int                            col = 0;
            std::size_t                    same_name_callable = 0;
            std::vector<InjectionSameName> same_name_others; // 已截前 6、已排序
            std::vector<InjectionCaller>   callers;          // 已截前 3、已排序
            // 调用者总数（截断前；>3 时渲染尾注指向 ccg callers 全量命令）。
            std::size_t       callers_total = 0;
            InjectionDispatch dispatch;
        };

        /** @brief 清单模式的一个候选（refs = 调用边 occ 之和）。 */
        struct InjectionListEntry
        {
            std::string  qualified;
            std::string  kind;
            std::int64_t refs = 0;
            std::string  rel_file;
            int          line = 0;
        };

        /** @brief 候选清单的事实：entries 为全部可调用同名者，已按 refs 降序。
         */
        struct CandidateListFacts
        {
            std::string                     name;
            std::vector<InjectionListEntry> entries; // 已排序（渲染不再动序）
        };

        /** @brief 置信档位次（规格 CONF_RANK：high>medium>low，其余按 low）。
         */
        [[nodiscard]]
        auto confidence_rank(std::string_view confidence) -> int
        {
            if (confidence == "high")
            {
                return 3;
            }
            if (confidence == "medium")
            {
                return 2;
            }
            return 1;
        }

        /** @brief 参数表：前 4 个各截 24 码点、逗号紧连；空为 void。 */
        [[nodiscard]]
        auto render_params(const std::vector<std::string>& params)
            -> std::string
        {
            std::string       out;
            const std::size_t take = std::min<std::size_t>(params.size(), 4);
            for (std::size_t i = 0; i < take; ++i)
            {
                if (!out.empty())
                {
                    out += ",";
                }
                out += shorten_cp(params[i], 24);
            }
            return out.empty() ? std::string{"void"} : out;
        }

        /** @brief 以 "; " 连接（消歧/调用者列表的分隔口径）。 */
        [[nodiscard]]
        auto join_semicolon(const std::vector<std::string>& parts)
            -> std::string
        {
            std::string out;
            for (const std::string& p : parts)
            {
                if (!out.empty())
                {
                    out += "; ";
                }
                out += p;
            }
            return out;
        }

        /** @brief 调用者条目：short2 (rel:line[, xN])；N 封顶 999。 */
        [[nodiscard]]
        auto render_caller(const InjectionCaller& caller) -> std::string
        {
            const std::string tail =
                caller.occ > 1 ? std::format(
                                     ", x{}",
                                     std::min<std::int64_t>(caller.occ, 999))
                               : std::string{};
            return std::format(
                "{} ({}:{}{})",
                short_qual(caller.qualified, 2),
                caller.first_rel_file,
                caller.first_line,
                tail);
        }

        /**
         * @brief 注入五行渲染（规格逐字模板；超预算时走降级梯）。
         *
         * @internal 行序与措辞与已锁定的注入规格逐字节一致；降级梯四
         * 步（换短名 → 删 "(+N more)" 尾注 → 从最后一个 ';' 截为 " …)" → 硬截
         * 加截断标记）也按规格顺序实现。
         */
        [[nodiscard]]
        auto render_injection_v71(const InjectionFacts& f) -> std::string
        {
            std::vector<std::string> lines;
            // 第 1 行：身份（限定名 + 参数表 + 种类 [+ of 父链]）。
            lines.push_back(
                std::format(
                    "[ccg] {}({}) — {}{}",
                    f.qualified,
                    render_params(f.params),
                    f.kind,
                    f.parent.empty() ? std::string{}
                                     : std::format(" of {}", f.parent)));
            // 第 2 行：定义坐标。
            lines.push_back(
                std::format("[ccg] def: {}:{}:{}", f.rel_file, f.line, f.col));
            // 第 3 行：同名消歧（无他者则整行省略）。
            if (!f.same_name_others.empty())
            {
                std::vector<std::string> shown;
                const std::size_t        keep =
                    std::min<std::size_t>(f.same_name_others.size(), 3);
                for (std::size_t i = 0; i < keep; ++i)
                {
                    const InjectionSameName& o = f.same_name_others[i];
                    shown.push_back(
                        std::format(
                            "{} @{}:{}",
                            short_qual(o.qualified, 3),
                            o.rel_file,
                            o.line));
                }
                const std::int64_t extra =
                    static_cast<std::int64_t>(f.same_name_others.size())
                    - static_cast<std::int64_t>(keep);
                std::string tail = extra > 0 ? std::format(" (+{} more)", extra)
                                             : std::string{};
                lines.push_back(
                    std::format(
                        "[ccg] same-name({}): {}{} — hits at those coords "
                        "belong to other symbols, not this one",
                        f.same_name_callable,
                        join_semicolon(shown),
                        tail));
            }
            // 第 4 行：调用者 top3（空则零调用者措辞 v2，后缀按同名可调用数）。
            if (!f.callers.empty())
            {
                std::vector<std::string> shown;
                for (const InjectionCaller& c : f.callers)
                {
                    shown.push_back(render_caller(c));
                }
                std::string line = std::format(
                    "[ccg] callers(top3): {}",
                    join_semicolon(shown));
                // 截断处补全量命令尾注：模型在"找谁调用 X"时不易想起
                // callers 命令，尾注直接给出拿全表的一条命令。
                if (f.callers_total > f.callers.size())
                {
                    line += std::format(" — all: ccg callers {}", f.name);
                }
                lines.push_back(std::move(line));
            }
            else
            {
                std::string line =
                    "[ccg] callers(top3): 0 edges in call graph for this exact "
                    "symbol; answer with no callers for it";
                if (f.same_name_callable > 0)
                {
                    line += std::format(
                        ". Grep call-shape rows like x->{}(...) or y.{}(...) "
                        "invoke the {} other same-name symbols' impls (see "
                        "same-name line), not this one",
                        f.name,
                        f.name,
                        f.same_name_callable);
                }
                else
                {
                    line = std::format(
                        "{}. Grep hits are only this symbol's own definition/"
                        "declaration lines — a header declaration is not a "
                        "call site",
                        line);
                }
                lines.push_back(std::move(line));
            }
            // 第 5 行：派发分档（无虚站点则 direct-only 一句）。
            if (!f.dispatch.present)
            {
                lines.push_back("[ccg] dispatch: none (direct calls only)");
            }
            else
            {
                // 直方图按候选列表的首见顺序（列表已按置信降序稳定排好）。
                std::vector<std::pair<std::string, std::size_t>> tiers;
                for (const InjectionCandidate& c : f.dispatch.candidates)
                {
                    const auto it = std::ranges::find_if(
                        tiers,
                        [&](const auto& t) { return t.first == c.confidence; });
                    if (it != tiers.end())
                    {
                        ++it->second;
                    }
                    else
                    {
                        tiers.emplace_back(c.confidence, 1);
                    }
                }
                std::string tier_str;
                for (const auto& [conf, n] : tiers)
                {
                    if (!tier_str.empty())
                    {
                        tier_str += ", ";
                    }
                    tier_str += std::format("{} x{}", conf, n);
                }
                std::string top;
                if (!f.dispatch.candidates.empty())
                {
                    const InjectionCandidate& c = f.dispatch.candidates.front();
                    top = std::format(
                        "; top: {} [{}] ({}) @{}",
                        short_qual(c.display_source, 2),
                        c.confidence,
                        shorten_cp(c.reason, 24),
                        c.loc);
                }
                std::string family_note;
                // 家族>1 时尾注全量命令（家族枚举的正解是
                // query，注入不指路时用户会被泛点名带偏去跑 impact
                // 向上视图）。
                if (f.dispatch.candidates.size() > 1)
                {
                    family_note =
                        std::format(" — family list: ccg query {}", f.name);
                }
                lines.push_back(
                    std::format(
                        "[ccg] dispatch: {} virtual sites, {} resolved; {} "
                        "impl candidates by confidence [{}]{}{}",
                        f.dispatch.sites,
                        f.dispatch.resolved,
                        f.dispatch.candidates.size(),
                        tier_str,
                        top,
                        family_note));
            }
            std::string text;
            for (std::size_t i = 0; i < lines.size(); ++i)
            {
                if (i > 0)
                {
                    text += "\n";
                }
                text += lines[i];
            }
            // 降级梯（正常事实不会触发；保留以兑现规格的预算承诺）。
            if (over_injection_budget(text))
            {
                // 1) 全限定名换两段短名（全文替换）。
                const std::string full =
                    f.qualified.empty() ? f.name : f.qualified;
                const std::string short_name = short_qual(full, 2);
                if (full != short_name)
                {
                    std::string replaced;
                    std::size_t at = 0;
                    while (true)
                    {
                        const std::size_t hit = text.find(full, at);
                        if (hit == std::string::npos)
                        {
                            replaced.append(text, at, std::string::npos);
                            break;
                        }
                        replaced.append(text, at, hit - at);
                        replaced += short_name;
                        at = hit + full.size();
                    }
                    text = std::move(replaced);
                }
            }
            while (over_injection_budget(text)
                   && text.find(" (+") != std::string::npos)
            {
                // 2) 删除首个 "(+N more)" 尾注（从 " (+" 到其后首个 ')'）。
                const std::size_t cut = text.find(" (+");
                const std::size_t end = text.find(')', cut);
                if (end == std::string::npos)
                {
                    break;
                }
                text.erase(cut, end - cut + 1);
            }
            while (over_injection_budget(text)
                   && text.find(';') != std::string::npos)
            {
                // 3) 最后一个 ';' 起截为 " …)"。
                const std::size_t cut = text.rfind(';');
                text = text.substr(0, cut) + " …)";
            }
            if (over_injection_budget(text))
            {
                // 4) 字节硬截加截断标记。
                text = fuse_to_budget(std::move(text), PTU_INJECTION_BUDGET);
            }
            return text;
        }

        /**
         * @brief 路径过滤串归一化：分隔符统一正斜杠 + 小写 + 去尾斜杠。
         *
         * @internal "core/" 与 "core"、"core\\" 同形——尾斜杠若不去，路径预筛的
         *           锚定匹配（等于 / 前缀 / 后缀）三形态全落空而整筛成空
         *           = 静默，与用户收窄意图相反。库内路径无尾斜杠，过滤串与
         *           被比路径两侧同过此函数等价。
         */
        [[nodiscard]]
        inline auto norm_path_filter(std::string s) -> std::string
        {
            s = cg::util::ascii_lower(s);
            std::ranges::replace(s, '\\', '/');
            while (s.ends_with('/'))
            {
                s.pop_back();
            }
            return s;
        }

        /**
         * @brief 候选清单文本（多命中形态）。
         *
         * @internal 结构：
         * 首行 "matches N same-name symbols (no dominant one)"；候选行按 refs
         * 降序最多 5 个，尾注 " (+M more)" 挂在最后一个候选行上；末行教收敛
         * 动作（限定名 / 路径过滤，示例名取头部候选的限定名）。
         */
        [[nodiscard]]
        auto build_candidate_list_text(
            const CandidateListFacts& f,
            std::size_t               count) -> std::string
        {
            std::vector<std::string> lines;
            lines.push_back(
                std::format(
                    "[ccg] \"{}\" matches {} same-name symbols (no dominant "
                    "one) — candidates by references:",
                    f.name,
                    f.entries.size()));
            for (std::size_t i = 0; i < count; ++i)
            {
                const InjectionListEntry& e = f.entries[i];
                std::string               line = std::format(
                    "[ccg] - {} — {}, {} refs @{}:{}",
                    e.qualified,
                    e.kind,
                    e.refs,
                    e.rel_file,
                    e.line);
                if (i + 1 == count && f.entries.size() > count)
                {
                    line +=
                        std::format("  (+{} more)", f.entries.size() - count);
                }
                lines.push_back(std::move(line));
            }
            lines.push_back(
                std::format(
                    "[ccg] re-grep with a qualified name (e.g. {}) or a path "
                    "filter to pin one symbol",
                    f.entries.empty() ? f.name : f.entries.front().qualified));
            // 一发全量提示：同名符号靠换 pattern 硬拼代价高，而 query
            // 一条命令即得全表——此行只点名这条确定正确的命令。
            lines.push_back(
                std::format(
                    "[ccg] full same-name list in one shot: ccg query {}",
                    f.name));
            std::string text;
            for (std::size_t i = 0; i < lines.size(); ++i)
            {
                if (i > 0)
                {
                    text += "\n";
                }
                text += lines[i];
            }
            return text;
        }

        /**
         * @brief 候选清单渲染（多命中形态）。
         *
         * @internal 预算沿用 1400B：超限时从尾部裁候选行（尾注计数随之
         * 增大），首行与末行永不裁。
         */
        [[nodiscard]]
        auto render_candidate_list(const CandidateListFacts& f) -> std::string
        {
            const std::size_t shown_max = 5;
            std::size_t       shown = std::min(f.entries.size(), shown_max);
            std::string       text = build_candidate_list_text(f, shown);
            while (text.size() > PTU_INJECTION_BUDGET && shown > 1)
            {
                --shown;
                text = build_candidate_list_text(f, shown);
            }
            return text;
        }

        /** @brief 多词清单的一个符号条目（term 序 + 现行清单条目域）。 */
        struct MultiLookupEntry
        {
            std::string  term;      ///< 命中该符号的有效分支 ident / 命中名
            std::string  qualified; ///< 限定名（qualified_of 口径）
            std::string  kind;      ///< 种类名（name_of 口径）
            std::int64_t refs = 0;  ///< calls 边 occ 之和（非可调用 0）
            std::string  rel_file;  ///< 展示相对路径（display_path 口径）
            int          line = 0;
        };

        /** @brief term 在首见次序表中的位次。 */
        [[nodiscard]]
        auto term_rank_in(
            const std::vector<std::string_view>& term_order,
            std::string_view                     term) -> std::size_t
        {
            return static_cast<std::size_t>(
                std::ranges::find(term_order, term) - term_order.begin());
        }

        /** @brief 多词条目排序：term 首见序优先，term 内 refs 降序，再
         *        路径/行号升序。 */
        [[nodiscard]]
        auto multi_entry_before(
            const std::vector<std::string_view>& term_order,
            const MultiLookupEntry&              a,
            const MultiLookupEntry&              b) -> bool
        {
            const std::size_t ra = term_rank_in(term_order, a.term);
            const std::size_t rb = term_rank_in(term_order, b.term);
            if (ra != rb)
            {
                return ra < rb;
            }
            if (a.refs != b.refs)
            {
                return a.refs > b.refs;
            }
            if (a.rel_file != b.rel_file)
            {
                return a.rel_file < b.rel_file;
            }
            return a.line < b.line;
        }

        /** @brief 按显示条数构建多词清单文本（首行模式披露 + 条目 + 收尾行）。
         */
        [[nodiscard]]
        auto multi_lookup_text(
            const std::vector<MultiLookupEntry>& sorted,
            std::string_view                     pattern_disp,
            std::string_view                     terms_note,
            std::size_t                          count) -> std::string
        {
            std::vector<std::string> lines;
            lines.push_back(
                std::format(
                    "[ccg] \"{}\" matched {} symbols across {} — candidates "
                    "by references:",
                    pattern_disp,
                    sorted.size(),
                    terms_note));
            for (std::size_t i = 0; i < count; ++i)
            {
                const MultiLookupEntry& e = sorted[i];
                std::string             line = std::format(
                    "[ccg] - {} — {}, {} refs @{}:{}",
                    display_clip(e.qualified, 96),
                    e.kind,
                    e.refs,
                    display_clip(e.rel_file, 64),
                    e.line);
                if (i + 1 == count && sorted.size() > count)
                {
                    line += std::format("  (+{} more)", sorted.size() - count);
                }
                lines.push_back(std::move(line));
            }
            lines.push_back("[ccg] re-grep with one term to pin its facts");
            std::string text;
            for (std::size_t i = 0; i < lines.size(); ++i)
            {
                if (i > 0)
                {
                    text += "\n";
                }
                text += lines[i];
            }
            return text;
        }

        /**
         * @brief 多词候选清单渲染（交替分支 / 多 pattern / 正则多名共用）。
         *
         * 首行披露模式原文与合计命中数；条目按 term 出现顺序优先、term 内
         * refs 降序（并列走路径/行号升序，与现行清单排序口径一致）；末行
         * 教收敛动作（单分支重查钉住事实）。预算沿用 PTU_INJECTION_BUDGET：
         * 条目域（qualified 96B / rel_file 64B）与首行 pattern（64B）先做
         * 显示截断，再走构建降级（超预算从尾部裁条目并挂 (+K more) 尾注，
         * 首行与末行永不裁）；shown==1 仍超预算时按五行块第 4 级同款做字节
         * 硬截档收尾——恒 ≤ 预算返回，不依赖"实际触不到"的经验断言。
         *
         * @param display_pattern 首行披露的模式显示串（内部再做 64B 截断）。
         * @param terms_note     首行的词口径披露（如 "2 terms" / "3 names"；
         *                        调用方合成，本函数不截断——合成侧恒有界）。
         * @param entries        全部条目（渲染器自行按 term 序 + refs 序排）。
         */
        [[nodiscard]]
        auto render_multi_lookup_list(
            std::string_view                     display_pattern,
            std::string_view                     terms_note,
            const std::vector<MultiLookupEntry>& entries) -> std::string
        {
            // term 首见次序即主键（稳定、与 pattern 意图对齐——全局 refs
            // 排序 + 截断会把尾部分支整段裁掉，用户白查）。
            std::vector<std::string_view> term_order;
            for (const MultiLookupEntry& e : entries)
            {
                if (std::ranges::find(term_order, e.term) == term_order.end())
                {
                    term_order.push_back(e.term);
                }
            }
            std::vector<MultiLookupEntry> sorted = entries;
            std::ranges::stable_sort(
                sorted,
                [&](const MultiLookupEntry& a, const MultiLookupEntry& b)
                { return multi_entry_before(term_order, a, b); });
            const std::string pattern_disp = display_clip(display_pattern, 64);
            std::size_t shown = std::min(sorted.size(), PTU_LOOKUP_HITS_MAX);
            std::string text =
                multi_lookup_text(sorted, pattern_disp, terms_note, shown);
            while (text.size() > PTU_INJECTION_BUDGET && shown > 1)
            {
                --shown;
                text =
                    multi_lookup_text(sorted, pattern_disp, terms_note, shown);
            }
            if (text.size() > PTU_INJECTION_BUDGET)
            {
                // 硬截档（保险丝）：与 render_injection_v71 第 4 级同款。
                // 条目域显示截断后正常路径走不到这里；机械可证的预算
                // 硬顶不依赖该经验断言。
                text = fuse_to_budget(std::move(text), PTU_INJECTION_BUDGET);
            }
            return text;
        }

        /**
         * @brief 超限计数披露行（交替与多 pattern 并查的合计命中超过
         *        PTU_LOOKUP_HITS_MAX 时替代清单的单行出口；计数口径是
         *        符号数）。
         *
         * @param display_pattern 模式显示串（内部 64B 截断，同多词清单首行）。
         * @param count           合计命中符号数。
         */
        [[nodiscard]]
        auto render_overmatch_disclosure(
            std::string_view display_pattern,
            std::size_t      count) -> std::string
        {
            return std::format(
                "[ccg] \"{}\" matched {} symbols — too many to list; narrow "
                "the pattern",
                display_clip(display_pattern, 64),
                count);
        }
    } // namespace detail
} // namespace cg::cli
